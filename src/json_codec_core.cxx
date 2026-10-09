export module conflux.json:codec_core;
import std;
import std.compat;
import conflux.types;
import :api;

// has_json_codec — forward-declared here so builders can use it in requires
// ---------------------------------------------------------------------------

export namespace conflux::json {

template<class M>
using JsonConstraintFn = std::expected<void, JsonError> (*)(M const &);

template<class T>
struct JsonMembers;

template<class T>
struct JsonCodec;

template<class T>
struct JsonBorrowedViewFields : std::false_type {};

template<class T, class M>
struct JsonMember {
	std::string_view name;
	M T::*pointer;
};

template<class T, class M>
constexpr JsonMember<T, M> json_member(
	std::string_view name,
	M T::*p) {
	return {name, p};
}

} // namespace conflux::json

namespace conflux::json {

namespace detail {

template<class T, class = void>
struct has_codec_spec : std::false_type {};
template<class T, class = void>
struct has_members_spec : std::false_type {};
template<class T>
struct is_optional : std::false_type {};
template<class T>
struct is_optional<std::optional<T>> : std::true_type {};
template<class T>
struct is_nullable_type : std::false_type {};
template<class T>
struct is_nullable_type<Nullable<T>> : std::true_type {};
template<class T>
struct nullable_inner {
	using type = void;
};
template<class T>
struct nullable_inner<Nullable<T>> {
	using type = T;
};
template<class T>
using nullable_inner_t = typename nullable_inner<T>::type;
template<class T>
struct is_basic_string_of_char : std::false_type {};
template<class Traits, class Alloc>
struct is_basic_string_of_char<std::basic_string<char, Traits, Alloc>> : std::true_type {};
template<class T>
constexpr bool is_basic_string_of_char_v = is_basic_string_of_char<T>::value;
template<class T>
struct is_vector_of : std::false_type {};
template<class T, class Alloc>
struct is_vector_of<std::vector<T, Alloc>> : std::true_type {};
template<class T>
constexpr bool is_vector_of_v = is_vector_of<T>::value;
template<class T>
struct is_std_array : std::false_type {};
template<class T, std::size_t N>
struct is_std_array<std::array<T, N>> : std::true_type {};
template<class T>
constexpr bool is_std_array_v = is_std_array<T>::value;
template<class T, bool = is_std_array_v<T>>
struct is_fixed_numeric_array : std::false_type {};
template<class T>
struct is_fixed_numeric_array<T, true>
	: std::bool_constant<
		  (std::integral<typename T::value_type> && !std::same_as<typename T::value_type, bool>)
		  || std::floating_point<typename T::value_type>> {};
template<class T>
constexpr bool is_fixed_numeric_array_v = is_fixed_numeric_array<T>::value;
template<class T>
struct is_pair : std::false_type {};
template<class A, class B>
struct is_pair<std::pair<A, B>> : std::true_type {};
template<class T>
constexpr bool is_pair_v = is_pair<T>::value;
template<class T>
struct is_tuple_of : std::false_type {};
template<class... Ts>
struct is_tuple_of<std::tuple<Ts...>> : std::true_type {};
template<class T>
constexpr bool is_tuple_of_v = is_tuple_of<T>::value;
template<class T>
struct is_map_type : std::false_type {};
template<class Vt, class Compare, class Alloc>
struct is_map_type<std::map<std::string, Vt, Compare, Alloc>> : std::true_type {};
template<class T>
constexpr bool is_map_type_v = is_map_type<T>::value;
template<class T>
struct is_unordered_map_type : std::false_type {};
template<class Vt, class Hash, class KeyEqual, class Alloc>
struct is_unordered_map_type<std::unordered_map<std::string, Vt, Hash, KeyEqual, Alloc>> : std::true_type {};
template<class T>
constexpr bool is_unordered_map_type_v = is_unordered_map_type<T>::value;
struct PathFrame {
	enum class Kind : std::uint8_t {
		member,
		index,
	} kind;
	std::string_view member_name{};
	std::size_t index{};
};

class PathFrameStack {
	static constexpr std::size_t kInlineCapacity = 16;
	std::array<PathFrame, kInlineCapacity> inline_{};
	std::vector<PathFrame> overflow_{};
	std::size_t size_{};

public:
	[[nodiscard]] bool empty() const noexcept { return size_ == 0; }
	[[nodiscard]] std::size_t size() const noexcept { return size_; }

	void push_back(
		PathFrame frame) {
		if (overflow_.empty() && size_ < kInlineCapacity) {
			inline_[size_++] = frame;
			return;
		}
		if (overflow_.empty()) {
			overflow_.reserve(kInlineCapacity * 2U);
			overflow_.insert(overflow_.end(), inline_.begin(), inline_.begin() + static_cast<std::ptrdiff_t>(size_));
		}
		overflow_.push_back(frame);
		size_ = overflow_.size();
	}

	void pop_back() noexcept {
		if (size_ == 0) {
			return;
		}
		if (!overflow_.empty()) {
			overflow_.pop_back();
			size_ = overflow_.size();
			return;
		}
		--size_;
	}

