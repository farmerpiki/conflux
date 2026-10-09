export module conflux.json:codec_reader;
import std;
import std.compat;
import conflux.types;
import :api;
import :codec_core;

namespace conflux::json {

// ---------------------------------------------------------------------------
// JsonReader-based decode
// ---------------------------------------------------------------------------

namespace detail {

template<ParseMode Mode>
[[nodiscard]] inline std::expected<void, JsonError> skip_remaining_reader(
	JsonReader &r,
	JsonReader::Event ev) {
	return r.skip_remaining_value_impl<Mode>(ev);
}

template<ParseMode Mode, class Vector>
[[nodiscard]] inline std::expected<void, JsonError> reserve_vector_from_remaining_array(
	Vector &out,
	JsonReader &reader) {
	auto count = reader.count_remaining_array_elements_impl<Mode>();
	if (!count) {
		return std::unexpected(std::move(count).error());
	}
	out.reserve(*count);
	return {};
}

template<ParseMode Mode, class Map>
[[nodiscard]] inline std::expected<void, JsonError> reserve_map_from_remaining_object(
	Map &out,
	JsonReader &reader) {
	if constexpr (requires(Map &m, std::size_t n) { m.reserve(n); }) {
		auto count = reader.count_remaining_object_members_impl<Mode>();
		if (!count) {
			return std::unexpected(std::move(count).error());
		}
		out.reserve(*count);
	}
	return {};
}

template<ParseMode Mode, class T>
std::expected<T, JsonError>
decode_from_event(JsonReader &r, JsonReader::Event ev, JsonDecodeOptions const &opts, JsonDecodeScratch *scratch);
template<ParseMode Mode, class T>
std::expected<T, JsonError> decode_from_event(
	JsonReader &r,
	JsonReader::Event ev,
	JsonDecodeOptions const &opts) {
	JsonDecodeScratch scratch;
	return decode_from_event<Mode, T>(r, ev, opts, &scratch);
}

[[nodiscard]] inline std::expected<std::string_view, JsonError> key_view_from_token(
	JsonStringToken const &token,
	JsonDecodeScratch &scratch) {
	if (auto borrowed = token.unescaped_borrow()) {
		return *borrowed;
	}
	auto const needed = token.max_decoded_size();
	if (needed <= scratch.key_inline.size()) {
		return token.decode_into(std::span<char>{scratch.key_inline.data(), scratch.key_inline.size()});
	}
	scratch.key_overflow.resize(needed);
	return token.decode_into(std::span<char>{scratch.key_overflow.data(), scratch.key_overflow.size()});
}

template<class String>
[[nodiscard]] inline std::expected<void, JsonError>
decode_string_into(String &out, JsonStringToken const &token, JsonDecodeScratch *scratch = nullptr);

template<class String>
[[nodiscard]] inline std::expected<String, JsonError> string_from_token(
	JsonStringToken const &token,
	JsonDecodeScratch *scratch = nullptr) {
	String out;
	if (auto ok = decode_string_into(out, token, scratch); !ok) {
		return std::unexpected(std::move(ok).error());
	}
	return out;
}

[[nodiscard]] inline bool found_bit_is_set(
	std::uint64_t inline_bits,
	std::span<std::uint64_t const> overflow_bits,
	std::size_t idx) noexcept {
	if (idx < 64) {
		return (inline_bits & (std::uint64_t{1} << idx)) != 0;
	}
	auto const word = idx / 64;
	auto const bit = idx % 64;
	return word < overflow_bits.size() && (overflow_bits[word] & (std::uint64_t{1} << bit)) != 0;
}

inline void set_found_bit(
	std::uint64_t &inline_bits,
	std::pmr::vector<std::uint64_t> &overflow_bits,
	std::size_t member_count,
	std::size_t idx) {
	if (member_count <= 64) {
		inline_bits |= std::uint64_t{1} << idx;
		return;
	}
	auto const words = (member_count + 63) / 64;
	if (overflow_bits.size() < words) {
		overflow_bits.assign(words, 0);
	}
	auto const word = idx / 64;
	auto const bit = idx % 64;
	overflow_bits[word] |= std::uint64_t{1} << bit;
}

struct JsonPresenceBits {
	static constexpr std::size_t kInlineWords = 4;
	std::array<std::uint64_t, kInlineWords> inline_words{};
	std::pmr::vector<std::uint64_t> overflow;
	std::size_t word_count{};

	explicit JsonPresenceBits(
		std::pmr::memory_resource *resource)
		: overflow{resource != nullptr ? resource : std::pmr::get_default_resource()} {}

	void reset(
		std::size_t member_count) {
		word_count = (member_count + 63U) / 64U;
		if (word_count <= kInlineWords) {
			std::ranges::fill(inline_words, 0);
			overflow.clear();
		} else {
			overflow.assign(word_count, 0);
		}
	}

	[[nodiscard]] bool test(
		std::size_t idx) const noexcept {
		auto const word = idx / 64U;
		auto const bit = idx % 64U;
		if (word_count <= kInlineWords) {
			return (inline_words[word] & (std::uint64_t{1} << bit)) != 0;
		}
		return word < overflow.size() && (overflow[word] & (std::uint64_t{1} << bit)) != 0;
	}

	void set(
		std::size_t idx) {
		auto const word = idx / 64U;
		auto const bit = idx % 64U;
		if (word_count <= kInlineWords) {
			inline_words[word] |= std::uint64_t{1} << bit;
			return;
		}
		overflow[word] |= std::uint64_t{1} << bit;
	}
};

struct JsonInlinePresenceBits {
	std::uint64_t bits{};

	explicit JsonInlinePresenceBits(
		std::pmr::memory_resource *) noexcept {}

	void reset(
		std::size_t) noexcept {
		bits = 0;
	}

	[[nodiscard]] bool test(
		std::size_t idx) const noexcept {
		return (bits & (std::uint64_t{1} << idx)) != 0;
	}

