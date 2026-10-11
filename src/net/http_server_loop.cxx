module;
#include <cstddef> // must precede openssl/nghttp2: establishes C++ linkage for __is_constant_evaluated before extern "C" blocks re-include c++config.h

#include <arpa/inet.h>
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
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

module conflux.net.http_server:loop;

import std;
import conflux.types;
import std.compat;

import conflux.net.http.types;
import conflux.net.http.response;
import conflux.net.router;
import conflux.file_map;
import conflux.net.detail.direct_slot_pool;
import conflux.net.vhost;
import conflux.net.config;
import conflux.net.http1_parser;
import conflux.net.http_server_helpers;
import conflux.net.http_server_config;
import conflux.detail.generated.small_function;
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
using conflux::uring::CompletionTable;
using conflux::uring::DirectFd;
using conflux::uring::OsFd;
using conflux::uring::UserDataFn;

#if CONFLUX_HTTP_TRACE
	#define HTTP_TRACE(MSG) conflux::utils::eprintln(std::format("http_trace {}", (MSG)))
#else
	#define HTTP_TRACE(MSG) ((void)0)
#endif

std::uint64_t Ring::pack_fd_gen(
	int fd,
	std::uint32_t gen) noexcept {
	return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(fd)) << 32) | static_cast<std::uint64_t>(gen);
}

Ring::~Ring() {
	buf_ring_.reset();
	direct_fds_.reset();
	if (listen_fd >= 0) {
		::close(listen_fd);
	}
	if (ring_initialized) {
		io_uring_queue_exit(&ring);
	}
}

[[nodiscard]] conflux::http::Response Ring::dispatch(
	conflux::http::RequestView const &req) const {
	if (vhost_router != nullptr) {
		return vhost_router->dispatch(req);
	}
	return router->dispatch(req);
}

[[nodiscard]] bool Ring::has_context_routes() const noexcept {
	if (vhost_router != nullptr) {
		return vhost_router->has_context_routes();
	}
	return router != nullptr && router->has_context_routes();
}

[[nodiscard]] std::optional<conflux::http::Response> Ring::try_dispatch_context(
	conflux::http::RequestView const &req,
	std::shared_ptr<conflux::http::detail::UploadBodyState> upload_body) const {
	if (!client_task_ring_) {
		return std::nullopt;
	}
	if (!has_context_routes()) {
		return std::nullopt;
	}
	conflux::http::RequestContext const ctx{
		.ring = conflux::http::RequestRingRef{*client_task_ring_},
		.upload_body = std::move(upload_body)};
	if (vhost_router != nullptr) {
		return vhost_router->dispatch_context(req, ctx);
	}
	return router->dispatch_context(req, ctx);
}

[[nodiscard]] std::shared_ptr<WorkPool> Ring::resolve_ws_work_pool(
	conflux::http::RequestView const &req) const {
	if (vhost_router != nullptr) {
		return vhost_router->resolved_work_pool(req.headers["host"]);
	}
	return router->work_pool();
}

void Ring::clear_deferred_wait(
	int deferred_efd) {
	if (deferred_efd >= 0) {
		if (auto it = deferred_waits.find(deferred_efd); it != deferred_waits.end()) {
			auto const ud = it->second.user_data;
			if (it->second.response) {
				it->second.response->cancel_disconnect();
			}
			cancel_deferred_read_or_defer(ud);
		}
		deferred_waits.erase(deferred_efd);
	}
}

void Ring::cancel_deferred_read_or_defer(
	std::uint64_t user_data) {
	if (!in_flight_read_bufs.contains(user_data)) {
		return;
	}
	if (!submit_cancel_by_ud(raw_, user_data, pack(Op::Nop, 0, 0))) {
		defer_op([this, user_data] { cancel_deferred_read_or_defer(user_data); });
	}
}

