module;

export module conflux.work.channel;

import std;
import conflux.work.root;

export namespace conflux::work {

enum class ChannelSendResult : std::uint8_t {
	sent,
	full,
	closed,
	receiver_gone,
};

enum class ChannelErrorCode : std::uint8_t {
	concurrent_receive,
	receiver_gone,
	closed,
};

class ChannelError : public std::runtime_error {
	ChannelErrorCode code_;
	[[nodiscard]] static char const *message(
		ChannelErrorCode code) noexcept {
		switch (code) {
		case ChannelErrorCode::closed            : return "channel is closed";
		case ChannelErrorCode::concurrent_receive: return "channel already has a pending receive";
		case ChannelErrorCode::receiver_gone     : return "channel receiver is gone";
		}
		std::unreachable();
	}

public:
	explicit ChannelError(
		ChannelErrorCode code)
		: std::runtime_error{message(code)}
		, code_{code} {}
	[[nodiscard]] ChannelErrorCode code() const noexcept { return code_; }
};

struct BoundedChannelStats {
	std::uint64_t send_attempts{};
	std::uint64_t sent{};
	std::uint64_t queued{};
	std::uint64_t delivered_to_waiter{};
	std::uint64_t full_rejections{};
	std::uint64_t closed_rejections{};
	std::uint64_t receiver_gone_rejections{};
	std::uint64_t receive_calls{};
	std::uint64_t receive_waits{};
	std::uint64_t received{};
	std::uint64_t terminal_reads{};
	std::size_t high_watermark{};
};

template<root::work_value T>
	requires(!std::same_as<T, void>)
class BoundedChannelSender;
template<root::work_value T>
	requires(!std::same_as<T, void>)
class BoundedChannelReceiver;

namespace channel_detail {

template<root::work_value T>
	requires(!std::same_as<T, void>)
class State {
	using next_type = std::optional<T>;
	using source_type = root::TaskSource<next_type>;
	using writable_source_type = root::TaskSource<void>;

	mutable std::mutex mutex_{};
	std::unique_ptr<std::optional<T>[]> queue_{};
	std::size_t capacity_{};
	std::size_t head_{};
	std::size_t size_{};
	std::size_t sender_count_{};
	bool receiver_alive_{true};
	bool terminal_{};
	std::exception_ptr terminal_error_{};
	std::optional<source_type> waiter_{};
	std::deque<writable_source_type> writable_waiters_{};
	BoundedChannelStats stats_{};

	struct TerminalWake {
		std::optional<source_type> source{};
		std::exception_ptr error{};
		std::deque<writable_source_type> writable{};
		std::exception_ptr writable_error{};
	};

	[[nodiscard]] TerminalWake set_terminal_locked(
		std::exception_ptr error = {}) {
		if (terminal_) {
			return {};
		}
		terminal_ = true;
		terminal_error_ = error;
		TerminalWake wake{
			.writable = std::move(writable_waiters_),
			.writable_error = error ? error : std::make_exception_ptr(ChannelError{ChannelErrorCode::closed}),
		};
		if (size_ != 0 || !waiter_) {
			return wake;
		}
		++stats_.terminal_reads;
		wake.source = std::exchange(waiter_, std::nullopt);
		wake.error = terminal_error_;
		return wake;
	}
	static void complete_terminal(
		TerminalWake wake) {
		for (auto &source: wake.writable) {
			[[maybe_unused]] auto const completed = source.try_set_exception(wake.writable_error);
		}
		if (wake.source) {
			if (wake.error) {
				[[maybe_unused]] auto const completed = wake.source->try_set_exception(std::move(wake.error));
			} else {
				[[maybe_unused]] auto const completed =
					wake.source->try_set_value(root::Success<next_type>{std::nullopt});
			}
		}
	}

public:
	explicit State(
		std::size_t capacity)
		: queue_{capacity == 0 ? nullptr : std::make_unique<std::optional<T>[]>(capacity)}
		, capacity_{capacity} {
		if (capacity == 0) {
			throw std::invalid_argument{"bounded channel capacity must be positive"};
		}
	}