	[[nodiscard]] std::span<PathFrame const> view() const noexcept {
		if (!overflow_.empty()) {
			return std::span<PathFrame const>{overflow_.data(), overflow_.size()};
		}
		return std::span<PathFrame const>{inline_.data(), size_};
	}
};

[[nodiscard]] inline JsonPath materialize_path(
	std::span<PathFrame const> frames) {
	JsonPath p;
	for (auto const &f: frames) {
		if (f.kind == PathFrame::Kind::member) {
			p.push_member(f.member_name);
		} else {
			p.push_index(f.index);
		}
	}
	return p;
}

[[nodiscard]] inline JsonPath materialize_path(
	PathFrameStack const &frames) {
	return materialize_path(frames.view());
}

} // namespace detail

export template<class T>
concept has_json_codec = detail::has_codec_spec<T>::value || detail::has_members_spec<T>::value;

export template<class T>
inline constexpr bool has_json_codec_v = has_json_codec<T>;
namespace detail {

template<class T>
struct direct_writable : std::false_type {};
template<class T>
constexpr bool direct_writable_number_v =
	((std::integral<T>
	  && !std::same_as<T, bool>
	  && !std::same_as<T, char>
	  && !std::same_as<T, char8_t>
	  && !std::same_as<T, signed char>
	  && !std::same_as<T, unsigned char>
	  && !std::same_as<T, wchar_t>
	  && !std::same_as<T, char16_t>
	  && !std::same_as<T, char32_t>)
	 || std::floating_point<T>);
template<>
struct direct_writable<bool> : std::true_type {};
template<class T>
	requires direct_writable_number_v<T>
struct direct_writable<T> : std::true_type {};
template<class Traits, class Alloc>
struct direct_writable<std::basic_string<char, Traits, Alloc>> : std::true_type {};
template<>
struct direct_writable<std::string_view> : std::true_type {};
template<class T>
struct direct_writable<std::optional<T>> : direct_writable<std::remove_cvref_t<T>> {};
template<class T>
struct direct_writable<Nullable<T>> : direct_writable<std::remove_cvref_t<T>> {};
template<class T, class Alloc>
struct direct_writable<std::vector<T, Alloc>> : direct_writable<std::remove_cvref_t<T>> {};
template<class T, std::size_t N>
struct direct_writable<std::array<T, N>> : direct_writable<std::remove_cvref_t<T>> {};
template<class A, class B>
struct direct_writable<std::pair<A, B>>
	: std::bool_constant<
		  direct_writable<std::remove_cvref_t<A>>::value && direct_writable<std::remove_cvref_t<B>>::value> {};
template<class... Ts>
struct direct_writable<std::tuple<Ts...>>
	: std::bool_constant<(direct_writable<std::remove_cvref_t<Ts>>::value && ...)> {};
template<class T, class Compare, class Alloc>
struct direct_writable<std::map<std::string, T, Compare, Alloc>> : direct_writable<std::remove_cvref_t<T>> {};
template<class T, class Hash, class KeyEqual, class Alloc>
struct direct_writable<std::unordered_map<std::string, T, Hash, KeyEqual, Alloc>>
	: direct_writable<std::remove_cvref_t<T>> {};
template<class T>
	requires has_members_spec<T>::value
struct direct_writable<T> : std::true_type {};
template<class T>
	requires(
		has_codec_spec<T>::value
		&& !std::same_as<T, bool>
		&& !direct_writable_number_v<T>
		&& !is_basic_string_of_char_v<T>
		&& !std::same_as<T, std::string_view>
		&& !is_optional<T>::value
		&& !is_nullable_type<T>::value
		&& !is_vector_of_v<T>
		&& !is_std_array_v<T>
		&& !is_pair_v<T>
		&& !is_tuple_of_v<T>
		&& !is_map_type_v<T>
		&& !is_unordered_map_type_v<T>
		&& !has_members_spec<T>::value)
struct direct_writable<T> : std::true_type {};

} // namespace detail

export template<class T>
concept JsonDirectWritable = detail::direct_writable<std::remove_cvref_t<T>>::value;
// ---------------------------------------------------------------------------
// Builder
// ---------------------------------------------------------------------------

// Builder state shared across ValueBuilder / child builders.
struct BuilderState {
	DocumentStorage store;
	// Phase 1.5: builder-emitted strings, names, and number lexemes accumulate
	// here. On finish() this becomes store.owned_input; node off/len index
	// into it via kStorageInputView. Built_input is also the rollback target
	// for child-builder partial state.
	std::string built_input;
	bool root_set{false};
	std::size_t root_node{};
	bool child_active{false}; // true when any descendant of ValueBuilder is open
	std::size_t encoding_base_depth{};
	std::size_t active_depth{}; // depth of the innermost currently-active builder
	// 1 = direct child of ValueBuilder, 2 = grandchild, etc.
};
// Describes where a committed child node gets placed in the parent.
struct ParentSlot {
	// NOLINTNEXTLINE(performance-enum-size)
	enum class Kind : std::uint8_t {
		set_root, // top-level: store in BuilderState::root_node
		insert_member, // nested in ObjectBuilder: push to object_members
		append_child, // nested in ArrayBuilder: push parent's local_children
	};
	Kind kind{Kind::set_root};
	std::size_t name_off{}; // insert_member: name offset in string_arena
	std::size_t name_len{}; // insert_member: name length
	std::size_t arena_start{}; // rollback point for string_arena
	bool saved_root_set{}; // set_root only: root_set value before child was opened
	std::vector<std::size_t> *parent_local_children{}; // append_child only: parent's staging V
	std::vector<MemberEntry> *parent_local_members{}; // insert_member only: parent's staging V
	std::unordered_multimap<std::uint64_t, std::uint32_t> *parent_dup_check{}; // insert_member only
};
// Holds the active object/A being built:
struct ChildFrame {
	// NOLINTNEXTLINE(performance-enum-size)
	enum class Kind : std::uint8_t {
		object,
		A,
	};
	Kind kind;
	std::size_t depth{}; // this builder's own depth level (1 = direct child of ValueBuilder)
	BuilderState *state{};
	bool committed{};
	ParentSlot parent; // parent.arena_start is the rollback point for string_arena
	std::size_t nodes_start{};
	std::size_t array_children_start{};
	std::size_t object_members_start{};
	std::size_t external_ptrs_start{};
	std::vector<std::size_t> local_children; // staged A child node indices (A builders only)
	std::vector<MemberEntry> local_members; // staged object members (object builders only)
	std::vector<char const *>
		local_external_ptrs_; // parallel to local_members; non-null only for kMemberExternalView entries
	// Per-session duplicate detection for ObjectBuilder (kind==object only).
	// Keyed on the member-name hash → staged member index, so detecting a
	// duplicate never copies the name into the map (the previous std::string
	// key cost a heap allocation per insert for non-SSO names). Hash collisions
	// are resolved against the real name via member_name_at.
	std::unordered_multimap<std::uint64_t, std::uint32_t> dup_check;

	// Resolve a staged member's name from its backing storage.
	[[nodiscard]] std::string_view member_name_at(
		MemberEntry const &m) const {
		if ((m.name_flags & kMemberExternalView) != 0) {
			// NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index)
			return std::string_view{local_external_ptrs_[m.name_off], m.name_len};
		}
		// NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
		return std::string_view{state->built_input.data() + m.name_off, m.name_len};
	}
	// True if an object member with this name was already staged.
	[[nodiscard]] bool has_member(
		std::string_view name) const {
		auto const h = std::hash<std::string_view>{}(name);
		auto const range = dup_check.equal_range(h);
		for (auto it = range.first; it != range.second; ++it) {
			// NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index)
			if (member_name_at(local_members[it->second]) == name) {
				return true;
			}
		}
		return false;
	}
	void track_member(
		std::string_view name,
		std::size_t member_index) {
		dup_check.emplace(std::hash<std::string_view>{}(name), static_cast<std::uint32_t>(member_index));
	}
};
export class ObjectBuilder {
	ChildFrame frame_;

	friend class ValueBuilder;
	friend class ArrayBuilder;
	ObjectBuilder(
		BuilderState *st,
		ParentSlot parent = {})
		: frame_{
			  .kind = ChildFrame::Kind::object,
			  .state = st,
			  .parent = parent,
			  .nodes_start = st->store.nodes.size(),
			  .array_children_start = st->store.array_children.size(),
			  .object_members_start = st->store.object_members.size(),
			  .external_ptrs_start = st->store.external_ptrs_.size(),
			  .local_children = {},
			  .local_members = {},
			  .local_external_ptrs_ = {},
			  .dup_check = {}} {}
	[[nodiscard]] std::expected<void, JsonError> check_can_insert() const;
	std::expected<void, JsonError> do_insert_node(std::string_view name, std::size_t node_idx);
	std::expected<void, JsonError> do_insert_node_view(std::string_view name, std::size_t node_idx);

public:
	ObjectBuilder(ObjectBuilder &&o) noexcept;
	ObjectBuilder &operator =(ObjectBuilder &&o) noexcept;
	ObjectBuilder(ObjectBuilder const &) = delete;
	ObjectBuilder &operator =(ObjectBuilder const &) = delete;
	// NOLINTNEXTLINE(bugprone-exception-escape)
	void abort_if_open() noexcept;
	~ObjectBuilder() noexcept;
	std::expected<void, JsonError> insert_null(std::string_view name);
	std::expected<void, JsonError> insert_bool(std::string_view name, bool v);
	std::expected<void, JsonError> insert_string(std::string_view name, std::string_view value);
	std::expected<void, JsonError> insert_string_checked(std::string_view name, std::string_view value);
	std::expected<void, JsonError> insert_string_borrowed_name(std::string_view name, std::string_view value);
	std::expected<void, JsonError> insert_string_borrowed(std::string_view name, std::string_view value);
	std::expected<void, JsonError> insert_number(std::string_view name, std::string_view lexeme);
	std::expected<void, JsonError> insert_i64(std::string_view name, std::int64_t v);
	std::expected<void, JsonError> insert_u64(std::string_view name, std::uint64_t v);
	std::expected<void, JsonError> insert_f64(std::string_view name, double v);

