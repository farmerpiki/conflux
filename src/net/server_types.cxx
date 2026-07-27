module;
#include <cerrno>
#include <fcntl.h>

export module conflux.net.http.server_types;

import std;
import conflux.types;
import conflux.net.http.types;
import conflux.file_io;
import conflux.utils;
import conflux.work.root;

// ---------------------------------------------------------------------------
// HTTP server run/telemetry types shared across the primary module and its
// partitions.
// ---------------------------------------------------------------------------

export namespace conflux::http {

enum class UploadErrorKind : std::uint8_t {
	malformed_body,
	disconnected,
	timeout,
	cancelled,
	body_too_large,
	content_length_mismatch,
	io_error,
};

struct UploadError {
	UploadErrorKind kind{};
	std::string detail{};
};

[[nodiscard]] constexpr std::string_view upload_error_code(
	UploadErrorKind kind) noexcept {
	switch (kind) {
	case UploadErrorKind::malformed_body         : return "malformed_body";
	case UploadErrorKind::disconnected           : return "disconnected";
	case UploadErrorKind::timeout                : return "timeout";
	case UploadErrorKind::cancelled              : return "cancelled";
	case UploadErrorKind::body_too_large         : return "body_too_large";
	case UploadErrorKind::content_length_mismatch: return "content_length_mismatch";
	case UploadErrorKind::io_error               : return "io_error";
	}
	return "io_error";
}

struct UploadChunk {
	using value_type = std::span<std::byte const>;

	value_type value{};

	[[nodiscard]] constexpr value_type get() const noexcept { return value; }
	[[nodiscard]] constexpr value_type operator *() const noexcept { return value; }
	[[nodiscard]] constexpr value_type bytes() const noexcept { return value; }
	[[nodiscard]] std::string_view text_view() const noexcept {
		if (value.empty()) {
			return {};
		}
		return {reinterpret_cast<char const *>(value.data()), value.size()};
	}
};

using UploadReadResult = std::expected<std::optional<UploadChunk>, UploadError>;

struct UploadSaveOptions {
	bool overwrite{};
	bool create_parent_dirs{};
	std::optional<std::uint64_t> max_bytes{};
	std::size_t buffer_size = std::size_t{128} * 1024;
};

struct UploadSaveResult {
	std::filesystem::path path;
	std::uint64_t bytes_written{};
};

namespace detail {

class UploadBodyState : public std::enable_shared_from_this<UploadBodyState> {
	using PendingReadSource = conflux::work::root::TaskSource<UploadReadResult>;

	mutable std::mutex mutex_{};
	std::deque<std::string> chunks_{};
	std::string active_chunk_{};
	std::optional<UploadError> terminal_error_{};
	bool eof_{};
	bool read_pending_{};
	std::optional<PendingReadSource> pending_read_{};
	std::optional<std::uint64_t> content_length_{};
	std::uint64_t bytes_read_{};
	std::uint64_t bytes_received_{};
	std::size_t body_limit_{};
	std::size_t queue_capacity_{16};
	bool consumer_abandoned_{};
	bool prelude_rejected_{};
	bool multipart_parse_error_{};

	[[nodiscard]] UploadReadResult locked_next_result() {
		if (terminal_error_) {
			return std::unexpected{*terminal_error_};
		}
		if (!chunks_.empty()) {
			active_chunk_ = std::move(chunks_.front());
			chunks_.pop_front();
			bytes_read_ += active_chunk_.size();
			auto span = std::as_bytes(std::span{active_chunk_.data(), active_chunk_.size()});
			return std::optional<UploadChunk>{UploadChunk{.value = span}};
		}
		if (eof_) {
			return std::optional<UploadChunk>{};
		}
		return std::unexpected{
			UploadError{.kind = UploadErrorKind::cancelled, .detail = "upload read is not ready"}
        };
	}

	[[nodiscard]] std::optional<PendingReadSource> take_pending_locked() {
		read_pending_ = false;
		return std::move(pending_read_);
	}

	static void complete_pending(
		std::optional<PendingReadSource> pending,
		UploadReadResult result) {
		if (pending) {
			auto _ = pending->try_set_value(conflux::work::root::Success<UploadReadResult>{std::move(result)});
		}
	}

public:
	UploadBodyState() = default;
	explicit UploadBodyState(
		std::optional<std::uint64_t> content_length,
		std::size_t queue_capacity = 16) noexcept
		: content_length_{content_length}
		, queue_capacity_{queue_capacity == 0 ? 1 : queue_capacity} {}
	UploadBodyState(UploadBodyState const &) = delete;
	UploadBodyState &operator =(UploadBodyState const &) = delete;
	UploadBodyState(UploadBodyState &&) = delete;
	UploadBodyState &operator =(UploadBodyState &&) = delete;

	[[nodiscard]] conflux::work::root::Task<UploadReadResult> read() {
		std::optional<UploadReadResult> immediate;
		std::optional<conflux::work::root::Task<UploadReadResult>> task;
		std::optional<UploadReadResult> pending_ready;
		std::optional<PendingReadSource> pending;
		{
			std::scoped_lock const lk{mutex_};
			if (terminal_error_ || !chunks_.empty() || eof_) {
				immediate = locked_next_result();
			} else if (read_pending_) {
				terminal_error_ = UploadError{
					.kind = UploadErrorKind::cancelled,
					.detail = "concurrent UploadBody::read() is not allowed"};
				consumer_abandoned_ = true;
				chunks_.clear();
				active_chunk_.clear();
				pending_ready = std::unexpected{*terminal_error_};
				pending = take_pending_locked();
				immediate = std::unexpected{*terminal_error_};
			} else {
				auto [read_task, source] = conflux::work::root::make_task_source<UploadReadResult>();
				pending_read_ = std::move(source);
				read_pending_ = true;
				task = std::move(read_task);
			}
		}
		if (pending_ready) {
			complete_pending(std::move(pending), std::move(*pending_ready));
		}
		if (immediate) {
			co_return std::move(*immediate);
		}
		co_return co_await std::move(*task);
	}

	[[nodiscard]] std::optional<std::uint64_t> content_length() const noexcept {
		std::scoped_lock const lk{mutex_};
		return content_length_;
	}
	[[nodiscard]] std::uint64_t bytes_read() const noexcept {
		std::scoped_lock const lk{mutex_};
		return bytes_read_;
	}
	void set_body_limit(
		std::size_t limit) noexcept {
		std::scoped_lock const lk{mutex_};
		body_limit_ = limit;
	}
	void mark_prelude_rejected() noexcept {
		std::scoped_lock const lk{mutex_};
		prelude_rejected_ = true;
	}

	[[nodiscard]] std::expected<void, UploadError> push(
		std::string chunk) {
		std::optional<UploadReadResult> ready;
		std::optional<PendingReadSource> pending;
		std::optional<UploadError> rejected;
		{
			std::scoped_lock const lk{mutex_};
			if (terminal_error_ || eof_) {
				return {};
			}
			if (body_limit_ != 0 && (chunk.size() > body_limit_ || bytes_received_ > body_limit_ - chunk.size())) {
				terminal_error_ =
					UploadError{.kind = UploadErrorKind::body_too_large, .detail = "upload exceeds body limit"};
				chunks_.clear();
				active_chunk_.clear();
				if (read_pending_) {
					ready = std::unexpected{*terminal_error_};
					pending = take_pending_locked();
				}
				rejected = *terminal_error_;
			}
			if (!rejected) {
				bytes_received_ += chunk.size();
				if (!read_pending_ && chunks_.size() >= queue_capacity_) {
					return std::unexpected{
						UploadError{.kind = UploadErrorKind::io_error, .detail = "upload stream queue is full"}
                    };
				}
				chunks_.push_back(std::move(chunk));
				if (read_pending_) {
					ready = locked_next_result();
					pending = take_pending_locked();
				}
			}
		}
		if (ready) {
			complete_pending(std::move(pending), std::move(*ready));
		}
		if (rejected) {
			return std::unexpected{std::move(*rejected)};
		}
		return {};
	}

	void finish() {
		std::optional<UploadReadResult> ready;
		std::optional<PendingReadSource> pending;
		{
			std::scoped_lock const lk{mutex_};
			eof_ = true;
			if (read_pending_ && chunks_.empty()) {
				ready = std::optional<UploadChunk>{};
				pending = take_pending_locked();
			} else if (read_pending_) {
				ready = locked_next_result();
				pending = take_pending_locked();
			}
		}
		if (ready) {
			complete_pending(std::move(pending), std::move(*ready));
		}
	}

	void fail(
		UploadError error) {
		std::optional<UploadReadResult> ready;
		std::optional<PendingReadSource> pending;
		{
			std::scoped_lock const lk{mutex_};
			terminal_error_ = std::move(error);
			chunks_.clear();
			active_chunk_.clear();
			if (read_pending_) {
				ready = std::unexpected{*terminal_error_};
				pending = take_pending_locked();
			}
		}
		if (ready) {
			complete_pending(std::move(pending), std::move(*ready));
		}
	}

