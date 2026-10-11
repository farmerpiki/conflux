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

module conflux.net.http_server:send;

import std;
import conflux.types;
import std.compat;

import conflux.net.http.types;
import conflux.net.http.send_zc_state;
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
using conflux::uring::FileHandle;
using conflux::uring::OsFd;
using conflux::uring::RingFd;

#if CONFLUX_HTTP_TRACE
	#define HTTP_TRACE(MSG) conflux::utils::eprintln(std::format("http_trace {}", (MSG)))
#else
	#define HTTP_TRACE(MSG) ((void)0)
#endif

// Submit WRITEV for a mapped-file response.
// Adjusts iovecs to skip bytes already sent (conn.written).
// When the body is large enough for SEND_ZC, keep the header send separate so
// the body can use zero-copy after the header CQE drains.
void Ring::queue_send_mapped(
	int fd) {
	auto &conn = conn_for(fd);
	std::size_t skip = conn.written;
	std::size_t ni{};
	auto const mapped_window = conn.mapped_file ? conn.mapped_file->window() : std::span<std::byte const>{};

	// iov[0]: remaining header bytes
	if (skip < conn.own_response.size()) {
		std::span<char> const hdr_span{conn.own_response};
		if (send_zc_enabled_ && mapped_window.size() >= send_zc_threshold_) {
			auto submit_header = [&]<RingFd Handle>(Handle handle) {
				return submit_send_borrowed(
					raw_,
					handle,
					hdr_span.subspan(skip).data(),
					hdr_span.subspan(skip).size(),
					pack(Op::Send, conn.gen, fd));
			};
			bool const submitted = conn.accepted_direct ?
									   submit_header(DirectFd::from_direct(static_cast<std::uint32_t>(fd))) :
									   submit_header(OsFd::from_os(fd));
			if (!submitted) {
				defer_send_retry(fd, conn.gen);
			}
			return;
		}
		// NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-A-index)
		conn.mapped_send_iov[ni++] = {
			.iov_base = static_cast<void *>(hdr_span.subspan(skip).data()),
			.iov_len = hdr_span.subspan(skip).size()};
		skip = 0;
	} else {
		skip -= conn.own_response.size();
	}
	// iov[1]: remaining file bytes (honouring offset for range requests)
	if (skip < mapped_window.size()) {
		// NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-A-index)
		conn.mapped_send_iov[ni++] = {
			.iov_base = const_cast<void *>(static_cast<void const *>(mapped_window.subspan(skip).data())),
			.iov_len = mapped_window.size() - skip};
	}

	if (ni == 0) {
		return;
	}
	auto submit_tail = [&]<RingFd Handle>(Handle handle) {
		if (send_zc_enabled_ && ni == 1 && conn.written >= conn.own_response.size()) {
			auto const body_len = conn.mapped_send_iov[0].iov_len;
			if (body_len >= send_zc_threshold_) {
				++zc_counters_.attempts;
				++zc_counters_.mapped_attempts;
				zc_counters_.bytes_requested += body_len;
				if (submit_send_zc_borrowed(
						raw_,
						handle,
						conn.mapped_send_iov[0].iov_base,
						body_len,
						pack(Op::SendZc, conn.gen, fd),
						send_zc_report_usage_)) {
					return true;
				}
				++zc_counters_.fallback_regular_send;
				defer_send_retry(fd, conn.gen);
				return true;
			}
		}
		conn.mapped_send_msg = {};
		conn.mapped_send_msg.msg_iov = conn.mapped_send_iov.data();
		conn.mapped_send_msg.msg_iovlen = ni;
		if (!submit_sendmsg_borrowed(raw_, handle, &conn.mapped_send_msg, pack(Op::Send, conn.gen, fd), MSG_NOSIGNAL)) {
			defer_send_retry(fd, conn.gen);
		}
		return true;
	};
	(void)(conn.accepted_direct ? submit_tail(DirectFd::from_direct(static_cast<std::uint32_t>(fd))) :
								  submit_tail(OsFd::from_os(fd)));
}

void Ring::reject_streamed_admission(
	int fd,
	Conn &conn) {
	set_streamed_admission_waiting(conn, false);
	conn.streamed_file->notify_failed();
	conn.streamed_file.reset();
	auto response = conflux::http::Response::text("Static send capacity exhausted", 503);
	response.headers["Retry-After"] = "1";
	conn.own_response =
		conflux::http::format_response(response, alt_svc_header, conn.close_after_send, conn.http1_is_http10);
	conn.has_response = true;
	{
		std::scoped_lock lock{metrics_mu_};
		++pressure_counters_.response_backpressure_events;
	}
	set_send_queued(conn, false);
	queue_send(fd);
}

