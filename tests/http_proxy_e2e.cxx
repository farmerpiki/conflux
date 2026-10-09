#include <arpa/inet.h>
#include <catch2/catch_test_macros.hpp>
#include <cerrno>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

import std;
import conflux.file_io_sync;
import conflux.net.async_client;
import conflux.net.config;
import conflux.net.cors;
import conflux.net.http.client;
import conflux.net.proxy;
import conflux.net.router;
import conflux.net.response_cache;
import conflux.tests.support;
import conflux.work;

using namespace conflux::tests;

namespace {

std::string extract_body(std::string_view response);

class ProxyWireOrigin {
	conflux::file_io_sync::UniqueFd listener_;
	std::uint16_t port_{};
	std::mutex request_mutex_;
	std::string request_;
	std::jthread worker_;

	void serve(
		std::string response) {
		conflux::file_io_sync::UniqueFd socket{::accept(listener_.fd(), nullptr, nullptr)};
		if (!socket.valid()) {
			std::cerr << "proxy origin accept failed: " << errno << '\n';
			return;
		}
		::timeval const timeout{.tv_sec = 5, .tv_usec = 0};
		if (::setsockopt(socket.fd(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0
			|| ::setsockopt(socket.fd(), SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) != 0) {
			std::cerr << "proxy origin timeout failed: " << errno << '\n';
			return;
		}
		std::string request;
		std::array<char, 4096> buffer{};
		while (!request.contains("\r\n\r\n")) {
			auto const count = ::recv(socket.fd(), buffer.data(), buffer.size(), 0);
			if (count < 0 && errno == EINTR) {
				continue;
			}
			if (count <= 0) {
				std::cerr << "proxy origin receive failed: " << errno << '\n';
				return;
			}
			request.append(buffer.data(), static_cast<std::size_t>(count));
		}
		{
			std::lock_guard lock{request_mutex_};
			request_ = std::move(request);
		}
		std::string_view remaining{response};
		while (!remaining.empty()) {
			auto const count = ::send(socket.fd(), remaining.data(), remaining.size(), MSG_NOSIGNAL);
			if (count < 0 && errno == EINTR) {
				continue;
			}
			if (count <= 0) {
				std::cerr << "proxy origin send failed: " << errno << '\n';
				return;
			}
			remaining.remove_prefix(static_cast<std::size_t>(count));
		}
	}

public:
	explicit ProxyWireOrigin(
		std::string response = {})
		: listener_{::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)} {
		if (!listener_.valid()) {
			throw std::system_error{errno, std::system_category(), "proxy origin socket"};
		}
		sockaddr_in address{};
		address.sin_family = AF_INET;
		address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		socklen_t size = sizeof(address);
		if (::bind(listener_.fd(), reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0
			|| ::getsockname(listener_.fd(), reinterpret_cast<sockaddr *>(&address), &size) != 0
			|| ::listen(listener_.fd(), 64) != 0) {
			throw std::system_error{errno, std::system_category(), "proxy origin listen"};
		}
		port_ = ntohs(address.sin_port);
		if (!response.empty()) {
			worker_ = std::jthread{[this, response = std::move(response)] { serve(response); }};
		}
	}

	~ProxyWireOrigin() {
		if (worker_.joinable() && ::shutdown(listener_.fd(), SHUT_RDWR) != 0) {
			std::cerr << "proxy origin shutdown failed: " << errno << '\n';
		}
	}

	[[nodiscard]] std::uint16_t port() const noexcept { return port_; }

	[[nodiscard]] bool has_pending_connection() const {
		::pollfd descriptor{.fd = listener_.fd(), .events = POLLIN, .revents = 0};
		auto const ready = ::poll(&descriptor, 1, 0);
		if (ready < 0) {
			throw std::system_error{errno, std::system_category(), "proxy origin poll"};
		}
		return ready != 0;
	}

	[[nodiscard]] std::string request() {
		std::lock_guard lock{request_mutex_};
		return request_;
	}
};

void add_proxy_forwarding_routes(
	conflux::http::Router &router,
	conflux::http::ProxyOptions options,
	std::span<std::string_view const> methods) {
	using namespace conflux::http;
	auto persistent = std::make_shared<HttpClient>();
	router.set_work_pool(std::make_shared<conflux::work::WorkPool>(conflux::work::WorkPoolOptions{.threads = 1}));
	for (auto const method: methods) {
		options.path_prefix = "/blocking";
		router.add(method, "/blocking/target", [options](RequestView const &request) {
			return blocking_proxy(request, options);
		});
		options.path_prefix = "/persistent";
		router.add(method, "/persistent/target", [options, persistent](RequestView const &request) {
			return blocking_proxy(request, options, *persistent);
		});
		options.path_prefix = "/async";
		router.add_context(
			method,
			"/async/target",
			[options](RequestView const &request, RequestContext const &context)
				-> conflux::work::root::Task<Response> {
				co_return co_await async_proxy(request, options, context.ring);
			});
	}
}

[[nodiscard]] std::vector<std::string> wire_field_values(
	std::string_view wire,
	std::string_view name) {
	std::vector<std::string> values;
	auto start = wire.find("\r\n");
	while (start != std::string_view::npos) {
		start += 2;
		auto const end = wire.find("\r\n", start);
		if (end == start || end == std::string_view::npos) {
			break;
		}
		auto const colon = wire.find(':', start);
		if (colon < end && conflux::http::ascii_iequals(wire.substr(start, colon - start), name)) {
			auto value = wire.substr(colon + 1, end - colon - 1);
			while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
				value.remove_prefix(1);
			}
			values.emplace_back(value);
		}
		start = end;
	}
	return values;
}

}

TEST_CASE(
	"proxy Max-Forwards zero and invalid values stop before TCP contact",
	"[proxy][review-regression]") {
	using namespace conflux::http;
	ProxyWireOrigin origin;
	Router router;
	constexpr std::array<std::string_view, 2> methods{"OPTIONS", "TRACE"};
	add_proxy_forwarding_routes(
		router,
		ProxyOptions{.upstream_host = "127.0.0.1", .upstream_port = origin.port()},
		methods);
	ScopedTestServer server{mw_config(), std::move(router)};
	for (std::string_view const path: {"blocking", "persistent", "async"}) {
		for (auto const method: methods) {
			for (std::string_view const fields:
				 {"Max-Forwards: 0\r\n",
				  "Max-Forwards: \t000 \t\r\n",
				  "Max-Forwards:\r\n",
				  "Max-Forwards: -1\r\n",
				  "Max-Forwards: +1\r\n",
				  "Max-Forwards: 1.0\r\n",
				  "Max-Forwards: 1 2\r\n",
				  "Max-Forwards: 1, 2\r\n",
				  "Max-Forwards: abc\r\n",
				  "Max-Forwards: 18446744073709551616x\r\n",
				  "Max-Forwards: 0\r\nmax-forwards: 0\r\n",
				  "Max-Forwards: 1\r\nMAX-FORWARDS: 2\r\n"}) {
				CAPTURE(path, method, fields);
				LocalTcpClient client{server.port()};
				client.set_recv_timeout(std::chrono::seconds{5});
				std::string const wire = std::format(
					"{} /{}/target HTTP/1.1\r\nHost: localhost\r\n{}"
					"Authorization: Bearer secret-token\r\nCookie: private=cookie-value\r\n"
					"X-Private: private-field\r\nContent-Length: 14\r\nConnection: close\r\n\r\nprivate-body!!",
					method,
					path,
					fields);
				REQUIRE(static_cast<std::size_t>(client.send(wire)) == wire.size());
				auto const response = client.read_until_close();
				bool const zero = fields == "Max-Forwards: 0\r\n" || fields == "Max-Forwards: \t000 \t\r\n";
				auto const status = zero ? (method == "OPTIONS" ? 204 : 501) : 400;
				CHECK(response.starts_with(std::format("HTTP/1.1 {} ", status)));
				CHECK_FALSE(origin.has_pending_connection());
				CHECK_FALSE(response.contains("secret-token"));
				CHECK_FALSE(response.contains("cookie-value"));
				CHECK_FALSE(response.contains("private-field"));
				CHECK_FALSE(response.contains("private-body!!"));
				CHECK(wire_field_values(response, "allow").empty());
				if (zero) {
					CHECK(extract_body(response).empty());
				}
			}
		}
	}
}

TEST_CASE(
	"proxy Max-Forwards decrements only OPTIONS and TRACE",
	"[proxy][review-regression]") {
	using namespace conflux::http;
	constexpr std::array<std::string_view, 5> methods{"OPTIONS", "TRACE", "GET", "options", "trace"};
	Router upstream;
	for (auto const method: methods) {
		upstream.add(method, "/target", [](RequestView const &request) {
			std::string observed;
			for (auto const &[name, value]: request.headers) {
				if (ascii_iequals(name, "max-forwards")) {
					observed.append(value).push_back('|');
				}
			}
			return Response::text(std::move(observed));
		});
	}
	ScopedTestServer origin{mw_config(), std::move(upstream)};
	Router router;
	add_proxy_forwarding_routes(
		router,
		ProxyOptions{.upstream_host = "127.0.0.1", .upstream_port = origin.port()},
		methods);
	ScopedTestServer server{mw_config(), std::move(router)};
	for (std::string_view const path: {"blocking", "persistent", "async"}) {
		for (auto const method: methods) {
			for (auto const &[fields, input, decremented]: std::array{
					 std::array<std::string_view, 3>{       "",                                            "",""																																								   },
					 std::array<std::string_view, 3>{                                         "Max-Forwards: 1\r\n",                                          "1|",  "0|"},
					 std::array<std::string_view, 3>{                                "Max-Forwards: \t00042 \t\r\n",                                      "00042|", "41|"},
					 std::array<std::string_view, 3>{
													 "Max-Forwards: 18446744073709551615\r\n",                       "18446744073709551615|",
													 "18446744073709551614|"																							 },
					 std::array<std::string_view, 3>{
													 "Max-Forwards: 18446744073709551616\r\n",                       "18446744073709551616|",
													 "18446744073709551615|"																							 },
					 std::array<std::string_view, 3>{
													 "Max-Forwards: 999999999999999999999999999999999999999999\r\n", "999999999999999999999999999999999999999999|",
													 "18446744073709551615|"																							 }
            }) {
				CAPTURE(path, method, fields);
				LocalTcpClient client{server.port()};
				client.set_recv_timeout(std::chrono::seconds{5});
				auto const wire = std::format(
					"{} /{}/target HTTP/1.1\r\nHost: localhost\r\n{}Connection: close\r\n\r\n",
					method,
					path,
					fields);
				REQUIRE(static_cast<std::size_t>(client.send(wire)) == wire.size());
				auto const response = client.read_until_close();
				REQUIRE(response.starts_with("HTTP/1.1 200 "));
				bool const limited = method == "OPTIONS" || method == "TRACE";
				CHECK(extract_body(response) == (limited ? decremented : input));
			}
		}
		for (auto const method: std::array<std::string_view, 3>{"GET", "options", "trace"}) {
			for (auto const &[fields, expected]: std::array{
					 std::array<std::string_view, 2>{                   "Max-Forwards: 0\r\n",   "0|"},
					 std::array<std::string_view, 2>{                     "Max-Forwards:\r\n",    "|"},
					 std::array<std::string_view, 2>{                  "Max-Forwards: -1\r\n",  "-1|"},
					 std::array<std::string_view, 2>{                 "Max-Forwards: abc\r\n", "abc|"},
					 std::array<std::string_view, 2>{"Max-Forwards: 2\r\nmax-forwards: 3\r\n", "2|3|"}
            }) {
				CAPTURE(path, method, fields);
				LocalTcpClient client{server.port()};
				client.set_recv_timeout(std::chrono::seconds{5});
				auto const wire = std::format(
					"{} /{}/target HTTP/1.1\r\nHost: localhost\r\n{}Connection: close\r\n\r\n",
					method,
					path,
					fields);
				REQUIRE(static_cast<std::size_t>(client.send(wire)) == wire.size());
				auto const response = client.read_until_close();
				REQUIRE(response.starts_with("HTTP/1.1 200 "));
				CHECK(extract_body(response) == expected);
			}
		}
	}
}

TEST_CASE(
	"proxy Via preserves repeated chains and received protocol versions",
	"[proxy][review-regression]") {
	using namespace conflux::http;
	constexpr std::array<std::string_view, 1> methods{"GET"};
	for (std::string_view const path: {"blocking", "persistent", "async"}) {
		for (std::string_view const upstream_version: {"HTTP/1.0", "HTTP/1.1"}) {
			for (std::string_view const request_version: {"HTTP/1.0", "HTTP/1.1"}) {
				for (std::string_view const pseudonym: {"conflux", "front-proxy_42"}) {
					CAPTURE(path, upstream_version, request_version, pseudonym);
					ProxyWireOrigin origin{std::format(
						"{} 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n"
						"Via: 1.0 upstream-a, 1.1 upstream-b\r\nVia: 2 upstream-c\r\n\r\nok",
						upstream_version)};
					Router router;
					auto options = ProxyOptions{.upstream_host = "127.0.0.1", .upstream_port = origin.port()};
					if (pseudonym != "conflux") {
						options.via_pseudonym = pseudonym;
					}
					add_proxy_forwarding_routes(router, options, methods);
					ScopedTestServer server{mw_config(), std::move(router)};
					LocalTcpClient client{server.port()};
					client.set_recv_timeout(std::chrono::seconds{5});
					auto const wire = std::format(
						"GET /{}/target {}\r\nHost: localhost\r\n"
						"Via: 1.0 edge-a, 1.1 edge-b\r\nVia: 2 edge-c\r\nConnection: close\r\n\r\n",
						path,
						request_version);
					REQUIRE(static_cast<std::size_t>(client.send(wire)) == wire.size());
					auto const response = client.read_until_close();
					REQUIRE(response.starts_with(std::format("{} 200 ", request_version)));
					CHECK(extract_body(response) == "ok");
					auto const expected_response_chain = std::vector<std::string>{
						"1.0 upstream-a, 1.1 upstream-b",
						"2 upstream-c",
						std::format("{} {}", upstream_version.substr(5), pseudonym)};
					CHECK(wire_field_values(response, "via") == expected_response_chain);
					auto const received = origin.request();
					CHECK(received.starts_with("GET /target HTTP/1.1\r\n"));
					auto const expected_request_chain = std::vector<std::string>{
						"1.0 edge-a, 1.1 edge-b",
						"2 edge-c",
						std::format("{} {}", request_version.substr(5), pseudonym)};
					CHECK(wire_field_values(received, "via") == expected_request_chain);
				}
			}
		}
	}
}

TEST_CASE(
	"proxy Via rejects invalid pseudonyms before TCP contact",
	"[proxy][review-regression]") {
	using namespace conflux::http;
	constexpr std::array<std::string_view, 1> methods{"GET"};
	for (std::string_view const pseudonym: {"", "bad host", "host:80", "(proxy)", "bad\r\nInjected: yes"}) {
		CAPTURE(pseudonym);
		ProxyWireOrigin origin;
		Router router;
		add_proxy_forwarding_routes(
			router,
			ProxyOptions{
				.upstream_host = "127.0.0.1",
				.upstream_port = origin.port(),
				.via_pseudonym = std::string{pseudonym}},
			methods);
		ScopedTestServer server{mw_config(), std::move(router)};
		for (std::string_view const path: {"blocking", "persistent", "async"}) {
			CAPTURE(path);
			auto const response = http_get_on(server.port(), std::format("/{}/target", path));
			CHECK(response.starts_with("HTTP/1.1 500 "));
			CHECK_FALSE(origin.has_pending_connection());
			CHECK_FALSE(response.contains("Injected"));
		}
	}
}

TEST_CASE(
	"proxy Via supplies a protocol for manually assembled requests",
	"[proxy][review-regression]") {
	using namespace conflux::http;
	for (std::string_view const path: {"blocking", "persistent", "async"}) {
		CAPTURE(path);
		ProxyWireOrigin origin{"HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok"};
		ProxyOptions const options{.upstream_host = "127.0.0.1", .upstream_port = origin.port()};
		OwnedRequest const manual{.method = "GET", .path = "/target"};
		Router router;
		router.set_work_pool(std::make_shared<conflux::work::WorkPool>(conflux::work::WorkPoolOptions{.threads = 1}));
		router.get("/blocking", [options, manual](RequestView const &) {
			return blocking_proxy(RequestView{manual}, options);
		});
		auto persistent = std::make_shared<HttpClient>();
		router.get("/persistent", [options, manual, persistent](RequestView const &) {
			return blocking_proxy(RequestView{manual}, options, *persistent);
		});
		router.add_context(
			"GET",
			"/async",
			[options,
			 manual](RequestView const &, RequestContext const &context) -> conflux::work::root::Task<Response> {
				RequestView const request{manual};
				co_return co_await async_proxy(request, options, context.ring);
			});
		ScopedTestServer server{mw_config(), std::move(router)};
		auto const response = http_get_on(server.port(), std::format("/{}", path));
		REQUIRE(response.starts_with("HTTP/1.1 200 "));
		auto const expected_chain = std::vector<std::string>{"1.1 conflux"};
		CHECK(wire_field_values(origin.request(), "via") == expected_chain);
	}
}

TEST_CASE(
	"HTTP clients preserve received response versions in buffered and streaming heads",
	"[http.client][proxy][review-regression]") {
	using namespace conflux::http;
	for (std::string_view const version: {"HTTP/1.0", "HTTP/1.1"}) {
		for (std::string_view const mode: {"blocking", "streaming", "async"}) {
			CAPTURE(version, mode);
			ProxyWireOrigin origin{
				std::format("{} 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok", version)};
			HttpClient client;
			auto const request = ClientRequest::get(std::format("http://127.0.0.1:{}/target", origin.port())).build();
			if (mode == "streaming") {
				std::string body;
				auto const result = client.blocking_send_streaming(request, [&](std::string_view chunk) {
					body.append(chunk);
					return true;
				});
				REQUIRE(result);
				CHECK(result->head.version == version);
				CHECK(body == "ok");
			} else {
				auto const result =
					mode == "async" ? async_blocking_send(client, request) : client.blocking_send(request);
				REQUIRE(result);
				CHECK(result->head.version == version);
				CHECK(result->body == "ok");
			}
		}
	}
}

TEST_CASE(
	"proxy: blocking and async forwarding preserve empty query presence",
	"[proxy][uri]") {
	conflux::http::Router upstream;
	upstream.get("/target/{id}", [](conflux::http::OwnedRequest const &req) {
		return conflux::http::Response::text(std::format("{}:{}", req.query_present, req.query_string));
	});
	ScopedTestServer origin{mw_config(), std::move(upstream)};
	conflux::http::ProxyOptions const options{.upstream_host = "127.0.0.1", .upstream_port = origin.port()};
	conflux::http::Router front;
	front.set_work_pool(std::make_shared<conflux::work::WorkPool>(conflux::work::WorkPoolOptions{.threads = 1}));
	front.get("/blocking/target/{id}", [options](conflux::http::RequestView const &req) {
		auto configured = options;
		configured.path_prefix = "/blocking";
		return conflux::http::blocking_proxy(req, configured);
	});
	front.add_context(
		"GET",
		"/async/target/{id}",
		[options](conflux::http::RequestView const &req, conflux::http::RequestContext const &ctx)
			-> conflux::work::Task<conflux::http::Response> {
			auto configured = options;
			configured.path_prefix = "/async";
			co_return co_await conflux::http::async_proxy(req, configured, ctx.ring);
		});
	ScopedTestServer proxy{mw_config(), std::move(front)};
	for (std::string_view const prefix: {"/blocking", "/async"}) {
		for (std::string_view const suffix: {"", "?", "?x=1"}) {
			auto const response = http_get_on(proxy.port(), std::format("{}/target/1{}", prefix, suffix));
			REQUIRE(response.starts_with("HTTP/1.1 200"));
			auto const expected = std::format("{}:{}", !suffix.empty(), suffix.empty() ? suffix : suffix.substr(1));
			CHECK(response.ends_with(expected));
		}
	}
}

namespace {
namespace chttp = conflux::http;
using conflux::http::HttpClient;

std::string extract_body(
	std::string_view resp) {
	auto pos = resp.find("\r\n\r\n");
	if (pos == std::string_view::npos) {
		return {};
	}
	return std::string{resp.substr(pos + 4)};
}

std::uint16_t g_proxy_port = 0;
std::shared_ptr<ScopedTestServer> g_proxy_upstream;
std::shared_ptr<ScopedTestServer> g_proxy_front;

void ensure_proxy_server() {
	static std::once_flag flag;
	std::call_once(flag, [] {
		auto cfg = mw_config();

		conflux::http::Router upstream;
		upstream.get("/ping", [](conflux::http::OwnedRequest const &) {
			std::this_thread::sleep_for(std::chrono::milliseconds(25));
			auto resp = conflux::http::Response::text("proxied-ok");
			resp.headers["X-Upstream"] = "yes";
			return resp;
		});
		g_proxy_upstream = std::make_shared<ScopedTestServer>(cfg, std::move(upstream));

		conflux::http::Router front;
		auto popts = conflux::http::ProxyOptions{
			.upstream_host = "127.0.0.1",
			.upstream_port = g_proxy_upstream->port(),
			.path_prefix = "/proxy",
		};
		front.add_context(
			"GET",
			"/proxy/ping",
			[popts = std::move(popts)](conflux::http::RequestView const &req, chttp::RequestContext const &ctx)
				-> conflux::work::root::Task<conflux::http::Response> {
				co_return co_await conflux::http::async_proxy(req, popts, ctx.ring);
			});
		g_proxy_front = std::make_shared<ScopedTestServer>(cfg, std::move(front));
		g_proxy_port = g_proxy_front->port();
	});
}

std::uint16_t g_redirect_follow_source_port = 0;
std::uint16_t g_redirect_follow_async_port = 0;

void ensure_redirect_follow_servers() {
	static std::once_flag flag;
	std::call_once(flag, [] {
		auto cfg = mw_config();

		conflux::http::Router source;
		source.get("/async-start", [](conflux::http::OwnedRequest const &) {
			return conflux::http::Response::redirect("/async-final");
		});
		source.get("/async-final", [](conflux::http::OwnedRequest const &) {
			return conflux::http::Response::text("async-ok");
		});
		g_redirect_follow_source_port = test_servers().start(cfg, std::move(source));

		conflux::http::Router front;
		auto popts = conflux::http::ProxyOptions{
			.upstream_host = "127.0.0.1",
			.upstream_port = g_redirect_follow_source_port,
		};
		front.get_context(
			"/async-follow",
			[popts](conflux::http::RequestView const &, chttp::RequestContext const &ctx)
				-> conflux::work::root::Task<conflux::http::Response> {
				HttpClient client{};
				auto result = co_await async_send(
					client,
					ctx.ring,
					chttp::ClientRequest::get(std::format("http://127.0.0.1:{}/async-start", popts.upstream_port))
						.follow_redirects(2));
				if (!result) {
					co_return conflux::http::Response::bad_gateway(
						std::format(
							"redirect follow failed: {} ({})",
							result.error().message,
							static_cast<int>(result.error().kind)));
				}
				co_return conflux::http::Response::text(std::move(result->body));
			});
		g_redirect_follow_async_port = test_servers().start(cfg, std::move(front));
	});
}

} // namespace

TEST_CASE(
	"proxy: POST forwards one generated content length",
	"[proxy][review-regression]") {
	auto const cfg = mw_config();
	chttp::Router upstream;
	upstream.post("/echo", [](chttp::RequestView const &req) {
		return chttp::Response::text(std::format("{}|{}", req.headers["content-length"], req.body));
	});
	ScopedTestServer upstream_server{cfg, std::move(upstream)};
	auto const options = chttp::ProxyOptions{
		.upstream_host = "127.0.0.1",
		.upstream_port = upstream_server.port(),
		.path_prefix = "/proxy",
	};
	chttp::Router front;
	front.set_work_pool(std::make_shared<conflux::work::WorkPool>(conflux::work::WorkPoolOptions{.threads = 1}));
	front.post("/proxy/blocking/echo", [options](chttp::RequestView const &req) {
		auto blocking_options = options;
		blocking_options.path_prefix = "/proxy/blocking";
		return chttp::blocking_proxy(req, blocking_options);
	});
	front.add_context(
		"POST",
		"/proxy/echo",
		[options](chttp::RequestView const &req, chttp::RequestContext const &ctx)
			-> conflux::work::root::Task<chttp::Response> {
			co_return co_await chttp::async_proxy(req, options, ctx.ring);
		});
	ScopedTestServer front_server{cfg, std::move(front)};
	for (std::string_view const path: {"/proxy/echo", "/proxy/blocking/echo"}) {
		for (std::string_view const name: {"Content-Length", "content-length", "CoNtEnT-LeNgTh"}) {
			for (auto const &body: {
					 std::string_view{"hello"},
					 std::string_view{},
					 std::string_view{"a\0b", 3}
            }) {
				CAPTURE(path, name, body.size());
				LocalTcpClient client{front_server.port()};
				auto const _ = client.send(
					std::format(
						"POST {} HTTP/1.1\r\nHost: localhost\r\n{}: {}\r\nConnection: close\r\n\r\n{}",
						path,
						name,
						body.size(),
						body));
				auto const response = client.read_one_response();
				REQUIRE(response.starts_with("HTTP/1.1 200 OK"));
				CHECK(extract_body(response) == std::format("{}|{}", body.size(), body));
			}
		}
	}
}

TEST_CASE(
	"proxy: work-pool proxy handler forwards upstream response off-ring") {
	ensure_proxy_server();
	auto resp = http_get_on(g_proxy_port, "/proxy/ping");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(resp.find("X-Upstream: yes\r\n") != std::string::npos);
	REQUIRE(extract_body(resp) == "proxied-ok");
}

TEST_CASE(
	"http client async: async_send follows relative redirects") {
	ensure_redirect_follow_servers();
	auto resp = http_get_on(g_redirect_follow_async_port, "/async-follow");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(extract_body(resp) == "async-ok");
}

TEST_CASE(
	"proxy: preserve_host=true forwards original Host header") {
	static std::shared_ptr<ScopedTestServer> s_upstream;
	static std::shared_ptr<ScopedTestServer> s_front;
	static std::once_flag flag;
	std::call_once(flag, [] {
		auto cfg = mw_config();
		conflux::http::Router upstream;
		upstream.get("/echo", [](conflux::http::OwnedRequest const &req) {
			return conflux::http::Response::text(std::string{req.headers["host"]});
		});
		s_upstream = std::make_shared<ScopedTestServer>(cfg, std::move(upstream));
		conflux::http::Router front;
		auto popts = conflux::http::ProxyOptions{
			.upstream_host = "127.0.0.1",
			.upstream_port = s_upstream->port(),
			.preserve_host = true,
		};
		front.add_context(
			"GET",
			"/echo",
			[popts = std::move(popts)](conflux::http::RequestView const &req, chttp::RequestContext const &ctx)
				-> conflux::work::root::Task<conflux::http::Response> {
				co_return co_await conflux::http::async_proxy(req, popts, ctx.ring);
			});
		s_front = std::make_shared<ScopedTestServer>(cfg, std::move(front));
	});
	auto resp = http_get_on(s_front->port(), "/echo");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(extract_body(resp) == "localhost");
}

TEST_CASE(
	"proxy: preserve_host=true with port in Host header still connects to upstream") {
	static std::shared_ptr<ScopedTestServer> s_upstream;
	static std::shared_ptr<ScopedTestServer> s_front;
	static std::once_flag flag;
	std::call_once(flag, [] {
		auto cfg = mw_config();
		conflux::http::Router upstream;
		upstream.get("/echo", [](conflux::http::OwnedRequest const &req) {
			return conflux::http::Response::text(std::string{req.headers["host"]});
		});
		s_upstream = std::make_shared<ScopedTestServer>(cfg, std::move(upstream));
		conflux::http::Router front;
		auto popts = conflux::http::ProxyOptions{
			.upstream_host = "127.0.0.1",
			.upstream_port = s_upstream->port(),
			.preserve_host = true,
		};
		front.add_context(
			"GET",
			"/echo",
			[popts = std::move(popts)](conflux::http::RequestView const &req, chttp::RequestContext const &ctx)
				-> conflux::work::root::Task<conflux::http::Response> {
				co_return co_await conflux::http::async_proxy(req, popts, ctx.ring);
			});
		s_front = std::make_shared<ScopedTestServer>(cfg, std::move(front));
	});
	auto resp = http_get_on_host(s_front->port(), "localhost:9999", "/echo");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(extract_body(resp) == "localhost:9999");
}

TEST_CASE(
	"proxy: preserve_host=false ignores mixed-case Host headers") {
	static std::shared_ptr<ScopedTestServer> s_upstream;
	static std::shared_ptr<ScopedTestServer> s_front;
	static std::once_flag flag;
	std::call_once(flag, [] {
		auto cfg = mw_config();
		conflux::http::Router upstream;
		upstream.get("/echo", [](conflux::http::OwnedRequest const &req) {
			return conflux::http::Response::text(std::string{req.headers["host"]});
		});
		s_upstream = std::make_shared<ScopedTestServer>(cfg, std::move(upstream));
		conflux::http::Router front;
		auto popts = conflux::http::ProxyOptions{
			.upstream_host = "127.0.0.1",
			.upstream_port = s_upstream->port(),
		};
		front.add_context(
			"GET",
			"/echo",
			[popts = std::move(popts)](conflux::http::RequestView const &req, chttp::RequestContext const &ctx)
				-> conflux::work::root::Task<conflux::http::Response> {
				co_return co_await conflux::http::async_proxy(req, popts, ctx.ring);
			});
		s_front = std::make_shared<ScopedTestServer>(cfg, std::move(front));
	});
	LocalTcpClient client1{s_front->port()};
	auto _ = client1.send("GET /echo HTTP/1.1\r\nHOST: client.example\r\nConnection: close\r\n\r\n");
	auto resp = client1.read_one_response();
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(extract_body(resp) == std::format("127.0.0.1:{}", s_upstream->port()));
	LocalTcpClient client2{s_front->port()};
	_ = client2.send("GET /echo HTTP/1.1\r\nHoSt: client.example\r\nConnection: close\r\n\r\n");
	resp = client2.read_one_response();
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(extract_body(resp) == std::format("127.0.0.1:{}", s_upstream->port()));
}

TEST_CASE(
	"proxy: path_prefix strips only complete path segments") {
	static std::shared_ptr<ScopedTestServer> s_upstream;
	static std::shared_ptr<ScopedTestServer> s_front;
	static std::once_flag flag;
	std::call_once(flag, [] {
		auto cfg = mw_config();
		conflux::http::Router upstream;
		upstream.get("/", [](conflux::http::OwnedRequest const &) { return conflux::http::Response::text("/"); });
		upstream.get("/users", [](conflux::http::OwnedRequest const &) {
			return conflux::http::Response::text("/users");
		});
		upstream.get("/api_v2/users", [](conflux::http::OwnedRequest const &) {
			return conflux::http::Response::text("/api_v2/users");
		});
		upstream.get("/query", [](conflux::http::OwnedRequest const &req) {
			return conflux::http::Response::text(req.query_string);
		});
		s_upstream = std::make_shared<ScopedTestServer>(cfg, std::move(upstream));
		conflux::http::Router front;
		auto popts = conflux::http::ProxyOptions{
			.upstream_host = "127.0.0.1",
			.upstream_port = s_upstream->port(),
			.path_prefix = "/api",
		};
		front.add_context(
			"GET",
			"/api",
			[popts](conflux::http::RequestView const &req, chttp::RequestContext const &ctx)
				-> conflux::work::root::Task<conflux::http::Response> {
				co_return co_await conflux::http::async_proxy(req, popts, ctx.ring);
			});
		front.add_context(
			"GET",
			"/api/users",
			[popts](conflux::http::RequestView const &req, chttp::RequestContext const &ctx)
				-> conflux::work::root::Task<conflux::http::Response> {
				co_return co_await conflux::http::async_proxy(req, popts, ctx.ring);
			});
		front.add_context(
			"GET",
			"/api_v2/users",
			[popts](conflux::http::RequestView const &req, chttp::RequestContext const &ctx)
				-> conflux::work::root::Task<conflux::http::Response> {
				co_return co_await conflux::http::async_proxy(req, popts, ctx.ring);
			});
		front.add_context(
			"GET",
			"/api/query",
			[popts](conflux::http::RequestView const &req, chttp::RequestContext const &ctx)
				-> conflux::work::root::Task<conflux::http::Response> {
				co_return co_await conflux::http::async_proxy(req, popts, ctx.ring);
			});
		s_front = std::make_shared<ScopedTestServer>(cfg, std::move(front));
	});
	auto resp = http_get_on(s_front->port(), "/api");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(extract_body(resp) == "/");
	resp = http_get_on(s_front->port(), "/api/users");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(extract_body(resp) == "/users");
	resp = http_get_on(s_front->port(), "/api_v2/users");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(extract_body(resp) == "/api_v2/users");
	resp = http_get_on(s_front->port(), "/api/query?a=1&a=%2F&empty=&plus=+");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(extract_body(resp) == "a=1&a=%2F&empty=&plus=+");
}

TEST_CASE(
	"proxy: overwrites untrusted X-Forwarded-For input") {
	static std::shared_ptr<ScopedTestServer> s_upstream;
	static std::shared_ptr<ScopedTestServer> s_front;
	static std::once_flag flag;
	std::call_once(flag, [] {
		auto cfg = mw_config();
		conflux::http::Router upstream;
		upstream.get("/xff", [](conflux::http::OwnedRequest const &req) {
			return conflux::http::Response::text(std::string{req.headers["x-forwarded-for"]});
		});
		s_upstream = std::make_shared<ScopedTestServer>(cfg, std::move(upstream));
		conflux::http::Router front;
		auto popts = conflux::http::ProxyOptions{
			.upstream_host = "127.0.0.1",
			.upstream_port = s_upstream->port(),
		};
		front.add_context(
			"GET",
			"/xff",
			[popts = std::move(popts)](conflux::http::RequestView const &req, chttp::RequestContext const &ctx)
				-> conflux::work::root::Task<conflux::http::Response> {
				co_return co_await conflux::http::async_proxy(req, popts, ctx.ring);
			});
		s_front = std::make_shared<ScopedTestServer>(cfg, std::move(front));
	});
	auto resp = http_get_on(s_front->port(), "/xff", "X-Forwarded-For: 1.2.3.4\r\n");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	auto body = extract_body(resp);
	REQUIRE(body == "127.0.0.1");
}

TEST_CASE(
	"proxy: nominated request fields are removed and metadata stays singular") {
	conflux::http::Router upstream;
	upstream.get("/echo", [](conflux::http::RequestView const &req) {
		auto response = conflux::http::Response::text(std::format("{}|{}", req.headers["x-hop"], req.headers["x-end"]));
		response.headers["Content-Type"] = "text/plain; charset=utf-8";
		response.headers["Date"] = "Thu, 01 Jan 1970 00:00:00 GMT";
		return response;
	});
	ScopedTestServer target{mw_config(), std::move(upstream)};
	conflux::http::Router router;
	auto const options = conflux::http::ProxyOptions{
		.upstream_host = "127.0.0.1",
		.upstream_port = target.port(),
		.path_prefix = "/proxy"};
	router.add_context(
		"GET",
		"/proxy/echo",
		[options](conflux::http::RequestView const &req, chttp::RequestContext const &ctx)
			-> conflux::work::root::Task<conflux::http::Response> {
			co_return co_await conflux::http::async_proxy(req, options, ctx.ring);
		});
	ScopedTestServer front{mw_config(), std::move(router)};
	auto const response =
		http_get_on(front.port(), "/proxy/echo", "Connection: X-Hop\r\nX-Hop: removed\r\nX-End: retained\r\n");
	CHECK(extract_body(response) == "|retained");
	for (auto const field: {"\r\nDate: ", "\r\nContent-Type: "}) {
		auto const first = response.find(field);
		REQUIRE(first != std::string::npos);
		CHECK(response.find(field, first + 1) == std::string::npos);
	}
	CHECK(response.find("Date: Thu, 01 Jan 1970 00:00:00 GMT\r\n") != std::string::npos);
}

TEST_CASE(
	"proxy: HEAD and 304 retain representation length and repeated fields retain policy") {
	std::atomic<int> calls{};
	chttp::Router upstream;
	upstream.get("/metadata", [](chttp::RequestView const &) {
		return chttp::Response::text(std::string(12345, 'x'));
	});
	upstream.get("/not-modified", [](chttp::RequestView const &) {
		auto response = chttp::Response::not_modified("\"version\"");
		response.content_length_hint = 12345;
		return response;
	});
	upstream.get("/policy", [&](chttp::RequestView const &) {
		auto response = chttp::Response::text(std::to_string(++calls));
		response.headers.append("Cache-Control", "private");
		response.headers.append("Cache-Control", "max-age=60");
		return response;
	});
	ScopedTestServer source{mw_config(), std::move(upstream)};
	auto const options =
		chttp::ProxyOptions{.upstream_host = "127.0.0.1", .upstream_port = source.port(), .path_prefix = "/proxy"};
	chttp::Router front;
	front.use(chttp::response_cache_middleware());
	front.get("/proxy/{path}", [options](chttp::RequestView const &req) {
		return chttp::blocking_proxy(req, options);
	});
	ScopedTestServer server{mw_config(), std::move(front)};
	HttpClient client;
	auto const metadata = client.blocking_send(
		chttp::ClientRequest::head(std::format("http://127.0.0.1:{}/proxy/metadata", server.port())).build());
	REQUIRE(metadata);
	CHECK(metadata->head.headers["content-length"] == "12345");
	CHECK(metadata->body.empty());
	auto const not_modified = client.blocking_send(
		chttp::ClientRequest::get(std::format("http://127.0.0.1:{}/proxy/not-modified", server.port())).build());
	REQUIRE(not_modified);
	CHECK(not_modified->head.status == 304);
	CHECK(not_modified->head.headers["content-length"] == "12345");
	for (int i = 1; i <= 2; ++i) {
		auto const policy = client.blocking_send(
			chttp::ClientRequest::get(std::format("http://127.0.0.1:{}/proxy/policy", server.port())).build());
		REQUIRE(policy);
		CHECK(policy->head.headers.count("cache-control") == 2);
		CHECK(policy->body == std::to_string(i));
	}
}

TEST_CASE(
	"proxy: repeated end-to-end request fields retain order") {
	conflux::http::Router upstream;
	upstream.get("/fields", [](conflux::http::OwnedRequest const &req) {
		std::string values;
		for (auto const &[name, value]: req.headers) {
			if (conflux::http::ascii_iequals(name, "accept")) {
				values += std::string{value} + "\n";
			}
		}
		return conflux::http::Response::text(std::move(values));
	});
	ScopedTestServer origin{mw_config(), std::move(upstream)};
	conflux::http::ProxyOptions options{.upstream_host = "127.0.0.1", .upstream_port = origin.port()};
	conflux::http::Router front;
	front.get("/fields", [options](conflux::http::RequestView const &req) {
		return conflux::http::blocking_proxy(req, options);
	});
	ScopedTestServer proxy{mw_config(), std::move(front)};
	auto response = http_get_on(proxy.port(), "/fields", "Accept: text/html\r\nAccept: application/json\r\n");
	CHECK(extract_body(response) == "text/html\napplication/json\n");
}

TEST_CASE(
	"proxy: IPv6 upstream authorities work in blocking and asynchronous handlers") {
	chttp::Router upstream;
	upstream.get("/echo", [](chttp::RequestView const &req) {
		return chttp::Response::text(std::string{req.headers["host"]});
	});
	ScopedTestServer source{mw_config(), std::move(upstream)};
	auto options =
		chttp::ProxyOptions{.upstream_host = "::1", .upstream_port = source.port(), .path_prefix = "/blocking"};
	chttp::Router front;
	front.get("/blocking/echo", [options](chttp::RequestView const &req) {
		return chttp::blocking_proxy(req, options);
	});
	options.path_prefix = "/async";
	front.add_context(
		"GET",
		"/async/echo",
		[options](chttp::RequestView const &req, chttp::RequestContext const &ctx)
			-> conflux::work::root::Task<chttp::Response> {
			co_return co_await chttp::async_proxy(req, options, ctx.ring);
		});
	ScopedTestServer server{mw_config(), std::move(front)};
	for (std::string_view const path: {"/blocking/echo", "/async/echo"}) {
		auto response = http_get_on(server.port(), path);
		CHECK(response.starts_with("HTTP/1.1 200"));
		CHECK(extract_body(response) == std::format("[::1]:{}", source.port()));
	}
}

TEST_CASE(
	"proxy: a service-owned blocking client reuses its upstream connection") {
	conflux::http::Router upstream;
	upstream.get("/ping", [](conflux::http::RequestView const &) { return conflux::http::Response::text("upstream"); });
	ScopedTestServer origin{mw_config(), std::move(upstream)};
	auto client = std::make_shared<HttpClient>();
	conflux::http::ProxyOptions const options{.upstream_host = "127.0.0.1", .upstream_port = origin.port()};
	conflux::http::Router front;
	front.set_work_pool(std::make_shared<conflux::work::WorkPool>(conflux::work::WorkPoolOptions{.threads = 1}));
	front.get("/ping", [client, options](conflux::http::RequestView const &request) {
		return conflux::http::blocking_proxy(request, options, *client);
	});
	ScopedTestServer server{mw_config(), std::move(front)};
	for (unsigned i = 0; i < 3; ++i) {
		CHECK(extract_body(http_get_on(server.port(), "/ping")) == "upstream");
	}
	auto const report = origin.drain();
	CHECK_FALSE(report.deadline_hit);
	CHECK(report.idle_closed == 1);
}

TEST_CASE(
	"proxy: duplicate singleton request fields fail before either upstream path") {
	chttp::Router upstream;
	auto calls = std::make_shared<std::atomic<unsigned>>(0);
	upstream.get("/echo", [calls](chttp::RequestView const &) {
		calls->fetch_add(1);
		return chttp::Response::text("upstream");
	});
	ScopedTestServer origin{mw_config(), std::move(upstream)};
	auto client = std::make_shared<HttpClient>();
	chttp::Router front;
	front.set_work_pool(std::make_shared<conflux::work::WorkPool>(conflux::work::WorkPoolOptions{.threads = 1}));
	auto options =
		chttp::ProxyOptions{.upstream_host = "127.0.0.1", .upstream_port = origin.port(), .path_prefix = "/blocking"};
	front.get("/blocking/echo", [client, options](chttp::RequestView const &req) {
		return chttp::blocking_proxy(req, options, *client);
	});
	options.path_prefix = "/async";
	front.add_context(
		"GET",
		"/async/echo",
		[options](chttp::RequestView const &req, chttp::RequestContext const &ctx)
			-> conflux::work::root::Task<chttp::Response> {
			co_return co_await chttp::async_proxy(req, options, ctx.ring);
		});
	ScopedTestServer server{mw_config(), std::move(front)};
	for (std::string_view const path: {"/blocking/echo", "/async/echo"}) {
		for (std::string_view fields:
			 {"Authorization: Bearer first\r\nauthorization: Bearer second\r\n",
			  "Content-Type: text/plain\r\ncontent-type: application/x-www-form-urlencoded\r\n",
			  "Cookie: token=first\r\ncookie: token=second\r\n"}) {
			auto const response = http_get_on(server.port(), path, fields);
			CHECK(response.starts_with("HTTP/1.1 400"));
		}
	}
	CHECK(calls->load() == 0);
	for (std::string_view const path: {"/blocking/echo", "/async/echo"}) {
		CHECK(http_get_on(server.port(), path, "Authorization: Bearer only\r\n").starts_with("HTTP/1.1 200"));
	}
	CHECK(calls->load() == 2);
}

TEST_CASE(
	"proxy: blocking and asynchronous upstream requests suppress Proxy-Connection") {
	chttp::Router upstream;
	upstream.get("/headers", [](chttp::RequestView const &request) {
		return chttp::Response::text(
			std::format("{}|{}", request.headers.header_count("proxy-connection"), request.headers["x-end"]));
	});
	ScopedTestServer origin{mw_config(), std::move(upstream)};
	auto options =
		chttp::ProxyOptions{.upstream_host = "127.0.0.1", .upstream_port = origin.port(), .path_prefix = "/blocking"};
	chttp::Router router;
	router.get("/blocking/headers", [options](chttp::RequestView const &request) {
		return chttp::blocking_proxy(request, options);
	});
	options.path_prefix = "/async";
	router.add_context(
		"GET",
		"/async/headers",
		[options](chttp::RequestView const &request, chttp::RequestContext const &context)
			-> conflux::work::root::Task<chttp::Response> {
			co_return co_await chttp::async_proxy(request, options, context.ring);
		});
	ScopedTestServer front{mw_config(), std::move(router)};
	for (std::string_view const path: {"/blocking/headers", "/async/headers"}) {
		auto const response = http_get_on(
			front.port(),
			path,
			"Proxy-Connection: keep-alive\r\npRoXy-CoNnEcTiOn: close\r\nX-End: retained\r\n");
		CHECK(response.starts_with("HTTP/1.1 200 OK\r\n"));
		CHECK(extract_body(response) == "0|retained");
	}
}

TEST_CASE(
	"proxy: CORS middleware owns grants from blocking and asynchronous upstream responses") {
	chttp::Router upstream;
	upstream.get("/{path}", [](chttp::RequestView const &) {
		auto response = chttp::Response::text("upstream-body");
		response.headers = {
			{     "access-control-allow-origin",                     "*"},
			{     "Access-Control-Allow-Origin", "https://stale.example"},
			{"access-control-allow-credentials",                  "true"},
			{   "Access-Control-Expose-Headers",            "X-Upstream"},
			{    "Access-Control-Allow-Methods",                  "POST"},
			{    "Access-Control-Allow-Headers",            "X-Upstream"},
			{          "Access-Control-Max-Age",                   "600"},
			{							"Vary",       "Accept-Encoding"},
			{					  "X-Upstream",              "retained"}
        };
		response.set_cookie("upstream", "retained", "Path=/");
		return response;
	});
	ScopedTestServer source{mw_config(), std::move(upstream)};
	auto const options = chttp::ProxyOptions{.upstream_host = "127.0.0.1", .upstream_port = source.port()};
	chttp::Router front;
	front.use(chttp::cors_middleware({.allowed_origins = {"https://allowed.example"}}));
	front.set_work_pool(std::make_shared<conflux::work::WorkPool>(conflux::work::WorkPoolOptions{.threads = 1}));
	front.get("/blocking", [options](chttp::RequestView const &request) {
		return chttp::blocking_proxy(request, options);
	});
	front.add_context(
		"GET",
		"/async",
		[options](chttp::RequestView const &request, chttp::RequestContext const &context)
			-> conflux::work::root::Task<chttp::Response> {
			co_return co_await chttp::async_proxy(request, options, context.ring);
		});
	ScopedTestServer server{mw_config(), std::move(front)};
	HttpClient client;
	for (std::string_view const path: {"blocking", "async"}) {
		for (std::string_view const origin: {"https://allowed.example", "https://denied.example"}) {
			CAPTURE(path, origin);
			auto const response = client.blocking_send(
				chttp::ClientRequest::get(std::format("http://127.0.0.1:{}/{}", server.port(), path))
					.header("Origin", origin)
					.build());
			REQUIRE(response);
			REQUIRE(response->head.status == 200);
			CHECK(response->body == "upstream-body");
			CHECK(response->head.headers.header_value("x-upstream") == "retained");
			CHECK(response->head.set_cookies.size() == 1);
			CHECK(response->head.headers.header_value("vary").contains("Accept-Encoding"));
			CHECK(response->head.headers.header_value("vary").contains("Origin"));
			CHECK(
				response->head.headers.header_count("access-control-allow-origin")
				== (origin == "https://allowed.example" ? 1 : 0));
			if (origin == "https://allowed.example") {
				CHECK(response->head.headers.header_value("access-control-allow-origin") == origin);
			}
			for (auto const name: std::array<std::string_view, 5>{
					 "Access-Control-Allow-Credentials",
					 "Access-Control-Expose-Headers",
					 "Access-Control-Allow-Methods",
					 "Access-Control-Allow-Headers",
					 "Access-Control-Max-Age"}) {
				CHECK(response->head.headers.header_count(name) == 0);
			}
		}
	}
}

TEST_CASE(
	"proxy paths generate required zero lengths from empty and chunked requests",
	"[proxy][review-regression]") {
	constexpr std::array<std::string_view, 8>
		methods{"POST", "PUT", "PATCH", "GET", "HEAD", "DELETE", "OPTIONS", "post"};
	chttp::Router upstream;
	auto require_length = [](chttp::RequestView const &req) {
		bool const requires_length =
			!req.body.empty() || req.method == "POST" || req.method == "PUT" || req.method == "PATCH";
		auto const expected = requires_length ? std::format("{}", req.body.size()) : std::string{};
		if (req.headers.header_count("content-length") != (requires_length ? 1U : 0U)
			|| req.headers.header_value("content-length") != expected
			|| req.headers.header_count("transfer-encoding") != 0) {
			return chttp::Response::text("Length Required", 411);
		}
		auto response = chttp::Response::text(std::string{req.body});
		response.headers["X-Observed-Content-Length"] = requires_length ? expected : "absent";
		response.headers["X-Observed-Method"] = std::string{req.method};
		return response;
	};
	for (auto const method: methods) {
		upstream.add(method, "/length", require_length);
	}
	ScopedTestServer origin{mw_config(), std::move(upstream)};
	chttp::Router front;
	front.set_work_pool(std::make_shared<conflux::work::WorkPool>(conflux::work::WorkPoolOptions{.threads = 1}));
	for (auto const method: methods) {
		auto options = chttp::ProxyOptions{
			.upstream_host = "127.0.0.1",
			.upstream_port = origin.port(),
			.path_prefix = "/blocking"};
		front.add(method, "/blocking/length", [options](chttp::RequestView const &req) {
			return chttp::blocking_proxy(req, options);
		});
		options.path_prefix = "/async";
		front.add_context(
			method,
			"/async/length",
			[options](chttp::RequestView const &req, chttp::RequestContext const &ctx)
				-> conflux::work::root::Task<chttp::Response> {
				co_return co_await chttp::async_proxy(req, options, ctx.ring);
			});
	}
	ScopedTestServer server{mw_config(), std::move(front)};
	for (std::string_view const path: {"/blocking/length", "/async/length"}) {
		for (auto const method: methods) {
			for (std::string_view const framing: {"absent", "zero", "chunked-empty", "payload"}) {
				CAPTURE(path, method, framing);
				std::string const payload = framing == "payload" ? "payload" : "";
				std::string const fields = framing == "absent" ? "" :
										   framing == "chunked-empty" ?
																 "Transfer-Encoding: chunked\r\n" :
																 std::format("Content-Length: {}\r\n", payload.size());
				std::string const wire_body = framing == "chunked-empty" ? "0\r\n\r\n" : payload;
				LocalTcpClient client{server.port()};
				client.set_recv_timeout(std::chrono::seconds{5});
				auto const wire = std::format(
					"{} {} HTTP/1.1\r\nHost: localhost\r\n{}Connection: close\r\n\r\n{}",
					method,
					path,
					fields,
					wire_body);
				REQUIRE(static_cast<std::size_t>(client.send(wire)) == wire.size());
				auto const response = client.read_until_close();
				CHECK(response.starts_with("HTTP/1.1 200 OK\r\n"));
				bool const requires_length =
					!payload.empty() || method == "POST" || method == "PUT" || method == "PATCH";
				auto const expected = requires_length ? std::format("{}", payload.size()) : std::string{"absent"};
				CHECK(response.find(std::format("X-Observed-Content-Length: {}\r\n", expected)) != std::string::npos);
				CHECK(response.find(std::format("X-Observed-Method: {}\r\n", method)) != std::string::npos);
				CHECK(extract_body(response) == (method == "HEAD" ? std::string{} : payload));
			}
		}
	}
}
