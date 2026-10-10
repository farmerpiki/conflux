module;
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>
#if CONFLUX_HAS_TLS
	#include <openssl/err.h>
	#include <openssl/ssl.h>
	#include <poll.h>
#endif
#include "cpu_features.hxx"
#include "simd_backend.hxx"

export module conflux.net.http.realtime;

import std;
import conflux.types;
import conflux.net.http.types;
export import conflux.net.http.server_types;
#if CONFLUX_HAS_TLS
import conflux.net.tls;
#endif
// GCC requires interface partitions imported by a primary interface to be reexported.
#if CONFLUX_BUILD_FUZZ || (defined(__GNUC__) && !defined(__clang__))
export import :support;
#else
import :support;
#endif
import conflux.utils;

export namespace conflux::http {

enum class SseOverflowPolicy : std::uint8_t {
	DropNewest,
	DropOldest,
	Disconnect,
};

constexpr conflux::http::OverflowPolicy to_overflow_policy(
	SseOverflowPolicy policy) noexcept {
	switch (policy) {
	case SseOverflowPolicy::DropNewest: return conflux::http::OverflowPolicy::drop_newest;
	case SseOverflowPolicy::DropOldest: return conflux::http::OverflowPolicy::drop_oldest;
	case SseOverflowPolicy::Disconnect: return conflux::http::OverflowPolicy::close_connection;
	}
	return conflux::http::OverflowPolicy::drop_newest;
}

constexpr SseOverflowPolicy sse_overflow_policy(
	conflux::http::OverflowPolicy policy) noexcept {
	switch (policy) {
	case conflux::http::OverflowPolicy::drop_oldest     : return SseOverflowPolicy::DropOldest;
	case conflux::http::OverflowPolicy::close_connection: return SseOverflowPolicy::Disconnect;
	case conflux::http::OverflowPolicy::drop_newest     :
	case conflux::http::OverflowPolicy::reject          :
	case conflux::http::OverflowPolicy::backpressure    : return SseOverflowPolicy::DropNewest;
	}
	return SseOverflowPolicy::DropNewest;
}

} // namespace conflux::http

namespace {

void ignore_noexcept_destructor_failure() noexcept {}

[[nodiscard]] std::string encode_sse_frame(
	std::optional<std::string_view> event,
	std::string_view data) {
	if (event && event->find_first_of("\r\n") != std::string_view::npos) {
		throw std::invalid_argument{"SSE event name must not contain newlines"};
	}
	std::string frame;
	frame.reserve(data.size() + (event ? event->size() + 9 : 0) + 16);
	if (event) {
		frame += "event: ";
		frame += *event;
		frame.push_back('\n');
	}
	std::size_t start = 0;
	for (std::size_t pos = 0; pos <= data.size(); ++pos) {
		if (pos != data.size() && data[pos] != '\r' && data[pos] != '\n') {
			continue;
		}
		frame += "data: ";
		frame.append(data.substr(start, pos - start));
		frame.push_back('\n');
		if (pos < data.size() && data[pos] == '\r' && pos + 1 < data.size() && data[pos + 1] == '\n') {
			++pos;
		}
		start = pos + 1;
	}
	frame.push_back('\n');
	return frame;
}

} // namespace

export namespace conflux::http {

struct SsePressureMetrics {
	std::uint64_t dropped_newest{};
	std::uint64_t dropped_oldest{};
	std::uint64_t disconnected_for_pressure{};
};

class SseChannel {
private:
	int efd_{};
	std::mutex mtx_{};
	std::queue<std::string> pending_{};
	std::atomic_flag closed_{};
	std::size_t queued_bytes_{0};
	std::size_t max_queue_bytes_{};
	SseOverflowPolicy overflow_{SseOverflowPolicy::DropNewest};
	std::atomic<std::size_t> dropped_{0};
	std::atomic<std::uint64_t> dropped_newest_{0};
	std::atomic<std::uint64_t> dropped_oldest_{0};
	std::atomic<std::uint64_t> disconnected_for_pressure_{0};
	std::vector<std::function<void()>> close_callbacks_{};

public:
	static constexpr std::size_t kDefaultMaxQueueBytes = std::size_t{4} * 1024 * 1024;