	std::expected<ObjectBuilder, JsonError> insert_object(std::string_view name);
	std::expected<ArrayBuilder, JsonError> insert_array(std::string_view name);

	template<class T>
		requires has_json_codec<T>
	std::expected<void, JsonError> insert(std::string_view name, T const &value);
	// NOLINTNEXTLINE(bugprone-exception-escape)
	void commit() && noexcept;
};
export class ArrayBuilder {
	ChildFrame frame_;
	[[nodiscard]] static bool arr_check_active(ChildFrame const &f) noexcept;

	friend class ValueBuilder;
	friend class ObjectBuilder;
	ArrayBuilder(
		BuilderState *st,
		ParentSlot parent = {})
		: frame_{
			  .kind = ChildFrame::Kind::A,
			  .state = st,
			  .parent = parent,
			  .nodes_start = st->store.nodes.size(),
			  .array_children_start = st->store.array_children.size(),
			  .object_members_start = st->store.object_members.size(),
			  .external_ptrs_start = st->store.external_ptrs_.size(),
			  .local_children = {},
			  .local_members = {},
			  .local_external_ptrs_ = {},
			  .dup_check = {}} {}
	// NOLINTNEXTLINE(bugprone-exception-escape)
	void abort_if_open() noexcept;

public:
	ArrayBuilder(ArrayBuilder &&o) noexcept;
	ArrayBuilder &operator =(ArrayBuilder &&o) noexcept;
	ArrayBuilder(ArrayBuilder const &) = delete;
	ArrayBuilder &operator =(ArrayBuilder const &) = delete;
	~ArrayBuilder() noexcept;
	std::expected<void, JsonError> append_null();
	std::expected<void, JsonError> append_bool(bool v);
	std::expected<void, JsonError> append_string(std::string_view value);
	std::expected<void, JsonError> append_string_checked(std::string_view value);
	std::expected<void, JsonError> append_string_borrowed(std::string_view value);
	std::expected<void, JsonError> append_number(std::string_view lexeme);
	std::expected<void, JsonError> append_i64(std::int64_t v);
	std::expected<void, JsonError> append_u64(std::uint64_t v);
	std::expected<void, JsonError> append_f64(double v);

	std::expected<ObjectBuilder, JsonError> append_object();
	std::expected<ArrayBuilder, JsonError> append_array();

	template<class T>
		requires has_json_codec<T>
	std::expected<void, JsonError> append(T const &value);
	// NOLINTNEXTLINE(bugprone-exception-escape)
	void commit() && noexcept;
};
// ---------------------------------------------------------------------------
// ValueBuilder
// ---------------------------------------------------------------------------

namespace detail {

template<class T>
std::expected<std::size_t, JsonError> encode_into(BuilderState *st, T const &value);

template<class T>
std::expected<void, JsonError> encode_dispatch(ValueBuilder &b, T const &value);

} // namespace detail
export class ValueBuilder {
	std::unique_ptr<BuilderState> owned_;
	BuilderState *state_{};

	friend class ObjectBuilder;
	friend class ArrayBuilder;
	template<class T>
	std::expected<std::size_t, JsonError> friend detail::encode_into(BuilderState *, T const &);
	explicit ValueBuilder(BuilderState *borrowed) noexcept;
	[[nodiscard]] std::expected<void, JsonError> check_can_set() const;
	std::expected<void, JsonError> set_node(Node n);

public:
	ValueBuilder();
	ValueBuilder(ValueBuilder &&o) noexcept;
	ValueBuilder &operator =(ValueBuilder &&o) noexcept;
	ValueBuilder(ValueBuilder const &) = delete;
	ValueBuilder &operator =(ValueBuilder const &) = delete;
	std::expected<void, JsonError> set_null();
	std::expected<void, JsonError> set_bool(bool v);
	std::expected<void, JsonError> set_string(std::string_view sv);
	std::expected<void, JsonError> set_number(std::string_view lexeme);
	std::expected<void, JsonError> set_i64(std::int64_t v);
	std::expected<void, JsonError> set_u64(std::uint64_t v);
	std::expected<void, JsonError> set_f64(double v);
	[[nodiscard]] std::expected<ObjectBuilder, JsonError> begin_object();
	[[nodiscard]] std::expected<ArrayBuilder, JsonError> begin_array();

	template<class T>
		requires has_json_codec<T>
	std::expected<void, JsonError> set(T const &value);
	void reset() noexcept;
	void discard() && noexcept;
	[[nodiscard]] std::expected<Document, JsonError> finish() &&;
};
export ValueBuilder value_builder();

export class ArrayWriter;

export class ObjectWriter {
	ObjectBuilder *builder_{};
	std::optional<JsonError> error_{};

	template<class Expected>
	[[nodiscard]] bool remember(
		Expected const &result) {
		if (!result && !error_) {
			error_ = result.error();
		}
		return result.has_value();
	}

public:
	explicit ObjectWriter(
		ObjectBuilder &builder) noexcept
		: builder_{&builder} {}

	[[nodiscard]] std::optional<JsonError> const &error() const noexcept { return error_; }

	template<class T>
	std::expected<void, JsonError> operator ()(
		std::string_view name,
		T const &value) {
		if (error_) {
			return std::unexpected(*error_);
		}
		auto result = [&]() {
			using Clean = std::remove_cvref_t<T>;
			if constexpr (std::same_as<Clean, bool>) {
				return builder_->insert_bool(name, value);
			} else if constexpr (std::is_integral_v<Clean> && std::is_signed_v<Clean>) {
				return builder_->insert_i64(name, static_cast<std::int64_t>(value));
			} else if constexpr (std::is_integral_v<Clean> && std::is_unsigned_v<Clean>) {
				return builder_->insert_u64(name, static_cast<std::uint64_t>(value));
			} else if constexpr (std::is_floating_point_v<Clean>) {
				return builder_->insert_f64(name, static_cast<double>(value));
			} else if constexpr (std::is_convertible_v<T const &, std::string_view>) {
				return builder_->insert_string(name, std::string_view{value});
			} else {
				return builder_->insert(name, value);
			}
		}();
		(void)remember(result);
		return result;
	}

	template<class F>
	std::expected<void, JsonError> object(std::string_view name, F &&fn);

	template<class F>
	std::expected<void, JsonError> array(std::string_view name, F &&fn);
};

class ArrayWriter {
	ArrayBuilder *builder_{};
	std::optional<JsonError> error_{};

	template<class Expected>
	[[nodiscard]] bool remember(
		Expected const &result) {
		if (!result && !error_) {
			error_ = result.error();
		}
		return result.has_value();
	}

public:
	explicit ArrayWriter(
		ArrayBuilder &builder) noexcept
		: builder_{&builder} {}

	[[nodiscard]] std::optional<JsonError> const &error() const noexcept { return error_; }