	void set(
		std::size_t idx) noexcept {
		bits |= std::uint64_t{1} << idx;
	}
};

template<class String>
[[nodiscard]] inline std::expected<void, JsonError> decode_string_into(
	String &out,
	JsonStringToken const &token,
	JsonDecodeScratch *scratch) {
	if (auto borrowed = token.unescaped_borrow()) {
		out.assign(borrowed->data(), borrowed->size());
		return {};
	}
	std::size_t const needed = token.max_decoded_size();
	if (scratch != nullptr && needed <= scratch->string_inline.size()) {
		auto res = token.decode_into(std::span<char>{scratch->string_inline.data(), scratch->string_inline.size()});
		if (!res) {
			out.clear();
			return std::unexpected(std::move(res).error());
		}
		out.assign(res->data(), res->size());
		return {};
	}
	out.clear();
	out.resize(needed);
	auto res = token.decode_into(std::span<char>{out.data(), out.size()});
	if (!res) {
		out.clear();
		return std::unexpected(std::move(res).error());
	}
	out.resize(res->size());
	return {};
}

template<ParseMode Mode, class T>
std::expected<void, JsonError>
decode_into(T &out, JsonReader &r, JsonReader::Event ev, JsonDecodeOptions const &opts, JsonDecodeScratch *scratch);

template<ParseMode Mode, class T>
std::expected<T, JsonError>
decode_from_event(JsonReader &r, JsonReader::Event ev, JsonDecodeOptions const &opts, JsonDecodeScratch *scratch);

template<ParseMode Mode, class T>
[[nodiscard]] std::expected<T, JsonError> decode_scalar_from_event(
	JsonReader &r,
	JsonReader::Event ev,
	JsonDecodeScratch *scratch) {
	using Ev = JsonReader::Event;
	if constexpr (std::same_as<T, bool>) {
		if (ev != Ev::bool_value) {
			return std::unexpected(
				JsonError{
					.stage = JsonStage::decode,
					.code = JsonIssueCode::wrong_kind,
					.message = "std::expected bool"});
		}
		return r.bool_val();
	} else if constexpr ((std::integral<T> && !std::same_as<T, bool>) || std::floating_point<T>) {
		if (ev != Ev::number_value) {
			return std::unexpected(
				JsonError{
					.stage = JsonStage::decode,
					.code = JsonIssueCode::wrong_kind,
					.message = "std::expected number"});
		}
		return r.number_val().template get_as<T>();
	} else if constexpr (is_basic_string_of_char_v<T>) {
		if (ev != Ev::string_value) {
			return std::unexpected(
				JsonError{
					.stage = JsonStage::decode,
					.code = JsonIssueCode::wrong_kind,
					.message = "std::expected string"});
		}
		return string_from_token<T>(r.string_token(), scratch);
	}
}

template<ParseMode Mode, class T>
[[nodiscard]] std::expected<void, JsonError> decode_scalar_into(
	T &out,
	JsonReader &r,
	JsonReader::Event ev,
	JsonDecodeScratch *scratch) {
	using Ev = JsonReader::Event;
	if constexpr (std::same_as<T, bool>) {
		if (ev != Ev::bool_value) {
			return std::unexpected(
				JsonError{
					.stage = JsonStage::decode,
					.code = JsonIssueCode::wrong_kind,
					.message = "std::expected bool"});
		}
		out = r.bool_val();
		return {};
	} else if constexpr ((std::integral<T> && !std::same_as<T, bool>) || std::floating_point<T>) {
		if (ev != Ev::number_value) {
			return std::unexpected(
				JsonError{
					.stage = JsonStage::decode,
					.code = JsonIssueCode::wrong_kind,
					.message = "std::expected number"});
		}
		auto value = r.number_val().template get_as<T>();
		if (!value) {
			return std::unexpected(std::move(value).error());
		}
		out = *value;
		return {};
	} else if constexpr (is_basic_string_of_char_v<T>) {
		if (ev != Ev::string_value) {
			return std::unexpected(
				JsonError{
					.stage = JsonStage::decode,
					.code = JsonIssueCode::wrong_kind,
					.message = "std::expected string"});
		}
		return decode_string_into(out, r.string_token(), scratch);
	}
}

template<ParseMode Mode, class T>
[[nodiscard]] std::expected<T, JsonError> decode_optional_like_from_event(
	JsonReader &r,
	JsonReader::Event ev,
	JsonDecodeOptions const &opts,
	JsonDecodeScratch *scratch) {
	using Ev = JsonReader::Event;
	if constexpr (is_optional<T>::value) {
		using Inner = typename T::value_type;
		if (ev == Ev::null_value) {
			return T{};
		}
		auto v = decode_from_event<Mode, Inner>(r, ev, opts, scratch);
		if (!v) {
			return std::unexpected(std::move(v).error());
		}
		return T{std::move(*v)};
	} else if constexpr (is_nullable_type<T>::value) {
		if (ev == Ev::null_value) {
			return T{};
		}
		using Inner = nullable_inner_t<T>;
		auto v = decode_from_event<Mode, Inner>(r, ev, opts, scratch);
		if (!v) {
			return std::unexpected(std::move(v).error());
		}
		return T{std::move(*v)};
	}
}

template<ParseMode Mode, class T>
[[nodiscard]] std::expected<void, JsonError> decode_optional_like_into(
	T &out,
	JsonReader &r,
	JsonReader::Event ev,
	JsonDecodeOptions const &opts,
	JsonDecodeScratch *scratch) {
	using Ev = JsonReader::Event;
	if constexpr (is_optional<T>::value) {
		using Inner = typename T::value_type;
		if (ev == Ev::null_value) {
			out.reset();
			return {};
		}
		if constexpr (std::default_initializable<Inner>) {
			out.emplace();
			auto ok = decode_into<Mode, Inner>(*out, r, ev, opts, scratch);
			if (!ok) {
				out.reset();
				return std::unexpected(std::move(ok).error());
			}
			return {};
		} else {
			auto decoded = decode_from_event<Mode, Inner>(r, ev, opts, scratch);
			if (!decoded) {
				out.reset();
				return std::unexpected(std::move(decoded).error());
			}
			out.emplace(std::move(*decoded));
			return {};
		}
	} else if constexpr (is_nullable_type<T>::value) {
		using Inner = nullable_inner_t<T>;
		if (ev == Ev::null_value) {
			out = T{};
			return {};
		}
		if constexpr (std::default_initializable<Inner>) {
			Inner value{};
			auto ok = decode_into<Mode, Inner>(value, r, ev, opts, scratch);
			if (!ok) {
				out = T{};
				return std::unexpected(std::move(ok).error());
			}
			out = T{std::move(value)};
			return {};
		} else {
			auto decoded = decode_from_event<Mode, Inner>(r, ev, opts, scratch);
			if (!decoded) {
				out = T{};
				return std::unexpected(std::move(decoded).error());
			}
			out = T{std::move(*decoded)};
			return {};
		}
	}
}

template<ParseMode Mode, class T>
[[nodiscard]] std::expected<T, JsonError> decode_sequence_from_event(
	JsonReader &r,
	JsonReader::Event ev,
	JsonDecodeOptions const &opts,
	JsonDecodeScratch *scratch) {
	using Ev = JsonReader::Event;
	if constexpr (is_vector_of_v<T>) {
		using E = typename T::value_type;
		if (ev != Ev::begin_array) {
			return std::unexpected(
				JsonError{
					.stage = JsonStage::decode,
					.code = JsonIssueCode::wrong_kind,
					.message = "std::expected array"});
		}
		T result;
		if constexpr (std::floating_point<E>) {
			if (auto decoded = r.decode_floating_array_into<Mode>(result); !decoded) {
				return std::unexpected(std::move(decoded).error());
			}
			return result;
		} else if constexpr (std::integral<E> && !std::same_as<E, bool>) {
			if (auto decoded = r.decode_integral_array_into<Mode>(result); !decoded) {
				return std::unexpected(std::move(decoded).error());
			}
			return result;
		} else if constexpr (is_basic_string_of_char_v<E>) {
			JsonDecodeScratch local_scratch;
			JsonDecodeScratch &decode_scratch = scratch != nullptr ? *scratch : local_scratch;
			if (auto decoded = r.decode_string_array_into<Mode>(result, decode_scratch); !decoded) {
				return std::unexpected(std::move(decoded).error());
			}
			return result;
		} else if constexpr (is_fixed_numeric_array_v<E>) {
			if (auto decoded = r.decode_fixed_numeric_array_vector_into<Mode>(result); !decoded) {
				return std::unexpected(std::move(decoded).error());
			}
			return result;
		}
		if (auto reserved = reserve_vector_from_remaining_array<Mode>(result, r); !reserved) {
			return std::unexpected(std::move(reserved).error());
		}
		while (true) {
			auto ne = r.next_impl<Mode>();
			if (!ne) {
				return std::unexpected(std::move(ne).error());
			}
			if (!*ne) {
				return std::unexpected(
					JsonError{
						.stage = JsonStage::decode,
						.code = JsonIssueCode::unexpected_eof,
						.message = "EOF in array"});
			}
			if (**ne == Ev::end_array) {
				return result;
			}
			if constexpr (std::default_initializable<E>) {
				auto &slot = result.emplace_back();
				auto decoded = decode_into<Mode, E>(slot, r, **ne, opts, scratch);
				if (!decoded) {
					return std::unexpected(std::move(decoded).error());
				}
			} else {
				auto elem = decode_from_event<Mode, E>(r, **ne, opts, scratch);
				if (!elem) {
					return std::unexpected(std::move(elem).error());
				}
				result.push_back(std::move(*elem));
			}
		}
	} else if constexpr (is_std_array_v<T>) {
		using E = typename T::value_type;
		constexpr std::size_t N = std::tuple_size_v<T>;
		if (ev != Ev::begin_array) {
			return std::unexpected(
				JsonError{
					.stage = JsonStage::decode,
					.code = JsonIssueCode::wrong_kind,
					.message = "std::expected array"});
		}
		T result;
		if constexpr (is_fixed_numeric_array_v<T>) {
			if (auto decoded = r.decode_fixed_numeric_array_into<Mode>(result); !decoded) {
				return std::unexpected(std::move(decoded).error());
			}
			return result;
		}
		for (std::size_t i = 0; i < N; ++i) {
			auto ne = r.next_impl<Mode>();
			if (!ne) {
				return std::unexpected(std::move(ne).error());
			}
			if (!*ne) {
				return std::unexpected(
					JsonError{
						.stage = JsonStage::decode,
						.code = JsonIssueCode::unexpected_eof,
						.message = "EOF in array"});
			}
			if (**ne == Ev::end_array) {
				return std::unexpected(
					JsonError{
						.stage = JsonStage::decode,
						.code = JsonIssueCode::invalid_value,
						.message = std::format("std::expected array of length {}", N)});
			}
			auto elem = decode_from_event<Mode, E>(r, **ne, opts, scratch);
			if (!elem) {
				return std::unexpected(std::move(elem).error());
			}
			// NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-A-index)
			result[i] = std::move(*elem);
		}
		auto ne = r.next_impl<Mode>();
		if (!ne) {
			return std::unexpected(std::move(ne).error());
		}
		if (!*ne || **ne != Ev::end_array) {
			return std::unexpected(
				JsonError{
					.stage = JsonStage::decode,
					.code = JsonIssueCode::invalid_value,
					.message = std::format("std::expected array of length {}", N)});
		}
		return result;
	}
}

template<ParseMode Mode, class T>
[[nodiscard]] std::expected<void, JsonError> decode_sequence_into(
	T &out,
	JsonReader &r,
	JsonReader::Event ev,
	JsonDecodeOptions const &opts,
	JsonDecodeScratch *scratch) {
	using Ev = JsonReader::Event;
	if constexpr (is_vector_of_v<T>) {
		using E = typename T::value_type;
		if (ev != Ev::begin_array) {
			return std::unexpected(
				JsonError{
					.stage = JsonStage::decode,
					.code = JsonIssueCode::wrong_kind,
					.message = "std::expected array"});
		}
		out.clear();
		if constexpr (std::floating_point<E>) {
			return r.decode_floating_array_into<Mode>(out);
		} else if constexpr (std::integral<E> && !std::same_as<E, bool>) {
			return r.decode_integral_array_into<Mode>(out);
		} else if constexpr (is_basic_string_of_char_v<E>) {
			JsonDecodeScratch local_scratch;
			JsonDecodeScratch &decode_scratch = scratch != nullptr ? *scratch : local_scratch;
			return r.decode_string_array_into<Mode>(out, decode_scratch);
		} else if constexpr (is_fixed_numeric_array_v<E>) {
			return r.decode_fixed_numeric_array_vector_into<Mode>(out);
		}
		if (auto reserved = reserve_vector_from_remaining_array<Mode>(out, r); !reserved) {
			return std::unexpected(std::move(reserved).error());
		}
		while (true) {
			auto ne = r.next_impl<Mode>();
			if (!ne) {
				return std::unexpected(std::move(ne).error());
			}
			if (!*ne) {
				return std::unexpected(
					JsonError{
						.stage = JsonStage::decode,
						.code = JsonIssueCode::unexpected_eof,
						.message = "EOF in array"});
			}
			if (**ne == Ev::end_array) {
				return {};
			}
			if constexpr (std::default_initializable<E>) {
				auto &slot = out.emplace_back();
				auto decoded = decode_into<Mode, E>(slot, r, **ne, opts, scratch);
				if (!decoded) {
					return std::unexpected(std::move(decoded).error());
				}
			} else {
				auto decoded = decode_from_event<Mode, E>(r, **ne, opts, scratch);
				if (!decoded) {
					return std::unexpected(std::move(decoded).error());
				}
				out.push_back(std::move(*decoded));
			}
		}
	} else if constexpr (is_std_array_v<T>) {
		using E = typename T::value_type;
		constexpr std::size_t N = std::tuple_size_v<T>;
		if (ev != Ev::begin_array) {
			return std::unexpected(
				JsonError{
					.stage = JsonStage::decode,
					.code = JsonIssueCode::wrong_kind,
					.message = "std::expected array"});
		}
		if constexpr (is_fixed_numeric_array_v<T>) {
			return r.decode_fixed_numeric_array_into<Mode>(out);
		}
		for (std::size_t i = 0; i < N; ++i) {
			auto ne = r.next_impl<Mode>();
			if (!ne) {
				return std::unexpected(std::move(ne).error());
			}
			if (!*ne) {
				return std::unexpected(
					JsonError{
						.stage = JsonStage::decode,
						.code = JsonIssueCode::unexpected_eof,
						.message = "EOF in array"});
			}
			if (**ne == Ev::end_array) {
				return std::unexpected(
					JsonError{
						.stage = JsonStage::decode,
						.code = JsonIssueCode::invalid_value,
						.message = std::format("std::expected array of length {}", N)});
			}
			auto decoded = decode_into<Mode, E>(out[i], r, **ne, opts, scratch);
			if (!decoded) {
				return std::unexpected(std::move(decoded).error());
			}
		}
		auto ne = r.next_impl<Mode>();
		if (!ne) {
			return std::unexpected(std::move(ne).error());
		}
		if (!*ne || **ne != Ev::end_array) {
			return std::unexpected(
				JsonError{
					.stage = JsonStage::decode,
					.code = JsonIssueCode::invalid_value,
					.message = std::format("std::expected array of length {}", N)});
		}
		return {};
	}
}

template<ParseMode Mode, class T>
[[nodiscard]] std::expected<T, JsonError> decode_tuple_like_from_event(
	JsonReader &r,
	JsonReader::Event ev,
	JsonDecodeOptions const &opts,
	JsonDecodeScratch *scratch) {
	using Ev = JsonReader::Event;
	if constexpr (is_pair_v<T>) {
		using FA = typename T::first_type;
		using FB = typename T::second_type;
		if (ev != Ev::begin_array) {
			return std::unexpected(
				JsonError{
					.stage = JsonStage::decode,
					.code = JsonIssueCode::wrong_kind,
					.message = "std::expected array"});
		}
		T result;
		{
			auto ne = r.next_impl<Mode>();
			if (!ne) {
				return std::unexpected(std::move(ne).error());
			}
			if (!*ne) {
				return std::unexpected(
					JsonError{
						.stage = JsonStage::decode,
						.code = JsonIssueCode::unexpected_eof,
						.message = "EOF in pair"});
			}
			auto v = decode_from_event<Mode, FA>(r, **ne, opts, scratch);
			if (!v) {
				return std::unexpected(std::move(v).error());
			}
			result.first = std::move(*v);
		}
		{
			auto ne = r.next_impl<Mode>();
			if (!ne) {
				return std::unexpected(std::move(ne).error());
			}
			if (!*ne) {
				return std::unexpected(
					JsonError{
						.stage = JsonStage::decode,
						.code = JsonIssueCode::unexpected_eof,
						.message = "EOF in pair"});
			}
			auto v = decode_from_event<Mode, FB>(r, **ne, opts, scratch);
			if (!v) {
				return std::unexpected(std::move(v).error());
			}
			result.second = std::move(*v);
		}
		{
			auto ne = r.next_impl<Mode>();
			if (!ne) {
				return std::unexpected(std::move(ne).error());
			}
			if (!*ne || **ne != Ev::end_array) {
				return std::unexpected(
					JsonError{
						.stage = JsonStage::decode,
						.code = JsonIssueCode::invalid_value,
						.message = "std::expected pair of length 2"});
			}
		}
		return result;
	} else if constexpr (is_tuple_of_v<T>) {
		if (ev != Ev::begin_array) {
			return std::unexpected(
				JsonError{
					.stage = JsonStage::decode,
					.code = JsonIssueCode::wrong_kind,
					.message = "std::expected array"});
		}
		T result;
		bool ok = true;
		JsonError first_err;
		constexpr std::size_t N = std::tuple_size_v<T>;
		[&]<std::size_t... Is>(std::index_sequence<Is...>) {
			(([&]() {
				 if (!ok) {
					 return;
				 }
				 auto ne = r.next_impl<Mode>();
				 if (!ne) {
					 ok = false;
					 first_err = std::move(ne).error();
					 return;
				 }
				 if (!*ne) {
					 ok = false;
					 first_err = JsonError{
						 .stage = JsonStage::decode,
						 .code = JsonIssueCode::unexpected_eof,
						 .message = "EOF in tuple"};
					 return;
				 }
				 if (**ne == Ev::end_array) {
					 ok = false;
					 first_err = JsonError{
						 .stage = JsonStage::decode,
						 .code = JsonIssueCode::invalid_value,
						 .message = std::format("std::expected tuple of length {}", N)};
					 return;
				 }
				 using E = std::tuple_element_t<Is, T>;
				 auto v = decode_from_event<Mode, E>(r, **ne, opts, scratch);
				 if (!v) {
					 ok = false;
					 first_err = std::move(v).error();
					 return;
				 }
				 get<Is>(result) = std::move(*v);
			 })(),
			 ...);
		}(std::make_index_sequence<N>{});
		if (!ok) {
			return std::unexpected(std::move(first_err));
		}
		auto ne = r.next_impl<Mode>();
		if (!ne) {
			return std::unexpected(std::move(ne).error());
		}
		if (!*ne || **ne != Ev::end_array) {
			return std::unexpected(
				JsonError{
					.stage = JsonStage::decode,
					.code = JsonIssueCode::invalid_value,
					.message = std::format("std::expected tuple of length {}", N)});
		}
		return result;
	}
}

template<ParseMode Mode, class T>
[[nodiscard]] std::expected<void, JsonError> decode_tuple_like_into(
	T &out,
	JsonReader &r,
	JsonReader::Event ev,
	JsonDecodeOptions const &opts,
	JsonDecodeScratch *scratch) {
	using Ev = JsonReader::Event;
	if constexpr (is_pair_v<T>) {
		using FA = typename T::first_type;
		using FB = typename T::second_type;
		if (ev != Ev::begin_array) {
			return std::unexpected(
				JsonError{
					.stage = JsonStage::decode,
					.code = JsonIssueCode::wrong_kind,
					.message = "std::expected array"});
		}
		{
			auto ne = r.next_impl<Mode>();
			if (!ne) {
				return std::unexpected(std::move(ne).error());
			}
			if (!*ne || **ne == Ev::end_array) {
				return std::unexpected(
					JsonError{
						.stage = JsonStage::decode,
						.code = JsonIssueCode::invalid_value,
						.message = "std::expected pair of length 2"});
			}
			auto decoded = decode_into<Mode, FA>(out.first, r, **ne, opts, scratch);
			if (!decoded) {
				return std::unexpected(std::move(decoded).error());
			}
		}
		{
			auto ne = r.next_impl<Mode>();
			if (!ne) {
				return std::unexpected(std::move(ne).error());
			}
			if (!*ne || **ne == Ev::end_array) {
				return std::unexpected(
					JsonError{
						.stage = JsonStage::decode,
						.code = JsonIssueCode::invalid_value,
						.message = "std::expected pair of length 2"});
			}
			auto decoded = decode_into<Mode, FB>(out.second, r, **ne, opts, scratch);
			if (!decoded) {
				return std::unexpected(std::move(decoded).error());
			}
		}
		auto ne = r.next_impl<Mode>();
		if (!ne) {
			return std::unexpected(std::move(ne).error());
		}
		if (!*ne || **ne != Ev::end_array) {
			return std::unexpected(
				JsonError{
					.stage = JsonStage::decode,
					.code = JsonIssueCode::invalid_value,
					.message = "std::expected pair of length 2"});
		}
		return {};
	} else if constexpr (is_tuple_of_v<T>) {
		if (ev != Ev::begin_array) {
			return std::unexpected(
				JsonError{
					.stage = JsonStage::decode,
					.code = JsonIssueCode::wrong_kind,
					.message = "std::expected array"});
		}
		bool ok = true;
		JsonError first_err;
		constexpr std::size_t N = std::tuple_size_v<T>;
		[&]<std::size_t... Is>(std::index_sequence<Is...>) {
			(([&]() {
				 if (!ok) {
					 return;
				 }
				 auto ne = r.next_impl<Mode>();
				 if (!ne) {
					 ok = false;
					 first_err = std::move(ne).error();
					 return;
				 }
				 if (!*ne || **ne == Ev::end_array) {
					 ok = false;
					 first_err = JsonError{
						 .stage = JsonStage::decode,
						 .code = JsonIssueCode::invalid_value,
						 .message = std::format("std::expected tuple of length {}", N)};
					 return;
				 }
				 using E = std::tuple_element_t<Is, T>;
				 auto decoded = decode_into<Mode, E>(get<Is>(out), r, **ne, opts, scratch);
				 if (!decoded) {
					 ok = false;
					 first_err = std::move(decoded).error();
				 }
			 })(),
			 ...);
		}(std::make_index_sequence<N>{});
		if (!ok) {
			return std::unexpected(std::move(first_err));
		}
		auto ne = r.next_impl<Mode>();
		if (!ne) {
			return std::unexpected(std::move(ne).error());
		}
		if (!*ne || **ne != Ev::end_array) {
			return std::unexpected(
				JsonError{
					.stage = JsonStage::decode,
					.code = JsonIssueCode::invalid_value,
					.message = std::format("std::expected tuple of length {}", N)});
		}
		return {};
	}
}

template<ParseMode Mode, class T>
std::expected<void, JsonError> decode_members_from_event_into(
	T &result,
	JsonReader &r,
	JsonReader::Event ev,
	JsonDecodeOptions const &opts,
	JsonDecodeScratch *scratch);

template<ParseMode Mode, class Map>
[[nodiscard]] std::expected<void, JsonError>
decode_map_from_reader_into(Map &out, JsonReader &r, JsonDecodeOptions const &opts, JsonDecodeScratch *scratch);

template<ParseMode Mode, class T>
[[nodiscard]] std::expected<T, JsonError> decode_map_from_event(
	JsonReader &r,
	JsonReader::Event ev,
	JsonDecodeOptions const &opts,
	JsonDecodeScratch *scratch) {
	using Ev = JsonReader::Event;
	if (ev != Ev::begin_object) {
		return std::unexpected(
			JsonError{
				.stage = JsonStage::decode,
				.code = JsonIssueCode::wrong_kind,
				.message = "std::expected object"});
	}
	T result;
	if (auto decoded = decode_map_from_reader_into<Mode>(result, r, opts, scratch); !decoded) {
		return std::unexpected(std::move(decoded).error());
	}
	return result;
}

template<ParseMode Mode, class T>
[[nodiscard]] std::expected<void, JsonError> decode_map_into(
	T &out,
	JsonReader &r,
	JsonReader::Event ev,
	JsonDecodeOptions const &opts,
	JsonDecodeScratch *scratch) {
	using Ev = JsonReader::Event;
	if (ev != Ev::begin_object) {
		return std::unexpected(
			JsonError{
				.stage = JsonStage::decode,
				.code = JsonIssueCode::wrong_kind,
				.message = "std::expected object"});
	}
	return decode_map_from_reader_into<Mode>(out, r, opts, scratch);
}

template<ParseMode Mode, class T>
[[nodiscard]] std::expected<T, JsonError> decode_custom_or_members_from_event(
	JsonReader &r,
	JsonReader::Event ev,
	JsonDecodeOptions const &opts,
	JsonDecodeScratch *scratch) {
	if constexpr (std::same_as<T, Document>) {
		std::size_t const start = r.value_start_pos();
		if (auto ok = skip_remaining_reader<Mode>(r, ev); !ok) {
			return std::unexpected(std::move(ok).error());
		}
		std::string_view const slice = r.input().substr(start, r.pos() - start);
		return conflux::json::parse(slice, r.parse_options());
	} else if constexpr (has_members_spec<T>::value && !has_codec_spec<T>::value) {
		T result{};
		if (auto ok = decode_members_from_event_into<Mode, T>(result, r, ev, opts, scratch); !ok) {
			return std::unexpected(std::move(ok).error());
		}
		return result;
	} else if constexpr (codec_decodes_reader_event_mode_with_options<Mode, T>) {
		return JsonCodec<T>::template decode<Mode>(r, ev, opts, scratch);
	} else if constexpr (codec_decodes_reader_event_with_options<T>) {
		return JsonCodec<T>::decode(r, ev, opts, scratch);
	} else if constexpr (has_codec_spec<T>::value) {
		// Generic fallback: re-parse as DOM and delegate to JsonCodec<T>::decode.
		// Used by any type with a custom JsonCodec that has no dedicated streaming branch.
		std::size_t const start = r.value_start_pos();
		if (auto ok = skip_remaining_reader<Mode>(r, ev); !ok) {
			return std::unexpected(std::move(ok).error());
		}
		std::string_view const slice = r.input().substr(start, r.pos() - start);
		auto doc = conflux::json::parse(slice, r.parse_options());
		if (!doc) {
			return std::unexpected(std::move(doc).error());
		}
		return decode_codec<T>(doc->root(), opts);
	} else {
		static_assert(!std::same_as<T, T>, "No JsonReader support for type T");
	}
}

template<ParseMode Mode, class T>
[[nodiscard]] std::expected<void, JsonError> decode_custom_or_members_into(
	T &out,
	JsonReader &r,
	JsonReader::Event ev,
	JsonDecodeOptions const &opts,
	JsonDecodeScratch *scratch) {
	if constexpr (has_members_spec<T>::value && !has_codec_spec<T>::value) {
		return decode_members_from_event_into<Mode, T>(out, r, ev, opts, scratch);
	} else {
		auto decoded = decode_from_event<Mode, T>(r, ev, opts, scratch);
		if (!decoded) {
			return std::unexpected(std::move(decoded).error());
		}
		out = std::move(*decoded);
		return {};
	}
}

template<ParseMode Mode, class T>
std::expected<void, JsonError> decode_next_object_value_into(
	T &out,
	JsonReader &r,
	JsonDecodeOptions const &opts,
	JsonDecodeScratch *scratch) {
	if constexpr (std::same_as<T, bool>) {
		return r.next_object_bool_value_impl<Mode>(out);
	} else if constexpr ((std::integral<T> && !std::same_as<T, bool>) || std::floating_point<T>) {
		return r.next_object_number_value_impl<Mode>(out);
	} else if constexpr (is_basic_string_of_char_v<T>) {
		JsonDecodeScratch local_scratch;
		JsonDecodeScratch &decode_scratch = scratch != nullptr ? *scratch : local_scratch;
		auto view = r.next_object_string_value_view_impl<Mode>(decode_scratch);
		if (!view) {
			return std::unexpected(std::move(view).error());
		}
		out.assign(view->data(), view->size());
		return {};
	} else if constexpr (is_optional<T>::value) {
		using Inner = typename T::value_type;
		auto is_null = r.try_next_object_null_value_impl<Mode>();
		if (!is_null) {
			return std::unexpected(std::move(is_null).error());
		}
		if (*is_null) {
			if constexpr (is_nullable_type<Inner>::value) {
				out.emplace();
			} else {
				out.reset();
			}
			return {};
		}
		if constexpr (std::default_initializable<Inner>) {
			out.emplace();
			auto decoded = decode_next_object_value_into<Mode, Inner>(*out, r, opts, scratch);
			if (!decoded) {
				out.reset();
				return std::unexpected(std::move(decoded).error());
			}
			return {};
		} else {
			auto ev = r.next_object_value_event();
			if (!ev) {
				out.reset();
				return std::unexpected(std::move(ev).error());
			}
			auto decoded = decode_from_event<Mode, Inner>(r, *ev, opts, scratch);
			if (!decoded) {
				out.reset();
				return std::unexpected(std::move(decoded).error());
			}
			out.emplace(std::move(*decoded));
			return {};
		}
	} else if constexpr (is_nullable_type<T>::value) {
		using Inner = nullable_inner_t<T>;
		auto is_null = r.try_next_object_null_value_impl<Mode>();
		if (!is_null) {
			return std::unexpected(std::move(is_null).error());
		}
		if (*is_null) {
			out = T{};
			return {};
		}
		if constexpr (std::default_initializable<Inner>) {
			Inner value{};
			auto decoded = decode_next_object_value_into<Mode, Inner>(value, r, opts, scratch);
			if (!decoded) {
				out = T{};
				return std::unexpected(std::move(decoded).error());
			}
			out = T{std::move(value)};
			return {};
		} else {
			auto ev = r.next_object_value_event();
			if (!ev) {
				out = T{};
				return std::unexpected(std::move(ev).error());
			}
			auto decoded = decode_from_event<Mode, Inner>(r, *ev, opts, scratch);
			if (!decoded) {
				out = T{};
				return std::unexpected(std::move(decoded).error());
			}
			out = T{std::move(*decoded)};
			return {};
		}
	} else if constexpr (is_vector_of_v<T>) {
		using E = typename T::value_type;
		auto opened = r.next_object_array_value_impl<Mode>();
		if (!opened) {
			return std::unexpected(std::move(opened).error());
		}
		out.clear();
		if constexpr (std::floating_point<E>) {
			return r.decode_floating_array_into<Mode>(out);
		} else if constexpr (std::integral<E> && !std::same_as<E, bool>) {
			return r.decode_integral_array_into<Mode>(out);
		} else if constexpr (is_basic_string_of_char_v<E>) {
			JsonDecodeScratch local_scratch;
			JsonDecodeScratch &decode_scratch = scratch != nullptr ? *scratch : local_scratch;
			return r.decode_string_array_into<Mode>(out, decode_scratch);
		} else if constexpr (is_fixed_numeric_array_v<E>) {
			return r.decode_fixed_numeric_array_vector_into<Mode>(out);
		} else {
			return decode_into<Mode, T>(out, r, JsonReader::Event::begin_array, opts, scratch);
		}
	} else if constexpr (is_std_array_v<T> || is_pair_v<T> || is_tuple_of_v<T>) {
		auto opened = r.next_object_array_value_impl<Mode>();
		if (!opened) {
			return std::unexpected(std::move(opened).error());
		}
		return decode_into<Mode, T>(out, r, JsonReader::Event::begin_array, opts, scratch);
	} else if constexpr (is_map_type_v<T> || is_unordered_map_type_v<T>) {
		auto opened = r.next_object_object_value_impl<Mode>();
		if (!opened) {
			return std::unexpected(std::move(opened).error());
		}
		return decode_map_from_reader_into<Mode>(out, r, opts, scratch);
	} else if constexpr (has_members_spec<T>::value && !has_codec_spec<T>::value) {
		auto opened = r.next_object_object_value_impl<Mode>();
		if (!opened) {
			return std::unexpected(std::move(opened).error());
		}
		return decode_members_from_event_into<Mode, T>(out, r, JsonReader::Event::begin_object, opts, scratch);
	} else {
		auto ev = r.next_object_value_event();
		if (!ev) {
			return std::unexpected(std::move(ev).error());
		}
		return decode_into<Mode, T>(out, r, *ev, opts, scratch);
	}
}

inline constexpr std::size_t kJsonMemberLinearLookupLimit = 4;

[[nodiscard]] constexpr std::uint64_t json_member_name_hash(
	std::string_view name) noexcept {
	std::uint64_t h = 1469598103934665603ULL;
	for (char c: name) {
		h ^= static_cast<unsigned char>(c);
		h *= 1099511628211ULL;
	}
	return h;
}

[[nodiscard]] constexpr bool json_member_raw_name_fast_path_safe(
	std::string_view name) noexcept {
	for (char ch: name) {
		auto const c = static_cast<unsigned char>(ch);
		if (c < 0x20U || c == '"' || c == '\\' || c >= 0x80U) {
			return false;
		}
	}
	return true;
}

[[nodiscard]] constexpr std::size_t json_member_lookup_capacity(
	std::size_t member_count) noexcept {
	std::size_t capacity = 1;
	while (capacity < member_count * 2) {
		capacity <<= 1;
	}
	return capacity;
}

template<class T>
using JsonMemberDecodeDirectFn =
	std::expected<void, JsonError> (*)(T &, JsonReader &, JsonDecodeOptions const &, JsonDecodeScratch *);

template<class T>
struct JsonMemberLookupEntry {
	std::string_view name{};
	std::uint64_t hash{};
	std::size_t index{};
	bool raw_name_safe{};
	JsonMemberDecodeDirectFn<T> decode_direct_strict{};
	JsonMemberDecodeDirectFn<T> decode_direct_json5{};
	bool occupied{};
};

template<ParseMode Mode, class T, std::size_t I>
std::expected<void, JsonError> decode_member_direct_by_static_index(
	T &result,
	JsonReader &r,
	JsonDecodeOptions const &opts,
	JsonDecodeScratch *scratch) {
	auto const members = conflux::json::JsonMembers<T>::members();
	auto const &entry = get<I>(members);
	auto const &m = jm_member(entry);
	using M = std::remove_reference_t<decltype(result.*m.pointer)>;
	auto decoded = decode_next_object_value_into<Mode, M>(result.*m.pointer, r, opts, scratch);
	if (!decoded) {
		return std::unexpected(std::move(decoded).error());
	}
	auto cfn = jm_constraint(entry);
	if (cfn != nullptr) {
		if (auto cr = cfn(result.*m.pointer); !cr) {
			auto err = std::move(cr).error();
			err.member_name = std::string{m.name};
			return std::unexpected(std::move(err));
		}
	}
	return {};
}

template<class T, std::size_t I>
[[nodiscard]] JsonMemberLookupEntry<T> make_json_member_lookup_entry() {
	auto const members = conflux::json::JsonMembers<T>::members();
	auto const &entry = get<I>(members);
	auto const &m = jm_member(entry);
	return JsonMemberLookupEntry<T>{
		.name = m.name,
		.hash = json_member_name_hash(m.name),
		.index = I,
		.raw_name_safe = json_member_raw_name_fast_path_safe(m.name),
		.decode_direct_strict = &decode_member_direct_by_static_index<ParseMode::strict, T, I>,
		.decode_direct_json5 = &decode_member_direct_by_static_index<ParseMode::json5, T, I>,
		.occupied = true};
}

template<class T, std::size_t... Is>
[[nodiscard]] auto make_json_member_lookup_slots_impl(
	std::index_sequence<Is...>) {
	constexpr std::size_t member_count = sizeof...(Is);
	std::array<JsonMemberLookupEntry<T>, json_member_lookup_capacity(member_count)> slots{};
	auto insert = [&](JsonMemberLookupEntry<T> entry) {
		auto pos = static_cast<std::size_t>(entry.hash) & (slots.size() - 1);
		while (slots[pos].occupied) {
			pos = (pos + 1) & (slots.size() - 1);
		}
		slots[pos] = entry;
	};
	(insert(make_json_member_lookup_entry<T, Is>()), ...);
	return slots;
}

template<class T, std::size_t... Is>
[[nodiscard]] auto make_json_member_ordered_entries_impl(
	std::index_sequence<Is...>) {
	return std::array<JsonMemberLookupEntry<T>, sizeof...(Is)>{make_json_member_lookup_entry<T, Is>()...};
}

template<class T>
inline auto const json_member_ordered_entries_v = [] {
	using MembersTuple = std::remove_cvref_t<decltype(conflux::json::JsonMembers<T>::members())>;
	constexpr std::size_t member_count = std::tuple_size_v<MembersTuple>;
	return make_json_member_ordered_entries_impl<T>(std::make_index_sequence<member_count>{});
}();

template<class T>
[[nodiscard]] auto const &json_member_ordered_entries() noexcept {
	return json_member_ordered_entries_v<T>;
}

template<class T>
[[nodiscard]] auto const &json_member_lookup_slots() {
	using MembersTuple = std::remove_cvref_t<decltype(conflux::json::JsonMembers<T>::members())>;
	constexpr std::size_t member_count = std::tuple_size_v<MembersTuple>;
	static auto const slots = make_json_member_lookup_slots_impl<T>(std::make_index_sequence<member_count>{});
	return slots;
}

template<class T>
[[nodiscard]] JsonMemberLookupEntry<T> const *find_json_member_lookup_entry(
	std::string_view key) {
	auto const &slots = json_member_lookup_slots<T>();
	std::uint64_t const hash = json_member_name_hash(key);
	auto pos = static_cast<std::size_t>(hash) & (slots.size() - 1);
	for (std::size_t probe = 0; probe < slots.size(); ++probe) {
		auto const &slot = slots[pos];
		if (!slot.occupied) {
			return nullptr;
		}
		if (slot.hash == hash && slot.name == key) {
			return &slot;
		}
		pos = (pos + 1) & (slots.size() - 1);
	}
	return nullptr;
}

template<class T>
[[nodiscard]] bool is_json_member_name(
	std::string_view key) {
	constexpr auto members = conflux::json::JsonMembers<T>::members();
	using MembersTuple = std::remove_cvref_t<decltype(members)>;
	constexpr std::size_t member_count = std::tuple_size_v<MembersTuple>;
	if constexpr (member_count > kJsonMemberLinearLookupLimit) {
		return find_json_member_lookup_entry<T>(key) != nullptr;
	} else {
		bool found = false;
		apply([&](auto const &...ms) { ((found = found || key == jm_member(ms).name), ...); }, members);
		return found;
	}
}

template<ParseMode Mode, class PresenceBits, class DecodeValue>
std::expected<void, JsonError> decode_known_member_value(
	JsonReader &r,
	PresenceBits &presence,
	std::size_t idx,
	std::string_view name,
	DecodeValue &&decode_value) {
	bool const already_found = presence.test(idx);
	if (already_found && r.parse_options().duplicate_key == DuplicateKeyPolicy::reject) {
		return std::unexpected(duplicate_member_error(JsonStage::decode, name));
	}
	if (already_found && r.parse_options().duplicate_key == DuplicateKeyPolicy::first_wins) {
		if (auto skipped = r.skip_next_object_value_impl<Mode>(); !skipped) {
			return std::unexpected(std::move(skipped).error());
		}
		return {};
	}
	if (!already_found) {
		presence.set(idx);
	}
	return decode_value();
}

template<ParseMode Mode, class Map>
[[nodiscard]] std::expected<void, JsonError> decode_map_from_reader_into(
	Map &out,
	JsonReader &r,
	JsonDecodeOptions const &opts,
	JsonDecodeScratch *scratch) {
	using Vt = typename Map::mapped_type;
	out.clear();
	if (auto reserved = reserve_map_from_remaining_object<Mode>(out, r); !reserved) {
		return std::unexpected(std::move(reserved).error());
	}
	auto const duplicate_policy = r.parse_options().duplicate_key;
	while (true) {
		auto key_token = r.next_object_key_token_impl<Mode>();
		if (!key_token) {
			return std::unexpected(std::move(key_token).error());
		}
		if (!*key_token) {
			return {};
		}
		auto key_res = string_from_token<std::string>(**key_token, scratch);
		if (!key_res) {
			return std::unexpected(std::move(key_res).error());
		}
		std::string key = std::move(*key_res);
		auto existing = out.find(key);
		bool const duplicate = existing != out.end();
		if (duplicate && duplicate_policy == DuplicateKeyPolicy::reject) {
			return std::unexpected(duplicate_member_error(JsonStage::decode, key));
		}
		if (duplicate && duplicate_policy == DuplicateKeyPolicy::first_wins) {
			if (auto skipped = r.skip_next_object_value_impl<Mode>(); !skipped) {
				return std::unexpected(std::move(skipped).error());
			}
			continue;
		}
		if (duplicate) {
			if constexpr (std::default_initializable<Vt>) {
				Vt val{};
				auto decoded = decode_next_object_value_into<Mode, Vt>(val, r, opts, scratch);
				if (!decoded) {
					return std::unexpected(std::move(decoded).error());
				}
				if constexpr (std::assignable_from<Vt &, Vt>) {
					existing->second = std::move(val);
				} else {
					out.erase(existing);
					out.emplace(std::move(key), std::move(val));
				}
			} else {
				auto ve = r.next_object_value_event();
				if (!ve) {
					return std::unexpected(std::move(ve).error());
				}
				auto val = decode_from_event<Mode, Vt>(r, *ve, opts, scratch);
				if (!val) {
					return std::unexpected(std::move(val).error());
				}
				out.erase(existing);
				out.emplace(std::move(key), std::move(*val));
			}
			continue;
		}
		if constexpr (std::default_initializable<Vt> && requires(Map &m, std::string k) {
						  m.try_emplace(std::move(k));
					  }) {
			auto [inserted_it, _] = out.try_emplace(std::move(key));
			auto decoded = decode_next_object_value_into<Mode, Vt>(inserted_it->second, r, opts, scratch);
			if (!decoded) {
				out.erase(inserted_it);
				return std::unexpected(std::move(decoded).error());
			}
		} else {
			auto ve = r.next_object_value_event();
			if (!ve) {
				return std::unexpected(std::move(ve).error());
			}
			auto val = decode_from_event<Mode, Vt>(r, *ve, opts, scratch);
			if (!val) {
				return std::unexpected(std::move(val).error());
			}
			out.emplace(std::move(key), std::move(*val));
		}
	}
}

template<ParseMode Mode, class T>
std::expected<T, JsonError> decode_with_reader(
	JsonReader &r,
	JsonDecodeOptions const &opts,
	JsonDecodeScratch *scratch = nullptr) {
	auto ne = r.next_impl<Mode>();
	if (!ne) {
		return std::unexpected(std::move(ne).error());
	}
	if (!*ne) {
		return std::unexpected(
			JsonError{
				.stage = JsonStage::decode,
				.code = JsonIssueCode::unexpected_eof,
				.message = "std::unexpected end of input"});
	}
	JsonDecodeScratch local_scratch;
	return decode_from_event<Mode, T>(r, **ne, opts, scratch != nullptr ? scratch : &local_scratch);
}

template<class T>
std::expected<T, JsonError> decode_with_reader(
	JsonReader &r,
	JsonDecodeOptions const &opts,
	JsonDecodeScratch *scratch = nullptr) {
	if (r.parse_options().mode == ParseMode::strict) {
		return decode_with_reader<ParseMode::strict, T>(r, opts, scratch);
	}
	return decode_with_reader<ParseMode::json5, T>(r, opts, scratch);
}

template<ParseMode Mode, class T>
std::expected<T, JsonError> decode_full_with_reader(
	JsonReader &reader,
	JsonDecodeOptions const &opts) {
	auto value = decode_with_reader<Mode, T>(reader, opts);
	if (!value) {
		return std::unexpected(std::move(value).error());
	}
	auto next = reader.next_impl<Mode>();
	if (!next) {
		return std::unexpected(std::move(next).error());
	}
	if (*next) {
		return std::unexpected(
			JsonError{
				.stage = JsonStage::parse,
				.code = JsonIssueCode::trailing_garbage,
				.source = JsonSourceLocation{.offset = reader.value_start_pos()},
				.message = "trailing JSON value after document root"});
	}
	return std::move(value);
}

template<class T>
std::expected<T, JsonError> decode_full_with_reader(
	JsonReader &reader,
	JsonDecodeOptions const &opts) {
	if (reader.parse_options().mode == ParseMode::strict) {
		return decode_full_with_reader<ParseMode::strict, T>(reader, opts);
	}
	return decode_full_with_reader<ParseMode::json5, T>(reader, opts);
}

template<ParseMode Mode, class T>
std::expected<void, JsonError> decode_members_from_event_into(
	T &result,
	JsonReader &r,
	JsonReader::Event ev,
	JsonDecodeOptions const &opts,
	JsonDecodeScratch *scratch) {
	if (auto duplicate = json_members_duplicate_name<T>(); duplicate) {
		return std::unexpected(duplicate_member_error(JsonStage::decode, *duplicate));
	}
	using Ev = JsonReader::Event;
	if (ev != Ev::begin_object) {
		return std::unexpected(
			JsonError{
				.stage = JsonStage::decode,
				.code = JsonIssueCode::wrong_kind,
				.message = "std::expected object"});
	}
	auto const members = conflux::json::JsonMembers<T>::members();
	using MembersTuple = std::remove_cvref_t<decltype(members)>;
	constexpr std::size_t member_count = std::tuple_size_v<MembersTuple>;
	bool ok = true;
	JsonError first_err;
	JsonDecodeScratch local_scratch;
	JsonDecodeScratch &decode_scratch = scratch != nullptr ? *scratch : local_scratch;
	using PresenceBits = std::conditional_t<(member_count <= 64U), JsonInlinePresenceBits, JsonPresenceBits>;
	PresenceBits presence{decode_scratch.resource};
	presence.reset(member_count);
	std::size_t ordered_cursor = 0;

	while (ok) {
		std::string_view key_name{};
		bool matched = false;
		if constexpr (member_count != 0) {
			auto const &ordered_members = json_member_ordered_entries<T>();
			if (ordered_cursor < ordered_members.size()) {
				auto const &entry = ordered_members[ordered_cursor];
				auto key_match = r.next_object_key_match_impl<Mode>(entry.name, decode_scratch, entry.raw_name_safe);
				if (!key_match) {
					ok = false;
					first_err = std::move(key_match).error();
					break;
				}
				if (!key_match->has_key) {
					break;
				}
				key_name = key_match->key;
				if (key_match->matched) {
					matched = true;
					++ordered_cursor;
					auto decoded = decode_known_member_value<Mode>(r, presence, entry.index, entry.name, [&] {
						if constexpr (Mode == ParseMode::strict) {
							return entry.decode_direct_strict(result, r, opts, &decode_scratch);
						} else {
							return entry.decode_direct_json5(result, r, opts, &decode_scratch);
						}
					});
					if (!decoded) {
						ok = false;
						first_err = std::move(decoded).error();
					}
				}
			} else {
				auto key_view = r.next_object_key_view_impl<Mode>(decode_scratch);
				if (!key_view) {
					ok = false;
					first_err = std::move(key_view).error();
					break;
				}
				if (!*key_view) {
					break;
				}
				key_name = **key_view;
			}
		} else {
			auto key_view = r.next_object_key_view_impl<Mode>(decode_scratch);
			if (!key_view) {
				ok = false;
				first_err = std::move(key_view).error();
				break;
			}
			if (!*key_view) {
				break;
			}
			key_name = **key_view;
		}
		if (!matched) {
			if constexpr (member_count > kJsonMemberLinearLookupLimit) {
				if (auto const *entry = find_json_member_lookup_entry<T>(key_name); entry != nullptr) {
					matched = true;
					if (entry->index >= ordered_cursor) {
						ordered_cursor = entry->index + 1U;
					}
					auto decoded = decode_known_member_value<Mode>(r, presence, entry->index, entry->name, [&] {
						if constexpr (Mode == ParseMode::strict) {
							return entry->decode_direct_strict(result, r, opts, &decode_scratch);
						} else {
							return entry->decode_direct_json5(result, r, opts, &decode_scratch);
						}
					});
					if (!decoded) {
						ok = false;
						first_err = std::move(decoded).error();
					}
				}
			} else {
				apply(
					[&](auto const &...ms) {
						std::size_t idx = 0;
						(([&](auto const &entry) {
							 if (matched || !ok) {
								 ++idx;
								 return;
							 }
							 auto const &m = jm_member(entry);
							 if (key_name == m.name) {
								 matched = true;
								 if (idx >= ordered_cursor) {
									 ordered_cursor = idx + 1U;
								 }
								 using M = std::remove_reference_t<decltype(result.*m.pointer)>;
								 auto decoded = decode_known_member_value<Mode>(r, presence, idx, m.name, [&] {
									 auto value_decoded = decode_next_object_value_into<Mode, M>(
										 result.*m.pointer,
										 r,
										 opts,
										 &decode_scratch);
									 if (!value_decoded) {
										 return std::expected<void, JsonError>{
											 std::unexpected(std::move(value_decoded).error())};
									 }
									 auto cfn = jm_constraint(entry);
									 if (cfn != nullptr) {
										 if (auto cr = cfn(result.*m.pointer); !cr) {
											 auto err = std::move(cr).error();
											 err.member_name = std::string{m.name};
											 return std::expected<void, JsonError>{std::unexpected(std::move(err))};
										 }
									 }
									 return std::expected<void, JsonError>{};
								 });
								 if (!decoded) {
									 ok = false;
									 first_err = std::move(decoded).error();
								 }
							 }
							 ++idx;
						 })(ms),
						 ...);
					},
					members);
			}
		}

		if (!matched && ok) {
			if (opts.unknown_members == UnknownMemberPolicy::reject) {
				ok = false;
				first_err = JsonError{
					.stage = JsonStage::decode,
					.code = JsonIssueCode::invalid_value,
					.member_name = std::string{key_name},
					.message = std::format("unknown member: {}", key_name)};
			} else {
				auto skipped = r.skip_next_object_value_impl<Mode>();
				if (!skipped) {
					ok = false;
					first_err = std::move(skipped).error();
				}
			}
		}
	}

	if (!ok) {
		return std::unexpected(std::move(first_err));
	}

	apply(
		[&](auto const &...ms) {
			std::size_t idx = 0;
			(([&](auto const &entry) {
				 if (!ok) {
					 ++idx;
					 return;
				 }
				 auto const &m = jm_member(entry);
				 using M = std::remove_reference_t<decltype(result.*m.pointer)>;
				 bool const found = presence.test(idx);
				 if (!found && !is_optional<M>::value) {
					 ok = false;
					 first_err = JsonError{
						 .stage = JsonStage::decode,
						 .code = JsonIssueCode::missing_member,
						 .member_name = std::string{m.name},
						 .message = std::format("missing member: {}", m.name)};
				 } else if constexpr (is_optional<M>::value) {
					 if (!found) {
						 (result.*m.pointer).reset();
					 }
				 }
				 ++idx;
			 })(ms),
			 ...);
		},
		members);

	if (!ok) {
		return std::unexpected(std::move(first_err));
	}
	return {};
}

template<ParseMode Mode, class T>
std::expected<T, JsonError> decode_from_event(
	JsonReader &r,
	JsonReader::Event ev,
	JsonDecodeOptions const &opts,
	JsonDecodeScratch *scratch) {
	if constexpr (
		std::same_as<T, bool>
		|| ((std::integral<T> && !std::same_as<T, bool>) || std::floating_point<T>)
		|| is_basic_string_of_char_v<T>) {
		return decode_scalar_from_event<Mode, T>(r, ev, scratch);
	} else if constexpr (std::same_as<T, std::string_view>) {
		static_assert(
			!std::same_as<T, std::string_view>,
			"decode<string_view>(JsonReader&) is deleted; use std::string");
	} else if constexpr (is_optional<T>::value || is_nullable_type<T>::value) {
		return decode_optional_like_from_event<Mode, T>(r, ev, opts, scratch);
	} else if constexpr (is_vector_of_v<T> || is_std_array_v<T>) {
		return decode_sequence_from_event<Mode, T>(r, ev, opts, scratch);
	} else if constexpr (is_pair_v<T> || is_tuple_of_v<T>) {
		return decode_tuple_like_from_event<Mode, T>(r, ev, opts, scratch);
	} else if constexpr (is_map_type_v<T> || is_unordered_map_type_v<T>) {
		return decode_map_from_event<Mode, T>(r, ev, opts, scratch);
	} else {
		return decode_custom_or_members_from_event<Mode, T>(r, ev, opts, scratch);
	}
}

template<ParseMode Mode, class T>
std::expected<void, JsonError> decode_into(
	T &out,
	JsonReader &r,
	JsonReader::Event ev,
	JsonDecodeOptions const &opts,
	JsonDecodeScratch *scratch) {
	if constexpr (
		std::same_as<T, bool>
		|| ((std::integral<T> && !std::same_as<T, bool>) || std::floating_point<T>)
		|| is_basic_string_of_char_v<T>) {
		return decode_scalar_into<Mode, T>(out, r, ev, scratch);
	} else if constexpr (is_optional<T>::value || is_nullable_type<T>::value) {
		return decode_optional_like_into<Mode, T>(out, r, ev, opts, scratch);
	} else if constexpr (is_vector_of_v<T> || is_std_array_v<T>) {
		return decode_sequence_into<Mode, T>(out, r, ev, opts, scratch);
	} else if constexpr (is_pair_v<T> || is_tuple_of_v<T>) {
		return decode_tuple_like_into<Mode, T>(out, r, ev, opts, scratch);
	} else if constexpr (is_map_type_v<T> || is_unordered_map_type_v<T>) {
		return decode_map_into<Mode, T>(out, r, ev, opts, scratch);
	} else {
		return decode_custom_or_members_into<Mode, T>(out, r, ev, opts, scratch);
	}
}

} // namespace detail
} // namespace conflux::json