// triggered from handle_send once the header bytes are acked.
void Ring::queue_send_streamed(
	int fd) {
	auto &conn = conn_for(fd);
	if (conn.streamed_headers_sent) {
		// Phase 2: start splice (or continue by re-arming if already flying).
		if (!conn.streamed_splice_in_flight) {
			start_streamed_body(fd);
		}
		return;
	}
	if (conn.written == 0 && conn.streamed_file->send_size != 0 && !conn.streamed_pipe && splice_pipes) {
		conn.streamed_pipe = splice_pipes->try_acquire();
		if (!conn.streamed_pipe) {
			if (conn.streamed_admission_waiting || streamed_admissions_waiting_ < splice_pipes->capacity()) {
				set_streamed_admission_waiting(conn, true);
				auto const gen = conn.gen;
				defer_op([this, fd, gen, file = conn.streamed_file] {
					auto const index = static_cast<std::size_t>(fd);
					if (index < fd_table.size()
						&& fd_table[index].gen == gen
						&& fd_table[index].fd >= 0
						&& !fd_table[index].closing
						&& !fd_table[index].shutdown_requested
						&& fd_table[index].streamed_admission_waiting
						&& fd_table[index].streamed_file == file) {
						queue_send(fd);
					}
				});
			} else {
				reject_streamed_admission(fd, conn);
			}
			return;
		}
		set_streamed_admission_waiting(conn, false);
	}
	auto const hdr_view = std::span{conn.own_response}.subspan(conn.written);
	auto submit_header = [&]<RingFd Handle>(Handle handle) {
		return submit_send_borrowed(raw_, handle, hdr_view.data(), hdr_view.size(), pack(Op::Send, conn.gen, fd));
	};
	bool const submitted = conn.accepted_direct ? submit_header(DirectFd::from_direct(static_cast<std::uint32_t>(fd))) :
												  submit_header(OsFd::from_os(fd));
	if (!submitted) {
		defer_send_retry(fd, conn.gen);
	}
}

// Acquire a pipe P and submit the splice chain via conflux::file_io::FileReader. Completion
// calls back into handle_streamed_splice_done on the ring std::thread.
void Ring::start_streamed_body(
	int fd) {
	auto &conn = conn_for(fd);
	if (conn.fd < 0 || conn.closing || conn.streamed_splice_in_flight) {
		return;
	}
#if CONFLUX_HAS_TLS
	if (conn.ssl != nullptr && (conn.tls_shutdown_after_send || conn.tls_wait_peer_shutdown)) {
		return;
	}
#endif
	if (!conn.shutdown_requested && conn.streamed_file && conn.streamed_delivered == conn.streamed_file->send_size) {
		on_streamed_splice_done(fd, conn.gen, 0, {});
		return;
	}
	if (conn.shutdown_requested || !conn.streamed_file || !files || !splice_pipes) {
		set_send_queued(conn, false);
		queue_close(fd);
		return;
	}
	auto pipe = conn.streamed_pipe ? std::exchange(conn.streamed_pipe, std::nullopt) : splice_pipes->try_acquire();
	if (!pipe) {
		conn.streamed_body_waiting = true;
		// All pipe pairs in-flight; retry from next CQE drain once one is returned.
		defer_start_streamed_body_if_current(fd, conn.gen);
		return;
	}
	conn.streamed_body_waiting = false;
	auto const remaining = conn.streamed_file->send_size - conn.streamed_delivered;
	auto const off = conn.streamed_file->send_offset + conn.streamed_delivered;
	auto *file_handle = conn.streamed_file->handle.get_if<FileHandle>();
	if (file_handle == nullptr) {
		conn.streamed_file->notify_failed();
		conn.streamed_file.reset();
		set_send_queued(conn, false);
		queue_close(fd);
		return;
	}
	conn.streamed_splice_in_flight = true;
	{
		std::scoped_lock lk{metrics_mu_};
		++static_file_counters_.splice_submits;
	}
	auto const conn_gen = conn.gen;
	do_streamed_splice(
		this,
		fd,
		conn_gen,
		files->splice_to_fd(
			*file_handle,
			off,
			static_cast<std::size_t>(remaining),
			fd,
			std::move(*pipe),
			conn.accepted_direct))
		.detach();
}

