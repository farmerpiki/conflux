export module conflux.json:codec_extras;
import std;
import std.compat;
import conflux.types;
import :api;
import :codec_core;
import :codec_reader;
import :codec_fastpath;
import :codec_encode;

namespace conflux::json {

// ---------------------------------------------------------------------------
// Phase 8.3 — schema_for / validate
// ---------------------------------------------------------------------------

namespace detail {

template<class M>
constexpr std::string_view json_type_name() noexcept {
	using Raw = std::remove_cvref_t<M>;
	if constexpr (is_optional<Raw>::value) {
		return json_type_name<typename Raw::value_type>();
	} else if constexpr (is_nullable_type<Raw>::value) {
		return json_type_name<nullable_inner_t<Raw>>();
	} else if constexpr (std::same_as<Raw, bool>) {
		return "boolean";
	} else if constexpr (std::integral<Raw>) {
		return "integer";
	} else if constexpr (std::floating_point<Raw>) {
		return "number";
	} else if constexpr (is_basic_string_of_char_v<Raw> || std::same_as<Raw, std::string_view>) {
		return "string";
	} else if constexpr (is_vector_of_v<Raw> || is_std_array_v<Raw> || is_pair_v<Raw> || is_tuple_of_v<Raw>) {
		return "array";
	} else if constexpr (std::same_as<Raw, std::nullopt_t>) {
		return "null";
	} else if constexpr (is_map_type_v<Raw> || is_unordered_map_type_v<Raw>) {
		return "object";
	} else if constexpr (has_codec_spec<Raw>::value || has_members_spec<Raw>::value) {
		return "object";
	} else {
		return "any";
	}
}
template<class M>
std::expected<void, JsonError> schema_insert_type(
	ObjectBuilder &obj) {
	using Raw = std::remove_cvref_t<M>;
	if constexpr (is_optional<Raw>::value) {
		using Inner = typename Raw::value_type;
		if (auto ok = obj.insert_string("type", json_type_name<Inner>()); !ok) {
			return ok;
		}
		return obj.insert_bool("nullable", true);
	} else if constexpr (is_nullable_type<Raw>::value) {
		using Inner = nullable_inner_t<Raw>;
		if (auto ok = obj.insert_string("type", json_type_name<Inner>()); !ok) {
			return ok;
		}
		return obj.insert_bool("nullable", true);
	} else {
		return obj.insert_string("type", json_type_name<Raw>());
	}
}

} // namespace detail
export template<class T>
	requires(detail::has_members_spec<T>::value || detail::has_codec_spec<T>::value)
std::expected<Document, JsonError> schema_for() {
	ValueBuilder vb;
	auto obj_r = vb.begin_object();
	if (!obj_r) {
		return std::unexpected(std::move(obj_r).error());
	}
	auto &schema = *obj_r;
	if (auto ok = schema.insert_string("type", "object"); !ok) {
		return std::unexpected(std::move(ok).error());
	}

	if constexpr (detail::has_members_spec<T>::value) {
		auto props_r = schema.insert_object("properties");
		auto &props = *props_r;
		auto const members = conflux::json::JsonMembers<T>::members();
		std::optional<JsonError> first_error;

		apply(
			[&](auto const &...ms) {
				(([&](auto const &entry) {
					 if (first_error) {
						 return;
					 }
					 auto const &m = detail::jm_member(entry);
					 using M = std::remove_reference_t<decltype(std::declval<T>().*m.pointer)>;
					 auto field_r = props.insert_object(m.name);
					 if (!field_r) {
						 first_error = std::move(field_r).error();
						 return;
					 }
					 auto &field = *field_r;
					 if (auto ok = detail::schema_insert_type<M>(field); !ok) {
						 first_error = std::move(ok).error();
						 return;
					 }
					 std::move(field).commit();
				 })(ms),
				 ...);
			},
			members);
		if (first_error) {
			return std::unexpected(std::move(*first_error));
		}
		std::move(props).commit();

		auto req_r = schema.insert_array("required");
		auto &req = *req_r;
		apply(
			[&](auto const &...ms) {
				(([&](auto const &entry) {
					 if (first_error) {
						 return;
					 }
					 auto const &m = detail::jm_member(entry);
					 using M = std::remove_reference_t<decltype(std::declval<T>().*m.pointer)>;
					 if constexpr (!detail::is_optional<std::remove_cvref_t<M>>::value) {
						 if (auto ok = req.append_string(m.name); !ok) {
							 first_error = std::move(ok).error();
						 }
					 }
				 })(ms),
				 ...);
			},
			members);
		if (first_error) {
			return std::unexpected(std::move(*first_error));
		}
		std::move(req).commit();
	}

	std::move(schema).commit();
	return std::move(vb).finish();
}
export [[nodiscard]] std::expected<void, JsonError> validate(NodeRef root, NodeRef schema);

// ---------------------------------------------------------------------------
// JsonWritable concept + make_object / make_array factories (Phase 1.4)
// ---------------------------------------------------------------------------

export template<class T>
concept JsonWritable = std::same_as<std::remove_cvref_t<T>, bool>
					|| has_json_codec<std::remove_cvref_t<T>>
					|| std::same_as<std::remove_cvref_t<T>, std::string>
					|| std::convertible_to<std::remove_cvref_t<T>, std::string_view>
					|| (std::integral<std::remove_cvref_t<T>>
						&& !std::same_as<std::remove_cvref_t<T>, bool>
						&& !std::same_as<std::remove_cvref_t<T>, char>
						&& !std::same_as<std::remove_cvref_t<T>, char8_t>
						&& !std::same_as<std::remove_cvref_t<T>, signed char>
						&& !std::same_as<std::remove_cvref_t<T>, unsigned char>
						&& !std::same_as<std::remove_cvref_t<T>, wchar_t>
						&& !std::same_as<std::remove_cvref_t<T>, char16_t>
						&& !std::same_as<std::remove_cvref_t<T>, char32_t>)
					|| std::floating_point<std::remove_cvref_t<T>>;

export template<class P>
concept JsonObjectPair = std::tuple_size<std::remove_cvref_t<P>>::value == 2
					  && std::convertible_to<std::tuple_element_t<0, std::remove_cvref_t<P>>, std::string_view>
					  && JsonWritable<std::tuple_element_t<1, std::remove_cvref_t<P>>>;
// Internal dispatch: encode a JsonWritable value into ObjectBuilder.
namespace detail {

template<class T>
std::expected<void, JsonError> write_writable(
	ObjectBuilder &obj,
	std::string_view name,
	T const &value) {
	using U = std::remove_cvref_t<T>;
	if constexpr (std::same_as<U, bool>) {
		return obj.insert_bool(name, value);
	} else if constexpr (has_json_codec<U>) {
		return obj.template insert<U>(name, value);
	} else if constexpr (std::same_as<U, std::string>) {
		return obj.insert_string(name, std::string_view{value});
	} else if constexpr (std::convertible_to<U, std::string_view>) {
		if constexpr (std::is_pointer_v<U>) {
			if (value == nullptr) {
				return std::unexpected(
					JsonError{
						.stage = JsonStage::build,
						.code = JsonIssueCode::invalid_value,
						.member_name = std::string{name},
						.message = std::format("null pointer for member '{}'", name)});
			}
		}
		std::string_view sv = static_cast<std::string_view>(value);
		return obj.insert_string(name, sv);
	} else if constexpr (std::is_signed_v<U>) {
		if constexpr (sizeof(U) < sizeof(std::int64_t)) {
			return obj.insert_i64(name, static_cast<std::int64_t>(value));
		} else {
			if (value < static_cast<U>(std::numeric_limits<std::int64_t>::min())
				|| value > static_cast<U>(std::numeric_limits<std::int64_t>::max())) {
				return std::unexpected(
					JsonError{
						.stage = JsonStage::build,
						.code = JsonIssueCode::number_out_of_range,
						.member_name = std::string{name},
						.message = std::format("value out of std::int64_t range for member '{}'", name)});
			}
			return obj.insert_i64(name, static_cast<std::int64_t>(value));
		}
	} else if constexpr (std::is_unsigned_v<U>) {
		return obj.insert_u64(name, static_cast<std::uint64_t>(value));
	} else {
		return obj.insert_f64(name, static_cast<double>(value));
	}
}
template<class T>
std::expected<void, JsonError> write_writable_arr(
	ArrayBuilder &arr,
	T const &value) {
	using U = std::remove_cvref_t<T>;
	if constexpr (std::same_as<U, bool>) {
		return arr.append_bool(value);
	} else if constexpr (has_json_codec<U>) {
		return arr.template append<U>(value);
	} else if constexpr (std::same_as<U, std::string>) {
		return arr.append_string(std::string_view{value});
	} else if constexpr (std::convertible_to<U, std::string_view>) {
		if constexpr (std::is_pointer_v<U>) {
			if (value == nullptr) {
				return std::unexpected(
					JsonError{
						.stage = JsonStage::build,
						.code = JsonIssueCode::invalid_value,
						.message = "null pointer in array element"});
			}
		}
		std::string_view sv = static_cast<std::string_view>(value);
		return arr.append_string(sv);
	} else if constexpr (std::is_signed_v<U>) {
		if constexpr (sizeof(U) < sizeof(std::int64_t)) {
			return arr.append_i64(static_cast<std::int64_t>(value));
		} else {
			if (value < static_cast<U>(std::numeric_limits<std::int64_t>::min())
				|| value > static_cast<U>(std::numeric_limits<std::int64_t>::max())) {
				return std::unexpected(
					JsonError{
						.stage = JsonStage::build,
						.code = JsonIssueCode::number_out_of_range,
						.message = "value out of std::int64_t range"});
			}
			return arr.append_i64(static_cast<std::int64_t>(value));
		}
	} else if constexpr (std::is_unsigned_v<U>) {
		return arr.append_u64(static_cast<std::uint64_t>(value));
	} else {
		return arr.append_f64(static_cast<double>(value));
	}
}

} // namespace detail
// Heterogeneous variadic form.
export template<class... Pairs>
	requires(JsonObjectPair<std::remove_cvref_t<Pairs>> && ...)
[[nodiscard]] std::expected<Document, JsonError> make_object(
	Pairs &&...pairs) {
	ValueBuilder vb;
	auto obj_or = vb.begin_object();
	if (!obj_or) {
		return std::unexpected(std::move(obj_or).error());
	}
	auto &obj = *obj_or;
	bool ok = true;
	JsonError first_err;
	(([&](auto &&p) {
		 if (!ok) {
			 return;
		 }
		 if constexpr (std::is_pointer_v<std::remove_cvref_t<decltype(std::get<0>(p))>>) {
			 if (std::get<0>(p) == nullptr) {
				 ok = false;
				 first_err = JsonError{
					 .stage = JsonStage::build,
					 .code = JsonIssueCode::invalid_value,
					 .message = "null pointer for object member name"};
				 return;
			 }
		 }
		 std::string_view const key = static_cast<std::string_view>(std::get<0>(p));
		 auto res = detail::write_writable(obj, key, std::get<1>(p));
		 if (!res) {
			 ok = false;
			 first_err = std::move(res).error();
		 }
	 })(std::forward<Pairs>(pairs)),
	 ...);
	if (!ok) {
		return std::unexpected(std::move(first_err));
	}
	std::move(obj).commit();
	return std::move(vb).finish();
}
// Homogeneous initializer_list form.
export template<class V>
	requires JsonWritable<V>
[[nodiscard]] std::expected<Document, JsonError> make_object(
	std::initializer_list<std::pair<std::string_view, V>> pairs) {
	ValueBuilder vb;
	auto obj_or = vb.begin_object();
	if (!obj_or) {
		return std::unexpected(std::move(obj_or).error());
	}
	auto &obj = *obj_or;
	for (auto const &[k, v]: pairs) {
		auto res = detail::write_writable(obj, k, v);
		if (!res) {
			return std::unexpected(std::move(res).error());
		}
	}
	std::move(obj).commit();
	return std::move(vb).finish();
}
// Heterogeneous variadic array form.
export template<class... Elems>
	requires(JsonWritable<std::remove_cvref_t<Elems>> && ...)
[[nodiscard]] std::expected<Document, JsonError> make_array(
	Elems &&...elems) {
	ValueBuilder vb;
	auto arr_or = vb.begin_array();
	if (!arr_or) {
		return std::unexpected(std::move(arr_or).error());
	}
	auto &arr = *arr_or;
	bool ok = true;
	JsonError first_err;
	(([&](auto &&e) {
		 if (!ok) {
			 return;
		 }
		 auto res = detail::write_writable_arr(arr, std::forward<decltype(e)>(e));
		 if (!res) {
			 ok = false;
			 first_err = std::move(res).error();
		 }
	 })(std::forward<Elems>(elems)),
	 ...);
	if (!ok) {
		return std::unexpected(std::move(first_err));
	}
	std::move(arr).commit();
	return std::move(vb).finish();
}
// Homogeneous initializer_list array form.
export template<class V>
	requires JsonWritable<V>
[[nodiscard]] std::expected<Document, JsonError> make_array(
	std::initializer_list<V> elems) {
	ValueBuilder vb;
	auto arr_or = vb.begin_array();
	if (!arr_or) {
		return std::unexpected(std::move(arr_or).error());
	}
	auto &arr = *arr_or;
	for (auto const &e: elems) {
		auto res = detail::write_writable_arr(arr, e);
		if (!res) {
			return std::unexpected(std::move(res).error());
		}
	}
	std::move(arr).commit();
	return std::move(vb).finish();
}

// ─── Phase 3 — SAX / Event Interface ────────────────────────────────────────

export template<class R>
concept HandlerReturn = std::same_as<R, void> || std::convertible_to<R, std::expected<void, JsonError>>;

export template<class H>
concept JsonHandler = requires(H &h, std::string_view sv, std::int64_t i, std::uint64_t u, double d, bool b) {
	requires HandlerReturn<decltype(h.on_null())>;
	requires HandlerReturn<decltype(h.on_bool(b))>;
	requires HandlerReturn<decltype(h.on_string(sv))>;
	requires HandlerReturn<decltype(h.on_i64(i))>;
	requires HandlerReturn<decltype(h.on_u64(u))>;
	requires HandlerReturn<decltype(h.on_double(d))>;
	requires HandlerReturn<decltype(h.on_begin_object())>;
	requires HandlerReturn<decltype(h.on_key(sv))>;
	requires HandlerReturn<decltype(h.on_end_object())>;
	requires HandlerReturn<decltype(h.on_begin_array())>;
	requires HandlerReturn<decltype(h.on_end_array())>;
};
export struct JsonDefaultHandler {
	std::expected<void, JsonError> on_null() { return {}; }
	std::expected<void, JsonError> on_bool(
		bool) {
		return {};
	}
	std::expected<void, JsonError> on_string(
		std::string_view) {
		return {};
	}
	std::expected<void, JsonError> on_i64(
		std::int64_t) {
		return {};
	}
	std::expected<void, JsonError> on_u64(
		std::uint64_t) {
		return {};
	}
	std::expected<void, JsonError> on_double(
		double) {
		return {};
	}
	std::expected<void, JsonError> on_begin_object() { return {}; }
	std::expected<void, JsonError> on_key(
		std::string_view) {
		return {};
	}
	std::expected<void, JsonError> on_end_object() { return {}; }
	std::expected<void, JsonError> on_begin_array() { return {}; }
	std::expected<void, JsonError> on_end_array() { return {}; }
	// on_number_raw intentionally absent
};
namespace detail {

// Invoke callable, normalize return to std::expected<void,JsonError>.
// Avoids passing void as a function argument.
template<class F>
[[nodiscard]] inline std::expected<void, JsonError> invoke_handler(
	F &&f) {
	using R = decltype(std::forward<F>(f)());
	if constexpr (std::same_as<R, void>) {
		std::forward<F>(f)();
		return {};
	} else {
		std::expected<void, JsonError> e = std::forward<F>(f)();
		return e;
	}
}
// Dispatch a number event to the handler.
// If H provides on_number_raw: call it only (raw bytes, no typed conversion).
// Otherwise dispatch on_i64 / on_u64 / on_double based on value kind.
template<JsonHandler H>
[[nodiscard]] std::expected<void, JsonError> dispatch_number(
	H &h,
	JsonNumberView nv) {
	if constexpr (requires { h.on_number_raw(std::string_view{}); }) {
		static_assert(
			HandlerReturn<decltype(h.on_number_raw(std::string_view{}))>,
			"on_number_raw must return void or std::expected<void,JsonError>");
		return invoke_handler([&] { return h.on_number_raw(nv.lexeme()); });
	} else {
		if (nv.form() == JsonNumberForm::non_integer) {
			auto d = nv.to_f64();
			if (!d) {
				return std::unexpected(std::move(d).error());
			}
			return invoke_handler([&] { return h.on_double(*d); });
		}
		// Integer form: try std::int64_t → std::uint64_t → f64 (huge integer).
		auto iv = nv.to_i64();
		if (iv) {
			return invoke_handler([&] { return h.on_i64(*iv); });
		}
		auto uv = nv.to_u64();
		if (uv) {
			return invoke_handler([&] { return h.on_u64(*uv); });
		}
		auto dv = nv.to_f64();
		if (!dv) {
			return std::unexpected(std::move(dv).error());
		}
		return invoke_handler([&] { return h.on_double(*dv); });
	}
}
// Decode a JsonStringToken to a callback-scoped string_view without heap allocation
// for the common small escaped-key/value case.
template<class Cb>
[[nodiscard]] std::expected<void, JsonError> dispatch_string_cb(
	JsonStringToken const &tok,
	JsonDecodeScratch &scratch,
	Cb &&cb) {
	if (auto borrow = tok.unescaped_borrow()) {
		return std::forward<Cb>(cb)(*borrow);
	}
	auto const needed = tok.max_decoded_size();
	if (needed <= scratch.string_inline.size()) {
		auto decoded = tok.decode_into(std::span<char>{scratch.string_inline.data(), scratch.string_inline.size()});
		if (!decoded) {
			return std::unexpected(std::move(decoded).error());
		}
		return std::forward<Cb>(cb)(*decoded);
	}
	scratch.string_overflow.resize(needed);
	auto decoded = tok.decode_into(std::span<char>{scratch.string_overflow.data(), scratch.string_overflow.size()});
	if (!decoded) {
		return std::unexpected(std::move(decoded).error());
	}
	return std::forward<Cb>(cb)(*decoded);
}

} // namespace detail

namespace detail {

template<ParseMode Mode, JsonHandler H>
[[nodiscard]] std::expected<void, JsonError> parse_sax(
	std::string_view input,
	H &handler,
	JsonParseOptions const &opts) {
	using Ev = JsonReader::Event;
	JsonReader reader{input, opts};
	JsonDecodeScratch scratch;
	bool seen_root = false;
	bool finished_root = false;

	for (;;) {
		auto ev_or = reader.next_impl<Mode>();
		if (!ev_or) {
			return std::unexpected(std::move(ev_or).error());
		}
		if (!*ev_or) {
			if (!seen_root) {
				return std::unexpected(
					JsonError{
						.stage = JsonStage::parse,
						.code = JsonIssueCode::unexpected_eof,
						.message = "expected JSON document root"});
			}
			break; // EOF
		}
		if (finished_root) {
			return std::unexpected(
				JsonError{
					.stage = JsonStage::parse,
					.code = JsonIssueCode::trailing_garbage,
					.source = JsonSourceLocation{.offset = reader.value_start_pos()},
					.message = "trailing JSON value after document root"});
		}

		Ev ev = **ev_or;
		std::expected<void, JsonError> res{};

		switch (ev) {
		case Ev::begin_object: res = detail::invoke_handler([&] { return handler.on_begin_object(); }); break;
		case Ev::end_object  : res = detail::invoke_handler([&] { return handler.on_end_object(); }); break;
		case Ev::begin_array : res = detail::invoke_handler([&] { return handler.on_begin_array(); }); break;
		case Ev::end_array   : res = detail::invoke_handler([&] { return handler.on_end_array(); }); break;
		case Ev::key:
			res = detail::dispatch_string_cb(reader.key_token(), scratch, [&](std::string_view sv) {
				return detail::invoke_handler([&] { return handler.on_key(sv); });
			});
			break;
		case Ev::string_value:
			res = detail::dispatch_string_cb(reader.string_token(), scratch, [&](std::string_view sv) {
				return detail::invoke_handler([&] { return handler.on_string(sv); });
			});
			break;
		case Ev::number_value: res = detail::dispatch_number(handler, reader.number_val()); break;
		case Ev::bool_value  : res = detail::invoke_handler([&] { return handler.on_bool(reader.bool_val()); }); break;
		case Ev::null_value  : res = detail::invoke_handler([&] { return handler.on_null(); }); break;
		}

		if (!res) {
			return std::unexpected(std::move(res).error());
		}
		seen_root = true;
		finished_root = reader.depth() == 0;
	}
	return {};
}

} // namespace detail

export template<JsonHandler H>
[[nodiscard]] std::expected<void, JsonError> parse_sax(
	std::string_view input,
	H &handler,
	JsonParseOptions const &opts = {}) {
	if (opts.mode == ParseMode::strict) {
		return detail::parse_sax<ParseMode::strict>(input, handler, opts);
	}
	return detail::parse_sax<ParseMode::json5>(input, handler, opts);
}
// ─── Phase 7 — Streaming & NDJSON ───────────────────────────────────────────

export class NdjsonRange {
	std::string_view input_;
	JsonParseOptions opts_;

public:
	explicit NdjsonRange(std::string_view input, JsonParseOptions const &opts = {}) noexcept;
	struct Iterator {
		using iterator_concept = std::input_iterator_tag;
		using iterator_category = std::input_iterator_tag;
		using value_type = std::expected<Document, JsonError>;
		using difference_type = std::ptrdiff_t;
		using pointer = value_type const *;
		using reference = value_type const &;