void Ring::queue_deferred_wait(
	int conn_fd,
	int deferred_efd,
	std::shared_ptr<conflux::http::DeferredResponse> response,
	std::int32_t stream_id) {
	if (deferred_efd < 0 || !response) {
		return;
	}
	auto cancel_wait = [&] {
		if (auto it = deferred_waits.find(deferred_efd);
			it != deferred_waits.end() && it->second.response == response) {
			clear_deferred_wait(deferred_efd);
		} else {
			response->cancel_disconnect();
		}
	};
	auto const index = static_cast<std::size_t>(conn_fd);
	if (index >= fd_table.size() || fd_table[index].fd < 0 || fd_table[index].closing) {
		cancel_wait();
		return;
	}
	auto const &conn = fd_table[index];
	if (stream_id < 0) {
		if (!conn.is_deferred || conn.deferred_response != response || conn.deferred_efd != deferred_efd) {
			cancel_wait();
			return;
		}
	} else {
#if CONFLUX_HAS_HTTP2
		auto stream = conn.h2_streams.find(stream_id);
		if (!conn.is_h2 || stream == conn.h2_streams.end() || stream->second.deferred_efd != deferred_efd) {
			cancel_wait();
			return;
		}
#else
		cancel_wait();
		return;
#endif
	}
	auto const conn_gen = conn.gen;
	auto it = deferred_waits.try_emplace(deferred_efd).first;
	auto &wait = it->second;
	if (wait.retry_pending || in_flight_read_bufs.contains(wait.user_data)) {
		return;
	}
	wait.conn_fd = conn_fd;
	wait.conn_gen = conn_gen;
	wait.stream_id = stream_id;
	wait.response = std::move(response);
	arm_timer(wait.response->deadline());
	auto *sqe = get_sqe();
	if (sqe == nullptr) {
		wait.retry_pending = true;
		defer_op([this, conn_fd, conn_gen, deferred_efd, response = std::weak_ptr{wait.response}] {
			auto it = deferred_waits.find(deferred_efd);
			if (it == deferred_waits.end()
				|| it->second.conn_fd != conn_fd
				|| it->second.conn_gen != conn_gen
				|| it->second.response != response.lock()) {
				return;
			}
			it->second.retry_pending = false;
			auto const index = static_cast<std::size_t>(conn_fd);
			if (index >= fd_table.size()
				|| fd_table[index].gen != conn_gen
				|| fd_table[index].fd < 0
				|| fd_table[index].closing) {
				clear_deferred_wait(deferred_efd);
				return;
			}
			queue_deferred_wait(conn_fd, deferred_efd, it->second.response, it->second.stream_id);
		});
		return;
	}

	std::uint64_t ud{};
	do {
		next_deferred_poll_slot = (next_deferred_poll_slot + 1) & static_cast<std::uint32_t>(FD_MASK);
		ud = pack(Op::DeferredPoll, conn_gen, static_cast<int>(next_deferred_poll_slot));
	} while (in_flight_deferred_responses.contains(ud));
	wait.user_data = ud;
	in_flight_deferred_responses[ud] = wait.response;

	auto buf = std::make_unique<std::uint64_t>(0);
	conflux::uring::Sqe{sqe}
		.prep_read(conflux::uring::SqeFd{deferred_efd}, buf.get(), sizeof(std::uint64_t), 0)
		.user_data(conflux::uring::UserData{ud});
	in_flight_read_bufs[ud] = std::move(buf);
}

io_uring_sqe *Ring::get_sqe() {
	if (ring_fatal_) {
		return nullptr;
	}
	auto sqe = raw_.try_get_sqe();
	return sqe ? sqe.raw() : nullptr;
}

// Defer an op whose SQE allocation failed. Replayed from run_loop once
// the CQE reap frees ring capacity.
void Ring::defer_op(
	conflux::detail::small_move_only_function<void()> op) {
	if (ring_fatal_) {
		return;
	}
	pending_ops.push_back(std::move(op));
	std::scoped_lock lk{metrics_mu_};
	pressure_counters_.ring_operations_pending = pending_ops.size();
	pressure_counters_.ring_operations_pending_high_water =
		std::max(pressure_counters_.ring_operations_pending_high_water, pressure_counters_.ring_operations_pending);
}

void Ring::cancel_multishot_recv_or_defer(
	int fd,
	std::uint32_t gen) {
	auto const recv_ud = pack(Op::Recv, gen, fd);
	if (!submit_cancel_by_ud(raw_, recv_ud, pack(Op::Nop, 0, 0))) {
		defer_op([this, fd, gen] { cancel_multishot_recv_or_defer(fd, gen); });
	}
}