	SseChannel(SseChannel const &) = delete;
	SseChannel &operator =(SseChannel const &) = delete;
	SseChannel(SseChannel &&) = delete;
	SseChannel &operator =(SseChannel &&) = delete;
	explicit SseChannel(
		std::size_t max_queue_bytes = kDefaultMaxQueueBytes,
		SseOverflowPolicy overflow = SseOverflowPolicy::DropNewest)
		: efd_(::eventfd(0, EFD_CLOEXEC))
		, max_queue_bytes_(max_queue_bytes)
		, overflow_(overflow) {
		if (efd_ < 0) {
			throw std::system_error{errno, std::system_category(), "eventfd"};
		}
	}
	~SseChannel() noexcept {
		try {
			close();
		} catch (...) { ignore_noexcept_destructor_failure(); }
		::close(efd_);
	}
	// Returns true if the frame was enqueued, false if dropped (overflow).
	// Also returns false if the channel is closed, regardless of policy.
	// Channel takes ownership of frame.
	[[nodiscard]] bool send(
		std::string frame) {
		bool enqueued = false;
		bool wake = false;
		std::vector<std::function<void()>> callbacks;
		{
			std::scoped_lock const lk{mtx_};
			if (closed_.test()) {
				return false;
			}
			if (frame.empty()) {
				return true;
			}
			std::size_t const frame_bytes = frame.size();
			std::size_t const would_be = queued_bytes_ + frame_bytes;
			if (would_be > max_queue_bytes_ && max_queue_bytes_ != 0) {
				switch (overflow_) {
				case SseOverflowPolicy::DropNewest:
					dropped_.fetch_add(1, std::memory_order_relaxed);
					dropped_newest_.fetch_add(1, std::memory_order_relaxed);
					return false;
				case SseOverflowPolicy::DropOldest:
					if (frame_bytes > max_queue_bytes_) {
						dropped_.fetch_add(1, std::memory_order_relaxed);
						dropped_newest_.fetch_add(1, std::memory_order_relaxed);
						return false;
					}
					while (!pending_.empty() && queued_bytes_ + frame_bytes > max_queue_bytes_) {
						queued_bytes_ -= pending_.front().size();
						pending_.pop();
						dropped_.fetch_add(1, std::memory_order_relaxed);
						dropped_oldest_.fetch_add(1, std::memory_order_relaxed);
					}
					break;
				case SseOverflowPolicy::Disconnect:
					closed_.test_and_set();
					callbacks = std::move(close_callbacks_);
					dropped_.fetch_add(1, std::memory_order_relaxed);
					disconnected_for_pressure_.fetch_add(1, std::memory_order_relaxed);
					wake = true;
					break;
				}
			}
			if (!closed_.test()) {
				queued_bytes_ += frame_bytes;
				pending_.push(std::move(frame));
				enqueued = true;
				wake = true;
			}
		}
		for (auto &callback: callbacks) {
			try {
				callback();
			} catch (...) { conflux::utils::eprintln("SseChannel::send: close callback threw"); }
		}
		if (wake) {
			std::uint64_t v = 1;
			if (::write(efd_, &v, sizeof(v)) < 0 && errno != EAGAIN) {
				conflux::utils::eprintln(std::format("SseChannel::send: eventfd write: {}", strerror(errno)));
			}
		}
		return enqueued;
	}
	// Copy-safe view overload: callers may mutate or release the source buffer
	// immediately after this returns.
	[[nodiscard]] bool send_view(
		std::string_view frame) {
		return send(std::string{frame});
	}
	[[nodiscard]] bool send_event(
		std::string_view type,
		std::string_view data) {
		return send(encode_sse_frame(type, data));
	}
	void close() {
		if (closed_.test_and_set()) {
			return;
		} // already closed
		std::vector<std::function<void()>> callbacks;
		{
			std::scoped_lock const lk{mtx_};
			callbacks = std::move(close_callbacks_);
		}
		for (auto &callback: callbacks) {
			try {
				callback();
			} catch (...) {} // NOLINT(bugprone-empty-catch): event notification callbacks are best-effort.
		}
		std::uint64_t v = 1;
		if (::write(efd_, &v, sizeof(v)) < 0 && errno != EAGAIN) {
			conflux::utils::eprintln(std::format("SseChannel::close: eventfd write: {}", strerror(errno)));
		} // wake the io_uring poll
	}
	void on_close(
		std::function<void()> callback) {
		if (!closed_.test()) {
			std::scoped_lock const lk{mtx_};
			if (!closed_.test()) {
				close_callbacks_.push_back(std::move(callback));
				return;
			}
		}
		try {
			callback();
		} catch (...) {} // NOLINT(bugprone-empty-catch): close observer callbacks are best-effort.
	}
	[[nodiscard]] std::string drain() {
		std::scoped_lock const lk{mtx_};
		std::string result;
		while (!pending_.empty()) {
			result += pending_.front();
			pending_.pop();
		}
		queued_bytes_ = 0;
		return result;
	}
	[[nodiscard]] bool is_closed() const noexcept { return closed_.test(); }
	[[nodiscard]] int eventfd_fd() const noexcept { return efd_; }
	[[nodiscard]] std::size_t dropped_count() const noexcept { return dropped_.load(std::memory_order_relaxed); }
	[[nodiscard]] SsePressureMetrics pressure_metrics() const noexcept {
		return SsePressureMetrics{
			.dropped_newest = dropped_newest_.load(std::memory_order_relaxed),
			.dropped_oldest = dropped_oldest_.load(std::memory_order_relaxed),
			.disconnected_for_pressure = disconnected_for_pressure_.load(std::memory_order_relaxed),
		};
	}
	[[nodiscard]] SseOverflowPolicy overflow_policy() const noexcept { return overflow_; }
	[[nodiscard]] conflux::http::OverflowPolicy overflow_policy_vocabulary() const noexcept {
		return to_overflow_policy(overflow_);
	}
	[[nodiscard]] std::size_t max_queue_bytes() const noexcept { return max_queue_bytes_; }
};

// ---------------------------------------------------------------------------
// SseBroadcaster: fan-out pub/sub for SSE streams.
// ---------------------------------------------------------------------------
// Maintains a set of active SseChannel weak_ptrs.  broadcast() delivers an
// SSE event to every currently-connected subscriber.  Stale weak_ptrs are
// reaped on each broadcast call.
class SseBroadcaster {
public:
	SseBroadcaster() = default;
	~SseBroadcaster() = default;
	SseBroadcaster(SseBroadcaster const &) = delete;
	SseBroadcaster &operator =(SseBroadcaster const &) = delete;
	SseBroadcaster(SseBroadcaster &&) = delete;
	SseBroadcaster &operator =(SseBroadcaster &&) = delete;
	// Register a new subscriber.  Returns the SP to pass to Response::sse().
	std::shared_ptr<SseChannel> subscribe() {
		auto ch = std::shared_ptr<SseChannel>{new SseChannel()};
		std::scoped_lock const lk{mtx_};
		channels_.emplace_back(ch);
		return ch;
	}
	// Broadcast an SSE event to all active subscribers.
	void broadcast(
		std::string_view event,
		std::string_view data) {
		auto frame = encode_sse_frame(event, data);
		broadcast_raw(frame);
	}
	// Broadcast a data-only SSE message to all active subscribers.
	void broadcast_data(
		std::string_view data) {
		auto frame = encode_sse_frame(std::nullopt, data);
		broadcast_raw(frame);
	}
	// Number of currently-active subscribers (approximate; may include ones
	// that have just disconnected).
	[[nodiscard]] std::size_t subscriber_count() const {
		std::scoped_lock const lk{mtx_};
		return channels_.size();
	}

private:
	void broadcast_raw(
		std::string const &frame) {
		std::vector<std::shared_ptr<SseChannel>> subscribers;
		{
			std::scoped_lock const broadcast_lock{broadcast_mtx_};
			{
				std::scoped_lock const lk{mtx_};
				subscribers.reserve(channels_.size());
				std::erase_if(channels_, [&](std::weak_ptr<SseChannel> const &wch) {
					auto ch = wch.lock();
					if (!ch || ch->is_closed()) {
						return true;
					}
					subscribers.push_back(std::move(ch));
					return false;
				});
			}
			for (auto const &ch: subscribers) {
				auto _ = ch->send(frame);
			}
		}
	}
	mutable std::mutex mtx_;
	std::mutex broadcast_mtx_;
	std::vector<std::weak_ptr<SseChannel>> channels_;
};

} // namespace conflux::http

