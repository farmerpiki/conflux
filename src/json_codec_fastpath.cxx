export module conflux.json:codec_fastpath;
import std;
import std.compat;
import conflux.types;
import :api;
import :codec_core;
import :codec_reader;

namespace conflux::json {
namespace detail {

// ---------------------------------------------------------------------------
// Fast-path direct decoder
//
// A cursor-based strict-JSON decoder used by decode_borrowed/decode_full when
// the input is a complete in-memory document parsed in strict mode with
// default-or-explicit limits. It avoids the JsonReader event machinery, fat
// JsonError returns on the hot path, and per-byte line/column tracking.
//
// Error policy: the fast path never produces a JsonError. On any malformed,
// limit-violating, policy-violating, or unsupported input it bails out, and
// the caller re-runs the existing JsonReader-based decoder which produces
// byte-identical diagnostics. Failed decodes pay double parse cost; valid
// documents (the overwhelmingly common case) pay none of the diagnostic cost.
// ---------------------------------------------------------------------------

namespace fastpath {

// Fast-path result: success, "bail to slow path", or an authoritative error.
//
// `error` is only used for diagnostics that carry no positional information
// (no line/column/path) and are therefore byte-identical to what the slow
// path would produce: duplicate members, unknown members under the reject
// policy, and missing required members. Everything else bails.
enum class FpStatus : std::uint8_t {
	ok,
	bail,
	error,
};

// Filled when FpStatus::error is returned; converted to JsonError once at the
// document entry point.
struct FpError {
	JsonIssueCode code{};
	std::string_view member_name{};
};

struct FpCursor {
	char const *p;
	char const *end;
	std::uint32_t depth{0};
	FpError error{}; // valid only when a call returned FpStatus::error

	[[nodiscard]] [[gnu::always_inline]] inline bool at_end() const noexcept { return p >= end; }
	[[nodiscard]] [[gnu::always_inline]] inline std::size_t remaining() const noexcept {
		return static_cast<std::size_t>(end - p);
	}