#if CONFLUX_HAS_TLS
// TLS streamed body: acquire a FixedBuffer, read_fixed a chunk of the file,
// SSL_write it into wbio, flush and re-queue the TLS send. Pipelining depth
// is effectively 1 per connection — suitable for unbuffered streaming.
void Ring::start_streamed_tls_chunk(
	int fd) {
	auto &conn = conn_for(fd);
	if (conn.fd < 0 || conn.closing || conn.streamed_splice_in_flight) {
		return;
	}
	if (conn.tls_shutdown_after_send || conn.tls_wait_peer_shutdown) {
		return;
	}
	if (conn.shutdown_requested || !conn.streamed_file || !files || !fixed_buffers) {
		set_send_queued(conn, false);
		queue_close(fd);
		return;
	}
	auto buf = fixed_buffers->try_acquire();
	if (!buf) {
		conn.streamed_body_waiting = true;
		// All slabs in-flight; retry from the next CQE drain once one is returned.
		defer_start_streamed_body_if_current(fd, conn.gen);
		return;
	}
	conn.streamed_body_waiting = false;
	auto const remaining = conn.streamed_file->send_size - conn.streamed_delivered;
	auto const off = conn.streamed_file->send_offset + conn.streamed_delivered;
	auto const want = static_cast<std::size_t>(std::min<std::uint64_t>(remaining, buf->size()));
	conflux::file_io::FixedBuffer b = std::move(*buf);
	auto *file_handle = conn.streamed_file->handle.get_if<FileHandle>();
	if (file_handle == nullptr) {
		conn.streamed_file->notify_failed();
		conn.streamed_file.reset();
		set_send_queued(conn, false);
		queue_close(fd);
		return;
	}
	auto const conn_gen = conn.gen;
	conn.streamed_splice_in_flight = true;
	{
		std::scoped_lock lk{metrics_mu_};
		++static_file_counters_.tls_read_fixed_submits;
	}
	auto &fh = *file_handle;
	do_streamed_tls_chunk(this, fd, conn_gen, want, files->read_fixed(fh, off, std::move(b), want)).detach();
}

void Ring::on_streamed_tls_chunk_done(
	int fd,
	std::uint32_t conn_gen,
	conflux::file_io::FixedBuffer buf,
	std::size_t bytes,
	std::exception_ptr const &err) {
	auto const ufd = static_cast<std::size_t>(fd);
	if (ufd >= fd_table.size() || fd_table[ufd].gen != conn_gen) {
		return;
	}
	auto &conn = fd_table[ufd];
	conn.streamed_splice_in_flight = false;
	if (conn.shutdown_requested) {
		set_send_queued(conn, false);
		queue_close(fd);
		return;
	}
	if (conn.tls_shutdown_after_send || conn.tls_wait_peer_shutdown) {
		return;
	}
	if (err || conn.ssl == nullptr || !conn.streamed_file) {
		if (conn.streamed_file) {
			conn.streamed_file->notify_failed();
		}
		conn.streamed_file.reset();
		set_send_queued(conn, false);
		queue_close(fd);
		return;
	}
	if (bytes == 0) {
		// EOF earlier than std::expected — treat as done; trailing bytes won't
		// be invented.
		conn.streamed_file->notify_failed();
		conn.streamed_file.reset();
		set_send_queued(conn, false);
		queue_close(fd);
		return;
	}
	auto view = buf.view().subspan(0, bytes);
	auto const w = SSL_write(conn.ssl.get(), view.data(), static_cast<int>(view.size()));
	if (w <= 0) {
		conn.streamed_file->notify_failed();
		conn.streamed_file.reset();
		set_send_queued(conn, false);
		queue_close(fd);
		return;
	}
	conn.streamed_delivered += static_cast<std::uint64_t>(w);
	tls_flush_wbio(conn);
	conn.tls_sending_response = true;
	tls_queue_send(conn);
	// `buf` drops here → slab returned to pool.
}

void Ring::write_mapped_tls_chunk(
	int fd,
	Conn &conn) {
	if (!conn.mapped_file || conn.ssl == nullptr) {
		queue_close(fd);
		return;
	}
	auto const win = conn.mapped_file->window();
	auto const remaining = win.size() - conn.mapped_delivered;
	if (remaining == 0) {
		return;
	}
	static constexpr std::uint64_t kMappedTlsChunk{64UL * 1024U};
	{
		std::scoped_lock lk{metrics_mu_};
		++static_file_counters_.tls_mapped_plaintext_chunks;
	}
	auto const want = static_cast<std::size_t>(std::min<std::uint64_t>(remaining, kMappedTlsChunk));
	auto const *data = reinterpret_cast<char const *>(win.data()) + conn.mapped_delivered;
	auto const w = SSL_write(conn.ssl.get(), data, static_cast<int>(want));
	if (w <= 0) {
		conn.mapped_file.reset();
		queue_close(fd);
		return;
	}
	conn.mapped_delivered += static_cast<std::uint64_t>(w);
	tls_flush_wbio(conn);
	conn.tls_sending_response = true;
	tls_queue_send(conn);
}

