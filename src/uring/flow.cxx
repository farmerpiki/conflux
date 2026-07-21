module;
#include <cassert>
#include <cerrno>
#include <climits>
#include <cstring>
#include <liburing.h>

export module conflux.uring.flow;
import std;
import conflux.types;
import conflux.uring;
// ── Exported types ────────────────────────────────────────────────────────────

export namespace conflux::uring::flow {

enum class FlowOpKind : std::uint8_t {
	open_direct,
	read,
	write,
	close_direct,
};
struct BorrowedPath {
	char const *ptr;
};
struct OwnedInlinePath {
	// Inline path cap intentionally matches NAME_MAX (255), not PATH_MAX; from_sv() rejects longer inputs with
	// -ENAMETOOLONG.
	static constexpr std::size_t cap = 255;
	std::array<char, cap + 1> buf{};
	std::size_t len{};
	[[nodiscard]] static constexpr std::expected<OwnedInlinePath, int> from_sv(
		std::string_view sv) noexcept {
		if (sv.size() > cap) {
			return std::unexpected{-ENAMETOOLONG};
		}
		if (sv.find('\0') != std::string_view::npos) {
			return std::unexpected{-EINVAL};
		}
		OwnedInlinePath p{};
		for (std::size_t i = 0; i < sv.size(); ++i) {
			p.buf[i] = sv[i];
		}
		p.buf[sv.size()] = '\0';
		p.len = sv.size();
		return p;
	}
	[[nodiscard]] constexpr char const *c_str() const noexcept { return buf.data(); }
};
struct OpResult {
	std::int32_t res = 0;
	std::uint32_t requested = 0;
	FlowOpKind kind = FlowOpKind::open_direct;
	[[nodiscard]] constexpr bool ok() const noexcept { return res >= 0; }
	[[nodiscard]] constexpr bool is_io() const noexcept {
		return kind == FlowOpKind::read || kind == FlowOpKind::write;
	}
	[[nodiscard]] constexpr bool short_io() const noexcept {
		return is_io() && res >= 0 && std::uint32_t(res) < requested;
	}
	[[nodiscard]] constexpr bool full_io() const noexcept {
		return is_io() && res >= 0 && std::uint32_t(res) == requested;
	}
};
struct FlowRejection {
	std::uint32_t flow_local_index;
	int err;
};
struct FlowRuntimeOptions {
	std::uint32_t first_runtime_direct_slot{};
	std::uint32_t runtime_direct_slot_count{};
};
struct FlowBufferView {
	std::span<std::byte const> bytes{};
	[[nodiscard]] constexpr explicit operator bool() const noexcept { return !bytes.empty(); }
};
struct FlowResult {
	std::span<OpResult const> ops;
	std::span<FlowBufferView const> owned_buffers;
	DirectSlot slot;
	bool runtime_allocated_slot;
	bool close_needed;
	bool close_in_chain;
	bool close_cqe_seen;
	std::int32_t close_raw_res;
	[[nodiscard]] constexpr bool open_ok() const noexcept { return !ops.empty() && ops[0].res >= 0; }
	[[nodiscard]] std::optional<std::int32_t> cleanup_result() const noexcept {
		if (!close_needed || !close_cqe_seen) {
			return std::nullopt;
		}
		return close_raw_res;
	}
	[[nodiscard]] std::optional<std::int32_t> raw_close_result() const noexcept {
		return close_cqe_seen ? std::optional<std::int32_t>{close_raw_res} : std::nullopt;
	}
	[[nodiscard]] constexpr std::span<std::byte const> owned_buffer(
		std::size_t op_index) const noexcept {
		return op_index < owned_buffers.size() ? owned_buffers[op_index].bytes : std::span<std::byte const>{};
	}
};
struct OwnedFlowBuffer {
	std::unique_ptr<std::byte[]> storage{};
	std::size_t size{};
	[[nodiscard]] std::span<std::byte const> bytes() const noexcept { return {storage.get(), size}; }
};
struct OwnedFlowResult {
	static constexpr std::size_t max_ops = 8;
	std::array<OpResult, max_ops> op_storage{};
	std::array<OwnedFlowBuffer, max_ops> buffer_storage{};
	std::uint8_t op_count{};
	DirectSlot slot{};
	bool runtime_allocated_slot{};
	bool close_needed{};
	bool close_in_chain{};
	bool close_cqe_seen{};
	std::int32_t close_raw_res{};
	[[nodiscard]] constexpr std::span<OpResult const> ops() const noexcept {
		return std::span<OpResult const>{op_storage.data(), op_count};
	}
	[[nodiscard]] constexpr bool open_ok() const noexcept { return op_count != 0 && op_storage[0].res >= 0; }
	[[nodiscard]] std::optional<std::int32_t> cleanup_result() const noexcept {
		if (!close_needed || !close_cqe_seen) {
			return std::nullopt;
		}
		return close_raw_res;
	}
	[[nodiscard]] std::optional<std::int32_t> raw_close_result() const noexcept {
		return close_cqe_seen ? std::optional<std::int32_t>{close_raw_res} : std::nullopt;
	}
	[[nodiscard]] std::span<std::byte const> owned_buffer(
		std::size_t op_index) const noexcept {
		return op_index < op_count ? buffer_storage[op_index].bytes() : std::span<std::byte const>{};
	}
};
// encode_tag / encode_tag_raw — exported so tests can craft CQEs without
// duplicating the bitfield layout.
[[nodiscard]] constexpr std::uint64_t encode_tag_raw(
	std::uint32_t idx,
	std::uint32_t gen,
	std::uint8_t op_idx,
	std::uint8_t raw_kind) noexcept {
	return (std::uint64_t{idx & 0xFFFFFFu})
		 | (std::uint64_t{gen & 0xFFFFFFu} << 24U)
		 | (std::uint64_t{op_idx} << 48U)
		 | (std::uint64_t{raw_kind} << 56U);
}
[[nodiscard]] constexpr std::uint64_t encode_tag(
	std::uint32_t idx,
	std::uint32_t gen,
	std::uint8_t op_idx,
	FlowOpKind kind) noexcept {
	return encode_tag_raw(idx, gen, op_idx, std::to_underlying(kind));
}

} // namespace conflux::uring::flow
// ── Internal constants and types ──────────────────────────────────────────────

