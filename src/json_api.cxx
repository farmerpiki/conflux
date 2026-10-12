module;
#include <cassert>
#include <cstdint>
#if defined(CONFLUX_JSON_HASH_PROVIDER_XXHASH)
	#include <xxhash.h>
#endif
// <immintrin.h> → mm_malloc.h → stdlib.h → pthreadtypes.h conflicts with the
// std module BMI under GCC -freflection; scalar fallback used in that build.
#include "json_simd_backend.hxx"

// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables)
export module conflux.json:api;
import std;
import std.compat;
import conflux.types;
// NOLINTEND(cppcoreguidelines-avoid-non-const-global-variables)

extern "C" void *conflux_json_new_c_locale() noexcept;
extern "C" double conflux_json_strtod_c_locale(char const *text, char **end, void *locale) noexcept;
extern "C" std::ptrdiff_t conflux_json_getrandom(void *buffer, std::size_t length, unsigned int flags) noexcept;

export namespace conflux::json {

// ---------------------------------------------------------------------------
// Forward declarations (exported types)
// ---------------------------------------------------------------------------

class Document;
class NodeRef;
class ObjectView;
class ArrayView;
class JsonNumberView;
class ValueBuilder;
class ObjectBuilder;
class ArrayBuilder;
struct JsonError;
class JsonPath;
class ObjectMemberRange;
class ArrayElementRange;
struct ObjectMember;
struct WarmIndexOptions;
template<class T>
class Nullable;
class JsonStringToken;
class JsonReader;
class JsonStreamReader;
struct JsonArenaOptions;
class ArenaDocument;
class JsonArena;
class NdjsonRange;
class JsonAccumulator;

[[nodiscard]] std::optional<std::string> decode_json_pointer_token(std::string_view token);

namespace dump_detail {

void dump_string(std::string_view sv, std::string &out, bool ascii_only);

} // namespace dump_detail

// ---------------------------------------------------------------------------
// JsonKind / stage / issue code
// ---------------------------------------------------------------------------

// NOLINTNEXTLINE(performance-enum-size)
enum class JsonKind {
	object,
	array,
	string,
	number,
	boolean,
	null,
};
// NOLINTNEXTLINE(performance-enum-size)
enum class JsonStage {
	parse,
	lookup,
	decode,
	build,
	dump,
	json_patch,
};
// NOLINTNEXTLINE(performance-enum-size)
enum class JsonIssueCode {
	syntax_error,
	unexpected_eof,
	trailing_garbage,
	invalid_utf8,
	invalid_unicode_escape,
	invalid_pointer,
	duplicate_member,
	missing_member,
	wrong_kind,
	index_out_of_range,
	invalid_number,
	number_out_of_range,
	sign_mismatch,
	invalid_value,
	constraint_violation,
	nesting_too_deep,
	input_too_large,
	string_too_large,
	output_too_large,
	resource_exhausted,
	invalid_patch,
	patch_op_missing,
	patch_op_unknown,
	patch_path_missing,
	patch_path_invalid,
	patch_from_missing,
	patch_from_invalid,
	patch_test_failed,
	patch_target_missing,
	patch_parent_missing,
	patch_array_index_invalid,
	patch_array_index_out_of_range,
	patch_move_into_child,
	patch_remove_document_root,
	patch_too_many_operations,
	patch_pointer_too_deep,
};
struct JsonSourceLocation {
	std::size_t offset{};
	std::size_t line{1};
	std::size_t column{1};
};

// NOLINTNEXTLINE(performance-enum-size)
enum class DuplicateKeyPolicy : std::uint8_t {
	reject, // RFC 8259 recommended; current default
	last_wins, // keep last value; first occurrence's name position preserved
	first_wins, // keep first value; duplicate parsed for syntax, then discarded
};
// ---------------------------------------------------------------------------
// JsonPath
// ---------------------------------------------------------------------------

struct JsonPathMember {
	std::string name;
};
struct JsonPathIndex {
	std::size_t index{};
};
using JsonPathSegment = std::variant<JsonPathMember, JsonPathIndex>;
class JsonPath {
	std::vector<JsonPathSegment> segs_;

public:
	static JsonPath root() { return {}; }
	JsonPath() = default;
	JsonPath(JsonPath const &) = default;
	JsonPath(JsonPath &&) noexcept = default;
	JsonPath &operator =(JsonPath const &) = default;
	JsonPath &operator =(JsonPath &&) noexcept = default;
	[[nodiscard]] bool empty() const noexcept { return segs_.empty(); }
	[[nodiscard]] std::size_t size() const noexcept { return segs_.size(); }
	void reserve(
		std::size_t n) {
		segs_.reserve(n);
	}
	void push_member(
		std::string_view name) {
		segs_.emplace_back(JsonPathMember{std::string{name}});
	}
	void push_index(
		std::size_t idx) {
		segs_.emplace_back(JsonPathIndex{idx});
	}
	void pop() noexcept {
		if (!segs_.empty()) {
			segs_.pop_back();
		}
	}
	[[nodiscard]] JsonPathSegment const &segment(
		std::size_t i) const {
		// NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-A-index)
		return segs_[i];
	}
	[[nodiscard]] auto begin() const noexcept { return segs_.begin(); }
	[[nodiscard]] auto end() const noexcept { return segs_.end(); }
	[[nodiscard]] std::string to_pointer() const;
	static std::expected<JsonPath, JsonError> from_pointer(std::string_view sv);

	bool friend operator ==(JsonPath const &, JsonPath const &) = default;
};

} // namespace conflux::json

template<>
struct std::hash<conflux::json::JsonPath> {
	std::size_t operator ()(
		conflux::json::JsonPath const &p) const noexcept {
		std::size_t h = 0;
		for (auto const &seg: p) {
			std::size_t const sh = holds_alternative<conflux::json::JsonPathMember>(seg) ?
									   std::hash<std::string>{}(get<conflux::json::JsonPathMember>(seg).name) :
									   std::hash<std::size_t>{}(get<conflux::json::JsonPathIndex>(seg).index);
			h ^= sh + 0x9e3779b9U + (h << 6U) + (h >> 2U);
		}
		return h;
	}
};

export namespace conflux::json {

// ---------------------------------------------------------------------------
// JsonError
// ---------------------------------------------------------------------------

struct JsonError {
	JsonStage stage{JsonStage::parse};
	JsonIssueCode code{JsonIssueCode::syntax_error};
	JsonPath path{};
	std::optional<JsonSourceLocation> source{};
	std::optional<JsonKind> expected_kind{};
	std::optional<JsonKind> actual_kind{};
	std::optional<std::string> member_name{};
	std::optional<std::string> target_type{};
	std::optional<std::size_t> requested_index{};
	std::optional<std::size_t> container_size{};
	std::optional<std::size_t> operation_index{};
	std::optional<std::string> operation{};
	std::optional<std::string> pointer{};
	std::optional<std::string> from_pointer{};
	std::string message{};
	[[nodiscard]] JsonError with_prefix(
		this JsonError const &self,
		JsonPath const &prefix) {
		JsonError copy = self;
		JsonPath full;
		full.reserve(prefix.size() + self.path.size());
		for (auto const &s: prefix) {
			if (holds_alternative<JsonPathMember>(s)) {
				full.push_member(get<JsonPathMember>(s).name);
			} else {
				full.push_index(get<JsonPathIndex>(s).index);
			}
		}
		for (auto const &s: self.path) {
			if (holds_alternative<JsonPathMember>(s)) {
				full.push_member(get<JsonPathMember>(s).name);
			} else {
				full.push_index(get<JsonPathIndex>(s).index);
			}
		}
		copy.path = std::move(full);
		return copy;
	}
};

namespace detail {

[[nodiscard]] inline JsonError duplicate_member_error(
	JsonStage stage,
	std::string_view name) {
	return JsonError{
		.stage = stage,
		.code = JsonIssueCode::duplicate_member,
		.member_name = std::string{name},
		.message = std::format("duplicate member: {}", name)};
}

} // namespace detail

// ---------------------------------------------------------------------------
// LimitOption / JsonParseOptions
// ---------------------------------------------------------------------------

struct NoLimit {};
inline constexpr NoLimit no_limit{};
class LimitOption {
	enum class Tag : std::uint8_t {
		default_,
		unlimited,
		bound,
	};
	Tag tag_{Tag::default_};
	std::size_t value_{};

public:
	constexpr LimitOption() noexcept = default;
	// NOLINTNEXTLINE(google-explicit-constructor,hicpp-explicit-conversions)
	constexpr LimitOption(
		NoLimit) noexcept
		: tag_{Tag::unlimited} {}
	constexpr explicit LimitOption(
		std::size_t v) noexcept
		: tag_{Tag::bound}
		, value_{v} {}
	[[nodiscard]] static constexpr LimitOption bound(
		std::size_t v) noexcept {
		return LimitOption{v};
	}
	[[nodiscard]] constexpr bool is_default() const noexcept { return tag_ == Tag::default_; }
	[[nodiscard]] constexpr bool is_unlimited() const noexcept { return tag_ == Tag::unlimited; }
	[[nodiscard]] constexpr std::optional<std::size_t> explicit_value() const noexcept {
		if (tag_ == Tag::bound) {
			return value_;
		}
		return std::nullopt;
	}
	[[nodiscard]] constexpr bool exceeds(
		std::size_t n,
		std::size_t default_cap) const noexcept {
		if (tag_ == Tag::unlimited) {
			return false;
		}
		if (tag_ == Tag::default_) {
			return n > default_cap;
		}
		return n > value_;
	}
};

enum class ParseMode : std::uint8_t {
	strict,
	json5,
};
struct JsonParseOptions {
	LimitOption max_depth;
	LimitOption max_input_size;
	LimitOption max_string_size;
	DuplicateKeyPolicy duplicate_key{DuplicateKeyPolicy::reject};
	std::optional<std::uint32_t> warm_threshold{};
	ParseMode mode{ParseMode::strict};
};

struct JsonParseStorageStats {
	std::size_t input_bytes{};
	std::size_t nodes_size{};
	std::size_t nodes_capacity{};
	std::size_t array_children_size{};
	std::size_t array_children_capacity{};
	std::size_t object_members_size{};
	std::size_t object_members_capacity{};
	std::size_t string_arena_size{};
	std::size_t string_arena_capacity{};
	std::size_t string_arena_reserve_bytes{};
	std::size_t duplicate_hash_promotions{};
	std::size_t duplicate_hash_inserts{};
	std::size_t duplicate_member_hits{};
	std::size_t first_wins_rollbacks{};
	std::size_t last_wins_updates{};
};

// NOLINTNEXTLINE(performance-enum-size)
enum class UnknownMemberPolicy : std::uint8_t {
	reject,
	ignore,
};
struct JsonDecodeOptions {
	UnknownMemberPolicy unknown_members{UnknownMemberPolicy::reject};
};

struct JsonDecodeScratch {
	std::pmr::memory_resource *resource{std::pmr::get_default_resource()};
	std::array<char, 256> key_inline{};
	std::pmr::vector<char> key_overflow{resource};
	std::array<char, 256> string_inline{};
	std::pmr::vector<char> string_overflow{resource};
	std::pmr::vector<std::uint64_t> found_bits{resource};

	void reset_resource(
		std::pmr::memory_resource *mr = std::pmr::get_default_resource()) {
		resource = mr != nullptr ? mr : std::pmr::get_default_resource();
		std::destroy_at(std::addressof(key_overflow));
		std::construct_at(std::addressof(key_overflow), resource);
		std::destroy_at(std::addressof(string_overflow));
		std::construct_at(std::addressof(string_overflow), resource);
		std::destroy_at(std::addressof(found_bits));
		std::construct_at(std::addressof(found_bits), resource);
	}
};

// The parser/DOM prototype policy makes the intended replacement architecture
// explicit without starting a broad parser rewrite. The current implementation
// below already provides the three storage routes we want to preserve: borrowed
// view documents, PMR-backed owned/caller-resource documents, and reusable arena
// documents. Future tokenizer/DOM work should keep these policy names stable and
// replace implementations behind them.
enum class JsonDomInputOwnership : std::uint8_t {
	borrowed_view,
	owned_copy,
	owned_move,
};

enum class JsonDomStorageModel : std::uint8_t {
	standalone_document,
	caller_pmr_document,
	reusable_arena,
};

enum class JsonDomStringModel : std::uint8_t {
	view_unescaped_copy_decoded,
};

enum class JsonDomNumberModel : std::uint8_t {
	preserve_lexeme_parse_on_access,
};

enum class JsonDomUtf8Model : std::uint8_t {
	strict_validate_on_parse,
};

enum class JsonDomErrorModel : std::uint8_t {
	expected_json_error,
};

enum class JsonDomObjectIndexModel : std::uint8_t {
	preserve_order_warm_hash_on_demand,
};

struct JsonDomPolicy {
	JsonDomInputOwnership input{JsonDomInputOwnership::borrowed_view};
	JsonDomStorageModel storage{JsonDomStorageModel::standalone_document};
	JsonDomStringModel strings{JsonDomStringModel::view_unescaped_copy_decoded};
	JsonDomNumberModel numbers{JsonDomNumberModel::preserve_lexeme_parse_on_access};
	JsonDomUtf8Model utf8{JsonDomUtf8Model::strict_validate_on_parse};
	JsonDomErrorModel errors{JsonDomErrorModel::expected_json_error};
	JsonDomObjectIndexModel object_index{JsonDomObjectIndexModel::preserve_order_warm_hash_on_demand};
	JsonParseOptions parse{};

	[[nodiscard]] static constexpr JsonDomPolicy view_first(
		JsonParseOptions parse_opts = {}) noexcept {
		return JsonDomPolicy{
			.input = JsonDomInputOwnership::borrowed_view,
			.storage = JsonDomStorageModel::standalone_document,
			.parse = parse_opts};
	}

	[[nodiscard]] static constexpr JsonDomPolicy owning_document(
		JsonParseOptions parse_opts = {}) noexcept {
		return JsonDomPolicy{
			.input = JsonDomInputOwnership::owned_copy,
			.storage = JsonDomStorageModel::standalone_document,
			.parse = parse_opts};
	}

	[[nodiscard]] static constexpr JsonDomPolicy caller_pmr(
		JsonParseOptions parse_opts = {}) noexcept {
		return JsonDomPolicy{
			.input = JsonDomInputOwnership::owned_copy,
			.storage = JsonDomStorageModel::caller_pmr_document,
			.parse = parse_opts};
	}

	[[nodiscard]] static constexpr JsonDomPolicy arena_reuse(
		JsonParseOptions parse_opts = {}) noexcept {
		return JsonDomPolicy{
			.input = JsonDomInputOwnership::owned_copy,
			.storage = JsonDomStorageModel::reusable_arena,
			.parse = parse_opts};
	}