#endif
void Ring::on_streamed_splice_done(
	int fd,
	std::uint32_t conn_gen,
	std::size_t delivered,
	std::exception_ptr const &err) {
	auto const ufd = static_cast<std::size_t>(fd);
	if (ufd >= fd_table.size() || fd_table[ufd].gen != conn_gen) {
		return;
	}
	auto &conn = fd_table[ufd];
	conn.streamed_splice_in_flight = false;
	if (conn.shutdown_requested) {
		set_send_queued(conn, false);
		queue_close(fd);
		return;
	}
#if CONFLUX_HAS_TLS
	if (conn.ssl != nullptr && (conn.tls_shutdown_after_send || conn.tls_wait_peer_shutdown)) {
		return;
	}
#endif
	if (err || !conn.streamed_file || (delivered == 0 && conn.streamed_delivered < conn.streamed_file->send_size)) {
		if (conn.streamed_file) {
			conn.streamed_file->notify_failed();
		}
		conn.streamed_file.reset();
		set_send_queued(conn, false);
		queue_close(fd);
		return;
	}
	conn.streamed_delivered += delivered;
	if (conn.streamed_delivered < conn.streamed_file->send_size) {
		// Short splice — kick another leg from the event queue.
		defer_start_streamed_body_if_current(fd, conn.gen);
		return;
	}
	// Fully streamed — release handle (ring will close via close_async
	// on drop; FileHandle from_fd path closes synchronously, acceptable
	// since data is already delivered).
	conn.streamed_file->notify_complete();
	conn.streamed_file.reset();
	conn.written = 0;
	set_send_queued(conn, false);
	conn.has_response = false;
	conn.own_response.clear();
#if CONFLUX_HAS_TLS
	// kTLS file body went through splice, not tls_queue_send — clear manually.
	if (conn.ktls_send) {
		conn.tls_sending_response = false;
	}
#endif
	handle_send_complete(fd, conn);
}

#if CONFLUX_HAS_TLS
[[nodiscard]] bool Ring::tls_write_plaintext(
	int fd,
	Conn &conn,
	std::string_view bytes) {
	char const *data = bytes.data();
	auto remaining = static_cast<int>(bytes.size());
	while (remaining > 0) {
		auto const w = SSL_write(conn.ssl.get(), data, remaining);
		if (w <= 0) {
			queue_close(fd);
			return false;
		}
		data += w;
		remaining -= w;
	}
	tls_flush_wbio(conn);
	conn.tls_sending_response = true;
	tls_queue_send(conn);
	return true;
}

#endif
void Ring::note_send_zc_tls_bypass_if_candidate(
	Conn &conn) noexcept {
	if (!send_zc_enabled_ || conn.zc_tls_bypass_counted) {
		return;
	}
	std::size_t candidate_bytes{};
	if (conn.mapped_file) {
		candidate_bytes = conn.mapped_file->window().size();
	} else if (conn.streamed_file) {
		candidate_bytes = static_cast<std::size_t>(conn.streamed_file->send_size);
	} else if (conn.has_response && conn.own_response.size() >= conn.written) {
		candidate_bytes = conn.own_response.size() - conn.written;
	}
	if (candidate_bytes >= send_zc_threshold_) {
		++zc_counters_.tls_bypass;
		zc_counters_.tls_bypass_bytes += candidate_bytes;
		conn.zc_tls_bypass_counted = true;
	}
}

#if CONFLUX_HAS_TLS
void Ring::queue_tls_send(
	int fd,
	Conn &conn) {
	if (conn.tls_shutdown_after_send || conn.tls_wait_peer_shutdown) {
		return;
	}
	note_send_zc_tls_bypass_if_candidate(conn);
	if (conn.streamed_file) {
		if (!conn.streamed_headers_sent) {
			auto const hdr = std::string_view{conn.own_response}.substr(conn.written);
			if (hdr.empty()) {
				conn.streamed_headers_sent = true;
				if (conn.ktls_send && splice_pipes) {
					start_streamed_body(fd);
				} else {
					start_streamed_tls_chunk(fd);
				}
				return;
			}
			if (!tls_write_plaintext(fd, conn, hdr)) {
				return;
			}
			conn.written = conn.own_response.size();
			conn.streamed_headers_sent = true;
		}
		return;
	}
	if (conn.mapped_file && !conn.has_response) {
		if (conn.written < conn.own_response.size()) {
			auto const hdr = std::string_view{conn.own_response}.substr(conn.written);
			if (!tls_write_plaintext(fd, conn, hdr)) {
				return;
			}
			conn.written = conn.own_response.size();
			return;
		}
		write_mapped_tls_chunk(fd, conn);
		return;
	}
	if (!conn.has_response) {
		return;
	}
	if (!tls_write_plaintext(fd, conn, conn.own_response)) {
		return;
	}
}
#endif