// WebSocket connection object passed to the WsHandler callback.
// Thread-safe for concurrent send; recv is single-consumer.
export namespace conflux::http {

class WsConn {
public:
	enum class Opcode : std::uint8_t {
		Text = 1,
		Binary = 2,
		Close = 8,
		Ping = 9,
		Pong = 10,
	};
	struct Frame {
		Opcode opcode{};
		std::string payload;
	};
	WsConn(WsConn const &) = delete;
	WsConn &operator =(WsConn const &) = delete;
	WsConn(WsConn &&) = delete;
	WsConn &operator =(WsConn &&) = delete;
	explicit WsConn(
		int fd,
		std::string initial_buf = {},
		std::shared_ptr<std::atomic<std::uint64_t>> pressure_counter = {})
		: fd_(fd)
		, pressure_counter_(std::move(pressure_counter))
		, buf_(std::move(initial_buf)) {}
#if CONFLUX_HAS_TLS
	// TLS std::variant: ssl must already have the handshake complete and be wired to
	// a socket BIO (SSL_set_fd called by the server before handing off).
	// initial_buf carries any plaintext bytes already decrypted before handoff.
	explicit WsConn(
		int fd,
		conflux::net_tls::UniqueSsl ssl,
		std::string initial_buf,
		std::shared_ptr<std::atomic<std::uint64_t>> pressure_counter = {})
		: fd_(fd)
		, ssl_(std::move(ssl))
		, pressure_counter_(std::move(pressure_counter))
		, buf_(std::move(initial_buf)) {
		int const flags = ::fcntl(fd_, F_GETFL, 0);
		if (flags < 0 || ::fcntl(fd_, F_SETFL, flags | O_NONBLOCK) < 0) {
			conflux::utils::eprintln(std::format("WsConn: fcntl O_NONBLOCK failed fd={} errno={}", fd_, errno));
			throw conflux::net_tls::TlsError{"WsConn: could not configure TLS socket"};
		}
	}
#endif
	~WsConn() noexcept {
		stop_keepalive();
		bool const notify = !closed_.test_and_set();
		auto const result = ::shutdown(fd_, SHUT_RDWR);
		if (result < 0 && errno != ENOTCONN) {
			conflux::utils::eprintln(std::format("WsConn teardown: shutdown failed fd={} errno={}", fd_, errno));
		}
		if (notify) {
			notify_close_noexcept();
		}
		if (keepalive_thread_.joinable()) {
			keepalive_thread_.join();
		}
	}
	std::optional<Frame> recv() {
		while (true) {
			realtime_support::FrameHeader hdr{};
			if (!read_ws_frame_header(hdr)) {
				return std::nullopt;
			}
			auto payload = read_ws_payload(hdr);
			if (!payload) {
				return std::nullopt;
			}
			auto const opcode_raw = hdr.opcode;
			if ((opcode_raw & 0x08U) != 0) {
				if (handle_ws_control_frame(hdr, *payload)) {
					continue;
				}
				return std::nullopt;
			}
			if (opcode_raw == 0x0U) {
				auto frame = handle_ws_continuation_frame(hdr.fin, std::move(*payload));
				if (!frame && is_open()) {
					continue;
				}
				return frame;
			}
			auto frame = handle_ws_data_frame(hdr.fin, opcode_raw, std::move(*payload));
			if (!frame && is_open()) {
				continue;
			}
			return frame;
		}
	}
	[[nodiscard]] bool send_text(
		std::string_view data) {
		if (!realtime_support::utf8_is_valid(data)) {
			throw std::invalid_argument{"WebSocket text must be valid UTF-8"};
		}
		bool ok = false;
		{
			std::scoped_lock const lk{send_mtx_};
			ok = do_send_frame(1, std::as_bytes(std::span{data}));
		}
		if (!ok) {
			mark_remote_close_noexcept();
		}
		return ok;
	}
	[[nodiscard]] bool send_binary(
		std::span<std::byte const> data) {
		bool ok = false;
		{
			std::scoped_lock const lk{send_mtx_};
			ok = do_send_frame(2, data);
		}
		if (!ok) {
			mark_remote_close_noexcept();
		}
		return ok;
	}
	[[nodiscard]] bool send_ping(
		std::string_view data = {}) {
		if (data.size() > 125) {
			throw std::invalid_argument{"WsConn::send_ping: payload exceeds 125-std::byte control frame limit"};
		}
		bool ok = false;
		{
			std::scoped_lock const lk{send_mtx_};
			ok = do_send_frame(9, std::as_bytes(std::span{data}));
		}
		if (!ok) {
			mark_remote_close_noexcept();
		}
		return ok;
	}
	void close(
		std::uint16_t code = 1000,
		std::string_view reason = {}) {
		if (!realtime_support::is_valid_close_code(code)) {
			throw std::invalid_argument{"WsConn::close: invalid close code"};
		}
		if (reason.size() > 123) {
			throw std::invalid_argument{
				"WsConn::close: reason exceeds 123-std::byte limit (control frame payload std::max 125)"};
		}
		if (!realtime_support::utf8_is_valid(reason)) {
			throw std::invalid_argument{"WsConn::close: reason must be valid UTF-8"};
		}
		if (closed_.test_and_set()) {
			return;
		}
		stop_keepalive();
		std::array<char, 2> code_bytes{static_cast<char>(code >> 8), static_cast<char>(code & 0xFF)};
		std::string payload{code_bytes.data(), 2};
		payload += reason;
		{
			std::unique_lock const lk{send_mtx_, std::try_to_lock};
			if (lk.owns_lock()) {
				auto _ = do_send_frame(8, std::as_bytes(std::span{payload}));
			}
		}
		auto const result = ::shutdown(fd_, SHUT_RDWR);
		if (result < 0 && errno != ENOTCONN) {
			conflux::utils::eprintln(std::format("WsConn::close: shutdown failed fd={} errno={}", fd_, errno));
		}
		notify_close_noexcept();
	}
	[[nodiscard]] bool is_open() const noexcept { return !closed_.test(); }
	[[nodiscard]] int fd() const noexcept { return fd_; }
	void on_close(
		std::function<void()> callback) {
		if (closed_.test()) {
			invoke_close_callback(callback);
			return;
		}
		{
			std::scoped_lock const lk{close_mtx_};
			if (!closed_.test()) {
				close_callbacks_.push_back(std::move(callback));
				return;
			}
		}
		invoke_close_callback(callback);
	}
	// Start a background keepalive std::thread that sends a Ping frame every
	// interval_ms milliseconds.  The std::thread exits when the connection closes.
	// Multiple calls are ignored after the first.
	void start_keepalive(
		unsigned interval_ms) {
		if (keepalive_thread_.joinable()) {
			return; // already started
		}
		keepalive_thread_ = std::jthread([this, interval_ms](std::stop_token const &st) {
			std::unique_lock lk{keepalive_mtx_};
			while (is_open()) {
				if (keepalive_cv_.wait_for(lk, std::chrono::milliseconds{interval_ms}, [this, &st] {
						return st.stop_requested() || !is_open();
					})) {
					break;
				}
				lk.unlock();
				auto _ = send_ping();
				lk.lock();
			}
		});
	}

private:
	static void invoke_close_callback(
		std::function<void()> const &callback) noexcept {
		try {
			callback();
		} catch (...) {} // NOLINT(bugprone-empty-catch): close observer callbacks are best-effort.
	}
	void notify_close_noexcept() noexcept {
		std::vector<std::function<void()>> callbacks;
		{
			std::scoped_lock const lk{close_mtx_};
			callbacks = std::move(close_callbacks_);
		}
		for (auto &callback: callbacks) {
			invoke_close_callback(callback);
		}
	}
	void mark_remote_close_noexcept() noexcept {
		if (closed_.test_and_set()) {
			return;
		}
		notify_close_noexcept();
		stop_keepalive();
	}
	void stop_keepalive() noexcept {
		if (!keepalive_thread_.joinable()) {
			return;
		}
		keepalive_thread_.request_stop();
		keepalive_cv_.notify_all();
	}
	void note_pressure_close_noexcept() noexcept {
		if (pressure_counter_ && !pressure_counted_.test_and_set()) {
			pressure_counter_->fetch_add(1, std::memory_order_relaxed);
		}
	}
	static constexpr std::uint64_t kMaxMessageSize = 16ULL * 1024 * 1024;