	[[nodiscard]] static constexpr JsonDomPolicy arena_borrowed(
		JsonParseOptions parse_opts = {}) noexcept {
		return JsonDomPolicy{
			.input = JsonDomInputOwnership::borrowed_view,
			.storage = JsonDomStorageModel::reusable_arena,
			.parse = parse_opts};
	}
};

struct JsonByteRange {
	std::size_t start;
	std::size_t end;
};

// ---------------------------------------------------------------------------
// Internal storage
// ---------------------------------------------------------------------------

enum class NodeKind : std::uint8_t {
	null_,
	boolean,
	number,
	string_,
	array_,
	object,
};

// ---------------------------------------------------------------------------
// Phase 0 (v11) — Node flag bits.
//
// Storage flags (where the bytes live; populated in Phase 1+ — for Phase 0,
// numbers/strings still live in string_arena and these flags are clear).
// ---------------------------------------------------------------------------

constexpr std::uint8_t kStorageInputView = 0x01; // off,len index into input_view
constexpr std::uint8_t kRawJsonSlice = 0x02; // bytes are raw JSON content (dump-safe memcpy)
constexpr std::uint8_t kValueExternalView =
	0x80; // off indexes external_ptrs_, value is caller-owned (string nodes only)

// Number value-kind flags (at most one of kValKind* set on a number node).
constexpr std::uint8_t kLexIntForm = 0x08; // lexeme matches -?(0|[1-9][0-9]*)
constexpr std::uint8_t kValKindInt = 0x10; // ival valid
constexpr std::uint8_t kValKindUint = 0x20; // uval valid
constexpr std::uint8_t kValKindF64 = 0x40; // dval valid
constexpr std::uint8_t kValKindDeferred = 0x04; // range-error f64 ≤ 4 KiB; std::from_chars deferred to to_f64()

// All three kValKind* clear on a number node = f64-overflow (lexeme preserved).

// kMemberExternalView: name is caller-owned. name_off indexes DocumentStorage::external_ptrs_.
constexpr std::uint32_t kMemberExternalView = 0x04u;
struct MemberEntry {
	std::uint32_t name_off; // arena offset; or external_ptrs_ index when kMemberExternalView
	std::uint32_t name_len;
	std::uint32_t val_node;
	std::uint32_t name_flags; // 0=arena; kStorageInputView=0x01; kMemberExternalView=0x04
};
static_assert(sizeof(MemberEntry) == 16);
static_assert(std::is_trivially_copyable_v<MemberEntry>);

// ---------------------------------------------------------------------------
// Phase 6 — ObjHashTable (v14 HHH–JJJ, v15 RRR–SSS)
// ---------------------------------------------------------------------------

constexpr std::uint32_t kEmptySlot = ~std::uint32_t{};
struct ObjHashSlot {
	std::uint32_t member_index{kEmptySlot};
	std::uint32_t name_hash{0};
};
static_assert(sizeof(ObjHashSlot) == 8);
struct ObjHashTable {
	std::uint32_t capacity;
	std::uint32_t member_count;
	std::uint64_t hash_seed;
	std::pmr::memory_resource *mr;
	[[nodiscard]] ObjHashSlot *slots_data() noexcept {
		// NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
		return reinterpret_cast<ObjHashSlot *>(this + 1);
	}
	[[nodiscard]] ObjHashSlot const *slots_data() const noexcept {
		// NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
		return reinterpret_cast<ObjHashSlot const *>(this + 1);
	}
	// ptr_cache follows slots: one char const* per member (build_table fills all member_count
	// entries before the table is published; lookup_in reads via s.member_index).
	[[nodiscard]] char const **ptr_cache_data() noexcept {
		// NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
		return reinterpret_cast<char const **>(slots_data() + capacity);
	}
	[[nodiscard]] char const *const *ptr_cache_data() const noexcept {
		// NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
		return reinterpret_cast<char const *const *>(slots_data() + capacity);
	}
	static ObjHashTable *create(
		std::uint32_t capacity,
		std::uint32_t member_count,
		std::uint64_t hash_seed,
		std::pmr::memory_resource *mr = std::pmr::new_delete_resource()) noexcept;
	[[nodiscard]] static constexpr std::size_t allocation_bytes(
		std::uint32_t capacity,
		std::uint32_t member_count) noexcept {
		constexpr auto max = std::numeric_limits<std::size_t>::max();
		std::size_t bytes = sizeof(ObjHashTable);
		if (capacity > (max - bytes) / sizeof(ObjHashSlot)) {
			return max;
		}
		bytes += sizeof(ObjHashSlot) * static_cast<std::size_t>(capacity);
		if (member_count > (max - bytes) / sizeof(char const *)) {
			return max;
		}
		return bytes + sizeof(char const *) * static_cast<std::size_t>(member_count);
	}
	static void destroy(ObjHashTable *t) noexcept;
};
constexpr std::uint32_t kHashThreshold = 32;
constexpr std::uint32_t kProbeChainMax = 64;
constexpr std::uint32_t kMaxHashTableCapacity = 1u << 30;
// FI-7 — practical std::byte budget on the per-object std::hash index to bound
// DoS payloads. 256 MiB / 8 B per slot = 32 Mi slots; well above any
// realistic object size.
constexpr std::size_t kMaxHashIndexBytes = 256ULL * 1024 * 1024;
// FI-1 — sentinel value stashed into hash_idx_raw when a previous build
// attempt failed (probe-cap reached or budget exceeded). Subsequent
// find_member calls observe the sentinel and short-circuit straight to
// the linear scan, avoiding repeated build attempts. The Document
// destructor and published-table reads must treat this sentinel as
// "no table" (i.e. neither dereference nor delete it).
inline ObjHashTable *const kHashBuildFailedSentinel = reinterpret_cast<ObjHashTable *>(static_cast<uintptr_t>(1));
// ---------------------------------------------------------------------------
// Phase 0 (v11) — Node, 24 B, std::uint32_t offsets, union payload.
//
// The 8-std::byte union's active member is determined by (kind, flags):
//   kind == null_                          → none (zero-init via _raw)
//   kind == boolean                        → bool_val
//   kind == string_                        → none (bytes via off/len)
//   kind == number, flags & kValKindInt    → ival
//   kind == number, flags & kValKindUint   → uval
//   kind == number, flags & kValKindF64    → dval
//   kind == number, flags & kValKindDeferred → range-error f64 (≤4 KiB); strtod_l at to_f64()
//   kind == number, no kValKind* flag      → f64-overflow; lexeme only
//   kind == A                          → none (children via off/len)
//   kind == object                         → hash_idx_raw (lazy; nullable)
// Construction goes exclusively through factory helpers below.
// ---------------------------------------------------------------------------

struct Node {
	NodeKind kind;
	std::uint8_t flags;
	std::uint16_t _pad0;
	std::uint32_t off;
	std::uint32_t len;
	std::uint32_t _pad1;
	union {
		bool bool_val;
		std::int64_t ival;
		std::uint64_t uval;
		double dval;
		ObjHashTable *hash_idx_raw;
		std::uint64_t _raw;
	};
};
static_assert(sizeof(Node) == 24);
static_assert(alignof(Node) >= 8);
static_assert(std::is_trivially_copyable_v<Node>);
static_assert(std::is_trivially_destructible_v<Node>);
static_assert(std::atomic_ref<ObjHashTable *>::is_always_lock_free);
static_assert(alignof(Node) >= std::atomic_ref<ObjHashTable *>::required_alignment);
// Factory helpers (Correction NN/MMM): every kind transition routes through here.
namespace detail {

[[nodiscard]] inline Node make_null() noexcept {
	return Node{.kind = NodeKind::null_, .flags = 0, ._pad0 = 0, .off = 0, .len = 0, ._pad1 = 0, ._raw = 0};
}
[[nodiscard]] inline Node make_bool(
	bool v) noexcept {
	return Node{.kind = NodeKind::boolean, .flags = 0, ._pad0 = 0, .off = 0, .len = 0, ._pad1 = 0, .bool_val = v};
}
[[nodiscard]] inline Node make_string(
	std::uint32_t off,
	std::uint32_t len,
	std::uint8_t flags) noexcept {
	return Node{.kind = NodeKind::string_, .flags = flags, ._pad0 = 0, .off = off, .len = len, ._pad1 = 0, ._raw = 0};
}
[[nodiscard]] inline Node node_array(
	std::uint32_t off,
	std::uint32_t len) noexcept {
	return Node{.kind = NodeKind::array_, .flags = 0, ._pad0 = 0, .off = off, .len = len, ._pad1 = 0, ._raw = 0};
}
[[nodiscard]] inline Node node_object(
	std::uint32_t off,
	std::uint32_t len) noexcept {
	return Node{
		.kind = NodeKind::object,
		.flags = 0,
		._pad0 = 0,
		.off = off,
		.len = len,
		._pad1 = 0,
		.hash_idx_raw = nullptr};
}
[[nodiscard]] inline Node make_number_int(
	std::uint32_t off,
	std::uint32_t len,
	std::uint8_t storage_flags,
	std::int64_t v) noexcept {
	return Node{
		.kind = NodeKind::number,
		.flags = static_cast<std::uint8_t>(storage_flags | kLexIntForm | kValKindInt),
		._pad0 = 0,
		.off = off,
		.len = len,
		._pad1 = 0,
		.ival = v};
}
[[nodiscard]] inline Node make_number_uint(
	std::uint32_t off,
	std::uint32_t len,
	std::uint8_t storage_flags,
	std::uint64_t v) noexcept {
	return Node{
		.kind = NodeKind::number,
		.flags = static_cast<std::uint8_t>(storage_flags | kLexIntForm | kValKindUint),
		._pad0 = 0,
		.off = off,
		.len = len,
		._pad1 = 0,
		.uval = v};
}
[[nodiscard]] inline Node make_number_f64(
	std::uint32_t off,
	std::uint32_t len,
	std::uint8_t storage_flags,
	double v,
	bool int_form) noexcept {
	std::uint8_t const flags = static_cast<std::uint8_t>(storage_flags | (int_form ? kLexIntForm : 0) | kValKindF64);
	return Node{.kind = NodeKind::number, .flags = flags, ._pad0 = 0, .off = off, .len = len, ._pad1 = 0, .dval = v};
}
[[nodiscard]] inline Node make_number_overflow(
	std::uint32_t off,
	std::uint32_t len,
	std::uint8_t storage_flags,
	bool int_form) noexcept {
	std::uint8_t const flags = static_cast<std::uint8_t>(storage_flags | (int_form ? kLexIntForm : 0));
	return Node{.kind = NodeKind::number, .flags = flags, ._pad0 = 0, .off = off, .len = len, ._pad1 = 0, ._raw = 0};
}
[[nodiscard]] inline Node make_number_deferred(
	std::uint32_t off,
	std::uint32_t len,
	std::uint8_t storage_flags) noexcept {
	return Node{
		.kind = NodeKind::number,
		.flags = static_cast<std::uint8_t>(storage_flags | kValKindDeferred),
		._pad0 = 0,
		.off = off,
		.len = len,
		._pad1 = 0,
		._raw = 0};
}
[[nodiscard]] inline std::uint64_t make_hash_seed() noexcept {
	std::uint64_t seed{};
	if (conflux_json_getrandom(&seed, sizeof(seed), 0) != static_cast<std::ptrdiff_t>(sizeof(seed))) {
		seed = reinterpret_cast<uintptr_t>(&seed) ^ UINT64_C(0x517cc1b727220a95);
	}
	return seed;
}

} // namespace detail
struct DocumentStorage {
	std::pmr::vector<Node> nodes;
	std::pmr::string string_arena;
	std::pmr::vector<std::uint32_t> array_children;
	std::pmr::vector<MemberEntry> object_members;
	std::vector<char const *> external_ptrs_; // indexed by MemberEntry::name_off when kMemberExternalView
	std::string owned_input;
	std::string_view input_view;
	std::uint32_t root_node{0};
	std::uint32_t bom_prefix_bytes{0};
	std::pmr::memory_resource *hash_mr_{std::pmr::new_delete_resource()};
	JsonParseStorageStats parse_stats{};
	DocumentStorage()
		: nodes(std::pmr::new_delete_resource())
		, string_arena(std::pmr::new_delete_resource())
		, array_children(std::pmr::new_delete_resource())
		, object_members(std::pmr::new_delete_resource()) {}
	explicit DocumentStorage(
		std::pmr::memory_resource *r)
		: nodes(r)
		, string_arena(r)
		, array_children(r)
		, object_members(r)
		, hash_mr_(r) {}
	DocumentStorage(
		std::pmr::memory_resource *storage_resource,
		std::pmr::memory_resource *hash_resource)
		: nodes(storage_resource)
		, string_arena(storage_resource)
		, array_children(storage_resource)
		, object_members(storage_resource)
		, hash_mr_(hash_resource) {}
	DocumentStorage(DocumentStorage const &) = delete;
	DocumentStorage &operator =(DocumentStorage const &) = delete;
	DocumentStorage(DocumentStorage &&) noexcept = default;
	DocumentStorage &operator =(DocumentStorage &&) noexcept = default;
	~DocumentStorage() noexcept;
	void reset() noexcept;
	[[nodiscard]] std::string_view str_at(std::uint32_t off, std::uint32_t len) const noexcept;
	[[nodiscard]] std::string_view bytes_at(std::uint32_t off, std::uint32_t len, std::uint8_t flags) const noexcept;
	[[nodiscard]] std::string_view member_name(MemberEntry const &m) const noexcept;
	[[nodiscard]] JsonParseStorageStats storage_stats() const noexcept;
};
// ---------------------------------------------------------------------------
// Phase 0 — slow-path f64 classifier (v14 AAA–EEE, v15 QQQ)
// ---------------------------------------------------------------------------

// v15 TTT: lexemes longer than this are conservatively classified as
// overflow_infinite → number_out_of_range. v7 would have returned 0.0 for
// pathological underflow tokens like "0." + 4000+ zeros + "1". DoS hardening
// against megabyte-long number tokens.
constexpr std::size_t kSlowFloatLexemeCopyLimit = 4096;
constexpr std::size_t kMaxNumberLexemeLen = 1024;
constexpr std::size_t kDefaultMaxDepth = 128;
constexpr std::size_t kDefaultMaxInput = 128ULL * 1024 * 1024;
constexpr std::size_t kDefaultMaxString = 64ULL * 1024 * 1024;
namespace detail {

struct CLocaleHolder {
	void *loc;
	bool ok;
};
[[nodiscard]] inline CLocaleHolder const &c_locale_holder() noexcept {
	// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
	static CLocaleHolder const h = [] {
		void *l = conflux_json_new_c_locale();
		return CLocaleHolder{l, l != nullptr};
	}();
	// Intentional: process-lifetime singleton, never freelocale'd.
	// This is the only permitted hidden process-lifetime state in conflux.json;
	// see docs/json-design.md.
	return h;
}
struct ClassifiedDouble {
	enum class Kind : std::uint8_t {
		underflow_finite,
		overflow_infinite,
	} kind;
	double value;
};
[[nodiscard]] inline std::expected<ClassifiedDouble, JsonError> classify_range_error_slow(
	char const *first,
	char const *last) noexcept {
	auto const n = static_cast<std::size_t>(last - first);
	if (n > kSlowFloatLexemeCopyLimit) {
		return ClassifiedDouble{ClassifiedDouble::Kind::overflow_infinite, 0.0};
	}
	double dv{};
	auto const [p, ec] = std::from_chars(first, last, dv, std::chars_format::general);
	if (ec == std::errc{} && p == last) {
		if (std::isfinite(dv)) {
			return ClassifiedDouble{ClassifiedDouble::Kind::underflow_finite, dv};
		}
		return ClassifiedDouble{ClassifiedDouble::Kind::overflow_infinite, 0.0};
	}
	if (ec == std::errc::result_out_of_range) {
		// libc++ sets dv=inf for overflow; libstdc++ sets dv=0 for both cases.
		// When std::from_chars is informative (std::isinf), use it directly.
		if (std::isinf(dv)) {
			return ClassifiedDouble{ClassifiedDouble::Kind::overflow_infinite, 0.0};
		}

		auto const &lh = c_locale_holder();
		if (!lh.ok) {
			return std::unexpected(
				JsonError{
					.stage = JsonStage::parse,
					.code = JsonIssueCode::resource_exhausted,
					.message = "newlocale(C) failed at startup; strtod_l unavailable"});
		}
		std::array<char, 128> stack_buf{};
		std::unique_ptr<char[]> heap_buf;
		char *cp = nullptr;
		if (n + 1 <= stack_buf.size()) {
			cp = stack_buf.data();
		} else {
			heap_buf = std::unique_ptr<char[]>{new (std::nothrow) char[n + 1]};
			if (!heap_buf) {
				return std::unexpected(
					JsonError{
						.stage = JsonStage::parse,
						.code = JsonIssueCode::resource_exhausted,
						.message = "OOM in classify_range_error_slow"});
			}
			cp = heap_buf.get();
		}
		std::copy_n(first, n, cp);
		// NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
		cp[n] = '\0';
		char *end = nullptr; // NOLINT(misc-const-correctness)
		// NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
		double const v = conflux_json_strtod_c_locale(cp, &end, lh.loc);
		// NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
		if (end != cp + n) {
			return std::unexpected(
				JsonError{
					.stage = JsonStage::parse,
					.code = JsonIssueCode::invalid_number,
					.message = "strtod_l rejected deferred lexeme"});
		}
		if (std::isinf(v)) {
			return ClassifiedDouble{ClassifiedDouble::Kind::overflow_infinite, 0.0};
		}
		return ClassifiedDouble{ClassifiedDouble::Kind::underflow_finite, v};
	}
	return std::unexpected(
		JsonError{
			.stage = JsonStage::parse,
			.code = JsonIssueCode::invalid_number,
			.message = std::format("std::from_chars rejected deferred lexeme: {}", std::string_view{first, last})});
}
// Pre-parsed number factory: takes a syntactically valid JSON number lexeme
// (caller validates) plus its arena offset/length, runs the two-stage parse
// (std::int64_t → std::uint64_t → f64 with std::from_chars fallback for range-error f64), and returns
// the appropriate Node.
[[nodiscard]] inline std::expected<Node, JsonError> build_number_node_from_lexeme(
	std::uint32_t off,
	std::uint32_t len,
	std::uint8_t storage_flags,
	std::string_view lex,
	// Integer-vs-float form, when the caller's lexeme scan already determined
	// it; nullopt re-derives it here. Avoids a redundant pass over the lexeme.
	std::optional<bool> int_form_hint = std::nullopt) noexcept {
	bool const int_form =
		int_form_hint.has_value() ? *int_form_hint : (lex.find_first_of(".eE") == std::string_view::npos);
	bool const neg = !lex.empty() && lex.front() == '-';
	auto const *b = lex.data();
	// NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
	auto const *e = lex.data() + lex.size();

	if (int_form) {
		std::int64_t iv{};
		if (auto [p, ec] = std::from_chars(b, e, iv); ec == std::errc{} && p == e) {
			return make_number_int(off, len, storage_flags, iv);
		}
		if (!neg) {
			std::uint64_t uv{};
			if (auto [p2, ec2] = std::from_chars(b, e, uv); ec2 == std::errc{} && p2 == e) {
				return make_number_uint(off, len, storage_flags, uv);
			}
		}
	}

	double dv{};
	auto const [p, ec] = std::from_chars(b, e, dv, std::chars_format::general);
	if (ec == std::errc{} && p == e) {
		if (std::isfinite(dv)) {
			return make_number_f64(off, len, storage_flags, dv, int_form);
		}
		return make_number_overflow(off, len, storage_flags, int_form);
	}
	if (ec == std::errc::result_out_of_range) {
		if (static_cast<std::size_t>(e - b) > kSlowFloatLexemeCopyLimit) {
			return make_number_overflow(off, len, storage_flags, int_form);
		}
		return make_number_deferred(off, len, storage_flags);
	}
	return std::unexpected(
		JsonError{
			.stage = JsonStage::parse,
			.code = JsonIssueCode::invalid_number,
			.message = std::format("number rejected by std::from_chars: {}", lex)});
}

} // namespace detail

// ---------------------------------------------------------------------------
// JsonNumberForm / JsonNumberView
// ---------------------------------------------------------------------------

// NOLINTNEXTLINE(performance-enum-size)
enum class JsonNumberForm {
	integer,
	non_integer,
};
class JsonNumberView {
	std::string_view lexeme_;
	std::uint64_t raw_payload_; // bit-cast<i64/u64/double> selected by flags_
	std::uint8_t flags_; // kLexIntForm | kValKindInt|Uint|F64

