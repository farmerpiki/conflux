#include <arpa/inet.h>
#include <catch2/catch_test_macros.hpp>
#include <netinet/in.h>
#if CONFLUX_HAS_TLS
	#include <openssl/ssl.h>
#endif
#include <sys/socket.h>
#include <unistd.h>

import std;
import conflux.net.config;
import conflux.net.http.client;
import conflux.net.http.response;
import conflux.net.http_server;
import conflux.net.router;
#if CONFLUX_HAS_TLS
import conflux.net.tls;
#endif
import conflux.tests.support;

using conflux::http::Config;
using conflux::http::HttpClient;
using conflux::http::HttpClientOptions;
using namespace conflux::tests;

#if CONFLUX_HAS_TLS
static_assert(!std::is_move_constructible_v<conflux::net_tls::TlsServerContext>);
static_assert(!std::is_move_assignable_v<conflux::net_tls::TlsServerContext>);
#endif

#if CONFLUX_HAS_TLS
TEST_CASE(
	"TLS: failed server construction releases captured handler resources") {
	bool factory = false;
	SECTION("throwing constructor") {}
	SECTION("result factory") {
		factory = true;
	}
	auto cfg = mw_config();
	cfg.cert_pem = "invalid certificate";
	cfg.key_pem = "invalid key";
	auto owned = std::make_shared<int>(1);
	std::weak_ptr<int> lifetime = owned;
	conflux::http::Router router;
	router.get("/ping", [owned](conflux::http::OwnedRequest const &) {
		return conflux::http::Response::text(std::to_string(*owned));
	});
	owned.reset();
	if (factory) {
		auto result = conflux::http::HttpServer::try_create(cfg, std::move(router));
		REQUIRE(!result);
	} else {
		CHECK_THROWS_AS(std::make_unique<conflux::http::HttpServer>(cfg, std::move(router)), std::exception);
	}
	CHECK(lifetime.expired());
}
#endif

namespace {
namespace chttp = conflux::http;

#if CONFLUX_HAS_TLS
std::uint16_t g_tls_port = 0;

struct TlsSocketPair {
	std::array<int, 2> sockets{-1, -1};
	TlsSocketPair() {
		if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets.data()) != 0) {
			throw std::system_error{errno, std::system_category(), "TLS test socketpair"};
		}
		timeval const timeout{.tv_sec = 3, .tv_usec = 0};
		for (int const fd: sockets) {
			if (::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0) {
				throw std::system_error{errno, std::system_category(), "TLS test receive timeout"};
			}
		}
	}
	~TlsSocketPair() {
		for (int const fd: sockets) {
			auto _ = ::close(fd);
		}
	}
	TlsSocketPair(TlsSocketPair const &) = delete;
	TlsSocketPair &operator =(TlsSocketPair const &) = delete;
};

struct TlsStaticRoot {
	std::string path;
	TlsStaticRoot() {
		path = std::format("/tmp/conflux_tls_static_{}", ::getpid());
		std::filesystem::create_directories(path);
		std::ofstream out{std::filesystem::path{path} / "large.txt", std::ios::binary};
		out << std::string(256UL * 1024, 'T');
	}
	~TlsStaticRoot() {
		std::error_code ec;
		std::filesystem::remove_all(path, ec);
	}
};

std::string const &tls_static_root() {
	static TlsStaticRoot root;
	return root.path;
}

void ensure_tls_server() {
	static std::once_flag flag;
	std::call_once(flag, [] {
		Config cfg = mw_config();
		configure_test_tls(cfg);

		conflux::http::Router router;
		router.get("/ping", [](conflux::http::OwnedRequest const &) {
			return conflux::http::Response::json(R"({"tls":true})");
		});
		router.get("/hello/{name}", [](conflux::http::OwnedRequest const &req) {
			return conflux::http::Response::text(std::format("hello {}", req.params["name"]));
		});
		router.post("/echo", [](conflux::http::OwnedRequest const &req) {
			return conflux::http::Response::text(req.body);
		});
		router.put("/put/{id}", [](conflux::http::OwnedRequest const &req) {
			return conflux::http::Response::json(std::format(R"({{"id":"{}"}})", req.params["id"]));
		});
		router.serve_static("/static", tls_static_root());
		router.get("/notfound-test", [](conflux::http::OwnedRequest const &) -> conflux::http::Response {
			return conflux::http::Response::not_found("notfound-test");
		});

		g_tls_port = start_mw_server(cfg, std::move(router));
	});
}

