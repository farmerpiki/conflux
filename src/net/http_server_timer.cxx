module;
#include <cstddef> // must precede openssl/nghttp2: establishes C++ linkage for __is_constant_evaluated before extern "C" blocks re-include c++config.h

#if CONFLUX_HAS_TLS
	#include <openssl/ssl.h>
#endif
#if CONFLUX_HAS_HTTP2
	#include <nghttp2/nghttp2.h>
#endif
#include <liburing.h>

module conflux.net.http_server:timer;

import std;
import std.compat;

import conflux.net.http.types;
import conflux.net.http.response;
import conflux.net.http_server_helpers;
import conflux.uring;
#if CONFLUX_HAS_TLS
import conflux.net.tls;
#endif
import :state;

using conflux::uring::DirectFd;
using conflux::uring::OsFd;

namespace {

[[nodiscard]] bool incomplete_h1_headers(
	Conn const &conn) {
	if (conn.http1_upload_body) {
		return false;
	}
	auto const bytes = conn.partial.view();
	return !bytes.empty() && bytes.find("\r\n\r\n") == std::string_view::npos;
}

void emit_timeout_rejection(
	Conn &conn,
	Ring &ring,
	conflux::http::HttpRejectReason reason) {
	auto r = conflux::http::make_rejection_response(reason);
	r.head_only = conn.deferred_head_only || conn.partial.view().starts_with("HEAD ");
	{
		std::scoped_lock lk{ring.metrics_mu_};
		conflux::http::note_rejection(ring.rejection_counters_, reason);
	}
	if (ring.observability_hooks_.rejection) {
		ring.observability_hooks_.rejection(reason, r.status);
	}
	conn.close_after_send = true;
	ring.install_http1_deferred_response(conn.fd, conn, std::move(r));
}

} // namespace

void Ring::arm_timer(
	std::chrono::steady_clock::time_point deadline) {
	if (connection_timer_deadline == std::chrono::steady_clock::time_point{}) {
		connection_timer_deadline = std::chrono::steady_clock::now() + std::chrono::seconds{1};
	}
	auto const next = std::max(std::chrono::steady_clock::now(), std::min(connection_timer_deadline, deadline));
	if (timer_armed && timer_deadline <= next) {
		return;
	}
	if (shutting_down) {
		bool pending_force_close = false;
		bool drain_deadline_pending = false;
		auto const now = std::chrono::steady_clock::now();
		if (drain_control != nullptr
			&& drain_control->active.load(std::memory_order_acquire)
			&& now < drain_control->deadline) {
			drain_deadline_pending = true;
		}
		for (auto const &conn: fd_table) {
			if (conn.fd >= 0 && conn.send_queued && conn.close_after_send) {
				pending_force_close = true;
				break;
			}
		}
		if (!pending_force_close
			&& !drain_deadline_pending
			&& request_timeout_ms == 0
			&& tls_sniff_timeout_ms == 0
			&& deferred_waits.empty()) {
			return;
		}
	} else if (request_timeout_ms == 0 && tls_sniff_timeout_ms == 0 && deferred_waits.empty()) {
		return;
	}
	auto *sqe = get_sqe();
	if (sqe == nullptr) {
		defer_op([this, deadline] { arm_timer(deadline); });
		return;
	}
	auto const seconds = std::chrono::floor<std::chrono::seconds>(next.time_since_epoch());
	timer_ts.tv_sec = seconds.count();
	timer_ts.tv_nsec = std::chrono::duration_cast<std::chrono::nanoseconds>(next.time_since_epoch() - seconds).count();
	auto operation = conflux::uring::Sqe{sqe};
	if (timer_armed) {
		operation
			.prep_timeout_update(
				&timer_ts,
				conflux::uring::UserData{pack(Op::Timer, 0, 0)},
				conflux::uring::timeout_flags::abs)
			.user_data(conflux::uring::UserData{pack(Op::TimerUpdate, 0, 0)});
	} else {
		operation.prep_timeout(&timer_ts, 0, conflux::uring::timeout_flags::abs)
			.user_data(conflux::uring::UserData{pack(Op::Timer, 0, 0)});
		timer_armed = true;
	}
	timer_deadline = next;
}