void Ring::defer_send_retry(
	int fd,
	std::uint32_t gen) {
	defer_op([this, fd, gen] {
		auto const ufd = static_cast<std::size_t>(fd);
		if (ufd < fd_table.size() && fd_table[ufd].gen == gen && fd_table[ufd].fd >= 0 && !fd_table[ufd].closing) {
			queue_send(fd);
		}
	});
}

template<typename Handle>
bool Ring::try_queue_existing_fixed_send_buffer(
	int fd,
	Conn &conn,
	std::uint32_t gen,
	Handle handle) {
	if (!conn.send_buf.valid()) {
		return false;
	}
	assert(conn.written >= conn.send_buf_base_written);
	auto const local_off = conn.written - conn.send_buf_base_written;
	assert(local_off <= conn.send_buf_len);
	auto const remaining = conn.send_buf.view().subspan(local_off, conn.send_buf_len - local_off);
	if (!submit_send_fixed_borrowed(
			raw_,
			handle,
			conn.send_buf.slot(),
			remaining.data(),
			remaining.size(),
			pack(Op::Send, gen, fd))) {
		defer_send_retry(fd, gen);
	}
	return true;
}

template<typename Handle>
bool Ring::try_queue_send_zc(
	int fd,
	std::uint32_t gen,
	std::span<char const> resp_view,
	Handle handle) {
	if (!send_zc_enabled_ || resp_view.size() < send_zc_threshold_) {
		return false;
	}
	++zc_counters_.attempts;
	++zc_counters_.plain_attempts;
	zc_counters_.bytes_requested += resp_view.size();
	if (submit_send_zc_borrowed(
			raw_,
			handle,
			resp_view.data(),
			resp_view.size(),
			pack(Op::SendZc, gen, fd),
			send_zc_report_usage_)) {
		return true;
	}
	++zc_counters_.fallback_regular_send;
	defer_send_retry(fd, gen);
	return true;
}

template<typename Handle>
bool Ring::try_queue_fixed_send_buffer(
	int fd,
	Conn &conn,
	std::uint32_t gen,
	std::size_t len,
	Handle handle) {
	if (!send_buffers || !send_fixed_buffers_supported || len > send_buffers->slab_bytes()) {
		return false;
	}
	auto buf = send_buffers->try_acquire();
	if (!buf) {
		return false;
	}
	auto const &resp = conn.own_response;
	auto const view = buf->view().subspan(0, len);
	std::memcpy(view.data(), resp.data() + conn.written, len);
	if (submit_send_fixed_borrowed(raw_, handle, buf->slot(), view.data(), view.size(), pack(Op::Send, gen, fd))) {
		conn.send_buf = std::move(*buf);
		conn.send_buf_base_written = conn.written;
		conn.send_buf_len = len;
		return true;
	}
	defer_send_retry(fd, gen);
	return true;
}

template<typename Handle>
void Ring::submit_plain_response_send(
	int fd,
	Conn &conn,
	Handle handle) {
	auto const gen = conn.gen;
	auto const &resp = conn.own_response;
	auto const len = resp.size() - conn.written;
	if (try_queue_existing_fixed_send_buffer(fd, conn, gen, handle)) {
		return;
	}
	auto const resp_view = std::span{resp}.subspan(conn.written);
	if (try_queue_send_zc(fd, gen, resp_view, handle)) {
		return;
	}
	if (try_queue_fixed_send_buffer(fd, conn, gen, len, handle)) {
		return;
	}
	if (!submit_send_borrowed(raw_, handle, resp_view.data(), resp_view.size(), pack(Op::Send, gen, fd))) {
		defer_send_retry(fd, gen);
	}
}

void Ring::queue_plain_response_send(
	int fd,
	Conn &conn) {
	if (conn.accepted_direct) {
		submit_plain_response_send(fd, conn, DirectFd::from_direct(static_cast<std::uint32_t>(fd)));
	} else {
		submit_plain_response_send(fd, conn, OsFd::from_os(fd));
	}
}