	[[gnu::always_inline]] inline void skip_ws() noexcept {
		// Fast single-branch check for the no-whitespace case.
		if (p < end && static_cast<unsigned char>(*p) > 0x20U) {
			return;
		}
		while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) {
			++p;
		}
	}
};

// SWAR digit-run scan reused from the reader (operates on raw pointers).
[[nodiscard]] inline std::size_t fp_scan_digits(
	char const *p,
	std::size_t n) noexcept {
	std::size_t i = 0;
	if constexpr (std::endian::native == std::endian::little) {
		constexpr std::uint64_t kLow = 0x3030303030303030ULL;
		constexpr std::uint64_t kHigh = 0x3939393939393939ULL;
		constexpr std::uint64_t kMsb = 0x8080808080808080ULL;
		while (i + sizeof(std::uint64_t) <= n) {
			std::uint64_t word{};
			std::memcpy(&word, p + i, sizeof(word));
			std::uint64_t const below = (word - kLow) & ~word & kMsb;
			std::uint64_t const above = ((word + (0x7f7f7f7f7f7f7f7fULL - kHigh)) | word) & kMsb;
			std::uint64_t const bad = below | above;
			if (bad != 0U) {
				return i + static_cast<std::size_t>(__builtin_ctzll(bad) >> 3U);
			}
			i += sizeof(std::uint64_t);
		}
	}
	while (i < n && p[i] >= '0' && p[i] <= '9') {
		++i;
	}
	return i;
}

// Single-pass signed/unsigned integer parse. Fuses validation and value
// accumulation; rejects leading zeros, fraction/exponent forms, and overflow
// by bailing (slow path classifies the precise error).
template<class T>
	requires(std::integral<T> && !std::same_as<T, bool>)
[[nodiscard]] inline FpStatus fp_parse_integer(
	FpCursor &c,
	T &out) noexcept {
	char const *p = c.p;
	char const *const end = c.end;
	bool neg = false;
	if (p < end && *p == '-') {
		if constexpr (std::unsigned_integral<T>) {
			return FpStatus::bail;
		}
		neg = true;
		++p;
	}
	if (p >= end || *p < '0' || *p > '9') {
		return FpStatus::bail;
	}
	// Leading zero: only valid if the number is exactly "0".
	if (*p == '0') {
		if (p + 1 < end && p[1] >= '0' && p[1] <= '9') {
			return FpStatus::bail;
		}
		// "0." / "0e" are non-integer forms -> bail to slow path for the
		// proper invalid_number diagnostic.
		if (p + 1 < end && (p[1] == '.' || p[1] == 'e' || p[1] == 'E')) {
			return FpStatus::bail;
		}
		out = T{0};
		c.p = p + 1;
		return FpStatus::ok;
	}
	std::uint64_t limit{};
	if constexpr (std::signed_integral<T>) {
		limit = neg ? static_cast<std::uint64_t>(std::numeric_limits<T>::max()) + std::uint64_t{1} :
					  static_cast<std::uint64_t>(std::numeric_limits<T>::max());
	} else {
		limit = static_cast<std::uint64_t>(std::numeric_limits<T>::max());
	}
	std::uint64_t mag = 0;
	std::size_t ndig = 0;
	std::size_t const rem = static_cast<std::size_t>(end - p);
	while (ndig < rem && ndig < 18U && p[ndig] >= '0' && p[ndig] <= '9') {
		mag = mag * 10U + static_cast<std::uint64_t>(p[ndig] - '0');
		++ndig;
	}
	if (ndig < rem && p[ndig] >= '0' && p[ndig] <= '9') {
		do {
			std::uint64_t const d = static_cast<std::uint64_t>(p[ndig] - '0');
			if (mag > (limit - d) / 10U) {
				return FpStatus::bail;
			}
			mag = mag * 10U + d;
			++ndig;
		} while (ndig < rem && p[ndig] >= '0' && p[ndig] <= '9');
	} else if (mag > limit) {
		return FpStatus::bail;
	}
	p += ndig;
	// Integer target cannot accept fraction/exponent forms.
	if (p < end && (*p == '.' || *p == 'e' || *p == 'E')) {
		return FpStatus::bail;
	}
	if constexpr (std::signed_integral<T>) {
		if (neg) {
			if (mag == static_cast<std::uint64_t>(std::numeric_limits<T>::max()) + std::uint64_t{1}) {
				out = std::numeric_limits<T>::min();
			} else {
				out = static_cast<T>(-static_cast<T>(mag));
			}
			c.p = p;
			return FpStatus::ok;
		}
	}
	out = static_cast<T>(mag);
	c.p = p;
	return FpStatus::ok;
}

// Powers of ten exactly representable as doubles (10^0 .. 10^22).
inline constexpr std::array<double, 23> kFpPow10{1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,  1e8,  1e9,  1e10, 1e11,
												 1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22};

// Single-pass floating-point parse. Locates and validates the lexeme in one
// scan, accumulating the mantissa as it goes. For values where Clinger's fast
// path applies (mantissa <= 2^53, decimal exponent within +/-22), the result
// of double(mantissa) * / 10^e is exactly correctly rounded and from_chars is
// skipped entirely. Everything else falls back to from_chars on the located
// lexeme.
template<class T>
	requires std::floating_point<T>
[[nodiscard]] [[gnu::always_inline]] inline FpStatus fp_parse_floating(
	FpCursor &c,
	T &out) noexcept {
	char const *p = c.p;
	char const *const end = c.end;
	char const *const start = p;
	bool const neg = p < end && *p == '-';
	if (neg) {
		++p;
	}
	if (p >= end || *p < '0' || *p > '9') {
		return FpStatus::bail;
	}
	if (std::same_as<T, double> && *p == '0' && static_cast<std::size_t>(end - p) > 2U && p[1] == '.') {
		char const *q = p + 2;
		std::uint64_t mant = 0;
		std::size_t digits = 0;
		while (q < end && *q >= '0' && *q <= '9' && digits < 17U) {
			mant = mant * 10U + static_cast<std::uint64_t>(*q - '0');
			++q;
			++digits;
		}
		if (digits == 0U) {
			return FpStatus::bail;
		}
		bool const too_many_digits = q < end && *q >= '0' && *q <= '9';
		bool const has_exponent = q < end && (*q == 'e' || *q == 'E');
		if (!too_many_digits && !has_exponent && mant <= (std::uint64_t{1} << 53U)) {
			double v = static_cast<double>(mant) / kFpPow10[digits];
			out = static_cast<T>(neg ? -v : v);
			c.p = q;
			return FpStatus::ok;
		}
	}
	bool const starts_zero = *p == '0';

	std::uint64_t mant = 0;
	std::size_t total_digits = 0;
	bool exact = true;
	char const *const int_start = p;
	if (p + 1 < end && p[1] == '.') {
		mant = static_cast<std::uint64_t>(*p - '0');
		total_digits = 1;
		++p;
	} else {
		char const *const int_accum_end = p + std::min<std::size_t>(17U, static_cast<std::size_t>(end - p));
		while (p < int_accum_end && *p >= '0' && *p <= '9') {
			mant = mant * 10U + static_cast<std::uint64_t>(*p - '0');
			++total_digits;
			++p;
		}
		if (p < end && *p >= '0' && *p <= '9') {
			exact = false;
			p += fp_scan_digits(p, static_cast<std::size_t>(end - p));
		}
	}
	std::size_t const int_len = static_cast<std::size_t>(p - int_start);
	if (starts_zero && int_len > 1) {
		return FpStatus::bail;
	}
	if (std::same_as<T, double>
		&& (p >= end || (*p != '.' && *p != 'e' && *p != 'E'))
		&& exact
		&& total_digits <= 17U
		&& mant <= (std::uint64_t{1} << 53U)) {
		out = static_cast<T>(neg ? -static_cast<double>(mant) : static_cast<double>(mant));
		c.p = p;
		return FpStatus::ok;
	}

	std::size_t frac_len = 0;
	if (p < end && *p == '.') {
		++p;
		if (p >= end || *p < '0' || *p > '9') {
			return FpStatus::bail;
		}
		char const *const frac_start = p;
		char const *const frac_accum_end =
			p + std::min<std::size_t>(17U - total_digits, static_cast<std::size_t>(end - p));
		while (p < frac_accum_end && *p >= '0' && *p <= '9') {
			mant = mant * 10U + static_cast<std::uint64_t>(*p - '0');
			++total_digits;
			++p;
		}
		if (p < end && *p >= '0' && *p <= '9') {
			exact = false;
			p += fp_scan_digits(p, static_cast<std::size_t>(end - p));
		}
		frac_len = static_cast<std::size_t>(p - frac_start);
	}

	std::int64_t exp_val = 0;
	bool exp_overlong = false;
	if (p < end && (*p == 'e' || *p == 'E')) [[unlikely]] {
		++p;
		bool exp_neg = false;
		if (p < end && (*p == '+' || *p == '-')) {
			exp_neg = *p == '-';
			++p;
		}
		char const *const exp_start = p;
		if (p >= end || *p < '0' || *p > '9') {
			return FpStatus::bail;
		}
		do {
			if (static_cast<std::size_t>(p - exp_start) < 4U) {
				exp_val = exp_val * 10 + (*p - '0');
			} else {
				exp_overlong = true;
			}
			++p;
		} while (p < end && *p >= '0' && *p <= '9');
		if (!exp_overlong) {
			if (exp_neg) {
				exp_val = -exp_val;
			}
		}
	}

	if (static_cast<std::size_t>(p - start) > kMaxNumberLexemeLen) {
		return FpStatus::bail;
	}

	// Clinger fast path (exact only when the target is double).
	std::int64_t const eff_exp = exp_val - static_cast<std::int64_t>(frac_len);
	if (std::same_as<T, double> && !exp_overlong && exact && total_digits <= 17U && eff_exp >= -22 && eff_exp <= 22)
		[[likely]] {
		if (mant <= (std::uint64_t{1} << 53U)) {
			double v = static_cast<double>(mant);
			if (eff_exp == 0) {
				out = static_cast<T>(neg ? -v : v);
				c.p = p;
				return FpStatus::ok;
			}
			if (eff_exp < 0) {
				v /= kFpPow10[static_cast<std::size_t>(-eff_exp)];
			} else {
				v *= kFpPow10[static_cast<std::size_t>(eff_exp)];
			}
			out = static_cast<T>(neg ? -v : v);
			c.p = p;
			return FpStatus::ok;
		}
	}

	// from_chars fallback for long mantissas / extreme exponents.
	T value{};
	auto const [ptr, ec] = std::from_chars(start, p, value, std::chars_format::general);
	if (ec != std::errc{} || ptr != p || !std::isfinite(value)) {
		return FpStatus::bail;
	}
	out = value;
	c.p = p;
	return FpStatus::ok;
}

// String body scan. Returns ok and sets [body_begin, body_len) for strings
// without escapes/UTF-8-validation needs; bails on escapes, control chars,
// or non-ASCII so the slow path handles full validation and unescaping.
//
// Escaped strings are handled by fp_parse_string_owned below, which decodes
// simple escapes inline and bails only on \uXXXX and UTF-8 validation needs.
struct FpStringView {
	char const *data;
	std::size_t size;
};

[[nodiscard]] inline std::size_t fp_scan_str_until_special(
	char const *p,
	std::size_t n) noexcept {
	constexpr std::size_t kScalarLimit = 32U;
	if (n <= kScalarLimit) {
		for (std::size_t i = 0; i < n; ++i) {
			unsigned char const ch = static_cast<unsigned char>(p[i]);
			if (ch < 0x20U || ch == '"' || ch == '\\' || ch >= 0x80U) {
				return i;
			}
		}
		return n;
	}
	return detail::simd::scan_str_until_special(p, n);
}

[[nodiscard]] inline FpStatus fp_scan_plain_string(
	FpCursor &c,
	FpStringView &out,
	std::size_t max_string) noexcept {
	// Caller has consumed the opening quote.
	char const *p = c.p;
	std::size_t const n = c.remaining();
	std::size_t const skip = fp_scan_str_until_special(p, n);
	if (skip >= n || p[skip] != '"' || skip > max_string) {
		return FpStatus::bail;
	}
	out = FpStringView{.data = p, .size = skip};
	c.p = p + skip + 1;
	return FpStatus::ok;
}

[[nodiscard]] inline bool fp_match_plain_key(
	FpCursor &c,
	std::string_view expected,
	std::size_t max_string,
	bool *consumed_colon = nullptr) noexcept {
	if (expected.size() > max_string || c.remaining() <= expected.size()) {
		return false;
	}
	if (std::memcmp(c.p, expected.data(), expected.size()) != 0) {
		return false;
	}
	if (c.p[expected.size()] != '"') {
		return false;
	}
	c.p += expected.size() + 1U;
	if (consumed_colon != nullptr && !c.at_end() && *c.p == ':') {
		++c.p;
		*consumed_colon = true;
	}
	return true;
}

[[nodiscard]] inline std::uint32_t fp_hex_digit(
	char const ch) noexcept {
	if (ch >= '0' && ch <= '9') {
		return static_cast<std::uint32_t>(ch - '0');
	}
	if (ch >= 'a' && ch <= 'f') {
		return static_cast<std::uint32_t>(ch - 'a') + 10U;
	}
	if (ch >= 'A' && ch <= 'F') {
		return static_cast<std::uint32_t>(ch - 'A') + 10U;
	}
	return 16U;
}

[[nodiscard]] inline std::optional<std::uint32_t> fp_hex4(
	char const *p) noexcept {
	std::uint32_t v = 0;
	for (std::size_t i = 0; i < 4; ++i) {
		std::uint32_t const d = fp_hex_digit(p[i]);
		if (d >= 16U) {
			return std::nullopt;
		}
		v = (v << 4U) | d;
	}
	return v;
}

[[nodiscard]] inline std::optional<char> fp_hex2_byte(
	char const *p) noexcept {
	std::uint32_t const hi = fp_hex_digit(p[0]);
	std::uint32_t const lo = fp_hex_digit(p[1]);
	if ((hi | lo) >= 16U) {
		return std::nullopt;
	}
	return static_cast<char>((hi << 4U) | lo);
}

// Owned-string decode with inline escape handling (including \uXXXX and
// surrogate pairs). Bails on non-ASCII bytes (UTF-8 validation stays in the
// slow path) and on invalid escapes. Kept out of line so the common
// escape-free case (handled by fp_parse_string_owned below) stays small and
// inlinable without paying this function's spill-heavy prologue.
template<class String>
[[nodiscard]] [[gnu::noinline]] FpStatus fp_parse_string_owned_escaped(
	FpCursor &c,
	String &out,
	std::size_t max_string) noexcept {
	char const *const body_start = c.p;
	char const *p = c.p;
	char const *const end = c.end;
	out.clear();
	for (;;) {
		std::size_t const n = static_cast<std::size_t>(end - p);
		std::size_t run = 0;
		// Escape-dense strings: skip the SIMD call when the next byte is
		// already special.
		if (n != 0
			&& static_cast<unsigned char>(*p) >= 0x20U
			&& *p != '"'
			&& *p != '\\'
			&& static_cast<unsigned char>(*p) < 0x80U) {
			run = fp_scan_str_until_special(p, n);
		}
		if (run >= n) {
			return FpStatus::bail;
		}
		char const special = p[run];
		if (special == '"') {
			out.append(p, run);
			// Reader semantics: max_string_size bounds the raw body length;
			// decode additionally bounds the decoded length.
			if (out.size() > max_string || static_cast<std::size_t>(p + run - body_start) > max_string) {
				return FpStatus::bail;
			}
			c.p = p + run + 1;
			return FpStatus::ok;
		}
		if (special != '\\') {
			// Control char or non-ASCII: slow path validates and reports.
			return FpStatus::bail;
		}
		out.append(p, run);
		p += run + 1; // consume backslash
		if (p >= end) {
			return FpStatus::bail;
		}
		char decoded{};
		bool simple = true;
		switch (*p) {
		case '"' : decoded = '"'; break;
		case '\\': decoded = '\\'; break;
		case '/' : decoded = '/'; break;
		case 'b' : decoded = '\b'; break;
		case 'f' : decoded = '\f'; break;
		case 'n' : decoded = '\n'; break;
		case 'r' : decoded = '\r'; break;
		case 't' : decoded = '\t'; break;
		case 'u':
			{
				simple = false;
				++p;
				if (p + 4 > end) {
					return FpStatus::bail;
				}
				if (p[0] == '0' && p[1] == '0') {
					auto const byte = fp_hex2_byte(p + 2);
					if (!byte) {
						return FpStatus::bail;
					}
					auto const cp = static_cast<std::uint32_t>(static_cast<unsigned char>(*byte));
					if (cp < 0x80U) {
						out.push_back(static_cast<char>(cp));
						p += 4;
						break;
					}
				}
				auto cp_opt = fp_hex4(p);
				if (!cp_opt) {
					return FpStatus::bail;
				}
				std::uint32_t cp = *cp_opt;
				p += 4;
				std::optional<std::uint32_t> low;
				if (detail::is_high_surrogate(cp)) {
					// High surrogate: a \uXXXX low surrogate must follow.
					if (end - p < 6 || p[0] != '\\' || p[1] != 'u') {
						return FpStatus::bail;
					}
					low = fp_hex4(p + 2);
					if (!low) {
						return FpStatus::bail;
					}
					p += 6;
				}
				auto const resolved = detail::resolve_utf16_surrogate(cp, low);
				if (!resolved) {
					return FpStatus::bail;
				}
				cp = resolved.code_point;
				// Append UTF-8.
				if (cp < 0x80U) {
					out.push_back(static_cast<char>(cp));
				} else if (cp < 0x800U) {
					char const buf[2]{static_cast<char>(0xC0U | (cp >> 6U)), static_cast<char>(0x80U | (cp & 0x3FU))};
					out.append(buf, 2);
				} else if (cp < 0x10000U) {
					char const buf[3]{
						static_cast<char>(0xE0U | (cp >> 12U)),
						static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)),
						static_cast<char>(0x80U | (cp & 0x3FU))};
					out.append(buf, 3);
				} else {
					char const buf[4]{
						static_cast<char>(0xF0U | (cp >> 18U)),
						static_cast<char>(0x80U | ((cp >> 12U) & 0x3FU)),
						static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)),
						static_cast<char>(0x80U | (cp & 0x3FU))};
					out.append(buf, 4);
				}
				break;
			}
		default: return FpStatus::bail;
		}
		if (simple) {
			out.push_back(decoded);
			++p;
		}
		if (out.size() > max_string) {
			return FpStatus::bail;
		}
	}
}