	void retain_sender() {
		std::lock_guard const lock{mutex_};
		++sender_count_;
	}
	void release_sender() {
		TerminalWake wake;
		{
			std::lock_guard const lock{mutex_};
			if (sender_count_ == 0) {
				return;
			}
			--sender_count_;
			if (sender_count_ == 0) {
				wake = set_terminal_locked();
			}
		}
		complete_terminal(std::move(wake));
	}
	[[nodiscard]] ChannelSendResult try_send(
		T &&value) {
		std::optional<source_type> waiter;
		{
			std::lock_guard const lock{mutex_};
			++stats_.send_attempts;
			if (!receiver_alive_) {
				++stats_.receiver_gone_rejections;
				return ChannelSendResult::receiver_gone;
			}
			if (terminal_) {
				++stats_.closed_rejections;
				return ChannelSendResult::closed;
			}
			if (waiter_) {
				waiter = std::exchange(waiter_, std::nullopt);
				++stats_.sent;
				++stats_.delivered_to_waiter;
				++stats_.received;
			} else {
				if (size_ == capacity_) {
					++stats_.full_rejections;
					return ChannelSendResult::full;
				}
				std::size_t const tail = (head_ + size_) % capacity_;
				queue_[tail].emplace(std::move(value));
				++size_;
				++stats_.sent;
				++stats_.queued;
				stats_.high_watermark = std::max(stats_.high_watermark, size_);
				return ChannelSendResult::sent;
			}
		}
		(void)waiter->try_set_value(root::Success<next_type>{next_type{std::move(value)}});
		return ChannelSendResult::sent;
	}
	void close() {
		TerminalWake wake;
		{
			std::lock_guard const lock{mutex_};
			wake = set_terminal_locked();
		}
		complete_terminal(std::move(wake));
	}
	void fail(
		std::exception_ptr error) {
		if (!error) {
			error = std::make_exception_ptr(std::invalid_argument{"channel failure requires an exception"});
		}
		TerminalWake wake;
		{
			std::lock_guard const lock{mutex_};
			wake = set_terminal_locked(std::move(error));
		}
		complete_terminal(std::move(wake));
	}
	[[nodiscard]] root::Task<next_type> next(
		std::source_location location) {
		auto [task, source] = root::make_task_source<next_type>({}, location);
		std::optional<T> value;
		std::optional<writable_source_type> writable;
		std::exception_ptr error;
		bool eof = false;
		bool concurrent = false;
		{
			std::lock_guard const lock{mutex_};
			++stats_.receive_calls;
			if (!receiver_alive_) {
				error = std::make_exception_ptr(ChannelError{ChannelErrorCode::receiver_gone});
			} else if (size_ != 0) {
				value.emplace(std::move(*queue_[head_]));
				queue_[head_].reset();
				head_ = (head_ + 1) % capacity_;
				--size_;
				++stats_.received;
				if (!writable_waiters_.empty()) {
					writable.emplace(std::move(writable_waiters_.front()));
					writable_waiters_.pop_front();
				}
			} else if (terminal_) {
				error = terminal_error_;
				eof = !error;
				++stats_.terminal_reads;
			} else if (waiter_) {
				concurrent = true;
			} else {
				waiter_.emplace(std::move(source));
				++stats_.receive_waits;
				return std::move(task);
			}
		}
		if (concurrent) {
			error = std::make_exception_ptr(ChannelError{ChannelErrorCode::concurrent_receive});
		}
		if (error) {
			(void)source.try_set_exception(std::move(error));
		} else if (eof) {
			(void)source.try_set_value(root::Success<next_type>{std::nullopt});
		} else {
			(void)source.try_set_value(root::Success<next_type>{next_type{std::move(*value)}});
		}
		if (writable) {
			[[maybe_unused]] auto const completed = writable->try_set_value(root::Success<void>{});
		}
		return std::move(task);
	}
	[[nodiscard]] root::Task<void> async_wait_writable(
		std::source_location location) {
		auto [task, source] = root::make_task_source<void>({}, location);
		std::optional<ChannelErrorCode> error;
		bool writable = false;
		{
			std::lock_guard const lock{mutex_};
			if (!receiver_alive_) {
				error = ChannelErrorCode::receiver_gone;
			} else if (terminal_) {
				error = ChannelErrorCode::closed;
			} else if (size_ < capacity_) {
				writable = true;
			} else {
				writable_waiters_.push_back(std::move(source));
				return std::move(task);
			}
		}
		if (error) {
			[[maybe_unused]] auto const completed =
				source.try_set_exception(std::make_exception_ptr(ChannelError{*error}));
		} else if (writable) {
			[[maybe_unused]] auto const completed = source.try_set_value(root::Success<void>{});
		}
		return std::move(task);
	}
	void abandon_receiver() {
		std::optional<source_type> waiter;
		std::deque<writable_source_type> writable;
		{
			std::lock_guard const lock{mutex_};
			if (!receiver_alive_) {
				return;
			}
			receiver_alive_ = false;
			terminal_ = true;
			for (std::size_t i = 0; i < size_; ++i) {
				queue_[(head_ + i) % capacity_].reset();
			}
			head_ = 0;
			size_ = 0;
			waiter = std::exchange(waiter_, std::nullopt);
			writable = std::move(writable_waiters_);
		}
		// Destroying the moved TaskSource outside the channel mutex commits the
		// root task's standard `abandoned` cancellation outcome.
		waiter.reset();
		for (auto &source: writable) {
			[[maybe_unused]] auto const completed =
				source.try_set_exception(std::make_exception_ptr(ChannelError{ChannelErrorCode::receiver_gone}));
		}
	}
	[[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }
	[[nodiscard]] std::size_t size() const {
		std::lock_guard const lock{mutex_};
		return size_;
	}
	[[nodiscard]] bool closed() const {
		std::lock_guard const lock{mutex_};
		return terminal_;
	}
	[[nodiscard]] BoundedChannelStats stats() const {
		std::lock_guard const lock{mutex_};
		return stats_;
	}
};

} // namespace channel_detail

template<root::work_value T>
	requires(!std::same_as<T, void>)
class BoundedChannelSender {
	using state_type = channel_detail::State<T>;
	std::shared_ptr<state_type> state_{};

