// Structured access logging middleware: emits one JSON-line per request.
// Format: {"ts":"ISO8601","method":"GET","path":"/...","status":200,
//          "bytes":1234,"elapsed_ms":12,"remote":""[,"app":"name"]}
// Optional daily log rotation: the file is reopened whenever the UTC date changes.
module;
#include <ctime>
#include <fcntl.h>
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
			stderr_ = true;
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
			auto bytes = std::as_bytes(std::span{line});
			if (conflux::file_io_sync::blocking_write_all_fd(fd, bytes)) {
				counters_.record_written_();
			} else {
				counters_.record_error_();
			}
		} catch (...) { counters_.record_error_(); }
	}
	[[nodiscard]] int current_fd() const noexcept { return stderr_ ? STDERR_FILENO : file_.fd(); }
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
		auto file = conflux::file_io_sync::blocking_open_file(fpath, O_WRONLY | O_CREAT | O_APPEND, 0644);
		if (!file) {
			conflux::utils::eprintln(std::format("structured_log: open '{}' failed: {}", fpath, file.error().what()));
		} else {
			file_ = std::move(*file);
		}
		current_day_ = today;
	}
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
	std::thread writer_;
	bool stderr_{false};
	conflux::file_io_sync::UniqueFd file_{};
	int current_day_{-1};
};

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
		line.reserve(128 + ts.size() + req.method.size() + req.path.size() + req.remote_addr.size() + app_name.size());
		line += R"({"ts":)";
		conflux::http::detail::append_json_string(line, ts);
		line += R"(,"method":)";
		conflux::http::detail::append_json_string(line, req.method);
		line += R"(,"path":)";
		conflux::http::detail::append_json_string(line, req.path);
		line += R"(,"status":)";
		conflux::http::detail::append_decimal(line, resp.status);
		line += R"(,"bytes":)";
		conflux::http::detail::append_decimal(line, resp.content_length());
		line += R"(,"elapsed_ms":)";
		conflux::http::detail::append_decimal(line, ms);
		line += R"(,"remote":)";
		conflux::http::detail::append_json_string(line, req.remote_addr);
		if (!app_name.empty()) {
			line += R"(,"app":)";
			conflux::http::detail::append_json_string(line, app_name);
		}
		line += '}';
		sink->write(std::move(line));
		return resp;
	};
}

} // namespace conflux::http