// Common case: an escape-free, all-ASCII string. Scan once to the closing
// quote and copy in a single pass with no zero-fill; delegate anything with
// escapes, control bytes, or non-ASCII to the out-of-line escaped decoder.
template<class String>
[[nodiscard]] inline FpStatus fp_parse_string_owned(
	FpCursor &c,
	String &out,
	std::size_t max_string) noexcept {
	char const *const p = c.p;
	std::size_t const n = c.remaining();
	std::size_t const run = fp_scan_str_until_special(p, n);
	if (run < n && p[run] == '"') [[likely]] {
		if (run > max_string) [[unlikely]] {
			return FpStatus::bail;
		}
		out.resize_and_overwrite(run, [p, run](char *buf, std::size_t) noexcept {
			std::memcpy(buf, p, run);
			return run;
		});
		c.p = p + run + 1;
		return FpStatus::ok;
	}
	return fp_parse_string_owned_escaped(c, out, max_string);
}

// Resolved limits/policies for one fast-path decode.
struct FpLimits {
	std::size_t max_string;
	std::uint32_t max_depth;
	DuplicateKeyPolicy duplicate_key;
	UnknownMemberPolicy unknown_members;
};

// Skip any well-formed value (used for ignored unknown members). Bails on
// anything suspicious; depth-checked.
[[nodiscard]] inline FpStatus fp_skip_value(FpCursor &c,
											FpLimits const &lim) noexcept; // forward

[[nodiscard]] inline FpStatus fp_skip_string(
	FpCursor &c,
	std::size_t max_string) noexcept {
	// Caller consumed the opening quote. Skips past the closing quote while
	// validating escapes (the reader validates skipped values too, so the
	// fast path must not accept what the slow path would reject). Bails on
	// \uXXXX escapes and non-ASCII (full validation is the slow path's job).
	char const *p = c.p;
	char const *const end = c.end;
	char const *const body_start = p;
	for (;;) {
		std::size_t const n = static_cast<std::size_t>(end - p);
		std::size_t const run = detail::simd::scan_str_until_special(p, n);
		if (run >= n) {
			return FpStatus::bail;
		}
		char const special = p[run];
		p += run;
		if (special == '"') {
			// Reader limit semantics: raw body length (between quotes) is
			// what max_string_size bounds.
			if (static_cast<std::size_t>(p - body_start) > max_string) {
				return FpStatus::bail;
			}
			c.p = p + 1;
			return FpStatus::ok;
		}
		if (special == '\\') {
			if (p + 2 > end) {
				return FpStatus::bail;
			}
			char const esc = p[1];
			if (esc != '"'
				&& esc != '\\'
				&& esc != '/'
				&& esc != 'b'
				&& esc != 'f'
				&& esc != 'n'
				&& esc != 'r'
				&& esc != 't') {
				// \uXXXX or invalid escape: slow path validates and reports.
				return FpStatus::bail;
			}
			p += 2;
			continue;
		}
		// Control char or non-ASCII inside ignored string: bail so the slow
		// path runs full validation (it may legitimately reject).
		return FpStatus::bail;
	}
}

[[nodiscard]] inline FpStatus fp_skip_number(
	FpCursor &c) noexcept {
	char const *p = c.p;
	char const *const end = c.end;
	if (p < end && *p == '-') {
		++p;
	}
	if (p >= end || *p < '0' || *p > '9') {
		return FpStatus::bail;
	}
	bool const starts_zero = *p == '0';
	++p;
	if (starts_zero && p < end && *p >= '0' && *p <= '9') {
		return FpStatus::bail;
	}
	p += fp_scan_digits(p, static_cast<std::size_t>(end - p));
	if (p < end && *p == '.') {
		++p;
		if (p >= end || *p < '0' || *p > '9') {
			return FpStatus::bail;
		}
		p += fp_scan_digits(p, static_cast<std::size_t>(end - p));
	}
	if (p < end && (*p == 'e' || *p == 'E')) {
		++p;
		if (p < end && (*p == '+' || *p == '-')) {
			++p;
		}
		if (p >= end || *p < '0' || *p > '9') {
			return FpStatus::bail;
		}
		p += fp_scan_digits(p, static_cast<std::size_t>(end - p));
	}
	if (static_cast<std::size_t>(p - c.p) > kMaxNumberLexemeLen) {
		return FpStatus::bail;
	}
	c.p = p;
	return FpStatus::ok;
}