std::string tls_raw(
	std::uint16_t port,
	std::string_view raw_request) {
	conflux::net_tls::UniqueSslCtx const ctx{SSL_CTX_new(TLS_client_method())};
	SSL_CTX_set_verify(ctx.get(), SSL_VERIFY_NONE, nullptr);

	int const fd = ::socket(AF_INET, SOCK_STREAM, 0);
	sockaddr_in addr{};
	addr.sin_family = AF_INET;
	addr.sin_port = htons(port);
	::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
	::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));

	conflux::net_tls::UniqueSsl const ssl{SSL_new(ctx.get())};
	SSL_set_fd(ssl.get(), fd);
	SSL_connect(ssl.get());

	SSL_write(ssl.get(), raw_request.data(), static_cast<int>(raw_request.size()));

	std::string response;
	std::array<char, 4096> buf{};
	for (;;) {
		int const n = SSL_read(ssl.get(), buf.data(), static_cast<int>(buf.size()));
		if (n <= 0) {
			break;
		}
		response.append(buf.data(), static_cast<std::size_t>(n));
		auto hdr_end = response.find("\r\n\r\n");
		if (hdr_end == std::string::npos) {
			continue;
		}
		auto cl_pos = response.find("Content-Length: ");
		if (cl_pos == std::string::npos || cl_pos > hdr_end) {
			break;
		}
		cl_pos += 16;
		auto cl_end = response.find("\r\n", cl_pos);
		std::size_t body_len = 0;
		std::from_chars(response.data() + cl_pos, response.data() + cl_end, body_len);
		if (response.size() >= hdr_end + 4 + body_len) {
			break;
		}
	}

	SSL_shutdown(ssl.get());
	::close(fd);
	return response;
}

std::pair<std::string, std::string> tls_read_response(
	SSL *ssl,
	std::string &pending) {
	std::array<char, 4096> buf{};
	while (pending.find("\r\n\r\n") == std::string::npos) {
		int const n = SSL_read(ssl, buf.data(), static_cast<int>(buf.size()));
		if (n <= 0) {
			return {std::move(pending), {}};
		}
		pending.append(buf.data(), static_cast<std::size_t>(n));
	}
	auto const hdr_end = pending.find("\r\n\r\n");
	std::string headers = pending.substr(0, hdr_end + 4);
	pending.erase(0, hdr_end + 4);
	std::size_t body_len = 0;
	std::string_view const cl_name = "Content-Length: ";
	if (auto const cl_pos = headers.find(cl_name); cl_pos != std::string::npos) {
		auto const cl_start = cl_pos + cl_name.size();
		auto const cl_end = headers.find("\r\n", cl_start);
		auto const value = std::string_view{headers}.substr(cl_start, cl_end - cl_start);
		auto const _ = std::from_chars(value.data(), value.data() + value.size(), body_len);
	}
	while (pending.size() < body_len) {
		int const n = SSL_read(ssl, buf.data(), static_cast<int>(buf.size()));
		if (n <= 0) {
			break;
		}
		pending.append(buf.data(), static_cast<std::size_t>(n));
	}
	std::string body = pending.substr(0, body_len);
	pending.erase(0, std::min(pending.size(), body_len));
	return {std::move(headers), std::move(body)};
}

std::string tls_get(
	std::string_view path,
	std::string_view extra = "") {
	ensure_tls_server();
	return tls_raw(
		g_tls_port,
		std::format("GET {} HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n{}\r\n", path, extra));
}

std::string tls_post(
	std::string_view path,
	std::string_view body,
	std::string_view ct = "text/plain") {
	ensure_tls_server();
	return tls_raw(
		g_tls_port,
		std::format(
			"POST {} HTTP/1.1\r\nHost: localhost\r\nContent-Type: {}\r\n"
			"Content-Length: {}\r\nConnection: close\r\n\r\n{}",
			path,
			ct,
			body.size(),
			body));
}
#endif

} // namespace

