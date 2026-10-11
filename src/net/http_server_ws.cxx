module;
#include <cstddef> // must precede openssl/nghttp2: establishes C++ linkage for __is_constant_evaluated before extern "C" blocks re-include c++config.h

#include <arpa/inet.h>
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <liburing.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#if CONFLUX_HAS_TLS
	#include <openssl/err.h>
	#include <openssl/ssl.h>
#endif
#if CONFLUX_HAS_HTTP2
	#include <nghttp2/nghttp2.h>
#endif
#include <sched.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

module conflux.net.http_server:ws;

import std;
import conflux.types;
import std.compat;

import conflux.net.http.types;
import conflux.net.router;
import conflux.file_map;
import conflux.net.detail.direct_slot_pool;
import conflux.net.vhost;
import conflux.net.config;
import conflux.net.http1_parser;
import conflux.net.http_server_helpers;
import conflux.net.http_server_config;
import conflux.uring;
import conflux.uring.completion;
import conflux.uring.handle;
import conflux.work;
import conflux.file_io;
import conflux.socket_io;
import conflux.utils;
#if CONFLUX_HAS_HTTP2
import conflux.net.http2;
#endif
#if CONFLUX_HAS_HTTP3
import conflux.net.http3;
#endif
#if CONFLUX_HAS_TLS
import conflux.net.tls;
#endif
import :state;
using namespace conflux::socket_io;
using conflux::uring::DirectFd;
using conflux::uring::OsFd;

#if CONFLUX_HTTP_TRACE
	#define HTTP_TRACE(MSG) conflux::utils::eprintln(std::format("http_trace {}", (MSG)))
#else
	#define HTTP_TRACE(MSG) ((void)0)
#endif

