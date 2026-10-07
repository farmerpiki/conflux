module;
#include <fcntl.h>
#include <unistd.h>

export module conflux.file_io.pipe_pool;

import std;
import conflux.types;

namespace conflux::file_io {

// ---------------------------------------------------------------------------
// PipePair / PipePool: cache of pipe2(O_DIRECT | O_CLOEXEC) pairs for
// zero-copy splice chains (file → pipe → socket).
//
// Per-ring: io_uring expects SQEs to reference fds visible to the std::thread that
// owns the ring. Sharing a PipePool across rings is an error — each ring must
// hold its own pool. TRICKS.md §pipe-per-ring.
// ---------------------------------------------------------------------------

export class PipePool;
export class PipePair {
	PipePool *pool_{nullptr};
	std::uint32_t slot_{0};
	int read_fd_{-1};
	int write_fd_{-1};
	std::size_t capacity_{0};
	bool reusable_{true};
	PipePair(
		PipePool *pool,
		std::uint32_t slot,
		int read_fd,
		int write_fd,
		std::size_t capacity) noexcept
		: pool_{pool}
		, slot_{slot}
		, read_fd_{read_fd}
		, write_fd_{write_fd}
		, capacity_{capacity} {}

	friend class PipePool;

public:
	PipePair() noexcept = default;
	PipePair(PipePair const &) = delete;
	PipePair &operator =(PipePair const &) = delete;
	PipePair(
		PipePair &&o) noexcept
		: pool_{std::exchange(o.pool_, nullptr)}
		, slot_{o.slot_}
		, read_fd_{std::exchange(o.read_fd_, -1)}
		, write_fd_{std::exchange(o.write_fd_, -1)}
		, capacity_{o.capacity_}
		, reusable_{o.reusable_} {}
	PipePair &operator =(PipePair &&o) noexcept;
	~PipePair();
	[[nodiscard]] bool valid() const noexcept { return pool_ != nullptr; }
	[[nodiscard]] int read_fd() const noexcept { return read_fd_; }
	[[nodiscard]] int write_fd() const noexcept { return write_fd_; }
	[[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }
	void discard() noexcept { reusable_ = false; }
};
export class PipePool {
	struct Pair {
		int read_fd;
		int write_fd;
		std::size_t capacity;
	};
	std::vector<Pair> pairs_{};
	std::vector<std::uint32_t> free_{};

	friend class PipePair;
	[[nodiscard]] static std::optional<Pair> create_pair() noexcept {
		std::array<int, 2> fds{-1, -1};
		if (::pipe2(fds.data(), O_DIRECT | O_CLOEXEC) < 0 && ::pipe2(fds.data(), O_CLOEXEC) < 0) {
			return std::nullopt;
		}
		int const capacity = ::fcntl(fds[0], F_GETPIPE_SZ);
		if (capacity <= 0) {
			auto const _ = std::array{::close(fds[0]), ::close(fds[1])};
			return std::nullopt;
		}
		return Pair{.read_fd = fds[0], .write_fd = fds[1], .capacity = static_cast<std::size_t>(capacity)};
	}
	void release(
		// NOLINT(bugprone-exception-escape) — free_ is pre-sized; push_back never reallocates
		std::uint32_t slot,
		bool reusable) noexcept {
		if (!reusable) {
			auto &pair = pairs_[slot];
			auto const _ = std::array{::close(pair.read_fd), ::close(pair.write_fd)};
			pair.read_fd = -1;
			pair.write_fd = -1;
		}
		free_.push_back(slot);
	}

public:
	explicit PipePool(
		std::size_t pair_count) {
		pairs_.reserve(pair_count);
		free_.reserve(pair_count);
		for (std::size_t i = 0; i < pair_count; ++i) {
			auto const pair = create_pair();
			if (!pair) {
				break;
			}
			pairs_.push_back(*pair);
			free_.push_back(static_cast<std::uint32_t>(pairs_.size() - 1));
		}
	}
	PipePool(PipePool const &) = delete;
	PipePool &operator =(PipePool const &) = delete;
	PipePool(PipePool &&) = delete;
	PipePool &operator =(PipePool &&) = delete;
	~PipePool() {
		for (auto const &p: pairs_) {
			if (p.read_fd >= 0) {
				::close(p.read_fd);
			}
			if (p.write_fd >= 0) {
				::close(p.write_fd);
			}
		}
	}
	[[nodiscard]] std::size_t capacity() const noexcept { return pairs_.size(); }
	[[nodiscard]] std::size_t available() const noexcept { return free_.size(); }
	[[nodiscard]] std::optional<PipePair> try_acquire() {
		if (free_.empty()) {
			return std::nullopt;
		}
		std::uint32_t const idx = free_.back();
		auto &p = pairs_[idx];
		if (p.read_fd < 0) {
			auto const pair = create_pair();
			if (!pair) {
				return std::nullopt;
			}
			p = *pair;
		}
		free_.pop_back();
		return PipePair{this, idx, p.read_fd, p.write_fd, p.capacity};
	}
};
inline PipePair &PipePair::operator =(
	PipePair &&o) noexcept {
	if (this != &o) {
		if (pool_ != nullptr) {
			pool_->release(slot_, reusable_);
		}
		pool_ = std::exchange(o.pool_, nullptr);
		slot_ = o.slot_;
		read_fd_ = std::exchange(o.read_fd_, -1);
		write_fd_ = std::exchange(o.write_fd_, -1);
		capacity_ = o.capacity_;
		reusable_ = o.reusable_;
	}
	return *this;
}
inline PipePair::~PipePair() {
	if (pool_ != nullptr) {
		pool_->release(slot_, reusable_);
	}
}

} // namespace conflux::file_io