	template<class T>
	std::expected<void, JsonError> operator ()(
		T const &value) {
		if (error_) {
			return std::unexpected(*error_);
		}
		auto result = [&]() {
			using Clean = std::remove_cvref_t<T>;
			if constexpr (std::same_as<Clean, bool>) {
				return builder_->append_bool(value);
			} else if constexpr (std::is_integral_v<Clean> && std::is_signed_v<Clean>) {
				return builder_->append_i64(static_cast<std::int64_t>(value));
			} else if constexpr (std::is_integral_v<Clean> && std::is_unsigned_v<Clean>) {
				return builder_->append_u64(static_cast<std::uint64_t>(value));
			} else if constexpr (std::is_floating_point_v<Clean>) {
				return builder_->append_f64(static_cast<double>(value));
			} else if constexpr (std::is_convertible_v<T const &, std::string_view>) {
				return builder_->append_string(std::string_view{value});
			} else {
				return builder_->append(value);
			}
		}();
		(void)remember(result);
		return result;
	}

	template<class F>
	std::expected<void, JsonError> object(
		F &&fn) {
		if (error_) {
			return std::unexpected(*error_);
		}
		auto child = builder_->append_object();
		if (!remember(child)) {
			return std::unexpected(*error_);
		}
		ObjectWriter writer{*child};
		std::invoke(std::forward<F>(fn), writer);
		if (writer.error()) {
			error_ = *writer.error();
			return std::unexpected(*error_);
		}
		std::move(*child).commit();
		return {};
	}

	template<class F>
	std::expected<void, JsonError> array(
		F &&fn) {
		if (error_) {
			return std::unexpected(*error_);
		}
		auto child = builder_->append_array();
		if (!remember(child)) {
			return std::unexpected(*error_);
		}
		ArrayWriter writer{*child};
		std::invoke(std::forward<F>(fn), writer);
		if (writer.error()) {
			error_ = *writer.error();
			return std::unexpected(*error_);
		}
		std::move(*child).commit();
		return {};
	}
};

template<class F>
std::expected<void, JsonError> ObjectWriter::object(
	std::string_view name,
	F &&fn) {
	if (error_) {
		return std::unexpected(*error_);
	}
	auto child = builder_->insert_object(name);
	if (!remember(child)) {
		return std::unexpected(*error_);
	}
	ObjectWriter writer{*child};
	std::invoke(std::forward<F>(fn), writer);
	if (writer.error()) {
		error_ = *writer.error();
		return std::unexpected(*error_);
	}
	std::move(*child).commit();
	return {};
}

template<class F>
std::expected<void, JsonError> ObjectWriter::array(
	std::string_view name,
	F &&fn) {
	if (error_) {
		return std::unexpected(*error_);
	}
	auto child = builder_->insert_array(name);
	if (!remember(child)) {
		return std::unexpected(*error_);
	}
	ArrayWriter writer{*child};
	std::invoke(std::forward<F>(fn), writer);
	if (writer.error()) {
		error_ = *writer.error();
		return std::unexpected(*error_);
	}
	std::move(*child).commit();
	return {};
}

export template<class F>
[[nodiscard]] std::expected<Document, JsonError> object(
	F &&fn) {
	auto builder = value_builder();
	auto root = builder.begin_object();
	if (!root) {
		return std::unexpected(std::move(root).error());
	}
	ObjectWriter writer{*root};
	std::invoke(std::forward<F>(fn), writer);
	if (writer.error()) {
		return std::unexpected(*writer.error());
	}
	std::move(*root).commit();
	return std::move(builder).finish();
}

export template<class F>
[[nodiscard]] std::expected<Document, JsonError> array(
	F &&fn) {
	auto builder = value_builder();
	auto root = builder.begin_array();
	if (!root) {
		return std::unexpected(std::move(root).error());
	}
	ArrayWriter writer{*root};
	std::invoke(std::forward<F>(fn), writer);
	if (writer.error()) {
		return std::unexpected(*writer.error());
	}
	std::move(*root).commit();
	return std::move(builder).finish();
}

export [[nodiscard]] std::expected<Document, JsonError> merge_patch(NodeRef target, NodeRef patch);
export [[nodiscard]] std::expected<Document, JsonError> merge_patch(Document const &target, Document const &patch);

export enum class JsonPatchOp {
	add,
	remove,
	replace,
	move,
	copy,
	test,
};
export struct JsonPatchOptions {
	std::size_t max_operations{1024};
	std::size_t max_pointer_depth{128};
	std::size_t max_result_nodes{1'000'000};
	bool reject_duplicate_object_members{true};
	bool allow_missing_remove{false};
};
export [[nodiscard]] std::expected<Document, JsonError>
apply_patch(NodeRef target, NodeRef patch, JsonPatchOptions opts = {});
export [[nodiscard]] std::expected<Document, JsonError>
apply_patch(Document const &target, Document const &patch, JsonPatchOptions opts = {});
export [[nodiscard]] std::expected<void, JsonError> validate_patch(NodeRef patch, JsonPatchOptions opts = {});
// Internal helpers: encode a value of type T into a shared BuilderState,
// returning the resulting node index. Rolls back on failure.
// Used by ArrayBuilder::append<T> and ObjectBuilder::insert<T>.
namespace detail {

template<class T>
std::expected<std::size_t, JsonError> encode_into(
	BuilderState *st,
	T const &value) {
	if (st->encoding_base_depth + st->active_depth > kRecursiveDepthCeiling) {
		return std::unexpected(
			JsonError{
				.stage = JsonStage::build,
				.code = JsonIssueCode::nesting_too_deep,
				.message = "JSON encoding depth limit exceeded"});
	}
	std::size_t const base_depth_saved = st->encoding_base_depth;
	std::size_t const nodes_saved = st->store.nodes.size();
	std::size_t const arena_saved = st->built_input.size();
	std::size_t const arr_saved = st->store.array_children.size();
	std::size_t const obj_saved = st->store.object_members.size();
	std::size_t const external_saved = st->store.external_ptrs_.size();
	bool const root_set_saved = st->root_set;
	bool const child_active_saved = st->child_active;
	std::size_t const active_depth_saved = st->active_depth;

	st->root_set = false;
	st->child_active = false;
	st->encoding_base_depth += active_depth_saved;
	st->active_depth = 0;
	ValueBuilder vb{st};
	auto ok = encode_dispatch<T>(vb, value);
	if (!ok) {
		st->store.nodes.resize(nodes_saved);
		st->built_input.resize(arena_saved);
		st->store.array_children.resize(arr_saved);
		st->store.object_members.resize(obj_saved);
		st->store.external_ptrs_.resize(external_saved);
		st->root_set = root_set_saved;
		st->child_active = child_active_saved;
		st->active_depth = active_depth_saved;
		st->encoding_base_depth = base_depth_saved;
		return std::unexpected(std::move(ok).error());
	}
	std::size_t const node_idx = st->root_node;
	st->root_set = root_set_saved;
	st->child_active = child_active_saved;
	st->active_depth = active_depth_saved;
	st->encoding_base_depth = base_depth_saved;
	return node_idx;
}

} // namespace detail
// ---------------------------------------------------------------------------
// Nullable<T>
// ---------------------------------------------------------------------------

export template<class T>
class Nullable {
	std::optional<T> val_;

public:
	constexpr Nullable() noexcept = default;
	// NOLINTNEXTLINE(google-explicit-constructor,hicpp-explicit-conversions)
	constexpr Nullable(
		nullptr_t) noexcept {}
	// NOLINTNEXTLINE(google-explicit-constructor,hicpp-explicit-conversions)
	constexpr Nullable(
		T value)
		: val_{std::move(value)} {}
	Nullable(Nullable const &) = default;
	Nullable(Nullable &&) noexcept = default;
	Nullable &operator =(Nullable const &) = default;
	Nullable &operator =(Nullable &&) noexcept = default;
	[[nodiscard]] constexpr bool is_null() const noexcept { return !val_.has_value(); }
	[[nodiscard]] constexpr bool has_value() const noexcept { return val_.has_value(); }
	[[nodiscard]] constexpr explicit operator bool() const noexcept { return has_value(); }
	[[nodiscard]] constexpr decltype(auto) value(
		this auto &&self) {
		return *std::forward<decltype(self)>(self).val_;
	}
	[[nodiscard]] constexpr T &operator *() & noexcept { return *val_; }
	[[nodiscard]] constexpr T const &operator *() const & noexcept { return *val_; }
	[[nodiscard]] constexpr T *operator ->() noexcept { return &*val_; }
	[[nodiscard]] constexpr T const *operator ->() const noexcept { return &*val_; }
	template<class U>
		requires std::convertible_to<U, T>
	[[nodiscard]] constexpr T value_or(
		U &&fallback) const & {
		return val_ ? *val_ : static_cast<T>(std::forward<U>(fallback));
	}
	template<class U>
		requires std::convertible_to<U, T>
	[[nodiscard]] constexpr T value_or(
		U &&fallback) && {
		return val_ ? std::move(*val_) : static_cast<T>(std::forward<U>(fallback));
	}
	bool friend operator ==(
		Nullable const &a,
		Nullable const &b)
		requires std::equality_comparable<T>
	{
		return a.val_ == b.val_;
	}
	auto friend operator <=>(
		Nullable const &a,
		Nullable const &b)
		requires std::three_way_comparable<T>
	{
		return a.val_ <=> b.val_;
	}
};

} // namespace conflux::json