#if CONFLUX_HAS_TLS
namespace conflux::http::detail::ws_handoff {

struct HandoffBioState {
	conflux::net_tls::UniqueBio socket;
	std::shared_ptr<BIO_METHOD> method{};
	std::string input;
	std::size_t input_offset{};
	std::string output;
	std::size_t output_offset{};
};
struct BioMethodDeleter {
	void operator ()(
		BIO_METHOD *method) const noexcept {
		BIO_meth_free(method);
	}
};
using UniqueBioMethod = std::unique_ptr<BIO_METHOD, BioMethodDeleter>;

int create_handoff_bio(
	BIO *bio) {
	BIO_set_init(bio, 1);
	return 1;
}
int destroy_handoff_bio(
	BIO *bio) {
	if (bio != nullptr) {
		std::unique_ptr<HandoffBioState> const state{static_cast<HandoffBioState *>(BIO_get_data(bio))};
		BIO_set_data(bio, nullptr);
		BIO_set_init(bio, 0);
	}
	return 1;
}
void copy_socket_retry(
	BIO *bio,
	BIO *socket) noexcept {
	BIO_set_flags(bio, BIO_get_retry_flags(socket));
	BIO_set_retry_reason(bio, BIO_get_retry_reason(socket));
}
int flush_handoff_output(
	BIO *bio,
	HandoffBioState &state) {
	while (state.output_offset < state.output.size()) {
		auto const count = static_cast<int>(std::min(
			state.output.size() - state.output_offset,
			static_cast<std::size_t>(std::numeric_limits<int>::max())));
		int const written = BIO_write(state.socket.get(), state.output.data() + state.output_offset, count);
		if (written <= 0) {
			copy_socket_retry(bio, state.socket.get());
			return written;
		}
		state.output_offset += static_cast<std::size_t>(written);
	}
	return 1;
}
int read_handoff_bio(
	BIO *bio,
	char *output,
	int size) {
	BIO_clear_retry_flags(bio);
	if (size <= 0) {
		return 0;
	}
	auto &state = *static_cast<HandoffBioState *>(BIO_get_data(bio));
	if (flush_handoff_output(bio, state) <= 0) {
		return -1;
	}
	if (state.input_offset < state.input.size()) {
		auto const count = std::min(static_cast<std::size_t>(size), state.input.size() - state.input_offset);
		std::ranges::copy(std::string_view{state.input}.substr(state.input_offset, count), output);
		state.input_offset += count;
		return static_cast<int>(count);
	}
	int const result = BIO_read(state.socket.get(), output, size);
	copy_socket_retry(bio, state.socket.get());
	return result;
}
int write_handoff_bio(
	BIO *bio,
	char const *input,
	int size) {
	BIO_clear_retry_flags(bio);
	auto &state = *static_cast<HandoffBioState *>(BIO_get_data(bio));
	if (flush_handoff_output(bio, state) <= 0) {
		return -1;
	}
	int const result = BIO_write(state.socket.get(), input, size);
	copy_socket_retry(bio, state.socket.get());
	return result;
}
long control_handoff_bio(
	BIO *bio,
	int command,
	long argument,
	void *pointer) {
	auto &state = *static_cast<HandoffBioState *>(BIO_get_data(bio));
	if (command == BIO_CTRL_PENDING) {
		return static_cast<long>(state.input.size() - state.input_offset);
	}
	if (command == BIO_CTRL_WPENDING) {
		return static_cast<long>(state.output.size() - state.output_offset);
	}
	if (command == BIO_CTRL_EOF && state.input_offset < state.input.size()) {
		return 0;
	}
	if (command == BIO_CTRL_FLUSH) {
		BIO_clear_retry_flags(bio);
		if (flush_handoff_output(bio, state) <= 0) {
			return 0;
		}
	}
	long const result = BIO_ctrl(state.socket.get(), command, argument, pointer);
	copy_socket_retry(bio, state.socket.get());
	return result;
}
[[nodiscard]] bool install_handoff_bio(
	SSL *ssl,
	int fd) {
	if (BIO_ctrl_pending(SSL_get_rbio(ssl)) == 0 && BIO_ctrl_pending(SSL_get_wbio(ssl)) == 0) {
		auto bio = conflux::net_tls::socket_bio_no_sigpipe(fd);
		if (!bio) {
			return false;
		}
		SSL_set_bio(ssl, bio.get(), bio.get());
		auto const _ = bio.release();
		return true;
	}
	static std::shared_ptr<BIO_METHOD> const method = [] {
		UniqueBioMethod result{BIO_meth_new(BIO_get_new_index() | BIO_TYPE_FILTER, "conflux WebSocket TLS handoff")};
		if (!result
			|| BIO_meth_set_create(result.get(), create_handoff_bio) != 1
			|| BIO_meth_set_destroy(result.get(), destroy_handoff_bio) != 1
			|| BIO_meth_set_read(result.get(), read_handoff_bio) != 1
			|| BIO_meth_set_write(result.get(), write_handoff_bio) != 1
			|| BIO_meth_set_ctrl(result.get(), control_handoff_bio) != 1) {
			result.reset();
		}
		return std::shared_ptr<BIO_METHOD>{result.release(), BioMethodDeleter{}};
	}();
	if (!method) {
		return false;
	}
	conflux::net_tls::UniqueBio bio{BIO_new(method.get())};
	if (!bio) {
		return false;
	}
	auto state = std::make_unique<HandoffBioState>();
	state->socket = conflux::net_tls::socket_bio_no_sigpipe(fd);
	state->method = method;
	if (!state->socket) {
		return false;
	}
	char *data{};
	long const input_size = BIO_get_mem_data(SSL_get_rbio(ssl), &data);
	if (input_size > 0) {
		state->input.assign(data, static_cast<std::size_t>(input_size));
	}
	long const output_size = BIO_get_mem_data(SSL_get_wbio(ssl), &data);
	if (output_size > 0) {
		state->output.assign(data, static_cast<std::size_t>(output_size));
	}
	BIO_set_data(bio.get(), state.release());
	auto *transport = bio.release();
	SSL_set_bio(ssl, transport, transport);
	return true;
}

} // namespace conflux::http::detail::ws_handoff
#endif