	friend class NodeRef;
	friend class JsonReader;
	bool friend is_value_equal(NodeRef, NodeRef);
	JsonNumberView(
		std::string_view lex,
		std::uint8_t flags,
		std::uint64_t raw) noexcept
		: lexeme_{lex}
		, raw_payload_{raw}
		, flags_{flags} {}

public:
	[[nodiscard]] std::string_view lexeme() const noexcept { return lexeme_; }
	[[nodiscard]] JsonNumberForm form() const noexcept {
		return (flags_ & kLexIntForm) != 0 ? JsonNumberForm::integer : JsonNumberForm::non_integer;
	}
	[[nodiscard]] std::expected<std::int64_t, JsonError> to_i64() const;
	[[nodiscard]] std::expected<std::uint64_t, JsonError> to_u64() const;
	[[nodiscard]] std::expected<double, JsonError> to_f64() const;
	template<class T>
		requires((std::integral<T> && !std::same_as<T, bool>) || std::floating_point<T>)
	[[nodiscard]] std::expected<T, JsonError> get_as() const {
		if constexpr (std::floating_point<T>) {
			return to_f64().transform([](double v) noexcept { return static_cast<T>(v); });
		} else if constexpr (std::is_signed_v<T>) {
			auto v = to_i64();
			if (!v) {
				return std::unexpected(std::move(v).error());
			}
			if constexpr (sizeof(T) < sizeof(std::int64_t)) {
				if (*v < static_cast<std::int64_t>(std::numeric_limits<T>::min())
					|| *v > static_cast<std::int64_t>(std::numeric_limits<T>::max())) {
					return std::unexpected(
						JsonError{
							.stage = JsonStage::lookup,
							.code = JsonIssueCode::number_out_of_range,
							.message = std::format("value {} out of range for target type", lexeme_)});
				}
			}
			return static_cast<T>(*v);
		} else {
			auto v = to_u64();
			if (!v) {
				return std::unexpected(std::move(v).error());
			}
			if constexpr (sizeof(T) < sizeof(std::uint64_t)) {
				if (*v > static_cast<std::uint64_t>(std::numeric_limits<T>::max())) {
					return std::unexpected(
						JsonError{
							.stage = JsonStage::lookup,
							.code = JsonIssueCode::number_out_of_range,
							.message = std::format("value {} out of range for target type", lexeme_)});
				}
			}
			return static_cast<T>(*v);
		}
	}
};

[[nodiscard]] bool validate_number_lexeme(std::string_view lex) noexcept;
// Forward declarations for parser helpers used by JsonStringToken/JsonReader.
std::size_t utf8_seq_len(unsigned char lead) noexcept;
bool is_cont(unsigned char c) noexcept;
namespace detail::simd {

[[nodiscard]] std::size_t scan_str_until_special(char const *p, std::size_t n) noexcept;

} // namespace detail::simd
// ---------------------------------------------------------------------------
// decode_str_body helper (used by JsonStringToken)
// ---------------------------------------------------------------------------

} // namespace conflux::json

namespace conflux::json {

[[nodiscard]] std::expected<void, JsonError>
check_input_limits(std::size_t input_size, JsonParseOptions const &opts) noexcept;

}

namespace conflux::json::detail {

inline constexpr std::size_t kRecursiveDepthCeiling = 256;

[[nodiscard]] inline bool is_utf8_continuation(
	unsigned char lead,
	unsigned char byte,
	std::size_t index) noexcept {
	if (!is_cont(byte)) {
		return false;
	}
	if (index != 1) {
		return true;
	}
	return (lead != 0xE0U || byte >= 0xA0U)
		&& (lead != 0xEDU || byte < 0xA0U)
		&& (lead != 0xF0U || byte >= 0x90U)
		&& (lead != 0xF4U || byte < 0x90U);
}

enum class Utf16SurrogateError : std::uint8_t {
	none,
	unpaired_high,
	invalid_low,
	lone_low,
};

struct Utf16SurrogateResult {
	std::uint32_t code_point{};
	Utf16SurrogateError error{Utf16SurrogateError::none};

	[[nodiscard]] constexpr explicit operator bool() const noexcept { return error == Utf16SurrogateError::none; }
};

[[nodiscard]] constexpr bool is_high_surrogate(
	std::uint32_t code_unit) noexcept {
	constexpr std::uint32_t kHighBegin = 0xD800U;
	constexpr std::uint32_t kHighEnd = 0xDBFFU;
	return code_unit >= kHighBegin && code_unit <= kHighEnd;
}

[[nodiscard]] constexpr Utf16SurrogateResult resolve_utf16_surrogate(
	std::uint32_t first,
	std::optional<std::uint32_t> second = std::nullopt) noexcept {
	constexpr std::uint32_t kHighBegin = 0xD800U;
	constexpr std::uint32_t kLowBegin = 0xDC00U;
	constexpr std::uint32_t kLowEnd = 0xDFFFU;
	constexpr std::uint32_t kSupplementaryBegin = 0x10000U;
	constexpr unsigned int kSurrogateShift = 10U;

	if (first >= kLowBegin && first <= kLowEnd) {
		return {.error = Utf16SurrogateError::lone_low};
	}
	if (!is_high_surrogate(first)) {
		return {.code_point = first};
	}
	if (!second) {
		return {.error = Utf16SurrogateError::unpaired_high};
	}
	if (*second < kLowBegin || *second > kLowEnd) {
		return {.error = Utf16SurrogateError::invalid_low};
	}
	return {.code_point = kSupplementaryBegin + ((first - kHighBegin) << kSurrogateShift) + (*second - kLowBegin)};
}

[[nodiscard]] constexpr std::string_view utf16_surrogate_error_message(
	Utf16SurrogateError error) noexcept {
	switch (error) {
	case Utf16SurrogateError::unpaired_high: return "unpaired high surrogate";
	case Utf16SurrogateError::invalid_low  : return "invalid low surrogate";
	case Utf16SurrogateError::lone_low     : return "lone low surrogate";
	case Utf16SurrogateError::none         : return {};
	}
	std::unreachable();
}

[[nodiscard]] constexpr std::optional<std::uint32_t> hex4_from_sv(
	std::string_view text,
	std::size_t pos) noexcept {
	constexpr std::size_t kHexDigits = 4;
	if (pos > text.size() || text.size() - pos < kHexDigits) {
		return std::nullopt;
	}

	std::uint32_t out = 0;
	for (std::size_t i = 0; i < kHexDigits; ++i) {
		char const c = text[pos + i];
		std::uint32_t digit = 0;
		constexpr std::uint32_t kAlphaDigitBegin = 10;
		if (c >= '0' && c <= '9') {
			digit = static_cast<std::uint32_t>(c - '0');
		} else if (c >= 'a' && c <= 'f') {
			digit = static_cast<std::uint32_t>(c - 'a') + kAlphaDigitBegin;
		} else if (c >= 'A' && c <= 'F') {
			digit = static_cast<std::uint32_t>(c - 'A') + kAlphaDigitBegin;
		} else {
			return std::nullopt;
		}
		out = (out << 4U) | digit;
	}
	return out;
}

inline void append_utf8_to_sv(
	std::uint32_t cp,
	auto &&writer) {
	// NOLINTBEGIN(readability-magic-numbers)
	char buf[4];
	std::size_t len = 0;
	if (cp < 0x80U) {
		buf[0] = static_cast<char>(cp);
		len = 1;
	} else if (cp < 0x800U) {
		buf[0] = static_cast<char>(0xC0U | (cp >> 6U));
		buf[1] = static_cast<char>(0x80U | (cp & 0x3FU));
		len = 2;
	} else if (cp < 0x10000U) {
		buf[0] = static_cast<char>(0xE0U | (cp >> 12U));
		buf[1] = static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU));
		buf[2] = static_cast<char>(0x80U | (cp & 0x3FU));
		len = 3;
	} else {
		buf[0] = static_cast<char>(0xF0U | (cp >> 18U));
		buf[1] = static_cast<char>(0x80U | ((cp >> 12U) & 0x3FU));
		buf[2] = static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU));
		buf[3] = static_cast<char>(0x80U | (cp & 0x3FU));
		len = 4;
	}
	// NOLINTEND(readability-magic-numbers)
	writer(std::string_view{buf, len});
}
template<class Writer>
[[nodiscard]] std::expected<std::size_t, JsonError> decode_str_body(
	std::string_view body,
	Writer &&writer,
	LimitOption max_sz)
	noexcept(
		false) {
	std::size_t total = 0;
	std::size_t i = 0;
	while (i < body.size()) {
		auto const c = static_cast<unsigned char>(body[i]);
		if (c != '\\') {
			std::size_t const run_start = i;
			while (i < body.size() && static_cast<unsigned char>(body[i]) != '\\') {
				++i;
			}
			std::string_view chunk = body.substr(run_start, i - run_start);
			writer(chunk);
			total += chunk.size();
			if (max_sz.exceeds(total, kDefaultMaxString)) {
				return std::unexpected(
					JsonError{
						.stage = JsonStage::decode,
						.code = JsonIssueCode::string_too_large,
						.message = "decoded string exceeds max_string_size"});
			}
			continue;
		}
		++i; // skip '\\'
		if (i >= body.size()) {
			return std::unexpected(
				JsonError{.stage = JsonStage::decode, .code = JsonIssueCode::syntax_error, .message = "EOF in escape"});
		}
		char esc_char[1]{};
		bool simple = true;
		switch (body[i]) {
		case '"' : esc_char[0] = '"'; break;
		case '\'': esc_char[0] = '\''; break;
		case '\\': esc_char[0] = '\\'; break;
		case '/' : esc_char[0] = '/'; break;
		case 'b' : esc_char[0] = '\b'; break;
		case 'f' : esc_char[0] = '\f'; break;
		case 'n' : esc_char[0] = '\n'; break;
		case 'r' : esc_char[0] = '\r'; break;
		case 't' : esc_char[0] = '\t'; break;
		case 'u':
			{
				simple = false;
				++i;
				if (i > body.size() || body.size() - i < 4) {
					return std::unexpected(
						JsonError{
							.stage = JsonStage::decode,
							.code = JsonIssueCode::invalid_unicode_escape,
							.message = "invalid \\uXXXX"});
				}
				auto cp_opt = hex4_from_sv(body, i);
				if (!cp_opt) {
					return std::unexpected(
						JsonError{
							.stage = JsonStage::decode,
							.code = JsonIssueCode::invalid_unicode_escape,
							.message = "invalid hex digit in \\uXXXX"});
				}
				std::uint32_t cp = *cp_opt;
				i += 4;
				std::optional<std::uint32_t> low;
				if (is_high_surrogate(cp)) {
					if (i > body.size() || body.size() - i < 6 || body[i] != '\\' || body[i + 1] != 'u') {
						return std::unexpected(
							JsonError{
								.stage = JsonStage::decode,
								.code = JsonIssueCode::invalid_unicode_escape,
								.message =
									std::string{utf16_surrogate_error_message(Utf16SurrogateError::unpaired_high)}});
					}
					i += 2;
					auto lo_opt = hex4_from_sv(body, i);
					if (!lo_opt) {
						return std::unexpected(
							JsonError{
								.stage = JsonStage::decode,
								.code = JsonIssueCode::invalid_unicode_escape,
								.message = "invalid hex digit in \\uXXXX"});
					}
					low = *lo_opt;
					i += 4;
				}
				auto const resolved = resolve_utf16_surrogate(cp, low);
				if (!resolved) {
					return std::unexpected(
						JsonError{
							.stage = JsonStage::decode,
							.code = JsonIssueCode::invalid_unicode_escape,
							.message = std::string{utf16_surrogate_error_message(resolved.error)}});
				}
				cp = resolved.code_point;
				append_utf8_to_sv(cp, [&](std::string_view chunk) {
					writer(chunk);
					total += chunk.size();
				});
				if (max_sz.exceeds(total, kDefaultMaxString)) {
					return std::unexpected(
						JsonError{
							.stage = JsonStage::decode,
							.code = JsonIssueCode::string_too_large,
							.message = "decoded string exceeds max_string_size"});
				}
				break;
			}
		default:
			return std::unexpected(
				JsonError{
					.stage = JsonStage::decode,
					.code = JsonIssueCode::syntax_error,
					.message = "invalid escape"});
		}
		if (simple) {
			++i;
			writer(std::string_view{esc_char, 1});
			total += 1;
			if (max_sz.exceeds(total, kDefaultMaxString)) {
				return std::unexpected(
					JsonError{
						.stage = JsonStage::decode,
						.code = JsonIssueCode::string_too_large,
						.message = "decoded string exceeds max_string_size"});
			}
		}
	}
	return total;
}

} // namespace conflux::json::detail
// ---------------------------------------------------------------------------
// JsonStringToken
// ---------------------------------------------------------------------------

export namespace conflux::json {

class JsonStringToken {
	std::string_view raw_lexeme_{};
	bool has_escapes_{false};
	bool unquoted_{false};
	LimitOption max_string_size_{};

