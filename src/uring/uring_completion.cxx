module;
#include <cerrno>
#include <liburing.h>

export module conflux.uring.completion;

import std;
import conflux.types;
import conflux.detail.generated.small_function;
export import conflux.uring.sqe;

export namespace conflux::uring {

using UserDataFn = std::function<std::uint64_t(std::uint32_t slot, std::uint32_t gen)>;
struct IoResult {
	std::int32_t res{};
	conflux::uring::CqeFlags flags{};
};
using CompletionFn = conflux::detail::small_move_only_function<void(IoResult)>;
class CompletionTable {
	enum class SlotMode : std::uint8_t {
		single,
		multishot,
		zc_send,
		notification,
	};
	struct Slot {
		std::uint32_t gen{0};
		bool in_use{false};
		SlotMode mode{SlotMode::single};
		std::int32_t zc_bytes{0};
		bool zc_seen_send{false};
		CompletionFn fn{};
	};
	std::vector<Slot> slots_{};
	std::vector<std::uint32_t> free_{};
	std::size_t notifications_{};

public:
	explicit CompletionTable(
		std::size_t initial_capacity = 64) {
		slots_.reserve(initial_capacity);
		free_.reserve(initial_capacity);
	}
	CompletionTable(CompletionTable const &) = delete;
	CompletionTable &operator =(CompletionTable const &) = delete;
	CompletionTable(CompletionTable &&) = delete;
	CompletionTable &operator =(CompletionTable &&) = delete;
	~CompletionTable() {} // GCC 15 duplicates an explicitly defaulted destructor while loading this CMI.
	[[nodiscard]] std::pair<std::uint32_t, std::uint32_t> reserve(
		CompletionFn fn) {
		std::uint32_t slot = 0;
		if (!free_.empty()) {
			slot = free_.back();
			free_.pop_back();
		} else {
			if (slots_.size() >= static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max())) {
				throw std::length_error{"conflux.uring: completion table slot capacity exhausted"};
			}
			slot = static_cast<std::uint32_t>(slots_.size());
			slots_.emplace_back();
		}
		auto &s = slots_[slot];
		s.in_use = true;
		s.mode = SlotMode::single;
		s.zc_bytes = 0;
		s.zc_seen_send = false;
		s.fn = std::move(fn);
		return {slot, s.gen};
	}
	[[nodiscard]] std::pair<std::uint32_t, std::uint32_t> reserve_multishot(
		CompletionFn fn) {
		auto [slot, gen] = reserve(std::move(fn));
		slots_[slot].mode = SlotMode::multishot;
		return {slot, gen};
	}
	[[nodiscard]] std::pair<std::uint32_t, std::uint32_t> reserve_zc(
		CompletionFn fn) {
		auto [slot, gen] = reserve(std::move(fn));
		slots_[slot].mode = SlotMode::zc_send;
		return {slot, gen};
	}
	[[nodiscard]] std::pair<std::uint32_t, std::uint32_t> reserve_notification(
		CompletionFn fn) {
		auto [slot, gen] = reserve(std::move(fn));
		slots_[slot].mode = SlotMode::notification;
		++notifications_;
		return {slot, gen};
	}
	void release_notification(
		std::uint32_t slot,
		std::uint32_t gen) noexcept {
		if (slot >= slots_.size()) {
			return;
		}
		auto &s = slots_[slot];
		if (!s.in_use || s.gen != gen || s.mode != SlotMode::notification) {
			return;
		}
		s.fn = {};
		s.in_use = false;
		++s.gen;
		--notifications_;
		free_.push_back(slot);
	}
	void dispatch(
		// NOLINT(bugprone-exception-escape) — callbacks are noexcept by contract
		std::uint32_t slot,
		std::uint32_t gen,
		int res,
		conflux::uring::CqeFlags flags) noexcept {
		if (slot >= slots_.size()) {
			return;
		}
		auto &s = slots_[slot];
		if (!s.in_use || s.gen != gen) {
			return;
		}
		if (s.mode == SlotMode::notification) {
			auto fn = std::move(s.fn);
			if (fn) {
				fn(IoResult{.res = res, .flags = flags});
			}
			if (slots_[slot].in_use && slots_[slot].gen == gen) {
				slots_[slot].fn = std::move(fn);
			}
			return;
		}
		if (s.mode == SlotMode::multishot && res >= 0 && flags.any(conflux::uring::cqe_flags::more)) {
			auto fn = std::move(s.fn);
			if (fn) {
				fn(IoResult{.res = res, .flags = flags});
			}
			if (slots_[slot].in_use && slots_[slot].gen == gen) {
				slots_[slot].fn = std::move(fn);
			}
			return;
		}
		if (s.mode == SlotMode::zc_send) {
			if (!flags.any(conflux::uring::cqe_flags::notif)) {
				if (res >= 0 && flags.any(conflux::uring::cqe_flags::more)) {
					s.zc_bytes = res;
					s.zc_seen_send = true;
					return;
				}
			} else {
				res = s.zc_seen_send ? s.zc_bytes : -EIO;
			}
		}
		auto fn = std::move(s.fn);
		s.fn = {};
		s.in_use = false;
		s.mode = SlotMode::single;
		s.zc_bytes = 0;
		s.zc_seen_send = false;
		++s.gen;
		free_.push_back(slot);
		if (fn) {
			fn(IoResult{.res = res, .flags = flags});
		}
	}
	[[nodiscard]] bool has_pending_zc_notifications() const noexcept {
		return std::ranges::any_of(slots_, [](Slot const &s) noexcept {
			return s.in_use && s.mode == SlotMode::zc_send && s.zc_seen_send;
		});
	}
	// Returns false (and cancels nothing) if ZC notification slots are pending.
	// Caller must drain the CQ until has_pending_zc_notifications() returns false, then retry.
	[[nodiscard]] bool cancel_all() noexcept { // NOLINT(bugprone-exception-escape) — callbacks are noexcept by contract
		if (has_pending_zc_notifications()) {
			return false;
		}
		std::uint32_t const n = static_cast<std::uint32_t>(slots_.size()); // cache before callbacks can grow slots_
		for (std::uint32_t slot = 0; slot < n; ++slot) {
			auto &s = slots_[slot];
			if (!s.in_use || s.mode == SlotMode::notification) {
				continue;
			}
			auto fn = std::move(s.fn);
			s.fn = {};
			s.in_use = false;
			s.mode = SlotMode::single;
			s.zc_bytes = 0;
			s.zc_seen_send = false;
			++s.gen;
			free_.push_back(slot);
			if (fn) {
				fn(IoResult{.res = -ECANCELED, .flags = {}});
			}
		}
		return true;
	}
	[[nodiscard]] std::size_t pending() const noexcept { return slots_.size() - free_.size() - notifications_; }
};

} // namespace conflux::uring