void Ring::queue_send(
	int fd) {
	auto &conn = conn_for(fd);
#if CONFLUX_HAS_TLS
	if (conn.ssl != nullptr) {
		queue_tls_send(fd, conn);
		return;
	}
#endif
	if (!conn.mapped_file && !conn.streamed_file && !conn.has_response) {
		return;
	}
	if (!conn.send_queued) {
		conn.send_started = std::chrono::steady_clock::now();
	}
	set_send_queued(conn, true);
	if (conn.mapped_file) {
		queue_send_mapped(fd);
		return;
	}
	if (conn.streamed_file) {
		queue_send_streamed(fd);
		return;
	}
	queue_plain_response_send(fd, conn);
}

[[nodiscard]] bool Ring::response_send_ready(
	Conn const &conn) noexcept {
	return conn.has_response || conn.mapped_file != nullptr || conn.streamed_file != nullptr;
}

void Ring::start_response_send(
	int fd,
	Conn &conn) {
	if (conn.send_queued || !response_send_ready(conn)) {
		return;
	}
	queue_send(fd);
}

bool Ring::handle_sse_send_complete(
	int fd,
	Conn &conn) {
	if (!conn.is_sse) {
		return false;
	}
	if (!conn.sse_headers_sent) {
		conn.sse_headers_sent = true;
	}
	auto remaining = conn.sse_channel->drain();
	if (!remaining.empty()) {
		conn.own_response = conn.http1_is_http10 ? std::move(remaining) : conflux::http::format_http_chunk(remaining);
		conn.has_response = true;
		conn.written = 0;
		defer_queue_send_if_current(fd, conn.gen);
	} else if (conn.sse_channel->is_closed()) {
		if (conn.http1_is_http10) {
			conn.is_sse = false;
			conn.has_response = false;
			queue_close(fd);
			return true;
		}
		conn.own_response = "0\r\n\r\n";
		conn.has_response = true;
		conn.written = 0;
		conn.is_sse = false;
		conn.close_after_send = true;
		defer_queue_send_if_current(fd, conn.gen);
	} else {
		queue_sse_wait(fd);
	}
	return true;
}

void Ring::handle_http_response_send_complete(
	int fd,
	Conn &conn) {
	if (std::exchange(conn.http1_continue_send_pending, false)) {
		if (conn.http1_pending_response) {
			auto ready = std::move(*conn.http1_pending_response);
			conn.http1_pending_response.reset();
			install_http1_deferred_response(fd, conn, std::move(ready));
			return;
		}
		if (conn.is_deferred) {
			queue_deferred_wait(fd);
			if (conn.http1_upload_body && !conn.recv_armed) {
				queue_multishot_recv(fd);
			}
			return;
		}
	}
	if (drain_control != nullptr && drain_control->active.load(std::memory_order_acquire)) {
		drain_control->requests_finished.fetch_add(1, std::memory_order_relaxed);
	}
	if (conn.expect_continue_sent && conn.http1_upload_body) {
		conn.request_bytes = 0;
		if (conn.is_deferred) {
			queue_deferred_wait(fd);
		}
		if (!conn.recv_armed) {
			queue_multishot_recv(fd);
		}
		return;
	}
	if (conn.close_after_send) {
		conn.close_after_send = false;
#if CONFLUX_HAS_TLS
		if (conn.ssl != nullptr) {
			queue_tls_shutdown(fd, conn);
			return;
		}
#endif
		queue_close(fd);
		return;
	}
	conn.partial.consume(conn.request_bytes);
	if (conn.request_bytes > 0) {
		conn.expect_continue_sent = false;
		conn.chunked_decode.reset();
	}
	conn.request_bytes = 0;
	if (conn.partial.empty()) {
		conn.request_in_progress = false;
	} else {
		conn.request_started = std::chrono::steady_clock::now();
	}
	if (!conn.partial.empty()) {
		dispatch_request(
			conn,
			conn.partial.view(),
			*this,
			max_body_size,
			http_redirect_to_https,
			https_redirect_hosts,
			parser_limits);
		if (conn.recv_eof) {
			finish_http1_receive_eof(fd, conn);
			return;
		}
		if (response_send_ready(conn)) {
			if (!conn.send_queued) {
				defer_queue_send_if_current(fd, conn.gen);
			}
			return;
		}
		if (conn.is_deferred) {
			queue_deferred_wait(fd);
			return;
		}
	}
	if (conn.recv_eof) {
		finish_http1_receive_eof(fd, conn);
		return;
	}
	if (!conn.recv_armed) {
		queue_multishot_recv(fd);
	}
}