	void abandon_consumer() {
		{
			std::scoped_lock const lk{mutex_};
			consumer_abandoned_ = true;
		}
		fail(
			UploadError{
				.kind = UploadErrorKind::cancelled,
				.detail = "upload body was destroyed before it was consumed or discarded"});
	}
	[[nodiscard]] std::optional<UploadErrorKind> terminal_error_kind() const noexcept {
		std::scoped_lock const lk{mutex_};
		if (!terminal_error_) {
			return std::nullopt;
		}
		return terminal_error_->kind;
	}
	[[nodiscard]] bool consumer_abandoned() const noexcept {
		std::scoped_lock const lk{mutex_};
		return consumer_abandoned_;
	}
	[[nodiscard]] bool prelude_rejected() const noexcept {
		std::scoped_lock const lk{mutex_};
		return prelude_rejected_;
	}
	void mark_multipart_parse_error() noexcept {
		std::scoped_lock const lk{mutex_};
		multipart_parse_error_ = true;
	}
	[[nodiscard]] bool take_multipart_parse_error() noexcept {
		std::scoped_lock const lk{mutex_};
		return std::exchange(multipart_parse_error_, false);
	}
};

} // namespace detail

class UploadBody {
	std::shared_ptr<detail::UploadBodyState> state_{};

public:
	UploadBody() = default;
	explicit UploadBody(
		std::shared_ptr<detail::UploadBodyState> state) noexcept
		: state_{std::move(state)} {}
	UploadBody(
		UploadBody &&other) noexcept
		: state_{std::exchange(other.state_, {})} {}
	UploadBody &operator =(
		UploadBody &&other) noexcept {
		if (this != &other) {
			if (state_) {
				state_->abandon_consumer();
			}
			state_ = std::exchange(other.state_, {});
		}
		return *this;
	}
	UploadBody(UploadBody const &) = delete;
	UploadBody &operator =(UploadBody const &) = delete;
	~UploadBody() = default;

	[[nodiscard]] explicit operator bool() const noexcept { return state_ != nullptr; }
	[[nodiscard]] conflux::work::root::Task<UploadReadResult> read() {
		if (!state_) {
			co_return std::unexpected{
				UploadError{.kind = UploadErrorKind::cancelled, .detail = "upload body is not available"}
            };
		}
		co_return co_await state_->read();
	}
	[[nodiscard]] std::optional<std::uint64_t> content_length() const noexcept {
		return state_ ? state_->content_length() : std::nullopt;
	}
	[[nodiscard]] std::uint64_t bytes_read() const noexcept { return state_ ? state_->bytes_read() : 0; }
	[[nodiscard]] conflux::work::root::Task<std::expected<void, UploadError>> discard() {
		while (true) {
			auto read_result = co_await read();
			if (!read_result) {
				co_return std::unexpected{std::move(read_result).error()};
			}
			if (!*read_result) {
				co_return {};
			}
		}
	}
	[[nodiscard]] conflux::work::root::Task<std::expected<UploadSaveResult, UploadError>> save_to(
		std::filesystem::path path,
		UploadSaveOptions opts = {}) {
		auto *reader = conflux::file_io::current_file_reader();
		if (reader == nullptr) {
			co_return std::unexpected{
				UploadError{
							.kind = UploadErrorKind::io_error,
							.detail = "UploadBody::save_to requires an active async file reader"}
            };
		}
		if (opts.create_parent_dirs) {
			auto const parent = path.parent_path();
			if (!parent.empty()) {
				std::filesystem::path current;
				try {
					for (auto const &part: parent) {
						current /= part;
						if (current == parent.root_path()) {
							continue;
						}
						try {
							co_await reader->async_mkdir(current.string(), 0755);
						} catch (conflux::IoError const &e) {
							if (e.errnum() != EEXIST) {
								throw;
							}
						}
					}
				} catch (std::exception const &e) {
					co_return std::unexpected{
						UploadError{.kind = UploadErrorKind::io_error, .detail = e.what()}
                    };
				} catch (...) {
					co_return std::unexpected{
						UploadError{
									.kind = UploadErrorKind::io_error,
									.detail = "UploadBody::save_to failed to create parent directories"}
                    };
				}
			}
		}
		auto path_text = path.string();
		auto cleanup_partial = [&]() -> conflux::work::root::Task<void> {
			try {
				co_await reader->async_unlink(AT_FDCWD, path_text);
			} catch (...) {} // NOLINT(bugprone-empty-catch): best-effort cleanup after save failure.
		};
		std::uint64_t bytes_written{};
		bool opened{};
		std::optional<UploadError> caught_error;
		try {
			auto flags = O_WRONLY | O_CREAT;
			flags |= opts.overwrite ? O_TRUNC : O_EXCL;
			auto file = co_await reader->async_open(AT_FDCWD, path_text, flags, 0644);
			opened = true;
			while (true) {
				auto next = co_await read();
				if (!next) {
					if (opened) {
						co_await cleanup_partial();
					}
					co_return std::unexpected{std::move(next).error()};
				}
				if (!*next) {
					co_return UploadSaveResult{.path = std::move(path), .bytes_written = bytes_written};
				}
				auto chunk = (*next)->bytes();
				if (opts.max_bytes && chunk.size() > *opts.max_bytes - std::min(bytes_written, *opts.max_bytes)) {
					co_await cleanup_partial();
					co_return std::unexpected{
						UploadError{
									.kind = UploadErrorKind::body_too_large,
									.detail = "upload exceeds save_to max_bytes"}
                    };
				}
				while (!chunk.empty()) {
					auto const write_size =
						opts.buffer_size == 0 ? chunk.size() : std::min(chunk.size(), opts.buffer_size);
					auto wrote = co_await reader->write_into(file, bytes_written, chunk.first(write_size));
					if (wrote == 0) {
						co_await cleanup_partial();
						co_return std::unexpected{
							UploadError{.kind = UploadErrorKind::io_error, .detail = "file write made no progress"}
                        };
					}
					bytes_written += wrote;
					chunk = chunk.subspan(wrote);
				}
			}
		} catch (std::exception const &e) {
			caught_error = UploadError{.kind = UploadErrorKind::io_error, .detail = e.what()};
		} catch (...) {
			caught_error = UploadError{.kind = UploadErrorKind::io_error, .detail = "UploadBody::save_to failed"};
		}
		if (opened) {
			co_await cleanup_partial();
		}
		co_return std::unexpected{std::move(*caught_error)};
	}
};

struct MultipartUploadOptions {
	std::size_t max_part_header_bytes = std::size_t{16} * 1024;
	std::size_t max_part_headers{100};
	std::size_t max_parts{1000};
	std::size_t max_data_event_bytes = std::size_t{64} * 1024;
};

struct MultipartPartBegin {
	conflux::http::HttpFieldsView headers{true};
	std::string_view name{};
	std::string_view filename{};
	std::string_view content_type{"text/plain"};

	[[nodiscard]] bool is_file() const noexcept { return !filename.empty(); }
};

struct MultipartPartData {
	UploadChunk chunk{};

	[[nodiscard]] UploadChunk::value_type get() const noexcept { return chunk.get(); }
	[[nodiscard]] UploadChunk::value_type operator *() const noexcept { return chunk.get(); }
	[[nodiscard]] UploadChunk::value_type bytes() const noexcept { return chunk.bytes(); }
	[[nodiscard]] std::string_view text_view() const noexcept { return chunk.text_view(); }
};

struct MultipartPartEnd {};

using MultipartUploadEvent = std::variant<MultipartPartBegin, MultipartPartData, MultipartPartEnd>;
using MultipartUploadReadResult = std::expected<std::optional<MultipartUploadEvent>, UploadError>;

class MultipartUpload {
	enum class ParseState : std::uint8_t {
		preamble,
		headers,
		data,
		epilogue,
		done,
	};

	struct BoundaryCandidate {
		std::size_t pos{};
		bool final{};
	};

	std::shared_ptr<detail::UploadBodyState> upload_state_{};
	UploadBody body_{};
	MultipartUploadOptions options_{};
	std::string delimiter_{};
	std::string data_marker_{};
	std::string buffer_{};
	std::string header_storage_{};
	conflux::http::HttpFieldsView event_headers_{true};
	std::string event_data_{};
	std::optional<UploadError> terminal_error_{};
	ParseState state_{ParseState::preamble};
	std::size_t part_count_{};
	bool input_eof_{};

	[[nodiscard]] static std::string_view extract_parameter(
		std::string_view header,
		std::string_view name) noexcept {
		for (auto const param: conflux::http::header_params(header)) {
			if (!param.has_value || !conflux::http::ascii_iequals(param.name, name)) {
				continue;
			}
			auto value = conflux::utils::trim(param.value);
			if (value.empty() || value.front() != '"') {
				return value;
			}
			value.remove_prefix(1);
			bool escaped = false;
			for (std::size_t i = 0; i < value.size(); ++i) {
				char const c = value[i];
				if (escaped) {
					escaped = false;
					continue;
				}
				if (c == '\\') {
					escaped = true;
					continue;
				}
				if (c == '"') {
					return value.substr(0, i);
				}
			}
			return value;
		}
		return {};
	}