[[nodiscard]] inline FpStatus fp_skip_value(
	FpCursor &c,
	FpLimits const &lim) noexcept {
	if (c.depth > detail::kRecursiveDepthCeiling || c.depth > lim.max_depth) {
		return FpStatus::bail;
	}
	c.skip_ws();
	if (c.at_end()) {
		return FpStatus::bail;
	}
	char const ch = *c.p;
	if (ch == '"') {
		++c.p;
		return fp_skip_string(c, lim.max_string);
	}
	if (ch == '-' || (ch >= '0' && ch <= '9')) {
		return fp_skip_number(c);
	}
	if (ch == 't') {
		if (c.remaining() < 4 || std::memcmp(c.p, "true", 4) != 0) {
			return FpStatus::bail;
		}
		c.p += 4;
		return FpStatus::ok;
	}
	if (ch == 'f') {
		if (c.remaining() < 5 || std::memcmp(c.p, "false", 5) != 0) {
			return FpStatus::bail;
		}
		c.p += 5;
		return FpStatus::ok;
	}
	if (ch == 'n') {
		if (c.remaining() < 4 || std::memcmp(c.p, "null", 4) != 0) {
			return FpStatus::bail;
		}
		c.p += 4;
		return FpStatus::ok;
	}
	if (ch == '{') {
		if (c.depth + 1 > lim.max_depth) {
			return FpStatus::bail;
		}
		++c.depth;
		++c.p;
		c.skip_ws();
		if (!c.at_end() && *c.p == '}') {
			++c.p;
			--c.depth;
			return FpStatus::ok;
		}
		for (;;) {
			c.skip_ws();
			if (c.at_end() || *c.p != '"') {
				return FpStatus::bail;
			}
			++c.p;
			if (fp_skip_string(c, lim.max_string) != FpStatus::ok) {
				return FpStatus::bail;
			}
			c.skip_ws();
			if (c.at_end() || *c.p != ':') {
				return FpStatus::bail;
			}
			++c.p;
			if (fp_skip_value(c, lim) != FpStatus::ok) {
				return FpStatus::bail;
			}
			c.skip_ws();
			if (c.at_end()) {
				return FpStatus::bail;
			}
			if (*c.p == ',') {
				++c.p;
				continue;
			}
			if (*c.p == '}') {
				++c.p;
				--c.depth;
				return FpStatus::ok;
			}
			return FpStatus::bail;
		}
	}
	if (ch == '[') {
		if (c.depth + 1 > lim.max_depth) {
			return FpStatus::bail;
		}
		++c.depth;
		++c.p;
		c.skip_ws();
		if (!c.at_end() && *c.p == ']') {
			++c.p;
			--c.depth;
			return FpStatus::ok;
		}
		for (;;) {
			if (fp_skip_value(c, lim) != FpStatus::ok) {
				return FpStatus::bail;
			}
			c.skip_ws();
			if (c.at_end()) {
				return FpStatus::bail;
			}
			if (*c.p == ',') {
				++c.p;
				continue;
			}
			if (*c.p == ']') {
				++c.p;
				--c.depth;
				return FpStatus::ok;
			}
			return FpStatus::bail;
		}
	}
	return FpStatus::bail;
}

// ---------------------------------------------------------------------------
// Supported-type trait: the fast path only handles a closed set of member
// types; everything else bails to the JsonReader-based decoder.
// ---------------------------------------------------------------------------

template<class T, class... Seen>
struct fp_supported : std::false_type {};
template<class... Seen>
struct fp_supported<bool, Seen...> : std::true_type {};
template<class T, class... Seen>
	requires(std::integral<T> && !std::same_as<T, bool>)
struct fp_supported<T, Seen...> : std::true_type {};
template<class T, class... Seen>
	requires std::floating_point<T>
struct fp_supported<T, Seen...> : std::true_type {};
template<class Traits, class Alloc, class... Seen>
struct fp_supported<std::basic_string<char, Traits, Alloc>, Seen...> : std::true_type {};
template<class T, class... Seen>
struct fp_supported<std::optional<T>, Seen...> : fp_supported<std::remove_cvref_t<T>, Seen...> {};
template<class T, class Alloc, class... Seen>
struct fp_supported<std::vector<T, Alloc>, Seen...> : fp_supported<std::remove_cvref_t<T>, Seen...> {};
template<class T, std::size_t N, class... Seen>
struct fp_supported<std::array<T, N>, Seen...>
	: std::bool_constant<(std::integral<T> && !std::same_as<T, bool>) || std::floating_point<T>> {};

template<class T, class... Seen>
consteval bool fp_members_all_supported() {
	using MembersTuple = std::remove_cvref_t<decltype(conflux::json::JsonMembers<T>::members())>;
	constexpr std::size_t member_count = std::tuple_size_v<MembersTuple>;
	if constexpr (
		(std::same_as<T, Seen> || ...) || member_count > 64U || json_members_duplicate_name<T>().has_value()) {
		return false;
	} else {
		return []<std::size_t... Is>(std::index_sequence<Is...>) {
			return (
				fp_supported<
					std::remove_cvref_t<json_member_entry_value_type_t<std::tuple_element_t<Is, MembersTuple>>>,
					T,
					Seen...>::value
				&& ...);
		}(std::make_index_sequence<member_count>{});
	}
}

template<class T, class... Seen>
	requires(has_members_spec<T>::value && !has_codec_spec<T>::value)
struct fp_supported<T, Seen...> : std::bool_constant<fp_members_all_supported<T, Seen...>()> {};

template<class T>
inline constexpr bool fp_supported_v = fp_supported<std::remove_cvref_t<T>>::value;

// ---------------------------------------------------------------------------
// Fast key lookup: open-addressing table keyed on the first 8 bytes of the
// member name (as a little-endian uint64) plus its length. One unaligned
// load + multiply-shift hash + probe replaces the per-character FNV hash.
// ---------------------------------------------------------------------------

[[nodiscard]] consteval std::uint64_t fp_key_prefix64_ct(
	std::string_view name) noexcept {
	std::uint64_t v = 0;
	std::size_t const n = name.size() < 8U ? name.size() : 8U;
	for (std::size_t i = 0; i < n; ++i) {
		v |= static_cast<std::uint64_t>(static_cast<unsigned char>(name[i])) << (i * 8U);
	}
	return v;
}

// Runtime prefix load: reads 8 bytes when safely within the buffer, masks to
// the key length. Falls back to a byte loop near the end of the input.
[[nodiscard]] inline std::uint64_t fp_key_prefix64(
	char const *key,
	std::size_t len,
	char const *input_end) noexcept {
	std::uint64_t v = 0;
	if (key + 8 <= input_end) {
		std::memcpy(&v, key, 8);
		if (len < 8U) {
			v &= (std::uint64_t{1} << (len * 8U)) - 1U;
		}
	} else {
		std::size_t const n = len < 8U ? len : 8U;
		for (std::size_t i = 0; i < n; ++i) {
			v |= static_cast<std::uint64_t>(static_cast<unsigned char>(key[i])) << (i * 8U);
		}
	}
	return v;
}

struct FpKeySlot {
	std::uint64_t prefix{};
	std::uint32_t len{};
	std::uint32_t index{}; // member index + 1; 0 = empty
};

[[nodiscard]] consteval std::size_t fp_key_table_capacity(
	std::size_t member_count) noexcept {
	std::size_t cap = 4;
	while (cap < member_count * 2U) {
		cap <<= 1U;
	}
	return cap;
}

inline constexpr std::uint64_t kFpKeyHashMul = 0x9E3779B97F4A7C15ULL;

template<class T>
struct FpKeyTable {
	using MembersTuple = std::remove_cvref_t<decltype(conflux::json::JsonMembers<T>::members())>;
	static constexpr std::size_t kMemberCount = std::tuple_size_v<MembersTuple>;
	static constexpr std::size_t kCapacity = fp_key_table_capacity(kMemberCount);
	static constexpr std::size_t kMask = kCapacity - 1U;
	std::array<FpKeySlot, kCapacity> slots{};
	bool valid{true}; // false if any two keys collide on (prefix, len) - then memcmp is needed

	consteval FpKeyTable() {
		auto const members = conflux::json::JsonMembers<T>::members();
		[&]<std::size_t... Is>(std::index_sequence<Is...>) {
			(insert(jm_member(get<Is>(members)).name, Is), ...);
		}(std::make_index_sequence<kMemberCount>{});
	}

	consteval void insert(
		std::string_view name,
		std::size_t index) {
		std::uint64_t const prefix = fp_key_prefix64_ct(name);
		// Two members sharing (prefix, len) cannot be distinguished without a
		// full memcmp; mark the table unusable (extremely rare: requires
		// names identical in the first 8 bytes and equal length > 8).
		for (auto const &s: slots) {
			if (s.index != 0 && s.prefix == prefix && s.len == name.size()) {
				valid = false;
			}
		}
		std::size_t pos = ((prefix * kFpKeyHashMul) >> 32U) & kMask;
		while (slots[pos].index != 0) {
			pos = (pos + 1U) & kMask;
		}
		slots[pos] = FpKeySlot{
			.prefix = prefix,
			.len = static_cast<std::uint32_t>(name.size()),
			.index = static_cast<std::uint32_t>(index + 1U)};
	}