void Ring::handle_send_complete(
	int fd,
	Conn &conn) {
	if (handle_sse_send_complete(fd, conn)) {
		return;
	}
	if (conn.is_ws && !conn.close_after_send) {
		handoff_plain_ws(conn, fd);
		return;
	}
	handle_http_response_send_complete(fd, conn);
}

void Ring::finish_plain_send(
	int fd,
	Conn &conn) {
	conn.written = 0;
	set_send_queued(conn, false);
	conn.has_response = false;
	conn.own_response.clear();
	conn.zc_tls_bypass_counted = false;
	conn.send_buf = conflux::file_io::FixedBuffer{};
	conn.send_buf_base_written = 0;
	conn.send_buf_len = 0;
	handle_send_complete(fd, conn);
}

void Ring::finish_mapped_send(
	int fd,
	Conn &conn) {
	conn.mapped_file.reset();
	conn.mapped_total = 0;
	conn.mapped_delivered = 0;
	conn.written = 0;
	set_send_queued(conn, false);
	conn.own_response.clear();
	conn.zc_tls_bypass_counted = false;
	handle_send_complete(fd, conn);
}

void Ring::fail_send(
	int fd,
	Conn &conn) {
	set_send_queued(conn, false);
	if (conn.mapped_file) {
		conn.mapped_file.reset();
	}
	if (conn.streamed_file) {
		conn.streamed_file->notify_failed();
		conn.streamed_file.reset();
	}
	queue_close(fd);
}

bool Ring::retry_send_completion(
	int fd,
	Conn &conn,
	int res) {
	if (res != -EAGAIN && res != -EINTR) {
		return false;
	}
	fail_send(fd, conn);
	return true;
}

#if CONFLUX_HAS_TLS
bool Ring::handle_tls_send_progress(
	int fd,
	Conn &conn,
	int res) {
	if (conn.ssl == nullptr) {
		return false;
	}
	if (res <= 0) {
		set_send_queued(conn, false);
		queue_close(fd);
		return true;
	}

	conn.tls_send_off += static_cast<std::size_t>(res);

	if (conn.tls_send_off < conn.tls_send_inflight.size()) {
		set_send_queued(conn, false);
		tls_queue_send(conn);
		return true;
	}

	conn.tls_send_inflight.clear();
	conn.tls_send_off = 0;
	set_send_queued(conn, false);

	handle_send_tls_complete(fd, conn);
	return true;
}
#endif

bool Ring::handle_mapped_send_progress(
	int fd,
	Conn &conn,
	int res) {
	if (!conn.mapped_file) {
		return false;
	}
	if (res <= 0) {
		fail_send(fd, conn);
		return true;
	}
	conn.written += static_cast<std::size_t>(res);
	if (conn.written < conn.mapped_total) {
		queue_send_mapped(fd);
		return true;
	}
	finish_mapped_send(fd, conn);
	return true;
}

bool Ring::handle_streamed_header_send_progress(
	int fd,
	Conn &conn,
	int res) {
	if (!conn.streamed_file) {
		return false;
	}
	if (res <= 0) {
		fail_send(fd, conn);
		return true;
	}
	conn.written += static_cast<std::size_t>(res);
	if (conn.written < conn.own_response.size()) {
		queue_send_streamed(fd);
		return true;
	}
	conn.streamed_headers_sent = true;
	start_streamed_body(fd);
	return true;
}

bool Ring::fallback_failed_fixed_send_buffer(
	int fd,
	Conn &conn,
	int res) {
	if (res != -EINVAL || !conn.send_buf.valid()) {
		return false;
	}
	send_fixed_buffers_supported = false;
	conn.send_buf = conflux::file_io::FixedBuffer{};
	conn.send_buf_base_written = 0;
	conn.send_buf_len = 0;
	queue_send(fd);
	return true;
}

void Ring::handle_plain_send_progress(
	int fd,
	Conn &conn,
	int res) {
	if (res > 0) {
		if (!conn.has_response) {
			conn.send_buf = conflux::file_io::FixedBuffer{};
			conn.send_buf_base_written = 0;
			conn.send_buf_len = 0;
			set_send_queued(conn, false);
			if (!conn.recv_armed && !conn.is_sse && !conn.is_ws && !conn.is_deferred) {
				queue_multishot_recv(fd);
			}
			return;
		}
		conn.written += static_cast<std::size_t>(res);
		if (conn.written < conn.own_response.size()) {
			queue_send(fd);
			return;
		}
		finish_plain_send(fd, conn);
	} else {
		set_send_queued(conn, false);
		conn.send_buf = conflux::file_io::FixedBuffer{};
		conn.send_buf_base_written = 0;
		conn.send_buf_len = 0;
		queue_close(fd);
	}
}