template<class T>
struct std::hash<conflux::json::Nullable<T>> {
	std::size_t operator ()(
		conflux::json::Nullable<T> const &n) const noexcept {
		if (!n.has_value()) {
			return 0;
		}
		return std::hash<T>{}(n.value());
	}
};

namespace conflux::json {

// ---------------------------------------------------------------------------
// JsonCodec / JsonMembers / decode
// ---------------------------------------------------------------------------
namespace detail {

template<class T>
concept codec_decodes_node = requires(NodeRef root) {
	{ JsonCodec<T>::decode(root) } -> std::same_as<std::expected<T, JsonError>>;
};

template<class T>
concept codec_decodes_node_with_options = requires(NodeRef root, JsonDecodeOptions const &opts) {
	{ JsonCodec<T>::decode(root, opts) } -> std::same_as<std::expected<T, JsonError>>;
};

template<class T>
concept codec_decodes_reader_event_with_options =
	requires(JsonReader &reader, JsonReader::Event event, JsonDecodeOptions const &opts, JsonDecodeScratch *scratch) {
		{ JsonCodec<T>::decode(reader, event, opts, scratch) } -> std::same_as<std::expected<T, JsonError>>;
	};

template<ParseMode Mode, class T>
concept codec_decodes_reader_event_mode_with_options =
	requires(JsonReader &reader, JsonReader::Event event, JsonDecodeOptions const &opts, JsonDecodeScratch *scratch) {
		{
			JsonCodec<T>::template decode<Mode>(reader, event, opts, scratch)
		} -> std::same_as<std::expected<T, JsonError>>;
	};

template<class T>
concept codec_encodes_value = requires(ValueBuilder &builder, T const &value) {
	{ JsonCodec<T>::encode(builder, value) } -> std::same_as<std::expected<void, JsonError>>;
};

template<class T>
struct has_codec_spec<T>
	: std::bool_constant<codec_encodes_value<T> && (codec_decodes_node<T> || codec_decodes_node_with_options<T>)> {};

template<class T>
std::expected<T, JsonError> decode_codec(
	NodeRef root,
	JsonDecodeOptions const &opts) {
	if constexpr (codec_decodes_node_with_options<T>) {
		return JsonCodec<T>::decode(root, opts);
	} else {
		return JsonCodec<T>::decode(root);
	}
}
template<class T>
struct has_members_spec<T, std::void_t<decltype(conflux::json::JsonMembers<T>::members())>>
	: std::bool_constant<std::default_initializable<T>> {};
// Overload set: extract JsonMember from plain or constrained member entry.
template<class T, class M>
[[nodiscard]] constexpr conflux::json::JsonMember<T, M> const &jm_member(
	conflux::json::JsonMember<T, M> const &jm) noexcept {
	return jm;
}
template<class T, class M>
[[nodiscard]] constexpr conflux::json::JsonMember<T, M> const &jm_member(
	std::tuple<conflux::json::JsonMember<T, M>, conflux::json::JsonConstraintFn<M>> const &t) noexcept {
	return get<0>(t);
}
// Overload set: extract constraint fn-ptr (nullptr = none).
template<class T, class M>
[[nodiscard]] constexpr conflux::json::JsonConstraintFn<M> jm_constraint(
	conflux::json::JsonMember<T, M> const &) noexcept {
	return nullptr;
}
template<class T, class M>
[[nodiscard]] constexpr conflux::json::JsonConstraintFn<M> jm_constraint(
	std::tuple<conflux::json::JsonMember<T, M>, conflux::json::JsonConstraintFn<M>> const &t) noexcept {
	return get<1>(t);
}

template<class T>
[[nodiscard]] constexpr std::optional<std::string_view> json_members_duplicate_name() {
	auto const members = conflux::json::JsonMembers<T>::members();
	using MembersTuple = std::remove_cvref_t<decltype(members)>;
	std::array<std::string_view, std::tuple_size_v<MembersTuple>> names{};
	std::size_t next = 0;
	apply([&](auto const &...entries) { ((names[next++] = jm_member(entries).name), ...); }, members);
	for (std::size_t i = 1; i < names.size(); ++i) {
		for (std::size_t j = 0; j < i; ++j) {
			if (names[i] == names[j]) {
				return names[i];
			}
		}
	}
	return std::nullopt;
}

template<class T, class... Seen>
struct json_contains_borrowed_view_impl;

template<class Entry>
struct json_member_entry_value_type {
	using type = void;
};
template<class T, class M>
struct json_member_entry_value_type<conflux::json::JsonMember<T, M>> {
	using type = M;
};
template<class T, class M>
struct json_member_entry_value_type<std::tuple<conflux::json::JsonMember<T, M>, conflux::json::JsonConstraintFn<M>>> {
	using type = M;
};
template<class Entry>
using json_member_entry_value_type_t = typename json_member_entry_value_type<std::remove_cvref_t<Entry>>::type;

template<class MembersTuple, class... Seen, std::size_t... Is>
consteval bool json_member_tuple_contains_borrowed_view(
	std::index_sequence<Is...>) {
	return (
		...
		|| json_contains_borrowed_view_impl<
			std::remove_cvref_t<json_member_entry_value_type_t<std::tuple_element_t<Is, MembersTuple>>>,
			Seen...>::value);
}

template<class T, class... Seen>
consteval bool json_members_contain_borrowed_view() {
	if constexpr ((std::same_as<T, Seen> || ...)) {
		return false;
	} else if constexpr (has_members_spec<T>::value) {
		using MembersTuple = std::remove_cvref_t<decltype(conflux::json::JsonMembers<T>::members())>;
		return json_member_tuple_contains_borrowed_view<MembersTuple, T, Seen...>(
			std::make_index_sequence<std::tuple_size_v<MembersTuple>>{});
	} else {
		return false;
	}
}

template<class T, class... Seen>
struct json_contains_borrowed_view_impl
	: std::bool_constant<
		  conflux::json::JsonBorrowedViewFields<std::remove_cvref_t<T>>::value
		  || json_members_contain_borrowed_view<std::remove_cvref_t<T>, Seen...>()> {};
template<class... Seen>
struct json_contains_borrowed_view_impl<std::string_view, Seen...> : std::true_type {};
template<class T, std::size_t Extent, class... Seen>
struct json_contains_borrowed_view_impl<std::span<T, Extent>, Seen...> : std::true_type {};
template<class T, class... Seen>
struct json_contains_borrowed_view_impl<std::optional<T>, Seen...>
	: json_contains_borrowed_view_impl<std::remove_cvref_t<T>, Seen...> {};
template<class T, class... Seen>
struct json_contains_borrowed_view_impl<Nullable<T>, Seen...>
	: json_contains_borrowed_view_impl<std::remove_cvref_t<T>, Seen...> {};
template<class T, class Alloc, class... Seen>
struct json_contains_borrowed_view_impl<std::vector<T, Alloc>, Seen...>
	: json_contains_borrowed_view_impl<std::remove_cvref_t<T>, Seen...> {};
template<class T, std::size_t N, class... Seen>
struct json_contains_borrowed_view_impl<std::array<T, N>, Seen...>
	: json_contains_borrowed_view_impl<std::remove_cvref_t<T>, Seen...> {};

template<class A, class B, class... Seen>
struct json_contains_borrowed_view_impl<std::pair<A, B>, Seen...>
	: std::bool_constant<
		  json_contains_borrowed_view_impl<std::remove_cvref_t<A>, Seen...>::value
		  || json_contains_borrowed_view_impl<std::remove_cvref_t<B>, Seen...>::value> {};
template<class... Ts, class... Seen>
struct json_contains_borrowed_view_impl<std::tuple<Ts...>, Seen...>
	: std::bool_constant<(json_contains_borrowed_view_impl<std::remove_cvref_t<Ts>, Seen...>::value || ...)> {};
template<class T, class Compare, class Alloc, class... Seen>
struct json_contains_borrowed_view_impl<std::map<std::string, T, Compare, Alloc>, Seen...>
	: json_contains_borrowed_view_impl<std::remove_cvref_t<T>, Seen...> {};
template<class T, class Hash, class Equal, class Alloc, class... Seen>
struct json_contains_borrowed_view_impl<std::unordered_map<std::string, T, Hash, Equal, Alloc>, Seen...>
	: json_contains_borrowed_view_impl<std::remove_cvref_t<T>, Seen...> {};

} // namespace detail

export template<class T>
inline constexpr bool json_contains_borrowed_view_v =
	detail::json_contains_borrowed_view_impl<std::remove_cvref_t<T>>::value;

// Built-in specializations declared here, defined below.
template<>
struct JsonCodec<bool>;
template<>
struct JsonCodec<std::int64_t>;
template<>
struct JsonCodec<std::uint64_t>;
template<>
struct JsonCodec<double>;
template<class Traits, class Alloc>
struct JsonCodec<std::basic_string<char, Traits, Alloc>>;
template<>
struct JsonCodec<std::string_view>;
template<>
struct JsonCodec<std::nullopt_t>;
template<class T>
struct JsonCodec<std::optional<T>>;
template<class T>
struct JsonCodec<Nullable<T>>;
template<class T, class Alloc>
struct JsonCodec<std::vector<T, Alloc>>;
template<class T, std::size_t N>
struct JsonCodec<std::array<T, N>>;
template<class A, class B>
struct JsonCodec<std::pair<A, B>>;
template<class... Ts>
struct JsonCodec<std::tuple<Ts...>>;
template<class T, class Compare, class Alloc>
struct JsonCodec<std::map<std::string, T, Compare, Alloc>>;
template<class T, class Hash, class KeyEqual, class Alloc>
struct JsonCodec<std::unordered_map<std::string, T, Hash, KeyEqual, Alloc>>;

export template<class T>
std::expected<T, JsonError> decode(NodeRef root, JsonDecodeOptions const &opts = {});

export template<class T>
std::expected<T, JsonError> decode(JsonReader &reader, JsonDecodeOptions const &opts = {});
export template<class T>
std::expected<T, JsonError>
decode_direct(JsonReader &reader, JsonDecodeOptions const &opts = {}, JsonDecodeScratch *scratch = nullptr);
export template<class T>
std::expected<T, JsonError> decode_next(JsonReader &reader, JsonDecodeOptions const &opts = {});
export template<class T>
std::expected<T, JsonError> decode_full(JsonReader &reader, JsonDecodeOptions const &opts = {});
export template<class T>
std::expected<T, JsonError>
decode_full(std::string_view input, JsonParseOptions const &parse_opts = {}, JsonDecodeOptions const &decode_opts = {});
export template<class T>
std::expected<void, JsonError> decode_full_into(
	T &out,
	std::string_view input,
	JsonParseOptions const &parse_opts = {},
	JsonDecodeOptions const &decode_opts = {});
export template<class T>
std::expected<void, JsonError> write_json_direct(std::string &out, T const &value, JsonDumpOptions const &opts = {});
export template<class T>
std::expected<std::string, JsonError> dump_direct(T const &value, JsonDumpOptions const &opts = {});
export template<class T>
std::expected<T, JsonError> decode(
	Document const &d,
	JsonDecodeOptions const &opts = {}) {
	return decode<T>(d.root(), opts);
}

template<class T>
std::expected<T, JsonError> NodeRef::as(
	JsonDecodeOptions const &opts) const {
	return decode<T>(*this, opts);
}

template<class T>
std::expected<T, JsonError> ObjectView::required(
	std::string_view name,
	JsonDecodeOptions const &opts) const {
	auto node = member(name);
	if (!node) {
		return std::unexpected(std::move(node).error());
	}
	return decode<T>(*node, opts);
}

template<class T>
std::expected<std::optional<T>, JsonError> ObjectView::optional(
	std::string_view name,
	JsonDecodeOptions const &opts) const {
	auto node = find_member(name);
	if (!node) {
		return std::optional<T>{};
	}
	if (node->is_null()) {
		return std::optional<T>{};
	}
	auto value = decode<T>(*node, opts);
	if (!value) {
		return std::unexpected(std::move(value).error());
	}
	return std::optional<T>{std::move(*value)};
}

template<class T>
std::expected<T, JsonError> Document::get(
	std::string_view pointer,
	JsonDecodeOptions const &opts) const {
	auto node = root().at_pointer(pointer);
	if (!node) {
		return std::unexpected(std::move(node).error());
	}
	return decode<T>(*node, opts);
}
// Built-in JsonCodec specializations.

template<>
struct JsonCodec<bool> {
	static std::expected<bool, JsonError> decode(
		NodeRef n) {
		return n.as_bool();
	}
	static std::expected<void, JsonError> encode(
		ValueBuilder &b,
		bool v) {
		return b.set_bool(v);
	}
	static constexpr std::string_view type_name() { return "bool"; }
};
template<>
struct JsonCodec<std::int64_t> {
	static std::expected<std::int64_t, JsonError> decode(
		NodeRef n) {
		auto num = n.as_number();
		if (!num) {
			return std::unexpected(std::move(num).error());
		}
		return num->to_i64();
	}
	static std::expected<void, JsonError> encode(
		ValueBuilder &b,
		std::int64_t v) {
		return b.set_i64(v);
	}
	static constexpr std::string_view type_name() { return "i64"; }
};
template<>
struct JsonCodec<std::uint64_t> {
	static std::expected<std::uint64_t, JsonError> decode(
		NodeRef n) {
		auto num = n.as_number();
		if (!num) {
			return std::unexpected(std::move(num).error());
		}
		return num->to_u64();
	}
	static std::expected<void, JsonError> encode(
		ValueBuilder &b,
		std::uint64_t v) {
		return b.set_u64(v);
	}
	static constexpr std::string_view type_name() { return "u64"; }
};
template<>
struct JsonCodec<double> {
	static std::expected<double, JsonError> decode(
		NodeRef n) {
		auto num = n.as_number();
		if (!num) {
			return std::unexpected(std::move(num).error());
		}
		return num->to_f64();
	}
	static std::expected<void, JsonError> encode(
		ValueBuilder &b,
		double v) {
		return b.set_f64(v);
	}
	static constexpr std::string_view type_name() { return "double"; }
};
template<class Traits, class Alloc>
struct JsonCodec<std::basic_string<char, Traits, Alloc>> {
	using String = std::basic_string<char, Traits, Alloc>;