bool Ring::handle_drain_deadline(
	std::chrono::steady_clock::time_point now) {
	bool const drain_active = drain_control != nullptr && drain_control->active.load(std::memory_order_acquire);
	if (!drain_active || now < drain_control->deadline) {
		return false;
	}
	drain_control->deadline_hit.store(true, std::memory_order_release);
	{
		std::scoped_lock lk{metrics_mu_};
		++pressure_counters_.drain_deadline_hit;
	}
	for (auto &conn: fd_table) {
		if (conn.fd >= 0 && !conn.closing && !conn.shutdown_requested) {
			if (conn.deferred_response) {
				conn.deferred_response->cancel_shutdown();
			}
			drain_control->forced_closed.fetch_add(1, std::memory_order_relaxed);
			{
				std::scoped_lock lk{metrics_mu_};
				++pressure_counters_.drain_forced_close;
			}
			queue_close(conn.fd);
		}
	}
	return true;
}

void Ring::expire_deferred_waits(
	std::chrono::steady_clock::time_point now) {
	for (auto &[_, wait]: deferred_waits) {
		if (wait.response) {
			wait.response->expire_if_past_deadline(now);
		}
	}
}

bool Ring::close_if_shutdown_send_deadline(
	Conn &conn,
	std::chrono::steady_clock::time_point now) {
	if (shutting_down && conn.send_queued && conn.close_after_send && now >= conn.close_after_send_deadline) {
		queue_close(conn.fd);
		return true;
	}
	return false;
}

#if CONFLUX_HAS_TLS
bool Ring::close_if_tls_sniff_timeout(
	Conn &conn,
	std::chrono::steady_clock::time_point now,
	std::chrono::milliseconds sniff_limit) {
	bool const sniff_undecided = conn.ssl == nullptr && conn.tls_hs_done && conn.partial.empty();
	if (!sniff_undecided || tls_sniff_timeout_ms == 0) {
		return false;
	}
	if (now - conn.last_activity > sniff_limit) {
		queue_close(conn.fd);
	}
	return true;
}
#endif

void Ring::handle_request_timeout(
	Conn &conn,
	std::chrono::steady_clock::time_point now,
	std::chrono::milliseconds req_limit) {
	if (request_timeout_ms == 0) {
		return;
	}
	auto const ref = conn.request_in_progress ? conn.request_started : conn.last_activity;
	if (now - ref <= req_limit) {
		return;
	}
	if (conn.request_in_progress) {
		auto const fd = conn.fd;
		auto reason = conflux::http::HttpRejectReason::body_timeout;
		if (incomplete_h1_headers(conn)) {
			reason = conflux::http::HttpRejectReason::header_timeout;
		}
		if (conn.http1_upload_body && reason == conflux::http::HttpRejectReason::body_timeout) {
			conn.http1_upload_body->fail(
				conflux::http::UploadError{
					.kind = conflux::http::UploadErrorKind::timeout,
					.detail = "HTTP/1 upload body was not received before the timeout"});
			conn.http1_upload_body.reset();
			conn.http1_upload_request_storage.reset();
			conn.http1_upload_content_length.reset();
			conn.http1_upload_line.clear();
			conn.http1_upload_chunk_phase = Http1UploadChunkPhase::done;
			if (conn.deferred_efd >= 0) {
				clear_deferred_wait(conn.deferred_efd);
			}
			conn.is_deferred = false;
			conn.deferred_efd = -1;
			conn.deferred_response.reset();
			conn.deferred_request_storage.reset();
			conn.deferred_request_files.reset();
		}
		invalidate_recv_if_armed(fd);
		emit_timeout_rejection(conn, *this, reason);
		start_response_send(fd, conn);
	} else {
		queue_close(conn.fd);
	}
}