	// Returns member index, or kMemberCount if not found.
	[[nodiscard]] std::size_t find(
		char const *key,
		std::size_t len,
		char const *input_end,
		std::array<std::string_view, kMemberCount> const &names) const noexcept {
		std::uint64_t const prefix = fp_key_prefix64(key, len, input_end);
		std::size_t pos = ((prefix * kFpKeyHashMul) >> 32U) & kMask;
		for (;;) {
			FpKeySlot const &s = slots[pos];
			if (s.index == 0) {
				return kMemberCount;
			}
			if (s.prefix == prefix && s.len == len) {
				std::size_t const idx = s.index - 1U;
				// Names longer than 8 bytes need a tail comparison.
				if (len <= 8U || std::memcmp(names[idx].data() + 8, key + 8, len - 8U) == 0) {
					return idx;
				}
			}
			pos = (pos + 1U) & kMask;
		}
	}
};

template<class T>
inline constexpr FpKeyTable<T> fp_key_table_v{};

template<class T>
inline constexpr auto fp_member_names_v = [] {
	using MembersTuple = std::remove_cvref_t<decltype(conflux::json::JsonMembers<T>::members())>;
	constexpr std::size_t member_count = std::tuple_size_v<MembersTuple>;
	auto const members = conflux::json::JsonMembers<T>::members();
	return [&]<std::size_t... Is>(std::index_sequence<Is...>) {
		return std::array<std::string_view, member_count>{jm_member(get<Is>(members)).name...};
	}(std::make_index_sequence<member_count>{});
}();

// ---------------------------------------------------------------------------
// Value decode dispatch
// ---------------------------------------------------------------------------

template<class E>
[[nodiscard]] consteval std::size_t fp_vector_min_bytes_per_element() noexcept {
	if constexpr (is_fixed_numeric_array_v<E>) {
		return std::tuple_size_v<E> * 2U + 1U;
	} else if constexpr (std::integral<E> && !std::same_as<E, bool>) {
		return 2U;
	} else if constexpr (std::floating_point<E>) {
		return 4U;
	} else if constexpr (std::same_as<E, bool>) {
		return 5U;
	} else if constexpr (is_basic_string_of_char_v<E>) {
		return 4U;
	} else {
		return 8U;
	}
}

template<class E>
[[nodiscard]] inline std::size_t fp_vector_initial_reserve(
	std::size_t remaining) noexcept {
	constexpr std::size_t kMaxInitialReserveBytes = [] {
		if constexpr (is_fixed_numeric_array_v<E>) {
			return 512U;
		} else if constexpr (
			(std::integral<E> && !std::same_as<E, bool>) || std::floating_point<E> || std::same_as<E, bool>) {
			return 64U;
		} else if constexpr (is_basic_string_of_char_v<E>) {
			return 128U;
		} else {
			return 512U;
		}
	}();
	constexpr std::size_t kMaxInitialReserve =
		std::max<std::size_t>(4U, kMaxInitialReserveBytes / std::max<std::size_t>(sizeof(E), 1U));
	std::size_t const estimated = remaining / fp_vector_min_bytes_per_element<E>();
	return std::min<std::size_t>(kMaxInitialReserve, std::max<std::size_t>(4U, estimated));
}

template<class T>
[[nodiscard]] FpStatus fp_decode_struct(T &out, FpCursor &c, FpLimits const &lim) noexcept;

template<class T>
[[nodiscard]] [[gnu::always_inline]] inline FpStatus fp_decode_value(T &out, FpCursor &c, FpLimits const &lim) noexcept;

template<class T>
	requires is_vector_of_v<T>
[[nodiscard]] inline FpStatus fp_decode_vector(
	T &out,
	FpCursor &c,
	FpLimits const &lim) noexcept {
	using E = typename T::value_type;
	if (*c.p != '[') {
		return FpStatus::bail;
	}
	if (c.depth + 1 > lim.max_depth) {
		return FpStatus::bail;
	}
	++c.depth;
	++c.p;
	std::size_t string_reuse_index = 0;
	if constexpr (!is_basic_string_of_char_v<E>) {
		out.clear();
	}
	c.skip_ws();
	if (!c.at_end() && *c.p == ']') {
		++c.p;
		--c.depth;
		out.clear();
		return FpStatus::ok;
	}
	if (out.capacity() == 0) {
		out.reserve(fp_vector_initial_reserve<E>(c.remaining()));
	}
	for (;;) {
		if constexpr (
			(std::integral<E> && !std::same_as<E, bool>) || std::floating_point<E> || is_fixed_numeric_array_v<E>) {
			if (c.p >= c.end) {
				return FpStatus::bail;
			}
			if (static_cast<unsigned char>(*c.p) <= 0x20U) {
				c.skip_ws();
				if (c.p >= c.end) {
					return FpStatus::bail;
				}
			}
			E &slot = out.emplace_back();
			FpStatus st{};
			if constexpr (std::floating_point<E>) {
				st = fp_parse_floating<E>(c, slot);
			} else if constexpr (std::integral<E> && !std::same_as<E, bool>) {
				st = fp_parse_integer<E>(c, slot);
			} else {
				st = fp_decode_value<E>(slot, c, lim);
			}
			if (st != FpStatus::ok) {
				out.pop_back();
				return st;
			}
		} else {
			E *slot{};
			if constexpr (is_basic_string_of_char_v<E>) {
				if (string_reuse_index < out.size()) {
					slot = &out[string_reuse_index];
				} else {
					slot = &out.emplace_back();
				}
				++string_reuse_index;
			} else {
				slot = &out.emplace_back();
			}
			if (FpStatus const st = fp_decode_value<E>(*slot, c, lim); st != FpStatus::ok) {
				return st;
			}
		}
		if (c.at_end()) {
			return FpStatus::bail;
		}
		if (static_cast<unsigned char>(*c.p) <= 0x20U) {
			c.skip_ws();
			if (c.at_end()) {
				return FpStatus::bail;
			}
		}
		if (*c.p == ',') {
			++c.p;
			continue;
		}
		if (*c.p == ']') {
			++c.p;
			--c.depth;
			if constexpr (is_basic_string_of_char_v<E>) {
				out.resize(string_reuse_index);
			}
			return FpStatus::ok;
		}
		return FpStatus::bail;
	}
}

template<class T>
	requires is_fixed_numeric_array_v<T>
[[nodiscard]] inline FpStatus fp_decode_fixed_numeric_array(
	T &out,
	FpCursor &c,
	FpLimits const &lim) noexcept {
	using E = typename T::value_type;
	constexpr std::size_t N = std::tuple_size_v<T>;
	if (*c.p != '[') {
		return FpStatus::bail;
	}
	if (c.depth + 1 > lim.max_depth) {
		return FpStatus::bail;
	}
	++c.depth;
	++c.p;
	for (std::size_t i = 0; i < N; ++i) {
		if (c.p >= c.end) {
			return FpStatus::bail;
		}
		if (static_cast<unsigned char>(*c.p) <= 0x20U) {
			c.skip_ws();
			if (c.p >= c.end) {
				return FpStatus::bail;
			}
		}
		FpStatus st{};
		if constexpr (std::floating_point<E>) {
			st = fp_parse_floating<E>(c, out[i]);
		} else {
			st = fp_parse_integer<E>(c, out[i]);
		}
		if (st != FpStatus::ok) {
			return FpStatus::bail;
		}
		if (c.p >= c.end) {
			return FpStatus::bail;
		}
		if (static_cast<unsigned char>(*c.p) <= 0x20U) {
			c.skip_ws();
			if (c.p >= c.end) {
				return FpStatus::bail;
			}
		}
		if (i + 1U < N) {
			if (*c.p != ',') {
				return FpStatus::bail;
			}
			++c.p;
		}
	}
	if (c.p >= c.end || *c.p != ']') {
		return FpStatus::bail;
	}
	++c.p;
	--c.depth;
	return FpStatus::ok;
}

[[nodiscard]] [[gnu::always_inline]] inline FpStatus fp_decode_bool(
	bool &out,
	FpCursor &c) noexcept {
	if (*c.p == 't') {
		if (c.remaining() < 4 || std::memcmp(c.p, "true", 4) != 0) {
			return FpStatus::bail;
		}
		c.p += 4;
		out = true;
		return FpStatus::ok;
	}
	if (*c.p == 'f') {
		if (c.remaining() < 5 || std::memcmp(c.p, "false", 5) != 0) {
			return FpStatus::bail;
		}
		c.p += 5;
		out = false;
		return FpStatus::ok;
	}
	return FpStatus::bail;
}