	static std::expected<String, JsonError> decode(
		NodeRef n) {
		auto sv = n.as_string();
		if (!sv) {
			return std::unexpected(std::move(sv).error());
		}
		return String{sv->data(), sv->size()};
	}
	static std::expected<void, JsonError> encode(
		ValueBuilder &b,
		String const &v) {
		return b.set_string(std::string_view{v.data(), v.size()});
	}
	static constexpr std::string_view type_name() { return "string"; }
};
template<>
struct JsonCodec<std::string_view> {
	static std::expected<std::string_view, JsonError> decode(
		NodeRef n) {
		return n.as_string();
	}
	static std::expected<void, JsonError> encode(
		ValueBuilder &b,
		std::string_view v) {
		return b.set_string(v);
	}
	static constexpr std::string_view type_name() { return "std::string_view"; }
};
template<>
struct JsonCodec<std::nullopt_t> {
	static std::expected<std::nullopt_t, JsonError> decode(
		NodeRef n) {
		if (n.is_null()) {
			return std::nullopt;
		}
		return std::unexpected(
			JsonError{
				.stage = JsonStage::decode,
				.code = JsonIssueCode::wrong_kind,
				.expected_kind = JsonKind::null,
				.actual_kind = n.kind(),
				.message = "expected JSON null"});
	}
	static std::expected<void, JsonError> encode(
		ValueBuilder &b,
		std::nullopt_t) {
		return b.set_null();
	}
	static constexpr std::string_view type_name() { return "std::nullopt_t"; }
};
template<class T>
struct JsonCodec<std::optional<T>> {
	static std::expected<std::optional<T>, JsonError> decode(
		NodeRef n,
		JsonDecodeOptions const &opts = {}) {
		if (n.is_null()) {
			if constexpr (detail::is_nullable_type<T>::value) {
				auto v = conflux::json::decode<T>(n, opts);
				if (!v) {
					return std::unexpected(std::move(v).error());
				}
				return std::optional<T>{std::move(*v)};
			}
			return std::optional<T>{};
		}
		auto v = conflux::json::decode<T>(n, opts);
		if (!v) {
			return std::unexpected(std::move(v).error());
		}
		return std::optional<T>{std::move(*v)};
	}
	static std::expected<void, JsonError> encode(
		ValueBuilder &b,
		std::optional<T> const &v) {
		if (!v) {
			return b.set_null();
		}
		return b.set(*v);
	}
	static constexpr std::string_view type_name() { return "Opt"; }
};
template<class T>
struct JsonCodec<Nullable<T>> {
	static std::expected<Nullable<T>, JsonError> decode(
		NodeRef n,
		JsonDecodeOptions const &opts = {}) {
		if (n.is_null()) {
			return Nullable<T>{};
		}
		auto v = conflux::json::decode<T>(n, opts);
		if (!v) {
			return std::unexpected(std::move(v).error());
		}
		return Nullable<T>{std::move(*v)};
	}
	static std::expected<void, JsonError> encode(
		ValueBuilder &b,
		Nullable<T> const &v) {
		if (v.is_null()) {
			return b.set_null();
		}
		return b.set(v.value());
	}
	static constexpr std::string_view type_name() { return "Nullable"; }
};
namespace detail {

template<class Vec>
std::expected<Vec, JsonError> decode_array_elements(
	ArrayView const &arr,
	JsonDecodeOptions const &opts) {
	using T = typename Vec::value_type;
	Vec result;
	result.reserve(arr.size());
	for (std::size_t i = 0; i < arr.size(); ++i) {
		auto elem = arr.element(i);
		if (!elem) {
			return std::unexpected(std::move(elem).error());
		}
		auto v = conflux::json::decode<T>(*elem, opts);
		if (!v) {
			JsonPath prefix;
			prefix.push_index(i);
			return std::unexpected(std::move(v).error().with_prefix(prefix));
		}
		result.push_back(std::move(*v));
	}
	return result;
}

} // namespace detail
template<class T, class Alloc>
struct JsonCodec<std::vector<T, Alloc>> {
	using Vec = std::vector<T, Alloc>;