void Ring::handle_connection_timer(
	Conn &conn,
	std::chrono::steady_clock::time_point now,
	std::chrono::milliseconds req_limit,
	[[maybe_unused]] std::chrono::milliseconds sniff_limit) {
	if (conn.fd < 0) {
		return;
	}
	if (close_if_shutdown_send_deadline(conn, now)) {
		return;
	}
	if (request_timeout_ms != 0 && conn.send_queued && now - conn.send_started > req_limit) {
		if (conn.streamed_admission_waiting) {
			reject_streamed_admission(conn.fd, conn);
			return;
		}
		{
			std::scoped_lock lock{metrics_mu_};
			++pressure_counters_.connections_closed_for_pressure;
		}
		queue_close(conn.fd);
		return;
	}
	if (conn.is_sse) {
		return;
	}
#if CONFLUX_HAS_HTTP2
	if (conn.is_h2) {
		if (request_timeout_ms == 0) {
			return;
		}
		if (!conn.h2_prevalidate_pending.empty() && now - conn.h2_frame_started > req_limit) {
			queue_close(conn.fd);
			return;
		}
		bool timed_out = false;
		for (auto &[stream_id, stream]: conn.h2_streams) {
			bool const response_stalled = stream.end_stream_seen
									   && !stream.sse_channel
									   && stream.response_progress != std::chrono::steady_clock::time_point{}
									   && now - stream.response_progress > req_limit;
			if (stream.rejected
				|| (!response_stalled && (stream.end_stream_seen || now - stream.request_started <= req_limit))) {
				continue;
			}
			stream.rejected = true;
			if (stream.upload_body) {
				stream.upload_body->fail(
					conflux::http::UploadError{
						.kind = conflux::http::UploadErrorKind::timeout,
						.detail = "HTTP/2 request body was not received before the timeout"});
				stream.upload_body.reset();
			}
			auto const submitted =
				nghttp2_submit_rst_stream(conn.h2_session.get(), NGHTTP2_FLAG_NONE, stream_id, NGHTTP2_CANCEL);
			if (submitted != 0) {
				queue_close(conn.fd);
				return;
			}
			{
				std::scoped_lock lk{metrics_mu_};
				conflux::http::note_rejection(rejection_counters_, conflux::http::HttpRejectReason::body_timeout);
			}
			timed_out = true;
		}
		if (timed_out) {
			h2_do_send(conn);
		}
		if (conn.h2_streams.empty() && !conn.send_queued && now - conn.last_activity > req_limit) {
			queue_close(conn.fd);
		}
		return;
	}
#endif
	if (conn.http1_upload_body) {
		handle_request_timeout(conn, now, req_limit);
		if (conn.send_queued) {
			return;
		}
		if (conn.deferred_response) {
			conn.deferred_response->expire_if_past_deadline(now);
		}
		return;
	}
	if (conn.is_deferred) {
		if (conn.deferred_response) {
			conn.deferred_response->expire_if_past_deadline(now);
		}
		return;
	}
	if (conn.send_queued) {
		return;
	}
#if CONFLUX_HAS_TLS
	if (close_if_tls_sniff_timeout(conn, now, sniff_limit)) {
		return;
	}
#endif
	handle_request_timeout(conn, now, req_limit);
}

void Ring::handle_timer() {
	timer_armed = false;
	bool const drain_active = drain_control != nullptr && drain_control->active.load(std::memory_order_acquire);
	if (request_timeout_ms == 0 && tls_sniff_timeout_ms == 0 && !drain_active && deferred_waits.empty()) {
		return;
	}
	auto now = std::chrono::steady_clock::now();
	if (handle_drain_deadline(now)) {
		arm_timer();
		return;
	}
	auto req_limit = std::chrono::milliseconds{request_timeout_ms};
	auto sniff_limit = std::chrono::milliseconds{tls_sniff_timeout_ms};
	expire_deferred_waits(now);
	if (now >= connection_timer_deadline) {
		for (auto &conn: fd_table) {
			handle_connection_timer(conn, now, req_limit, sniff_limit);
		}
		connection_timer_deadline = now + std::chrono::seconds{1};
	}
	auto next_deadline = std::chrono::steady_clock::time_point::max();
	for (auto const &[_, wait]: deferred_waits) {
		if (wait.response && !wait.response->is_ready()) {
			next_deadline = std::min(next_deadline, wait.response->deadline());
		}
	}
	arm_timer(next_deadline);
}