	friend class JsonReader;
	JsonStringToken(
		std::string_view raw_lex,
		bool has_esc,
		LimitOption max_sz) noexcept
		: raw_lexeme_{raw_lex}
		, has_escapes_{has_esc}
		, max_string_size_{max_sz} {}

public:
	JsonStringToken() = default;
	[[nodiscard]] std::string_view raw_lexeme() const noexcept { return raw_lexeme_; }
	[[nodiscard]] bool has_escapes() const noexcept { return has_escapes_; }
	[[nodiscard]] std::optional<std::string_view> unescaped_borrow() const noexcept {
		if (has_escapes_) {
			return std::nullopt;
		}
		if (unquoted_) {
			return raw_lexeme_;
		}
		if (raw_lexeme_.size() < 2) {
			return std::string_view{};
		}
		return raw_lexeme_.substr(1, raw_lexeme_.size() - 2);
	}
	[[nodiscard]] std::size_t max_decoded_size() const noexcept {
		if (unquoted_) {
			return raw_lexeme_.size();
		}
		return raw_lexeme_.size() >= 2 ? raw_lexeme_.size() - 2 : 0;
	}
	[[nodiscard]] std::expected<void, JsonError> append_decoded_to(std::string &out) const;
	[[nodiscard]] std::expected<std::string_view, JsonError> decode_into(std::span<char> buf) const;
};
// ---------------------------------------------------------------------------
// JsonReader
// ---------------------------------------------------------------------------

class JsonReader {
public:
	enum class Event : std::uint8_t {
		begin_object,
		end_object,
		begin_array,
		end_array,
		key,
		string_value,
		number_value,
		bool_value,
		null_value,
	};

private:
	friend class JsonStreamReader;
	struct StateFrame {
		enum class Kind : std::uint8_t {
			object,
			array,
		} kind;
		bool first{true};
		bool awaiting_value{false};
	};
	class StateStack {
		static constexpr std::size_t kInlineCapacity = 32;
		std::array<StateFrame, kInlineCapacity> inline_{};
		std::vector<StateFrame> overflow_{};
		std::size_t size_{};

	public:
		[[nodiscard]] bool empty() const noexcept { return size_ == 0; }
		[[nodiscard]] std::size_t size() const noexcept { return size_; }
		[[nodiscard]] StateFrame &back() noexcept {
			return size_ <= kInlineCapacity ? inline_[size_ - 1U] : overflow_[size_ - kInlineCapacity - 1U];
		}
		[[nodiscard]] StateFrame const &back() const noexcept {
			return size_ <= kInlineCapacity ? inline_[size_ - 1U] : overflow_[size_ - kInlineCapacity - 1U];
		}
		void push_back(
			StateFrame frame) {
			if (size_ < kInlineCapacity) {
				inline_[size_++] = frame;
				return;
			}
			overflow_.push_back(frame);
			++size_;
		}
		void pop_back() noexcept {
			if (size_ == 0) {
				return;
			}
			if (size_ > kInlineCapacity) {
				overflow_.pop_back();
			}
			--size_;
		}
		void clear() noexcept {
			size_ = 0;
			overflow_.clear();
		}
	};
	struct Checkpoint {
		std::size_t pos{};
		std::size_t line{1};
		std::size_t col{1};
		StateStack stack{};
		JsonStringToken key_token{};
		JsonStringToken str_token{};
		JsonNumberView num_val{std::string_view{}, 0, 0};
		bool bool_val{false};
		bool has_error{false};
		JsonError last_error{};
		std::size_t value_start{};
	};
	std::string_view input_;
	JsonParseOptions opts_;
	bool input_complete_{true};
	std::size_t pos_{0};
	std::size_t line_{1};
	std::size_t col_{1};
	StateStack stack_;
	JsonStringToken key_token_{};
	JsonStringToken str_token_{};
	JsonNumberView num_val_{std::string_view{}, 0, 0};
	bool bool_val_{false};
	bool has_error_{false};
	JsonError last_error_{};
	std::size_t value_start_{0};

	void set_error(JsonError e) noexcept;
	[[nodiscard]] JsonError mk_err(JsonIssueCode code, std::string msg) const;
	template<ParseMode Mode>
	void skip_ws_impl();
	void skip_ws();
	template<ParseMode Mode>
	[[nodiscard]] std::expected<std::size_t, JsonError> skip_ws_checked_impl();
	[[nodiscard]] std::expected<std::size_t, JsonError> skip_ws_checked();
	template<ParseMode Mode>
	[[nodiscard]] std::expected<std::size_t, JsonError> skip_ws_checked_fast_impl();
	[[nodiscard]] std::expected<std::size_t, JsonError> skip_ws_checked_fast();
	void adv(std::size_t n = 1) noexcept;
	template<char Quote>
	[[nodiscard]] std::expected<void, JsonError>
	parse_quoted_str_into_token(LimitOption max_sz, JsonStringToken &tok_out);
	[[nodiscard]] std::expected<void, JsonError> parse_str_into_token(LimitOption max_sz, JsonStringToken &tok_out);
	[[nodiscard]] std::expected<void, JsonError> parse_str_sq_into_token(LimitOption max_sz, JsonStringToken &tok_out);
	template<ParseMode Mode>
	[[nodiscard]] std::expected<void, JsonError> parse_object_key_token_impl();
	template<ParseMode Mode>
	[[nodiscard]] std::expected<void, JsonError> finish_object_key_parse_impl(StateFrame &top);
	[[nodiscard]] static bool is_digit_ascii(
		char c) noexcept {
		return c >= '0' && c <= '9';
	}
	struct ShortStringBodyScan {
		std::size_t count{};
		bool closed{};
		bool special{};
	};
	[[nodiscard]] static ShortStringBodyScan scan_short_string_body(
		std::string_view input,
		std::size_t pos) noexcept {
		constexpr std::size_t kInlineLimit = 32U;
		std::size_t const available = pos <= input.size() ? input.size() - pos : 0U;
		std::size_t const limit = std::min(available, kInlineLimit);
		for (std::size_t i = 0; i < limit; ++i) {
			auto const c = static_cast<unsigned char>(input[pos + i]);
			if (c == static_cast<unsigned char>('"')) {
				return ShortStringBodyScan{.count = i, .closed = true};
			}
			if (c == static_cast<unsigned char>('\\') || c < 0x20U || c >= 0x80U) {
				return ShortStringBodyScan{.count = i, .special = true};
			}
		}
		return ShortStringBodyScan{.count = limit};
	}
	[[nodiscard]] static std::size_t scan_digits_ascii_fast(
		char const *p,
		std::size_t n) noexcept {
		std::size_t i = 0;
		if constexpr (std::endian::native == std::endian::little) {
			constexpr std::uint64_t kLow = UINT64_C(0x3030303030303030);
			constexpr std::uint64_t kHigh = UINT64_C(0x3939393939393939);
			constexpr std::uint64_t kMsb = UINT64_C(0x8080808080808080);
			while (i + sizeof(std::uint64_t) <= n) {
				std::uint64_t word{};
				std::memcpy(&word, p + i, sizeof(word));
				std::uint64_t const below = (word - kLow) & ~word & kMsb;
				std::uint64_t const above = ((word + (UINT64_C(0x7f7f7f7f7f7f7f7f) - kHigh)) | word) & kMsb;
				std::uint64_t const bad = below | above;
				if (bad != 0U) {
					return i + static_cast<std::size_t>(__builtin_ctzll(bad) >> 3U);
				}
				i += sizeof(std::uint64_t);
			}
		}
		while (i < n && is_digit_ascii(p[i])) {
			++i;
		}
		return i;
	}
	[[nodiscard]] std::expected<std::string_view, JsonError> parse_number_lexeme_direct() {
		std::size_t const start = pos_;
		std::size_t p = pos_;
		auto commit = [&] {
			col_ += p - pos_;
			pos_ = p;
		};

		if (p < input_.size() && input_[p] == '-') {
			++p;
		}
		if (p >= input_.size() || !is_digit_ascii(input_[p])) [[unlikely]] {
			commit();
			return std::unexpected(mk_err(JsonIssueCode::syntax_error, "digit required after sign"));
		}
		bool const starts_zero = input_[p] == '0';
		++p;
		if (starts_zero && p < input_.size() && is_digit_ascii(input_[p])) [[unlikely]] {
			commit();
			return std::unexpected(mk_err(JsonIssueCode::syntax_error, "leading zeros forbidden"));
		}
		p += scan_digits_ascii_fast(input_.data() + p, input_.size() - p);
		if (p < input_.size() && input_[p] == '.') {
			++p;
			if (p >= input_.size() || !is_digit_ascii(input_[p])) [[unlikely]] {
				commit();
				return std::unexpected(mk_err(JsonIssueCode::syntax_error, "digit required after '.'"));
			}
			p += scan_digits_ascii_fast(input_.data() + p, input_.size() - p);
		}
		if (p < input_.size() && (input_[p] == 'e' || input_[p] == 'E')) {
			++p;
			if (p < input_.size() && (input_[p] == '+' || input_[p] == '-')) {
				++p;
			}
			if (p >= input_.size() || !is_digit_ascii(input_[p])) [[unlikely]] {
				commit();
				return std::unexpected(mk_err(JsonIssueCode::syntax_error, "digit required in exponent"));
			}
			p += scan_digits_ascii_fast(input_.data() + p, input_.size() - p);
		}
		if (p - start > kMaxNumberLexemeLen) [[unlikely]] {
			commit();
			return std::unexpected(mk_err(JsonIssueCode::invalid_number, "number lexeme exceeds maximum length"));
		}
		commit();
		return input_.substr(start, pos_ - start);
	}
	[[nodiscard]] std::expected<void, JsonError> parse_number_into_val();
	template<ParseMode Mode>
	[[nodiscard]] std::expected<void, JsonError> prepare_object_value_impl() {
		if (has_error_) [[unlikely]] {
			return std::unexpected(last_error_);
		}
		if (stack_.empty()) [[unlikely]] {
			return std::unexpected(mk_err(JsonIssueCode::wrong_kind, "reader is not positioned at an object value"));
		}
		auto &top = stack_.back();
		if (top.kind != StateFrame::Kind::object || !top.awaiting_value) [[unlikely]] {
			return std::unexpected(mk_err(JsonIssueCode::wrong_kind, "reader is not positioned at an object value"));
		}
		top.awaiting_value = false;
		if (auto ok = skip_ws_checked_fast_impl<Mode>(); !ok) [[unlikely]] {
			return std::unexpected(std::move(ok).error());
		}
		value_start_ = pos_;
		return {};
	}
	[[nodiscard]] std::expected<void, JsonError> prepare_object_value() {
		if (opts_.mode == ParseMode::strict) {
			return prepare_object_value_impl<ParseMode::strict>();
		}
		return prepare_object_value_impl<ParseMode::json5>();
	}
	[[nodiscard]] std::expected<void, JsonError> skip_json5_identifier_key();
	template<ParseMode Mode>
	[[nodiscard]] std::expected<void, JsonError> skip_value_raw_impl(std::size_t raw_depth);
	[[nodiscard]] std::expected<void, JsonError> skip_value_raw(std::size_t raw_depth);
	template<ParseMode Mode>
	[[nodiscard]] std::expected<void, JsonError> skip_array_body_raw_impl(std::size_t raw_depth);
	[[nodiscard]] std::expected<void, JsonError> skip_array_body_raw(std::size_t raw_depth);
	template<ParseMode Mode>
	[[nodiscard]] std::expected<void, JsonError> skip_object_body_raw_impl(std::size_t raw_depth);
	[[nodiscard]] std::expected<void, JsonError> skip_object_body_raw(std::size_t raw_depth);
	template<ParseMode Mode>
	[[nodiscard]] std::expected<std::size_t, JsonError> count_array_elements_raw_impl();
	[[nodiscard]] std::expected<std::size_t, JsonError> count_array_elements_raw();
	template<ParseMode Mode>
	[[nodiscard]] std::expected<std::size_t, JsonError> count_object_members_raw_impl();
	[[nodiscard]] std::expected<std::size_t, JsonError> count_object_members_raw();
	[[nodiscard]] static std::size_t initial_array_reserve_hint(std::size_t element_size) noexcept;
	[[nodiscard]] std::expected<void, JsonError> push_frame(StateFrame frame);
	template<ParseMode Mode>
	[[nodiscard]] std::expected<Event, JsonError> parse_value_event_impl();
	[[nodiscard]] std::expected<Event, JsonError> parse_value_event();
	template<ParseMode Mode>
	[[nodiscard]] std::expected<Event, JsonError> next_object_value_event_impl();
	[[nodiscard]] Checkpoint checkpoint() const;
	void restore(Checkpoint checkpoint);
	void replace_input(std::string_view input) noexcept;

public:
	explicit JsonReader(std::string_view input, JsonParseOptions const &opts = {});
	explicit JsonReader(std::span<std::byte const> input, JsonParseOptions const &opts = {});
	template<ParseMode Mode>
	[[nodiscard]] std::expected<std::optional<Event>, JsonError> next_impl();
	[[nodiscard]] std::expected<std::optional<Event>, JsonError> next();
	[[nodiscard]] JsonStringToken key_token() const noexcept;
	[[nodiscard]] JsonStringToken string_token() const noexcept;
	[[nodiscard]] JsonNumberView number_val() const noexcept;
	[[nodiscard]] bool bool_val() const noexcept;
	[[nodiscard]] std::string_view input() const noexcept;
	[[nodiscard]] JsonParseOptions const &parse_options() const noexcept;
	[[nodiscard]] std::size_t depth() const noexcept;
	[[nodiscard]] bool has_error() const noexcept;
	[[nodiscard]] std::size_t pos() const noexcept;
	[[nodiscard]] std::size_t value_start_pos() const noexcept;
	struct ObjectKeyMatch {
		bool has_key{false};
		bool matched{false};
		std::string_view key{};
	};
	template<ParseMode Mode>
	[[nodiscard]] std::expected<std::optional<JsonStringToken>, JsonError> next_object_key_token_impl();
	[[nodiscard]] std::expected<std::optional<JsonStringToken>, JsonError> next_object_key_token();
	template<ParseMode Mode>
	[[nodiscard]] std::expected<std::optional<std::string_view>, JsonError>
	next_object_key_view_impl(JsonDecodeScratch &scratch);
	[[nodiscard]] std::expected<std::optional<std::string_view>, JsonError>
	next_object_key_view(JsonDecodeScratch &scratch);
	template<ParseMode Mode>
	[[nodiscard]] std::expected<ObjectKeyMatch, JsonError> next_object_key_match_impl(
		std::string_view expected_key,
		JsonDecodeScratch &scratch,
		bool expected_key_raw_json_safe = false);
	[[nodiscard]] std::expected<ObjectKeyMatch, JsonError> next_object_key_match(
		std::string_view expected_key,
		JsonDecodeScratch &scratch,
		bool expected_key_raw_json_safe = false);
	[[nodiscard]] std::expected<Event, JsonError> next_object_value_event();
	template<ParseMode Mode>
	[[nodiscard]] std::expected<bool, JsonError> try_next_object_null_value_impl();
	[[nodiscard]] std::expected<bool, JsonError> try_next_object_null_value();
	template<ParseMode Mode>
	[[nodiscard]] std::expected<void, JsonError> next_object_array_value_impl();
	[[nodiscard]] std::expected<void, JsonError> next_object_array_value();
	template<ParseMode Mode>
	[[nodiscard]] std::expected<void, JsonError> next_object_object_value_impl();
	[[nodiscard]] std::expected<void, JsonError> next_object_object_value();
	template<ParseMode Mode>
	[[nodiscard]] std::expected<void, JsonError> skip_next_object_value_impl();
	[[nodiscard]] std::expected<void, JsonError> skip_next_object_value();
	template<ParseMode Mode>
	[[nodiscard]] std::expected<JsonStringToken, JsonError> next_object_string_value_token_impl();
	[[nodiscard]] std::expected<JsonStringToken, JsonError> next_object_string_value_token();
	template<ParseMode Mode>
	[[nodiscard]] std::expected<std::string_view, JsonError>
	next_object_string_value_view_impl(JsonDecodeScratch &scratch);
	[[nodiscard]] std::expected<std::string_view, JsonError> next_object_string_value_view(JsonDecodeScratch &scratch);
	template<ParseMode Mode>
	[[nodiscard]] std::expected<void, JsonError> next_object_bool_value_impl(bool &out);
	[[nodiscard]] std::expected<void, JsonError> next_object_bool_value(bool &out);
	template<ParseMode Mode>
	[[nodiscard]] std::expected<std::size_t, JsonError> count_remaining_array_elements_impl();
	[[nodiscard]] std::expected<std::size_t, JsonError> count_remaining_array_elements();
	template<ParseMode Mode>
	[[nodiscard]] std::expected<std::size_t, JsonError> count_remaining_object_members_impl();
	[[nodiscard]] std::expected<std::size_t, JsonError> count_remaining_object_members();
	template<ParseMode Mode>
	[[nodiscard]] std::expected<void, JsonError> skip_remaining_value_impl(Event event);
	[[nodiscard]] std::expected<void, JsonError> skip_remaining_value(Event event);
	template<class T>
		requires(std::integral<T> && !std::same_as<T, bool>)
	[[nodiscard]] std::expected<T, JsonError> decode_integral_value() {
		using Unsigned = std::make_unsigned_t<T>;
		std::size_t const number_start = pos_;
		std::size_t const number_line = line_;
		std::size_t const number_col = col_;
		if (pos_ >= input_.size()) [[unlikely]] {
			return std::unexpected(mk_err(JsonIssueCode::unexpected_eof, "EOF in number"));
		}
		bool const neg = input_[pos_] == '-';
		if (neg) {
			if constexpr (std::unsigned_integral<T>) {
				JsonError err{
					.stage = JsonStage::decode,
					.code = JsonIssueCode::sign_mismatch,
					.source = JsonSourceLocation{.offset = number_start, .line = number_line, .column = number_col},
					.message = "negative JSON number cannot decode into unsigned integer",
				};
				return std::unexpected(std::move(err));
			}
			adv();
		}
		if (pos_ >= input_.size() || input_[pos_] < '0' || input_[pos_] > '9') [[unlikely]] {
			return std::unexpected(mk_err(JsonIssueCode::syntax_error, "digit required after sign"));
		}

		Unsigned limit{};
		if constexpr (std::signed_integral<T>) {
			using SignedLimit = std::numeric_limits<T>;
			limit = neg ? static_cast<Unsigned>(SignedLimit::max()) + Unsigned{1} :
						  static_cast<Unsigned>(SignedLimit::max());
		} else {
			limit = std::numeric_limits<T>::max();
		}

		Unsigned magnitude = 0;
		bool const starts_zero = input_[pos_] == '0';
		std::size_t digits = 0;
		while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9') {
			Unsigned const digit = static_cast<Unsigned>(input_[pos_] - '0');
			if (magnitude > (limit - digit) / Unsigned{10}) [[unlikely]] {
				JsonError err{
					.stage = JsonStage::decode,
					.code = JsonIssueCode::number_out_of_range,
					.source = JsonSourceLocation{.offset = number_start, .line = number_line, .column = number_col},
					.message = "integer value is out of range",
				};
				return std::unexpected(std::move(err));
			}
			magnitude = magnitude * Unsigned{10} + digit;
			++digits;
			adv();
		}
		if (starts_zero && digits > 1) [[unlikely]] {
			return std::unexpected(mk_err(JsonIssueCode::syntax_error, "leading zeros forbidden"));
		}
		if (pos_ < input_.size() && (input_[pos_] == '.' || input_[pos_] == 'e' || input_[pos_] == 'E')) [[unlikely]] {
			JsonError err{
				.stage = JsonStage::decode,
				.code = JsonIssueCode::invalid_number,
				.source = JsonSourceLocation{.offset = number_start, .line = number_line, .column = number_col},
				.message = "integer target cannot decode non-integer JSON number",
			};
			return std::unexpected(std::move(err));
		}