[[nodiscard]] bool Ring::make_blocking_fd(
	int fd) {
	// NOLINTBEGIN(cppcoreguidelines-pro-type-vararg,hicpp-vararg)
	int const flags = fcntl(fd, F_GETFL, 0);
	if (flags < 0) {
		return false;
	}
	return fcntl(fd, F_SETFL, static_cast<int>(static_cast<unsigned>(flags) & ~static_cast<unsigned>(O_NONBLOCK))) == 0;
	// NOLINTEND(cppcoreguidelines-pro-type-vararg,hicpp-vararg)
}

[[nodiscard]] Ring::WsHandoffState Ring::begin_ws_handoff(
	Conn &conn) {
	auto state =
		Ring::WsHandoffState{std::move(conn.ws_upgrade), std::move(conn.ws_work_pool), std::move(conn.saved_req)};
	++conn.gen;
	conn.fd = -1;
	conn.is_ws = false;
	conn.recv_armed = false;
	set_send_queued(conn, false);
	return state;
}

void Ring::register_active_ws(
	int fd) {
	std::scoped_lock const lk{active_ws_registry->mu};
	active_ws_registry->fds.insert(fd);
}

void Ring::unregister_active_ws(
	int fd) {
	std::scoped_lock const lk{active_ws_registry->mu};
	active_ws_registry->fds.erase(fd);
}

std::uint64_t Ring::shutdown_active_ws_for_pressure() {
	std::scoped_lock const lk{active_ws_registry->mu};
	for (int const fd: active_ws_registry->fds) {
		(void)::shutdown(fd, SHUT_RDWR);
	}
	return active_ws_registry->fds.size();
}

Ring::ActiveWsLease::~ActiveWsLease() noexcept {
	{
		std::scoped_lock const lk{registry->mu};
		registry->fds.erase(fd);
	}
	connection.reset();
	if (::close(fd) < 0) {
		conflux::utils::eprintln(std::format("WebSocket handoff: close failed fd={} errno={}", fd, errno));
	}
}

void Ring::launch_plain_ws_handler(
	Ring::WsHandoffState state,
	int fd,
	std::string initial_buf) {
	auto pressure_counter = ws_pressure_counter_;
	auto registry = active_ws_registry;
	register_active_ws(fd);
	// The handoff keeps the pool alive only until enqueue. An enqueued job must
	// not become its executor's final owner and destroy/join that pool from one
	// of its own worker threads.
	auto pool = std::move(state.pool);
	if (!pool->enqueue(
			[registry, state = std::move(state), fd, ibuf = std::move(initial_buf), pressure_counter]() mutable {
				ActiveWsLease lease{registry, fd};
				auto &ws = lease.connection.emplace(fd, std::move(ibuf), std::move(pressure_counter));
				state.upgrade->handler(state.request, ws);
			})) {
		unregister_active_ws(fd);
		{
			std::scoped_lock lk{metrics_mu_};
			++pressure_counters_.websocket_closed_for_pressure;
		}
		::close(fd);
	}
}

void Ring::finish_plain_ws_handoff(
	int fd,
	Ring::WsInstallEntry entry) {
	if (conn_uses_direct(fd)) {
		queue_ws_fixed_install(fd, std::move(entry.state), std::move(entry.initial_buf));
		return;
	}
	if (!make_blocking_fd(fd)) {
		{
			std::scoped_lock lk{metrics_mu_};
			++pressure_counters_.websocket_closed_for_pressure;
		}
		::close(fd);
		return;
	}
	launch_plain_ws_handler(std::move(entry.state), fd, std::move(entry.initial_buf));
}

void Ring::handoff_plain_ws(
	Conn &conn,
	int fd) {
	conn.partial.consume(conn.request_bytes);
	conn.request_bytes = 0;
	std::string initial_buf = conn.partial.take();
	bool const cancel_recv = conn.recv_armed;
	retire_incremental_partial(fd, conn.gen, conn);
	auto state = begin_ws_handoff(conn);
	if (!state.pool) {
		if (conn.accepted_direct) {
			if (direct_slots_ && !direct_slots_->mark_closing(static_cast<std::uint32_t>(fd))) {
				conflux::utils::eprintln(std::format("handoff_plain_ws: mark_closing failed slot={}", fd));
			}
			submit_direct_slot_close_or_defer(fd);
		} else {
			::close(fd);
		}
		return;
	}
	auto entry = Ring::WsInstallEntry{
		std::move(state),
		std::move(initial_buf)
#if CONFLUX_HAS_TLS
			,
		nullptr
#endif
	};
	if (cancel_recv) {
		queue_ws_cancel(fd, std::move(entry));
		return;
	}
	finish_plain_ws_handoff(fd, std::move(entry));
}