void Ring::handle_shutdown() {
	shutting_down = true;
	auto *drain =
		drain_control != nullptr && drain_control->active.load(std::memory_order_acquire) ? drain_control : nullptr;
	{
		std::scoped_lock lk{metrics_mu_};
		++pressure_counters_.drain_started;
	}
	if (drain != nullptr) {
		drain->accepted_before_stop.fetch_add(
			static_cast<std::uint64_t>(std::ranges::count_if(fd_table, [](Conn const &conn) { return conn.fd >= 0; })),
			std::memory_order_relaxed);
	}
	if (drain == nullptr || drain->options.stop_accepting) {
		cancel_accept_or_defer();
		close_listen_socket();
	}
	auto const now = std::chrono::steady_clock::now();
	for (std::size_t i = 0; i < fd_table.size(); ++i) {
		auto &conn = fd_table[i];
		if (conn.fd < 0) {
			continue;
		}
		if (conn.sse_channel) {
			bool const close_stream = drain == nullptr
								   || !drain->options.finish_streams
								   || drain->options.sse_policy != conflux::http::DrainStreamPolicy::leave_open;
			if (close_stream) {
				conn.sse_channel->close();
				{
					std::scoped_lock lk{metrics_mu_};
					++pressure_counters_.connections_closed_for_pressure;
				}
				if (drain != nullptr) {
					drain->streams_closed.fetch_add(1, std::memory_order_relaxed);
				}
			}
		}
		if (conn.is_ws) {
			{
				std::scoped_lock lk{metrics_mu_};
				++pressure_counters_.websocket_closed_for_pressure;
			}
			if (drain != nullptr) {
				drain->streams_closed.fetch_add(1, std::memory_order_relaxed);
			}
		}
		bool const finish_send = drain == nullptr || drain->options.finish_requests;
		bool const response_ready = response_send_ready(conn);
		bool const response_pending = conn.request_in_progress || conn.send_queued || response_ready;
		if (response_pending && finish_send) {
			if (drain != nullptr
				&& conn.request_in_progress
				&& !conn.send_queued
				&& !response_ready
				&& conn.request_bytes > 0) {
				drain->requests_finished.fetch_add(1, std::memory_order_relaxed);
			}
			conn.close_after_send = true;
			conn.close_after_send_deadline =
				drain != nullptr ? drain->deadline : now + shutdown_close_after_send_timeout;
			if (conn.recv_armed) {
				cancel_multishot_recv_or_defer(static_cast<int>(i), conn.gen);
			}
			if (response_ready) {
				start_response_send(static_cast<int>(i), conn);
			}
		} else {
			bool const idle = !conn.request_in_progress && !conn.send_queued;
			if (drain != nullptr && idle && !drain->options.close_idle) {
				continue;
			}
			if (drain != nullptr && idle) {
				drain->idle_closed.fetch_add(1, std::memory_order_relaxed);
			}
			if (conn.deferred_response) {
				conn.deferred_response->cancel_shutdown();
			}
			queue_close(static_cast<int>(i));
		}
	}
	if (drain != nullptr && drain->options.websocket_policy != conflux::http::DrainStreamPolicy::leave_open) {
		auto const closed = shutdown_active_ws_for_pressure();
		drain->accepted_before_stop.fetch_add(closed, std::memory_order_relaxed);
		{
			std::scoped_lock lk{metrics_mu_};
			pressure_counters_.websocket_closed_for_pressure += closed;
		}
		drain->streams_closed.fetch_add(closed, std::memory_order_relaxed);
	}
	if (drain != nullptr && handle_drain_deadline(std::chrono::steady_clock::now())) {
		return;
	}
	arm_timer();
}