namespace conflux::uring::flow {

inline constexpr std::uint8_t max_initial_ops = 8;
inline constexpr std::uint8_t max_chain_cqes = max_initial_ops + 1;
static_assert(OwnedFlowResult::max_ops == max_initial_ops);
inline constexpr std::uint32_t kMaxFlows = 4096;
inline constexpr std::uint32_t kMaxBatch = 64;

struct OwnedPathStorage {
	OwnedInlinePath inline_path{};
	std::unique_ptr<char[]> heap_path{};
	std::size_t len{};
	bool heap_backed{};
	void set_inline(
		OwnedInlinePath path) noexcept {
		heap_path.reset();
		inline_path = path;
		len = path.len;
		heap_backed = false;
	}
	[[nodiscard]] bool set_heap(
		std::string_view path) noexcept {
		std::unique_ptr<char[]> storage;
		try {
			storage = std::make_unique_for_overwrite<char[]>(path.size() + 1);
		} catch (std::bad_alloc const &) { return false; }
		std::memcpy(storage.get(), path.data(), path.size());
		storage[path.size()] = '\0';
		inline_path = {};
		heap_path = std::move(storage);
		len = path.size();
		heap_backed = true;
		return true;
	}
	[[nodiscard]] char const *c_str() const noexcept { return heap_backed ? heap_path.get() : inline_path.c_str(); }
};

struct OwnedBufferStorage {
	std::unique_ptr<std::byte[]> storage{};
	std::size_t size{};
	[[nodiscard]] bool allocate(
		std::size_t requested) noexcept {
		if (requested == 0) {
			storage.reset();
			size = 0;
			return true;
		}
		auto next = std::unique_ptr<std::byte[]>{new (std::nothrow) std::byte[requested]};
		if (!next) {
			return false;
		}
		storage = std::move(next);
		size = requested;
		return true;
	}
	[[nodiscard]] std::span<std::byte> bytes() noexcept { return {storage.get(), size}; }
	[[nodiscard]] std::span<std::byte const> bytes() const noexcept { return {storage.get(), size}; }
};

class RuntimeDirectSlotPool {
	std::unique_ptr<std::uint32_t[]> free_{};
	std::uint32_t first_{};
	std::uint32_t capacity_{};
	std::uint32_t free_count_{};
	std::uint32_t poisoned_count_{};
	int config_error_{};

public:
	void configure(
		FlowRuntimeOptions options) noexcept {
		first_ = options.first_runtime_direct_slot;
		capacity_ = options.runtime_direct_slot_count;
		free_count_ = 0;
		if (capacity_ == 0) {
			return;
		}
		if (first_ > std::numeric_limits<std::uint32_t>::max() - (capacity_ - 1)) {
			config_error_ = -EINVAL;
			capacity_ = 0;
			return;
		}
		free_ = std::unique_ptr<std::uint32_t[]>{new (std::nothrow) std::uint32_t[capacity_]};
		if (!free_) {
			config_error_ = -ENOMEM;
			capacity_ = 0;
			return;
		}
		for (std::uint32_t i = 0; i < capacity_; ++i) {
			free_[i] = first_ + capacity_ - 1 - i;
		}
		free_count_ = capacity_;
	}
	[[nodiscard]] std::expected<DirectSlot, int> acquire() noexcept {
		if (config_error_ != 0) {
			return std::unexpected{config_error_};
		}
		if (free_count_ == 0) {
			return std::unexpected{-ENOSPC};
		}
		return DirectSlot{free_[--free_count_]};
	}
	void release(
		DirectSlot slot) noexcept {
		assert(contains(slot));
		assert(free_count_ < capacity_);
		free_[free_count_++] = slot.value;
	}
	void poison(
		DirectSlot slot) noexcept {
		assert(contains(slot));
		++poisoned_count_;
	}
	[[nodiscard]] bool contains(
		DirectSlot slot) const noexcept {
		return capacity_ != 0 && slot.value >= first_ && slot.value - first_ < capacity_;
	}
	[[nodiscard]] std::uint32_t capacity() const noexcept { return capacity_; }
	[[nodiscard]] std::uint32_t free_count() const noexcept { return free_count_; }
	[[nodiscard]] std::uint32_t poisoned_count() const noexcept { return poisoned_count_; }
};

enum class LinkVariant : std::uint8_t {
	then_,
	hard_,
};
[[nodiscard]] constexpr bool is_valid_flow_op_kind(
	std::uint8_t v) noexcept {
	switch (static_cast<FlowOpKind>(v)) {
	case FlowOpKind::open_direct:
	case FlowOpKind::read:
	case FlowOpKind::write:
	case FlowOpKind::close_direct: return true;
	}
	return false;
}
[[nodiscard]] constexpr bool direct_open_succeeded(
	std::int32_t res) noexcept {
	return res >= 0;
}
struct PendingRead {
	void *buf;
	std::uint32_t len;
	std::uint64_t offset;
};
struct PendingWrite {
	void const *buf;
	std::uint32_t len;
	std::uint64_t offset;
};
struct PendingOpenDirect {
	DirectSlot slot;
	int dfd;
	char const *path;
	int open_flags;
	mode_t mode;
};
struct PendingOp {
	FlowOpKind kind;
	LinkVariant variant = LinkVariant::then_;
	union {
		PendingOpenDirect open;
		PendingRead read;
		PendingWrite write;
	};
};
struct FlowUserData {
	std::uint64_t flow_index :24;
	std::uint64_t generation :24;
	std::uint64_t op_index   :8;
	std::uint64_t op_kind    :8;
};
static_assert(sizeof(FlowUserData) == 8);
[[nodiscard]] constexpr FlowUserData decode_tag(
	std::uint64_t v) noexcept {
	FlowUserData d{};
	d.flow_index = v & 0xFFFFFFu;
	d.generation = (v >> 24U) & 0xFFFFFFu;
	d.op_index = static_cast<std::uint8_t>((v >> 48U) & 0xFFu);
	d.op_kind = static_cast<std::uint8_t>((v >> 56U) & 0xFFu);
	return d;
}

static_assert([] {
	auto const encoded = encode_tag_raw(0x123456u, 0xABCDEFu, 0x42u, 0x7Fu);
	auto const decoded = decode_tag(encoded);
	return decoded.flow_index == 0x123456u
		&& decoded.generation == 0xABCDEFu
		&& decoded.op_index == 0x42u
		&& decoded.op_kind == 0x7Fu;
}());
struct AsyncFlowWaitState {
	std::mutex mutex{};
	std::coroutine_handle<> continuation{};
	std::optional<std::expected<OwnedFlowResult, int>> result{};
	bool detached{};
};
struct DirectFileFlowState {
	std::uint32_t flow_index;
	std::uint32_t generation;
	DirectSlot slot;
	bool runtime_allocated_slot = false;
	std::uint8_t initial_op_count = 0;
	std::uint8_t expected_cqes = 0;
	std::uint8_t seen_cqes = 0;
	bool open_seen = false;
	bool open_ok = false;
	std::int32_t open_res = 0;
	bool close_requested = false;
	bool close_in_chain = false;
	bool close_submitted = false;
	bool close_pending = false;
	bool close_seen = false;
	std::int32_t close_res = 0;
	std::array<OpResult, max_initial_ops> results{};
	std::array<OwnedBufferStorage, max_initial_ops> owned_buffers{};
	std::array<FlowBufferView, max_initial_ops> buffer_views{};
	std::shared_ptr<AsyncFlowWaitState> async_waiter{};
};
[[nodiscard]] inline bool close_needed_pred(
	DirectFileFlowState const &st) noexcept {
	return st.close_requested && st.open_ok;
}
struct DirectFileBuilder {
	DirectSlot slot;
	bool runtime_allocated_slot = false;
	std::array<PendingOp, max_initial_ops> ops{};
	std::uint8_t op_count = 0;
	bool close_requested = false;
	bool owns_path = false;
	OwnedPathStorage owned_path{};
	std::array<OwnedBufferStorage, max_initial_ops> owned_buffers{};
	int err = 0;
};
// ── Slab with O(1) freelist ───────────────────────────────────────────────────
// generation==0 is the never-allocated sentinel; release() leaves it intact.

class FlowSlab {
	std::array<DirectFileFlowState, kMaxFlows> cells_{};
	std::array<std::uint32_t, kMaxFlows> free_{};
	std::uint32_t free_top_ = 0; // index into free_ (stack grows up)
public:
	FlowSlab() noexcept {
		for (std::uint32_t i = 0; i < kMaxFlows; ++i) {
			cells_[i].flow_index = i;
			cells_[i].generation = 0;
			free_[i] = kMaxFlows - 1 - i; // reverse so first pop gives index 0
		}
		free_top_ = kMaxFlows;
	}
	[[nodiscard]] DirectFileFlowState *try_allocate() noexcept {
		if (free_top_ == 0) {
			return nullptr;
		}
		std::uint32_t const i = free_[--free_top_];
		auto &cell = cells_[i];
		std::uint32_t g = (cell.generation + 1) & 0xFFFFFFu;
		if (g == 0) {
			g = 1;
		}
		cell.generation = g;
		return &cell;
	}
	void release(
		DirectFileFlowState &st) noexcept {
		// generation left intact; next try_allocate will bump it.
		// Safety: finish_flow is called only after all std::expected CQEs are observed,
		// so no live CQE for the released owner can arrive after this point.
		free_[free_top_++] = st.flow_index;
	}
	[[nodiscard]] DirectFileFlowState *try_get(
		std::uint32_t flow_idx,
		std::uint32_t gen) noexcept {
		if (flow_idx >= kMaxFlows) {
			return nullptr;
		}
		auto &st = cells_[flow_idx];
		if (st.generation == 0) {
			return nullptr; // never-allocated cell
		}
		if (st.generation != gen) {
			return nullptr; // stale or reallocated
		}
		return &st;
	}
// Test-only slab manipulation
#ifdef CONFLUX_TESTING
	void test_hack_generation(
		std::uint32_t idx,
		std::uint32_t gen) noexcept {
		if (idx < kMaxFlows) {
			cells_[idx].generation = gen;
		}
	}
	void test_hack_drain_freelist() noexcept { free_top_ = 0; }
#endif
};
// ── SBO callback wrapper (internal, never heap-allocates) ─────────────────────
// Capacity: 64 bytes of inline storage. Triggers static_assert at construction
// if the callable is larger.

class FlowCb {
	static constexpr std::size_t kBufSize = 64;
	alignas(std::max_align_t) char buf_[kBufSize]{};
	void (*call_)(char *, FlowResult) noexcept = nullptr;
	void (*dtor_)(char *) noexcept = nullptr;

public:
	FlowCb() noexcept = default;
	FlowCb(FlowCb const &) = delete;
	FlowCb &operator =(FlowCb const &) = delete;
	FlowCb(FlowCb &&) = delete;
	FlowCb &operator =(FlowCb &&) = delete;
	~FlowCb() noexcept {
		if (dtor_ != nullptr) {
			dtor_(buf_);
		}
	}
	template<class F>
	void set(
		F &&f) noexcept {
		using T = std::decay_t<F>;
		static_assert(sizeof(T) <= kBufSize, "FlowCb: callable too large for SBO buffer");
		static_assert(noexcept(std::declval<T &>()(std::declval<FlowResult>())), "FlowCb: callable must be noexcept");
		new (buf_) T(std::forward<F>(f));
		call_ = [](char *p, FlowResult r) noexcept { (*reinterpret_cast<T *>(p))(r); };
		dtor_ = [](char *p) noexcept { reinterpret_cast<T *>(p)->~T(); };
	}
	void operator ()(
		FlowResult r) noexcept {
		if (call_ != nullptr) {
			call_(buf_, r);
		}
	}
	explicit operator bool() const noexcept { return call_ != nullptr; }
};
// ── Link flag helpers ─────────────────────────────────────────────────────────

[[nodiscard]] inline bool uses_fixed_file_fd(
	FlowOpKind k) noexcept {
	return k == FlowOpKind::read || k == FlowOpKind::write;
}
constexpr SqeFlags link_flags = sqe_flags::io_link | sqe_flags::io_hardlink;
[[nodiscard]] SqeFlags link_flag_for_boundary(
	std::uint8_t /*from*/,
	std::uint8_t to,
	DirectFileBuilder const &b,
	bool mode_b) noexcept {
	if (mode_b && to == b.op_count) {
		return (b.op_count == 1) ? sqe_flags::io_link : sqe_flags::io_hardlink;
	}
	return (b.ops[to].variant == LinkVariant::hard_) ? sqe_flags::io_hardlink : sqe_flags::io_link;
}
// ── mode_b_eligible ───────────────────────────────────────────────────────────

[[nodiscard]] bool mode_b_eligible(
	DirectFileBuilder const &b) noexcept {
	if (b.op_count < 1) {
		return false;
	}
	if (b.op_count == 1) {
		return true;
	}
	if (b.ops[1].variant != LinkVariant::then_) {
		return false;
	}
	return std::ranges::all_of(
		std::span{b.ops}.subspan(2, static_cast<std::size_t>(b.op_count) - 2),
		[](PendingOp const &op) noexcept { return op.variant == LinkVariant::hard_; });
}
// ── prep helpers ──────────────────────────────────────────────────────────────

void prep_op(
	io_uring_sqe *sqe,
	std::uint8_t i,
	DirectFileBuilder const &b,
	bool is_close,
	char const *open_path_override = nullptr) noexcept {
	Sqe sqe_view{sqe};
	if (is_close) {
		sqe_view.prep_close_direct(b.slot);
		return;
	}
	auto const &op = b.ops[i];
	switch (op.kind) {
	case FlowOpKind::open_direct:
		sqe_view.prep_openat_direct(
			SqeFd{op.open.dfd},
			open_path_override != nullptr ? open_path_override : op.open.path,
			op.open.open_flags,
			op.open.mode,
			op.open.slot);
		break;
	case FlowOpKind::read:
		sqe_view.prep_read(DirectFd::from_direct(b.slot.value), op.read.buf, op.read.len, op.read.offset);
		break;
	case FlowOpKind::write:
		sqe_view.prep_write(DirectFd::from_direct(b.slot.value), op.write.buf, op.write.len, op.write.offset);
		break;
	case FlowOpKind::close_direct: break;
	}
}
[[nodiscard]] inline std::uint32_t byte_count_of(
	PendingOp const &op) noexcept {
	switch (op.kind) {
	case FlowOpKind::read : return op.read.len;
	case FlowOpKind::write: return op.write.len;
	default               : return 0;
	}
}

} // namespace conflux::uring::flow
// ── Exported: DirectFileFlow (builder handle) ─────────────────────────────────

