module;

module conflux.templates;
import std;
import conflux.types;
import conflux.json;
import conflux.utils;
import conflux.file_io_sync;

namespace conflux::templates {

namespace {

template<std::integral Integer>
std::partial_ordering compare_template_integer_float(
	Integer integer,
	double floating) noexcept {
	constexpr double lower = std::signed_integral<Integer> ? -9223372036854775808.0 : 0.0;
	constexpr double upper = std::signed_integral<Integer> ? 9223372036854775808.0 : 18446744073709551616.0;
	if (floating < lower) {
		return std::partial_ordering::greater;
	}
	if (floating >= upper) {
		return std::partial_ordering::less;
	}
	auto const truncated = static_cast<Integer>(floating);
	if (auto const order = integer <=> truncated; order != 0) {
		return order;
	}
	return static_cast<double>(truncated) <=> floating;
}

template<class Left, class Right>
std::partial_ordering compare_template_numbers(
	Left left,
	Right right) noexcept {
	if constexpr (std::integral<Left> && std::integral<Right>) {
		if (std::cmp_less(left, right)) {
			return std::partial_ordering::less;
		}
		return std::cmp_greater(left, right) ? std::partial_ordering::greater : std::partial_ordering::equivalent;
	} else if constexpr (std::integral<Left>) {
		return compare_template_integer_float(left, right);
	} else if constexpr (std::integral<Right>) {
		return 0 <=> compare_template_integer_float(right, left);
	} else {
		return left <=> right;
	}
}

template<typename T>
std::string to_decimal_string(
	T value) {
	std::array<char, 64> buffer{};
	auto const [ptr, ec] = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
	if (ec == std::errc{}) {
		return std::string(buffer.data(), ptr);
	}
	return {};
}

std::string to_template_float_string(
	double value) {
	std::array<char, std::numeric_limits<double>::max_exponent10 + 16> buffer{};
	auto const [ptr, ec] =
		std::to_chars(buffer.data(), buffer.data() + buffer.size(), value, std::chars_format::fixed, 6);
	if (ec != std::errc{}) {
		return {};
	}
	auto s = std::string(buffer.data(), ptr);
	auto dot = s.find('.');
	if (dot != std::string::npos) {
		auto last = s.find_last_not_of('0');
		if (last != std::string::npos) {
			if (last > dot) {
				s.erase(last + 1);
			} else {
				s.erase(dot);
			}
		}
		if (s.back() == '.') {
			s.pop_back();
		}
	}
	return s;
}

} // namespace

std::partial_ordering compare_ordered_template_values(
	TmplValue const &left,
	TmplValue const &right) {
	if (left.is_string() && right.is_string()) {
		return left.as<std::string_view>() <=> right.as<std::string_view>();
	}
	if (left.is_bool() && right.is_bool()) {
		return left.as<bool>() <=> right.as<bool>();
	}
	if (left.is_null() && right.is_null()) {
		return std::partial_ordering::equivalent;
	}
	bool const left_numeric = left.is_int() || left.is_uint() || left.is_float();
	bool const right_numeric = right.is_int() || right.is_uint() || right.is_float();
	if (!left_numeric || !right_numeric) {
		throw std::runtime_error{"template ordering requires compatible scalar values"};
	}
	bool const has_nan =
		(left.is_float() && std::isnan(left.as<double>())) || (right.is_float() && std::isnan(right.as<double>()));
	if (has_nan) {
		throw std::runtime_error{"template ordering does not support NaN"};
	}
	auto compare_right = [&](auto number) {
		if (right.is_int()) {
			return compare_template_numbers(number, right.as<std::int64_t>());
		}
		if (right.is_uint()) {
			return compare_template_numbers(number, right.as<std::uint64_t>());
		}
		return compare_template_numbers(number, right.as<double>());
	};
	if (left.is_int()) {
		return compare_right(left.as<std::int64_t>());
	}
	if (left.is_uint()) {
		return compare_right(left.as<std::uint64_t>());
	}
	return compare_right(left.as<double>());
}

std::string Environment::Impl::value_to_string(
	TmplValue const &v) {
	if (v.is_null()) {
		return "";
	}
	if (v.is_string()) {
		return std::string(v.as<std::string_view>());
	}
	if (v.is_int()) {
		return to_decimal_string(v.as<std::int64_t>());
	}
	if (v.is_uint()) {
		return to_decimal_string(v.as<std::uint64_t>());
	}
	if (v.is_float()) {
		return to_template_float_string(v.as<double>());
	}
	if (v.is_bool()) {
		return v.as<bool>() ? "True" : "False";
	}
	return v.dump();
}
bool Environment::Impl::is_truthy(
	TmplValue const &v) {
	if (v.is_null()) {
		return false;
	}
	if (v.is_bool()) {
		return v.as<bool>();
	}
	if (v.is_int()) {
		return v.as<std::int64_t>() != 0;
	}
	if (v.is_uint()) {
		return v.as<std::uint64_t>() != 0;
	}
	if (v.is_float()) {
		return v.as<double>() != 0.0;
	}
	if (v.is_string()) {
		return !v.as<std::string_view>().empty();
	}
	if (v.is_array()) {
		return !v.as_array().empty();
	}
	if (v.is_object()) {
		return !v.as_object().empty();
	}
	return false;
}

} // namespace conflux::templates