	[[nodiscard]] static bool valid_boundary(
		std::string_view boundary) noexcept {
		return !boundary.empty()
			&& boundary.size() <= 70
			&& boundary.back() != ' '
			&& std::ranges::all_of(boundary, [](char c) {
				   auto const u = static_cast<unsigned char>(c);
				   return u >= 0x20U && u < 0x7fU;
			   });
	}

	[[nodiscard]] static bool valid_header_name(
		std::string_view name) noexcept {
		if (name.empty()) {
			return false;
		}
		return std::ranges::all_of(name, [](char c) {
			auto const u = static_cast<unsigned char>(c);
			return u < 0x80U
				&& ((c >= '0' && c <= '9')
					|| (c >= 'a' && c <= 'z')
					|| (c >= 'A' && c <= 'Z')
					|| std::string_view{"!#$%&'*+-.^_`|~"}.contains(c));
		});
	}

	[[nodiscard]] MultipartUploadReadResult fail(
		std::string detail) {
		terminal_error_ = UploadError{.kind = UploadErrorKind::malformed_body, .detail = std::move(detail)};
		if (upload_state_) {
			upload_state_->mark_multipart_parse_error();
		}
		return std::unexpected{*terminal_error_};
	}

	[[nodiscard]] conflux::work::root::Task<std::expected<bool, UploadError>> fill() {
		if (input_eof_) {
			co_return false;
		}
		auto next = co_await body_.read();
		if (!next) {
			terminal_error_ = std::move(next).error();
			co_return std::unexpected{*terminal_error_};
		}
		if (!*next) {
			input_eof_ = true;
			co_return false;
		}
		buffer_.append((*next)->text_view());
		co_return true;
	}

	[[nodiscard]] std::optional<BoundaryCandidate> find_initial_boundary(
		bool &incomplete) const noexcept {
		incomplete = false;
		std::size_t search = 0;
		while (search < buffer_.size()) {
			auto const pos = buffer_.find(delimiter_, search);
			if (pos == std::string::npos) {
				return std::nullopt;
			}
			bool const at_line_start = pos == 0 || (pos >= 2 && buffer_.substr(pos - 2, 2) == "\r\n");
			if (!at_line_start) {
				search = pos + 1;
				continue;
			}
			auto const after = pos + delimiter_.size();
			if (buffer_.size() < after + 2) {
				incomplete = !input_eof_;
				return std::nullopt;
			}
			if (buffer_.compare(after, 2, "--") == 0) {
				auto const line_end = after + 2;
				if (buffer_.size() == line_end) {
					if (!input_eof_) {
						incomplete = true;
						return std::nullopt;
					}
					return BoundaryCandidate{.pos = pos, .final = true};
				}
				if (buffer_.size() < line_end + 2) {
					if (!input_eof_) {
						incomplete = true;
						return std::nullopt;
					}
					search = pos + 1;
					continue;
				}
				if (buffer_.compare(line_end, 2, "\r\n") == 0) {
					return BoundaryCandidate{.pos = pos, .final = true};
				}
				search = pos + 1;
				continue;
			}
			if (buffer_.compare(after, 2, "\r\n") == 0) {
				return BoundaryCandidate{.pos = pos, .final = false};
			}
			search = pos + 1;
		}
		return std::nullopt;
	}

	[[nodiscard]] std::optional<BoundaryCandidate> find_data_boundary(
		bool &incomplete) const noexcept {
		incomplete = false;
		std::size_t search = 0;
		while (search < buffer_.size()) {
			auto const pos = buffer_.find(data_marker_, search);
			if (pos == std::string::npos) {
				return std::nullopt;
			}
			auto const after = pos + data_marker_.size();
			if (buffer_.size() < after + 2) {
				incomplete = !input_eof_;
				return std::nullopt;
			}
			if (buffer_.compare(after, 2, "--") == 0) {
				auto const line_end = after + 2;
				if (buffer_.size() == line_end) {
					if (!input_eof_) {
						incomplete = true;
						return std::nullopt;
					}
					return BoundaryCandidate{.pos = pos, .final = true};
				}
				if (buffer_.size() < line_end + 2) {
					if (!input_eof_) {
						incomplete = true;
						return std::nullopt;
					}
					search = pos + 1;
					continue;
				}
				if (buffer_.compare(line_end, 2, "\r\n") == 0) {
					return BoundaryCandidate{.pos = pos, .final = true};
				}
				search = pos + 1;
				continue;
			}
			if (buffer_.compare(after, 2, "\r\n") == 0) {
				return BoundaryCandidate{.pos = pos, .final = false};
			}
			search = pos + 1;
		}
		return std::nullopt;
	}

	[[nodiscard]] MultipartUploadReadResult emit_data(
		std::size_t size) {
		size = std::min(size, options_.max_data_event_bytes == 0 ? size : options_.max_data_event_bytes);
		event_data_.assign(buffer_.data(), size);
		buffer_.erase(0, size);
		auto bytes = std::as_bytes(std::span{event_data_.data(), event_data_.size()});
		return std::optional<MultipartUploadEvent>{MultipartPartData{.chunk = UploadChunk{.value = bytes}}};
	}

	[[nodiscard]] MultipartUploadReadResult parse_part_headers(
		std::size_t headers_end) {
		if (++part_count_ > options_.max_parts) {
			return fail("multipart part count exceeds limit");
		}
		header_storage_.assign(buffer_.data(), headers_end);
		buffer_.erase(0, headers_end + 4);
		event_headers_.clear();
		std::size_t header_count = 0;
		std::size_t pos = 0;
		auto const headers_view = std::string_view{header_storage_};
		while (pos < header_storage_.size()) {
			auto const line_end = headers_view.find("\r\n", pos);
			auto const line =
				line_end == std::string::npos ? headers_view.substr(pos) : headers_view.substr(pos, line_end - pos);
			auto const colon = line.find(':');
			if (colon == std::string_view::npos) {
				return fail("malformed multipart part header");
			}
			auto const name = line.substr(0, colon);
			auto const value = conflux::utils::trim(line.substr(colon + 1));
			if (!valid_header_name(name)) {
				return fail("invalid multipart part header name");
			}
			if (++header_count > options_.max_part_headers) {
				return fail("multipart part header count exceeds limit");
			}
			event_headers_.emplace_back(name, value);
			if (line_end == std::string::npos) {
				break;
			}
			pos = line_end + 2;
		}
		auto const disposition = event_headers_["content-disposition"];
		auto const part_content_type = event_headers_["content-type"];
		state_ = ParseState::data;
		return std::optional<MultipartUploadEvent>{
			MultipartPartBegin{
							   .headers = event_headers_,
							   .name = extract_parameter(disposition, "name"),
							   .filename = extract_parameter(disposition, "filename"),
							   .content_type = part_content_type.empty() ? std::string_view{"text/plain"} : part_content_type}
        };
	}

public:
	MultipartUpload() = default;
	explicit MultipartUpload(
		std::shared_ptr<detail::UploadBodyState> state,
		std::string_view content_type,
		MultipartUploadOptions options = {})
		: upload_state_{state}
		, body_{std::move(state)}
		, options_{options} {
		auto const media_end = content_type.find(';');
		auto const media_type = conflux::utils::trim(content_type.substr(0, media_end));
		auto const boundary = extract_parameter(content_type, "boundary");
		if (!conflux::http::ascii_iequals(media_type, "multipart/form-data")) {
			terminal_error_ = UploadError{
				.kind = UploadErrorKind::malformed_body,
				.detail = "MultipartUpload requires multipart/form-data"};
			if (upload_state_) {
				upload_state_->mark_multipart_parse_error();
			}
			return;
		}
		if (!valid_boundary(boundary)) {
			terminal_error_ = UploadError{
				.kind = UploadErrorKind::malformed_body,
				.detail = "multipart boundary is missing or invalid"};
			if (upload_state_) {
				upload_state_->mark_multipart_parse_error();
			}
			return;
		}
		delimiter_.reserve(boundary.size() + 2);
		delimiter_ = "--";
		delimiter_ += boundary;
		data_marker_.reserve(delimiter_.size() + 2);
		data_marker_ = "\r\n";
		data_marker_ += delimiter_;
	}
	MultipartUpload(MultipartUpload const &) = delete;
	MultipartUpload &operator =(MultipartUpload const &) = delete;
	MultipartUpload(MultipartUpload &&) noexcept = default;
	MultipartUpload &operator =(MultipartUpload &&) noexcept = default;
	~MultipartUpload() = default;

	[[nodiscard]] std::optional<std::uint64_t> content_length() const noexcept { return body_.content_length(); }
	[[nodiscard]] std::uint64_t bytes_read() const noexcept { return body_.bytes_read(); }