template<class T>
	requires is_basic_string_of_char_v<T>
[[nodiscard]] inline FpStatus fp_decode_string(
	T &out,
	FpCursor &c,
	FpLimits const &lim) noexcept {
	if (*c.p != '"') {
		return FpStatus::bail;
	}
	++c.p;
	return fp_parse_string_owned(c, out, lim.max_string);
}

template<class T>
	requires is_optional<T>::value
[[nodiscard]] inline FpStatus fp_decode_optional(
	T &out,
	FpCursor &c,
	FpLimits const &lim) noexcept {
	using Inner = typename T::value_type;
	if (*c.p == 'n') {
		if (c.remaining() < 4 || std::memcmp(c.p, "null", 4) != 0) {
			return FpStatus::bail;
		}
		c.p += 4;
		out.reset();
		return FpStatus::ok;
	}
	out.emplace();
	if (FpStatus const st = fp_decode_value<Inner>(*out, c, lim); st != FpStatus::ok) {
		out.reset();
		return st;
	}
	return FpStatus::ok;
}

template<class T>
[[nodiscard]] [[gnu::always_inline]] inline FpStatus fp_decode_value(
	T &out,
	FpCursor &c,
	FpLimits const &lim) noexcept {
	c.skip_ws();
	if (c.at_end()) {
		return FpStatus::bail;
	}
	if constexpr (std::same_as<T, bool>) {
		return fp_decode_bool(out, c);
	} else if constexpr (std::integral<T> && !std::same_as<T, bool>) {
		return fp_parse_integer<T>(c, out);
	} else if constexpr (std::floating_point<T>) {
		return fp_parse_floating<T>(c, out);
	} else if constexpr (is_basic_string_of_char_v<T>) {
		return fp_decode_string(out, c, lim);
	} else if constexpr (is_optional<T>::value) {
		return fp_decode_optional(out, c, lim);
	} else if constexpr (is_vector_of_v<T>) {
		return fp_decode_vector<T>(out, c, lim);
	} else if constexpr (is_fixed_numeric_array_v<T>) {
		return fp_decode_fixed_numeric_array<T>(out, c, lim);
	} else if constexpr (has_members_spec<T>::value) {
		return fp_decode_struct<T>(out, c, lim);
	} else {
		return FpStatus::bail;
	}
}

// ---------------------------------------------------------------------------
// Struct (JsonMembers) decode with declaration-order cursor heuristic
// ---------------------------------------------------------------------------

template<class T, std::size_t I>
[[nodiscard]] [[gnu::always_inline]] inline FpStatus fp_decode_member_at(
	T &out,
	FpCursor &c,
	FpLimits const &lim) noexcept {
	auto const members = conflux::json::JsonMembers<T>::members();
	auto const &entry = get<I>(members);
	auto const &m = jm_member(entry);
	using M = std::remove_reference_t<decltype(out.*m.pointer)>;
	if (FpStatus const st = fp_decode_value<M>(out.*m.pointer, c, lim); st != FpStatus::ok) {
		return st;
	}
	auto cfn = jm_constraint(entry);
	if (cfn != nullptr) {
		if (auto cr = cfn(out.*m.pointer); !cr) {
			// Constraint violation: slow path re-runs and reports it.
			return FpStatus::bail;
		}
	}
	return FpStatus::ok;
}

template<class T, std::size_t I = 0>
[[nodiscard]] inline bool fp_match_member_key_by_index(
	std::size_t idx,
	FpCursor &c,
	std::size_t max_string,
	bool *consumed_colon) noexcept {
	constexpr std::size_t N =
		std::tuple_size_v<std::remove_cvref_t<decltype(conflux::json::JsonMembers<T>::members())>>;
	if constexpr (I >= N) {
		return false;
	} else {
		if (idx == I) {
			constexpr auto members = conflux::json::JsonMembers<T>::members();
			constexpr std::string_view name = jm_member(get<I>(members)).name;
			if constexpr (json_member_raw_name_fast_path_safe(name)) {
				constexpr auto raw_name = name.empty() ? std::string_view{""} : name;
				return fp_match_plain_key(c, raw_name, max_string, consumed_colon);
			} else {
				return false;
			}
		}
		return fp_match_member_key_by_index<T, I + 1U>(idx, c, max_string, consumed_colon);
	}
}

template<class T, std::size_t I = 0>
[[nodiscard]] inline FpStatus fp_decode_member_by_index(
	std::size_t idx,
	T &out,
	FpCursor &c,
	FpLimits const &lim) noexcept {
	constexpr std::size_t N =
		std::tuple_size_v<std::remove_cvref_t<decltype(conflux::json::JsonMembers<T>::members())>>;
	if constexpr (I >= N) {
		return FpStatus::bail;
	} else {
		if (idx == I) {
			return fp_decode_member_at<T, I>(out, c, lim);
		}
		return fp_decode_member_by_index<T, I + 1U>(idx, out, c, lim);
	}
}

template<class T>
struct FpMemberMeta {
	std::string_view name;
	FpStatus (*decode)(T &, FpCursor &, FpLimits const &) noexcept;
	bool required;
};

template<class T, std::size_t... Is>
[[nodiscard]] consteval auto fp_make_member_meta(
	std::index_sequence<Is...>) {
	auto const members = conflux::json::JsonMembers<T>::members();
	using MembersTuple = std::remove_cvref_t<decltype(members)>;
	return std::array<FpMemberMeta<T>, sizeof...(Is)>{
		FpMemberMeta<T>{
						.name = jm_member(get<Is>(members)).name,
						.decode = &fp_decode_member_at<T, Is>,
						.required = !is_optional<
				std::remove_cvref_t<json_member_entry_value_type_t<std::tuple_element_t<Is, MembersTuple>>>>::value,
						}
        ...
    };
}

template<class T>
inline constexpr auto fp_member_meta_v = [] {
	using MembersTuple = std::remove_cvref_t<decltype(conflux::json::JsonMembers<T>::members())>;
	constexpr std::size_t member_count = std::tuple_size_v<MembersTuple>;
	return fp_make_member_meta<T>(std::make_index_sequence<member_count>{});
}();

template<class T>
inline constexpr std::uint64_t fp_required_presence_mask_v = [] {
	std::uint64_t mask = 0;
	for (std::size_t i = 0; i < fp_member_meta_v<T>.size(); ++i) {
		if (fp_member_meta_v<T>[i].required) {
			mask |= std::uint64_t{1} << i;
		}
	}
	return mask;
}();

[[nodiscard]] inline FpStatus fp_handle_unknown_member(
	FpCursor &c,
	FpLimits const &lim,
	std::string_view key_name) noexcept {
	if (lim.unknown_members == UnknownMemberPolicy::reject) {
		c.error = FpError{.code = JsonIssueCode::invalid_value, .member_name = key_name};
		return FpStatus::error;
	}
	if (fp_skip_value(c, lim) != FpStatus::ok) {
		return FpStatus::bail;
	}
	return FpStatus::ok;
}

[[nodiscard]] inline FpStatus fp_handle_duplicate_member(
	FpCursor &c,
	FpLimits const &lim,
	std::string_view member_name,
	bool &decode_value) noexcept {
	if (lim.duplicate_key == DuplicateKeyPolicy::reject) {
		c.error = FpError{.code = JsonIssueCode::duplicate_member, .member_name = member_name};
		return FpStatus::error;
	}
	if (lim.duplicate_key == DuplicateKeyPolicy::first_wins) {
		if (fp_skip_value(c, lim) != FpStatus::ok) {
			return FpStatus::bail;
		}
		decode_value = false;
		return FpStatus::ok;
	}
	decode_value = true;
	return FpStatus::ok;
}

template<class T>
[[nodiscard]] FpStatus fp_validate_required_members(
	FpCursor &c,
	std::uint64_t presence) noexcept {
	auto const &meta = fp_member_meta_v<T>;
	if ((presence & fp_required_presence_mask_v<T>) == fp_required_presence_mask_v<T>) {
		return FpStatus::ok;
	}
	for (std::size_t i = 0; i < meta.size(); ++i) {
		if (meta[i].required && (presence & (std::uint64_t{1} << i)) == 0U) {
			c.error = FpError{.code = JsonIssueCode::missing_member, .member_name = meta[i].name};
			return FpStatus::error;
		}
	}
	return FpStatus::ok;
}