	int fd_;
#if CONFLUX_HAS_TLS
	conflux::net_tls::UniqueSsl ssl_{};
	std::mutex tls_mtx_;
#endif
	std::atomic_flag closed_{};
	std::atomic_flag pressure_counted_{};
	std::shared_ptr<std::atomic<std::uint64_t>> pressure_counter_;
	std::mutex send_mtx_;
	std::mutex close_mtx_;
	std::mutex keepalive_mtx_;
	std::condition_variable keepalive_cv_;
	std::jthread keepalive_thread_{};
	std::vector<std::function<void()>> close_callbacks_{};
	std::string buf_;
	std::size_t buf_pos_{};
	std::optional<Opcode> frag_opcode_{};
	std::string frag_payload_{};
	[[nodiscard]] std::size_t buffered_size() const noexcept { return buf_.size() - buf_pos_; }
	[[nodiscard]] char const *buffered_data() const noexcept { return buf_.data() + buf_pos_; }
	bool fill(
		std::size_t n) {
		while (buffered_size() < n) {
			if (buf_pos_ > 0 && (buf_pos_ >= 4096 || buf_pos_ * 2 >= buf_.size())) {
				buf_.erase(0, buf_pos_);
				buf_pos_ = 0;
			}
			std::array<char, 4096> tmp{};
#if CONFLUX_HAS_TLS
			if (ssl_) {
				int rc{};
				int error{};
				{
					std::scoped_lock lock{tls_mtx_};
					ERR_clear_error();
					errno = 0;
					rc = SSL_read(ssl_.get(), tmp.data(), static_cast<int>(tmp.size()));
					if (rc <= 0) {
						error = SSL_get_error(ssl_.get(), rc);
					}
				}
				if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE) {
					if (realtime_support::ws_tls_wait_fd(
							fd_,
							error == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT,
							closed_)) {
						continue;
					}
				}
				if (rc <= 0) {
					mark_remote_close_noexcept();
					return false;
				}
				buf_.append(tmp.data(), static_cast<std::size_t>(rc));
				continue;
			}
#endif
			auto rc = ::recv(fd_, tmp.data(), tmp.size(), 0);
			if (rc < 0 && errno == EINTR) {
				continue;
			}
			if (rc <= 0) {
				mark_remote_close_noexcept();
				return false;
			}
			buf_.append(tmp.data(), static_cast<std::size_t>(rc));
		}
		return true;
	}
	void consume(
		std::size_t n) {
		buf_pos_ += n;
		if (buf_pos_ >= buf_.size()) {
			buf_.clear();
			buf_pos_ = 0;
		}
	}
	void emit_ws_protocol_close() {
		auto const b0 = static_cast<std::uint8_t>(buf_[buf_pos_]);
		if ((b0 & 0x70U) != 0) {
			close(1002, "rsv bits set");
		} else if (std::uint8_t const op = b0 & 0x0FU; (op >= 0x3U && op <= 0x7U) || op >= 0xBU) {
			close(1002, "reserved opcode");
		} else {
			close(1002, "unmasked frame");
		}
	}
	[[nodiscard]] bool read_ws_frame_header(
		realtime_support::FrameHeader &hdr) {
		if (!fill(2)) {
			return false;
		}
		auto const pre = realtime_support::parse_frame_header(std::as_bytes(std::span{buffered_data(), 2}), hdr);
		if (pre == realtime_support::FrameParseStatus::ProtocolError) {
			emit_ws_protocol_close();
			return false;
		}
		if (pre == realtime_support::FrameParseStatus::ControlTooLarge) {
			close(1002, "invalid control frame");
			return false;
		}
		auto const b1 = static_cast<std::uint8_t>(buf_[buf_pos_ + 1]);
		std::uint64_t const len7 = b1 & 0x7FU;
		std::size_t const header_needed = 2 + (len7 == 126 ? 2 : len7 == 127 ? 8 : 0) + 4;
		if (!fill(header_needed)) {
			return false;
		}
		auto const status =
			realtime_support::parse_frame_header(std::as_bytes(std::span{buffered_data(), header_needed}), hdr);
		if (status != realtime_support::FrameParseStatus::Ok) {
			if (status == realtime_support::FrameParseStatus::ProtocolError) {
				close(1002, "invalid frame header");
			} else if (status == realtime_support::FrameParseStatus::ControlTooLarge) {
				close(1002, "invalid control frame");
			}
			return false;
		}
		consume(hdr.header_size);
		return true;
	}
	[[nodiscard]] std::optional<std::string> read_ws_payload(
		realtime_support::FrameHeader const &hdr) {
		auto const plen = hdr.payload_len;
		if (plen > kMaxMessageSize) {
			close(1009, "message too big");
			return std::nullopt;
		}
		if ((hdr.opcode & 0x08U) == 0 && (frag_payload_.size() + plen) > kMaxMessageSize) {
			close(1009, "message too big");
			return std::nullopt;
		}
		if (!fill(static_cast<std::size_t>(plen))) {
			return std::nullopt;
		}
		std::string payload(buffered_data(), static_cast<std::size_t>(plen));
		consume(static_cast<std::size_t>(plen));
		unmask_ws_payload(payload, hdr.mask);
		return payload;
	}
	static void unmask_ws_payload(
		std::string &payload,
		std::array<std::uint8_t, 4> const &mask_key) {
#if defined(CONFLUX_STDSIMD) && CONFLUX_SIMD_SELECTION_DIRECT
		constexpr std::size_t kStdsimdThreshold = 32;
		if (payload.size() >= kStdsimdThreshold) {
			conflux_ws_unmask_stdsimd(
				reinterpret_cast<unsigned char *>(payload.data()),
				payload.size(),
				mask_key.data());
		} else
#elif defined(CONFLUX_STDSIMD) && CONFLUX_SIMD_SELECTION_RUNTIME
		constexpr std::size_t kStdsimdThreshold = 32;
		if (payload.size() >= kStdsimdThreshold && conflux_cpu_supports_avx2()) {
			conflux_ws_unmask_stdsimd(
				reinterpret_cast<unsigned char *>(payload.data()),
				payload.size(),
				mask_key.data());
		} else
#endif
		{
			for (std::size_t i = 0; i < payload.size(); ++i) {
				payload[i] = static_cast<char>(
					static_cast<unsigned char>(payload[i])
					^ mask_key[i & 3]); // NOLINT(cppcoreguidelines-pro-bounds-constant-A-index)
			}
		}
	}
	[[nodiscard]] bool handle_ws_control_frame(
		realtime_support::FrameHeader const &hdr,
		std::string const &payload) {
		if (hdr.opcode == 0x9U) {
			bool ok = false;
			{
				std::scoped_lock const lk{send_mtx_};
				ok = do_send_frame(10, std::as_bytes(std::span{payload}));
			}
			if (!ok) {
				mark_remote_close_noexcept();
			}
			return true;
		}
		if (hdr.opcode == 0xAU) {
			return true;
		}
		if (hdr.opcode != 0x8U) {
			close(1002, "reserved opcode");
			return false;
		}
		if (hdr.payload_len == 1) {
			close(1002, "invalid close payload");
			return false;
		}
		std::uint16_t echo_code = 1000;
		if (hdr.payload_len >= 2) {
			echo_code = static_cast<std::uint16_t>(
				(static_cast<unsigned>(static_cast<std::uint8_t>(payload[0])) << 8U)
				| static_cast<unsigned>(static_cast<std::uint8_t>(payload[1])));
			if (!realtime_support::is_valid_close_code(echo_code)) {
				close(1002, "invalid close code");
				return false;
			}
			if (payload.size() > 2 && !realtime_support::utf8_is_valid(std::string_view{payload}.substr(2))) {
				close(1007, "invalid utf-8");
				return false;
			}
		}
		close(echo_code, {});
		return false;
	}
	[[nodiscard]] std::optional<Frame> handle_ws_continuation_frame(
		bool fin,
		std::string payload) {
		if (!frag_opcode_) {
			close(1002, "std::unexpected continuation");
			return std::nullopt;
		}
		frag_payload_.append(payload);
		if (!fin) {
			return std::nullopt;
		}
		auto const final_op = *frag_opcode_;
		std::string final_payload = std::move(frag_payload_);
		frag_opcode_.reset();
		frag_payload_.clear();
		if (final_op == Opcode::Text && !realtime_support::utf8_is_valid(final_payload)) {
			close(1007, "invalid utf-8");
			return std::nullopt;
		}
		return Frame{.opcode = final_op, .payload = std::move(final_payload)};
	}
	[[nodiscard]] std::optional<Frame> handle_ws_data_frame(
		bool fin,
		std::uint8_t opcode_raw,
		std::string payload) {
		if (opcode_raw != 0x1U && opcode_raw != 0x2U) {
			close(1002, "reserved opcode");
			return std::nullopt;
		}
		if (frag_opcode_) {
			close(1002, "nested data frame");
			return std::nullopt;
		}
		auto const opcode = static_cast<Opcode>(opcode_raw);
		if (!fin) {
			frag_opcode_ = opcode;
			frag_payload_ = std::move(payload);
			return std::nullopt;
		}
		if (opcode == Opcode::Text && !realtime_support::utf8_is_valid(payload)) {
			close(1007, "invalid utf-8");
			return std::nullopt;
		}
		return Frame{.opcode = opcode, .payload = std::move(payload)};
	}
	// Send a WebSocket frame over either TLS or plain socket.
	bool do_send_frame(
		std::uint8_t opcode,
		std::span<std::byte const> payload) {
		bool ok = false;
#if CONFLUX_HAS_TLS
		if (ssl_) {
			ok = realtime_support::ws_tls_send_frame(ssl_.get(), fd_, tls_mtx_, closed_, opcode, payload);
		} else
#endif
		{
			ok = realtime_support::ws_send_frame(fd_, opcode, payload);
		}
		if (!ok) {
			note_pressure_close_noexcept();
		}
		return ok;
	}
};
// Token carried in Response.ws_upgrade to signal a 101 WebSocket upgrade.
struct WsUpgrade {
	std::string accept_key;
	conflux::http::CloneableFunction<void(conflux::http::RequestView const &, WsConn &)> handler;
};

} // namespace conflux::http