		if constexpr (std::signed_integral<T>) {
			if (neg) {
				if (magnitude == static_cast<Unsigned>(std::numeric_limits<T>::max()) + Unsigned{1}) {
					return std::numeric_limits<T>::min();
				}
				return static_cast<T>(-static_cast<T>(magnitude));
			}
		}
		return static_cast<T>(magnitude);
	}
	template<ParseMode Mode, class Vector, class DecodeOne>
	[[nodiscard]] std::expected<void, JsonError> decode_numeric_array_into(
		Vector &out,
		char const *expected,
		DecodeOne &&decode_one) {
		if (stack_.empty() || stack_.back().kind != StateFrame::Kind::array) [[unlikely]] {
			return std::unexpected(mk_err(JsonIssueCode::wrong_kind, "reader is not positioned inside an array"));
		}
		auto reserve_remaining = [&]() -> std::expected<void, JsonError> {
			if constexpr (requires(Vector &v, std::size_t n) { v.reserve(n); }) {
				auto checkpoint_state = checkpoint();
				auto count = count_array_elements_raw_impl<Mode>();
				if (!count) [[unlikely]] {
					auto err = std::move(count).error();
					restore(std::move(checkpoint_state));
					return std::unexpected(std::move(err));
				}
				restore(std::move(checkpoint_state));
				out.reserve(*count);
			}
			return {};
		};
		auto decode_current = [&]() -> std::expected<void, JsonError> {
			char const c = input_[pos_];
			if (c != '-' && (c < '0' || c > '9')) [[unlikely]] {
				JsonError err{
					.stage = JsonStage::decode,
					.code = JsonIssueCode::wrong_kind,
					.source = JsonSourceLocation{.offset = pos_, .line = line_, .column = col_},
					.message = expected,
				};
				return std::unexpected(std::move(err));
			}
			auto converted = decode_one();
			if (!converted) [[unlikely]] {
				auto e = std::move(converted).error();
				if (e.stage == JsonStage::parse) {
					set_error(e);
					return std::unexpected(last_error_);
				}
				return std::unexpected(std::move(e));
			}
			out.emplace_back(*converted);
			return {};
		};
		if constexpr (Mode == ParseMode::strict) {
			if (stack_.back().first) {
				auto skip_strict_ws = [&]() -> std::expected<void, JsonError> {
					if (pos_ < input_.size()) {
						char const ch = input_[pos_];
						if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
							skip_ws_impl<Mode>();
							if (has_error_) [[unlikely]] {
								return std::unexpected(last_error_);
							}
						}
					}
					return {};
				};
				if (auto ok = reserve_remaining(); !ok) [[unlikely]] {
					return std::unexpected(std::move(ok).error());
				}
				if (auto ok = skip_strict_ws(); !ok) [[unlikely]] {
					return std::unexpected(std::move(ok).error());
				}
				if (pos_ < input_.size() && input_[pos_] == ']') {
					adv();
					stack_.pop_back();
					return {};
				}
				stack_.back().first = false;
				while (true) {
					if (pos_ >= input_.size()) [[unlikely]] {
						auto e = mk_err(JsonIssueCode::unexpected_eof, "EOF in array");
						set_error(e);
						return std::unexpected(last_error_);
					}
					if (auto decoded = decode_current(); !decoded) [[unlikely]] {
						return std::unexpected(std::move(decoded).error());
					}
					if (auto ok = skip_strict_ws(); !ok) [[unlikely]] {
						return std::unexpected(std::move(ok).error());
					}
					if (pos_ >= input_.size()) [[unlikely]] {
						auto e = mk_err(JsonIssueCode::unexpected_eof, "EOF in array");
						set_error(e);
						return std::unexpected(last_error_);
					}
					char const sep = input_[pos_];
					if (sep == ',') {
						adv();
						if (auto ok = skip_strict_ws(); !ok) [[unlikely]] {
							return std::unexpected(std::move(ok).error());
						}
						continue;
					}
					if (sep == ']') {
						adv();
						stack_.pop_back();
						return {};
					}
					auto e = mk_err(JsonIssueCode::syntax_error, "expected ',' or ']'");
					set_error(e);
					return std::unexpected(last_error_);
				}
			}
		}
		if (auto ok = reserve_remaining(); !ok) [[unlikely]] {
			return std::unexpected(std::move(ok).error());
		}
		while (true) {
			if (auto ok = skip_ws_checked_fast_impl<Mode>(); !ok) [[unlikely]] {
				return std::unexpected(std::move(ok).error());
			}
			auto &top = stack_.back();
			if (pos_ < input_.size() && input_[pos_] == ']') {
				adv();
				stack_.pop_back();
				return {};
			}
			if (!top.first) {
				if (pos_ >= input_.size() || input_[pos_] != ',') [[unlikely]] {
					auto e = mk_err(JsonIssueCode::syntax_error, "expected ',' or ']'");
					set_error(e);
					return std::unexpected(last_error_);
				}
				adv();
				if (auto ok = skip_ws_checked_fast_impl<Mode>(); !ok) [[unlikely]] {
					return std::unexpected(std::move(ok).error());
				}
				if constexpr (Mode == ParseMode::json5) {
					if (pos_ < input_.size() && input_[pos_] == ']') {
						adv();
						stack_.pop_back();
						return {};
					}
				}
			}
			top.first = false;
			if (pos_ >= input_.size()) [[unlikely]] {
				auto e = mk_err(JsonIssueCode::unexpected_eof, "EOF in array");
				set_error(e);
				return std::unexpected(last_error_);
			}
			if (auto decoded = decode_current(); !decoded) [[unlikely]] {
				return std::unexpected(std::move(decoded).error());
			}
		}
	}
	template<ParseMode Mode, class Vector>
	[[nodiscard]] std::expected<void, JsonError> decode_floating_array_into(
		Vector &out) {
		using T = typename Vector::value_type;
		static_assert(std::floating_point<T>);
		return decode_numeric_array_into<Mode>(out, "expected number", [&]() { return decode_floating_value<T>(); });
	}
	template<class Vector>
	[[nodiscard]] std::expected<void, JsonError> decode_floating_array_into(
		Vector &out) {
		if (opts_.mode == ParseMode::strict) {
			return decode_floating_array_into<ParseMode::strict>(out);
		}
		return decode_floating_array_into<ParseMode::json5>(out);
	}
	template<ParseMode Mode, class Vector>
	[[nodiscard]] std::expected<void, JsonError> decode_integral_array_into(
		Vector &out) {
		using T = typename Vector::value_type;
		static_assert(std::integral<T> && !std::same_as<T, bool>);
		return decode_numeric_array_into<Mode>(out, "expected integer", [&]() { return decode_integral_value<T>(); });
	}
	template<class Vector>
	[[nodiscard]] std::expected<void, JsonError> decode_integral_array_into(
		Vector &out) {
		if (opts_.mode == ParseMode::strict) {
			return decode_integral_array_into<ParseMode::strict>(out);
		}
		return decode_integral_array_into<ParseMode::json5>(out);
	}
	template<ParseMode Mode, class Vector>
	[[nodiscard]] std::expected<void, JsonError> decode_string_array_into(
		Vector &out,
		JsonDecodeScratch &scratch) {
		using String = typename Vector::value_type;
		static_assert(requires(String &str, char const *p, std::size_t n) { str.assign(p, n); });
		if (stack_.empty() || stack_.back().kind != StateFrame::Kind::array) [[unlikely]] {
			return std::unexpected(mk_err(JsonIssueCode::wrong_kind, "reader is not positioned inside an array"));
		}
		if constexpr (requires(Vector &v, std::size_t n) { v.reserve(n); }) {
			auto count = count_remaining_array_elements_impl<Mode>();
			if (!count) [[unlikely]] {
				return std::unexpected(std::move(count).error());
			}
			out.reserve(*count);
		}
		auto token_view = [&](JsonStringToken const &token) -> std::expected<std::string_view, JsonError> {
			if (auto borrowed = token.unescaped_borrow()) {
				return *borrowed;
			}
			std::size_t const needed = token.max_decoded_size();
			if (needed <= scratch.string_inline.size()) {
				return token.decode_into(std::span<char>{scratch.string_inline.data(), scratch.string_inline.size()});
			}
			scratch.string_overflow.resize(needed);
			return token.decode_into(std::span<char>{scratch.string_overflow.data(), scratch.string_overflow.size()});
		};
		while (true) {
			if (auto ok = skip_ws_checked_fast_impl<Mode>(); !ok) [[unlikely]] {
				return std::unexpected(std::move(ok).error());
			}
			auto &top = stack_.back();
			if (pos_ < input_.size() && input_[pos_] == ']') {
				adv();
				stack_.pop_back();
				return {};
			}
			if (!top.first) {
				if (pos_ >= input_.size() || input_[pos_] != ',') [[unlikely]] {
					auto e = mk_err(JsonIssueCode::syntax_error, "expected ',' or ']'");
					set_error(e);
					return std::unexpected(last_error_);
				}
				adv();
				if (auto ok = skip_ws_checked_fast_impl<Mode>(); !ok) [[unlikely]] {
					return std::unexpected(std::move(ok).error());
				}
				if constexpr (Mode == ParseMode::json5) {
					if (pos_ < input_.size() && input_[pos_] == ']') {
						adv();
						stack_.pop_back();
						return {};
					}
				}
			}
			top.first = false;
			if (pos_ >= input_.size()) [[unlikely]] {
				auto e = mk_err(JsonIssueCode::unexpected_eof, "EOF in array");
				set_error(e);
				return std::unexpected(last_error_);
			}
			std::expected<std::string_view, JsonError> view;
			if (input_[pos_] == '"') {
				adv();
				std::size_t const body_start = pos_;
				std::size_t const body_col = col_;
				auto const short_scan = scan_short_string_body(input_, pos_);
				std::size_t skip = short_scan.count;
				if (!short_scan.closed && !short_scan.special) {
					skip +=
						detail::simd::scan_str_until_special(input_.data() + pos_ + skip, input_.size() - pos_ - skip);
				}
				pos_ += skip;
				col_ += skip;
				if (short_scan.closed || (pos_ < input_.size() && input_[pos_] == '"')) {
					std::string_view const body = input_.substr(body_start, skip);
					if (opts_.max_string_size.exceeds(body.size(), kDefaultMaxString)) [[unlikely]] {
						auto e = mk_err(JsonIssueCode::string_too_large, "string exceeds max_string_size");
						set_error(e);
						return std::unexpected(last_error_);
					}
					adv();
					view = body;
				} else {
					pos_ = body_start;
					col_ = body_col;
					if (auto parsed = parse_str_into_token(opts_.max_string_size, str_token_); !parsed) [[unlikely]] {
						set_error(parsed.error());
						return std::unexpected(last_error_);
					}
					view = token_view(str_token_);
				}
			} else {
				if constexpr (Mode == ParseMode::json5) {
					if (input_[pos_] == '\'') {
						adv();
						if (auto parsed = parse_str_sq_into_token(opts_.max_string_size, str_token_); !parsed)
							[[unlikely]] {
							set_error(parsed.error());
							return std::unexpected(last_error_);
						}
						view = token_view(str_token_);
					} else [[unlikely]] {
						JsonError err{
							.stage = JsonStage::decode,
							.code = JsonIssueCode::wrong_kind,
							.source = JsonSourceLocation{.offset = pos_, .line = line_, .column = col_},
							.message = "expected string",
						};
						return std::unexpected(std::move(err));
					}
				} else {
					JsonError err{
						.stage = JsonStage::decode,
						.code = JsonIssueCode::wrong_kind,
						.source = JsonSourceLocation{.offset = pos_, .line = line_, .column = col_},
						.message = "expected string",
					};
					return std::unexpected(std::move(err));
				}
			}
			if (!view) [[unlikely]] {
				return std::unexpected(std::move(view).error());
			}
			auto &slot = out.emplace_back();
			slot.assign(view->data(), view->size());
		}
	}
	template<class Vector>
	[[nodiscard]] std::expected<void, JsonError> decode_string_array_into(
		Vector &out,
		JsonDecodeScratch &scratch) {
		if (opts_.mode == ParseMode::strict) {
			return decode_string_array_into<ParseMode::strict>(out, scratch);
		}
		return decode_string_array_into<ParseMode::json5>(out, scratch);
	}
	template<class T>
	[[nodiscard]] std::expected<T, JsonError> decode_floating_value() {
		static_assert(std::floating_point<T>);
		std::size_t const number_start = pos_;
		auto lex_res = parse_number_lexeme_direct();
		if (!lex_res) [[unlikely]] {
			return std::unexpected(std::move(lex_res).error());
		}
		std::string_view const lex = *lex_res;
		char const *first = lex.data();
		char const *last = lex.data() + lex.size();
		T value{};
		auto const [ptr, ec] = std::from_chars(first, last, value, std::chars_format::general);
		if (ec == std::errc{} && ptr == last) {
			if (std::isfinite(value)) {
				return value;
			}
			JsonError err{
				.stage = JsonStage::decode,
				.code = JsonIssueCode::number_out_of_range,
				.source = JsonSourceLocation{.offset = number_start, .line = line_, .column = col_},
				.message = "floating-point value is not finite",
			};
			return std::unexpected(std::move(err));
		}
		if (ec == std::errc::result_out_of_range) {
			if (lex.size() > kSlowFloatLexemeCopyLimit) {
				JsonError err{
					.stage = JsonStage::decode,
					.code = JsonIssueCode::number_out_of_range,
					.source = JsonSourceLocation{.offset = number_start, .line = line_, .column = col_},
					.message = std::format("floating-point conversion overflows: {}", lex),
				};
				return std::unexpected(std::move(err));
			}
			auto classified = detail::classify_range_error_slow(first, last);
			if (!classified) {
				auto err = std::move(classified).error();
				err.stage = JsonStage::decode;
				return std::unexpected(std::move(err));
			}
			if (classified->kind == detail::ClassifiedDouble::Kind::underflow_finite) {
				T const narrowed = static_cast<T>(classified->value);
				if (std::isfinite(narrowed)) {
					return narrowed;
				}
			}
			JsonError err{
				.stage = JsonStage::decode,
				.code = JsonIssueCode::number_out_of_range,
				.source = JsonSourceLocation{.offset = number_start, .line = line_, .column = col_},
				.message = std::format("floating-point conversion overflows: {}", lex),
			};
			return std::unexpected(std::move(err));
		}
		JsonError err{
			.stage = JsonStage::decode,
			.code = JsonIssueCode::invalid_number,
			.source = JsonSourceLocation{.offset = number_start, .line = line_, .column = col_},
			.message = std::format("floating-point number rejected by std::from_chars: {}", lex),
		};
		return std::unexpected(std::move(err));
	}
	template<ParseMode Mode, class Array>
	[[nodiscard]] std::expected<void, JsonError> decode_fixed_numeric_array_body_into(
		Array &out,
		bool pop_stack_on_close) {
		using RawArray = std::remove_cvref_t<Array>;
		using T = typename RawArray::value_type;
		constexpr std::size_t N = std::tuple_size_v<RawArray>;
		static_assert((std::integral<T> && !std::same_as<T, bool>) || std::floating_point<T>);

		auto close_array = [&]() -> std::expected<void, JsonError> {
			if (auto ok = skip_ws_checked_fast_impl<Mode>(); !ok) [[unlikely]] {
				return std::unexpected(std::move(ok).error());
			}
			if (pos_ >= input_.size()) [[unlikely]] {
				auto e = mk_err(JsonIssueCode::unexpected_eof, "EOF in array");
				set_error(e);
				return std::unexpected(last_error_);
			}
			if (input_[pos_] == ']') {
				adv();
				if (pop_stack_on_close) {
					stack_.pop_back();
				}
				return {};
			}
			if constexpr (Mode == ParseMode::json5) {
				if (input_[pos_] == ',') {
					adv();
					if (auto ok = skip_ws_checked_fast_impl<Mode>(); !ok) [[unlikely]] {
						return std::unexpected(std::move(ok).error());
					}
					if (pos_ < input_.size() && input_[pos_] == ']') {
						adv();
						if (pop_stack_on_close) {
							stack_.pop_back();
						}
						return {};
					}
				}
			}
			JsonError err{
				.stage = JsonStage::decode,
				.code = JsonIssueCode::invalid_value,
				.source = JsonSourceLocation{.offset = pos_, .line = line_, .column = col_},
				.message = std::format("expected array of length {}", N),
			};
			return std::unexpected(std::move(err));
		};

		if constexpr (N == 0) {
			return close_array();
		}

		for (std::size_t i = 0; i < N; ++i) {
			if (auto ok = skip_ws_checked_fast_impl<Mode>(); !ok) [[unlikely]] {
				return std::unexpected(std::move(ok).error());
			}
			if (pos_ >= input_.size()) [[unlikely]] {
				auto e = mk_err(JsonIssueCode::unexpected_eof, "EOF in array");
				set_error(e);
				return std::unexpected(last_error_);
			}
			if (input_[pos_] == ']') [[unlikely]] {
				JsonError err{
					.stage = JsonStage::decode,
					.code = JsonIssueCode::invalid_value,
					.source = JsonSourceLocation{.offset = pos_, .line = line_, .column = col_},
					.message = std::format("expected array of length {}", N),
				};
				return std::unexpected(std::move(err));
			}
			char const c = input_[pos_];
			if (c != '-' && (c < '0' || c > '9')) [[unlikely]] {
				JsonError err{
					.stage = JsonStage::decode,
					.code = JsonIssueCode::wrong_kind,
					.source = JsonSourceLocation{.offset = pos_, .line = line_, .column = col_},
					.message = "expected number",
				};
				return std::unexpected(std::move(err));
			}

			if constexpr (std::floating_point<T>) {
				auto value = decode_floating_value<T>();
				if (!value) [[unlikely]] {
					auto err = std::move(value).error();
					if (err.stage == JsonStage::parse) {
						set_error(err);
						return std::unexpected(last_error_);
					}
					return std::unexpected(std::move(err));
				}
				out[i] = *value;
			} else {
				auto value = decode_integral_value<T>();
				if (!value) [[unlikely]] {
					auto err = std::move(value).error();
					if (err.stage == JsonStage::parse) {
						set_error(err);
						return std::unexpected(last_error_);
					}
					return std::unexpected(std::move(err));
				}
				out[i] = *value;
			}

			if (i + 1U < N) {
				if (auto ok = skip_ws_checked_fast_impl<Mode>(); !ok) [[unlikely]] {
					return std::unexpected(std::move(ok).error());
				}
				if (pos_ >= input_.size() || input_[pos_] != ',') [[unlikely]] {
					auto e = mk_err(JsonIssueCode::syntax_error, "expected ',' or ']'");
					set_error(e);
					return std::unexpected(last_error_);
				}
				adv();
			}
		}
		return close_array();
	}

	template<ParseMode Mode, class Array>
	[[nodiscard]] std::expected<void, JsonError> decode_fixed_numeric_array_value_into(
		Array &out) {
		if (auto ok = skip_ws_checked_fast_impl<Mode>(); !ok) [[unlikely]] {
			return std::unexpected(std::move(ok).error());
		}
		if (opts_.max_depth.exceeds(stack_.size() + 1U, kDefaultMaxDepth)) [[unlikely]] {
			auto e = mk_err(JsonIssueCode::nesting_too_deep, "nesting depth limit exceeded");
			set_error(e);
			return std::unexpected(last_error_);
		}
		if (pos_ >= input_.size() || input_[pos_] != '[') [[unlikely]] {
			JsonError err{
				.stage = JsonStage::decode,
				.code = JsonIssueCode::wrong_kind,
				.source = JsonSourceLocation{.offset = pos_, .line = line_, .column = col_},
				.message = "expected array",
			};
			return std::unexpected(std::move(err));
		}
		adv();
		return decode_fixed_numeric_array_body_into<Mode>(out, false);
	}

	template<ParseMode Mode, class Array>
	[[nodiscard]] std::expected<void, JsonError> decode_fixed_numeric_array_into(
		Array &out) {
		if (stack_.empty() || stack_.back().kind != StateFrame::Kind::array) [[unlikely]] {
			return std::unexpected(mk_err(JsonIssueCode::wrong_kind, "reader is not positioned inside an array"));
		}
		return decode_fixed_numeric_array_body_into<Mode>(out, true);
	}

	template<class Vector>
	[[nodiscard]] std::expected<void, JsonError> decode_fixed_numeric_array_into(
		Vector &out) {
		if (opts_.mode == ParseMode::strict) {
			return decode_fixed_numeric_array_into<ParseMode::strict>(out);
		}
		return decode_fixed_numeric_array_into<ParseMode::json5>(out);
	}

	template<ParseMode Mode, class Vector>
	[[nodiscard]] std::expected<void, JsonError> decode_fixed_numeric_array_vector_into(
		Vector &out) {
		using Array = typename Vector::value_type;
		if (stack_.empty() || stack_.back().kind != StateFrame::Kind::array) [[unlikely]] {
			return std::unexpected(mk_err(JsonIssueCode::wrong_kind, "reader is not positioned inside an array"));
		}
		while (true) {
			if (auto ok = skip_ws_checked_fast_impl<Mode>(); !ok) [[unlikely]] {
				return std::unexpected(std::move(ok).error());
			}
			auto &top = stack_.back();
			if (pos_ < input_.size() && input_[pos_] == ']') {
				adv();
				stack_.pop_back();
				return {};
			}
			if (!top.first) {
				if (pos_ >= input_.size() || input_[pos_] != ',') [[unlikely]] {
					auto e = mk_err(JsonIssueCode::syntax_error, "expected ',' or ']'");
					set_error(e);
					return std::unexpected(last_error_);
				}
				adv();
				if (auto ok = skip_ws_checked_fast_impl<Mode>(); !ok) [[unlikely]] {
					return std::unexpected(std::move(ok).error());
				}
				if constexpr (Mode == ParseMode::json5) {
					if (pos_ < input_.size() && input_[pos_] == ']') {
						adv();
						stack_.pop_back();
						return {};
					}
				}
			}
			top.first = false;
			Array value{};
			if (auto decoded = decode_fixed_numeric_array_value_into<Mode>(value); !decoded) [[unlikely]] {
				return std::unexpected(std::move(decoded).error());
			}
			if constexpr (requires(Vector &v, std::size_t n) {
							  v.reserve(n);
							  v.capacity();
						  }) {
				if (out.capacity() == 0) {
					out.reserve(4);
				}
			}
			out.emplace_back(std::move(value));
		}
	}
	template<class Vector>
	[[nodiscard]] std::expected<void, JsonError> decode_fixed_numeric_array_vector_into(
		Vector &out) {
		if (opts_.mode == ParseMode::strict) {
			return decode_fixed_numeric_array_vector_into<ParseMode::strict>(out);
		}
		return decode_fixed_numeric_array_vector_into<ParseMode::json5>(out);
	}

	template<ParseMode Mode, class T>
		requires((std::integral<T> && !std::same_as<T, bool>) || std::floating_point<T>)
	[[nodiscard]] std::expected<void, JsonError> next_object_number_value_impl(
		T &out) {
		if (auto ready = prepare_object_value_impl<Mode>(); !ready) [[unlikely]] {
			return std::unexpected(std::move(ready).error());
		}
		if (pos_ >= input_.size()) [[unlikely]] {
			auto e = mk_err(JsonIssueCode::unexpected_eof, "EOF in object value");
			set_error(e);
			return std::unexpected(last_error_);
		}
		char const c = input_[pos_];
		if (c != '-' && (c < '0' || c > '9')) [[unlikely]] {
			JsonError err{
				.stage = JsonStage::decode,
				.code = JsonIssueCode::wrong_kind,
				.source = JsonSourceLocation{.offset = pos_, .line = line_, .column = col_},
				.message = "expected number",
			};
			return std::unexpected(std::move(err));
		}
		if constexpr (std::floating_point<T>) {
			auto value = decode_floating_value<T>();
			if (!value) [[unlikely]] {
				auto err = std::move(value).error();
				if (err.stage == JsonStage::parse) {
					set_error(err);
					return std::unexpected(last_error_);
				}
				return std::unexpected(std::move(err));
			}
			out = *value;
			return {};
		} else {
			auto value = decode_integral_value<T>();
			if (!value) [[unlikely]] {
				auto err = std::move(value).error();
				if (err.stage == JsonStage::parse) {
					set_error(err);
					return std::unexpected(last_error_);
				}
				return std::unexpected(std::move(err));
			}
			out = *value;
			return {};
		}
	}
	template<class T>
		requires((std::integral<T> && !std::same_as<T, bool>) || std::floating_point<T>)
	[[nodiscard]] std::expected<void, JsonError> next_object_number_value(
		T &out) {
		if (opts_.mode == ParseMode::strict) {
			return next_object_number_value_impl<ParseMode::strict>(out);
		}
		return next_object_number_value_impl<ParseMode::json5>(out);
	}
	void reset() noexcept;
	[[nodiscard]] std::expected<JsonByteRange, JsonError> skip_next_value();
};
class JsonStreamReader {
public:
	using Event = JsonReader::Event;

private:
	std::string buf_{};
	JsonParseOptions opts_{};
	JsonReader reader_{std::string_view{}};
	bool closed_{false};
	bool has_error_{false};
	JsonError last_error_{};