export namespace conflux::uring::flow {

class DirectFileFlow {
	DirectFileBuilder *b_;
	friend class FlowBuilder;

public:
	explicit DirectFileFlow(
		DirectFileBuilder *b) noexcept
		: b_{b} {}
	DirectFileFlow &then_read(
		void *buf,
		std::size_t len,
		std::uint64_t offset) noexcept {
		return append_read(LinkVariant::then_, buf, len, offset);
	}
	DirectFileFlow &hard_read(
		void *buf,
		std::size_t len,
		std::uint64_t offset) noexcept {
		return append_read(LinkVariant::hard_, buf, len, offset);
	}
	DirectFileFlow &then_read_owned(
		std::size_t len,
		std::uint64_t offset) noexcept {
		return append_read_owned(LinkVariant::then_, len, offset);
	}
	DirectFileFlow &hard_read_owned(
		std::size_t len,
		std::uint64_t offset) noexcept {
		return append_read_owned(LinkVariant::hard_, len, offset);
	}
	DirectFileFlow &then_write(
		void const *buf,
		std::size_t len,
		std::uint64_t offset) noexcept {
		return append_write(LinkVariant::then_, buf, len, offset);
	}
	DirectFileFlow &hard_write(
		void const *buf,
		std::size_t len,
		std::uint64_t offset) noexcept {
		return append_write(LinkVariant::hard_, buf, len, offset);
	}
	DirectFileFlow &then_write_owned(
		std::span<std::byte const> bytes,
		std::uint64_t offset) noexcept {
		return append_write_owned(LinkVariant::then_, bytes, offset);
	}
	DirectFileFlow &hard_write_owned(
		std::span<std::byte const> bytes,
		std::uint64_t offset) noexcept {
		return append_write_owned(LinkVariant::hard_, bytes, offset);
	}
	void close_if_opened() noexcept {
		if (b_ != nullptr && b_->err == 0) {
			b_->close_requested = true;
		}
	}
	[[nodiscard]] bool valid() const noexcept { return b_ != nullptr && b_->err == 0; }
	[[nodiscard]] int last_error() const noexcept { return b_ != nullptr ? b_->err : -EINVAL; }
	[[nodiscard]] explicit operator bool() const noexcept { return valid(); }

private:
	[[nodiscard]] bool check_append(
		LinkVariant var,
		std::size_t len) noexcept {
		if (b_ == nullptr || b_->err != 0) {
			return false;
		}
		if (b_->op_count == 1 && var == LinkVariant::hard_) {
			b_->err = -EINVAL;
			return false;
		}
		if (b_->op_count >= max_initial_ops) {
			b_->err = -ENOBUFS;
			return false;
		}
		if (len > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())) {
			b_->err = -EOVERFLOW;
			return false;
		}
		return true;
	}
	DirectFileFlow &append_read(
		LinkVariant var,
		void *buf,
		std::size_t len,
		std::uint64_t off) noexcept {
		if (!check_append(var, len)) {
			return *this;
		}
		auto &op = b_->ops[b_->op_count++];
		op.kind = FlowOpKind::read;
		op.variant = var;
		op.read = PendingRead{buf, static_cast<std::uint32_t>(len), off};
		return *this;
	}
	DirectFileFlow &append_read_owned(
		LinkVariant var,
		std::size_t len,
		std::uint64_t off) noexcept {
		if (!check_append(var, len)) {
			return *this;
		}
		auto const index = b_->op_count;
		if (!b_->owned_buffers[index].allocate(len)) {
			b_->err = -ENOMEM;
			return *this;
		}
		auto &op = b_->ops[b_->op_count++];
		op.kind = FlowOpKind::read;
		op.variant = var;
		op.read = PendingRead{
			b_->owned_buffers[index].storage.get(),
			static_cast<std::uint32_t>(len),
			off,
		};
		return *this;
	}
	DirectFileFlow &append_write(
		LinkVariant var,
		void const *buf,
		std::size_t len,
		std::uint64_t off) noexcept {
		if (!check_append(var, len)) {
			return *this;
		}
		auto &op = b_->ops[b_->op_count++];
		op.kind = FlowOpKind::write;
		op.variant = var;
		op.write = PendingWrite{buf, static_cast<std::uint32_t>(len), off};
		return *this;
	}
	DirectFileFlow &append_write_owned(
		LinkVariant var,
		std::span<std::byte const> bytes,
		std::uint64_t off) noexcept {
		if (!check_append(var, bytes.size())) {
			return *this;
		}
		auto const index = b_->op_count;
		if (!b_->owned_buffers[index].allocate(bytes.size())) {
			b_->err = -ENOMEM;
			return *this;
		}
		std::ranges::copy(bytes, b_->owned_buffers[index].storage.get());
		auto &op = b_->ops[b_->op_count++];
		op.kind = FlowOpKind::write;
		op.variant = var;
		op.write = PendingWrite{
			b_->owned_buffers[index].storage.get(),
			static_cast<std::uint32_t>(bytes.size()),
			off,
		};
		return *this;
	}
};

} // namespace conflux::uring::flow
// ── FlowRuntime forward declaration ──────────────────────────────────────────