	private:
		std::string_view remaining_;
		JsonParseOptions opts_;
		std::optional<value_type> cache_;
		void advance_one() noexcept;

		friend class NdjsonRange;
		Iterator(std::string_view remaining, JsonParseOptions const &opts) noexcept;

	public:
		[[nodiscard]] reference operator *() const noexcept;
		[[nodiscard]] pointer operator ->() const noexcept;
		Iterator &operator ++() noexcept;
		void operator ++(int) noexcept;
		[[nodiscard]] bool operator ==(std::default_sentinel_t) const noexcept;
	};
	[[nodiscard]] Iterator begin() const noexcept;
	[[nodiscard]] std::default_sentinel_t end() const noexcept;
};

} // namespace conflux::json

template<>
inline constexpr bool std::ranges::enable_borrowed_range<conflux::json::NdjsonRange> = true;

namespace conflux::json {

static_assert(std::ranges::borrowed_range<NdjsonRange>);
export class JsonAccumulator {
	std::string buf_;
	JsonParseOptions opts_;

public:
	explicit JsonAccumulator(JsonParseOptions const &opts = {}) noexcept;
	[[nodiscard]] std::expected<void, JsonError> feed(std::string_view chunk);
	[[nodiscard]] std::expected<void, JsonError> feed(std::span<std::byte const> chunk);
	[[nodiscard]] std::expected<Document, JsonError> finish();
	void reset() noexcept;
	[[nodiscard]] std::size_t buffered_bytes() const noexcept;
};
// (reflect codec moved to src/json_reflect.cxx — separate module conflux.json.reflect)

} // namespace conflux::json