	[[nodiscard]] conflux::work::root::Task<MultipartUploadReadResult> read() {
		if (terminal_error_) {
			co_return std::unexpected{*terminal_error_};
		}
		event_headers_.clear();
		header_storage_.clear();
		event_data_.clear();
		for (;;) {
			switch (state_) {
			case ParseState::preamble:
				{
					bool incomplete = false;
					auto const candidate = find_initial_boundary(incomplete);
					if (candidate) {
						auto const after = candidate->pos + delimiter_.size();
						buffer_.erase(0, after + 2);
						state_ = candidate->final ? ParseState::epilogue : ParseState::headers;
						continue;
					}
					if (input_eof_) {
						co_return fail("multipart opening boundary is missing");
					}
					if (!incomplete) {
						auto const retain = delimiter_.size() + 3;
						if (buffer_.size() > retain) {
							buffer_.erase(0, buffer_.size() - retain);
						}
					}
					auto filled = co_await fill();
					if (!filled) {
						co_return std::unexpected{std::move(filled).error()};
					}
					continue;
				}
			case ParseState::headers:
				{
					auto const headers_end = buffer_.find("\r\n\r\n");
					if (headers_end != std::string::npos) {
						if (headers_end > options_.max_part_header_bytes) {
							co_return fail("multipart part headers exceed byte limit");
						}
						co_return parse_part_headers(headers_end);
					}
					if (buffer_.size() > options_.max_part_header_bytes || input_eof_) {
						co_return fail(
							input_eof_ ? "multipart part headers are truncated" :
										 "multipart part headers exceed byte limit");
					}
					auto filled = co_await fill();
					if (!filled) {
						co_return std::unexpected{std::move(filled).error()};
					}
					continue;
				}
			case ParseState::data:
				{
					bool incomplete = false;
					auto const candidate = find_data_boundary(incomplete);
					if (candidate) {
						if (candidate->pos != 0) {
							co_return emit_data(candidate->pos);
						}
						auto const after = data_marker_.size();
						buffer_.erase(0, after + 2);
						state_ = candidate->final ? ParseState::epilogue : ParseState::headers;
						co_return std::optional<MultipartUploadEvent>{MultipartPartEnd{}};
					}
					std::size_t safe_bytes = 0;
					if (incomplete) {
						auto const pos = buffer_.rfind(data_marker_);
						safe_bytes = pos == std::string::npos ? 0 : pos;
					} else if (buffer_.size() >= data_marker_.size()) {
						safe_bytes = buffer_.size() - (data_marker_.size() - 1);
					}
					if (safe_bytes != 0) {
						co_return emit_data(safe_bytes);
					}
					if (input_eof_) {
						if (!buffer_.empty()) {
							co_return emit_data(buffer_.size());
						}
						co_return fail("multipart closing boundary is missing");
					}
					auto filled = co_await fill();
					if (!filled) {
						co_return std::unexpected{std::move(filled).error()};
					}
					continue;
				}
			case ParseState::epilogue:
				buffer_.clear();
				if (!input_eof_) {
					auto filled = co_await fill();
					if (!filled) {
						co_return std::unexpected{std::move(filled).error()};
					}
					continue;
				}
				state_ = ParseState::done;
				co_return std::optional<MultipartUploadEvent>{};
			case ParseState::done: co_return std::optional<MultipartUploadEvent>{};
			}
		}
	}

	[[nodiscard]] conflux::work::root::Task<std::expected<void, UploadError>> discard() {
		while (true) {
			auto next = co_await read();
			if (!next) {
				co_return std::unexpected{std::move(next).error()};
			}
			if (!*next) {
				co_return {};
			}
		}
	}
};

class RequestRingRef {
	void *ptr_{};

public:
	RequestRingRef() noexcept = default;
	template<class Ring>
	explicit RequestRingRef(
		Ring &ring) noexcept
		: ptr_{std::addressof(ring)} {}
	template<class Ring>
	[[nodiscard]] Ring &as() const noexcept {
		return *static_cast<Ring *>(ptr_);
	}
	template<class Ring>
	[[nodiscard]] operator Ring &() const noexcept {
		return as<Ring>();
	}
	[[nodiscard]] explicit operator bool() const noexcept { return ptr_ != nullptr; }
};

struct RequestContext {
	RequestRingRef ring;
	std::shared_ptr<detail::UploadBodyState> upload_body;
};

} // namespace conflux::http

export namespace conflux::http {

// NOLINTNEXTLINE(performance-enum-size)
enum class RunStatus : std::uint8_t {
	stopped_normally,
	fatal_cq_overflow,
	fatal_cq_overflow_no_nodrop,
	fatal_submit_wait_ebadr,
	fatal_internal_exception,
};

} // namespace conflux::http

export namespace conflux::http {

struct SendZcMetrics {
	std::uint64_t attempts{};
	std::uint64_t plain_attempts{};
	std::uint64_t mapped_attempts{};
	std::uint64_t bytes_requested{};
	std::uint64_t bytes_sent{};
	std::uint64_t notifications{};
	std::uint64_t copied_notifications{};
	std::uint64_t sends_without_notification{};
	std::uint64_t errors_enomem{};
	std::uint64_t errors_other{};
	std::uint64_t fallback_regular_send{};
	std::uint64_t tls_bypass{};
	std::uint64_t tls_bypass_bytes{};
	std::uint64_t adaptive_disable_count{};
};

} // namespace conflux::http

export namespace conflux::http {

enum class HttpRejectReason : std::uint8_t {
	none,
	malformed_request,
	request_line_too_large,
	header_line_too_large,
	header_block_too_large,
	too_many_headers,
	missing_host,
	duplicate_host,
	malformed_content_length,
	duplicate_content_length,
	content_length_with_transfer_encoding,
	unsupported_transfer_encoding,
	invalid_transfer_encoding,
	invalid_chunk,
	body_too_large,
	expectation_failed,
	header_timeout,
	body_timeout,
};

[[nodiscard]] constexpr std::string_view reject_reason_code(
	HttpRejectReason reason) noexcept {
	switch (reason) {
	case HttpRejectReason::none                                 : return "none";
	case HttpRejectReason::malformed_request                    : return "malformed_request";
	case HttpRejectReason::request_line_too_large               : return "request_line_too_large";
	case HttpRejectReason::header_line_too_large                : return "header_line_too_large";
	case HttpRejectReason::header_block_too_large               : return "header_block_too_large";
	case HttpRejectReason::too_many_headers                     : return "too_many_headers";
	case HttpRejectReason::missing_host                         : return "missing_host";
	case HttpRejectReason::duplicate_host                       : return "duplicate_host";
	case HttpRejectReason::malformed_content_length             : return "malformed_content_length";
	case HttpRejectReason::duplicate_content_length             : return "duplicate_content_length";
	case HttpRejectReason::content_length_with_transfer_encoding: return "content_length_with_transfer_encoding";
	case HttpRejectReason::unsupported_transfer_encoding        : return "unsupported_transfer_encoding";
	case HttpRejectReason::invalid_transfer_encoding            : return "invalid_transfer_encoding";
	case HttpRejectReason::invalid_chunk                        : return "invalid_chunk";
	case HttpRejectReason::body_too_large                       : return "body_too_large";
	case HttpRejectReason::expectation_failed                   : return "expectation_failed";
	case HttpRejectReason::header_timeout                       : return "header_timeout";
	case HttpRejectReason::body_timeout                         : return "body_timeout";
	}
	return "malformed_request";
}

[[nodiscard]] constexpr std::string_view reject_reason_diagnostic_code(
	HttpRejectReason reason) noexcept {
	switch (reason) {
	case HttpRejectReason::header_block_too_large: return "http.reject.header_block_too_large";
	case HttpRejectReason::content_length_with_transfer_encoding:
		return "http.reject.content_length_with_transfer_encoding";
	default: return reject_reason_code(reason);
	}
}

[[nodiscard]] constexpr int reject_reason_status(
	HttpRejectReason reason) noexcept {
	switch (reason) {
	case HttpRejectReason::request_line_too_large: return 414;
	case HttpRejectReason::header_line_too_large :
	case HttpRejectReason::header_block_too_large:
	case HttpRejectReason::too_many_headers      : return 431;
	case HttpRejectReason::body_too_large        : return 413;
	case HttpRejectReason::expectation_failed    : return 417;
	case HttpRejectReason::header_timeout        :
	case HttpRejectReason::body_timeout          : return 408;
	case HttpRejectReason::none                  : return 200;
	default                                      : return 400;
	}
}

[[nodiscard]] constexpr std::string_view reject_reason_detail(
	HttpRejectReason reason) noexcept {
	switch (reason) {
	case HttpRejectReason::malformed_request       : return "request syntax is invalid";
	case HttpRejectReason::request_line_too_large  : return "request line exceeds the configured limit";
	case HttpRejectReason::header_line_too_large   : return "a header line exceeds the configured limit";
	case HttpRejectReason::header_block_too_large  : return "request headers exceed the configured aggregate limit";
	case HttpRejectReason::too_many_headers        : return "request contains too many headers";
	case HttpRejectReason::missing_host            : return "HTTP/1.1 request is missing a Host header";
	case HttpRejectReason::duplicate_host          : return "HTTP/1.1 request contains more than one Host header";
	case HttpRejectReason::malformed_content_length: return "Content-Length is not a valid decimal length";
	case HttpRejectReason::duplicate_content_length: return "request contains more than one Content-Length header";
	case HttpRejectReason::content_length_with_transfer_encoding:
		return "request contains both Content-Length and Transfer-Encoding";
	case HttpRejectReason::unsupported_transfer_encoding: return "Transfer-Encoding is not supported for this request";
	case HttpRejectReason::invalid_transfer_encoding    : return "Transfer-Encoding header is invalid";
	case HttpRejectReason::invalid_chunk                : return "chunked request body framing is invalid";
	case HttpRejectReason::body_too_large               : return "request body exceeds the configured limit";
	case HttpRejectReason::expectation_failed           : return "request Expect header cannot be satisfied";
	case HttpRejectReason::header_timeout               : return "request headers were not received before the timeout";
	case HttpRejectReason::body_timeout                 : return "request body was not received before the timeout";
	case HttpRejectReason::none                         : return "";
	}
	return "request syntax is invalid";
}

struct HttpServerObservabilityHooks {
	std::function<void(HttpRejectReason, int)> rejection = {};
};

struct HttpRejectionMetrics {
	std::uint64_t malformed_request{};
	std::uint64_t request_line_too_large{};
	std::uint64_t header_line_too_large{};
	std::uint64_t header_block_too_large{};
	std::uint64_t too_many_headers{};
	std::uint64_t missing_host{};
	std::uint64_t duplicate_host{};
	std::uint64_t malformed_content_length{};
	std::uint64_t duplicate_content_length{};
	std::uint64_t content_length_with_transfer_encoding{};
	std::uint64_t unsupported_transfer_encoding{};
	std::uint64_t invalid_transfer_encoding{};
	std::uint64_t invalid_chunk{};
	std::uint64_t body_too_large{};
	std::uint64_t expectation_failed{};
	std::uint64_t header_timeout{};
	std::uint64_t body_timeout{};
};

} // namespace conflux::http