#if CONFLUX_HAS_TLS
void Ring::launch_tls_ws_handler(
	Ring::WsHandoffState state,
	int fd,
	conflux::net_tls::UniqueSsl ssl,
	std::string initial_buf) {
	auto pressure_counter = ws_pressure_counter_;
	auto registry = active_ws_registry;
	register_active_ws(fd);
	// The handoff keeps the pool alive only until enqueue. An enqueued job must
	// not become its executor's final owner and destroy/join that pool from one
	// of its own worker threads.
	auto pool = std::move(state.pool);
	if (!pool->enqueue([state = std::move(state),
						registry,
						fd,
						ssl_owned = std::move(ssl),
						ibuf = std::move(initial_buf),
						pressure_counter]() mutable {
			conflux::net_tls::OpenSslThreadCleanup const openssl_thread_cleanup;
			ActiveWsLease lease{registry, fd};
			auto &ws = lease.connection.emplace(fd, std::move(ssl_owned), std::move(ibuf), std::move(pressure_counter));
			state.upgrade->handler(state.request, ws);
		})) {
		unregister_active_ws(fd);
		{
			std::scoped_lock lk{metrics_mu_};
			++pressure_counters_.websocket_closed_for_pressure;
		}
		::close(fd);
	}
}

void Ring::handoff_tls_ws(
	Conn &conn,
	int fd) {
	// Strip the HTTP request bytes — only post-header data belongs in the
	// WS initial buffer (pipelined WS data, if any).
	conn.partial.consume(conn.request_bytes);
	conn.request_bytes = 0;

	std::string initial_buf = conn.partial.take();
	if (!tls_feed_rbio(conn)) {
		queue_close(fd);
		return;
	}
	auto orig_ssl = std::move(conn.ssl);
	bool const cancel_recv = conn.recv_armed;
	retire_incremental_partial(fd, conn.gen, conn);
	auto state = begin_ws_handoff(conn);
	if (!state.pool) {
		orig_ssl.reset();
		if (conn.accepted_direct) {
			if (direct_slots_ && !direct_slots_->mark_closing(static_cast<std::uint32_t>(fd))) {
				conflux::utils::eprintln(std::format("handoff_tls_ws: mark_closing failed slot={}", fd));
			}
			submit_direct_slot_close_or_defer(fd);
		} else {
			::close(fd);
		}
		return;
	}
	auto entry = Ring::WsInstallEntry{std::move(state), std::move(initial_buf), std::move(orig_ssl)};
	if (cancel_recv) {
		queue_ws_cancel(fd, std::move(entry));
		return;
	}
	finish_tls_ws_handoff(fd, std::move(entry));
}

#endif
void Ring::queue_ws_cancel(
	int fd,
	Ring::WsInstallEntry entry) {
	auto *sqe = get_sqe();
	if (sqe == nullptr) {
		ws_cancel_handoffs.emplace(fd, std::move(entry));
		defer_op([this, fd] {
			auto node = ws_cancel_handoffs.extract(fd);
			if (!node.empty()) {
				queue_ws_cancel(fd, std::move(node.mapped()));
			}
		});
		return;
	}
	ws_cancel_handoffs.emplace(fd, std::move(entry));
	conflux::uring::Sqe sqe_view{sqe};
	if (conn_uses_direct(fd)) {
		sqe_view.prep_cancel_fd(DirectFd::from_direct(static_cast<std::uint32_t>(fd)));
	} else {
		sqe_view.prep_cancel_fd(OsFd::from_os(fd));
	}
	io_uring_sqe_set_data64(sqe, pack(Op::WsCancel, 0, fd));
}