#if CONFLUX_HAS_TLS
TEST_CASE(
	"TLS: blocking handshake enforces its deadline against a stalled peer") {
	conflux::net_tls::init_openssl_once();
	TlsSocketPair pair;
	std::jthread peer{[&] {
		std::this_thread::sleep_for(std::chrono::milliseconds{1500});
		auto _ = ::shutdown(pair.sockets[1], SHUT_RDWR);
	}};
	conflux::net_tls::TlsContext context;
	context.disable_verify();
	conflux::net_tls::TlsStream stream{context, pair.sockets[0]};
	auto const connected = stream.handshake_connect(1);
	auto const failure = errno;
	CHECK(!connected);
	CHECK(failure == ETIMEDOUT);
}

TEST_CASE(
	"TLS: blocking reads consume buffered plaintext before polling") {
	conflux::net_tls::init_openssl_once();
	auto const &[cert, key] = cached_test_cert();
	conflux::net_tls::TlsServerContext server_context{
		{.cert_pem = cert, .key_pem = key}
    };
	REQUIRE(SSL_CTX_set_max_proto_version(server_context.native_handle(), TLS1_2_VERSION) == 1);
	TlsSocketPair pair;
	std::atomic<bool> sent{false};
	std::jthread peer{[&](std::stop_token stop) {
		conflux::net_tls::UniqueSsl ssl{SSL_new(server_context.native_handle())};
		if (!ssl || SSL_set_fd(ssl.get(), pair.sockets[1]) != 1 || SSL_accept(ssl.get()) != 1) {
			return;
		}
		std::string const body(8192, 'T');
		sent.store(SSL_write(ssl.get(), body.data(), static_cast<int>(body.size())) == 8192, std::memory_order_release);
		while (!stop.stop_requested()) {
			std::this_thread::sleep_for(std::chrono::milliseconds{5});
		}
	}};
	conflux::net_tls::TlsContext context;
	context.disable_verify();
	conflux::net_tls::TlsStream stream{context, pair.sockets[0]};
	REQUIRE(stream.handshake_connect(2));
	std::string body;
	REQUIRE(stream.read_some(body, 1));
	CHECK(body.size() == 4096);
	CHECK(SSL_pending(stream.native_handle()) == 4096);
	REQUIRE(stream.read_some(body, 1));
	CHECK(body == std::string(8192, 'T'));
	peer.request_stop();
	peer.join();
	CHECK(sent.load(std::memory_order_acquire));
}

TEST_CASE(
	"TLS: GET returns JSON response") {
	auto resp = tls_get("/ping");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	auto hdr_end = resp.find("\r\n\r\n");
	REQUIRE(resp.substr(hdr_end + 4) == R"({"tls":true})");
}

TEST_CASE(
	"http client: HTTPS GET /ping returns parsed response") {
	ensure_tls_server();
	HttpClientOptions tls_opts{};
	tls_opts.verify_peer = false;
	HttpClient tls_client{std::move(tls_opts)};
	auto response = tls_client.blocking_send(
		chttp::ClientRequest::get(std::format("https://127.0.0.1:{}/ping", g_tls_port))
			.server_name("localhost")
			.build());
	REQUIRE(response);
	CHECK(response->head.status == 200);
	CHECK(std::string{response->head.headers["content-type"]}.find("application/json") != std::string::npos);
	CHECK(response->body == R"({"tls":true})");
}

TEST_CASE(
	"TLS: GET with path parameter") {
	auto resp = tls_get("/hello/world");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	auto hdr_end = resp.find("\r\n\r\n");
	REQUIRE(resp.substr(hdr_end + 4) == "hello world");
}

TEST_CASE(
	"TLS: POST body is echoed back") {
	auto resp = tls_post("/echo", "hello TLS");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	auto hdr_end = resp.find("\r\n\r\n");
	REQUIRE(resp.substr(hdr_end + 4) == "hello TLS");
}

TEST_CASE(
	"TLS: POST with binary-safe body") {
	std::string body(256, '\x00');
	for (int i = 0; i < 256; ++i) {
		body[static_cast<std::size_t>(i)] = static_cast<char>(i);
	}
	auto resp = tls_post("/echo", body, "application/octet-stream");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	auto hdr_end = resp.find("\r\n\r\n");
	REQUIRE(resp.substr(hdr_end + 4) == body);
}