export namespace conflux::http {

enum class SendZcPendingAction : std::uint8_t {
	none,
	complete_response,
	resubmit_response,
	close_after_error,
};

enum class SendZcCqeAction : std::uint8_t {
	none,
	complete_response,
	resubmit_response,
	close_after_error,
	close_after_notification,
};

struct SendZcCqeState {
	bool waiting_notification{};
	bool close_after_notification{};
	SendZcPendingAction after_notification{SendZcPendingAction::none};
};

struct SendZcCqeInput {
	int result{};
	bool notification{};
	bool more{};
	bool copied{};
	bool enomem_error{};
	std::size_t written_before{};
	std::size_t response_total{};
};

struct SendZcCqeOutcome {
	SendZcCqeAction action{SendZcCqeAction::none};
	std::size_t bytes_sent{};
	bool adaptive_disabled{};
};

[[nodiscard]] bool send_zc_cqe_matches_connection(
	std::uint32_t connection_generation,
	std::uint32_t cqe_generation,
	SendZcCqeState const &state,
	bool notification) noexcept {
	if (connection_generation == cqe_generation) {
		return true;
	}
	return notification
		&& state.waiting_notification
		&& state.close_after_notification
		&& connection_generation == cqe_generation + 1;
}

[[nodiscard]] SendZcCqeOutcome observe_send_zc_cqe(
	SendZcCqeState &state,
	conflux::http::SendZcMetrics &metrics,
	SendZcCqeInput input,
	bool &send_zc_enabled) noexcept {
	SendZcCqeOutcome out{};
	if (input.notification) {
		++metrics.notifications;
		if (input.copied) {
			++metrics.copied_notifications;
			if (send_zc_enabled
				&& metrics.attempts >= 1024
				&& metrics.bytes_requested >= std::size_t{16} * 1024 * 1024
				&& metrics.copied_notifications * 10 > metrics.notifications * 9) {
				send_zc_enabled = false;
				++metrics.adaptive_disable_count;
				out.adaptive_disabled = true;
			}
		}
		state.waiting_notification = false;
		if (state.close_after_notification) {
			state.close_after_notification = false;
			state.after_notification = SendZcPendingAction::none;
			out.action = SendZcCqeAction::close_after_notification;
			return out;
		}
		auto const action = state.after_notification;
		state.after_notification = SendZcPendingAction::none;
		switch (action) {
		case SendZcPendingAction::complete_response: out.action = SendZcCqeAction::complete_response; break;
		case SendZcPendingAction::resubmit_response: out.action = SendZcCqeAction::resubmit_response; break;
		case SendZcPendingAction::close_after_error: out.action = SendZcCqeAction::close_after_error; break;
		default                                    : break;
		}
		return out;
	}

	auto const note_error = [&] {
		if (input.enomem_error) {
			++metrics.errors_enomem;
		} else {
			++metrics.errors_other;
		}
	};

	if (input.more) {
		state.waiting_notification = true;
		if (input.result < 0) {
			note_error();
			state.after_notification = SendZcPendingAction::close_after_error;
			return out;
		}
		out.bytes_sent = static_cast<std::size_t>(input.result);
		metrics.bytes_sent += out.bytes_sent;
		state.after_notification = input.written_before + out.bytes_sent >= input.response_total ?
									   SendZcPendingAction::complete_response :
									   SendZcPendingAction::resubmit_response;
		return out;
	}

	++metrics.sends_without_notification;
	if (input.result < 0) {
		note_error();
		out.action = SendZcCqeAction::close_after_error;
		return out;
	}
	out.bytes_sent = static_cast<std::size_t>(input.result);
	metrics.bytes_sent += out.bytes_sent;
	out.action = input.written_before + out.bytes_sent < input.response_total ? SendZcCqeAction::resubmit_response :
																				SendZcCqeAction::complete_response;
	return out;
}

} // namespace conflux::http

export namespace conflux::http {

struct HttpServerMetrics {
	std::uint64_t sq_dropped{};
	std::uint64_t cq_overflow{};
	std::uint64_t accepted_direct_failures{};
	std::uint64_t zc_notifications_pending{};
	std::uint64_t zc_capable_rings{};
	std::uint64_t zc_enabled_rings{};
	std::uint64_t recv_bundle_cqes{};
	std::uint64_t recv_bundle_slices{};
	std::uint64_t recv_bundle_bytes{};
	SendZcMetrics send_zc{};
	HttpRejectionMetrics rejections{};
	struct UploadMetrics {
		std::uint64_t streams_started{};
		std::uint64_t bytes_received{};
		std::uint64_t bytes_consumed{};
		std::uint64_t queue_backpressure_events{};
		std::uint64_t canceled_by_handler{};
		std::uint64_t disconnected{};
		std::uint64_t body_too_large{};
		std::uint64_t content_length_mismatch{};
		std::uint64_t multipart_parse_errors{};
	} uploads{};
	struct StaticFileMetrics {
		std::uint64_t mapped_responses{};
		std::uint64_t streamed_responses{};
		std::uint64_t splice_submits{};
		std::uint64_t tls_read_fixed_submits{};
		std::uint64_t tls_mapped_plaintext_chunks{};
	} static_files{};
	struct HttpPressureMetrics {
		std::uint64_t accept_rejected{};
		std::uint64_t connections_closed_for_pressure{};
		std::uint64_t response_backpressure_events{};
		std::uint64_t sse_dropped_newest{};
		std::uint64_t sse_dropped_oldest{};
		std::uint64_t sse_disconnected_for_pressure{};
		std::uint64_t websocket_closed_for_pressure{};
		std::uint64_t drain_started{};
		std::uint64_t drain_deadline_hit{};
		std::uint64_t drain_forced_close{};
	} pressure{};
};

using HttpPressureMetrics = HttpServerMetrics::HttpPressureMetrics;

enum class OverflowPolicy : std::uint8_t {
	reject,
	drop_oldest,
	drop_newest,
	close_connection,
	backpressure,
};

enum class DrainStreamPolicy : std::uint8_t {
	close,
	close_with_reason,
	close_with_retry,
	leave_open,
};

struct DrainOptions {
	std::chrono::milliseconds deadline{30000};
	bool stop_accepting = true;
	bool close_idle = true;
	bool finish_requests = true;
	bool finish_streams = false;
	DrainStreamPolicy websocket_policy = DrainStreamPolicy::close;
	DrainStreamPolicy sse_policy = DrainStreamPolicy::close;
};

struct DrainReport {
	std::uint64_t accepted_before_stop = 0;
	std::uint64_t idle_closed = 0;
	std::uint64_t requests_finished = 0;
	std::uint64_t streams_closed = 0;
	std::uint64_t forced_closed = 0;
	bool deadline_hit = false;
};

} // namespace conflux::http