template<class T>
[[nodiscard]] FpStatus fp_decode_struct(
	T &out,
	FpCursor &c,
	FpLimits const &lim) noexcept {
	auto const &meta = fp_member_meta_v<T>;
	constexpr std::size_t N = fp_member_meta_v<T>.size();

	if (c.at_end() || *c.p != '{') {
		return FpStatus::bail;
	}
	if (c.depth + 1 > lim.max_depth) {
		return FpStatus::bail;
	}
	++c.depth;
	++c.p;

	std::uint64_t presence = 0;
	// Adaptive prediction: documents usually present members in a fixed
	// pattern (declaration order, reverse, strided). Predict next = prev +
	// stride; on a miss fall back to the prefix-hash table and re-learn the
	// stride. First key predicts member 0.
	std::size_t prev_idx = N;
	std::ptrdiff_t stride = 1;
	bool first = true;

	for (;;) {
		c.skip_ws();
		if (c.at_end()) {
			return FpStatus::bail;
		}
		if (*c.p == '}') {
			++c.p;
			--c.depth;
			break;
		}
		if (!first) {
			if (*c.p != ',') {
				return FpStatus::bail;
			}
			++c.p;
			c.skip_ws();
			if (c.at_end()) {
				return FpStatus::bail;
			}
		}
		first = false;

		// --- key ---
		if (*c.p != '"') {
			return FpStatus::bail;
		}
		++c.p;
		std::size_t idx = N;
		FpStringView key{};
		std::string_view key_name{};
		bool consumed_colon = false;
		std::ptrdiff_t predicted = 0;
		if constexpr (N != 1U) {
			predicted = prev_idx == N ? std::ptrdiff_t{0} : static_cast<std::ptrdiff_t>(prev_idx) + stride;
		}
		if (predicted >= 0
			&& predicted < static_cast<std::ptrdiff_t>(N)
			&& fp_match_member_key_by_index<T>(static_cast<std::size_t>(predicted), c, lim.max_string, &consumed_colon))
			[[likely]] {
			idx = static_cast<std::size_t>(predicted);
			key_name = meta[idx].name;
		} else {
			if (fp_scan_plain_string(c, key, lim.max_string) != FpStatus::ok) {
				// Escaped or non-ASCII key: slow path handles decode + match.
				return FpStatus::bail;
			}
			key_name = std::string_view{key.data, key.size};
		}

		if (!consumed_colon) {
			c.skip_ws();
			if (c.at_end() || *c.p != ':') {
				return FpStatus::bail;
			}
			++c.p;
		}

		// --- match ---
		if (idx == N) {
			if constexpr (N > kJsonMemberLinearLookupLimit) {
				if constexpr (fp_key_table_v<T>.valid) {
					idx = fp_key_table_v<T>.find(key.data, key.size, c.end, fp_member_names_v<T>);
				} else {
					if (auto const *e = find_json_member_lookup_entry<T>(key_name); e != nullptr) {
						idx = e->index;
					}
				}
			} else {
				for (std::size_t i = 0; i < N; ++i) {
					if (key_name == meta[i].name) {
						idx = i;
						break;
					}
				}
			}
		}

		if (idx == N) {
			if (FpStatus const st = fp_handle_unknown_member(c, lim, key_name); st != FpStatus::ok) {
				return st;
			}
			continue;
		}

		if constexpr (N != 1U) {
			if (prev_idx != N) {
				stride = static_cast<std::ptrdiff_t>(idx) - static_cast<std::ptrdiff_t>(prev_idx);
			}
			prev_idx = idx;
		}

		// --- duplicates ---
		std::uint64_t const bit = std::uint64_t{1} << idx;
		if ((presence & bit) != 0U) [[unlikely]] {
			bool decode_value = true;
			if (FpStatus const st = fp_handle_duplicate_member(c, lim, meta[idx].name, decode_value);
				st != FpStatus::ok) {
				return st;
			}
			if (!decode_value) {
				continue;
			}
		}
		presence |= bit;

		// --- value ---
		FpStatus const st = [&]() noexcept {
			if constexpr (N == 1U) {
				return fp_decode_member_at<T, 0U>(out, c, lim);
			} else if constexpr (N <= 16U) {
				return fp_decode_member_by_index<T>(idx, out, c, lim);
			} else {
				return meta[idx].decode(out, c, lim);
			}
		}();
		if (st != FpStatus::ok) {
			return st;
		}
	}

	return fp_validate_required_members<T>(c, presence);
}

// ---------------------------------------------------------------------------
// Document entry point
// ---------------------------------------------------------------------------

template<class T>
[[nodiscard]] FpStatus fp_decode_document(
	T &out,
	FpError &out_error,
	std::string_view input,
	JsonParseOptions const &parse_opts,
	JsonDecodeOptions const &decode_opts) noexcept {
	// Only strict mode; JSON5 always uses the reader.
	if (parse_opts.mode != ParseMode::strict) {
		return FpStatus::bail;
	}
	// Limits: resolve to concrete values; "unlimited" maps to SIZE_MAX.
	std::size_t max_input = kDefaultMaxInput;
	if (parse_opts.max_input_size.is_unlimited()) {
		max_input = std::numeric_limits<std::size_t>::max();
	} else if (auto v = parse_opts.max_input_size.explicit_value()) {
		max_input = *v;
	}
	if (input.size() > max_input || input.size() >= std::numeric_limits<std::uint32_t>::max()) {
		return FpStatus::bail;
	}
	FpLimits lim{
		.max_string = kDefaultMaxString,
		.max_depth = static_cast<std::uint32_t>(kDefaultMaxDepth),
		.duplicate_key = parse_opts.duplicate_key,
		.unknown_members = decode_opts.unknown_members,
	};
	if (parse_opts.max_string_size.is_unlimited()) {
		lim.max_string = std::numeric_limits<std::size_t>::max();
	} else if (auto v = parse_opts.max_string_size.explicit_value()) {
		lim.max_string = *v;
	}
	if (parse_opts.max_depth.is_unlimited()) {
		lim.max_depth = std::numeric_limits<std::uint32_t>::max();
	} else if (auto v = parse_opts.max_depth.explicit_value()) {
		if (*v > std::numeric_limits<std::uint32_t>::max()) {
			lim.max_depth = std::numeric_limits<std::uint32_t>::max();
		} else {
			lim.max_depth = static_cast<std::uint32_t>(*v);
		}
	}

	FpCursor c{.p = input.data(), .end = input.data() + input.size()};
	c.skip_ws();
	FpStatus const st = fp_decode_value<T>(out, c, lim);
	if (st != FpStatus::ok) {
		out_error = c.error;
		return st;
	}
	// No trailing garbage allowed for full-document decode.
	c.skip_ws();
	if (!c.at_end()) {
		return FpStatus::bail;
	}
	return FpStatus::ok;
}

} // namespace fastpath

[[nodiscard]] [[gnu::cold, gnu::noinline]] inline std::expected<void, JsonError> decode_fast_path_error(
	fastpath::FpError const &fast_error) {
	std::string_view const name = fast_error.member_name;
	if (fast_error.code == JsonIssueCode::duplicate_member) {
		return std::unexpected(detail::duplicate_member_error(JsonStage::decode, name));
	}
	if (fast_error.code == JsonIssueCode::missing_member) {
		return std::unexpected(
			JsonError{
				.stage = JsonStage::decode,
				.code = JsonIssueCode::missing_member,
				.member_name = std::string{name},
				.message = std::format("missing member: {}", name)});
	}
	return std::unexpected(
		JsonError{
			.stage = JsonStage::decode,
			.code = JsonIssueCode::invalid_value,
			.member_name = std::string{name},
			.message = std::format("unknown member: {}", name)});
}

} // namespace detail
export template<class T>
std::expected<T, JsonError> decode(
	JsonReader &reader,
	JsonDecodeOptions const &opts) {
	return decode_full<T>(reader, opts);
}
export template<class T>
std::expected<T, JsonError> decode_direct(
	JsonReader &reader,
	JsonDecodeOptions const &opts,
	JsonDecodeScratch *scratch) {
	return detail::decode_with_reader<T>(reader, opts, scratch);
}
export template<class T>
std::expected<T, JsonError> decode_next(
	JsonReader &reader,
	JsonDecodeOptions const &opts) {
	return detail::decode_with_reader<T>(reader, opts);
}
export template<class T>
std::expected<T, JsonError> decode_full(
	JsonReader &reader,
	JsonDecodeOptions const &opts) {
	return detail::decode_full_with_reader<T>(reader, opts);
}