	void refresh_reader_input() noexcept;
	void set_error(JsonError e) noexcept;
	[[nodiscard]] std::size_t configured_cap() const noexcept;
	[[nodiscard]] JsonError make_stream_error(JsonIssueCode code, std::string message) const;
	[[nodiscard]] bool tail_is_prefix_of_literal(std::size_t start) const noexcept;
	[[nodiscard]] bool trailing_utf8_prefix_needs_more() const noexcept;
	[[nodiscard]] bool recoverable_need_more(std::size_t checkpoint_pos, JsonError const &error) const noexcept;
	[[nodiscard]] bool event_needs_more_before_emit(Event event) const noexcept;

public:
	explicit JsonStreamReader(JsonParseOptions const &opts = {});
	[[nodiscard]] std::expected<void, JsonError> feed(std::string_view chunk);
	[[nodiscard]] std::expected<void, JsonError> feed(std::span<std::byte const> chunk);
	[[nodiscard]] std::expected<void, JsonError> close();
	[[nodiscard]] std::expected<std::optional<Event>, JsonError> next();
	[[nodiscard]] JsonStringToken key_token() const noexcept;
	[[nodiscard]] JsonStringToken string_token() const noexcept;
	[[nodiscard]] JsonNumberView number_val() const noexcept;
	[[nodiscard]] bool bool_val() const noexcept;
	[[nodiscard]] std::string_view input() const noexcept;
	[[nodiscard]] std::size_t depth() const noexcept;
	[[nodiscard]] bool has_error() const noexcept;
	[[nodiscard]] bool closed() const noexcept;
	[[nodiscard]] std::size_t pos() const noexcept;
	[[nodiscard]] std::size_t value_start_pos() const noexcept;
	[[nodiscard]] std::size_t buffered_bytes() const noexcept;
	void reset() noexcept;
};
// ---------------------------------------------------------------------------
// Dump options
// ---------------------------------------------------------------------------

struct JsonDumpOptions {
	bool pretty{false};
	unsigned indent{2};
	bool sort_object_keys{false};
	bool ascii_only{false};
	char indent_char{' '};
	std::optional<std::size_t> truncate_depth{};
};
// ---------------------------------------------------------------------------
// NodeRef
// ---------------------------------------------------------------------------

class NodeRef {
	DocumentStorage const *storage_{};
	std::size_t idx_{};

	friend class Document;
	friend class ArenaDocument;
	friend class ObjectView;
	friend class ArrayView;
	friend class ObjectMemberRange;
	friend class ArrayElementRange;
	bool friend is_same_node(NodeRef, NodeRef) noexcept;
	bool friend is_value_equal(NodeRef, NodeRef);
	bool friend is_value_equal_exact(NodeRef, NodeRef);
	friend struct NodeIdentityHash;
	template<bool Exact>
	[[nodiscard]] static bool value_equal(NodeRef a, NodeRef b);
	NodeRef(
		DocumentStorage const *s,
		std::size_t i) noexcept
		: storage_{s}
		, idx_{i} {}
	[[nodiscard]] Node const &rec() const noexcept {
		assert(storage_ && "NodeRef used in default-constructed state");
		// NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-A-index)
		return storage_->nodes[idx_];
	}

public:
	NodeRef() = default;
	NodeRef(NodeRef const &) = default;
	NodeRef(NodeRef &&) noexcept = default;
	NodeRef &operator =(NodeRef const &) = default;
	NodeRef &operator =(NodeRef &&) noexcept = default;
	[[nodiscard]] bool is_valid() const noexcept { return storage_ != nullptr; }
	[[nodiscard]] JsonKind kind() const noexcept;
	[[nodiscard]] bool is_null() const noexcept { return rec().kind == NodeKind::null_; }
	[[nodiscard]] std::expected<ObjectView, JsonError> as_object() const;
	[[nodiscard]] std::expected<ArrayView, JsonError> as_array() const;
	[[nodiscard]] std::expected<bool, JsonError> as_bool() const;
	[[nodiscard]] std::expected<std::string_view, JsonError> as_string() const;
	[[nodiscard]] std::expected<JsonNumberView, JsonError> as_number() const;
	[[nodiscard]] std::expected<std::int64_t, JsonError> as_i64() const;
	[[nodiscard]] std::expected<std::uint64_t, JsonError> as_u64() const;
	[[nodiscard]] std::expected<double, JsonError> as_double() const;
	template<class T>
	[[nodiscard]] std::expected<T, JsonError> as(JsonDecodeOptions const &opts = {}) const;
	[[nodiscard]] std::expected<NodeRef, JsonError> at(JsonPath const &path) const;
	[[nodiscard]] std::expected<NodeRef, JsonError> at_pointer(std::string_view pointer) const;
	[[nodiscard]] std::expected<std::string, JsonError> dump(JsonDumpOptions const &opts = {}) const;
};
// ---------------------------------------------------------------------------
// ObjectMember (after NodeRef — NodeRef used by value)
// ---------------------------------------------------------------------------