export namespace conflux::uring::flow {

class FlowRuntime;
class AsyncFlowSubmission;

} // namespace conflux::uring::flow
// ── Exported: FlowBuilder ───────────────────────────────────────────────────────

export namespace conflux::uring::flow {

class FlowBuilder {
	Ring &ring_;
	FlowRuntime &rt_;

	void reject(std::uint32_t local_idx, int err) noexcept;
	void reject_unstable_borrowed_paths() noexcept;
	[[nodiscard]] bool reserve_flow_sqes(
		std::uint32_t local_idx,
		std::array<io_uring_sqe *, max_chain_cqes> &sqes,
		std::uint8_t emitted) noexcept;
	void init_flow_state(DirectFileFlowState &state, DirectFileBuilder &b, std::uint8_t emitted, bool mode_b) noexcept;
	[[nodiscard]] char const *move_owned_path_if_needed(DirectFileFlowState &state, DirectFileBuilder &b) noexcept;
	void emit_flow_sqes(
		std::array<io_uring_sqe *, max_chain_cqes> const &sqes,
		DirectFileFlowState &state,
		DirectFileBuilder &b,
		std::uint8_t emitted,
		bool mode_b,
		char const *open_path_override) noexcept;
	[[nodiscard]] DirectFileFlowState *submit_one_flow(std::uint32_t local_idx) noexcept;

public:
	FlowBuilder(
		Ring &ring,
		FlowRuntime &rt) noexcept
		: ring_{ring}
		, rt_{rt} {}
	[[nodiscard]] DirectFileFlow
	open_direct(DirectSlot slot, int dfd, BorrowedPath path, int open_flags, mode_t mode = 0) noexcept;
	[[nodiscard]] DirectFileFlow
	open_direct_owned(DirectSlot slot, int dfd, OwnedInlinePath path, int open_flags, mode_t mode = 0) noexcept;
	[[nodiscard]] DirectFileFlow
	open_direct_owned(DirectSlot slot, int dfd, std::string_view path, int open_flags, mode_t mode = 0) noexcept;
	[[nodiscard]] DirectFileFlow
	open_direct_allocated(int dfd, BorrowedPath path, int open_flags, mode_t mode = 0) noexcept;
	[[nodiscard]] DirectFileFlow
	open_direct_allocated_owned(int dfd, OwnedInlinePath path, int open_flags, mode_t mode = 0) noexcept;
	[[nodiscard]] DirectFileFlow
	open_direct_allocated_owned(int dfd, std::string_view path, int open_flags, mode_t mode = 0) noexcept;
	template<class Fn>
	void with_direct_file(
		DirectSlot slot,
		int dfd,
		BorrowedPath path,
		int open_flags,
		mode_t mode,
		Fn &&build_ops) noexcept {
		auto f = open_direct(slot, dfd, path, open_flags, mode);
		std::forward<Fn>(build_ops)(f);
		f.close_if_opened();
	}
	template<class Fn>
	void with_direct_file_owned(
		DirectSlot slot,
		int dfd,
		OwnedInlinePath path,
		int open_flags,
		mode_t mode,
		Fn &&build_ops) noexcept {
		auto f = open_direct_owned(slot, dfd, path, open_flags, mode);
		std::forward<Fn>(build_ops)(f);
		f.close_if_opened();
	}
	template<class Fn>
	void with_allocated_direct_file(
		int dfd,
		BorrowedPath path,
		int open_flags,
		mode_t mode,
		Fn &&build_ops) noexcept {
		auto f = open_direct_allocated(dfd, path, open_flags, mode);
		std::forward<Fn>(build_ops)(f);
	}
	template<class Fn>
	void with_allocated_direct_file_owned(
		int dfd,
		OwnedInlinePath path,
		int open_flags,
		mode_t mode,
		Fn &&build_ops) noexcept {
		auto f = open_direct_allocated_owned(dfd, path, open_flags, mode);
		std::forward<Fn>(build_ops)(f);
	}
	[[nodiscard]] std::uint32_t submit() noexcept;
	[[nodiscard]] AsyncFlowSubmission async_submit() noexcept;

