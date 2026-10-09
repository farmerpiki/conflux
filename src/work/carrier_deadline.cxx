module;

export module conflux.work.carrier.deadline;

import std;
import conflux.types;
import conflux.work.root;
import conflux.work.carrier.scope;
export namespace conflux::work::carrier {

class DeadlineScope : public Scope {
	std::jthread timer_;

public:
	explicit DeadlineScope(
		std::chrono::steady_clock::time_point deadline) {
		timer_ = std::jthread{[this, deadline](std::stop_token const &st) {
			std::mutex mu;
			std::condition_variable_any cv;
			std::stop_callback const cb{st, [&cv] { cv.notify_one(); }};
			std::unique_lock lk{mu};
			cv.wait_until(lk, st, deadline, [] { return false; });
			if (!st.stop_requested()) {
				cancel(root::CancelReason::deadline);
			}
		}};
	}
	template<class Rep, class Period>
	explicit DeadlineScope(
		std::chrono::duration<Rep, Period> timeout)
		: DeadlineScope([timeout] {
			using Clock = std::chrono::steady_clock;
			using Seconds = std::chrono::duration<long double>;
			auto const now = Clock::now();
			auto const seconds = Seconds{timeout};
			if (std::isnan(seconds.count())) {
				throw std::invalid_argument{"deadline duration cannot be NaN"};
			}
			if (seconds <= Seconds::zero()) {
				return now;
			}
			if (seconds >= Seconds{Clock::time_point::max() - now}) {
				return Clock::time_point::max();
			}
			return now + std::chrono::duration_cast<Clock::duration>(seconds);
		}()) {}
	~DeadlineScope() = default;

	DeadlineScope(DeadlineScope &&) = delete;
	DeadlineScope(DeadlineScope const &) = delete;
	DeadlineScope &operator =(DeadlineScope &&) = delete;
	DeadlineScope &operator =(DeadlineScope const &) = delete;
};

} // namespace conflux::work::carrier
