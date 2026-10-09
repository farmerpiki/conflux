export module conflux.json:codec_encode;
import std;
import std.compat;
import conflux.types;
import :api;
import :codec_core;

namespace conflux::json {

// ---------------------------------------------------------------------------
// Generic builder methods — defined after codec specializations
// ---------------------------------------------------------------------------

template<class T>
	requires has_json_codec<T>
std::expected<void, JsonError> ArrayBuilder::append(
	T const &value) {
	if (!arr_check_active(frame_)) {
		return std::unexpected(
			JsonError{
				.stage = JsonStage::build,
				.code = JsonIssueCode::constraint_violation,
				.message = frame_.committed ? "ArrayBuilder already committed" : "child builder already active"});
	}
	auto *st = frame_.state;
	auto node_or = detail::encode_into<T>(st, value);
	if (!node_or) {
		return std::unexpected(std::move(node_or).error());
	}
	frame_.local_children.push_back(*node_or);
	return {};
}
template<class T>
	requires has_json_codec<T>
std::expected<void, JsonError> ObjectBuilder::insert(
	std::string_view name,
	T const &value) {
	if (auto ok = check_can_insert(); !ok) {
		return ok;
	}
	// Spec: duplicate-name rejection happens before dispatching to JsonCodec<T>::encode.
	if (frame_.has_member(name)) {
		return std::unexpected(
			JsonError{
				.stage = JsonStage::build,
				.code = JsonIssueCode::duplicate_member,
				.member_name = std::string{name},
				.message = std::format("duplicate member: {}", name)});
	}
	auto *st = frame_.state;
	auto node_or = detail::encode_into<T>(st, value);
	if (!node_or) {
		return std::unexpected(std::move(node_or).error());
	}
	return do_insert_node(name, *node_or);
}
namespace detail {

// Encode dispatch: mirrors the decode<T> dispatch logic.
template<class T>
std::expected<void, JsonError> encode_dispatch(
	ValueBuilder &b,
	T const &value) {
	if constexpr (has_codec_spec<T>::value) {
		return JsonCodec<T>::encode(b, value);
	} else if constexpr (has_members_spec<T>::value) {
		auto obj_res = b.begin_object();
		if (!obj_res) {
			return std::unexpected(std::move(obj_res).error());
		}
		auto &obj = *obj_res;
		auto const members = conflux::json::JsonMembers<T>::members();
		bool ok = true;
		JsonError first_err;
		apply(
			[&](auto const &...ms) {
				(([&](auto const &entry) {
					 if (!ok) {
						 return;
					 }
					 auto const &m = jm_member(entry);
					 using M = std::remove_cvref_t<decltype(value.*m.pointer)>;
					 auto res = obj.template insert<M>(m.name, value.*m.pointer);
					 if (!res) {
						 ok = false;
						 first_err = std::move(res).error();
					 }
				 })(ms),
				 ...);
			},
			members);
		if (!ok) {
			return std::unexpected(std::move(first_err));
		}
		std::move(obj).commit();
		return {};
	} else {
		static_assert(false, "No JsonCodec<T> or conflux::json::JsonMembers<T> found for T");
	}
}

} // namespace detail
template<class T>
	requires has_json_codec<T>
std::expected<void, JsonError> ValueBuilder::set(
	T const &value) {
	if (auto ok = check_can_set(); !ok) {
		return ok;
	}
	return detail::encode_dispatch<T>(*this, value);
}

namespace detail {

template<class Out>
void direct_append_u_escape(
	Out &out,
	std::uint32_t cp) {
	static constexpr std::array<char, 16> kHex =
		{'0', '1', '2', '3', '4', '5', '6', '7', '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};
	out += "\\u";
	out += kHex[(cp >> 12U) & 0x0FU];
	out += kHex[(cp >> 8U) & 0x0FU];
	out += kHex[(cp >> 4U) & 0x0FU];
	out += kHex[cp & 0x0FU];
}

template<class Out>
void direct_dump_string(
	Out &out,
	std::string_view sv,
	bool ascii_only) {
	out += '"';
	std::size_t run_start = 0;
	auto flush_run = [&](std::size_t end) {
		if (end > run_start) {
			out.append(sv.data() + run_start, end - run_start);
		}
	};
	for (std::size_t i = 0; i < sv.size();) {
		auto const c = static_cast<unsigned char>(sv[i]);
		if (c != '"' && c != '\\' && c >= 0x20U && (!ascii_only || c < 0x80U)) {
			++i;
			continue;
		}
		flush_run(i);
		switch (c) {
		case '"':
			out += "\\\"";
			++i;
			break;
		case '\\':
			out += "\\\\";
			++i;
			break;
		case '\b':
			out += "\\b";
			++i;
			break;
		case '\f':
			out += "\\f";
			++i;
			break;
		case '\n':
			out += "\\n";
			++i;
			break;
		case '\r':
			out += "\\r";
			++i;
			break;
		case '\t':
			out += "\\t";
			++i;
			break;
		default:
			if (c < 0x20U) {
				direct_append_u_escape(out, c);
				++i;
			} else if (ascii_only && c >= 0x80U) {
				std::uint32_t cp = 0;
				std::size_t seq = 0;
				if (c < 0xE0U) {
					cp = c & 0x1FU;
					seq = 2;
				} else if (c < 0xF0U) {
					cp = c & 0x0FU;
					seq = 3;
				} else {
					cp = c & 0x07U;
					seq = 4;
				}
				for (std::size_t k = 1; k < seq && i + k < sv.size(); ++k) {
					cp = (cp << 6U) | (static_cast<unsigned char>(sv[i + k]) & 0x3FU);
				}
				i += std::min(seq, sv.size() - i);
				if (cp < 0x10000U) {
					direct_append_u_escape(out, cp);
				} else {
					cp -= 0x10000U;
					direct_append_u_escape(out, 0xD800U | (cp >> 10U));
					direct_append_u_escape(out, 0xDC00U | (cp & 0x3FFU));
				}
			}
		}
		run_start = i;
	}
	flush_run(sv.size());
	out += '"';
}

template<class Out>
void direct_indent(
	Out &out,
	JsonDumpOptions const &opts,
	unsigned depth) {
	if (!opts.pretty) {
		return;
	}
	out += '\n';
	out.append(static_cast<std::size_t>(depth) * opts.indent, opts.indent_char);
}

template<class Out, class T>
std::expected<void, JsonError>
direct_write_value(Out &out, T const &value, JsonDumpOptions const &opts, unsigned depth);

template<class Out, class T>
std::expected<void, JsonError> direct_write_array_like(
	Out &out,
	T const &value,
	JsonDumpOptions const &opts,
	unsigned depth) {
	out += '[';
	bool first = true;
	for (auto const &elem: value) {
		if (!first) {
			out += ',';
		}
		if (opts.pretty) {
			direct_indent(out, opts, depth + 1);
		}
		if (auto ok = direct_write_value(out, elem, opts, depth + 1); !ok) {
			return ok;
		}
		first = false;
	}
	if (opts.pretty && !first) {
		direct_indent(out, opts, depth);
	}
	out += ']';
	return {};
}

template<class Out, class Tuple, std::size_t... Is>
std::expected<void, JsonError> direct_write_tuple_impl(
	Out &out,
	Tuple const &value,
	JsonDumpOptions const &opts,
	unsigned depth,
	std::index_sequence<Is...>) {
	out += '[';
	bool ok = true;
	bool first = true;
	JsonError first_err;
	(([&]<std::size_t I>() {
		 if (!ok) {
			 return;
		 }
		 if (!first) {
			 out += ',';
		 }
		 if (opts.pretty) {
			 direct_indent(out, opts, depth + 1);
		 }
		 if (auto res = direct_write_value(out, get<I>(value), opts, depth + 1); !res) {
			 ok = false;
			 first_err = std::move(res).error();
			 return;
		 }
		 first = false;
	 }.template operator ()<Is>()),
	 ...);
	if (!ok) {
		return std::unexpected(std::move(first_err));
	}
	if (opts.pretty && !first) {
		direct_indent(out, opts, depth);
	}
	out += ']';
	return {};
}

template<class Out, class Tuple>
std::expected<void, JsonError> direct_write_tuple_like(
	Out &out,
	Tuple const &value,
	JsonDumpOptions const &opts,
	unsigned depth) {
	using TupleRaw = std::remove_cvref_t<Tuple>;
	return direct_write_tuple_impl(out, value, opts, depth, std::make_index_sequence<std::tuple_size_v<TupleRaw>>{});
}

template<class Out, class Map>
std::expected<void, JsonError> direct_write_map_like(
	Out &out,
	Map const &value,
	JsonDumpOptions const &opts,
	unsigned depth) {
	if (opts.sort_object_keys) {
		return std::unexpected(
			JsonError{
				.stage = JsonStage::dump,
				.code = JsonIssueCode::invalid_value,
				.message = "direct writer does not support sort_object_keys"});
	}
	out += '{';
	bool first = true;
	for (auto const &[key, val]: value) {
		if (!first) {
			out += ',';
		}
		if (opts.pretty) {
			direct_indent(out, opts, depth + 1);
		}
		direct_dump_string(out, key, opts.ascii_only);
		out += opts.pretty ? ": " : ":";
		if (auto res = direct_write_value(out, val, opts, depth + 1); !res) {
			auto err = std::move(res).error();
			err.member_name = key;
			return std::unexpected(std::move(err));
		}
		first = false;
	}
	if (opts.pretty && !first) {
		direct_indent(out, opts, depth);
	}
	out += '}';
	return {};
}

template<class Out, class T>
std::expected<void, JsonError> direct_write_members(
	Out &out,
	T const &value,
	JsonDumpOptions const &opts,
	unsigned depth) {
	if (auto duplicate = json_members_duplicate_name<T>(); duplicate) {
		return std::unexpected(duplicate_member_error(JsonStage::dump, *duplicate));
	}
	if (opts.sort_object_keys) {
		return std::unexpected(
			JsonError{
				.stage = JsonStage::dump,
				.code = JsonIssueCode::invalid_value,
				.message = "direct writer does not support sort_object_keys"});
	}
	out += '{';
	auto const members = conflux::json::JsonMembers<T>::members();
	bool ok = true;
	bool first = true;
	JsonError first_err;
	apply(
		[&](auto const &...entries) {
			(([&](auto const &entry) {
				 if (!ok) {
					 return;
				 }
				 auto const &m = jm_member(entry);
				 if (!first) {
					 out += ',';
				 }
				 if (opts.pretty) {
					 direct_indent(out, opts, depth + 1);
				 }
				 direct_dump_string(out, m.name, opts.ascii_only);
				 out += opts.pretty ? ": " : ":";
				 if (auto res = direct_write_value(out, value.*m.pointer, opts, depth + 1); !res) {
					 ok = false;
					 first_err = std::move(res).error();
					 first_err.member_name = std::string{m.name};
					 return;
				 }
				 first = false;
			 })(entries),
			 ...);
		},
		members);
	if (!ok) {
		return std::unexpected(std::move(first_err));
	}
	if (opts.pretty && !first) {
		direct_indent(out, opts, depth);
	}
	out += '}';
	return {};
}

template<class Out, class T>
std::expected<void, JsonError> direct_write_value(
	Out &out,
	T const &value,
	JsonDumpOptions const &opts,
	unsigned depth) {
	using Raw = std::remove_cvref_t<T>;
	if (opts.truncate_depth && static_cast<std::size_t>(depth) > *opts.truncate_depth) {
		out += "null";
		return {};
	}
	if (depth > kRecursiveDepthCeiling) {
		return std::unexpected(
			JsonError{
				.stage = JsonStage::dump,
				.code = JsonIssueCode::nesting_too_deep,
				.message = "JSON direct encoding depth limit exceeded"});
	}
	if constexpr (std::same_as<Raw, bool>) {
		out += value ? "true" : "false";
		return {};
	} else if constexpr (is_basic_string_of_char_v<Raw>) {
		direct_dump_string(out, std::string_view{value.data(), value.size()}, opts.ascii_only);
		return {};
	} else if constexpr (std::same_as<Raw, std::string_view>) {
		direct_dump_string(out, value, opts.ascii_only);
		return {};
	} else if constexpr ((std::integral<Raw> && !std::same_as<Raw, bool>) || std::floating_point<Raw>) {
		if constexpr (std::floating_point<Raw>) {
			if (!std::isfinite(value)) {
				return std::unexpected(
					JsonError{
						.stage = JsonStage::dump,
						.code = JsonIssueCode::number_out_of_range,
						.message = "direct writer requires finite number"});
			}
		}
		std::array<char, 64> buf{};
		auto *first = buf.data();
		auto *last = buf.data() + buf.size();
		auto [ptr, ec] = std::to_chars(first, last, value);
		if (ec != std::errc{}) {
			return std::unexpected(
				JsonError{
					.stage = JsonStage::dump,
					.code = JsonIssueCode::invalid_number,
					.message = "number formatting failed"});
		}
		out.append(first, static_cast<std::size_t>(ptr - first));
		return {};
	} else if constexpr (is_optional<Raw>::value) {
		if (!value) {
			out += "null";
			return {};
		}
		return direct_write_value(out, *value, opts, depth);
	} else if constexpr (is_nullable_type<Raw>::value) {
		if (!value.has_value()) {
			out += "null";
			return {};
		}
		return direct_write_value(out, value.value(), opts, depth);
	} else if constexpr (is_vector_of_v<Raw> || is_std_array_v<Raw>) {
		return direct_write_array_like(out, value, opts, depth);
	} else if constexpr (is_pair_v<Raw> || is_tuple_of_v<Raw>) {
		return direct_write_tuple_like(out, value, opts, depth);
	} else if constexpr (is_map_type_v<Raw> || is_unordered_map_type_v<Raw>) {
		return direct_write_map_like(out, value, opts, depth);
	} else if constexpr (has_members_spec<Raw>::value && !has_codec_spec<Raw>::value) {
		return direct_write_members(out, value, opts, depth);
	} else if constexpr (has_codec_spec<Raw>::value) {
		auto builder = value_builder();
		auto encoded = encode_dispatch<Raw>(builder, value);
		if (!encoded) {
			return std::unexpected(std::move(encoded).error());
		}
		auto doc = std::move(builder).finish();
		if (!doc) {
			return std::unexpected(std::move(doc).error());
		}
		auto relative_opts = opts;
		if (relative_opts.truncate_depth) {
			*relative_opts.truncate_depth -= depth;
		}
		auto dumped = doc->dump(relative_opts);
		if (!dumped) {
			return std::unexpected(std::move(dumped).error());
		}
		std::size_t start = 0;
		if (opts.pretty && depth != 0) {
			for (std::size_t end = dumped->find('\n'); end != std::string::npos; end = dumped->find('\n', start)) {
				++end;
				if (opts.indent_char == '\n') {
					while (end < dumped->size() && (*dumped)[end] == '\n') {
						++end;
					}
				}
				out.append(dumped->data() + start, end - start);
				out.append(static_cast<std::size_t>(depth) * opts.indent, opts.indent_char);
				start = end;
			}
		}
		out.append(dumped->data() + start, dumped->size() - start);
		return {};
	} else {
		static_assert(!std::same_as<Raw, Raw>, "No direct JSON writer support for type");
	}
}

template<class T>
[[nodiscard]] std::size_t direct_members_reserve_hint(
	JsonDumpOptions const &opts) {
	auto const members = conflux::json::JsonMembers<T>::members();
	using MembersTuple = std::remove_cvref_t<decltype(members)>;
	constexpr std::size_t kMemberCount = std::tuple_size_v<MembersTuple>;
	std::size_t name_bytes = 0;
	apply([&](auto const &...entries) { ((name_bytes += jm_member(entries).name.size()), ...); }, members);
	std::size_t hint = 2 + name_bytes;
	if constexpr (kMemberCount > 0) {
		hint += kMemberCount * 20U;
		hint += kMemberCount - 1U;
		if (opts.pretty) {
			hint += kMemberCount * (static_cast<std::size_t>(opts.indent) + 2U);
		}
	}
	return hint;
}

template<class Map>
[[nodiscard]] std::size_t direct_map_reserve_hint(
	Map const &value,
	JsonDumpOptions const &opts) {
	std::size_t hint = 2;
	for (auto const &[key, unused]: value) {
		(void)unused;
		hint += key.size() + 20U;
	}
	if (!value.empty()) {
		hint += value.size() - 1U;
		if (opts.pretty) {
			hint += value.size() * (static_cast<std::size_t>(opts.indent) + 3U);
		}
	}
	return hint;
}

template<class Seq>
[[nodiscard]] std::size_t direct_sequence_reserve_hint(
	Seq const &value,
	JsonDumpOptions const &opts) {
	std::size_t const count = value.size();
	std::size_t hint = 2 + count * 16U;
	if (count > 0) {
		hint += count - 1U;
		if (opts.pretty) {
			hint += count * (static_cast<std::size_t>(opts.indent) + 1U);
		}
	}
	return hint;
}

template<class T>
[[nodiscard]] std::size_t direct_root_reserve_hint(
	T const &value,
	JsonDumpOptions const &opts) {
	using Raw = std::remove_cvref_t<T>;
	if constexpr (has_members_spec<Raw>::value) {
		return direct_members_reserve_hint<Raw>(opts);
	} else if constexpr (is_map_type_v<Raw> || is_unordered_map_type_v<Raw>) {
		return direct_map_reserve_hint(value, opts);
	} else if constexpr (is_vector_of_v<Raw> || is_std_array_v<Raw>) {
		return direct_sequence_reserve_hint(value, opts);
	} else if constexpr (is_pair_v<Raw>) {
		return 34U + (opts.pretty ? static_cast<std::size_t>(opts.indent) * 2U + 2U : 0U);
	} else if constexpr (is_tuple_of_v<Raw>) {
		return 2U + std::tuple_size_v<Raw> * (16U + (opts.pretty ? static_cast<std::size_t>(opts.indent) + 1U : 0U));
	} else if constexpr (is_basic_string_of_char_v<Raw> || std::same_as<Raw, std::string_view>) {
		return value.size() + 2U;
	} else {
		return 64U;
	}
}

template<class Sink>
class DirectChunkSink {
	static constexpr std::size_t kInlineCapacity = 1024;
	std::remove_reference_t<Sink> *sink_{};
	std::array<char, kInlineCapacity> buffer_{};
	std::size_t used_{};

	void emit_direct(
		std::string_view chunk) {
		if (!chunk.empty()) {
			std::invoke(*sink_, chunk);
		}
	}

	void emit(
		std::string_view chunk) {
		if (chunk.empty()) {
			return;
		}
		if (chunk.size() >= buffer_.size()) {
			flush();
			emit_direct(chunk);
			return;
		}
		if (chunk.size() > buffer_.size() - used_) {
			flush();
		}
		std::ranges::copy(chunk, buffer_.data() + used_);
		used_ += chunk.size();
	}

public:
	explicit DirectChunkSink(
		Sink &sink) noexcept
		: sink_{std::addressof(sink)} {}

	void flush() {
		if (used_ == 0) {
			return;
		}
		emit_direct(std::string_view{buffer_.data(), used_});
		used_ = 0;
	}

	void operator +=(
		char c) {
		if (used_ == buffer_.size()) {
			flush();
		}
		buffer_[used_++] = c;
	}

	void operator +=(
		char const *text) {
		emit(text);
	}

	void append(
		char const *data,
		std::size_t size) {
		emit(std::string_view{data, size});
	}

	void append(
		std::size_t count,
		char ch) {
		while (count > 0) {
			if (used_ == buffer_.size()) {
				flush();
			}
			std::size_t const n = std::min(count, buffer_.size() - used_);
			std::ranges::fill_n(buffer_.data() + used_, static_cast<std::ptrdiff_t>(n), ch);
			used_ += n;
			count -= n;
		}
	}
};

} // namespace detail

export template<class T>
std::expected<void, JsonError> write_json_direct(
	std::string &out,
	T const &value,
	JsonDumpOptions const &opts) {
	using Raw = std::remove_cvref_t<T>;
	if constexpr (JsonDirectWritable<Raw>) {
		return detail::direct_write_value(out, value, opts, 0);
	} else {
		static_assert(!std::same_as<Raw, Raw>, "No direct JSON writer support for type");
	}
}

export template<class T>
std::expected<std::string, JsonError> dump_direct(
	T const &value,
	JsonDumpOptions const &opts) {
	std::string out;
	using Raw = std::remove_cvref_t<T>;
	if constexpr (JsonDirectWritable<Raw>) {
		out.reserve(detail::direct_root_reserve_hint<Raw>(value, opts));
	}
	if (auto ok = write_json_direct(out, value, opts); !ok) {
		return std::unexpected(std::move(ok).error());
	}
	return out;
}

export template<class T, class Sink>
std::expected<void, JsonError> write_json_direct_to(
	T const &value,
	JsonDumpOptions const &opts,
	Sink &&sink) {
	using Raw = std::remove_cvref_t<T>;
	if constexpr (JsonDirectWritable<Raw>) {
		detail::DirectChunkSink<Sink> out{sink};
		auto written = detail::direct_write_value(out, value, opts, 0);
		out.flush();
		if (!written) {
			return written;
		}
		return {};
	} else {
		static_assert(!std::same_as<Raw, Raw>, "No direct JSON writer support for type");
	}
}

} // namespace conflux::json