	[[nodiscard]] std::span<FlowRejection const> rejected_flows() const noexcept;
};

} // namespace conflux::uring::flow
export namespace conflux::uring::flow {

class AsyncFlowSubmission {
	std::shared_ptr<AsyncFlowWaitState> state_{};
	std::optional<std::expected<OwnedFlowResult, int>> immediate_{};

	AsyncFlowSubmission(
		std::shared_ptr<AsyncFlowWaitState> state) noexcept
		: state_{std::move(state)} {}
	explicit AsyncFlowSubmission(
		int error) noexcept
		: immediate_{std::unexpected{error}} {}

	friend class FlowBuilder;

public:
	AsyncFlowSubmission(AsyncFlowSubmission const &) = delete;
	AsyncFlowSubmission &operator =(AsyncFlowSubmission const &) = delete;
	AsyncFlowSubmission(AsyncFlowSubmission &&) noexcept = default;
	AsyncFlowSubmission &operator =(AsyncFlowSubmission &&) = delete;
	~AsyncFlowSubmission() noexcept;
	[[nodiscard]] bool await_ready() const noexcept;
	[[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation) noexcept;
	[[nodiscard]] std::expected<OwnedFlowResult, int> await_resume() noexcept;
};

} // namespace conflux::uring::flow
// ── Exported: FlowRuntime ─────────────────────────────────────────────────────

export namespace conflux::uring::flow {

class FlowRuntime {
	friend class FlowBuilder;

	Ring &ring_;
	bool path_lifetime_stable_;
	FlowSlab slab_;
	FlowCb cb_;
	RuntimeDirectSlotPool runtime_slots_{};

	std::array<DirectFileBuilder, kMaxBatch> builders_{};
	std::array<FlowRejection, kMaxBatch> rejections_{};
	std::unique_ptr<std::array<OwnedPathStorage, kMaxFlows>> owned_paths_{};
	std::uint32_t builder_count_ = 0;
	std::uint32_t rejection_count_ = 0;
	std::uint32_t invalid_cqe_count_ = 0;
#ifdef CONFLUX_TESTING
	std::thread::id owner_thread_id_{std::this_thread::get_id()};
#endif
	struct DeferredClose {
		std::uint32_t flow_index;
		std::uint32_t generation;
	};
	std::array<DeferredClose, kMaxFlows> deferred_{};
	std::uint32_t deferred_count_ = 0;