void Ring::drain_pending_ops() {
	std::size_t remaining = pending_ops.size();
	while (remaining > 0 && !pending_ops.empty()) {
		auto op = std::move(pending_ops.front());
		pending_ops.pop_front();
		{
			std::scoped_lock lk{metrics_mu_};
			pressure_counters_.ring_operations_pending = pending_ops.size();
		}
		--remaining;
		op();
	}
}

void Ring::set_send_queued(
	Conn &conn,
	bool queued) noexcept {
	if (conn.send_queued == queued) {
		return;
	}
	conn.send_queued = queued;
	auto const count = response_sends_pending_.load(std::memory_order_relaxed);
	auto const next = queued ? count + 1 : count - 1;
	response_sends_pending_.store(next, std::memory_order_relaxed);
	if (next > response_sends_pending_high_water_.load(std::memory_order_relaxed)) {
		response_sends_pending_high_water_.store(next, std::memory_order_relaxed);
	}
}

void Ring::set_streamed_admission_waiting(
	Conn &conn,
	bool waiting) noexcept {
	if (conn.streamed_admission_waiting == waiting) {
		return;
	}
	conn.streamed_admission_waiting = waiting;
	if (waiting) {
		++streamed_admissions_waiting_;
	} else {
		--streamed_admissions_waiting_;
	}
}

void Ring::defer_queue_send_if_current(
	int fd,
	std::uint32_t gen) {
	defer_op([this, fd, gen] {
		auto const ufd = static_cast<std::size_t>(fd);
		if (ufd < fd_table.size() && fd_table[ufd].gen == gen && fd_table[ufd].fd >= 0 && !fd_table[ufd].closing) {
			start_response_send(fd, fd_table[ufd]);
		}
	});
}

void Ring::defer_handle_send_complete_if_current(
	int fd,
	std::uint32_t gen) {
	defer_op([this, fd, gen] {
		auto const ufd = static_cast<std::size_t>(fd);
		if (ufd < fd_table.size() && fd_table[ufd].gen == gen && fd_table[ufd].fd >= 0) {
			handle_send_complete(fd, fd_table[ufd]);
		}
	});
}

void Ring::defer_start_streamed_body_if_current(
	int fd,
	std::uint32_t gen) {
	auto const ufd = static_cast<std::size_t>(fd);
	if (ufd >= fd_table.size() || fd_table[ufd].gen != gen || !fd_table[ufd].streamed_file) {
		return;
	}
	defer_op([this, fd, gen, file = fd_table[ufd].streamed_file] {
		auto const ufd = static_cast<std::size_t>(fd);
		if (ufd >= fd_table.size()
			|| fd_table[ufd].gen != gen
			|| fd_table[ufd].fd < 0
			|| fd_table[ufd].closing
			|| fd_table[ufd].shutdown_requested
			|| fd_table[ufd].streamed_file != file) {
			return;
		}
#if CONFLUX_HAS_TLS
		if (fd_table[ufd].ssl != nullptr) {
			start_streamed_tls_chunk(fd);
			return;
		}
#endif
		start_streamed_body(fd);
	});
}

void Ring::queue_multishot_accept() {
	client_addr_len = sizeof(client_addr);
	// Direct accepted sockets cannot be queried with getpeername(), so keep
	// one in-flight accept owner for the shared peer-address buffer.
	bool const submitted = accepted_sockets_direct ? submit_accept_direct_borrowed(
														 raw_,
														 DirectFd::from_direct(static_cast<std::uint32_t>(listen_fd)),
														 reinterpret_cast<sockaddr *>(&client_addr),
														 &client_addr_len,
														 pack(Op::Accept, 0, listen_fd),
														 0,
														 IORING_FILE_INDEX_ALLOC) :
						   listen_fixed            ? submit_accept_multishot_borrowed(
														 raw_,
														 DirectFd::from_direct(static_cast<std::uint32_t>(listen_fd)),
														 reinterpret_cast<sockaddr *>(&client_addr),
														 &client_addr_len,
														 pack(Op::Accept, 0, listen_fd),
														 caps,
														 false) :
													 submit_accept_multishot_borrowed(
														 raw_,
														 OsFd::from_os(listen_fd),
														 reinterpret_cast<sockaddr *>(&client_addr),
														 &client_addr_len,
														 pack(Op::Accept, 0, listen_fd),
														 caps,
														 false);
	if (!submitted) {
		defer_op([this] { queue_multishot_accept(); });
	}
}