namespace detail {

template<ParseMode Mode, class T>
std::expected<void, JsonError> decode_full_into_slow(
	T &out,
	std::string_view input,
	JsonParseOptions const &parse_opts,
	JsonDecodeOptions const &decode_opts) {
	JsonReader reader{input, parse_opts};
	auto ne = reader.next_impl<Mode>();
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
	JsonDecodeScratch scratch;
	if (auto decoded = decode_into<Mode, T>(out, reader, **ne, decode_opts, &scratch); !decoded) {
		return decoded;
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
	return {};
}

} // namespace detail

export template<class T>
std::expected<void, JsonError> decode_full_into(
	T &out,
	std::string_view input,
	JsonParseOptions const &parse_opts,
	JsonDecodeOptions const &decode_opts) {
	T decoded_out{};
	// Fast path: cursor-based strict-JSON decode for supported member sets.
	// On any malformed/unsupported/limit-violating input it bails and the
	// JsonReader-based decoder below produces the authoritative result and
	// diagnostics. Duplicate/unknown/missing member rejections (which carry
	// no positional diagnostics) are produced directly.
	if constexpr (detail::fastpath::fp_supported_v<T>) {
		if (parse_opts.mode == ParseMode::strict) {
			detail::fastpath::FpError fast_error{};
			auto const st =
				detail::fastpath::fp_decode_document<T>(decoded_out, fast_error, input, parse_opts, decode_opts);
			if (st == detail::fastpath::FpStatus::ok) [[likely]] {
				out = std::move(decoded_out);
				return {};
			}
			if (st == detail::fastpath::FpStatus::error) [[unlikely]] {
				return detail::decode_fast_path_error(fast_error);
			}
		}
	}
	if (parse_opts.mode == ParseMode::strict) {
		auto decoded = detail::decode_full_into_slow<ParseMode::strict, T>(decoded_out, input, parse_opts, decode_opts);
		if (!decoded) {
			return decoded;
		}
		out = std::move(decoded_out);
		return {};
	}
	auto decoded = detail::decode_full_into_slow<ParseMode::json5, T>(decoded_out, input, parse_opts, decode_opts);
	if (!decoded) {
		return decoded;
	}
	out = std::move(decoded_out);
	return {};
}
export template<class T>
std::expected<T, JsonError> decode_full(
	std::string_view input,
	JsonParseOptions const &parse_opts,
	JsonDecodeOptions const &decode_opts) {
	T result{};
	if (auto decoded = decode_full_into<T>(result, input, parse_opts, decode_opts); !decoded) {
		return std::unexpected(std::move(decoded).error());
	}
	return result;
}
export template<class T>
std::expected<T, JsonError> decode_borrowed(
	std::string_view input,
	JsonParseOptions const &parse_opts = {},
	JsonDecodeOptions const &decode_opts = {}) {
	return decode_full<T>(input, parse_opts, decode_opts);
}
export template<class T>
std::expected<T, JsonError> decode_owned(
	std::string_view input,
	JsonParseOptions const &parse_opts = {},
	JsonDecodeOptions const &decode_opts = {}) {
	using Raw = std::remove_cvref_t<T>;
	if constexpr (json_contains_borrowed_view_v<Raw>) {
		static_assert(
			!json_contains_borrowed_view_v<Raw>,
			"decode_owned<T> is not lifetime-safe when T contains std::string_view/span fields");
	} else {
		return decode_borrowed<T>(input, parse_opts, decode_opts);
	}
}
namespace detail {

struct DomDecodeDepth {
	NodeRef node{};
	std::size_t depth{};
	bool active{};
};
inline thread_local DomDecodeDepth dom_decode_depth{};
struct DomDecodeDepthScope {
	DomDecodeDepth saved;
	explicit DomDecodeDepthScope(
		NodeRef node) noexcept
		: saved{dom_decode_depth} {
		dom_decode_depth = {
			.node = node,
			.depth = saved.active ? saved.depth + static_cast<std::size_t>(!is_same_node(saved.node, node)) : 0,
			.active = true};
	}
	~DomDecodeDepthScope() { dom_decode_depth = saved; }
};

template<class T>
std::expected<T, JsonError> decode_with_frames(
	NodeRef root,
	PathFrameStack &frames,
	JsonDecodeOptions const &opts) {
	DomDecodeDepthScope depth_scope{root};
	if (dom_decode_depth.depth > kRecursiveDepthCeiling) {
		return std::unexpected(
			JsonError{
				.stage = JsonStage::decode,
				.code = JsonIssueCode::nesting_too_deep,
				.path = materialize_path(frames),
				.message = "JSON DOM decoding depth limit exceeded"});
	}
	if constexpr (has_codec_spec<T>::value) {
		auto decoded = decode_codec<T>(root, opts);
		if (!decoded) {
			return std::unexpected(std::move(decoded).error().with_prefix(materialize_path(frames)));
		}
		return decoded;
	} else if constexpr (has_members_spec<T>::value) {
		if (auto duplicate = json_members_duplicate_name<T>(); duplicate) {
			return std::unexpected(duplicate_member_error(JsonStage::decode, *duplicate));
		}
		auto obj = root.as_object();
		if (!obj) {
			return std::unexpected(std::move(obj).error());
		}
		auto const members = conflux::json::JsonMembers<T>::members();
		using MembersTuple = std::remove_cvref_t<decltype(members)>;
		constexpr std::size_t kMemberCount = std::tuple_size_v<MembersTuple>;
		std::array<NodeRef, kMemberCount> member_values{};
		std::array<bool, kMemberCount> member_seen{};
		bool has_unknown = false;
		JsonError first_unknown;
		for (auto const &member: obj->members()) {
			bool matched = false;
			std::size_t field_idx = 0;
			apply(
				[&](auto const &...entries) {
					(([&] {
						 std::size_t const idx = field_idx++;
						 if (matched) {
							 return;
						 }
						 auto const &m = jm_member(entries);
						 if (member.name != m.name) {
							 return;
						 }
						 matched = true;
						 if (!member_seen[idx]) {
							 member_values[idx] = member.value;
							 member_seen[idx] = true;
						 }
					 }()),
					 ...);
				},
				members);
			if (!matched && opts.unknown_members == UnknownMemberPolicy::reject && !has_unknown) {
				has_unknown = true;
				first_unknown = JsonError{
					.stage = JsonStage::decode,
					.code = JsonIssueCode::invalid_value,
					.path = materialize_path(frames),
					.member_name = std::string{member.name},
					.message = std::format("unknown member: {}", member.name)};
			}
		}
		T result{};
		bool ok = true;
		JsonError first_err;
		std::size_t field_idx = 0;
		apply(
			[&](auto const &...entries) {
				(([&](auto const &entry) {
					 if (!ok) {
						 return;
					 }
					 std::size_t const idx = field_idx++;
					 auto const &m = jm_member(entry);
					 using M = std::remove_reference_t<decltype(result.*m.pointer)>;
					 if (!member_seen[idx]) {
						 if constexpr (is_optional<M>::value) {
							 result.*m.pointer = M{};
						 } else {
							 ok = false;
							 first_err = JsonError{
								 .stage = JsonStage::decode,
								 .code = JsonIssueCode::missing_member,
								 .path = materialize_path(frames),
								 .member_name = std::string{m.name},
								 .message = std::format("missing member: {}", m.name)};
						 }
						 return;
					 }
					 frames.push_back({PathFrame::Kind::member, m.name, 0});
					 auto decoded = decode_with_frames<M>(member_values[idx], frames, opts);
					 if (!decoded) {
						 ok = false;
						 first_err = std::move(decoded).error();
						 if (first_err.path.empty()) {
							 first_err.path = materialize_path(frames);
						 }
						 frames.pop_back();
						 return;
					 }
					 result.*m.pointer = std::move(*decoded);
					 auto cfn = jm_constraint(entry);
					 if (cfn != nullptr) {
						 if (auto cr = cfn(result.*m.pointer); !cr) {
							 ok = false;
							 first_err = std::move(cr).error().with_prefix(materialize_path(frames));
							 first_err.member_name = std::string{m.name};
							 if (first_err.path.empty()) {
								 first_err.path = materialize_path(frames);
							 }
						 }
					 }
					 frames.pop_back();
				 })(entries),
				 ...);
			},
			members);
		if (!ok) {
			return std::unexpected(std::move(first_err));
		}
		if (has_unknown) {
			return std::unexpected(std::move(first_unknown));
		}
		return result;
	} else {
		static_assert(false, "No JsonCodec<T> or conflux::json::JsonMembers<T> found for T");
	}
}

} // namespace detail
// decode<T> dispatch
export template<class T>
std::expected<T, JsonError> decode(
	NodeRef root,
	JsonDecodeOptions const &opts) {
	detail::PathFrameStack frames;
	return detail::decode_with_frames<T>(root, frames, opts);
}

} // namespace conflux::json