	[[nodiscard]] static OwnedFlowResult own_result(
		FlowResult result,
		DirectFileFlowState &state) noexcept {
		OwnedFlowResult owned{
			.op_count = static_cast<std::uint8_t>(result.ops.size()),
			.slot = result.slot,
			.runtime_allocated_slot = result.runtime_allocated_slot,
			.close_needed = result.close_needed,
			.close_in_chain = result.close_in_chain,
			.close_cqe_seen = result.close_cqe_seen,
			.close_raw_res = result.close_raw_res,
		};
		std::ranges::copy(result.ops, owned.op_storage.begin());
		for (std::size_t i = 0; i < result.ops.size(); ++i) {
			owned.buffer_storage[i] = OwnedFlowBuffer{
				.storage = std::move(state.owned_buffers[i].storage),
				.size = state.owned_buffers[i].size,
			};
			state.owned_buffers[i].size = 0;
		}
		return owned;
	}
	static void complete_async_waiter(
		std::shared_ptr<AsyncFlowWaitState> const &waiter,
		std::expected<OwnedFlowResult, int> result) noexcept {
		if (!waiter) {
			return;
		}
		std::coroutine_handle<> continuation;
		{
			std::scoped_lock lock{waiter->mutex};
			waiter->result.emplace(std::move(result));
			if (!waiter->detached) {
				continuation = std::exchange(waiter->continuation, {});
			}
		}
		if (continuation) {
			continuation.resume();
		}
	}

public:
	template<class Cb>
	FlowRuntime(
		Ring &ring,
		conflux::uring::IoUringCaps const &caps,
		Cb &&cb,
		FlowRuntimeOptions options = {}) noexcept
		: ring_{ring}
		, path_lifetime_stable_{caps.path_lifetime_stable} {
		cb_.set(std::forward<Cb>(cb));
		runtime_slots_.configure(options);
	}
	~FlowRuntime() noexcept {
		assert(
			deferred_count_ == 0
			&& "FlowRuntime destroyed with pending deferred closes; call abandon_deferred_closes() first");
	}
	[[nodiscard]] std::uint32_t invalid_cqe_count() const noexcept { return invalid_cqe_count_; }
	[[nodiscard]] std::uint32_t runtime_direct_slot_capacity() const noexcept { return runtime_slots_.capacity(); }
	[[nodiscard]] std::uint32_t runtime_direct_slots_free() const noexcept { return runtime_slots_.free_count(); }
	[[nodiscard]] std::uint32_t runtime_direct_slots_poisoned() const noexcept {
		return runtime_slots_.poisoned_count();
	}
	void on_cqe(
		io_uring_cqe *cqe) noexcept {
		assert_owner_thread();
		// user_data=0 sentinel for defensive NOPs emitted after partial SQE acquisition failure
		if (cqe->user_data == 0) {
			return;
		}
		auto tag = decode_tag(cqe->user_data);
		auto *st =
			slab_.try_get(static_cast<std::uint32_t>(tag.flow_index), static_cast<std::uint32_t>(tag.generation));
		if (st == nullptr) {
			handle_invalid(cqe);
			return;
		}

		if (!is_valid_flow_op_kind(static_cast<std::uint8_t>(tag.op_kind))) {
			handle_invalid(cqe);
			return;
		}
		auto kind = static_cast<FlowOpKind>(tag.op_kind);

		if (kind == FlowOpKind::close_direct) {
			bool const close_expected = st->close_in_chain || st->close_submitted;
			if (!close_expected) {
				handle_invalid(cqe);
				return;
			}
			if (static_cast<std::uint8_t>(tag.op_index) != st->initial_op_count) {
				handle_invalid(cqe);
				return;
			}
			if (st->close_seen) {
				handle_invalid(cqe);
				return;
			}
			st->close_seen = true;
			st->close_res = cqe->res;
			if (st->close_in_chain) {
				st->seen_cqes++;
			} else {
				finish_flow(*st);
				return;
			}
		} else {
			if (st->seen_cqes >= st->expected_cqes) {
				handle_invalid(cqe);
				return;
			}
			if (static_cast<std::uint8_t>(tag.op_index) >= st->initial_op_count) {
				handle_invalid(cqe);
				return;
			}
			auto &r = st->results[tag.op_index];
			if (r.kind != kind) {
				handle_invalid(cqe);
				return;
			}
			st->seen_cqes++;
			r.res = cqe->res;
			if (kind == FlowOpKind::open_direct) {
				st->open_seen = true;
				st->open_res = cqe->res;
				st->open_ok = direct_open_succeeded(cqe->res);
			}
		}

		if (st->seen_cqes == st->expected_cqes) {
			on_chain_complete(*st);
		}
	}
	// resume_deferred_close — spec's framework hook; idempotent if close already submitted.
	void resume_deferred_close(
		std::uint32_t flow_idx,
		std::uint32_t gen) noexcept {
		assert_owner_thread();
		auto *st = slab_.try_get(flow_idx, gen);
		if (st == nullptr || !st->close_pending) {
			return;
		}
		auto sqe = ring_.get_sqe();
		if (!sqe) {
			return;
		}
		submit_close_sqe(sqe.raw(), *st);
		for (std::uint32_t i = 0; i < deferred_count_; ++i) {
			if (deferred_[i].flow_index == flow_idx && deferred_[i].generation == gen) {
				deferred_[i] = deferred_[--deferred_count_];
				break;
			}
		}
	}
	// drain_deferred_closes — retries every pending deferred close; iterate
	// end-to-front so resume_deferred_close's swap-with-last removal never shifts
	// an unvisited entry past the current cursor.
	void drain_deferred_closes() noexcept {
		assert_owner_thread();
		std::uint32_t r = deferred_count_;
		while (r-- > 0) {
			resume_deferred_close(deferred_[r].flow_index, deferred_[r].generation);
		}
	}
	[[nodiscard]] std::uint32_t deferred_close_count() const noexcept { return deferred_count_; }
	[[nodiscard]] bool has_deferred_closes() const noexcept { return deferred_count_ != 0; }
	struct AbandonedDeferredClose {
		DirectSlot slot;
		bool runtime_allocated_slot;
		std::uint32_t flow_index;
		std::uint32_t generation;
	};
	// Abandons all pending deferred closes without submitting SQEs and without
	// invoking the normal FlowResult callback. Only for shutdown/fatal-exit cleanup.
	// Caller owns DirectSlotPool and must poison returned slots via on_abandon.
	template<class Fn>
	std::uint32_t abandon_deferred_closes(
		Fn &&on_abandon) noexcept {
		assert_owner_thread();
		static_assert(
			std::is_nothrow_invocable_v<Fn &, AbandonedDeferredClose>,
			"FlowRuntime::abandon_deferred_closes callback must be noexcept");
		std::uint32_t n = 0;
		for (std::uint32_t i = 0; i < deferred_count_; ++i) {
			auto const e = deferred_[i];
			auto *st = slab_.try_get(e.flow_index, e.generation);
			if (st == nullptr || !st->close_pending) {
				continue;
			}
			on_abandon(
				AbandonedDeferredClose{
					.slot = st->slot,
					.runtime_allocated_slot = st->runtime_allocated_slot,
					.flow_index = e.flow_index,
					.generation = e.generation,
				});
			st->close_pending = false;
			auto waiter = std::move(st->async_waiter);
			if (st->runtime_allocated_slot) {
				runtime_slots_.poison(st->slot);
			}
			++n;
			slab_.release(*st);
			complete_async_waiter(waiter, std::unexpected{-ECANCELED});
		}
		deferred_count_ = 0;
		return n;
	}
	[[nodiscard]] FlowBuilder flow() noexcept {
		assert_owner_thread();
		assert(builder_count_ == 0);
		builder_count_ = 0;
		rejection_count_ = 0;
		return FlowBuilder{ring_, *this};
	}
// Test-only slab manipulation forwarded from FlowSlab
#ifdef CONFLUX_TESTING
	void test_hack_slab_generation(
		std::uint32_t idx,
		std::uint32_t gen) noexcept {
		slab_.test_hack_generation(idx, gen);
	}
	void test_hack_drain_slab_freelist() noexcept { slab_.test_hack_drain_freelist(); }
	[[nodiscard]] char const *test_owned_path_ptr(
		std::uint32_t flow_index) const noexcept {
		if (!owned_paths_ || flow_index >= kMaxFlows) {
			return nullptr;
		}
		return (*owned_paths_)[flow_index].c_str();
	}
#endif
private:
#ifdef CONFLUX_TESTING
	void assert_owner_thread() const noexcept { assert(std::this_thread::get_id() == owner_thread_id_); }
#else
	void assert_owner_thread() const noexcept {}
#endif
	[[nodiscard]] bool ensure_owned_paths() noexcept {
		if (owned_paths_) {
			return true;
		}
		auto paths = std::unique_ptr<std::array<OwnedPathStorage, kMaxFlows>>{
			new (std::nothrow) std::array<OwnedPathStorage, kMaxFlows>{}};
		if (!paths) {
			return false;
		}
		owned_paths_ = std::move(paths);
		return true;
	}
	void handle_invalid(
		io_uring_cqe *) noexcept {
		++invalid_cqe_count_;
	}
	void finish_flow(
		DirectFileFlowState &st) noexcept {
		FlowResult const r{
			.ops = std::span<OpResult const>{     st.results.data(), st.initial_op_count},
			.owned_buffers = std::span<FlowBufferView const>{st.buffer_views.data(), st.initial_op_count},
			.slot = st.slot,
			.runtime_allocated_slot = st.runtime_allocated_slot,
			.close_needed = close_needed_pred(st),
			.close_in_chain = st.close_in_chain,
			.close_cqe_seen = st.close_seen,
			.close_raw_res = st.close_res,
		};
		if (cb_) {
			cb_(r);
		}
		auto waiter = std::move(st.async_waiter);
		std::optional<OwnedFlowResult> owned;
		if (waiter) {
			owned = own_result(r, st);
		}
		if (st.runtime_allocated_slot) {
			if (!st.open_ok || (st.close_seen && st.close_res >= 0)) {
				runtime_slots_.release(st.slot);
			} else {
				runtime_slots_.poison(st.slot);
			}
		}
		for (auto &buffer: st.owned_buffers) {
			buffer = {};
		}
		slab_.release(st);
		if (waiter) {
			complete_async_waiter(waiter, std::move(*owned));
		}
	}
	void on_chain_complete(
		DirectFileFlowState &st) noexcept {
		if (st.close_in_chain) {
			finish_flow(st);
			return;
		}
		if (!close_needed_pred(st)) {
			finish_flow(st);
			return;
		}
		if (st.close_submitted) {
			return;
		}

		auto sqe = ring_.get_sqe();
		if (!sqe) {
			st.close_pending = true;
			// invariant: deferred_count_ < kMaxFlows because deferred entries are 1:1 with slab cells
			assert(deferred_count_ < kMaxFlows);
			deferred_[deferred_count_++] = {st.flow_index, st.generation};
			return;
		}
		submit_close_sqe(sqe.raw(), st);
	}
	void submit_close_sqe(
		io_uring_sqe *sqe,
		DirectFileFlowState &st) noexcept {
		auto sqe_view = Sqe{sqe};
		sqe_view.prep_close_direct(st.slot);
		// io_uring_prep_close_direct calls io_uring_initialize_sqe which zeroes flags;
		// explicitly clear link bits anyway — defensive against future prep changes.
		sqe_view.clear_flags(link_flags);
		sqe->user_data = encode_tag(st.flow_index, st.generation, st.initial_op_count, FlowOpKind::close_direct);
		st.close_submitted = true;
		st.close_pending = false;
	}
};

} // namespace conflux::uring::flow

namespace conflux::uring::flow {

AsyncFlowSubmission::~AsyncFlowSubmission() noexcept {
	if (state_) {
		std::scoped_lock lock{state_->mutex};
		state_->detached = true;
		state_->continuation = {};
	}
}
bool AsyncFlowSubmission::await_ready() const noexcept {
	if (immediate_) {
		return true;
	}
	std::scoped_lock lock{state_->mutex};
	return state_->result.has_value();
}
bool AsyncFlowSubmission::await_suspend(
	std::coroutine_handle<> continuation) noexcept {
	std::scoped_lock lock{state_->mutex};
	if (state_->result) {
		return false;
	}
	state_->continuation = continuation;
	return true;
}
std::expected<OwnedFlowResult, int> AsyncFlowSubmission::await_resume() noexcept {
	if (immediate_) {
		return std::move(*immediate_);
	}
	std::scoped_lock lock{state_->mutex};
	return std::move(*state_->result);
}

} // namespace conflux::uring::flow
// ── FlowBuilder method bodies ───────────────────────────────────────────────────

namespace conflux::uring::flow {

DirectFileFlow FlowBuilder::open_direct(
	DirectSlot slot,
	int dfd,
	BorrowedPath path,
	int open_flags,
	mode_t mode) noexcept {
	if (rt_.builder_count_ >= kMaxBatch) {
		if (rt_.rejection_count_ < kMaxBatch) {
			rt_.rejections_[rt_.rejection_count_++] = {rt_.builder_count_, -ENOBUFS};
		}
		return DirectFileFlow{nullptr};
	}
	auto &b = rt_.builders_[rt_.builder_count_++];
	b = {};
	b.slot = slot;
	auto &op = b.ops[b.op_count++];
	op.kind = FlowOpKind::open_direct;
	op.open = {slot, dfd, path.ptr, open_flags, mode};
	return DirectFileFlow{&b};
}
DirectFileFlow FlowBuilder::open_direct_owned(
	DirectSlot slot,
	int dfd,
	OwnedInlinePath path,
	int open_flags,
	mode_t mode) noexcept {
	if (rt_.builder_count_ >= kMaxBatch) {
		if (rt_.rejection_count_ < kMaxBatch) {
			rt_.rejections_[rt_.rejection_count_++] = {rt_.builder_count_, -ENOBUFS};
		}
		return DirectFileFlow{nullptr};
	}
	auto &b = rt_.builders_[rt_.builder_count_++];
	b = {};
	b.slot = slot;
	b.owns_path = true;
	b.owned_path.set_inline(path);
	auto &op = b.ops[b.op_count++];
	op.kind = FlowOpKind::open_direct;
	op.open = {slot, dfd, b.owned_path.c_str(), open_flags, mode};
	return DirectFileFlow{&b};
}
DirectFileFlow FlowBuilder::open_direct_owned(
	DirectSlot slot,
	int dfd,
	std::string_view path,
	int open_flags,
	mode_t mode) noexcept {
	if (rt_.builder_count_ >= kMaxBatch) {
		if (rt_.rejection_count_ < kMaxBatch) {
			rt_.rejections_[rt_.rejection_count_++] = {rt_.builder_count_, -ENOBUFS};
		}
		return DirectFileFlow{nullptr};
	}
	if (path.find('\0') != std::string_view::npos) {
		auto &b = rt_.builders_[rt_.builder_count_++];
		b = {};
		b.err = -EINVAL;
		return DirectFileFlow{&b};
	}
	if (path.size() <= OwnedInlinePath::cap) {
		auto p = OwnedInlinePath::from_sv(path);
		if (!p) {
			auto &b = rt_.builders_[rt_.builder_count_++];
			b = {};
			b.err = p.error();
			return DirectFileFlow{&b};
		}
		return open_direct_owned(slot, dfd, *p, open_flags, mode);
	}
	if (path.size() > PATH_MAX) {
		auto &b = rt_.builders_[rt_.builder_count_++];
		b = {};
		b.err = -ENAMETOOLONG;
		return DirectFileFlow{&b};
	}
	auto &b = rt_.builders_[rt_.builder_count_++];
	b = {};
	b.slot = slot;
	b.owns_path = true;
	if (!b.owned_path.set_heap(path)) {
		b.err = -ENOMEM;
		return DirectFileFlow{&b};
	}
	auto &op = b.ops[b.op_count++];
	op.kind = FlowOpKind::open_direct;
	op.open = {slot, dfd, b.owned_path.c_str(), open_flags, mode};
	return DirectFileFlow{&b};
}
DirectFileFlow FlowBuilder::open_direct_allocated(
	int dfd,
	BorrowedPath path,
	int open_flags,
	mode_t mode) noexcept {
	auto f = open_direct(DirectSlot{}, dfd, path, open_flags, mode);
	if (f.b_ != nullptr) {
		f.b_->runtime_allocated_slot = true;
		f.b_->close_requested = true;
	}
	return f;
}
DirectFileFlow FlowBuilder::open_direct_allocated_owned(
	int dfd,
	OwnedInlinePath path,
	int open_flags,
	mode_t mode) noexcept {
	auto f = open_direct_owned(DirectSlot{}, dfd, path, open_flags, mode);
	if (f.b_ != nullptr) {
		f.b_->runtime_allocated_slot = true;
		f.b_->close_requested = true;
	}
	return f;
}
DirectFileFlow FlowBuilder::open_direct_allocated_owned(
	int dfd,
	std::string_view path,
	int open_flags,
	mode_t mode) noexcept {
	auto f = open_direct_owned(DirectSlot{}, dfd, path, open_flags, mode);
	if (f.b_ != nullptr) {
		f.b_->runtime_allocated_slot = true;
		f.b_->close_requested = true;
	}
	return f;
}
std::span<FlowRejection const> FlowBuilder::rejected_flows() const noexcept {
	return {rt_.rejections_.data(), rt_.rejection_count_};
}
void FlowBuilder::reject(
	std::uint32_t local_idx,
	int err) noexcept {
	if (rt_.rejection_count_ < kMaxBatch) {
		rt_.rejections_[rt_.rejection_count_++] = {local_idx, err};
	}
}
void FlowBuilder::reject_unstable_borrowed_paths() noexcept {
	for (std::uint32_t local_idx = 0; local_idx < rt_.builder_count_; ++local_idx) {
		auto &b = rt_.builders_[local_idx];
		// Preserve earlier builder errors such as -EINVAL, -ENOBUFS,
		// -EOVERFLOW, -ENAMETOOLONG. Only apply path-lifetime rejection
		// to otherwise-valid borrowed-path builders.
		if (b.err == 0 && !rt_.path_lifetime_stable_ && !b.owns_path) {
			b.err = -EOPNOTSUPP;
		}
	}
}
bool FlowBuilder::reserve_flow_sqes(
	std::uint32_t local_idx,
	std::array<io_uring_sqe *, max_chain_cqes> &sqes,
	std::uint8_t emitted) noexcept {
	for (std::uint8_t n = 0; n < emitted; ++n) {
		auto s = ring_.get_sqe();
		if (!s) {
			// Defensive fallback: another issuer or kernel-side SQ pressure may invalidate the
			// earlier sq_space_left() observation. Already-acquired SQEs cannot be un-got,
			// so convert them to ignored NOPs and reject this flow cleanly.
			for (std::uint8_t j = 0; j < n; ++j) {
				Sqe{sqes[j]}.prep_nop().user_data(UserData{0});
			}
			reject(local_idx, -EAGAIN);
			return false;
		}
		sqes[n] = s.raw();
	}
	return true;
}
void FlowBuilder::init_flow_state(
	DirectFileFlowState &state,
	DirectFileBuilder &b,
	std::uint8_t emitted,
	bool mode_b) noexcept {
	state.initial_op_count = b.op_count;
	state.expected_cqes = emitted;
	state.seen_cqes = 0;
	state.slot = b.slot;
	state.runtime_allocated_slot = b.runtime_allocated_slot;
	state.open_seen = false;
	state.open_ok = false;
	state.open_res = 0;
	state.close_requested = b.close_requested;
	state.close_in_chain = mode_b;
	state.close_submitted = false;
	state.close_pending = false;
	state.close_seen = false;
	state.close_res = 0;
	for (std::size_t i = 0; i < state.owned_buffers.size(); ++i) {
		state.owned_buffers[i] = std::move(b.owned_buffers[i]);
		state.buffer_views[i] = FlowBufferView{state.owned_buffers[i].bytes()};
	}
	state.async_waiter.reset();
}
char const *FlowBuilder::move_owned_path_if_needed(
	DirectFileFlowState &state,
	DirectFileBuilder &b) noexcept {
	if (!b.owns_path) {
		return nullptr;
	}
	(*rt_.owned_paths_)[state.flow_index] = std::move(b.owned_path);
	return (*rt_.owned_paths_)[state.flow_index].c_str();
}
void FlowBuilder::emit_flow_sqes(
	std::array<io_uring_sqe *, max_chain_cqes> const &sqes,
	DirectFileFlowState &state,
	DirectFileBuilder &b,
	std::uint8_t emitted,
	bool mode_b,
	char const *open_path_override) noexcept {
	for (std::uint8_t i = 0; i < emitted; ++i) {
		bool const is_close = mode_b && (i == b.op_count);
		FlowOpKind const kind = is_close ? FlowOpKind::close_direct : b.ops[i].kind;
		io_uring_sqe *sqe = sqes[i];

		prep_op(sqe, i, b, is_close, i == 0 ? open_path_override : nullptr);

		auto sqe_view = Sqe{sqe};
		sqe_view.fixed_file(uses_fixed_file_fd(kind));

		sqe_view.clear_flags(link_flags);
		if (i + 1 < emitted) {
			sqe_view.add_flags(link_flag_for_boundary(i, std::uint8_t(i + 1), b, mode_b));
		}

		sqe->user_data = encode_tag(state.flow_index, state.generation, i, kind);

		if (!is_close) {
			state.results[i] = OpResult{
				.res = 0,
				.requested = byte_count_of(b.ops[i]),
				.kind = kind,
			};
		}
	}
}
DirectFileFlowState *FlowBuilder::submit_one_flow(
	std::uint32_t local_idx) noexcept {
	auto &b = rt_.builders_[local_idx];
	if (b.err != 0) {
		reject(local_idx, b.err);
		return nullptr;
	}
	if (b.owns_path && !rt_.ensure_owned_paths()) {
		reject(local_idx, -ENOMEM);
		return nullptr;
	}
	if (!b.runtime_allocated_slot && rt_.runtime_slots_.contains(b.slot)) {
		reject(local_idx, -EBUSY);
		return nullptr;
	}

	bool const mode_b = b.close_requested && mode_b_eligible(b);
	std::uint8_t const emitted = static_cast<std::uint8_t>(b.op_count + (mode_b ? 1u : 0u));

	auto *state_ptr = rt_.slab_.try_allocate();
	if (state_ptr == nullptr) {
		reject(local_idx, -ENOSPC);
		return nullptr;
	}
	bool runtime_slot_leased = false;
	if (b.runtime_allocated_slot) {
		auto slot = rt_.runtime_slots_.acquire();
		if (!slot) {
			rt_.slab_.release(*state_ptr);
			reject(local_idx, slot.error());
			return nullptr;
		}
		b.slot = *slot;
		b.ops[0].open.slot = *slot;
		runtime_slot_leased = true;
	}

	if (ring_.sq_space_left() < emitted) {
		if (runtime_slot_leased) {
			rt_.runtime_slots_.release(b.slot);
		}
		rt_.slab_.release(*state_ptr);
		reject(local_idx, -EAGAIN);
		return nullptr;
	}

	std::array<io_uring_sqe *, max_chain_cqes> sqes{};
	if (!reserve_flow_sqes(local_idx, sqes, emitted)) {
		if (runtime_slot_leased) {
			rt_.runtime_slots_.release(b.slot);
		}
		rt_.slab_.release(*state_ptr);
		return nullptr;
	}

	auto &state = *state_ptr;
	init_flow_state(state, b, emitted, mode_b);
	auto const *open_path_override = move_owned_path_if_needed(state, b);
	emit_flow_sqes(sqes, state, b, emitted, mode_b, open_path_override);
	return std::addressof(state);
}
std::uint32_t FlowBuilder::submit() noexcept {
	rt_.assert_owner_thread();
	reject_unstable_borrowed_paths();
	std::uint32_t accepted = 0;
	for (std::uint32_t local_idx = 0; local_idx < rt_.builder_count_; ++local_idx) {
		if (submit_one_flow(local_idx) != nullptr) {
			++accepted;
		}
	}

	for (std::uint32_t local_idx = 0; local_idx < rt_.builder_count_; ++local_idx) {
		rt_.builders_[local_idx] = {};
	}
	rt_.builder_count_ = 0;
	return accepted;
}
AsyncFlowSubmission FlowBuilder::async_submit() noexcept {
	rt_.assert_owner_thread();
	if (rt_.builder_count_ != 1) {
		for (std::uint32_t local_idx = 0; local_idx < rt_.builder_count_; ++local_idx) {
			reject(local_idx, -EINVAL);
		}
		for (std::uint32_t local_idx = 0; local_idx < rt_.builder_count_; ++local_idx) {
			rt_.builders_[local_idx] = {};
		}
		rt_.builder_count_ = 0;
		return AsyncFlowSubmission{-EINVAL};
	}
	std::shared_ptr<AsyncFlowWaitState> waiter;
	try {
		waiter = std::make_shared<AsyncFlowWaitState>();
	} catch (std::bad_alloc const &) {
		reject(0, -ENOMEM);
		rt_.builders_[0] = {};
		rt_.builder_count_ = 0;
		return AsyncFlowSubmission{-ENOMEM};
	}
	reject_unstable_borrowed_paths();
	auto *state = submit_one_flow(0);
	rt_.builders_[0] = {};
	rt_.builder_count_ = 0;
	if (state == nullptr) {
		int const error = rt_.rejection_count_ == 0 ? -EIO : rt_.rejections_[rt_.rejection_count_ - 1].err;
		return AsyncFlowSubmission{error};
	}
	state->async_waiter = waiter;
	return AsyncFlowSubmission{std::move(waiter)};
}

} // namespace conflux::uring::flow