[[nodiscard]] RecvArmPolicy Ring::resolve_recv_arm_policy(
	Conn const &conn) const noexcept {
	return ::resolve_recv_arm_policy(
		auto_recv_arm_policy,
		caps.recv_poll_first,
		conn.have_last_recv_cqe_flags,
		conn.last_recv_cqe_flags);
}

void Ring::queue_multishot_recv(
	int fd) {
	auto &conn = conn_for(fd);
	if (conn.fd < 0 || conn.closing || conn.recv_armed || conn.recv_eof) {
		return;
	}
	auto const arm = resolve_recv_arm_policy(conn);
	bool const submitted = conn.accepted_direct ? submit_recv_multishot(
													  raw_,
													  DirectFd::from_direct(static_cast<std::uint32_t>(fd)),
													  *buf_ring_,
													  pack(Op::Recv, conn.gen, fd),
													  use_recv_bundle,
													  arm) :
												  submit_recv_multishot(
													  raw_,
													  OsFd::from_os(fd),
													  *buf_ring_,
													  pack(Op::Recv, conn.gen, fd),
													  use_recv_bundle,
													  arm);
	if (!submitted) {
		defer_op([this, fd, gen = conn.gen] {
			auto const ufd = static_cast<std::size_t>(fd);
			if (ufd < fd_table.size() && fd_table[ufd].gen == gen && fd_table[ufd].fd >= 0) {
				queue_multishot_recv(fd);
			}
		});
		return;
	}
	conn.recv_armed = true;
}

void Ring::queue_direct_accept_setup(
	int fd) {
	auto &conn = conn_for(fd);
	if (conn.fd < 0 || conn.closing || conn.recv_armed || conn.recv_eof) {
		return;
	}
	auto handle = DirectFd::from_direct(static_cast<std::uint32_t>(fd));
	DirectTcpAcceptSetup setup{};
	bool const cmd_sock_opts = cmd_sock_setsockopt_enabled_ && caps.cmd_sock_setsockopt;
	setup.tcp_nodelay_once = cmd_sock_opts;
	setup.tcp_quickack_once = cmd_sock_opts;
	setup.prefer_busy_poll_once = prefer_busy_poll_ && cmd_sock_opts;
	setup.busy_poll_us_optval = busy_poll_us_ > 0 && cmd_sock_opts ? &busy_poll_us_ : nullptr;
	setup.recv_bundle = use_recv_bundle;
	setup.recv_arm_policy = resolve_recv_arm_policy(conn);
	setup.skip_sockopt_success_cqes = true;
	if (!submit_direct_tcp_accept_setup_recv(
			raw_,
			handle,
			*buf_ring_,
			pack(Op::Nop, 0, 0),
			pack(Op::Recv, conn.gen, fd),
			setup)) {
		defer_op([this, fd, gen = conn.gen] {
			auto const ufd = static_cast<std::size_t>(fd);
			if (ufd < fd_table.size() && fd_table[ufd].gen == gen && fd_table[ufd].fd >= 0) {
				queue_direct_accept_setup(fd);
			}
		});
		return;
	}
	conn.recv_armed = true;
}