#if CONFLUX_HAS_TLS
void Ring::finish_tls_ws_handoff(
	int fd,
	Ring::WsInstallEntry entry) {
	if (conn_uses_direct(fd)) {
		queue_ws_fixed_install(fd, std::move(entry.state), std::move(entry.initial_buf), std::move(entry.ssl));
		return;
	}
	if (!entry.state.pool
		|| !conflux::http::detail::ws_handoff::install_handoff_bio(entry.ssl.get(), fd)
		|| !make_blocking_fd(fd)) {
		entry.ssl.reset();
		{
			std::scoped_lock lk{metrics_mu_};
			++pressure_counters_.websocket_closed_for_pressure;
		}
		::close(fd);
		return;
	}
	launch_tls_ws_handler(std::move(entry.state), fd, std::move(entry.ssl), std::move(entry.initial_buf));
}

#endif
void Ring::handle_ws_cancel(
	int fd) {
	auto it = ws_cancel_handoffs.find(fd);
	if (it == ws_cancel_handoffs.end()) {
		return;
	}
	ws_cancel_ready.push_back(fd);
}

void Ring::queue_ws_fixed_install(
	int slot_fd,
	Ring::WsHandoffState state,
	std::string initial_buf
#if CONFLUX_HAS_TLS
	,
	conflux::net_tls::UniqueSsl ssl
#endif
) {
	ws_installs.emplace(
		slot_fd,
		Ring::WsInstallEntry{
			std::move(state),
			std::move(initial_buf)
#if CONFLUX_HAS_TLS
				,
			std::move(ssl)
#endif
		});
	if (!submit_fixed_fd_install(raw_, static_cast<std::uint32_t>(slot_fd), pack(Op::FixedFdInstall, 0, slot_fd))) {
		auto entry = std::move(ws_installs.at(slot_fd));
		ws_installs.erase(slot_fd);
		defer_op([this,
				  slot_fd,
				  s = std::move(entry.state),
				  ib = std::move(entry.initial_buf)
#if CONFLUX_HAS_TLS
					  ,
				  ssl_owned = std::move(entry.ssl)
#endif
		]() mutable {
			queue_ws_fixed_install(
				slot_fd,
				std::move(s),
				std::move(ib)
#if CONFLUX_HAS_TLS
					,
				std::move(ssl_owned)
#endif
			);
		});
	}
}

void Ring::handle_fixed_fd_install(
	int slot_fd,
	int real_fd) {
	auto it = ws_installs.find(slot_fd);
	if (it == ws_installs.end()) {
		if (real_fd >= 0) {
			::close(real_fd);
		}
		return;
	}
	auto entry = std::move(it->second);
	ws_installs.erase(it);

	auto free_slot = [this, slot_fd] {
		if (direct_slots_ && !direct_slots_->mark_closing(static_cast<std::uint32_t>(slot_fd))) {
			conflux::utils::eprintln(std::format("free_slot: mark_closing failed slot={}", slot_fd));
		}
		submit_direct_slot_close_or_defer(slot_fd);
	};
	free_slot();

	if (real_fd < 0 || !entry.state.pool) {
		if (real_fd >= 0) {
			{
				std::scoped_lock lk{metrics_mu_};
				++pressure_counters_.websocket_closed_for_pressure;
			}
			::close(real_fd);
		}
		return;
	}

#if CONFLUX_HAS_TLS
	if (entry.ssl) {
		if (!conflux::http::detail::ws_handoff::install_handoff_bio(entry.ssl.get(), real_fd)
			|| !make_blocking_fd(real_fd)) {
			entry.ssl.reset();
			{
				std::scoped_lock lk{metrics_mu_};
				++pressure_counters_.websocket_closed_for_pressure;
			}
			::close(real_fd);
			return;
		}
		launch_tls_ws_handler(std::move(entry.state), real_fd, std::move(entry.ssl), std::move(entry.initial_buf));
		return;
	}
#endif

	if (!make_blocking_fd(real_fd)) {
		{
			std::scoped_lock lk{metrics_mu_};
			++pressure_counters_.websocket_closed_for_pressure;
		}
		::close(real_fd);
		return;
	}
	launch_plain_ws_handler(std::move(entry.state), real_fd, std::move(entry.initial_buf));
}
