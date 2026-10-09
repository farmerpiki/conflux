// Plain TU — not a module unit.
#include <arpa/inet.h>
#include <cerrno>
#include <cstdlib>
#include <liburing.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <catch2/catch_test_macros.hpp>

import std;
import conflux.types;
import conflux.work;
import conflux.work.uring_executor;
import conflux.uring;
import conflux.uring.completion;
import conflux.socket_io;
import conflux.net.http.client;
import conflux.net.async_client;
import conflux.net.http.server_types;
import conflux.net.dns;
using namespace conflux::socket_io;

namespace {

namespace chttp = conflux::http;
namespace work = conflux::work;
namespace root = conflux::work::root;
using conflux::uring::CompletionTable;
using conflux::uring::CqeFlags;

constexpr std::uint64_t pack_ud(
	std::uint32_t slot,
	std::uint32_t gen) noexcept {
	return (static_cast<std::uint64_t>(gen) << 32U) | slot;
}

void dispatch_available(
	::io_uring &ring,
	CompletionTable &completions) {
	std::array<::io_uring_cqe *, 64> batch{};
	for (;;) {
		unsigned const n = ::io_uring_peek_batch_cqe(&ring, batch.data(), static_cast<unsigned>(batch.size()));
		if (n == 0) {
			break;
		}
		for (unsigned i = 0; i < n; ++i) {
			auto const *cqe = batch[static_cast<std::size_t>(i)];
			auto const ud = cqe->user_data;
			completions.dispatch(
				static_cast<std::uint32_t>(ud & 0xFFFFFFFFU),
				static_cast<std::uint32_t>(ud >> 32U),
				cqe->res,
				CqeFlags{cqe->flags});
		}
		::io_uring_cq_advance(&ring, n);
	}
}

void pump_once(
	::io_uring &ring,
	CompletionTable &completions,
	std::chrono::milliseconds wait = std::chrono::milliseconds{25}) {
	::io_uring_cqe *cqe = nullptr;
	auto const sec = std::chrono::duration_cast<std::chrono::seconds>(wait);
	__kernel_timespec ts{
		.tv_sec = sec.count(),
		.tv_nsec = std::chrono::duration_cast<std::chrono::nanoseconds>(wait - sec).count(),
	};
	int const rc = ::io_uring_submit_and_wait_timeout(&ring, &cqe, 1, &ts, nullptr);
	if (rc != -ETIME && rc != -EINTR && rc < 0) {
		throw std::runtime_error{std::format("io_uring_submit_and_wait_timeout failed: {}", rc)};
	}
	dispatch_available(ring, completions);
}

struct RingFixture {
	::io_uring ring{};
	CompletionTable completions{};
	SocketTaskRing task_ring;
	bool ring_ok{false};

	RingFixture()
		: task_ring{SocketRawRing{&ring}, completions, [](std::uint32_t s, std::uint32_t g) noexcept {
						return pack_ud(s, g);
					}} {}
	~RingFixture() {
		if (ring_ok) {
			::io_uring_queue_exit(&ring);
		}
	}
	RingFixture(RingFixture const &) = delete;
	RingFixture &operator =(RingFixture const &) = delete;

	static std::unique_ptr<RingFixture> make(
		unsigned entries = 128) {
		auto fx = std::make_unique<RingFixture>();
		if (::io_uring_queue_init(entries, &fx->ring, 0) < 0) {
			return {};
		}
		fx->ring_ok = true;
		return fx;
	}

	template<typename Pred>
	bool pump_until(
		Pred pred,
		std::chrono::milliseconds budget = std::chrono::seconds{3}) {
		auto const deadline = std::chrono::steady_clock::now() + budget;
		while (!pred()) {
			if (std::chrono::steady_clock::now() >= deadline) {
				return false;
			}
			pump_once(ring, completions);
		}
		return true;
	}

	template<typename T>
	root::Outcome<T> run_to_outcome(
		root::Task<T> task,
		std::chrono::milliseconds budget = std::chrono::seconds{5}) {
		struct Slot {
			std::atomic_flag done{};
			std::exception_ptr err{};
			std::optional<root::Outcome<T>> outcome{};
		};
		auto slot = std::make_shared<Slot>();
		auto jh = std::make_shared<root::TaskJoinHandle<T>>(root::into_join_handle(std::move(task)));
		jh->control().set_on_ready_or_run([slot, jh]() noexcept {
			try {
				slot->outcome.emplace(root::blocking_join(std::move(*jh)));
			} catch (...) { slot->err = std::current_exception(); }
			slot->done.test_and_set(std::memory_order_release);
		});
		auto const deadline = std::chrono::steady_clock::now() + budget;
		while (!slot->done.test(std::memory_order_acquire)) {
			if (std::chrono::steady_clock::now() >= deadline) {
				throw std::runtime_error{"async client e2e budget exhausted"};
			}
			pump_once(ring, completions);
		}
		if (slot->err) {
			std::rethrow_exception(slot->err);
		}
		return std::move(*slot->outcome);
	}
};

std::unique_ptr<RingFixture> require_ring_fixture() {
	auto fx = RingFixture::make();
	INFO("conflux async client cancellation tests require io_uring_queue_init");
	REQUIRE(fx != nullptr);
	return fx;
}

class ScriptedTcpServer {
public:
	enum class Mode : std::uint8_t {
		invalid_status,
		slow_request_reading,
		ok_response,
		idle_after_accept,
		idle_after_request,
		reset_during_headers,
		reset_during_content_length_body,
		reset_during_chunked_body,
		reset_during_eof_body,
		partial_body_then_idle,
		partial_chunked_body_then_idle,
		slow_content_length_body,
		eof_body,
		eof_partial_then_idle,
		split_length_with_surplus,
		head_metadata,
		not_modified_metadata,
		chunked_large_body,
		chunked_surplus,
		http10_conflicting_connection,
	};