struct ObjectMember {
	std::string_view name;
	NodeRef value;
};
// ---------------------------------------------------------------------------
// Phase 6 helpers — std::hash table build + lookup
// ---------------------------------------------------------------------------

namespace detail {

[[nodiscard]] inline std::uint32_t hash_name(
	std::string_view name,
	std::uint64_t seed) noexcept {
#if defined(CONFLUX_JSON_HASH_PROVIDER_XXHASH)
	return static_cast<std::uint32_t>(XXH3_64bits_withSeed(name.data(), name.size(), seed));
#else
	std::uint64_t h = UINT64_C(1469598103934665603) ^ seed;
	for (char c: name) {
		auto const byte = static_cast<unsigned char>(c);
		h ^= static_cast<std::uint64_t>(byte);
		h *= UINT64_C(1099511628211);
	}
	h ^= h >> 33U;
	h *= UINT64_C(0xff51afd7ed558ccd);
	h ^= h >> 33U;
	return static_cast<std::uint32_t>(h);
#endif
}
// Smallest power-of-two >= 2*count, capped at kMaxHashTableCapacity and by
// the full ObjHashTable byte budget (slots plus pointer cache).
// Returns 0 on overflow so the caller can fall back to linear scan.
[[nodiscard]] inline std::uint32_t clamped_capacity(
	std::uint32_t count) noexcept {
	constexpr std::uint32_t kSlotMax = static_cast<std::uint32_t>(kMaxHashIndexBytes / sizeof(ObjHashSlot));
	constexpr std::uint32_t kEffectiveMax = kMaxHashTableCapacity < kSlotMax ? kMaxHashTableCapacity : kSlotMax;
	std::uint32_t const target = count <= kEffectiveMax / 2U ? count * 2U : kEffectiveMax;
	std::uint32_t cap = 1;
	while (cap < target && cap < kEffectiveMax) {
		cap <<= 1;
	}
	if (cap < count) {
		return 0; // Object too large to index — fall back to linear scan.
	}
	while (cap > count && ObjHashTable::allocation_bytes(cap, count) > kMaxHashIndexBytes) {
		cap >>= 1U;
	}
	if (ObjHashTable::allocation_bytes(cap, count) > kMaxHashIndexBytes) {
		return 0;
	}
	return cap;
}
// Linear scan: returns val_node index or std::nullopt.
[[nodiscard]] inline std::optional<std::size_t> lookup_linear(
	DocumentStorage const *storage,
	std::size_t mem_start,
	std::size_t mem_count,
	std::string_view name) noexcept {
	auto const name_len = static_cast<std::uint32_t>(name.size());
	for (std::size_t i = 0; i < mem_count; ++i) {
		auto const &m = storage->object_members[mem_start + i]; // NOLINT(cppcoreguidelines-pro-bounds-constant-A-index)
		// Reject on the cheap stored length before resolving the name bytes.
		if (m.name_len == name_len && storage->member_name(m) == name) {
			return m.val_node;
		}
	}
	return std::nullopt;
}
// Probe std::hash table; fall back to linear if probe chain exceeds kProbeChainMax.
[[nodiscard]] inline std::optional<std::size_t> lookup_in(
	ObjHashTable const &ht,
	DocumentStorage const *storage,
	std::size_t mem_start,
	std::size_t mem_count,
	std::string_view name) noexcept {
	auto const h = hash_name(name, ht.hash_seed);
	std::uint32_t const mask = ht.capacity - 1;
	std::uint32_t slot = h & mask;
	auto const *slots = ht.slots_data();
	auto const *const *ptr_cache = ht.ptr_cache_data();
	for (std::uint32_t probe = 0; probe < kProbeChainMax; ++probe) {
		auto const &s = slots[slot]; // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
		if (s.member_index == kEmptySlot) {
			return std::nullopt;
		}
		if (s.name_hash == h) {
			auto const &m = storage->object_members
								[mem_start + s.member_index]; // NOLINT(cppcoreguidelines-pro-bounds-constant-A-index)
			// Item C: ptr_cache holds pre-resolved data pointer; no dispatch per probe
			// NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
			if (std::string_view{ptr_cache[s.member_index], m.name_len} == name) {
				return m.val_node;
			}
		}
		slot = (slot + 1) & mask;
	}
	return lookup_linear(storage, mem_start, mem_count, name);
}
// Returns true on success, false on probe-chain overflow (RRR).
[[nodiscard]] inline bool build_table(
	ObjHashTable &ht,
	DocumentStorage const *storage,
	std::size_t mem_start,
	std::size_t mem_count) noexcept {
	std::uint32_t const mask = ht.capacity - 1;
	auto *slots = ht.slots_data();
	auto **ptr_cache = ht.ptr_cache_data();
	for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(mem_count); ++i) {
		auto const &m = storage->object_members[mem_start + i]; // NOLINT(cppcoreguidelines-pro-bounds-constant-A-index)
		auto const sv = storage->member_name(m);
		// NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
		ptr_cache[i] = sv.data(); // Item C: cache pointer in ptr_cache (arena stable post-parse)
		auto const h = hash_name(sv, ht.hash_seed);
		std::uint32_t slot = h & mask;
		bool inserted = false;
		for (std::uint32_t probe = 0; probe < kProbeChainMax; ++probe) {
			auto &s = slots[slot]; // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
			if (s.member_index == kEmptySlot) {
				s = ObjHashSlot{i, h};
				inserted = true;
				break;
			}
			slot = (slot + 1) & mask;
		}
		if (!inserted) {
			return false;
		}
	}
	return true;
}

} // namespace detail
// ---------------------------------------------------------------------------
// ObjectView / ArrayView
// ---------------------------------------------------------------------------

class ObjectView {
	DocumentStorage const *storage_{};
	std::size_t mem_start_{};
	std::size_t mem_count_{};
	std::size_t node_idx_{};

	friend class NodeRef;
	friend class Document;
	friend std::expected<void, JsonError> warm_member_index_impl(DocumentStorage *, NodeRef);
	bool friend is_value_equal(NodeRef, NodeRef);
	bool friend is_value_equal_exact(NodeRef, NodeRef);
	ObjectView(
		DocumentStorage const *s,
		std::size_t start,
		std::size_t count,
		std::size_t node_idx) noexcept
		: storage_{s}
		, mem_start_{start}
		, mem_count_{count}
		, node_idx_{node_idx} {}

public:
	[[nodiscard]] std::size_t size() const noexcept { return mem_count_; }
	[[nodiscard]] std::optional<NodeRef> find_member(std::string_view name) const noexcept;
	[[nodiscard]] std::expected<NodeRef, JsonError> member(std::string_view name) const;
	template<class T>
	[[nodiscard]] std::expected<T, JsonError> required(std::string_view name, JsonDecodeOptions const &opts = {}) const;
	template<class T>
	[[nodiscard]] std::expected<std::optional<T>, JsonError>
	optional(std::string_view name, JsonDecodeOptions const &opts = {}) const;
	[[nodiscard]] ObjectMemberRange members() const noexcept;
};
class ArrayView {
	DocumentStorage const *storage_{};
	std::size_t child_start_{};
	std::size_t child_count_{};

	friend class NodeRef;
	bool friend is_value_equal(NodeRef, NodeRef);
	bool friend is_value_equal_exact(NodeRef, NodeRef);
	ArrayView(
		DocumentStorage const *s,
		std::size_t start,
		std::size_t count) noexcept
		: storage_{s}
		, child_start_{start}
		, child_count_{count} {}

public:
	[[nodiscard]] std::size_t size() const noexcept { return child_count_; }
	[[nodiscard]] std::expected<NodeRef, JsonError> element(std::size_t index) const;
	[[nodiscard]] ArrayElementRange elements() const noexcept;
};
// ---------------------------------------------------------------------------
// Iteration ranges
// ---------------------------------------------------------------------------

class ObjectMemberRange {
	DocumentStorage const *storage_{};
	std::size_t start_{};
	std::size_t count_{};

	friend class ObjectView;
	ObjectMemberRange(
		DocumentStorage const *s,
		std::size_t start,
		std::size_t count) noexcept
		: storage_{s}
		, start_{start}
		, count_{count} {}

public:
	struct Sentinel {};
	class Iterator {
		DocumentStorage const *storage_{};
		std::size_t start_{};
		std::size_t idx_{};
		std::size_t count_{};
		friend class ObjectMemberRange;
		Iterator(
			DocumentStorage const *s,
			std::size_t st,
			std::size_t cnt,
			std::size_t i) noexcept
			: storage_{s}
			, start_{st}
			, idx_{i}
			, count_{cnt} {}

	public:
		using difference_type = std::ptrdiff_t;
		using value_type = ObjectMember;
		using iterator_concept = std::forward_iterator_tag;
		using iterator_category = std::forward_iterator_tag;
		Iterator() = default;
		[[nodiscard]] ObjectMember operator *() const;
		Iterator &operator ++() noexcept;
		Iterator operator ++(int) noexcept;
		[[nodiscard]] bool operator ==(Sentinel) const noexcept;
		[[nodiscard]] bool operator ==(Iterator const &o) const noexcept;
	};
	[[nodiscard]] std::size_t size() const noexcept { return count_; }
	[[nodiscard]] Iterator begin() const noexcept;
	[[nodiscard]] Sentinel end() const noexcept;
};
class ArrayElementRange {
	DocumentStorage const *storage_{};
	std::size_t start_{};
	std::size_t count_{};

	friend class ArrayView;
	ArrayElementRange(
		DocumentStorage const *s,
		std::size_t start,
		std::size_t count) noexcept
		: storage_{s}
		, start_{start}
		, count_{count} {}

public:
	struct Sentinel {};
	class Iterator {
		DocumentStorage const *storage_{};
		std::size_t start_{};
		std::size_t idx_{};
		std::size_t count_{};
		friend class ArrayElementRange;
		Iterator(
			DocumentStorage const *s,
			std::size_t st,
			std::size_t cnt,
			std::size_t i) noexcept
			: storage_{s}
			, start_{st}
			, idx_{i}
			, count_{cnt} {}

	public:
		using difference_type = std::ptrdiff_t;
		using value_type = NodeRef;
		using iterator_concept = std::forward_iterator_tag;
		using iterator_category = std::forward_iterator_tag;
		Iterator() = default;
		[[nodiscard]] NodeRef operator *() const;
		Iterator &operator ++() noexcept;
		Iterator operator ++(int) noexcept;
		[[nodiscard]] bool operator ==(Sentinel) const noexcept;
		[[nodiscard]] bool operator ==(Iterator const &o) const noexcept;
	};
	[[nodiscard]] std::size_t size() const noexcept { return count_; }
	[[nodiscard]] Iterator begin() const noexcept;
	[[nodiscard]] Sentinel end() const noexcept;
};

} // namespace conflux::json

template<>
inline constexpr bool std::ranges::enable_borrowed_range<conflux::json::ObjectMemberRange> = true;
template<>
inline constexpr bool std::ranges::enable_borrowed_range<conflux::json::ArrayElementRange> = true;

export namespace conflux::json {

static_assert(std::ranges::sized_range<ObjectMemberRange>);
static_assert(std::ranges::sized_range<ArrayElementRange>);
static_assert(std::ranges::borrowed_range<ObjectMemberRange>);
static_assert(std::ranges::borrowed_range<ArrayElementRange>);
// ---------------------------------------------------------------------------
// Comparison free functions + identity helpers
// ---------------------------------------------------------------------------

bool is_same_node(NodeRef a, NodeRef b) noexcept;
// NOLINTNEXTLINE(misc-no-recursion)
bool is_value_equal(NodeRef a, NodeRef b);
// NOLINTNEXTLINE(misc-no-recursion)
bool is_value_equal_exact(NodeRef a, NodeRef b);
struct NodeIdentityHash {
	std::size_t operator ()(NodeRef n) const noexcept;
};
struct NodeIdentityEqual {
	bool operator ()(NodeRef a, NodeRef b) const noexcept;
};
// ---------------------------------------------------------------------------
// Document
// ---------------------------------------------------------------------------

struct WarmIndexOptions {
	std::size_t max_objects{SIZE_MAX};
	std::size_t max_extra_bytes{SIZE_MAX};
};
[[nodiscard]] std::expected<void, JsonError> warm_member_index_impl(DocumentStorage *storage, NodeRef node);
class Document {
	std::unique_ptr<DocumentStorage> storage_;

	friend class ValueBuilder;
	Document friend make_document(std::unique_ptr<DocumentStorage>) noexcept;
	explicit Document(
		std::unique_ptr<DocumentStorage> s) noexcept
		: storage_{std::move(s)} {}

public:
	Document() = default;
	Document(Document &&) noexcept = default;
	Document &operator =(Document &&) noexcept = default;
	Document(Document const &) = delete;
	Document &operator =(Document const &) = delete;
	[[nodiscard]] NodeRef root() const noexcept {
		assert(storage_ && "Document::root() called on empty Document");
		return NodeRef{storage_.get(), storage_->root_node};
	}
	template<class T>
	[[nodiscard]] std::expected<T, JsonError> get(std::string_view pointer, JsonDecodeOptions const &opts = {}) const;
	[[nodiscard]] std::expected<std::string, JsonError> dump(JsonDumpOptions const &opts = {}) const;
	// Pre-build std::hash index for the given object node (idempotent, std::thread-safe).
	[[nodiscard]] std::expected<void, JsonError> warm_member_index(NodeRef node) const;
	// Pre-build std::hash indices for every object node in the document.
	[[nodiscard]] std::expected<void, JsonError> warm_member_indices(WarmIndexOptions const &opts = {}) const;
	[[nodiscard]] JsonParseStorageStats parse_storage_stats() const noexcept {
		assert(storage_ && "Document::parse_storage_stats() called on empty Document");
		return storage_->storage_stats();
	}
};
// Module-private factory: parse and builder use this to construct Documents.
Document make_document(std::unique_ptr<DocumentStorage> s) noexcept;
// ─── Phase 5.2 — JsonArena / ArenaDocument ──────────────────────────────────

struct JsonArenaOptions {
	std::size_t initial_slab{64 * 1024};
	std::pmr::memory_resource *hash_index_resource{nullptr};
};
class ArenaDocument {
	DocumentStorage const *storage_{};
	std::uint32_t generation_{};
	std::uint32_t const *arena_gen_{};

	friend class JsonArena;
	ArenaDocument(
		DocumentStorage const *s,
		std::uint32_t gen,
		std::uint32_t const *ag) noexcept
		: storage_{s}
		, generation_{gen}
		, arena_gen_{ag} {}
	[[nodiscard]] bool live_() const noexcept {
		return storage_ != nullptr && arena_gen_ != nullptr && *arena_gen_ == generation_;
	}
	void check_live() const noexcept {
		if (!live_()) {
			std::terminate();
		}
	}

public:
	ArenaDocument() = default;
	[[nodiscard]] bool is_live() const noexcept { return live_(); }
	[[nodiscard]] NodeRef root() const noexcept {
		check_live();
		return NodeRef{storage_, storage_->root_node};
	}
	[[nodiscard]] std::expected<void, JsonError> warm_member_index(NodeRef node) const;
	[[nodiscard]] std::expected<std::string, JsonError> dump(JsonDumpOptions const &opts = {}) const;
	[[nodiscard]] JsonParseStorageStats parse_storage_stats() const noexcept {
		check_live();
		return storage_->storage_stats();
	}
};
class JsonArena {
	std::size_t initial_slab_;
	std::pmr::monotonic_buffer_resource mbr_;
	std::pmr::unsynchronized_pool_resource hash_index_pool_;
	std::pmr::memory_resource *hash_index_resource_;
	std::unique_ptr<DocumentStorage> storage_;
	std::uint32_t generation_{0};
	[[nodiscard]] bool uses_internal_hash_index_pool() const noexcept {
		return hash_index_resource_ == &hash_index_pool_;
	}
	void reset_storage_for_reuse() noexcept;

public:
	explicit JsonArena(
		JsonArenaOptions const &opts = {})
		: initial_slab_{opts.initial_slab}
		, mbr_{opts.initial_slab}
		, hash_index_pool_{std::pmr::new_delete_resource()}
		, hash_index_resource_{(opts.hash_index_resource != nullptr) ? opts.hash_index_resource : &hash_index_pool_}
		, storage_{std::make_unique<DocumentStorage>(&mbr_, hash_index_resource_)} {}
	JsonArena(JsonArena const &) = delete;
	JsonArena &operator =(JsonArena const &) = delete;
	JsonArena(JsonArena &&) = delete;
	JsonArena &operator =(JsonArena &&) = delete;