void Ring::handle_send(
	int fd,
	int res,
	std::uint32_t gen) {
	auto const ufd = static_cast<std::size_t>(fd);
	if (ufd >= fd_table.size() || fd_table[ufd].gen != gen) {
		return;
	}
	auto &conn = fd_table[ufd];
	if (retry_send_completion(fd, conn, res)) {
		return;
	}

#if CONFLUX_HAS_TLS
	if (handle_tls_send_progress(fd, conn, res)) {
		return;
	}
#endif
	if (handle_mapped_send_progress(fd, conn, res)) {
		return;
	}
	if (handle_streamed_header_send_progress(fd, conn, res)) {
		return;
	}
	if (fallback_failed_fixed_send_buffer(fd, conn, res)) {
		return;
	}
	handle_plain_send_progress(fd, conn, res);
}

void Ring::handle_send_zc(
	int fd,
	int res,
	conflux::uring::CqeFlags flags,
	std::uint32_t gen) {
	auto const ufd = static_cast<std::size_t>(fd);
	if (ufd >= fd_table.size()) {
		return;
	}
	auto &conn = fd_table[ufd];
	if (!conflux::http::send_zc_cqe_matches_connection(
			conn.gen,
			gen,
			conn.zc_state,
			flags.any(conflux::uring::cqe_flags::notif))) {
		return;
	}
	auto const is_mapped = conn.mapped_file != nullptr;
	auto const total = is_mapped ? conn.mapped_total : conn.own_response.size();
	auto const outcome = conflux::http::observe_send_zc_cqe(
		conn.zc_state,
		zc_counters_,
		conflux::http::SendZcCqeInput{
			.result = res,
			.notification = flags.any(conflux::uring::cqe_flags::notif),
			.more = flags.any(conflux::uring::cqe_flags::more),
			.copied = (static_cast<std::uint32_t>(res) & IORING_NOTIF_USAGE_ZC_COPIED) != 0,
			.enomem_error = res == -ENOMEM,
			.written_before = conn.written,
			.response_total = total,
		},
		send_zc_enabled_);
	conn.written += outcome.bytes_sent;
	if (conn.shutdown_requested && conn.zc_state.waiting_notification) {
		queue_close(fd);
		return;
	}
	switch (outcome.action) {
	case conflux::http::SendZcCqeAction::complete_response:
		if (is_mapped) {
			finish_mapped_send(fd, conn);
		} else {
			finish_plain_send(fd, conn);
		}
		break;
	case conflux::http::SendZcCqeAction::resubmit_response:
		if (is_mapped) {
			queue_send_mapped(fd);
		} else {
			queue_send(fd);
		}
		break;
	case conflux::http::SendZcCqeAction::close_after_error: fail_send(fd, conn); break;
	case conflux::http::SendZcCqeAction::close_after_notification:
		set_send_queued(conn, false);
		conn.own_response.clear();
		conn.mapped_file.reset();
		conn.closing = false; // queue_close early-returns when closing==true
		queue_close(fd);
		break;
	default: break;
	}
}

conflux::work::root::Task<void> do_streamed_splice(
	Ring *ring,
	int fd,
	std::uint32_t conn_gen,
	conflux::work::root::Task<std::size_t> splice_task) {
	try {
		auto const delivered = co_await std::move(splice_task);
		ring->on_streamed_splice_done(fd, conn_gen, delivered, {});
	} catch (...) { ring->on_streamed_splice_done(fd, conn_gen, std::size_t{0}, std::current_exception()); }
}

#if CONFLUX_HAS_TLS
conflux::work::root::Task<void> do_streamed_tls_chunk(
	Ring *ring,
	int fd,
	std::uint32_t conn_gen,
	std::size_t want,
	conflux::work::root::Task<conflux::file_io::FileReader::ReadFixedResult> read_task) {
	try {
		auto result = co_await std::move(read_task);
		ring->on_streamed_tls_chunk_done(fd, conn_gen, std::move(result.buffer), std::min(result.bytes, want), {});
	} catch (...) {
		ring->on_streamed_tls_chunk_done(fd, conn_gen, conflux::file_io::FixedBuffer{}, 0, std::current_exception());
	}
}
#endif // CONFLUX_HAS_TLS