export namespace conflux::http {

struct UploadedFile {
	std::string_view name;
	std::string_view filename;
	std::string_view content_type;
	std::string_view data;
	std::string owned_name;
	std::string owned_filename;
	std::string owned_content_type;
	std::string owned_data;
	bool owns_metadata = false;
	bool owns_data = false;

	UploadedFile() = default;
	UploadedFile(
		std::string_view name_,
		std::string_view filename_,
		std::string_view content_type_,
		std::string_view data_)
		: name(name_)
		, filename(filename_)
		, content_type(content_type_)
		, data(data_) {}
	UploadedFile(
		UploadedFile const &other)
		: owned_name(other.owns_metadata ? other.owned_name : std::string{})
		, owned_filename(other.owns_metadata ? other.owned_filename : std::string{})
		, owned_content_type(other.owns_metadata ? other.owned_content_type : std::string{})
		, owned_data(other.owns_data ? other.owned_data : std::string{})
		, owns_metadata(other.owns_metadata)
		, owns_data(other.owns_data) {
		name = owns_metadata ? std::string_view{owned_name} : other.name;
		filename = owns_metadata ? std::string_view{owned_filename} : other.filename;
		content_type = owns_metadata ? std::string_view{owned_content_type} : other.content_type;
		data = owns_data ? std::string_view{owned_data} : other.data;
	}
	UploadedFile(
		UploadedFile &&other) noexcept
		: name(other.name)
		, filename(other.filename)
		, content_type(other.content_type)
		, data(other.data)
		, owned_name(std::move(other.owned_name))
		, owned_filename(std::move(other.owned_filename))
		, owned_content_type(std::move(other.owned_content_type))
		, owned_data(std::move(other.owned_data))
		, owns_metadata(other.owns_metadata)
		, owns_data(other.owns_data) {
		if (owns_metadata) {
			name = owned_name;
			filename = owned_filename;
			content_type = owned_content_type;
		}
		if (owns_data) {
			data = owned_data;
		}
	}
	UploadedFile &operator =(
		UploadedFile const &other) {
		if (this == &other) {
			return *this;
		}
		owned_name = other.owns_metadata ? other.owned_name : std::string{};
		owned_filename = other.owns_metadata ? other.owned_filename : std::string{};
		owned_content_type = other.owns_metadata ? other.owned_content_type : std::string{};
		owned_data = other.owns_data ? other.owned_data : std::string{};
		owns_metadata = other.owns_metadata;
		owns_data = other.owns_data;
		name = owns_metadata ? std::string_view{owned_name} : other.name;
		filename = owns_metadata ? std::string_view{owned_filename} : other.filename;
		content_type = owns_metadata ? std::string_view{owned_content_type} : other.content_type;
		data = owns_data ? std::string_view{owned_data} : other.data;
		return *this;
	}
	UploadedFile &operator =(
		UploadedFile &&other) noexcept {
		if (this == &other) {
			return *this;
		}
		name = other.name;
		filename = other.filename;
		content_type = other.content_type;
		data = other.data;
		owned_name = std::move(other.owned_name);
		owned_filename = std::move(other.owned_filename);
		owned_content_type = std::move(other.owned_content_type);
		owned_data = std::move(other.owned_data);
		owns_metadata = other.owns_metadata;
		owns_data = other.owns_data;
		if (owns_metadata) {
			name = owned_name;
			filename = owned_filename;
			content_type = owned_content_type;
		}
		if (owns_data) {
			data = owned_data;
		}
		return *this;
	}
	[[nodiscard]] static UploadedFile borrowed(
		std::string_view name_,
		std::string_view filename_,
		std::string_view content_type_,
		std::string_view data_) {
		return UploadedFile{name_, filename_, content_type_, data_};
	}
	[[nodiscard]] static UploadedFile owned(
		std::string name_,
		std::string filename_,
		std::string content_type_,
		std::string data_) {
		UploadedFile file{std::string_view{}, std::string_view{}, std::string_view{}, std::string_view{}};
		file.owned_name = std::move(name_);
		file.owned_filename = std::move(filename_);
		file.owned_content_type = std::move(content_type_);
		file.owned_data = std::move(data_);
		file.name = file.owned_name;
		file.filename = file.owned_filename;
		file.content_type = file.owned_content_type;
		file.data = file.owned_data;
		file.owns_metadata = true;
		file.owns_data = true;
		return file;
	}
	[[nodiscard]] UploadedFile to_owned() const {
		if (owns_metadata && owns_data) {
			return *this;
		}
		return UploadedFile::owned(
			std::string{name},
			std::string{filename},
			std::string{content_type},
			std::string{data});
	}
};

enum class HttpFieldSource : std::uint8_t {
	params,
	headers,
	query,
	form,
	cookies,
};

enum class HttpFieldErrorKind : std::uint8_t {
	missing,
	empty,
	invalid,
	out_of_range,
};

struct HttpFieldError {
	HttpFieldErrorKind kind{HttpFieldErrorKind::invalid};
	HttpFieldSource source{HttpFieldSource::query};
	std::string name{};
	std::string value{};
	std::string message{};
};

struct Uuid {
	[[nodiscard]] static constexpr std::optional<Uuid> parse(
		std::string_view text) noexcept {
		constexpr std::size_t kTextSize = 36;
		constexpr std::array hyphen_positions{8UZ, 13UZ, 18UZ, 23UZ};
		if (text.size() != kTextSize) {
			return std::nullopt;
		}
		for (auto const position: hyphen_positions) {
			if (text[position] != '-') {
				return std::nullopt;
			}
		}

		auto nibble = [](char c) constexpr -> std::optional<std::uint8_t> {
			if (c >= '0' && c <= '9') {
				return static_cast<std::uint8_t>(c - '0');
			}
			if (c >= 'a' && c <= 'f') {
				return static_cast<std::uint8_t>(c - 'a' + 10);
			}
			if (c >= 'A' && c <= 'F') {
				return static_cast<std::uint8_t>(c - 'A' + 10);
			}
			return std::nullopt;
		};

		Uuid result;
		std::size_t byte_index = 0;
		for (std::size_t i = 0; i < text.size();) {
			if (text[i] == '-') {
				++i;
				continue;
			}
			if (text.size() - i < 2 || byte_index >= result.value_.size()) {
				return std::nullopt;
			}
			auto const high = nibble(text[i]);
			auto const low = nibble(text[i + 1]);
			if (!high || !low) {
				return std::nullopt;
			}
			result.value_[byte_index++] = static_cast<std::byte>((*high << 4U) | *low);
			i += 2;
		}
		if (byte_index != result.value_.size()) {
			return std::nullopt;
		}
		return result;
	}

	[[nodiscard]] constexpr std::span<std::byte const, 16> bytes() const noexcept {
		return std::span<std::byte const, 16>{value_};
	}

	[[nodiscard]] constexpr bool is_nil() const noexcept {
		return std::ranges::all_of(value_, [](std::byte byte) { return byte == std::byte{}; });
	}

	[[nodiscard]] std::string to_string() const {
		constexpr std::string_view kHex = "0123456789abcdef";
		constexpr std::array hyphen_positions{8UZ, 13UZ, 18UZ, 23UZ};
		std::array<char, 36> out{};
		std::size_t byte_index = 0;
		for (std::size_t i = 0; i < out.size();) {
			if (std::ranges::contains(hyphen_positions, i)) {
				out[i++] = '-';
				continue;
			}
			auto const byte = std::to_integer<std::uint8_t>(value_[byte_index++]);
			out[i++] = kHex[byte >> 4U];
			out[i++] = kHex[byte & 0x0FU];
		}
		return std::string{out.data(), out.size()};
	}