	[[nodiscard]] std::expected<ArenaDocument, JsonError>
	parse_into(std::string_view input, JsonParseOptions const &opts = {});

	[[nodiscard]] std::expected<ArenaDocument, JsonError>
	parse_borrowed_into(std::string_view input, JsonParseOptions const &opts = {});
	template<typename T>
		requires(std::same_as<std::remove_cvref_t<T>, std::string> && !std::is_lvalue_reference_v<T>)
	[[nodiscard]] std::expected<ArenaDocument, JsonError>
	parse_borrowed_into(T &&, JsonParseOptions const & = {}) = delete;

	[[nodiscard]] std::expected<ArenaDocument, JsonError>
	parse_moved_into(std::string input, JsonParseOptions const &opts = {});

	void reset() noexcept;
	[[nodiscard]] std::size_t slab_capacity() const noexcept { return initial_slab_; }
	[[nodiscard]] std::size_t slab_used() const noexcept {
		if (!storage_) {
			return 0;
		}
		auto const stats = storage_->storage_stats();
		return stats.nodes_size * sizeof(Node)
			 + stats.array_children_size * sizeof(std::uint32_t)
			 + stats.object_members_size * sizeof(MemberEntry)
			 + stats.string_arena_size;
	}
};
// ---------------------------------------------------------------------------
// Field accessor helpers (Phase 1.1)
// ---------------------------------------------------------------------------

[[nodiscard]] std::expected<std::string, JsonError> require_string(ObjectView const &obj, std::string_view name);
[[nodiscard]] std::expected<std::int64_t, JsonError> require_int(ObjectView const &obj, std::string_view name);
[[nodiscard]] std::expected<std::uint64_t, JsonError> require_uint(ObjectView const &obj, std::string_view name);
[[nodiscard]] std::expected<double, JsonError> require_double(ObjectView const &obj, std::string_view name);
[[nodiscard]] std::expected<bool, JsonError> require_bool(ObjectView const &obj, std::string_view name);
[[nodiscard]] std::expected<std::optional<std::string>, JsonError>
optional_string(ObjectView const &obj, std::string_view name);
[[nodiscard]] std::expected<std::optional<std::int64_t>, JsonError>
optional_int(ObjectView const &obj, std::string_view name);
[[nodiscard]] std::expected<std::optional<std::uint64_t>, JsonError>
optional_uint(ObjectView const &obj, std::string_view name);
[[nodiscard]] std::expected<std::optional<double>, JsonError>
optional_double(ObjectView const &obj, std::string_view name);
[[nodiscard]] std::expected<std::optional<bool>, JsonError> optional_bool(ObjectView const &obj, std::string_view name);
// ---------------------------------------------------------------------------
// Parser
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Phase 8 — SIMD scan for the Tokenizer hot path via std::experimental::simd.
// ---------------------------------------------------------------------------
namespace detail::simd {

[[nodiscard]] inline std::size_t scan_str_until_special_swar(
	char const *p,
	std::size_t n) noexcept {
	std::size_t i = 0;
	if constexpr (std::endian::native == std::endian::little) {
		constexpr std::uint64_t kOnes = UINT64_C(0x0101010101010101);
		constexpr std::uint64_t kHighBits = UINT64_C(0x8080808080808080);
		constexpr std::uint64_t kQuote = UINT64_C(0x2222222222222222);
		constexpr std::uint64_t kBackslash = UINT64_C(0x5c5c5c5c5c5c5c5c);
		constexpr std::uint64_t kControlLimit = UINT64_C(0x2020202020202020);
		auto zero_byte_mask = [](std::uint64_t word) noexcept { return (word - kOnes) & ~word & kHighBits; };
		while (i + sizeof(std::uint64_t) <= n) {
			std::uint64_t word{};
			std::memcpy(&word, p + i, sizeof(word));
			std::uint64_t const quote_or_backslash = zero_byte_mask(word ^ kQuote) | zero_byte_mask(word ^ kBackslash);
			std::uint64_t const control = (word - kControlLimit) & ~word & kHighBits;
			std::uint64_t const high_ascii = word & kHighBits;
			std::uint64_t const bad = quote_or_backslash | control | high_ascii;
			if (bad != 0U) {
				return i + static_cast<std::size_t>(__builtin_ctzll(bad) >> 3U);
			}
			i += sizeof(std::uint64_t);
		}
	}
	for (; i < n; ++i) {
		auto const c = static_cast<unsigned char>(p[i]);
		if (c == '"' || c == '\\' || c < 0x20U || c >= 0x80U) {
			return i;
		}
	}
	return n;
}

[[nodiscard]] std::size_t scan_str_until_special(
	char const *p,
	std::size_t n) noexcept {
	std::size_t i = 0;
#if defined(CONFLUX_JSON_HAS_STDSIMD) && CONFLUX_SIMD_SELECTION_DIRECT
	constexpr std::size_t kStdsimdThreshold = 96;
	if (n >= kStdsimdThreshold) {
		return conflux_json_scan_str_until_special_stdsimd(p, n);
	}
#elif defined(CONFLUX_JSON_HAS_STDSIMD) && CONFLUX_SIMD_SELECTION_RUNTIME && defined(CONFLUX_JSON_STDSIMD_IFUNC)
	constexpr std::size_t kStdsimdThreshold = 96;
	if (n >= kStdsimdThreshold) {
		return conflux_json_scan_str_until_special_stdsimd(p, n);
	}
#elif defined(CONFLUX_JSON_HAS_STDSIMD) && CONFLUX_SIMD_SELECTION_RUNTIME
	constexpr std::size_t kStdsimdThreshold = 96;
	if (n >= kStdsimdThreshold && conflux_cpu_supports_avx2()) {
		return conflux_json_scan_str_until_special_stdsimd(p, n);
	}
#elif defined(CONFLUX_JSON_HAS_AVX2)
	__m256i const v_quote = _mm256_set1_epi8('"');
	__m256i const v_back = _mm256_set1_epi8('\\');
	__m256i const v_lim = _mm256_set1_epi8(0x20);
	while (i + 32 <= n) {
		__m256i const v = _mm256_loadu_si256(reinterpret_cast<__m256i const *>(p + i));
		__m256i const eq_q = _mm256_cmpeq_epi8(v, v_quote);
		__m256i const eq_b = _mm256_cmpeq_epi8(v, v_back);
		__m256i const lt_l = _mm256_cmpgt_epi8(v_lim, v);
		__m256i const mix = _mm256_or_si256(_mm256_or_si256(eq_q, eq_b), lt_l);
		auto const mask = static_cast<unsigned>(_mm256_movemask_epi8(mix));
		if (mask != 0U) {
			return i + static_cast<std::size_t>(__builtin_ctz(mask));
		}
		i += 32;
	}
	if (i + 16 <= n) {
		__m128i const v128 = _mm_loadu_si128(reinterpret_cast<__m128i const *>(p + i));
		__m128i const eq_q = _mm_cmpeq_epi8(v128, _mm256_castsi256_si128(v_quote));
		__m128i const eq_b = _mm_cmpeq_epi8(v128, _mm256_castsi256_si128(v_back));
		__m128i const lt_l = _mm_cmplt_epi8(v128, _mm256_castsi256_si128(v_lim));
		__m128i const mix16 = _mm_or_si128(_mm_or_si128(eq_q, eq_b), lt_l);
		auto const mask16 = static_cast<unsigned>(_mm_movemask_epi8(mix16));
		if (mask16 != 0U) {
			return i + static_cast<std::size_t>(__builtin_ctz(mask16));
		}
		i += 16;
	}
#elif defined(CONFLUX_JSON_HAS_SSE2)
	__m128i const v_quote = _mm_set1_epi8('"');
	__m128i const v_back = _mm_set1_epi8('\\');
	__m128i const v_lim = _mm_set1_epi8(0x20);
	while (i + 16 <= n) {
		__m128i const v = _mm_loadu_si128(reinterpret_cast<__m128i const *>(p + i));
		__m128i const eq_q = _mm_cmpeq_epi8(v, v_quote);
		__m128i const eq_b = _mm_cmpeq_epi8(v, v_back);
		__m128i const lt_lim = _mm_cmplt_epi8(v, v_lim);
		__m128i const mix = _mm_or_si128(_mm_or_si128(eq_q, eq_b), lt_lim);
		auto const mask = static_cast<unsigned>(_mm_movemask_epi8(mix));
		if (mask != 0U) {
			return i + static_cast<std::size_t>(__builtin_ctz(mask));
		}
		i += 16;
	}
#endif
	return i + scan_str_until_special_swar(p + i, n - i);
}

} // namespace detail::simd

} // namespace conflux::json

extern "C" std::size_t conflux_json_scan_str_until_special_auto(
	char const *p,
	std::size_t n) noexcept {
	return conflux::json::detail::simd::scan_str_until_special(p, n);
}

// Phase 3 — parser implementation lives in src/json_parse.cxx. The primary
// module keeps only the exported overload set so importers see the same
// `conflux.json` surface while parser edits avoid rebuilding unrelated BMI text.
export namespace conflux::json {

// Explicit owning parse: copies input into the Document's owned buffer.
// Number lexemes index directly into that buffer (zero-copy on read paths).
std::expected<Document, JsonError> parse_copy(std::string_view input, JsonParseOptions const &opts = {});
std::expected<Document, JsonError> parse_copy(char const *input, JsonParseOptions const &opts = {});
// Move-in owning overload: avoids the input copy. Keep this a concrete
// std::string rvalue overload so unrelated string-like temporaries continue to
// select parse_copy(string_view) instead of trying to become owned storage.
std::expected<Document, JsonError> parse_copy(std::string &&input, JsonParseOptions const &opts = {});
// Borrow-only overload: caller guarantees the bytes outlive the Document.
// Rvalue overload is deleted to prevent obvious lifetime mistakes.
std::expected<Document, JsonError> parse_borrowed(std::string_view input, JsonParseOptions const &opts = {});
std::expected<Document, JsonError> parse_borrowed_unsafe(std::string_view input, JsonParseOptions const &opts = {});
std::expected<Document, JsonError> parse_view(std::string_view input, JsonParseOptions const &opts = {});
// Performance-default parse: borrows/view-parses from stable caller-owned
// storage. Passing an std::string rvalue owns it by moving into the Document.
std::expected<Document, JsonError> parse(std::string_view input, JsonParseOptions const &opts = {});
std::expected<Document, JsonError> parse(char const *input, JsonParseOptions const &opts = {});
std::expected<Document, JsonError> parse(std::string &&input, JsonParseOptions const &opts = {});
template<typename T>
	requires(std::same_as<std::remove_cvref_t<T>, std::string> && !std::is_lvalue_reference_v<T>)
std::expected<Document, JsonError> parse(T &&, JsonParseOptions const & = {}) = delete;

// Deleted std::string rvalue overloads (Correction T) — explicit borrowing requires
// caller-owned bytes. String literals and string_view temporaries still select
// the string_view overloads; only owned string temporaries are rejected.
template<typename T>
	requires(std::same_as<std::remove_cvref_t<T>, std::string> && !std::is_lvalue_reference_v<T>)
std::expected<Document, JsonError> parse_borrowed(T &&, JsonParseOptions const & = {}) = delete;
template<typename T>
	requires(std::same_as<std::remove_cvref_t<T>, std::string> && !std::is_lvalue_reference_v<T>)
std::expected<Document, JsonError> parse_borrowed_unsafe(T &&, JsonParseOptions const & = {}) = delete;
template<typename T>
	requires(std::same_as<std::remove_cvref_t<T>, std::string> && !std::is_lvalue_reference_v<T>)
std::expected<Document, JsonError> parse_view(T &&, JsonParseOptions const & = {}) = delete;

// pmr-injecting overloads — caller supplies the memory resource.
// The resource must outlive every Document (and NodeRef) derived from it.
std::expected<Document, JsonError>
parse_copy(std::string_view input, JsonParseOptions const &opts, std::pmr::memory_resource *resource);
std::expected<Document, JsonError>
parse_copy(char const *input, JsonParseOptions const &opts, std::pmr::memory_resource *resource);
std::expected<Document, JsonError>
parse_copy(std::string &&input, JsonParseOptions const &opts, std::pmr::memory_resource *resource);
std::expected<Document, JsonError>
parse_borrowed(std::string_view input, JsonParseOptions const &opts, std::pmr::memory_resource *resource);
std::expected<Document, JsonError>
parse_borrowed_unsafe(std::string_view input, JsonParseOptions const &opts, std::pmr::memory_resource *resource);
std::expected<Document, JsonError>
parse_view(std::string_view input, JsonParseOptions const &opts, std::pmr::memory_resource *resource);
std::expected<Document, JsonError>
parse(std::string_view input, JsonParseOptions const &opts, std::pmr::memory_resource *resource);
std::expected<Document, JsonError>
parse(char const *input, JsonParseOptions const &opts, std::pmr::memory_resource *resource);
std::expected<Document, JsonError>
parse(std::string &&input, JsonParseOptions const &opts, std::pmr::memory_resource *resource);
template<typename T>
	requires(std::same_as<std::remove_cvref_t<T>, std::string> && !std::is_lvalue_reference_v<T>)
std::expected<Document, JsonError> parse(T &&, JsonParseOptions const &, std::pmr::memory_resource *) = delete;
template<typename T>
	requires(std::same_as<std::remove_cvref_t<T>, std::string> && !std::is_lvalue_reference_v<T>)
std::expected<Document, JsonError> parse_borrowed(T &&, JsonParseOptions const &, std::pmr::memory_resource *) = delete;
template<typename T>
	requires(std::same_as<std::remove_cvref_t<T>, std::string> && !std::is_lvalue_reference_v<T>)
std::expected<Document, JsonError>
parse_borrowed_unsafe(T &&, JsonParseOptions const &, std::pmr::memory_resource *) = delete;
template<typename T>
	requires(std::same_as<std::remove_cvref_t<T>, std::string> && !std::is_lvalue_reference_v<T>)
std::expected<Document, JsonError> parse_view(T &&, JsonParseOptions const &, std::pmr::memory_resource *) = delete;

} // namespace conflux::json

export namespace conflux::json {

[[nodiscard]] std::expected<Document, JsonError>
parse_dom(std::string_view input, JsonDomPolicy const &policy = JsonDomPolicy::view_first());
[[nodiscard]] std::expected<Document, JsonError>
parse_dom(std::string &&input, JsonDomPolicy const &policy = JsonDomPolicy::owning_document());
[[nodiscard]] std::expected<Document, JsonError> parse_dom(
	std::string_view input,
	std::pmr::memory_resource *resource,
	JsonDomPolicy const &policy = JsonDomPolicy::caller_pmr());
[[nodiscard]] std::expected<ArenaDocument, JsonError>
parse_dom(JsonArena &arena, std::string_view input, JsonDomPolicy const &policy = JsonDomPolicy::arena_reuse());
[[nodiscard]] std::expected<ArenaDocument, JsonError> parse_dom(
	JsonArena &arena,
	std::string &&input,
	JsonDomPolicy const &policy =
		JsonDomPolicy{.input = JsonDomInputOwnership::owned_move, .storage = JsonDomStorageModel::reusable_arena});

} // namespace conflux::json
