// Structured access logging middleware: emits one JSON-line per request.
// Format: {"ts":"ISO8601","method":"GET","path":"/...","status":200,
//          "bytes":1234,"elapsed_ms":12,"remote":""[,"app":"name"]}
// Optional daily log rotation: the file is reopened whenever the UTC date changes.
module;
#include <cerrno>
#include <ctime>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

export module conflux.net.structured_log;
import std;
import conflux.types;
import conflux.file_io_sync;
import conflux.net.http.types;
import conflux.net.http.json_string;
import conflux.net.router;
import conflux.net.http.response;
import conflux.utils;
namespace conflux::http::structured_log_detail {

class LogSink;

} // namespace conflux::http::structured_log_detail
export namespace conflux::http {

class StructuredLogCounters {
	struct State {
		std::atomic<std::uint64_t> written_lines{};
		std::atomic<std::uint64_t> dropped_lines{};
		std::atomic<std::uint64_t> write_errors{};
	};
	std::shared_ptr<State> state_{std::make_shared<State>()};

	void record_written_() const noexcept { state_->written_lines.fetch_add(1, std::memory_order_relaxed); }
	void record_dropped_() const noexcept { state_->dropped_lines.fetch_add(1, std::memory_order_relaxed); }
	void record_error_() const noexcept { state_->write_errors.fetch_add(1, std::memory_order_relaxed); }
	friend class structured_log_detail::LogSink;

public:
	[[nodiscard]] std::uint64_t written_lines() const noexcept {
		return state_->written_lines.load(std::memory_order_relaxed);
	}
	[[nodiscard]] std::uint64_t dropped_lines() const noexcept {
		return state_->dropped_lines.load(std::memory_order_relaxed);
	}
	[[nodiscard]] std::uint64_t write_errors() const noexcept {
		return state_->write_errors.load(std::memory_order_relaxed);
	}
};
struct StructuredLogOptions {
	// Path to the log file. Empty = write to stderr.
	std::string log_file;
	// Rotate to a new file each UTC day. Only meaningful when log_file is set.
	// The suffix ".YYYY-MM-DD" is appended to log_file before opening.
	bool daily_rotate{false};
	// Optional application name added as "app" field to every line.
	std::string app_name;
	std::size_t max_queued_lines{4096};
	std::size_t max_queued_bytes{4U * 1024U * 1024U};
	StructuredLogCounters counters{};
};

} // namespace conflux::http
namespace conflux::http::structured_log_detail {

class LogSink {
public:
	explicit LogSink(
		std::string path,
		bool daily_rotate,
		std::size_t max_queued_lines,
		std::size_t max_queued_bytes,
		StructuredLogCounters counters)
		: path_(std::move(path))
		, daily_rotate_(daily_rotate)
		, max_queued_lines_(max_queued_lines)
		, max_queued_bytes_(max_queued_bytes)
		, counters_(std::move(counters)) {
		if (max_queued_lines_ == 0 || max_queued_bytes_ == 0) {
			throw std::invalid_argument{"structured_log: queue bounds must be positive"};
		}
		if (path_.empty()) {
			auto descriptor =
				conflux::file_io_sync::blocking_open_file("/proc/self/fd/2", O_WRONLY | O_APPEND | O_NONBLOCK);
			if (descriptor) {
				file_ = std::move(*descriptor);
				set_atomic_write_limit_();
			} else {
				struct stat metadata{};
				if (::fstat(STDERR_FILENO, &metadata) == 0 && S_ISSOCK(metadata.st_mode)) {
					file_ = conflux::file_io_sync::UniqueFd{::fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, 0)};
					socket_sink_ = static_cast<bool>(file_);
				}
			}
		}
		writer_ = std::thread{[this] { run_(); }};
	}
	~LogSink() noexcept {
		{
			std::scoped_lock const lock{queue_mtx_};
			stopping_ = true;
		}
		queue_ready_.notify_one();
		if (writer_.joinable()) {
			writer_.join();
		}
	}
	LogSink(LogSink const &) = delete;
	LogSink &operator =(LogSink const &) = delete;
	void write(
		std::string line) noexcept {
		try {
			{
				std::scoped_lock const lock{queue_mtx_};
				if (stopping_
					|| queue_.size() >= max_queued_lines_
					|| line.size() > max_queued_bytes_ - queued_bytes_) {
					counters_.record_dropped_();
					return;
				}
				auto const line_bytes = line.size();
				queue_.push_back(std::move(line));
				queued_bytes_ += line_bytes;
			}
			queue_ready_.notify_one();
		} catch (...) { counters_.record_dropped_(); }
	}

private:
	void run_() noexcept {
		sigset_t blocked{};
		if (::sigemptyset(&blocked) != 0
			|| ::sigaddset(&blocked, SIGPIPE) != 0
			|| ::pthread_sigmask(SIG_BLOCK, &blocked, nullptr) != 0) {
			counters_.record_error_();
			return;
		}
		for (;;) {
			std::string line;
			{
				std::unique_lock lock{queue_mtx_};
				queue_ready_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
				if (queue_.empty()) {
					if (stopping_) {
						return;
					}
					continue;
				}
				line = std::move(queue_.front());
				queue_.pop_front();
				queued_bytes_ -= line.size();
			}
			write_line_(line);
		}
	}
	void write_line_(
		std::string &line) noexcept {
		try {
			maybe_rotate();
			int const fd = current_fd();
			if (fd < 0) {
				counters_.record_error_();
				return;
			}
			line.push_back('\n');
			if (line.size() > atomic_write_limit_) {
				counters_.record_dropped_();
				return;
			}
			if (socket_sink_) {
				if (socket_needs_newline_) {
					auto const result = ::send(fd, "\n", 1, MSG_DONTWAIT | MSG_NOSIGNAL);
					if (result != 1) {
						counters_.record_dropped_();
						return;
					}
					socket_needs_newline_ = false;
				}
				ssize_t result;
				do {
					result = ::send(fd, line.data(), line.size(), MSG_DONTWAIT | MSG_NOSIGNAL);
				} while (result < 0 && errno == EINTR);
				if (result == static_cast<ssize_t>(line.size())) {
					counters_.record_written_();
				} else if (result >= 0 || errno == EAGAIN || errno == EWOULDBLOCK) {
					socket_needs_newline_ = result > 0;
					counters_.record_dropped_();
				} else {
					counters_.record_error_();
				}
				return;
			}
			auto bytes = std::as_bytes(std::span{line});
			auto const written = conflux::file_io_sync::blocking_write_all_fd(fd, bytes);
			if (written) {
				counters_.record_written_();
			} else if (written.error().code().value() == EAGAIN || written.error().code().value() == EWOULDBLOCK) {
				counters_.record_dropped_();
			} else {
				counters_.record_error_();
			}
		} catch (...) { counters_.record_error_(); }
	}
	[[nodiscard]] int current_fd() const noexcept { return file_.fd(); }
	void maybe_rotate() {
		if (path_.empty()) {
			return;
		}
		auto now = std::chrono::system_clock::now();
		auto tt = std::chrono::system_clock::to_time_t(now);
		tm tm_val{};
		::gmtime_r(&tt, &tm_val);
		int const today = ((tm_val.tm_year + 1900) * 10000) + ((tm_val.tm_mon + 1) * 100) + tm_val.tm_mday;
		if (today == current_day_ && file_) {
			return;
		}

		file_.reset();

		std::string fpath = path_;
		if (daily_rotate_) {
			fpath += std::format(".{:04d}-{:02d}-{:02d}", tm_val.tm_year + 1900, tm_val.tm_mon + 1, tm_val.tm_mday);
		}
		auto file = conflux::file_io_sync::blocking_open_file(fpath, O_WRONLY | O_CREAT | O_APPEND | O_NONBLOCK, 0644);
		if (file) {
			file_ = std::move(*file);
			set_atomic_write_limit_();
		}
		current_day_ = today;
	}
	void set_atomic_write_limit_() noexcept {
		atomic_write_limit_ = std::numeric_limits<std::size_t>::max();
		struct stat metadata{};
		if (::fstat(file_.fd(), &metadata) != 0) {
			counters_.record_error_();
			file_.reset();
			return;
		}
		if (S_ISFIFO(metadata.st_mode)) {
			auto const limit = ::fpathconf(file_.fd(), _PC_PIPE_BUF);
			if (limit <= 0) {
				counters_.record_error_();
				file_.reset();
				return;
			}
			atomic_write_limit_ = static_cast<std::size_t>(limit);
		}
	}
	std::size_t atomic_write_limit_{std::numeric_limits<std::size_t>::max()};
	std::string path_;
	bool daily_rotate_;
	std::size_t max_queued_lines_;
	std::size_t max_queued_bytes_;
	StructuredLogCounters counters_;
	std::mutex queue_mtx_;
	std::condition_variable queue_ready_;
	std::deque<std::string> queue_;
	std::size_t queued_bytes_{};
	bool stopping_{false};
	bool socket_sink_{};
	bool socket_needs_newline_{};
	std::thread writer_;
	conflux::file_io_sync::UniqueFd file_{};
	int current_day_{-1};
};