	explicit ScriptedTcpServer(
		Mode mode,
		bool ipv6 = false)
		: mode_{mode} {
		listen_fd_ = ::socket(ipv6 ? AF_INET6 : AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
		if (listen_fd_ < 0) {
			throw std::runtime_error{"socket failed"};
		}
		int const one = 1;
		::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
		::sockaddr_storage sa{};
		auto const address_size = ipv6 ? sizeof(sockaddr_in6) : sizeof(sockaddr_in);
		if (ipv6) {
			auto &address = reinterpret_cast<sockaddr_in6 &>(sa);
			address.sin6_family = AF_INET6;
			address.sin6_addr = in6addr_loopback;
		} else {
			auto &address = reinterpret_cast<sockaddr_in &>(sa);
			address.sin_family = AF_INET;
			address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		}
		if (::bind(listen_fd_, reinterpret_cast<::sockaddr *>(&sa), static_cast<socklen_t>(address_size)) < 0) {
			throw std::runtime_error{"bind failed"};
		}
		if (::listen(listen_fd_, 1) < 0) {
			throw std::runtime_error{"listen failed"};
		}
		::sockaddr_storage bound{};
		socklen_t len = sizeof(bound);
		if (::getsockname(listen_fd_, reinterpret_cast<::sockaddr *>(&bound), &len) < 0) {
			throw std::runtime_error{"getsockname failed"};
		}
		port_ = ntohs(
			ipv6 ? reinterpret_cast<sockaddr_in6 const &>(bound).sin6_port :
				   reinterpret_cast<sockaddr_in const &>(bound).sin_port);
		thread_ = std::jthread{[this](std::stop_token st) { run(st); }};
	}
	~ScriptedTcpServer() {
		thread_.request_stop();
		if (client_fd_.load(std::memory_order_acquire) >= 0) {
			::shutdown(client_fd_.load(std::memory_order_relaxed), SHUT_RDWR);
		}
		if (listen_fd_ >= 0) {
			::shutdown(listen_fd_, SHUT_RDWR);
			::close(listen_fd_);
		}
	}
	ScriptedTcpServer(ScriptedTcpServer const &) = delete;
	ScriptedTcpServer &operator =(ScriptedTcpServer const &) = delete;

	[[nodiscard]] bool disconnect() noexcept {
		auto const fd = client_fd_.load(std::memory_order_acquire);
		return fd >= 0 && ::shutdown(fd, SHUT_RDWR) == 0;
	}
	[[nodiscard]] std::uint16_t port() const noexcept { return port_; }
	[[nodiscard]] bool accepted() const noexcept { return accepted_.load(std::memory_order_acquire); }
	[[nodiscard]] bool request_seen() const noexcept { return request_seen_.load(std::memory_order_acquire); }
	[[nodiscard]] bool peer_closed() const noexcept { return peer_closed_.load(std::memory_order_acquire); }
	[[nodiscard]] bool body_started() const noexcept { return body_started_.load(std::memory_order_acquire); }

private:
	void run(
		std::stop_token st) noexcept {
		::timeval tv{.tv_sec = 0, .tv_usec = 20000};
		::setsockopt(listen_fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		int fd = -1;
		while (!st.stop_requested()) {
			fd = ::accept(listen_fd_, nullptr, nullptr);
			if (fd >= 0) {
				break;
			}
		}
		if (fd < 0) {
			return;
		}
		client_fd_.store(fd, std::memory_order_release);
		int rcv = mode_ == Mode::slow_request_reading ? 128 * 1024 : 1024;
		::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof(rcv));
		accepted_.store(true, std::memory_order_release);

		if (mode_ == Mode::idle_after_accept) {
			idle(st);
			::close(fd);
			return;
		}

		std::string req;
		std::array<char, 4096> buf{};
		while (!st.stop_requested() && req.find("\r\n\r\n") == std::string::npos) {
			ssize_t const n = ::recv(fd, buf.data(), buf.size(), 0);
			if (n > 0) {
				req.append(buf.data(), static_cast<std::size_t>(n));
				continue;
			}
			if (n == 0) {
				::close(fd);
				return;
			}
			if (errno != EAGAIN
				&& errno != EINTR
#if EWOULDBLOCK != EAGAIN
				&& errno != EWOULDBLOCK
#endif
			) {
				::close(fd);
				return;
			}
		}
		request_seen_.store(true, std::memory_order_release);

		if (mode_ == Mode::reset_during_headers
			|| mode_ == Mode::reset_during_content_length_body
			|| mode_ == Mode::reset_during_chunked_body
			|| mode_ == Mode::reset_during_eof_body) {
			std::string_view wire{};
			switch (mode_) {
			case Mode::reset_during_headers: wire = "HTTP/1.1 200 OK\r\nContent-Length:"; break;
			case Mode::reset_during_content_length_body:
				wire = "HTTP/1.1 200 OK\r\nContent-Length: 8\r\nConnection: close\r\n\r\nab";
				break;
			case Mode::reset_during_chunked_body:
				wire = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n8\r\nab";
				break;
			case Mode::reset_during_eof_body: wire = "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\nab"; break;
			default                         : break;
			}
			if (!send_all(fd, wire)) {
				std::println("reset peer response send failed: {}", errno);
			}
			linger const reset{.l_onoff = 1, .l_linger = 0};
			bool const reset_configured = ::setsockopt(fd, SOL_SOCKET, SO_LINGER, &reset, sizeof(reset)) == 0;
			if (!reset_configured) {
				std::println("reset peer SO_LINGER failed: {}", errno);
			}
			client_fd_.store(-1, std::memory_order_release);
			if (::close(fd) == 0) {
				peer_closed_.store(reset_configured, std::memory_order_release);
			} else {
				std::println("reset peer close failed: {}", errno);
			}
			return;
		}

		if (mode_ == Mode::slow_request_reading) {
			while (!st.stop_requested()) {
				auto const received = ::recv(fd, buf.data(), buf.size(), 0);
				if (received > 0) {
					body_started_.store(true, std::memory_order_release);
					std::this_thread::sleep_for(std::chrono::milliseconds{3});
					continue;
				}
				if (received < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
					continue;
				}
				break;
			}
			client_fd_.store(-1, std::memory_order_release);
			if (::close(fd) < 0) {
				std::println("slow request reader close failed: {}", errno);
			}
			return;
		}
		if (mode_ == Mode::invalid_status) {
			auto const _ = send_all(fd, "HTTP/1.1 999 Invalid\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
			client_fd_.store(-1, std::memory_order_release);
			if (::close(fd) < 0) {
				std::println("invalid-status server close failed: {}", errno);
			}
			return;
		}
		if (mode_ == Mode::chunked_surplus || mode_ == Mode::http10_conflicting_connection) {
			auto const sent = send_all(
				fd,
				mode_ == Mode::http10_conflicting_connection ?
					"HTTP/1.0 200 OK\r\nContent-Length: 2\r\nConnection: keep-alive\r\nConnection: close\r\n\r\nok" :
					"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nConnection: "
					"keep-alive\r\n\r\n2\r\nok\r\n0\r\n\r\nEXTRA");
			if (sent) {
				char byte{};
				while (!st.stop_requested()) {
					auto const n = ::recv(fd, &byte, 1, 0);
					if (n == 0) {
						peer_closed_.store(true, std::memory_order_release);
						break;
					}
					if (n < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
						break;
					}
				}
			}
			client_fd_.store(-1, std::memory_order_release);
			auto const _ = ::close(fd);
			return;
		}
		if (mode_ == Mode::chunked_large_body) {
			auto _ = send_all(fd, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n");
			std::string const chunk = "1000\r\n" + std::string(4096, 'c') + "\r\n";
			for (int i = 0; i < 1280 && !st.stop_requested(); ++i) {
				if (!send_all(fd, chunk)) {
					break;
				}
			}
			_ = send_all(fd, "0\r\n\r\n");
			::close(fd);
			return;
		}
		if (mode_ == Mode::eof_body) {
			auto _ = send_all(fd, "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n" + std::string(100, 'x'));
			::close(fd);
			return;
		}
		if (mode_ == Mode::head_metadata || mode_ == Mode::not_modified_metadata) {
			auto _ = send_all(
				fd,
				mode_ == Mode::head_metadata ?
					"HTTP/1.1 200 OK\r\nContent-Length: 100\r\nConnection: close\r\n\r\n" :
					"HTTP/1.1 304 Not Modified\r\nContent-Length: 100\r\nConnection: close\r\n\r\n");
			::close(fd);
			return;
		}
		if (mode_ == Mode::split_length_with_surplus) {
			auto _ = send_all(fd, "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\n");
			std::this_thread::sleep_for(std::chrono::milliseconds{50});
			_ = send_all(fd, "okEXTRA");
			::close(fd);
			return;
		}
		if (mode_ == Mode::eof_partial_then_idle) {
			auto _ = send_all(fd, "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\npart");
			body_started_.store(true, std::memory_order_release);
		}
		if (mode_ == Mode::ok_response) {
			auto _ = send_all(fd, "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok");
			::close(fd);
			return;
		}
		if (mode_ == Mode::partial_body_then_idle) {
			std::string_view wire = "HTTP/1.1 200 OK\r\nContent-Length: 8\r\nConnection: close\r\n\r\nab";
			auto _ = send_all(fd, wire);
			body_started_.store(true, std::memory_order_release);
		}
		if (mode_ == Mode::partial_chunked_body_then_idle) {
			auto const sent =
				send_all(fd, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n8\r\nab");
			if (!sent) {
				std::println("partial chunked response send failed: {}", errno);
			}
			body_started_.store(sent, std::memory_order_release);
		}
		if (mode_ == Mode::slow_content_length_body) {
			auto _ = send_all(fd, "HTTP/1.1 200 OK\r\nContent-Length: 3\r\nConnection: close\r\n\r\na");
			body_started_.store(true, std::memory_order_release);
			std::this_thread::sleep_for(std::chrono::milliseconds{50});
			if (!st.stop_requested()) {
				_ = send_all(fd, "b");
			}
			std::this_thread::sleep_for(std::chrono::milliseconds{50});
			if (!st.stop_requested()) {
				_ = send_all(fd, "c");
			}
		}
		idle(st);
		::close(fd);
	}

	static bool send_all(
		int fd,
		std::string_view wire) noexcept {
		while (!wire.empty()) {
			ssize_t const n = ::send(fd, wire.data(), wire.size(), MSG_NOSIGNAL);
			if (n > 0) {
				wire.remove_prefix(static_cast<std::size_t>(n));
				continue;
			}
			if (n < 0 && errno == EINTR) {
				continue;
			}
			return false;
		}
		return true;
	}

	static void idle(
		std::stop_token st) noexcept {
		while (!st.stop_requested()) {
			std::this_thread::sleep_for(std::chrono::milliseconds{20});
		}
	}

	Mode mode_{};
	int listen_fd_{-1};
	std::uint16_t port_{0};
	std::atomic<int> client_fd_{-1};
	std::atomic_bool accepted_{false};
	std::atomic_bool request_seen_{false};
	std::atomic_bool body_started_{false};
	std::atomic_bool peer_closed_{false};
	std::jthread thread_{};
};

chttp::HttpClient make_client(
	std::chrono::milliseconds timeout) {
	chttp::HttpTimeouts timeouts{};
	timeouts.resolve = timeout;
	timeouts.connect = timeout;
	timeouts.tls = timeout;
	timeouts.write = timeout;
	timeouts.first_byte = timeout;
	timeouts.between_bytes = timeout;
	chttp::HttpClientOptions opts{};
	opts.default_timeouts = timeouts;
	opts.max_body_bytes = 128 * 1024 * 1024;
	opts.max_buffered_bytes = 128 * 1024 * 1024;
	return chttp::HttpClient{std::move(opts)};
}

[[nodiscard]] chttp::ClientRequest get_request(
	std::uint16_t port,
	std::chrono::milliseconds timeout = std::chrono::seconds{5}) {
	chttp::HttpTimeouts timeouts{};
	timeouts.resolve = timeout;
	timeouts.connect = timeout;
	timeouts.tls = timeout;
	timeouts.write = timeout;
	timeouts.first_byte = timeout;
	timeouts.between_bytes = timeout;
	return chttp::ClientRequest::get(std::format("http://127.0.0.1:{}/", port)).timeouts(timeouts).build();
}

} // namespace

TEST_CASE(
	"http async client: async_blocking_send handles rvalue request without caller ring",
	"[http][client][async_blocking][uring]") {
	ScriptedTcpServer server{ScriptedTcpServer::Mode::ok_response};
	auto client = make_client(std::chrono::seconds{5});
	auto result = chttp::async_blocking_send(client, get_request(server.port()));
	REQUIRE(result.has_value());
	CHECK(result->head.status == 200);
	CHECK(result->body == "ok");
}

TEST_CASE(
	"http async client: async_blocking_send handles lvalue request without caller ring",
	"[http][client][async_blocking][uring]") {
	ScriptedTcpServer server{ScriptedTcpServer::Mode::ok_response};
	auto client = make_client(std::chrono::seconds{5});
	auto req = get_request(server.port());
	auto result = chttp::async_blocking_send(client, req);
	REQUIRE(result.has_value());
	CHECK(result->head.status == 200);
	CHECK(result->body == "ok");
}

TEST_CASE(
	"http async client: async_blocking_send reports invalid ring init as ClientResult",
	"[http][client][async_blocking][uring]") {
	auto client = make_client(std::chrono::seconds{5});
	auto result = chttp::async_blocking_send(
		client,
		chttp::ClientRequest::get("http://127.0.0.1:9/"),
		chttp::AsyncClientRunOptions{.ring_entries = 0});
	REQUIRE_FALSE(result.has_value());
	CHECK(result.error().kind == chttp::HttpErrorKind::protocol);
	CHECK(result.error().phase == chttp::HttpPhase::connect);
	CHECK(result.error().os_errno == EINVAL);
	CHECK(result.error().message.find("io_uring_queue_init") != std::string::npos);
}

TEST_CASE(
	"http async client: async_send runs on generic uring executor",
	"[http][client][async][uring_executor]") {
	ScriptedTcpServer server{ScriptedTcpServer::Mode::ok_response};
	auto client = make_client(std::chrono::seconds{5});
	auto exec = work::try_make_uring_executor();
	if (!exec) {
		SKIP(std::format("io_uring executor unavailable: {}", exec.error().message()));
	}
	auto result = work::sync_wait(chttp::async_send(client, **exec, get_request(server.port())));
	REQUIRE(result.has_value());
	CHECK(result->head.status == 200);
	CHECK(result->body == "ok");
}

TEST_CASE(
	"http async client: cancellation before connect completion is terminal",
	"[http][client][cancel][connect][uring]") {
	auto fx = require_ring_fixture();
	auto client = make_client(std::chrono::seconds{5});
	auto req = get_request(9, std::chrono::seconds{5});
	auto task = chttp::async_send(client, fx->task_ring, req);
	task.cancel();
	try {
		auto out = fx->run_to_outcome(std::move(task));
		CHECK(out.is_cancelled());
	} catch (root::CancelledError const &) { SUCCEED(); }
}

TEST_CASE(
	"http async client: cancellation reaches pending request write or response wait",
	"[http][client][cancel][write][uring]") {
	auto fx = require_ring_fixture();
	ScriptedTcpServer server{ScriptedTcpServer::Mode::idle_after_accept};
	auto client = make_client(std::chrono::seconds{10});
	std::string body(32 * 1024 * 1024, 'x');
	auto req = chttp::ClientRequest::post(std::format("http://127.0.0.1:{}/upload", server.port()))
				   .header("Content-Type", "application/octet-stream")
				   .body(body)
				   .build();
	auto task = chttp::async_send(client, fx->task_ring, req);
	REQUIRE(fx->pump_until([&] { return server.accepted(); }));
	for (int i = 0; i < 4; ++i) {
		pump_once(fx->ring, fx->completions);
	}
	task.cancel();
	auto out = fx->run_to_outcome(std::move(task), std::chrono::seconds{10});
	CHECK(out.is_cancelled());
}

TEST_CASE(
	"http async client: receive diagnostics preserve peer resets in headers and every body framing",
	"[http][client][read][uring]") {
	auto fx = require_ring_fixture();
	for (auto const mode:
		 {ScriptedTcpServer::Mode::reset_during_headers,
		  ScriptedTcpServer::Mode::reset_during_content_length_body,
		  ScriptedTcpServer::Mode::reset_during_chunked_body,
		  ScriptedTcpServer::Mode::reset_during_eof_body}) {
		CAPTURE(static_cast<int>(mode));
		ScriptedTcpServer server{mode};
		auto client = make_client(std::chrono::seconds{5});
		auto const request = get_request(server.port());
		auto task = chttp::async_send(client, fx->task_ring, request);
		auto outcome = fx->run_to_outcome(std::move(task));
		REQUIRE(outcome.is_success());
		auto const result = std::move(outcome).success().value;
		REQUIRE_FALSE(result.has_value());
		REQUIRE(fx->pump_until([&] { return server.peer_closed(); }));
		CHECK(result.error().kind == chttp::HttpErrorKind::read);
		CHECK(
			result.error().phase
			== (mode == ScriptedTcpServer::Mode::reset_during_headers ? chttp::HttpPhase::first_byte :
																		chttp::HttpPhase::between_bytes));
		CHECK(result.error().os_errno == ECONNRESET);
		CHECK_FALSE(result.error().message.contains("timed out"));
		CHECK(result.error().message.contains(std::generic_category().message(ECONNRESET)));
		CHECK(result.error().message.starts_with(
			mode == ScriptedTcpServer::Mode::reset_during_headers      ? "failed to receive response headers:" :
			mode == ScriptedTcpServer::Mode::reset_during_chunked_body ? "failed to receive chunked body:" :
																		 "failed to receive body:"));
	}
}

TEST_CASE(
	"http async client: receive diagnostics retain timeout wording for every body framing",
	"[http][client][timeout][body][uring]") {
	auto fx = require_ring_fixture();
	for (auto const mode:
		 {ScriptedTcpServer::Mode::partial_body_then_idle,
		  ScriptedTcpServer::Mode::partial_chunked_body_then_idle,
		  ScriptedTcpServer::Mode::eof_partial_then_idle}) {
		CAPTURE(static_cast<int>(mode));
		ScriptedTcpServer server{mode};
		auto client = make_client(std::chrono::milliseconds{75});
		auto const request = get_request(server.port(), std::chrono::milliseconds{75});
		auto task = chttp::async_send(client, fx->task_ring, request);
		auto outcome = fx->run_to_outcome(std::move(task));
		REQUIRE(outcome.is_success());
		auto const result = std::move(outcome).success().value;
		REQUIRE_FALSE(result.has_value());
		CHECK(result.error().kind == chttp::HttpErrorKind::read);
		CHECK(result.error().phase == chttp::HttpPhase::between_bytes);
		CHECK(result.error().os_errno == ETIMEDOUT);
		CHECK(
			result.error().message
			== (mode == ScriptedTcpServer::Mode::partial_chunked_body_then_idle ? "timed out receiving chunked body" :
																				  "timed out receiving body"));
	}
}

TEST_CASE(
	"http async client: first-byte timeout reports response-header phase",
	"[http][client][timeout][headers][uring]") {
	auto fx = require_ring_fixture();
	ScriptedTcpServer server{ScriptedTcpServer::Mode::idle_after_request};
	auto client = make_client(std::chrono::milliseconds{75});
	auto req = get_request(server.port(), std::chrono::milliseconds{75});
	auto task = chttp::async_send(client, fx->task_ring, req);
	auto out = fx->run_to_outcome(std::move(task), std::chrono::seconds{5});
	REQUIRE(out.is_success());
	auto result = std::move(out).success().value;
	REQUIRE_FALSE(result.has_value());
	CHECK(result.error().kind == chttp::HttpErrorKind::read);
	CHECK(result.error().phase == chttp::HttpPhase::first_byte);
	CHECK(result.error().os_errno == ETIMEDOUT);
	CHECK(result.error().message == "timed out waiting for response headers");
}

TEST_CASE(
	"http async client: cancellation while waiting for response headers is terminal",
	"[http][client][cancel][headers][uring]") {
	auto fx = require_ring_fixture();
	ScriptedTcpServer server{ScriptedTcpServer::Mode::idle_after_request};
	auto client = make_client(std::chrono::seconds{10});
	auto req = get_request(server.port(), std::chrono::seconds{10});
	auto task = chttp::async_send(client, fx->task_ring, req);
	REQUIRE(fx->pump_until([&] { return server.request_seen(); }));
	task.cancel();
	auto out = fx->run_to_outcome(std::move(task), std::chrono::seconds{10});
	CHECK(out.is_cancelled());
}

TEST_CASE(
	"http async client: between-bytes timeout reports response-body phase",
	"[http][client][timeout][body][uring]") {
	auto fx = require_ring_fixture();
	ScriptedTcpServer server{ScriptedTcpServer::Mode::partial_body_then_idle};
	auto client = make_client(std::chrono::milliseconds{75});
	auto req = get_request(server.port(), std::chrono::milliseconds{75});
	auto task = chttp::async_send(client, fx->task_ring, req);
	auto out = fx->run_to_outcome(std::move(task), std::chrono::seconds{5});
	REQUIRE(out.is_success());
	auto result = std::move(out).success().value;
	REQUIRE_FALSE(result.has_value());
	CHECK(result.error().kind == chttp::HttpErrorKind::read);
	CHECK(result.error().phase == chttp::HttpPhase::between_bytes);
}

TEST_CASE(
	"http async client: body timeout is not extended by slow fragments",
	"[http][client][timeout][body][uring]") {
	auto fx = require_ring_fixture();
	ScriptedTcpServer server{ScriptedTcpServer::Mode::slow_content_length_body};
	auto client = make_client(std::chrono::milliseconds{75});
	auto req = get_request(server.port(), std::chrono::milliseconds{75});
	auto task = chttp::async_send(client, fx->task_ring, req);
	auto out = fx->run_to_outcome(std::move(task), std::chrono::seconds{5});
	REQUIRE(out.is_success());
	auto result = std::move(out).success().value;
	REQUIRE_FALSE(result.has_value());
	CHECK(result.error().kind == chttp::HttpErrorKind::read);
	CHECK(result.error().phase == chttp::HttpPhase::between_bytes);
}

TEST_CASE(
	"http async client: cancellation while waiting for response body is terminal",
	"[http][client][cancel][body][uring]") {
	auto fx = require_ring_fixture();
	ScriptedTcpServer server{ScriptedTcpServer::Mode::partial_body_then_idle};
	auto client = make_client(std::chrono::seconds{10});
	auto req = get_request(server.port(), std::chrono::seconds{10});
	auto task = chttp::async_send(client, fx->task_ring, req);
	REQUIRE(fx->pump_until([&] { return server.body_started(); }));
	task.cancel();
	auto out = fx->run_to_outcome(std::move(task), std::chrono::seconds{10});
	CHECK(out.is_cancelled());
}

TEST_CASE(
	"http client: body framing and metadata limits agree across transports",
	"[http][client][uring]") {
	for (bool const asynchronous: {false, true}) {
		for (auto const mode:
			 {ScriptedTcpServer::Mode::eof_body,
			  ScriptedTcpServer::Mode::split_length_with_surplus,
			  ScriptedTcpServer::Mode::head_metadata,
			  ScriptedTcpServer::Mode::not_modified_metadata}) {
			CAPTURE(asynchronous, static_cast<int>(mode));
			ScriptedTcpServer server{mode};
			chttp::HttpClientOptions opts{};
			opts.max_body_bytes = 10;
			chttp::HttpClient client{opts};
			auto const url = std::format("http://127.0.0.1:{}/", server.port());
			auto request = mode == ScriptedTcpServer::Mode::head_metadata ? chttp::ClientRequest::head(url).build() :
																			chttp::ClientRequest::get(url).build();
			auto response = asynchronous ? chttp::async_blocking_send(client, request) : client.blocking_send(request);
			if (mode == ScriptedTcpServer::Mode::eof_body) {
				REQUIRE(!response);
				CHECK(response.error().kind == chttp::HttpErrorKind::body_too_large);
				CHECK(response.error().phase == chttp::HttpPhase::between_bytes);
				CHECK(response.error().os_errno == 0);
			} else {
				REQUIRE(response);
				CHECK(response->body == (mode == ScriptedTcpServer::Mode::split_length_with_surplus ? "ok" : ""));
			}
		}
	}
}

TEST_CASE(
	"http client: EOF-delimited responses require a clean close",
	"[http][client][timeout]") {
	for (bool const streaming: {false, true}) {
		CAPTURE(streaming);
		ScriptedTcpServer server{ScriptedTcpServer::Mode::eof_partial_then_idle};
		auto client = make_client(std::chrono::seconds{1});
		auto const request = get_request(server.port(), std::chrono::seconds{1});
		if (streaming) {
			std::string received;
			auto response = client.blocking_send_streaming(request, [&](std::string_view chunk) {
				received += chunk;
				return true;
			});
			REQUIRE(!response);
			CHECK(response.error().kind == chttp::HttpErrorKind::timeout);
			CHECK(response.error().phase == chttp::HttpPhase::between_bytes);
			CHECK(received == "part");
		} else {
			auto response = client.blocking_send(request);
			REQUIRE(!response);
			CHECK(response.error().kind == chttp::HttpErrorKind::timeout);
			CHECK(response.error().phase == chttp::HttpPhase::between_bytes);
		}
	}
}

TEST_CASE(
	"http client: IPv6 literal URLs connect across transports",
	"[http][client][ipv6][uring]") {
	for (bool const asynchronous: {false, true}) {
		CAPTURE(asynchronous);
		ScriptedTcpServer server{ScriptedTcpServer::Mode::ok_response, true};
		auto client = make_client(std::chrono::seconds{2});
		auto const request = chttp::ClientRequest::get(std::format("http://[::1]:{}/", server.port())).build();
		auto response = asynchronous ? chttp::async_blocking_send(client, request) : client.blocking_send(request);
		REQUIRE(response);
		CHECK(response->body == "ok");
	}
}

TEST_CASE(
	"http client: chunked bodies exceed the transient buffering cap across transports",
	"[http][client][uring]") {
	for (bool const asynchronous: {false, true}) {
		CAPTURE(asynchronous);
		ScriptedTcpServer server{ScriptedTcpServer::Mode::chunked_large_body};
		chttp::HttpClient client;
		auto const request = get_request(server.port());
		auto response = asynchronous ? chttp::async_blocking_send(client, request) : client.blocking_send(request);
		REQUIRE(response);
		CHECK(response->body == std::string(5 * 1024 * 1024, 'c'));
		CHECK(
			response->telemetry.bytes_received
			== std::string_view{"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n"}.size()
				   + 1280 * 4104
				   + 5);
	}
}

TEST_CASE(
	"http async client: configured resolver failure does not fall back to system DNS",
	"[http][client][async][dns]") {
	auto fx = RingFixture::make();
	REQUIRE(fx);
	conflux::net::dns::ResolverOptions resolver_opts{};
	resolver_opts.resolv_conf = "/dev/null";
	resolver_opts.enable_etc_hosts = false;
	conflux::net::dns::Resolver resolver{&fx->ring, &fx->completions, pack_ud, resolver_opts};
	chttp::HttpClientOptions opts{};
	opts.resolver = &resolver;
	chttp::HttpClient client{opts};
	auto request = chttp::ClientRequest::get("http://localhost:1/").build();
	auto outcome = fx->run_to_outcome(chttp::async_send(client, fx->task_ring, request));
	REQUIRE(outcome.is_success());
	auto result = std::move(outcome).success().value;
	REQUIRE_FALSE(result.has_value());
	CHECK(result.error().kind == chttp::HttpErrorKind::dns);
}

TEST_CASE(
	"http client: EOF wire-byte accounting agrees across transports",
	"[http][client][uring]") {
	for (bool asynchronous: {false, true}) {
		ScriptedTcpServer server{ScriptedTcpServer::Mode::eof_body};
		chttp::HttpClient client;
		auto request = get_request(server.port());
		auto response = asynchronous ? chttp::async_blocking_send(client, request) : client.blocking_send(request);
		REQUIRE(response);
		CHECK(
			response->telemetry.bytes_received
			== std::string_view{"HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n"}.size() + 100);
	}
}

TEST_CASE(
	"http async client: thread-backed DNS preserves caller ring ownership",
	"[http][client][async][dns]") {
	ScriptedTcpServer server{ScriptedTcpServer::Mode::ok_response};
	conflux::work::WorkPool pool{{.threads = 1}};
	conflux::net::dns::ResolverOptions dns_opts{};
	dns_opts.enable_etc_hosts = false;
	conflux::net::dns::Resolver resolver{pool, dns_opts};
	chttp::HttpClientOptions opts{};
	opts.resolver = &resolver;
	chttp::HttpClient client{opts};
	auto fx = require_ring_fixture();
	auto request = chttp::ClientRequest::get(std::format("http://localhost:{}/", server.port())).build();
	auto outcome = fx->run_to_outcome(chttp::async_send(client, fx->task_ring, request));
	REQUIRE(outcome.is_success());
	auto response = std::move(outcome).success().value;
	REQUIRE(response);
	CHECK(response->body == "ok");
}

TEST_CASE(
	"http client: buffered surplus chunk bytes prevent pooling for both sinks",
	"[http][client]") {
	for (bool const streaming: {false, true}) {
		ScriptedTcpServer server{ScriptedTcpServer::Mode::chunked_surplus};
		chttp::HttpClientOptions options{};
		options.reuse_connections = true;
		chttp::HttpClient client{options};
		auto request = get_request(server.port());
		if (streaming) {
			std::string body;
			auto response = client.blocking_send_streaming(request, [&](std::string_view chunk) {
				body += chunk;
				return true;
			});
			REQUIRE(response);
			CHECK(body == "ok");
		} else {
			auto response = client.blocking_send(request);
			REQUIRE(response);
			CHECK(response->body == "ok");
		}
		auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds{1};
		while (!server.peer_closed() && std::chrono::steady_clock::now() < deadline) {
			std::this_thread::sleep_for(std::chrono::milliseconds{5});
		}
		CHECK(server.peer_closed());
	}
}

TEST_CASE(
	"http client: a peer that stops reading cannot extend the write deadline") {
	ScriptedTcpServer server{ScriptedTcpServer::Mode::idle_after_accept};
	auto client = make_client(std::chrono::seconds{1});
	std::atomic_bool disconnect_failed{};
	std::jthread watchdog{[&](std::stop_token stop) {
		std::mutex mutex;
		std::condition_variable_any wake;
		std::unique_lock lock{mutex};
		auto _ = wake.wait_for(lock, stop, std::chrono::seconds{3}, [] { return false; });
		if (!stop.stop_requested()) {
			disconnect_failed = !server.disconnect();
		}
	}};
	auto const started = std::chrono::steady_clock::now();
	auto response = client.blocking_send(
		chttp::ClientRequest::post(std::format("http://127.0.0.1:{}/", server.port()))
			.body(std::string(8 * 1024 * 1024, 'x'))
			.build());
	auto const elapsed = std::chrono::steady_clock::now() - started;
	watchdog.request_stop();
	watchdog.join();
	CHECK_FALSE(disconnect_failed.load());
	REQUIRE_FALSE(response.has_value());
	CHECK(response.error().phase == chttp::HttpPhase::write);
	CHECK(response.error().os_errno == ETIMEDOUT);
	CHECK(elapsed < std::chrono::milliseconds{2500});
}

TEST_CASE(
	"http client: invalid response statuses fail both blocking and async requests",
	"[http][client]") {
	for (bool const asynchronous: {false, true}) {
		CAPTURE(asynchronous);
		ScriptedTcpServer server{ScriptedTcpServer::Mode::invalid_status};
		chttp::HttpClient client;
		auto request = chttp::ClientRequest::get(std::format("http://127.0.0.1:{}/", server.port())).build();
		auto response = asynchronous ? chttp::async_blocking_send(client, request) : client.blocking_send(request);
		REQUIRE_FALSE(response);
		CHECK(response.error().kind == chttp::HttpErrorKind::protocol);
	}
}

TEST_CASE(
	"http async client: partial request writes share one deadline",
	"[http][client][async]") {
	ScriptedTcpServer server{ScriptedTcpServer::Mode::slow_request_reading};
	auto client = make_client(std::chrono::seconds{1});
	std::atomic_bool disconnect_failed{};
	std::jthread watchdog{[&](std::stop_token stop) {
		std::mutex mutex;
		std::condition_variable_any wake;
		std::unique_lock lock{mutex};
		auto const _ = wake.wait_for(lock, stop, std::chrono::seconds{3}, [] { return false; });
		if (!stop.stop_requested()) {
			disconnect_failed = !server.disconnect();
		}
	}};
	auto const started = std::chrono::steady_clock::now();
	auto response = chttp::async_blocking_send(
		client,
		chttp::ClientRequest::post(std::format("http://127.0.0.1:{}/", server.port()))
			.body(std::string(8 * 1024 * 1024, 'x'))
			.build());
	auto const elapsed = std::chrono::steady_clock::now() - started;
	watchdog.request_stop();
	watchdog.join();
	CHECK_FALSE(disconnect_failed.load());
	REQUIRE_FALSE(response);
	CHECK(server.body_started());
	CHECK(response.error().phase == chttp::HttpPhase::write);
	CHECK(response.error().os_errno == ETIMEDOUT);
	CHECK(elapsed < std::chrono::seconds{2});
}

TEST_CASE(
	"http client: HTTP/1.0 close overrides keep-alive for pooling",
	"[http][client]") {
	for (bool streaming: {false, true}) {
		ScriptedTcpServer server{ScriptedTcpServer::Mode::http10_conflicting_connection};
		chttp::HttpClientOptions options{};
		options.reuse_connections = true;
		chttp::HttpClient client{options};
		auto request = get_request(server.port());
		if (streaming) {
			std::string body;
			auto response = client.blocking_send_streaming(request, [&](std::string_view bytes) {
				body += bytes;
				return true;
			});
			REQUIRE(response);
			REQUIRE(body == "ok");
		} else {
			auto response = client.blocking_send(request);
			REQUIRE(response);
			REQUIRE(response->body == "ok");
		}
		auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds{1};
		while (!server.peer_closed() && std::chrono::steady_clock::now() < deadline) {
			std::this_thread::sleep_for(std::chrono::milliseconds{5});
		}
		CHECK(server.peer_closed());
	}
}

TEST_CASE(
	"http blocking client reports the refused socket error with both resolver paths",
	"[http][client]") {
	int const reserved = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	REQUIRE(reserved >= 0);
	sockaddr_in address{};
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	REQUIRE(::bind(reserved, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0);
	socklen_t length = sizeof(address);
	REQUIRE(::getsockname(reserved, reinterpret_cast<sockaddr *>(&address), &length) == 0);
	conflux::work::WorkPool pool{{.threads = 1}};
	conflux::net::dns::Resolver resolver{pool};
	for (bool configured: {false, true}) {
		chttp::HttpClientOptions options{};
		options.resolver = configured ? &resolver : nullptr;
		chttp::HttpClient client{options};
		auto result = client.blocking_send(
			chttp::ClientRequest::get(std::format("http://127.0.0.1:{}/", ntohs(address.sin_port))));
		REQUIRE_FALSE(result);
		CHECK(result.error().kind == chttp::HttpErrorKind::connect);
		CHECK(result.error().os_errno == ECONNREFUSED);
	}
	REQUIRE(::close(reserved) == 0);
}

TEST_CASE(
	"http blocking client reaches an alternate address while the first connection remains pending",
	"[http][client][dns]") {
	for (bool const ipv6: {false, true}) {
		ScriptedTcpServer server{ScriptedTcpServer::Mode::ok_response, ipv6};
		struct Sockets {
			std::array<int, 5> fds{-1, -1, -1, -1, -1};
			~Sockets() {
				for (int fd: fds) {
					if (fd >= 0 && ::close(fd) != 0) {
						std::println("alternate address fixture close failed: {}", errno);
					}
				}
			}
		} sockets;
		auto &listener = sockets.fds[0];
		listener = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
		REQUIRE(listener >= 0);
		sockaddr_in address{};
		address.sin_family = AF_INET;
		address.sin_port = htons(server.port());
		REQUIRE(::inet_pton(AF_INET, "127.0.0.2", &address.sin_addr) == 1);
		REQUIRE(::bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0);
		REQUIRE(::listen(listener, 1) == 0);
		bool pending{};
		for (std::size_t index = 1; index < sockets.fds.size(); ++index) {
			auto &fd = sockets.fds[index];
			fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
			REQUIRE(fd >= 0);
			int const result = ::connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address));
			if (result == 0) {
				continue;
			}
			REQUIRE(errno == EINPROGRESS);
			pollfd descriptor{.fd = fd, .events = POLLOUT, .revents = 0};
			int const ready = ::poll(&descriptor, 1, 100);
			REQUIRE(ready >= 0);
			if (ready == 0) {
				pending = true;
				break;
			}
			int error{};
			socklen_t length = sizeof(error);
			REQUIRE(::getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length) == 0);
			REQUIRE(error == 0);
		}
		REQUIRE(pending);
		char directory[] = "/tmp/conflux_http_fallback_XXXXXX";
		REQUIRE(::mkdtemp(directory) != nullptr);
		struct Cleanup {
			std::string path;
			~Cleanup() {
				std::error_code ec;
				auto const _ = std::filesystem::remove_all(path, ec);
			}
		} cleanup{directory};
		auto const hosts = std::filesystem::path{directory} / "hosts";
		{
			std::ofstream out{hosts};
			out << "127.0.0.2 alternate.test\n" << (ipv6 ? "::1" : "127.0.0.1") << " alternate.test\n";
			REQUIRE(out.good());
		}
		conflux::work::WorkPool pool{{.threads = 1}};
		conflux::net::dns::ResolverOptions resolver_options{};
		resolver_options.hosts_file = hosts;
		conflux::net::dns::Resolver resolver{pool, resolver_options};
		chttp::HttpClientOptions options{};
		options.resolver = &resolver;
		chttp::HttpClient client{options};
		auto request = chttp::ClientRequest::get(std::format("http://alternate.test:{}/", server.port()))
						   .timeouts({.connect = std::chrono::seconds{2}})
						   .build();
		auto const started = std::chrono::steady_clock::now();
		auto result = client.blocking_send(request);
		REQUIRE(result);
		CHECK(result->body == "ok");
		CHECK(std::chrono::steady_clock::now() - started < std::chrono::milliseconds{1200});
	}
}

TEST_CASE(
	"http async client: an empty request ring returns a completed typed error",
	"[http][client][async]") {
	chttp::HttpClient client;
	auto const request = chttp::ClientRequest::get("http://127.0.0.1:1/").build();
	auto task = chttp::async_send(client, chttp::RequestRingRef{}, request);
	REQUIRE(task.control().ready());
	task.cancel();
	auto outcome = root::blocking_join(std::move(task));
	REQUIRE(outcome.is_success());
	auto result = std::move(outcome).success().value;
	REQUIRE_FALSE(result.has_value());
	CHECK(result.error().kind == chttp::HttpErrorKind::protocol);
	CHECK(result.error().phase == chttp::HttpPhase::connect);
	CHECK(result.error().os_errno == 0);
	CHECK(result.error().message == "async HTTP client request ring is unavailable");
}