TEST_CASE(
	"TLS: PUT with path param returns JSON") {
	ensure_tls_server();
	auto resp = tls_raw(
		g_tls_port,
		"PUT /put/42 HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
	REQUIRE(resp.starts_with("HTTP/1.1 200 OK"));
	auto hdr_end = resp.find("\r\n\r\n");
	REQUIRE(resp.substr(hdr_end + 4) == R"({"id":"42"})");
}

TEST_CASE(
	"TLS: unknown route returns 404") {
	auto resp = tls_get("/does-not-exist");
	REQUIRE(resp.starts_with("HTTP/1.1 404 Not Found"));
}

TEST_CASE(
	"TLS: pipelined requests on one connection both succeed") {
	ensure_tls_server();
	conflux::net_tls::UniqueSslCtx const ctx{SSL_CTX_new(TLS_client_method())};
	SSL_CTX_set_verify(ctx.get(), SSL_VERIFY_NONE, nullptr);

	int const fd = ::socket(AF_INET, SOCK_STREAM, 0);
	sockaddr_in addr{};
	addr.sin_family = AF_INET;
	addr.sin_port = htons(g_tls_port);
	::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
	REQUIRE(::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0);

	conflux::net_tls::UniqueSsl const ssl{SSL_new(ctx.get())};
	SSL_set_fd(ssl.get(), fd);
	REQUIRE(SSL_connect(ssl.get()) == 1);

	std::string_view const r1 = "GET /ping HTTP/1.1\r\nHost: localhost\r\n\r\n";
	std::string_view const r2 = "GET /hello/pipe HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
	SSL_write(ssl.get(), r1.data(), static_cast<int>(r1.size()));
	SSL_write(ssl.get(), r2.data(), static_cast<int>(r2.size()));

	auto read_one_tls = [&]() {
		std::string resp;
		std::array<char, 4096> buf{};
		while (true) {
			int const n = SSL_read(ssl.get(), buf.data(), static_cast<int>(buf.size()));
			if (n <= 0) {
				break;
			}
			resp.append(buf.data(), static_cast<std::size_t>(n));
			auto hdr_end = resp.find("\r\n\r\n");
			if (hdr_end == std::string::npos) {
				continue;
			}
			auto cl_pos = resp.find("Content-Length: ");
			if (cl_pos == std::string::npos || cl_pos > hdr_end) {
				break;
			}
			cl_pos += 16;
			auto cl_end = resp.find("\r\n", cl_pos);
			std::size_t body_len = 0;
			std::from_chars(resp.data() + cl_pos, resp.data() + cl_end, body_len);
			if (resp.size() >= hdr_end + 4 + body_len) {
				resp.resize(hdr_end + 4 + body_len);
				break;
			}
		}
		return resp;
	};

	auto resp1 = read_one_tls();
	auto resp2 = read_one_tls();

	SSL_shutdown(ssl.get());
	::close(fd);

	REQUIRE(resp1.starts_with("HTTP/1.1 200 OK"));
	auto h1 = resp1.find("\r\n\r\n");
	REQUIRE(resp1.substr(h1 + 4) == R"({"tls":true})");

	REQUIRE(resp2.starts_with("HTTP/1.1 200 OK"));
	auto h2 = resp2.find("\r\n\r\n");
	REQUIRE(resp2.substr(h2 + 4) == "hello pipe");
}

TEST_CASE(
	"TLS: mapped static response preserves pipelined follow-up request") {
	ensure_tls_server();
	conflux::net_tls::UniqueSslCtx const ctx{SSL_CTX_new(TLS_client_method())};
	SSL_CTX_set_verify(ctx.get(), SSL_VERIFY_NONE, nullptr);

	int const fd = ::socket(AF_INET, SOCK_STREAM, 0);
	sockaddr_in addr{};
	addr.sin_family = AF_INET;
	addr.sin_port = htons(g_tls_port);
	::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
	REQUIRE(::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0);

	conflux::net_tls::UniqueSsl const ssl{SSL_new(ctx.get())};
	SSL_set_fd(ssl.get(), fd);
	REQUIRE(SSL_connect(ssl.get()) == 1);

	std::string const request =
		"GET /static/large.txt HTTP/1.1\r\nHost: localhost\r\n\r\n"
		"GET /hello/tls-pipe HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
	REQUIRE(SSL_write(ssl.get(), request.data(), static_cast<int>(request.size())) == static_cast<int>(request.size()));

	std::string pending;
	auto [first_headers, first_body] = tls_read_response(ssl.get(), pending);
	auto [second_headers, second_body] = tls_read_response(ssl.get(), pending);

	SSL_shutdown(ssl.get());
	::close(fd);

	REQUIRE(first_headers.starts_with("HTTP/1.1 200 OK"));
	REQUIRE(first_headers.find("Content-Length: 262144\r\n") != std::string::npos);
	REQUIRE(first_body == std::string(256UL * 1024, 'T'));
	REQUIRE(second_headers.starts_with("HTTP/1.1 200 OK"));
	CHECK(second_body == "hello tls-pipe");
}

TEST_CASE(
	"same-port: HTTP and HTTPS on same port both serve correctly") {
	ensure_tls_server();
	auto plain_resp = http_get_on(g_tls_port, "/ping");
	REQUIRE(plain_resp.starts_with("HTTP/1.1 200 OK"));
	auto hdr_end = plain_resp.find("\r\n\r\n");
	REQUIRE(hdr_end != std::string::npos);
	REQUIRE(plain_resp.substr(hdr_end + 4) == R"({"tls":true})");

	auto tls_resp = tls_get("/ping");
	REQUIRE(tls_resp.starts_with("HTTP/1.1 200 OK"));
	auto tls_hdr_end = tls_resp.find("\r\n\r\n");
	REQUIRE(tls_hdr_end != std::string::npos);
	REQUIRE(tls_resp.substr(tls_hdr_end + 4) == R"({"tls":true})");
}

TEST_CASE(
	"TLS: WebSocket upgrade over TLS (wss://) works end-to-end") {
	Config cfg = mw_config();
	configure_test_tls(cfg);

	conflux::http::Router router;
	router.ws("/ws", [](conflux::http::OwnedRequest const &, conflux::http::WsConn &ws) {
		ws.start_keepalive(5);
		while (auto f = ws.recv()) {
			if (f->opcode == conflux::http::WsConn::Opcode::Text) {
				if (!ws.send_text(f->payload)) {
					break;
				}
			}
		}
	});

	ScopedTestServer srv{cfg, std::move(router)};
	std::uint16_t const wss_port = srv.port();

	conflux::net_tls::UniqueSslCtx const ctx{SSL_CTX_new(TLS_client_method())};
	SSL_CTX_set_verify(ctx.get(), SSL_VERIFY_NONE, nullptr);

	int const fd = ::socket(AF_INET, SOCK_STREAM, 0);
	REQUIRE(fd >= 0);
	sockaddr_in addr{};
	addr.sin_family = AF_INET;
	addr.sin_port = htons(wss_port);
	::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
	REQUIRE(::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0);

	conflux::net_tls::UniqueSsl const ssl{SSL_new(ctx.get())};
	SSL_set_fd(ssl.get(), fd);
	REQUIRE(SSL_connect(ssl.get()) == 1);

	std::string_view const upgrade =
		"GET /ws HTTP/1.1\r\n"
		"Host: localhost\r\n"
		"Upgrade: websocket\r\n"
		"Connection: Upgrade\r\n"
		"Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
		"Sec-WebSocket-Version: 13\r\n\r\n";
	REQUIRE(SSL_write(ssl.get(), upgrade.data(), static_cast<int>(upgrade.size())) > 0);

	std::string resp;
	std::array<char, 4096> buf{};
	for (;;) {
		int const n = SSL_read(ssl.get(), buf.data(), static_cast<int>(buf.size()));
		if (n <= 0) {
			break;
		}
		resp.append(buf.data(), static_cast<std::size_t>(n));
		if (resp.find("\r\n\r\n") != std::string::npos) {
			break;
		}
	}

	REQUIRE(resp.starts_with("HTTP/1.1 101 Switching Protocols\r\n"));
	REQUIRE(resp.find("Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=") != std::string::npos);

	std::string_view const payload = "hello";
	std::array<std::uint8_t, 4> mask_key{0xAB, 0xCD, 0xEF, 0x01};
	std::array<std::uint8_t, 2 + 4 + 5> frame_buf{};
	frame_buf[0] = 0x81U;
	frame_buf[1] = 0x80U | static_cast<std::uint8_t>(payload.size());
	frame_buf[2] = mask_key[0];
	frame_buf[3] = mask_key[1];
	frame_buf[4] = mask_key[2];
	frame_buf[5] = mask_key[3];
	for (std::size_t i = 0; i < payload.size(); ++i) {
		frame_buf[6 + i] = static_cast<std::uint8_t>(payload[i]) ^ mask_key[i & 3];
	}
	REQUIRE(SSL_write(ssl.get(), frame_buf.data(), static_cast<int>(frame_buf.size())) > 0);

	std::string pending = resp.substr(resp.find("\r\n\r\n") + 4);
	bool echoed = false;
	bool pinged = false;
	auto const echo_deadline = std::chrono::steady_clock::now() + std::chrono::seconds{3};
	while ((!echoed || !pinged) && std::chrono::steady_clock::now() < echo_deadline) {
		while (pending.size() >= 2) {
			auto const length = static_cast<unsigned char>(pending[1]);
			REQUIRE(length < 126);
			if (pending.size() < 2U + length) {
				break;
			}
			auto const opcode = static_cast<unsigned char>(pending[0]) & 0x0FU;
			if (opcode == 1) {
				CHECK(std::string_view{pending}.substr(2, length) == "hello");
				echoed = true;
			} else if (opcode == 9) {
				pinged = true;
			}
			pending.erase(0, 2U + length);
		}
		if (echoed && pinged) {
			break;
		}
		int const n = SSL_read(ssl.get(), buf.data(), static_cast<int>(buf.size()));
		REQUIRE(n > 0);
		pending.append(buf.data(), static_cast<std::size_t>(n));
	}
	CHECK(echoed);
	CHECK(pinged);

	std::array<std::uint8_t, 2 + 4 + 2> close_frame{};
	close_frame[0] = 0x88U;
	close_frame[1] = 0x82U;
	close_frame[2] = 0x11;
	close_frame[3] = 0x22;
	close_frame[4] = 0x33;
	close_frame[5] = 0x44;
	close_frame[6] = static_cast<std::uint8_t>(0x03U ^ 0x11U);
	close_frame[7] = static_cast<std::uint8_t>(0xE8U ^ 0x22U);
	SSL_write(ssl.get(), close_frame.data(), static_cast<int>(close_frame.size()));

	for (int i = 0; i < 10; ++i) {
		char drain[64]{};
		int const dr = SSL_read(ssl.get(), drain, sizeof(drain));
		if (dr <= 0) {
			break;
		}
	}

	::close(fd);

	srv.stop();
}

TEST_CASE(
	"TLS: WebSocket handler teardown releases its connection and notifies close once") {
	bool throws{};
	SECTION("return") {}
	SECTION("exception") {
		throws = true;
	}
	auto closed = std::make_shared<std::atomic<unsigned>>(0);
	conflux::http::Router router;
	router.ws("/ws", [closed, throws](conflux::http::OwnedRequest const &, conflux::http::WsConn &ws) {
		ws.on_close([closed] { closed->fetch_add(1); });
		ws.start_keepalive(1);
		if (throws) {
			throw std::runtime_error{"TLS WebSocket handler failure"};
		}
	});
	auto cfg = mw_config();
	configure_test_tls(cfg);
	ScopedTestServer server{cfg, std::move(router)};
	constexpr unsigned connections = 8;
	for (unsigned i = 0; i < connections; ++i) {
		auto const response = tls_raw(
			server.port(),
			"GET /ws HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: "
			"dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n");
		REQUIRE(response.starts_with("HTTP/1.1 101"));
	}
	REQUIRE(wait_until([&] { return closed->load() == connections; }, std::chrono::seconds{1}));
	auto const report = server.drain({.deadline = std::chrono::milliseconds{500}});
	CHECK_FALSE(report.deadline_hit);
	CHECK(report.forced_closed == 0);
	CHECK(report.streams_closed == 0);
}

TEST_CASE(
	"TLS: WebSocket handoff preserves complete and partial encrypted frames") {
	for (bool partial: {false, true}) {
		Config cfg = mw_config();
		configure_test_tls(cfg);
		conflux::http::Router router;
		router.ws("/ws", [](conflux::http::OwnedRequest const &, conflux::http::WsConn &ws) {
			if (auto frame = ws.recv()) {
				auto _ = ws.send_text(frame->payload);
			}
		});
		ScopedTestServer server{cfg, std::move(router)};
		int const fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
		REQUIRE(fd >= 0);
		struct SocketGuard {
			int fd;
			~SocketGuard() { auto _ = ::close(fd); }
		} const guard{fd};
		timeval const timeout{.tv_sec = 3, .tv_usec = 0};
		REQUIRE(::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
		sockaddr_in address{};
		address.sin_family = AF_INET;
		address.sin_port = htons(server.port());
		REQUIRE(::inet_pton(AF_INET, "127.0.0.1", &address.sin_addr) == 1);
		REQUIRE(::connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0);
		conflux::net_tls::UniqueSslCtx const context{SSL_CTX_new(TLS_client_method())};
		REQUIRE(context);
		SSL_CTX_set_verify(context.get(), SSL_VERIFY_NONE, nullptr);
		conflux::net_tls::UniqueSsl const ssl{SSL_new(context.get())};
		REQUIRE(ssl);
		REQUIRE(SSL_set_fd(ssl.get(), fd) == 1);
		REQUIRE(SSL_connect(ssl.get()) == 1);
		conflux::net_tls::UniqueBio output{BIO_new(BIO_s_mem())};
		REQUIRE(output);
		SSL_set0_wbio(ssl.get(), output.release());
		std::string_view const request =
			"GET /ws HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: "
			"dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
		REQUIRE(
			SSL_write(ssl.get(), request.data(), static_cast<int>(request.size())) == static_cast<int>(request.size()));
		auto const request_size = BIO_ctrl_pending(SSL_get_wbio(ssl.get()));
		std::array<unsigned char, 7> const frame{0x81, 0x81, 1, 2, 3, 4, static_cast<unsigned char>('x' ^ 1)};
		REQUIRE(SSL_write(ssl.get(), frame.data(), static_cast<int>(frame.size())) == static_cast<int>(frame.size()));
		char *data{};
		long const size = BIO_get_mem_data(SSL_get_wbio(ssl.get()), &data);
		REQUIRE(size > static_cast<long>(request_size));
		std::string const cipher{data, static_cast<std::size_t>(size)};
		conflux::net_tls::UniqueBio socket_output{BIO_new_socket(fd, BIO_NOCLOSE)};
		REQUIRE(socket_output);
		SSL_set0_wbio(ssl.get(), socket_output.release());
		auto send_cipher = [fd](std::string_view bytes) {
			while (!bytes.empty()) {
				auto const written = ::send(fd, bytes.data(), bytes.size(), MSG_NOSIGNAL);
				if (written < 0 && errno == EINTR) {
					continue;
				}
				REQUIRE(written > 0);
				bytes.remove_prefix(static_cast<std::size_t>(written));
			}
		};
		auto const first_size = partial ? request_size + 3 : cipher.size();
		send_cipher(std::string_view{cipher}.substr(0, first_size));
		std::string response;
		std::array<char, 1024> buffer{};
		while (response.find("\r\n\r\n") == std::string::npos) {
			int const count = SSL_read(ssl.get(), buffer.data(), static_cast<int>(buffer.size()));
			REQUIRE(count > 0);
			response.append(buffer.data(), static_cast<std::size_t>(count));
		}
		REQUIRE(response.starts_with("HTTP/1.1 101"));
		if (partial) {
			send_cipher(std::string_view{cipher}.substr(first_size));
		}
		auto const header_end = response.find("\r\n\r\n") + 4;
		std::string echoed = response.substr(header_end);
		while (echoed.size() < 3) {
			int const count = SSL_read(ssl.get(), buffer.data(), static_cast<int>(buffer.size()));
			REQUIRE(count > 0);
			echoed.append(buffer.data(), static_cast<std::size_t>(count));
		}
		REQUIRE(static_cast<unsigned char>(echoed[0]) == 0x81);
		REQUIRE(static_cast<unsigned char>(echoed[1]) == 1);
		REQUIRE(echoed[2] == 'x');
		server.stop();
	}
}

TEST_CASE(
	"TLS receive shutdown preserves HTTP/1 output only after a TLS 1.3 close notification") {
	int version = TLS1_3_VERSION;
	bool notify = true;
	SECTION("TLS 1.3 write-side close") {}
	SECTION("TLS 1.2 reciprocal close") {
		version = TLS1_2_VERSION;
	}
	SECTION("TLS 1.3 transport EOF without close notification") {
		notify = false;
	}
	auto pending = std::make_shared<conflux::http::DeferredResponse>();
	conflux::http::Router router;
	router.get("/first", [pending](conflux::http::OwnedRequest const &) {
		return conflux::http::Response::deferred(pending);
	});
	router.get("/second", [](conflux::http::OwnedRequest const &) { return conflux::http::Response::text("second"); });
	auto config = mw_config();
	configure_test_tls(config);
	ScopedTestServer server{config, std::move(router)};
	LocalTcpClient client{server.port()};
	timeval const timeout{.tv_sec = 3, .tv_usec = 0};
	REQUIRE(::setsockopt(client.fd(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
	conflux::net_tls::UniqueSslCtx const context{SSL_CTX_new(TLS_client_method())};
	REQUIRE(context);
	REQUIRE(SSL_CTX_set_min_proto_version(context.get(), version) == 1);
	REQUIRE(SSL_CTX_set_max_proto_version(context.get(), version) == 1);
	SSL_CTX_set_verify(context.get(), SSL_VERIFY_NONE, nullptr);
	conflux::net_tls::UniqueSsl const ssl{SSL_new(context.get())};
	REQUIRE(ssl);
	REQUIRE(SSL_set_fd(ssl.get(), client.fd()) == 1);
	REQUIRE(SSL_connect(ssl.get()) == 1);
	conflux::net_tls::UniqueBio output{BIO_new(BIO_s_mem())};
	REQUIRE(output);
	SSL_set0_wbio(ssl.get(), output.release());
	std::string_view const request =
		"GET /first HTTP/1.1\r\nHost: localhost\r\n\r\n"
		"GET /second HTTP/1.1\r\nHost: localhost\r\n\r\n";
	REQUIRE(SSL_write(ssl.get(), request.data(), static_cast<int>(request.size())) == static_cast<int>(request.size()));
	if (notify) {
		REQUIRE(SSL_shutdown(ssl.get()) == 0);
	}
	char *data{};
	long const size = BIO_get_mem_data(SSL_get_wbio(ssl.get()), &data);
	REQUIRE(size > 0);
	std::string const cipher{data, static_cast<std::size_t>(size)};
	auto socket_output = conflux::net_tls::socket_bio_no_sigpipe(client.fd());
	REQUIRE(socket_output);
	SSL_set0_wbio(ssl.get(), socket_output.release());
	std::string_view remaining{cipher};
	while (!remaining.empty()) {
		auto const count = client.send(remaining);
		if (count < 0 && errno == EINTR) {
			continue;
		}
		REQUIRE(count > 0);
		remaining.remove_prefix(static_cast<std::size_t>(count));
	}
	if (!notify) {
		REQUIRE(::shutdown(client.fd(), SHUT_WR) == 0);
	}
	std::jthread complete{[pending] {
		std::this_thread::sleep_for(std::chrono::milliseconds{100});
		pending->complete(conflux::http::Response::text("first"));
	}};
	std::string response;
	std::array<char, 4096> buffer{};
	int error{};
	for (;;) {
		int const count = SSL_read(ssl.get(), buffer.data(), static_cast<int>(buffer.size()));
		if (count <= 0) {
			error = SSL_get_error(ssl.get(), count);
			break;
		}
		response.append(buffer.data(), static_cast<std::size_t>(count));
	}
	if (notify) {
		CHECK(error == SSL_ERROR_ZERO_RETURN);
	} else {
		CHECK(error != SSL_ERROR_ZERO_RETURN);
	}
	if (notify && version == TLS1_3_VERSION) {
		REQUIRE(response.starts_with("HTTP/1.1 200 "));
		CHECK(response.find("\r\n\r\nfirstHTTP/1.1 200 ") != std::string::npos);
		CHECK(response.ends_with("\r\n\r\nsecond"));
	} else {
		CHECK(response.empty());
	}
}

#endif