void write_response_log(
	LogSink &sink,
	std::string_view app_name,
	std::string_view method,
	std::string_view path,
	std::string_view remote,
	Response const &resp,
	std::chrono::steady_clock::time_point t0) {
	auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();

	auto now = std::chrono::system_clock::now();
	auto tt = std::chrono::system_clock::to_time_t(now);
	tm tm_val{};
	::gmtime_r(&tt, &tm_val);
	auto ts = std::format(
		"{:04d}-{:02d}-{:02d}T{:02d}:{:02d}:{:02d}Z",
		tm_val.tm_year + 1900,
		tm_val.tm_mon + 1,
		tm_val.tm_mday,
		tm_val.tm_hour,
		tm_val.tm_min,
		tm_val.tm_sec);

	std::string line;
	line.reserve(128 + ts.size() + method.size() + path.size() + remote.size() + app_name.size());
	line += R"({"ts":)";
	conflux::http::detail::append_json_string(line, ts);
	line += R"(,"method":)";
	conflux::http::detail::append_json_string(line, method);
	line += R"(,"path":)";
	conflux::http::detail::append_json_string(line, path);
	line += R"(,"status":)";
	conflux::http::detail::append_decimal(line, resp.status);
	line += R"(,"bytes":)";
	conflux::http::detail::append_decimal(line, resp.content_length());
	line += R"(,"elapsed_ms":)";
	conflux::http::detail::append_decimal(line, ms);
	line += R"(,"remote":)";
	conflux::http::detail::append_json_string(line, remote);
	if (!app_name.empty()) {
		line += R"(,"app":)";
		conflux::http::detail::append_json_string(line, app_name);
	}
	line += '}';
	sink.write(std::move(line));
}

} // namespace conflux::http::structured_log_detail
export namespace conflux::http {

Router::Middleware structured_log_middleware(
	StructuredLogOptions opts = {}) {
	std::string app_name = std::move(opts.app_name);
	auto sink = std::make_shared<structured_log_detail::LogSink>(
		std::move(opts.log_file),
		opts.daily_rotate,
		opts.max_queued_lines,
		opts.max_queued_bytes,
		std::move(opts.counters));

	return [sink, app_name = std::move(app_name)](
			   conflux::http::RequestView const &req,
			   conflux::http::Router::Handler const &next) -> conflux::http::Response {
		auto t0 = std::chrono::steady_clock::now();
		auto resp = next(req);
		if (resp.is_deferred()) {
			auto _ = resp.deferred_response_ptr()->on_complete(
				[sink,
				 app_name,
				 t0,
				 method = std::string{req.method},
				 path = std::string{req.path},
				 remote = std::string{req.remote_addr}](Response const &ready) {
					structured_log_detail::write_response_log(*sink, app_name, method, path, remote, ready, t0);
				});
		} else {
			structured_log_detail::write_response_log(*sink, app_name, req.method, req.path, req.remote_addr, resp, t0);
		}
		return resp;
	};
}

} // namespace conflux::http