	explicit BoundedChannelSender(
		std::shared_ptr<state_type> state)
		: state_{std::move(state)} {
		state_->retain_sender();
	}
	template<root::work_value U>
		requires(!std::same_as<U, void>)
	friend std::pair<BoundedChannelSender<U>, BoundedChannelReceiver<U>> make_bounded_channel(std::size_t);

public:
	BoundedChannelSender() = default;
	BoundedChannelSender(
		BoundedChannelSender const &other)
		: state_{other.state_} {
		if (state_) {
			state_->retain_sender();
		}
	}
	BoundedChannelSender &operator =(
		BoundedChannelSender const &other) {
		if (this == &other) {
			return *this;
		}
		if (state_) {
			state_->release_sender();
		}
		state_ = other.state_;
		if (state_) {
			state_->retain_sender();
		}
		return *this;
	}
	BoundedChannelSender(BoundedChannelSender &&) noexcept = default;
	BoundedChannelSender &operator =(
		BoundedChannelSender &&other) noexcept {
		if (this != &other) {
			if (state_) {
				state_->release_sender();
			}
			state_ = std::move(other.state_);
		}
		return *this;
	}
	~BoundedChannelSender() noexcept {
		if (state_) {
			state_->release_sender();
		}
	}
	[[nodiscard]] ChannelSendResult try_send(
		T &&value) {
		return state_ ? state_->try_send(std::move(value)) : ChannelSendResult::closed;
	}
	[[nodiscard]] root::Task<void> async_wait_writable(
		std::source_location location = std::source_location::current()) {
		if (!state_) {
			return root::make_error_task<void>(ChannelError{ChannelErrorCode::closed}, {}, location);
		}
		return state_->async_wait_writable(location);
	}
	void close() {
		if (state_) {
			state_->close();
		}
	}
	void fail(
		std::exception_ptr error) {
		if (state_) {
			state_->fail(std::move(error));
		}
	}
	template<class Error>
	void fail(
		Error error) {
		fail(std::make_exception_ptr(std::move(error)));
	}
	[[nodiscard]] std::size_t capacity() const noexcept { return state_ ? state_->capacity() : 0; }
	[[nodiscard]] std::size_t size() const { return state_ ? state_->size() : 0; }
	[[nodiscard]] bool closed() const { return !state_ || state_->closed(); }
	[[nodiscard]] BoundedChannelStats stats() const { return state_ ? state_->stats() : BoundedChannelStats{}; }
};

template<root::work_value T>
	requires(!std::same_as<T, void>)
class BoundedChannelReceiver {
	using state_type = channel_detail::State<T>;
	std::shared_ptr<state_type> state_{};

	explicit BoundedChannelReceiver(
		std::shared_ptr<state_type> state) noexcept
		: state_{std::move(state)} {}
	template<root::work_value U>
		requires(!std::same_as<U, void>)
	friend std::pair<BoundedChannelSender<U>, BoundedChannelReceiver<U>> make_bounded_channel(std::size_t);

public:
	BoundedChannelReceiver() = default;
	BoundedChannelReceiver(BoundedChannelReceiver const &) = delete;
	BoundedChannelReceiver &operator =(BoundedChannelReceiver const &) = delete;
	BoundedChannelReceiver(
		BoundedChannelReceiver &&other) noexcept
		: state_{std::move(other.state_)} {}
	BoundedChannelReceiver &operator =(
		BoundedChannelReceiver &&other) noexcept {
		if (this != &other) {
			if (state_) {
				state_->abandon_receiver();
			}
			state_ = std::move(other.state_);
		}
		return *this;
	}
	~BoundedChannelReceiver() noexcept {
		if (state_) {
			state_->abandon_receiver();
		}
	}
	[[nodiscard]] root::Task<std::optional<T>> next(
		std::source_location location = std::source_location::current()) {
		if (!state_) {
			return root::make_error_task<std::optional<T>>(ChannelError{ChannelErrorCode::receiver_gone}, {}, location);
		}
		return state_->next(location);
	}
	[[nodiscard]] std::size_t capacity() const noexcept { return state_ ? state_->capacity() : 0; }
	[[nodiscard]] std::size_t size() const { return state_ ? state_->size() : 0; }
	[[nodiscard]] bool closed() const { return !state_ || state_->closed(); }
	[[nodiscard]] BoundedChannelStats stats() const { return state_ ? state_->stats() : BoundedChannelStats{}; }
};

template<root::work_value T>
	requires(!std::same_as<T, void>)
[[nodiscard]] std::pair<BoundedChannelSender<T>, BoundedChannelReceiver<T>> make_bounded_channel(
	std::size_t capacity) {
	auto state = std::make_shared<channel_detail::State<T>>(capacity);
	return {
		BoundedChannelSender<T>{state},
		BoundedChannelReceiver<T>{std::move(state)},
	};
}

} // namespace conflux::work