void Ring::queue_sse_wait(
	int fd,
	std::int32_t stream_id) {
	auto &conn = conn_for(fd);
	auto channel = conn.sse_channel;
	auto *slot = &conn.sse_poll_slot;
#if CONFLUX_HAS_HTTP2
	if (stream_id >= 0) {
		auto it = conn.h2_streams.find(stream_id);
		if (it == conn.h2_streams.end()) {
			return;
		}
		channel = it->second.sse_channel;
		slot = &it->second.sse_poll_slot;
	}
#endif
	if (!channel || conn.fd < 0 || (*slot >= 0 && sse_waits.contains(*slot))) {
		return;
	}
	auto *sqe = get_sqe();
	if (sqe == nullptr) {
		defer_op([this, fd, gen = conn.gen, stream_id] {
			auto const index = static_cast<std::size_t>(fd);
			if (index < fd_table.size() && fd_table[index].gen == gen && fd_table[index].fd >= 0) {
				queue_sse_wait(fd, stream_id);
			}
		});
		return;
	}
	do {
		next_sse_poll_slot = (next_sse_poll_slot + 1U) & static_cast<std::uint32_t>(FD_MASK);
	} while (sse_waits.contains(static_cast<int>(next_sse_poll_slot)));
	*slot = static_cast<int>(next_sse_poll_slot);
	auto const ud = pack(Op::SsePoll, conn.gen, *slot);
	auto buf = std::make_unique<std::uint64_t>(0);
	sse_waits.emplace(*slot, SseWait{.conn_fd = fd, .conn_gen = conn.gen, .stream_id = stream_id, .channel = channel});
	conflux::uring::Sqe{sqe}
		.prep_read(conflux::uring::SqeFd{channel->eventfd_fd()}, buf.get(), sizeof(std::uint64_t), 0)
		.user_data(conflux::uring::UserData{ud});
	in_flight_read_bufs[ud] = std::move(buf);
}

void Ring::cancel_sse_wait(
	int slot) {
	auto it = sse_waits.find(slot);
	if (it == sse_waits.end()) {
		return;
	}
	auto const ud = pack(Op::SsePoll, it->second.conn_gen, slot);
	if (!submit_cancel_by_ud(raw_, ud, pack(Op::Nop, 0, 0))) {
		defer_op([this, slot] { cancel_sse_wait(slot); });
	}
}

void Ring::queue_deferred_wait(
	int fd) {
	auto &conn = conn_for(fd);
	queue_deferred_wait(fd, conn.deferred_efd, conn.deferred_response);
}

void Ring::arm_shutdown_read() {
	auto *sqe = get_sqe();
	if (sqe == nullptr) {
		defer_op([this] { arm_shutdown_read(); });
		return;
	}
	conflux::uring::Sqe{sqe}
		.prep_read(conflux::uring::SqeFd{shutdown_efd}, &shutdown_buf, sizeof(shutdown_buf), 0)
		.user_data(conflux::uring::UserData{pack(Op::Shutdown, 0, 0)});
}