	bool friend operator ==(Uuid const &, Uuid const &) = default;

private:
	std::array<std::byte, 16> value_{};
};

[[nodiscard]] std::string_view http_field_source_name(
	HttpFieldSource source) noexcept {
	switch (source) {
	case HttpFieldSource::params : return "params";
	case HttpFieldSource::headers: return "headers";
	case HttpFieldSource::query  : return "query";
	case HttpFieldSource::form   : return "form";
	case HttpFieldSource::cookies: return "cookies";
	}
	return "field";
}

[[nodiscard]] inline bool http_field_token_eq_ci(
	std::string_view a,
	std::string_view b) noexcept {
	if (a.size() != b.size()) {
		return false;
	}
	auto fold = [](unsigned char c) noexcept {
		return c >= 'A' && c <= 'Z' ? static_cast<unsigned char>(c + ('a' - 'A')) : c;
	};
	return std::ranges::equal(a, b, [fold](unsigned char x, unsigned char y) { return fold(x) == fold(y); });
}

[[nodiscard]] inline HttpFieldError http_field_error(
	HttpFieldErrorKind kind,
	HttpFieldSource source,
	std::string_view name,
	std::string_view value,
	std::string_view reason) {
	return HttpFieldError{
		.kind = kind,
		.source = source,
		.name = std::string{name},
		.value = std::string{value},
		.message = std::format("{} field '{}' {}", http_field_source_name(source), name, reason),
	};
}

template<typename>
inline constexpr bool kHttpFieldDependentFalse = false;

template<typename T>
[[nodiscard]] std::expected<T, HttpFieldError> parse_http_field_value(
	std::string_view value,
	HttpFieldSource source,
	std::string_view name) {
	using U = std::remove_cvref_t<T>;
	if constexpr (std::same_as<U, std::string_view>) {
		return value;
	} else if constexpr (std::same_as<U, std::string>) {
		return std::string{value};
	} else if constexpr (std::same_as<U, Uuid>) {
		if (value.empty()) {
			return std::unexpected{http_field_error(HttpFieldErrorKind::empty, source, name, value, "is empty")};
		}
		auto parsed = Uuid::parse(value);
		if (!parsed) {
			return std::unexpected{
				http_field_error(HttpFieldErrorKind::invalid, source, name, value, "is not a canonical UUID")};
		}
		return *parsed;
	} else if constexpr (std::same_as<U, bool>) {
		if (value.empty()) {
			return std::unexpected{http_field_error(HttpFieldErrorKind::empty, source, name, value, "is empty")};
		}
		if (http_field_token_eq_ci(value, "true")
			|| value == "1"
			|| http_field_token_eq_ci(value, "yes")
			|| http_field_token_eq_ci(value, "on")) {
			return true;
		}
		if (http_field_token_eq_ci(value, "false")
			|| value == "0"
			|| http_field_token_eq_ci(value, "no")
			|| http_field_token_eq_ci(value, "off")) {
			return false;
		}
		return std::unexpected{http_field_error(HttpFieldErrorKind::invalid, source, name, value, "is not a boolean")};
	} else if constexpr (std::integral<U>) {
		if (value.empty()) {
			return std::unexpected{http_field_error(HttpFieldErrorKind::empty, source, name, value, "is empty")};
		}
		U parsed{};
		auto const *first = value.data();
		auto const *last = value.data() + value.size();
		auto const [ptr, ec] = std::from_chars(first, last, parsed);
		if (ec == std::errc::result_out_of_range) {
			return std::unexpected{
				http_field_error(HttpFieldErrorKind::out_of_range, source, name, value, "is out of range")};
		}
		if (ec != std::errc{} || ptr != last) {
			return std::unexpected{
				http_field_error(HttpFieldErrorKind::invalid, source, name, value, "is not an integer")};
		}
		return parsed;
	} else if constexpr (std::floating_point<U>) {
		if (value.empty()) {
			return std::unexpected{http_field_error(HttpFieldErrorKind::empty, source, name, value, "is empty")};
		}
		U parsed{};
		auto const *first = value.data();
		auto const *last = value.data() + value.size();
		auto const [ptr, ec] = std::from_chars(first, last, parsed, std::chars_format::general);
		if (ec == std::errc::result_out_of_range) {
			return std::unexpected{
				http_field_error(HttpFieldErrorKind::out_of_range, source, name, value, "is out of range")};
		}
		if (ec != std::errc{} || ptr != last || !std::isfinite(parsed)) {
			return std::unexpected{
				http_field_error(HttpFieldErrorKind::invalid, source, name, value, "is not a finite number")};
		}
		return parsed;
	} else {
		static_assert(kHttpFieldDependentFalse<U>, "Unsupported HTTP field target type");
	}
}

template<typename Fields, typename T>
[[nodiscard]] std::expected<T, HttpFieldError> http_field_as_impl(
	Fields const &fields,
	HttpFieldSource source,
	std::string_view name) {
	auto value = fields.get(name);
	if (!value) {
		return std::unexpected{http_field_error(HttpFieldErrorKind::missing, source, name, {}, "is missing")};
	}
	return parse_http_field_value<T>(*value, source, name);
}

template<typename Fields, typename T>
[[nodiscard]] std::expected<std::optional<T>, HttpFieldError> http_field_optional_as_impl(
	Fields const &fields,
	HttpFieldSource source,
	std::string_view name) {
	auto value = fields.get(name);
	if (!value) {
		return std::optional<T>{};
	}
	auto parsed = parse_http_field_value<T>(*value, source, name);
	if (!parsed) {
		return std::unexpected{std::move(parsed.error())};
	}
	return std::optional<T>{std::move(*parsed)};
}

template<typename T>
[[nodiscard]] std::expected<T, HttpFieldError> http_field_as(
	conflux::http::HttpFields const &fields,
	HttpFieldSource source,
	std::string_view name) {
	return http_field_as_impl<conflux::http::HttpFields, T>(fields, source, name);
}

template<typename T>
[[nodiscard]] std::expected<T, HttpFieldError> http_field_as(
	conflux::http::HttpFieldsView const &fields,
	HttpFieldSource source,
	std::string_view name) {
	return http_field_as_impl<conflux::http::HttpFieldsView, T>(fields, source, name);
}

template<typename T>
[[nodiscard]] std::expected<std::optional<T>, HttpFieldError> http_field_optional_as(
	conflux::http::HttpFields const &fields,
	HttpFieldSource source,
	std::string_view name) {
	return http_field_optional_as_impl<conflux::http::HttpFields, T>(fields, source, name);
}

template<typename T>
[[nodiscard]] std::expected<std::optional<T>, HttpFieldError> http_field_optional_as(
	conflux::http::HttpFieldsView const &fields,
	HttpFieldSource source,
	std::string_view name) {
	return http_field_optional_as_impl<conflux::http::HttpFieldsView, T>(fields, source, name);
}

struct HttpRequestFieldAccessors {
	template<typename Self>
	[[nodiscard]] std::string_view param(
		this Self const &self,
		std::string_view name) noexcept {
		return self.params[name];
	}
	template<typename Self>
	[[nodiscard]] std::string_view header(
		this Self const &self,
		std::string_view name) noexcept {
		return self.headers[name];
	}
	template<typename Self>
	[[nodiscard]] std::string_view query_value(
		this Self const &self,
		std::string_view name) noexcept {
		return self.query[name];
	}
	template<typename Self>
	[[nodiscard]] std::string_view form_value(
		this Self const &self,
		std::string_view name) noexcept {
		return self.form[name];
	}
	template<typename Self>
	[[nodiscard]] std::string_view cookie(
		this Self const &self,
		std::string_view name) noexcept {
		return self.cookies[name];
	}
	template<typename T, typename Self>
	[[nodiscard]] std::expected<T, conflux::http::HttpFieldError> param_as(
		this Self const &self,
		std::string_view name) {
		return conflux::http::http_field_as<T>(self.params, conflux::http::HttpFieldSource::params, name);
	}
	template<typename T, typename Self>
	[[nodiscard]] std::expected<T, conflux::http::HttpFieldError> header_as(
		this Self const &self,
		std::string_view name) {
		return conflux::http::http_field_as<T>(self.headers, conflux::http::HttpFieldSource::headers, name);
	}
	template<typename T, typename Self>
	[[nodiscard]] std::expected<T, conflux::http::HttpFieldError> query_as(
		this Self const &self,
		std::string_view name) {
		return conflux::http::http_field_as<T>(self.query, conflux::http::HttpFieldSource::query, name);
	}
	template<typename T, typename Self>
	[[nodiscard]] std::expected<T, conflux::http::HttpFieldError> form_as(
		this Self const &self,
		std::string_view name) {
		return conflux::http::http_field_as<T>(self.form, conflux::http::HttpFieldSource::form, name);
	}
	template<typename T, typename Self>
	[[nodiscard]] std::expected<T, conflux::http::HttpFieldError> cookie_as(
		this Self const &self,
		std::string_view name) {
		return conflux::http::http_field_as<T>(self.cookies, conflux::http::HttpFieldSource::cookies, name);
	}
	template<typename T, typename Self>
	[[nodiscard]] std::expected<std::optional<T>, conflux::http::HttpFieldError> optional_param_as(
		this Self const &self,
		std::string_view name) {
		return conflux::http::http_field_optional_as<T>(self.params, conflux::http::HttpFieldSource::params, name);
	}
	template<typename T, typename Self>
	[[nodiscard]] std::expected<std::optional<T>, conflux::http::HttpFieldError> optional_header_as(
		this Self const &self,
		std::string_view name) {
		return conflux::http::http_field_optional_as<T>(self.headers, conflux::http::HttpFieldSource::headers, name);
	}
	template<typename T, typename Self>
	[[nodiscard]] std::expected<std::optional<T>, conflux::http::HttpFieldError> optional_query_as(
		this Self const &self,
		std::string_view name) {
		return conflux::http::http_field_optional_as<T>(self.query, conflux::http::HttpFieldSource::query, name);
	}
	template<typename T, typename Self>
	[[nodiscard]] std::expected<std::optional<T>, conflux::http::HttpFieldError> optional_form_as(
		this Self const &self,
		std::string_view name) {
		return conflux::http::http_field_optional_as<T>(self.form, conflux::http::HttpFieldSource::form, name);
	}
	template<typename T, typename Self>
	[[nodiscard]] std::expected<std::optional<T>, conflux::http::HttpFieldError> optional_cookie_as(
		this Self const &self,
		std::string_view name) {
		return conflux::http::http_field_optional_as<T>(self.cookies, conflux::http::HttpFieldSource::cookies, name);
	}
};

struct OwnedRequest : HttpRequestFieldAccessors {
	std::string method;
	std::string path; // path only, no query std::string
	std::string query_string;
	std::string version;
	std::string remote_addr; // peer IP address (best-effort with multishot accept)
	bool is_tls = false; // true when request arrived over a TLS connection
	conflux::http::HttpFields params; // {name} captures
	conflux::http::HttpFields headers = conflux::http::HttpFields(true); // case-insensitive lookup
	conflux::http::HttpFields query; // parsed from URL ?k=v&...
	conflux::http::HttpFields form; // parsed from application/x-www-form-urlencoded body or multipart text fields
	conflux::http::HttpFields cookies; // parsed from Cookie: header
	std::vector<conflux::http::UploadedFile> files; // parsed from multipart/form-data body
	std::string body;
	[[nodiscard]] OwnedRequest to_owned() const { return *this; }
};
struct RequestView : HttpRequestFieldAccessors {
	std::string_view method;
	std::string_view path;
	std::string_view query_string;
	std::string_view version;
	std::string_view remote_addr;
	bool is_tls = false;
	conflux::http::HttpFieldsView params;
	conflux::http::HttpFieldsView headers;
	conflux::http::HttpFieldsView query;
	conflux::http::HttpFieldsView form;
	conflux::http::HttpFieldsView cookies;
	std::span<conflux::http::UploadedFile const> files;
	std::string_view body;
	RequestView(
		std::string_view method_,
		std::string_view path_,
		std::string_view query_string_,
		std::string_view version_,
		std::string_view remote_addr_,
		bool is_tls_,
		conflux::http::HttpFieldsView params_,
		conflux::http::HttpFieldsView headers_,
		conflux::http::HttpFieldsView query_,
		conflux::http::HttpFieldsView form_,
		conflux::http::HttpFieldsView cookies_,
		std::span<conflux::http::UploadedFile const> files_,
		std::string_view body_)
		: method(method_)
		, path(path_)
		, query_string(query_string_)
		, version(version_)
		, remote_addr(remote_addr_)
		, is_tls(is_tls_)
		, params(std::move(params_))
		, headers(std::move(headers_))
		, query(std::move(query_))
		, form(std::move(form_))
		, cookies(std::move(cookies_))
		, files(files_)
		, body(body_) {}
	RequestView(
		OwnedRequest const &req)
		: method(req.method)
		, path(req.path)
		, query_string(req.query_string)
		, version(req.version)
		, remote_addr(req.remote_addr)
		, is_tls(req.is_tls)
		, params(req.params)
		, headers(req.headers)
		, query(req.query)
		, form(req.form)
		, cookies(req.cookies)
		, files(req.files)
		, body(req.body) {}
	[[nodiscard]] OwnedRequest to_owned() const {
		OwnedRequest owned;
		owned.method = std::string{method};
		owned.path = std::string{path};
		owned.query_string = std::string{query_string};
		owned.version = std::string{version};
		owned.remote_addr = std::string{remote_addr};
		owned.is_tls = is_tls;
		owned.params = params.to_owned();
		owned.headers = headers.to_owned();
		owned.query = query.to_owned();
		owned.form = form.to_owned();
		owned.cookies = cookies.to_owned();
		owned.files.reserve(files.size());
		std::ranges::transform(files, std::back_inserter(owned.files), [](auto const &file) {
			return file.to_owned();
		});
		owned.body = std::string{body};
		return owned;
	}
};

using Request = RequestView;

} // namespace conflux::http