	static std::expected<Vec, JsonError> decode(
		NodeRef n,
		JsonDecodeOptions const &opts = {}) {
		auto arr = n.as_array();
		if (!arr) {
			return std::unexpected(std::move(arr).error());
		}
		return detail::decode_array_elements<Vec>(*arr, opts);
	}
	static std::expected<void, JsonError> encode(
		ValueBuilder &b,
		Vec const &v) {
		auto arr_res = b.begin_array();
		if (!arr_res) {
			return std::unexpected(std::move(arr_res).error());
		}
		auto &arr = *arr_res;
		for (auto const &elem: v) {
			if (auto ok = arr.template append<T>(elem); !ok) {
				return std::unexpected(std::move(ok).error());
			}
		}
		std::move(arr).commit();
		return {};
	}
	static constexpr std::string_view type_name() { return "V"; }
};
template<class T, std::size_t N>
struct JsonCodec<std::array<T, N>> {
	static std::expected<std::array<T, N>, JsonError> decode(
		NodeRef n,
		JsonDecodeOptions const &opts = {}) {
		auto arr = n.as_array();
		if (!arr) {
			return std::unexpected(std::move(arr).error());
		}
		if (arr->size() != N) {
			return std::unexpected(
				JsonError{
					.stage = JsonStage::decode,
					.code = JsonIssueCode::invalid_value,
					.target_type = std::string{type_name()},
					.container_size = N,
					.message = std::format("std::expected array of length {}, got {}", N, arr->size())});
		}
		std::array<T, N> result{};
		for (std::size_t i = 0; i < N; ++i) {
			auto elem = arr->element(i);
			if (!elem) {
				return std::unexpected(std::move(elem).error());
			}
			auto v = conflux::json::decode<T>(*elem, opts);
			if (!v) {
				JsonPath prefix;
				prefix.push_index(i);
				return std::unexpected(std::move(v).error().with_prefix(prefix));
			}
			// NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-A-index)
			result[i] = std::move(*v);
		}
		return result;
	}
	static std::expected<void, JsonError> encode(
		ValueBuilder &b,
		std::array<T, N> const &v) {
		auto arr_res = b.begin_array();
		if (!arr_res) {
			return std::unexpected(std::move(arr_res).error());
		}
		auto &arr = *arr_res;
		for (std::size_t i = 0; i < N; ++i) {
			// NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-A-index)
			if (auto ok = arr.template append<T>(v[i]); !ok) {
				return std::unexpected(std::move(ok).error());
			}
		}
		std::move(arr).commit();
		return {};
	}
	static constexpr std::string_view type_name() { return "array"; }
};
template<class A, class B>
struct JsonCodec<std::pair<A, B>> {
	static std::expected<std::pair<A, B>, JsonError> decode(
		NodeRef n,
		JsonDecodeOptions const &opts = {}) {
		auto arr = n.as_array();
		if (!arr) {
			return std::unexpected(std::move(arr).error());
		}
		if (arr->size() != 2) {
			return std::unexpected(
				JsonError{
					.stage = JsonStage::decode,
					.code = JsonIssueCode::invalid_value,
					.target_type = std::string{type_name()},
					.container_size = 2UZ,
					.message = std::format("std::expected array of length 2, got {}", arr->size())});
		}
		auto e0 = arr->element(0);
		if (!e0) {
			return std::unexpected(std::move(e0).error());
		}
		auto first = conflux::json::decode<A>(*e0, opts);
		if (!first) {
			JsonPath prefix;
			prefix.push_index(0);
			return std::unexpected(std::move(first).error().with_prefix(prefix));
		}
		auto e1 = arr->element(1);
		if (!e1) {
			return std::unexpected(std::move(e1).error());
		}
		auto second = conflux::json::decode<B>(*e1, opts);
		if (!second) {
			JsonPath prefix;
			prefix.push_index(1);
			return std::unexpected(std::move(second).error().with_prefix(prefix));
		}
		return std::pair<A, B>{std::move(*first), std::move(*second)};
	}
	static std::expected<void, JsonError> encode(
		ValueBuilder &b,
		std::pair<A, B> const &v) {
		auto arr_res = b.begin_array();
		if (!arr_res) {
			return std::unexpected(std::move(arr_res).error());
		}
		auto &arr = *arr_res;
		if (auto ok = arr.template append<A>(v.first); !ok) {
			return std::unexpected(std::move(ok).error());
		}
		if (auto ok = arr.template append<B>(v.second); !ok) {
			return std::unexpected(std::move(ok).error());
		}
		std::move(arr).commit();
		return {};
	}
	static constexpr std::string_view type_name() { return "P"; }
};
template<class... Ts>
struct JsonCodec<std::tuple<Ts...>> {
	static std::expected<std::tuple<Ts...>, JsonError> decode(
		NodeRef n,
		JsonDecodeOptions const &opts = {}) {
		auto arr = n.as_array();
		if (!arr) {
			return std::unexpected(std::move(arr).error());
		}
		constexpr std::size_t N = sizeof...(Ts);
		if (arr->size() != N) {
			return std::unexpected(
				JsonError{
					.stage = JsonStage::decode,
					.code = JsonIssueCode::invalid_value,
					.target_type = std::string{type_name()},
					.container_size = N,
					.message = std::format("std::expected array of length {}, got {}", N, arr->size())});
		}
		std::tuple<Ts...> result{};
		bool ok = true;
		JsonError first_err;
		[&]<std::size_t... Is>(std::index_sequence<Is...>) {
			(([&]<std::size_t I>() {
				 if (!ok) {
					 return;
				 }
				 auto elem = arr->element(I);
				 if (!elem) {
					 ok = false;
					 first_err = std::move(elem).error();
					 return;
				 }
				 auto v = conflux::json::decode<std::tuple_element_t<I, std::tuple<Ts...>>>(*elem, opts);
				 if (!v) {
					 ok = false;
					 JsonPath prefix;
					 prefix.push_index(I);
					 first_err = std::move(v).error().with_prefix(prefix);
					 return;
				 }
				 get<I>(result) = std::move(*v);
			 }.template operator ()<Is>()),
			 ...);
		}(std::make_index_sequence<N>{});
		if (!ok) {
			return std::unexpected(std::move(first_err));
		}
		return result;
	}
	static std::expected<void, JsonError> encode(
		ValueBuilder &b,
		std::tuple<Ts...> const &v) {
		auto arr_res = b.begin_array();
		if (!arr_res) {
			return std::unexpected(std::move(arr_res).error());
		}
		auto &arr = *arr_res;
		bool ok = true;
		JsonError first_err;
		[&]<std::size_t... Is>(std::index_sequence<Is...>) {
			(([&]<std::size_t I>() {
				 if (!ok) {
					 return;
				 }
				 auto res = arr.template append<std::tuple_element_t<I, std::tuple<Ts...>>>(get<I>(v));
				 if (!res) {
					 ok = false;
					 first_err = std::move(res).error();
				 }
			 }.template operator ()<Is>()),
			 ...);
		}(std::make_index_sequence<sizeof...(Ts)>{});
		if (!ok) {
			return std::unexpected(std::move(first_err));
		}
		std::move(arr).commit();
		return {};
	}
	static constexpr std::string_view type_name() { return "Tup"; }
};
template<class T, class Compare, class Alloc>
struct JsonCodec<std::map<std::string, T, Compare, Alloc>> {
	using Map = std::map<std::string, T, Compare, Alloc>;
	static std::expected<Map, JsonError> decode(
		NodeRef n,
		JsonDecodeOptions const &opts = {}) {
		auto obj = n.as_object();
		if (!obj) {
			return std::unexpected(std::move(obj).error());
		}
		Map result;
		for (auto const &[name, val]: obj->members()) {
			auto v = conflux::json::decode<T>(val, opts);
			if (!v) {
				JsonPath prefix;
				prefix.push_member(name);
				return std::unexpected(std::move(v).error().with_prefix(prefix));
			}
			result.emplace(std::string{name}, std::move(*v));
		}
		return result;
	}
	static std::expected<void, JsonError> encode(
		ValueBuilder &b,
		Map const &v) {
		auto obj_res = b.begin_object();
		if (!obj_res) {
			return std::unexpected(std::move(obj_res).error());
		}
		auto &obj = *obj_res;
		for (auto const &[key, val]: v) {
			if (auto ok = obj.template insert<T>(key, val); !ok) {
				return std::unexpected(std::move(ok).error());
			}
		}
		std::move(obj).commit();
		return {};
	}
	static constexpr std::string_view type_name() { return "M"; }
};
template<class T, class Hash, class KeyEqual, class Alloc>
struct JsonCodec<std::unordered_map<std::string, T, Hash, KeyEqual, Alloc>> {
	using Map = std::unordered_map<std::string, T, Hash, KeyEqual, Alloc>;
	static std::expected<Map, JsonError> decode(
		NodeRef n,
		JsonDecodeOptions const &opts = {}) {
		auto obj = n.as_object();
		if (!obj) {
			return std::unexpected(std::move(obj).error());
		}
		Map result;
		result.reserve(obj->size());
		for (auto const &[name, val]: obj->members()) {
			auto v = conflux::json::decode<T>(val, opts);
			if (!v) {
				JsonPath prefix;
				prefix.push_member(name);
				return std::unexpected(std::move(v).error().with_prefix(prefix));
			}
			result.emplace(std::string{name}, std::move(*v));
		}
		return result;
	}
	static std::expected<void, JsonError> encode(
		ValueBuilder &b,
		Map const &v) {
		auto obj_res = b.begin_object();
		if (!obj_res) {
			return std::unexpected(std::move(obj_res).error());
		}
		auto &obj = *obj_res;
		for (auto const &[key, val]: v) {
			if (auto ok = obj.template insert<T>(key, val); !ok) {
				return std::unexpected(std::move(ok).error());
			}
		}
		std::move(obj).commit();
		return {};
	}
	static constexpr std::string_view type_name() { return "UM"; }
};

} // namespace conflux::json