// Called once a response (or chunk) has been fully delivered.
// Drives SSE/WS/normal post-send state machine.
conflux::http::RunStatus Ring::run_loop() {
	static constexpr unsigned BATCH = 256;
	static constexpr auto max_submit_pressure = std::chrono::seconds{1};
	std::optional<std::chrono::steady_clock::time_point> submit_pressure_started;
	if (ring_core_ >= 0) {
		cpu_set_t cs;
		CPU_ZERO(&cs);
		CPU_SET(static_cast<unsigned>(ring_core_), &cs);
		if (::sched_setaffinity(0, sizeof(cs), &cs) < 0) {
			conflux::utils::eprintln(
				std::format("run_loop: sched_setaffinity ring_core={} failed errno={}", ring_core_, errno));
		}
	}
	if (worker_core_ >= 0 && ring.ring_fd >= 0) {
		cpu_set_t cs;
		CPU_ZERO(&cs);
		CPU_SET(static_cast<unsigned>(worker_core_), &cs);
		auto const rc = ::io_uring_register(
			static_cast<unsigned>(ring.ring_fd),
			static_cast<unsigned>(IORING_REGISTER_IOWQ_AFF),
			&cs,
			static_cast<unsigned>(sizeof(cs)));
		if (rc < 0) {
			conflux::utils::eprintln(
				std::format("run_loop: IORING_REGISTER_IOWQ_AFF worker_core={} failed rc={}", worker_core_, rc));
		}
	}
	conflux::file_io::CurrentFileReaderScope const file_reader_scope{files.get()};

	queue_multishot_accept();
	arm_shutdown_read();
	arm_timer();

	for (;;) {
		if (ring_integrity_suspect()) {
			note_cq_overflow();
			if (!caps.feat_nodrop) {
				enter_ring_fatal(ServerFatalReason::cq_overflow_no_nodrop);
				emit_ring_diagnostics();
				close_tracked_fds_sync();
				return conflux::http::RunStatus::fatal_cq_overflow_no_nodrop;
			}
			// NODROP: overflow list non-empty but CQEs are not lost.
			// io_uring_submit_and_wait drains overflow into the ring; continue.
		} else {
			try_grow_cq_after_overflow();
		}

		drain_pending_ops();

		int const rc = io_uring_submit_and_wait(&ring, 1);
		if (rc < 0) {
			if (rc == -EBADR) {
				enter_ring_fatal(ServerFatalReason::submit_wait_ebadr);
				flush_overflow_cqes_until_clear_or_limit();
				return conflux::http::RunStatus::fatal_submit_wait_ebadr;
			}
			if (ring_integrity_suspect() && !caps.feat_nodrop) {
				enter_ring_fatal(ServerFatalReason::cq_overflow_no_nodrop);
				emit_ring_diagnostics();
				close_tracked_fds_sync();
				return conflux::http::RunStatus::fatal_cq_overflow_no_nodrop;
			}
			bool const resource_pressure = rc == -EAGAIN || rc == -EBUSY || rc == -ENOMEM;
			if (resource_pressure && !submit_pressure_started) {
				submit_pressure_started = std::chrono::steady_clock::now();
			}
			bool const pressure_expired =
				resource_pressure && std::chrono::steady_clock::now() - *submit_pressure_started >= max_submit_pressure;
			if ((rc != -EINTR && !resource_pressure) || pressure_expired) {
				conflux::utils::eprintln(std::format("run_loop: io_uring_submit_and_wait failed rc={}", rc));
				enter_ring_fatal(ServerFatalReason::internal_exception);
				emit_ring_diagnostics();
				close_tracked_fds_sync();
				return conflux::http::RunStatus::fatal_internal_exception;
			}
		} else {
			submit_pressure_started.reset();
		}

		std::array<io_uring_cqe *, BATCH> cqes{};
		unsigned const count = io_uring_peek_batch_cqe(&ring, cqes.data(), BATCH);

		bool const overflowed = ring_integrity_suspect();
		if (overflowed) {
			note_cq_overflow();
		}

		if (count == 0) {
			if (overflowed && !caps.feat_nodrop) {
				enter_ring_fatal(ServerFatalReason::cq_overflow_no_nodrop);
				emit_ring_diagnostics();
				close_tracked_fds_sync();
				return conflux::http::RunStatus::fatal_cq_overflow_no_nodrop;
			}
			if (rc == -EAGAIN || rc == -EBUSY || rc == -ENOMEM) {
				std::this_thread::sleep_for(std::chrono::milliseconds{1});
			}
			continue;
		}

		recvs.clear();

		for (unsigned i = 0; i < count; ++i) {
			// NOLINT(cppcoreguidelines-pro-bounds-constant-A-index): runtime batch index
			auto [op, cqe_gen, fd] =
				unpack(io_uring_cqe_get_data64(cqes[i])); // NOLINT(cppcoreguidelines-pro-bounds-constant-A-index)
			auto *cqe = cqes[i]; // NOLINT(cppcoreguidelines-pro-bounds-constant-A-index)
			dispatch_cqe(op, fd, cqe->res, conflux::uring::CqeFlags{cqe->flags}, cqe_gen);
		}
		io_uring_cq_advance(&ring, count);

		phase1_copy_recv_bufs();
		finish_ready_ws_handoffs();
		phase1b_process();
		phase2_build_responses();
		phase3_dispatch();

		if (shutting_down) {
			bool const any_open = std::ranges::any_of(fd_table, [](Conn const &c) { return c.fd >= 0; });
			if (!any_open) {
				if ((file_completions && file_completions->pending() != 0) || client_ct_.pending() != 0) {
					continue;
				}
				return conflux::http::RunStatus::stopped_normally;
			}
		}
	}
}