export namespace conflux::http {

template<typename>
class CloneableFunction;
template<typename R, typename... Args>
class CloneableFunction<R(Args...)> {
	// The surrounding object is already 64 bytes on supported ABIs because this
	// storage is maximally aligned. Forty bytes keeps that cache-line footprint
	// while covering an eight-byte vptr plus a common 32-byte handler capture.
	static constexpr std::size_t kInlineBytes = 40;

	struct Concept {
		virtual ~Concept() = default;
		virtual R invoke(Args... args) = 0;
		[[nodiscard]] virtual std::unique_ptr<Concept> clone() const = 0;
	};
	template<typename F>
	struct FunctionModel : Concept {
		F fn;
		explicit FunctionModel(
			F f)
			: fn(std::move(f)) {}
		R invoke(
			Args... args) override {
			return std::invoke(fn, std::forward<Args>(args)...);
		}
		[[nodiscard]] std::unique_ptr<Concept> clone() const override { return std::make_unique<FunctionModel>(fn); }
	};
	struct InlineConcept : Concept {
		virtual void clone_into(void *dst) const = 0;
		virtual void move_into(void *dst) = 0;
	};
	template<typename F>
	struct InlineModel final : InlineConcept {
		F fn;
		static void *operator new(
			std::size_t,
			void *ptr) noexcept {
			return ptr;
		}
		static void operator delete(
			void *,
			void *) noexcept {}
		static void operator delete(
			void *) noexcept {}
		explicit InlineModel(
			F f)
			: fn(std::move(f)) {}
		R invoke(
			Args... args) override {
			return std::invoke(fn, std::forward<Args>(args)...);
		}
		[[nodiscard]] std::unique_ptr<Concept> clone() const override { return std::make_unique<FunctionModel<F>>(fn); }
		void clone_into(
			void *dst) const override {
			new (dst) InlineModel(fn);
		}
		void move_into(
			void *dst) override {
			new (dst) InlineModel(std::move(fn));
		}
	};
	struct InlineBudgetProbe {
		alignas(void *) std::array<std::byte, 32> capture{};

		R operator ()(
			Args...) {
			std::unreachable();
		}
	};
	static_assert(sizeof(InlineModel<InlineBudgetProbe>) <= kInlineBytes);

	std::unique_ptr<Concept> fn_{};
	alignas(std::max_align_t) std::byte inline_storage_[kInlineBytes]{};
	InlineConcept *inline_fn_{};

	[[nodiscard]] Concept *target() const noexcept { return inline_fn_ != nullptr ? inline_fn_ : fn_.get(); }

	void reset() noexcept {
		if (inline_fn_ != nullptr) {
			inline_fn_->~Concept();
			inline_fn_ = nullptr;
		}
		fn_.reset();
	}

	void move_from(
		CloneableFunction &&other) {
		if (other.inline_fn_ != nullptr) {
			other.inline_fn_->move_into(inline_storage_);
			inline_fn_ = reinterpret_cast<InlineConcept *>(inline_storage_);
			other.inline_fn_->~Concept();
			other.inline_fn_ = nullptr;
			return;
		}
		fn_ = std::move(other.fn_);
	}

public:
	CloneableFunction() = default;
	CloneableFunction(
		std::nullptr_t) {}
	template<typename F>
		requires(
			!std::same_as<std::remove_cvref_t<F>, CloneableFunction> && std::copy_constructible<std::remove_cvref_t<F>>)
	CloneableFunction(
		F &&f) {
		using ModelT = FunctionModel<std::remove_cvref_t<F>>;
		using InlineModelT = InlineModel<std::remove_cvref_t<F>>;
		if constexpr (sizeof(InlineModelT) <= kInlineBytes && alignof(InlineModelT) <= alignof(std::max_align_t)) {
			new (inline_storage_) InlineModelT(std::forward<F>(f));
			inline_fn_ = reinterpret_cast<InlineConcept *>(inline_storage_);
		} else {
			fn_ = std::make_unique<ModelT>(std::forward<F>(f));
		}
	}
	CloneableFunction(
		CloneableFunction const &o)
		: fn_(o.fn_ ? o.fn_->clone() : nullptr) {
		if (o.inline_fn_ != nullptr) {
			o.inline_fn_->clone_into(inline_storage_);
			inline_fn_ = reinterpret_cast<InlineConcept *>(inline_storage_);
		}
	}
	CloneableFunction &operator =(
		CloneableFunction const &o) {
		if (this != &o) {
			CloneableFunction copy{o};
			*this = std::move(copy);
		}
		return *this;
	}
	CloneableFunction(
		CloneableFunction &&o) {
		move_from(std::move(o));
	}
	CloneableFunction &operator =(
		CloneableFunction &&o) {
		if (this != &o) {
			reset();
			move_from(std::move(o));
		}
		return *this;
	}
	~CloneableFunction() { reset(); }
	[[nodiscard]] explicit operator bool() const noexcept { return target() != nullptr; }
	R operator ()(
		Args... args) const {
		auto *callable = target();
		if (callable == nullptr) {
			throw std::bad_function_call{};
		}
		return callable->invoke(std::forward<Args>(args)...);
	}
};

static_assert(sizeof(CloneableFunction<void()>) <= 64);

} // namespace conflux::http
