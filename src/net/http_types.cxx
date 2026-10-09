module;
#include <arpa/inet.h>
#include <cctype>
#include <cerrno>
#include <ctime>
#include <locale.h>

export module conflux.net.http.types;
import std;
import conflux.types;
import conflux.utils;

namespace conflux::http {

struct HttpTimeLocale {
	locale_t value{::newlocale(LC_TIME_MASK, "C", nullptr)};
	HttpTimeLocale() {
		if (value == nullptr) {
			conflux::utils::eprintln(std::format("HTTP date locale initialization failed: errno={}", errno));
		}
	}
	HttpTimeLocale(HttpTimeLocale const &) = delete;
	HttpTimeLocale &operator =(HttpTimeLocale const &) = delete;
	~HttpTimeLocale() {
		if (value != nullptr) {
			::freelocale(value);
		}
	}
};
[[nodiscard]] locale_t http_time_locale() {
	static HttpTimeLocale const locale;
	return locale.value;
}

[[nodiscard]] constexpr unsigned char ascii_ci_fold(
	unsigned char c) noexcept {
	return c >= 'A' && c <= 'Z' ? static_cast<unsigned char>(c + ('a' - 'A')) : c;
}
[[nodiscard]] constexpr bool ascii_ci_equal(
	std::string_view lhs,
	std::string_view rhs) noexcept {
	return lhs.size() == rhs.size() && std::ranges::equal(lhs, rhs, [](unsigned char x, unsigned char y) {
			   return ascii_ci_fold(x) == ascii_ci_fold(y);
		   });
}

} // namespace conflux::http

export namespace conflux::http {

using conflux::utils::append_url_percent_encoded;
using conflux::utils::ascii_lower;
using conflux::utils::url_percent_encoded_size;

namespace detail {

[[nodiscard]] constexpr bool is_registered_host_char(
	char c) noexcept {
	return (c >= 'a' && c <= 'z')
		|| (c >= 'A' && c <= 'Z')
		|| (c >= '0' && c <= '9')
		|| std::string_view{"-._~!$&'()*+,;="}.find(c) != std::string_view::npos;
}

[[nodiscard]] bool is_valid_ip_literal(
	std::string_view literal) noexcept {
	if (literal.starts_with('v') || literal.starts_with('V')) {
		auto const dot = literal.find('.');
		return dot != std::string_view::npos
			&& dot > 1
			&& dot + 1 < literal.size()
			&& std::ranges::all_of(
				   literal.substr(1, dot - 1),
				   [](char c) { return conflux::utils::hex_char_to_int(c) >= 0; })
			&& std::ranges::all_of(literal.substr(dot + 1), [](char c) {
				   return is_registered_host_char(c) || c == ':';
			   });
	}
	std::array<char, INET6_ADDRSTRLEN> text{};
	if (literal.empty() || literal.size() >= text.size()) {
		return false;
	}
	std::ranges::copy(literal, text.data());
	in6_addr address{};
	return ::inet_pton(AF_INET6, text.data(), &address) == 1;
}

template<typename Duration>
	requires(std::same_as<Duration, std::chrono::milliseconds> || std::same_as<Duration, std::chrono::seconds>)
[[nodiscard]] std::chrono::steady_clock::time_point http_deadline_after(
	Duration timeout,
	std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now()) noexcept {
	using TP = std::chrono::steady_clock::time_point;
	auto const upper = std::chrono::duration_cast<Duration>(TP::max().time_since_epoch())
					 - std::chrono::ceil<Duration>(started.time_since_epoch());
	auto const lower = std::chrono::duration_cast<Duration>(TP::min().time_since_epoch())
					 - std::chrono::floor<Duration>(started.time_since_epoch());
	if (timeout >= upper) {
		return TP::max();
	}
	if (timeout <= lower) {
		return TP::min();
	}
	return started + timeout;
}

template<typename T>
void append_decimal(
	std::string &out,
	T value) {
	std::array<char, 32> buf{};
	auto const [ptr, ec] = std::to_chars(buf.data(), buf.data() + buf.size(), value);
	if (ec == std::errc{}) {
		out.append(buf.data(), static_cast<std::size_t>(ptr - buf.data()));
	}
}

template<typename T>
void append_hex(
	std::string &out,
	T value) {
	using U = std::make_unsigned_t<T>;
	std::array<char, sizeof(U) * 2> buf{};
	auto const converted = static_cast<U>(value);
	auto const [ptr, ec] = std::to_chars(buf.data(), buf.data() + buf.size(), converted, 16);
	if (ec == std::errc{}) {
		out.append(buf.data(), static_cast<std::size_t>(ptr - buf.data()));
	}
}

} // namespace detail

struct FieldHash {
	using is_transparent = void;
	bool ci{false};
	[[nodiscard]] std::size_t operator ()(
		std::string_view s) const noexcept {
		auto const hash = ci ? conflux::support::fnv1a64_ascii_fold(s) : conflux::support::fnv1a64(s);
		return static_cast<std::size_t>(hash);
	}
	[[nodiscard]] std::size_t operator ()(
		std::string const &s) const noexcept {
		return operator ()(std::string_view{s});
	}
};
struct FieldEq {
	using is_transparent = void;
	bool ci{false};
	[[nodiscard]] bool operator ()(
		std::string_view a,
		std::string_view b) const noexcept {
		return ci ? ascii_ci_equal(a, b) : a == b;
	}
	[[nodiscard]] bool operator ()(
		std::string const &a,
		std::string_view b) const noexcept {
		return operator ()(std::string_view{a}, b);
	}
	[[nodiscard]] bool operator ()(
		std::string_view a,
		std::string const &b) const noexcept {
		return operator ()(a, std::string_view{b});
	}
	[[nodiscard]] bool operator ()(
		std::string const &a,
		std::string const &b) const noexcept {
		return operator ()(std::string_view{a}, std::string_view{b});
	}
};
struct HttpFieldsLookupAccessors {
protected:
	template<typename Self>
	[[nodiscard]] bool key_eq(
		this Self const &self,
		std::string_view a,
		std::string_view b) noexcept {
		return self.case_insensitive_ ? ascii_ci_equal(a, b) : a == b;
	}

	template<typename Self, class F>
	void for_each_matching(
		this Self const &self,
		std::string_view key,
		F &&fn) {
		for (auto const &[k, v]: self.data_) {
			if (self.key_eq(k, key)) {
				fn(v);
			}
		}
	}
	template<typename Self, class F>
	bool for_each_matching_until(
		this Self const &self,
		std::string_view key,
		F &&fn) {
		for (auto const &[k, v]: self.data_) {
			if (!self.key_eq(k, key)) {
				continue;
			}
			if constexpr (std::same_as<std::invoke_result_t<F &, std::string_view>, bool>) {
				if (!std::invoke(fn, v)) {
					return false;
				}
			} else {
				std::invoke(fn, v);
			}
		}
		return true;
	}

	template<typename Self>
	[[nodiscard]] std::optional<std::string_view> first_matching(
		this Self const &self,
		std::string_view key) noexcept {
		for (auto const &[k, v]: self.data_) {
			if (self.key_eq(k, key)) {
				return std::string_view{v};
			}
		}
		return std::nullopt;
	}

public:
	template<typename Self>
	[[nodiscard]] bool case_insensitive(
		this Self const &self) noexcept {
		return self.case_insensitive_;
	}
	template<typename Self>
	[[nodiscard]] std::string_view header_value(
		this Self const &self,
		std::string_view name) noexcept {
		for (auto const &[key, value]: self.data_) {
			if (ascii_ci_equal(key, name)) {
				return value;
			}
		}
		return {};
	}
	template<typename Self>
	[[nodiscard]] std::size_t header_count(
		this Self const &self,
		std::string_view name) noexcept {
		std::size_t count{};
		for (auto const &field: self.data_) {
			if (ascii_ci_equal(field.first, name)) {
				++count;
			}
		}
		return count;
	}
	// NOLINTNEXTLINE(fuchsia-overloaded-operator)
	template<typename Self>
	[[nodiscard]] std::string_view operator [](
		this Self const &self,
		std::string_view key) noexcept {
		return self.get(key).value_or(std::string_view{});
	}
	template<typename Self>
	[[nodiscard]] std::optional<std::string_view> get(
		this Self const &self,
		std::string_view key) noexcept {
		return self.first_matching(key);
	}
	template<typename Self>
	[[nodiscard]] std::size_t count(
		this Self const &self,
		std::string_view key) noexcept {
		std::size_t n = 0;
		self.for_each_matching(key, [&n](auto const &) { ++n; });
		return n;
	}
	template<typename Self>
	[[nodiscard]] std::vector<std::string_view> values(
		this Self const &self,
		std::string_view key) {
		std::vector<std::string_view> out;
		self.for_each_matching(key, [&out](auto const &value) { out.push_back(value); });
		return out;
	}
	template<typename Self, class F>
	void for_each_value(
		this Self const &self,
		std::string_view key,
		F &&fn) {
		self.for_each_matching(key, std::forward<F>(fn));
	}
	template<typename Self, class F>
	bool for_each_value_until(
		this Self const &self,
		std::string_view key,
		F &&fn) {
		return self.for_each_matching_until(key, std::forward<F>(fn));
	}
	template<typename Self, class Pred>
	[[nodiscard]] bool any_value(
		this Self const &self,
		std::string_view key,
		Pred &&pred) {
		bool matched = false;
		self.for_each_matching_until(key, [&](std::string_view value) {
			if (std::invoke(pred, value)) {
				matched = true;
				return false;
			}
			return true;
		});
		return matched;
	}
	template<typename Self>
	[[nodiscard]] bool contains(
		this Self const &self,
		std::string_view key) noexcept {
		return self.first_matching(key).has_value();
	}
	template<typename Self>
	[[nodiscard]] std::string_view value_or(
		this Self const &self,
		std::string_view key,
		std::string_view def = {}) noexcept {
		return self.get(key).value_or(def);
	}
	template<typename Self>
	void reserve(
		this Self &self,
		std::size_t n) {
		self.data_.reserve(n);
	}
	template<typename Self>
	[[nodiscard]] bool empty(
		this Self const &self) noexcept {
		return self.data_.empty();
	}
	template<typename Self>
	[[nodiscard]] std::size_t size(
		this Self const &self) noexcept {
		return self.data_.size();
	}
	[[nodiscard]] auto begin(
		this auto &&self) {
		return std::forward<decltype(self)>(self).data_.begin();
	}
	[[nodiscard]] auto end(
		this auto &&self) {
		return std::forward<decltype(self)>(self).data_.end();
	}
};

// Vector-backed string map. Linear scan — sufficient for HTTP header counts (<100).
class HttpFields : public HttpFieldsLookupAccessors {
	friend struct HttpFieldsLookupAccessors;
	std::vector<std::pair<std::string, std::string>> data_;
	bool case_insensitive_{false};

public:
	using HttpFieldsLookupAccessors::operator [];

	HttpFields(
		bool case_insensitive = false)
		: case_insensitive_(case_insensitive) {}
	HttpFields(
		std::initializer_list<std::pair<std::string, std::string>> init)
		: data_(init) {}
	// NOLINTNEXTLINE(fuchsia-overloaded-operator)
	std::string &operator [](
		std::string_view key) {
		for (auto &[k, v]: data_) {
			if (key_eq(k, key)) {
				return v;
			}
		}
		data_.emplace_back(std::string{key}, std::string{});
		return data_.back().second;
	}
	void emplace_back(
		std::string k,
		std::string v) {
		data_.emplace_back(std::move(k), std::move(v));
	}
	void append(
		std::string k,
		std::string v) {
		emplace_back(std::move(k), std::move(v));
	}
	void set(
		std::string key,
		std::string field_value) {
		bool found = false;
		std::size_t write = 0;
		for (std::size_t read = 0; read < data_.size(); ++read) {
			auto &field = data_[read];
			if (key_eq(field.first, key)) {
				if (found) {
					continue;
				}
				found = true;
				field.second = std::move(field_value);
			}
			if (write != read) {
				data_[write] = std::move(field);
			}
			++write;
		}
		if (!found) {
			data_.emplace_back(std::move(key), std::move(field_value));
			return;
		}
		data_.resize(write);
	}

private:
	std::size_t erase_matching(
		std::string_view key,
		bool case_insensitive) {
		std::optional<std::string> owned_key;
		if (!key.empty() && std::ranges::any_of(data_, [&](auto const &field) {
				auto const aliases = [&](std::string const &text) {
					auto const less = std::less<char const *>{};
					return !text.empty()
						&& !less(key.data(), text.data())
						&& less(key.data(), text.data() + text.size());
				};
				return aliases(field.first) || aliases(field.second);
			})) {
			owned_key.emplace(key);
			key = *owned_key;
		}
		return std::erase_if(data_, [&](auto const &field) {
			return case_insensitive ? ascii_ci_equal(field.first, key) : field.first == key;
		});
	}

public:
	std::size_t erase(
		std::string_view key) {
		return erase_matching(key, case_insensitive_);
	}
	std::size_t erase_header(
		std::string_view name) {
		return erase_matching(name, true);
	}
	void clear() noexcept { data_.clear(); }
};
class HttpFieldsView : public HttpFieldsLookupAccessors {
	friend struct HttpFieldsLookupAccessors;
	struct OwnedStorage {
		std::atomic<std::size_t> refs{1};
		std::deque<std::string> values;
	};
	std::vector<std::pair<std::string_view, std::string_view>> data_;
	OwnedStorage *owned_storage_{};
	bool case_insensitive_{false};
	static void retain(
		OwnedStorage *storage) noexcept {
		if (storage != nullptr) {
			storage->refs.fetch_add(1, std::memory_order_relaxed);
		}
	}
	static void release(
		OwnedStorage *storage) noexcept {
		if (storage != nullptr && storage->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
			delete storage;
		}
	}

public:
	[[nodiscard]] std::string_view store_owned(
		std::string owned_value) {
		if (owned_storage_ == nullptr) {
			owned_storage_ = new OwnedStorage;
		}
		owned_storage_->values.push_back(std::move(owned_value));
		return owned_storage_->values.back();
	}

	HttpFieldsView(
		bool case_insensitive = false)
		: case_insensitive_(case_insensitive) {}
	HttpFieldsView(
		HttpFields const &fields)
		: case_insensitive_(fields.case_insensitive()) {
		data_.reserve(fields.size());
		for (auto const &[k, v]: fields) {
			emplace_back(k, v);
		}
	}
	HttpFieldsView(
		HttpFieldsView const &other)
		: data_(other.data_)
		, owned_storage_(other.owned_storage_)
		, case_insensitive_(other.case_insensitive_) {
		retain(owned_storage_);
	}
	HttpFieldsView(
		HttpFieldsView &&other) noexcept
		: data_(std::move(other.data_))
		, owned_storage_(std::exchange(other.owned_storage_, nullptr))
		, case_insensitive_(std::exchange(other.case_insensitive_, false)) {}
	~HttpFieldsView() { release(owned_storage_); }
	HttpFieldsView &operator =(
		HttpFieldsView const &other) {
		if (this == &other) {
			return *this;
		}
		data_ = other.data_;
		retain(other.owned_storage_);
		release(owned_storage_);
		owned_storage_ = other.owned_storage_;
		case_insensitive_ = other.case_insensitive_;
		return *this;
	}
	HttpFieldsView &operator =(
		HttpFieldsView &&other) noexcept {
		if (this == &other) {
			return *this;
		}
		release(owned_storage_);
		data_ = std::move(other.data_);
		owned_storage_ = std::exchange(other.owned_storage_, nullptr);
		case_insensitive_ = std::exchange(other.case_insensitive_, false);
		return *this;
	}
	void emplace_back(
		std::string_view k,
		std::string_view v) {
		data_.emplace_back(k, v);
	}
	void emplace_back_owned(
		std::string k,
		std::string v) {
		data_.emplace_back(store_owned(std::move(k)), store_owned(std::move(v)));
	}
	void emplace_back_owned_name(
		std::string k,
		std::string_view v) {
		data_.emplace_back(store_owned(std::move(k)), v);
	}
	void emplace_back_owned_value(
		std::string_view k,
		std::string v) {
		data_.emplace_back(k, store_owned(std::move(v)));
	}
	void clear() noexcept {
		data_.clear();
		release(owned_storage_);
		owned_storage_ = nullptr;
	}
	[[nodiscard]] HttpFields to_owned() const {
		HttpFields out{case_insensitive_};
		out.reserve(data_.size());
		for (auto const &[k, v]: data_) {
			out.emplace_back(std::string{k}, std::string{v});
		}
		return out;
	}
};
template<class Fields, class F>
void for_each_header_value(
	Fields const &fields,
	std::string_view key,
	F &&fn) {
	fields.for_each_value(key, std::forward<F>(fn));
}
template<class Fields, class F>
bool for_each_header_value_until(
	Fields const &fields,
	std::string_view key,
	F &&fn) {
	return fields.for_each_value_until(key, std::forward<F>(fn));
}
template<class Fields, class Pred>
[[nodiscard]] bool any_header_value(
	Fields const &fields,
	std::string_view key,
	Pred &&pred) {
	return fields.any_value(key, std::forward<Pred>(pred));
}

[[nodiscard]] bool is_valid_header_name(
	std::string_view name) noexcept {
	if (name.empty()) {
		return false;
	}
	for (auto c: name) {
		auto const u = static_cast<unsigned char>(c);
		if (u >= 0x80U) {
			return false;
		}
		bool const ok = (c >= '0' && c <= '9')
					 || (c >= 'a' && c <= 'z')
					 || (c >= 'A' && c <= 'Z')
					 || c == '!'
					 || c == '#'
					 || c == '$'
					 || c == '%'
					 || c == '&'
					 || c == '\''
					 || c == '*'
					 || c == '+'
					 || c == '-'
					 || c == '.'
					 || c == '^'
					 || c == '_'
					 || c == '`'
					 || c == '|'
					 || c == '~';
		if (!ok) {
			return false;
		}
	}
	return true;
}

[[nodiscard]] bool is_valid_header_value(
	std::string_view value) noexcept {
	for (auto c: value) {
		auto const u = static_cast<unsigned char>(c);
		if (u < 0x20 && u != '\t') {
			return false;
		}
		if (u == 0x7F) {
			return false;
		}
	}
	return true;
}

[[nodiscard]] inline constexpr bool is_valid_cookie_value(
	std::string_view value) noexcept {
	if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
		value.remove_prefix(1);
		value.remove_suffix(1);
	}
	for (char const c: value) {
		auto const byte = static_cast<unsigned char>(c);
		if (byte < 0x21U || byte > 0x7eU || c == '"' || c == ',' || c == ';' || c == '\\') {
			return false;
		}
	}
	return true;
}

[[nodiscard]] std::optional<time_t> parse_http_date(
	std::string_view value) {
	if (value.empty() || value.size() >= 64) {
		return {};
	}
	auto const locale = http_time_locale();
	if (locale == nullptr) {
		return {};
	}
	std::array<char, 64> text{};
	std::ranges::copy(value, text.data());
	for (auto const format: {"%a, %d %b %Y %H:%M:%S GMT", "%A, %d-%b-%y %H:%M:%S GMT", "%a %b %e %H:%M:%S %Y"}) {
		tm parsed{};
		auto const end = ::strptime_l(text.data(), format, &parsed, locale);
		if (end != nullptr && *end == '\0') {
			if (std::string_view{format}.contains("%y")) {
				auto const now = ::time(nullptr);
				tm current{};
				if (::gmtime_r(&now, &current) == nullptr) {
					return {};
				}
				constexpr int kRfc850FutureYears = 50;
				auto year = (current.tm_year + kRfc850FutureYears) / 100 * 100 + parsed.tm_year % 100;
				if (std::tuple{year, parsed.tm_mon, parsed.tm_mday, parsed.tm_hour, parsed.tm_min, parsed.tm_sec}
					> std::tuple{
						current.tm_year + kRfc850FutureYears,
						current.tm_mon,
						current.tm_mday,
						current.tm_hour,
						current.tm_min,
						current.tm_sec}) {
					year -= 100;
				}
				parsed.tm_year = year;
			}
			auto const calendar = std::chrono::year{parsed.tm_year + 1900}
								/ std::chrono::month{static_cast<unsigned>(parsed.tm_mon + 1)}
								/ std::chrono::day{static_cast<unsigned>(parsed.tm_mday)};
			if (!calendar.ok()) {
				return {};
			}
			return ::timegm(&parsed);
		}
	}
	return {};
}

[[nodiscard]] std::string http_date(
	time_t epoch) {
	tm gmt{};
	if (::gmtime_r(&epoch, &gmt) == nullptr) {
		return "Thu, 01 Jan 1970 00:00:00 GMT";
	}
	std::array<char, 32> buf{};
	auto const locale = http_time_locale();
	std::size_t const n =
		locale == nullptr ? 0 : ::strftime_l(buf.data(), buf.size(), "%a, %d %b %Y %H:%M:%S GMT", &gmt, locale);
	return n != 0 ? std::string{buf.data(), n} : std::string{"Thu, 01 Jan 1970 00:00:00 GMT"};
}

[[nodiscard]] std::string http_date(
	std::chrono::system_clock::time_point tp) {
	return http_date(std::chrono::system_clock::to_time_t(tp));
}

[[nodiscard]] std::string_view http_date_now() {
	static thread_local std::string cached;
	static thread_local time_t cached_epoch = 0;
	auto const now = ::time(nullptr);
	if (now != cached_epoch || cached.empty()) {
		cached_epoch = now;
		cached = http_date(now);
	}
	return cached;
}

[[nodiscard]] constexpr bool must_not_have_body(
	int status) noexcept {
	return (status >= 100 && status < 200) || status == 204 || status == 304;
}

class HeaderTokenView {
	std::string_view header_{};

public:
	class Iterator {
		std::string_view header_{};
		std::size_t pos_{0};
		std::string_view token_{};
		bool done_{true};

		constexpr void read_current() noexcept {
			if (pos_ > header_.size()) {
				done_ = true;
				token_ = {};
				return;
			}
			auto const comma = header_.find(',', pos_);
			token_ = conflux::utils::trim(
				comma == std::string_view::npos ? header_.substr(pos_) : header_.substr(pos_, comma - pos_));
			done_ = false;
		}

	public:
		using value_type = std::string_view;
		using difference_type = std::ptrdiff_t;
		using iterator_concept = std::input_iterator_tag;
		using iterator_category = std::input_iterator_tag;

		constexpr Iterator() = default;
		constexpr Iterator(
			std::string_view header,
			std::size_t pos) noexcept
			: header_{header}
			, pos_{pos} {
			read_current();
		}

		[[nodiscard]] constexpr std::string_view operator *() const noexcept { return token_; }
		constexpr Iterator &operator ++() noexcept {
			if (done_) {
				return *this;
			}
			auto const comma = header_.find(',', pos_);
			if (comma == std::string_view::npos) {
				done_ = true;
				token_ = {};
			} else {
				pos_ = comma + 1;
				read_current();
			}
			return *this;
		}
		constexpr void operator ++(
			int) noexcept {
			++(*this);
		}
		[[nodiscard]] friend constexpr bool operator ==(
			Iterator const &lhs,
			Iterator const &rhs) noexcept {
			return lhs.done_ == rhs.done_
				&& (lhs.done_
					|| (lhs.header_.data() == rhs.header_.data()
						&& lhs.header_.size() == rhs.header_.size()
						&& lhs.pos_ == rhs.pos_));
		}
	};

	explicit constexpr HeaderTokenView(
		std::string_view header) noexcept
		: header_{header} {}

	[[nodiscard]] constexpr Iterator begin() const noexcept { return Iterator{header_, 0}; }
	[[nodiscard]] constexpr Iterator end() const noexcept { return {}; }
};

[[nodiscard]] constexpr HeaderTokenView header_tokens(
	std::string_view header_value) noexcept {
	return HeaderTokenView{header_value};
}

template<class Range>
	requires std::ranges::input_range<Range const>
[[nodiscard]] std::string join_header_tokens(
	Range const &tokens) {
	std::string out;
	if constexpr (std::ranges::forward_range<Range const>) {
		std::size_t total = 0;
		std::size_t count = 0;
		for (auto const &token: tokens) {
			total += std::string_view{token}.size();
			++count;
		}
		if (count > 1) {
			total += (count - 1) * 2;
		}
		out.reserve(total);
	}
	for (auto const &token: tokens) {
		if (!out.empty()) {
			out += ", ";
		}
		out += std::string_view{token};
	}
	return out;
}

[[nodiscard]] constexpr std::size_t find_unquoted_header_delim(
	std::string_view s,
	char needle,
	std::size_t pos = 0) noexcept {
	bool quoted = false;
	bool escaped = false;
	for (std::size_t i = pos; i < s.size(); ++i) {
		char const c = s[i];
		if (escaped) {
			escaped = false;
			continue;
		}
		if (quoted && c == '\\') {
			escaped = true;
			continue;
		}
		if (c == '"') {
			quoted = !quoted;
			continue;
		}
		if (!quoted && c == needle) {
			return i;
		}
	}
	return std::string_view::npos;
}

struct HeaderParam {
	std::string_view name{};
	std::string_view value{};
	bool has_value{};
};

class HeaderParamView {
	std::string_view params_{};

	[[nodiscard]] static constexpr std::size_t find_unquoted(
		std::string_view s,
		char needle,
		std::size_t pos = 0) noexcept {
		return find_unquoted_header_delim(s, needle, pos);
	}

	class Iterator {
		std::string_view params_{};
		std::size_t pos_{0};
		HeaderParam param_{};
		bool done_{true};

		constexpr void read_current() noexcept {
			while (pos_ <= params_.size()) {
				auto const semi = find_unquoted(params_, ';', pos_);
				auto segment = conflux::utils::trim(
					semi == std::string_view::npos ? params_.substr(pos_) : params_.substr(pos_, semi - pos_));
				if (semi == std::string_view::npos) {
					pos_ = params_.size() + 1;
				} else {
					pos_ = semi + 1;
				}
				if (segment.empty()) {
					continue;
				}
				auto const eq = find_unquoted(segment, '=');
				if (eq == std::string_view::npos) {
					param_ = HeaderParam{.name = conflux::utils::trim(segment)};
				} else {
					param_ = HeaderParam{
						.name = conflux::utils::trim(segment.substr(0, eq)),
						.value = conflux::utils::trim(segment.substr(eq + 1)),
						.has_value = true};
				}
				done_ = false;
				return;
			}
			done_ = true;
			param_ = {};
		}

	public:
		using value_type = HeaderParam;
		using difference_type = std::ptrdiff_t;
		using iterator_concept = std::input_iterator_tag;
		using iterator_category = std::input_iterator_tag;

		constexpr Iterator() = default;
		constexpr Iterator(
			std::string_view params,
			std::size_t pos) noexcept
			: params_{params}
			, pos_{pos} {
			read_current();
		}

		[[nodiscard]] constexpr HeaderParam operator *() const noexcept { return param_; }
		constexpr Iterator &operator ++() noexcept {
			if (!done_) {
				read_current();
			}
			return *this;
		}
		constexpr void operator ++(
			int) noexcept {
			++(*this);
		}
		[[nodiscard]] friend constexpr bool operator ==(
			Iterator const &lhs,
			Iterator const &rhs) noexcept {
			return lhs.done_ == rhs.done_
				&& (lhs.done_
					|| (lhs.params_.data() == rhs.params_.data()
						&& lhs.params_.size() == rhs.params_.size()
						&& lhs.pos_ == rhs.pos_));
		}
	};

public:
	constexpr HeaderParamView() noexcept = default;
	explicit constexpr HeaderParamView(
		std::string_view params) noexcept
		: params_{params} {}

	[[nodiscard]] constexpr Iterator begin() const noexcept { return Iterator{params_, 0}; }
	[[nodiscard]] constexpr Iterator end() const noexcept { return {}; }
};

[[nodiscard]] constexpr HeaderParamView header_params(
	std::string_view params) noexcept {
	return HeaderParamView{params};
}

[[nodiscard]] std::optional<std::string_view> extract_param(
	std::string_view header,
	std::string_view name,
	std::string &decoded_value) {
	decoded_value.clear();
	for (auto const parameter: header_params(header)) {
		if (!parameter.has_value || !ascii_ci_equal(parameter.name, name)) {
			continue;
		}
		auto value = parameter.value;
		if (!value.starts_with('"')) {
			return value;
		}
		value.remove_prefix(1);
		for (std::size_t i = 0; i < value.size(); ++i) {
			if (value[i] == '\\') {
				if (++i == value.size()) {
					return {};
				}
			} else if (value[i] == '"') {
				if (i + 1 != value.size()) {
					return {};
				}
				value = value.substr(0, i);
				if (value.find('\\') == std::string_view::npos) {
					return value;
				}
				decoded_value.reserve(value.size());
				for (std::size_t j = 0; j < value.size(); ++j) {
					if (value[j] == '\\') {
						++j;
					}
					decoded_value += value[j];
				}
				return decoded_value;
			}
		}
		return {};
	}
	return {};
}

namespace detail {

[[nodiscard]] bool valid_multipart_boundary(
	std::string_view boundary) noexcept {
	return !boundary.empty()
		&& boundary.size() <= 70
		&& boundary.back() != ' '
		&& std::ranges::all_of(boundary, [](char c) {
			   return (c >= 'a' && c <= 'z')
				   || (c >= 'A' && c <= 'Z')
				   || (c >= '0' && c <= '9')
				   || std::string_view{"'()+_,-./:=? "}.find(c) != std::string_view::npos;
		   });
}

struct MultipartBoundarySuffix {
	std::size_t consumed{};
	bool final{};
};
inline constexpr std::size_t kMaxMultipartBoundaryPadding = 1024;
[[nodiscard]] std::optional<MultipartBoundarySuffix> parse_multipart_boundary_suffix(
	std::string_view suffix,
	bool eof,
	bool &incomplete,
	bool &excessive_padding,
	bool allow_lf = false) noexcept {
	incomplete = false;
	excessive_padding = false;
	bool const final = suffix.starts_with("--");
	if (!final && suffix.starts_with('-') && suffix.size() == 1 && !eof) {
		incomplete = true;
		return {};
	}
	std::size_t pos = final ? 2 : 0;
	auto const padding_start = pos;
	while (pos < suffix.size() && (suffix[pos] == ' ' || suffix[pos] == '\t')) {
		if (pos - padding_start == kMaxMultipartBoundaryPadding) {
			excessive_padding = true;
			return {};
		}
		++pos;
	}
	if (pos == suffix.size()) {
		if (final && eof) {
			return MultipartBoundarySuffix{.consumed = pos, .final = true};
		}
		incomplete = !eof;
		return {};
	}
	if (suffix.substr(pos, 2) == "\r\n") {
		return MultipartBoundarySuffix{.consumed = pos + 2, .final = final};
	}
	if (allow_lf && suffix[pos] == '\n') {
		return MultipartBoundarySuffix{.consumed = pos + 1, .final = final};
	}
	incomplete = !eof && suffix[pos] == '\r' && pos + 1 == suffix.size();
	return {};
}
[[nodiscard]] bool valid_form_data_disposition(
	std::string_view disposition) noexcept {
	auto const semi = disposition.find(';');
	if (semi == std::string_view::npos
		|| !ascii_ci_equal(conflux::utils::trim(disposition.substr(0, semi)), "form-data")) {
		return false;
	}
	std::size_t names{};
	std::size_t filenames{};
	for (auto const parameter: header_params(disposition.substr(semi + 1))) {
		if (!is_valid_header_name(parameter.name) || !parameter.has_value || parameter.value.empty()) {
			return false;
		}
		if (parameter.value.starts_with('"')) {
			bool closed{};
			for (std::size_t i = 1; i < parameter.value.size(); ++i) {
				if (parameter.value[i] == '\\') {
					if (++i == parameter.value.size()) {
						return false;
					}
				} else if (parameter.value[i] == '"') {
					closed = i + 1 == parameter.value.size();
					break;
				}
			}
			if (!closed) {
				return false;
			}
		} else if (!is_valid_header_name(parameter.value)) {
			return false;
		}
		if (ascii_ci_equal(parameter.name, "name") && ++names != 1) {
			return false;
		}
		if (ascii_ci_equal(parameter.name, "filename") && ++filenames != 1) {
			return false;
		}
	}
	return names == 1;
}

} // namespace detail

struct HeaderItem {
	std::string_view name{};
	std::string_view value{};
	bool has_value{};
	HeaderParamView params{};
};

class HeaderItemView {
	std::string_view header_{};

	class Iterator {
		std::string_view header_{};
		std::size_t pos_{};
		std::size_t next_comma_{std::string_view::npos};
		HeaderItem item_{};
		bool done_{true};

		constexpr void read_current() noexcept {
			if (done_) {
				item_ = {};
				return;
			}
			next_comma_ = find_unquoted_header_delim(header_, ',', pos_);
			auto const token = conflux::utils::trim(
				next_comma_ == std::string_view::npos ? header_.substr(pos_) :
														header_.substr(pos_, next_comma_ - pos_));
			auto const semi = find_unquoted_header_delim(token, ';');
			auto const first = conflux::utils::trim(semi == std::string_view::npos ? token : token.substr(0, semi));
			auto const eq = find_unquoted_header_delim(first, '=');
			std::string_view name = first;
			std::string_view value{};
			bool has_value = false;
			if (eq != std::string_view::npos) {
				name = conflux::utils::trim(first.substr(0, eq));
				value = conflux::utils::trim(first.substr(eq + 1));
				has_value = true;
			}
			item_ = HeaderItem{
				.name = name,
				.value = value,
				.has_value = has_value,
				.params = header_params(semi == std::string_view::npos ? std::string_view{} : token.substr(semi + 1))};
		}

	public:
		using value_type = HeaderItem;
		using difference_type = std::ptrdiff_t;
		using iterator_concept = std::input_iterator_tag;
		using iterator_category = std::input_iterator_tag;

		constexpr Iterator() = default;
		explicit constexpr Iterator(
			std::string_view header)
			: header_{header}
			, done_{false} {
			read_current();
		}

		[[nodiscard]] constexpr HeaderItem operator *() const noexcept { return item_; }
		constexpr Iterator &operator ++() noexcept {
			if (done_) {
				return *this;
			}
			if (next_comma_ == std::string_view::npos) {
				done_ = true;
			} else {
				pos_ = next_comma_ + 1;
			}
			read_current();
			return *this;
		}
		constexpr void operator ++(
			int) noexcept {
			++(*this);
		}
		[[nodiscard]] friend constexpr bool operator ==(
			Iterator const &lhs,
			Iterator const &rhs) noexcept {
			return lhs.done_ == rhs.done_
				&& (lhs.done_
					|| (lhs.header_.data() == rhs.header_.data()
						&& lhs.header_.size() == rhs.header_.size()
						&& lhs.pos_ == rhs.pos_));
		}
	};

public:
	explicit constexpr HeaderItemView(
		std::string_view header) noexcept
		: header_{header} {}

	[[nodiscard]] constexpr Iterator begin() const noexcept { return Iterator{header_}; }
	[[nodiscard]] constexpr Iterator end() const noexcept { return {}; }
};

[[nodiscard]] constexpr HeaderItemView header_items(
	std::string_view header_value) noexcept {
	return HeaderItemView{header_value};
}

[[nodiscard]] inline std::optional<float> parse_http_q(
	HeaderParamView params) noexcept {
	constexpr std::size_t kMaxFractionDigits = 3;
	for (auto const param: params) {
		if (!param.has_value || !ascii_ci_equal(param.name, "q")) {
			continue;
		}
		float q = 1.0F;
		auto const value = conflux::utils::trim(param.value);
		if (value.empty() || value.size() > 2 + kMaxFractionDigits || (value.front() != '0' && value.front() != '1')) {
			return std::nullopt;
		}
		if (value.size() > 1) {
			if (value[1] != '.') {
				return std::nullopt;
			}
			for (char const c: value.substr(2)) {
				if (c < '0' || c > '9' || (value.front() == '1' && c != '0')) {
					return std::nullopt;
				}
			}
		}
		auto const [ptr, ec] = std::from_chars(value.data(), value.data() + value.size(), q);
		if (ec == std::errc{} && ptr == value.data() + value.size()) {
			return q;
		}
		return std::nullopt;
	}
	return std::nullopt;
}

enum class AcceptEncodingMerge : std::uint8_t {
	first,
	max,
};

struct AcceptEncodingQs {
	float br{-1.0F};
	float gzip{-1.0F};
	float zstd{-1.0F};
	float wildcard{-1.0F};
	float identity{-1.0F};
};

[[nodiscard]] constexpr float merged_accept_encoding_q(
	float current,
	float q,
	AcceptEncodingMerge merge) noexcept {
	if (current < 0.0F) {
		return q;
	}
	if (merge == AcceptEncodingMerge::max) {
		return std::max(current, q);
	}
	return current;
}

[[nodiscard]] inline AcceptEncodingQs parse_accept_encoding_qs(
	std::string_view header,
	AcceptEncodingMerge merge = AcceptEncodingMerge::max) noexcept {
	AcceptEncodingQs qs{};
	for (auto const item: header_items(header)) {
		float q = 1.0F;
		for (auto const param: item.params) {
			if (ascii_ci_equal(param.name, "q")) {
				q = parse_http_q(item.params).value_or(0.0F);
				if (!std::isfinite(q) || q < 0.0F || q > 1.0F) {
					q = 0.0F;
				}
				break;
			}
		}
		if (item.name == "*") {
			qs.wildcard = merged_accept_encoding_q(qs.wildcard, q, merge);
		} else if (ascii_ci_equal(item.name, "identity")) {
			qs.identity = merged_accept_encoding_q(qs.identity, q, merge);
		} else if (ascii_ci_equal(item.name, "br")) {
			qs.br = merged_accept_encoding_q(qs.br, q, merge);
		} else if (ascii_ci_equal(item.name, "gzip")) {
			qs.gzip = merged_accept_encoding_q(qs.gzip, q, merge);
		} else if (ascii_ci_equal(item.name, "zstd")) {
			qs.zstd = merged_accept_encoding_q(qs.zstd, q, merge);
		}
	}
	return qs;
}

template<class Fn>
bool for_each_comma_token(
	std::string_view header_value,
	Fn &&fn) {
	for (auto const token: header_tokens(header_value)) {
		if (!std::invoke(fn, token)) {
			return false;
		}
	}
	return true;
}

[[nodiscard]] constexpr std::optional<std::string_view> credentials_for_auth_scheme(
	std::string_view authorization,
	std::string_view scheme) noexcept {
	if (authorization.size() <= scheme.size() || authorization[scheme.size()] != ' ') {
		return std::nullopt;
	}
	if (!ascii_ci_equal(authorization.substr(0, scheme.size()), scheme)) {
		return std::nullopt;
	}
	return conflux::utils::trim(authorization.substr(scheme.size() + 1));
}

// ─── errors ──────────────────────────────────────────────────────────────────

enum class HttpErrorKind : std::uint8_t {
	dns,
	connect,
	tls,
	write,
	read,
	timeout,
	protocol,
	header_too_large,
	body_too_large,
	decompression,
	redirect_limit,
};

enum class HttpPhase : std::uint8_t {
	resolve,
	connect,
	tls,
	write,
	first_byte,
	between_bytes,
};
struct HttpError {
	HttpErrorKind kind{HttpErrorKind::protocol};
	HttpPhase phase{};
	int os_errno{0};
	int tls_alert{0};
	std::string verify_reason{};
	std::string message{};
};
// ─── timeouts ────────────────────────────────────────────────────────────────

struct HttpTimeouts {
	std::chrono::milliseconds resolve{5000};
	std::chrono::milliseconds connect{5000};
	std::chrono::milliseconds tls{5000};
	std::chrono::milliseconds write{30000};
	std::chrono::milliseconds first_byte{30000};
	std::chrono::milliseconds between_bytes{30000};
};

// ─── telemetry ───────────────────────────────────────────────────────────────

struct HttpTelemetry {
	std::chrono::nanoseconds dns{};
	std::chrono::nanoseconds connect{};
	std::chrono::nanoseconds tls{};
	std::chrono::nanoseconds ttfb{};
	std::chrono::nanoseconds body{};
	std::optional<std::chrono::nanoseconds> pool_wait{};
	std::uint64_t bytes_sent{0};
	std::uint64_t bytes_received{0};
	bool reused_connection{false};
	std::string negotiated_protocol{};
	std::string tls_cipher{};
	std::string tls_version{};
	bool tls_verified{false};
	std::string peer_addr{};
	std::optional<std::string> decoded_encoding{};
};

// ─── request-target helpers ──────────────────────────────────────────────────

struct PathQueryView {
	std::string_view path{}; // without '?' and query
	std::string_view query{}; // without leading '?'
	std::string_view query_suffix{}; // including leading '?', empty when absent
	[[nodiscard]] constexpr bool has_query() const noexcept { return !query_suffix.empty() || !query.empty(); }
};

[[nodiscard]] constexpr PathQueryView split_path_query(
	std::string_view target) noexcept {
	auto const qmark = target.find('?');
	if (qmark == std::string_view::npos) {
		return {.path = target};
	}
	return {.path = target.substr(0, qmark), .query = target.substr(qmark + 1), .query_suffix = target.substr(qmark)};
}

[[nodiscard]] constexpr std::string_view path_without_query(
	std::string_view target) noexcept {
	return split_path_query(target).path;
}

[[nodiscard]] constexpr std::string_view origin_form_path_from_target(
	std::string_view target_without_query) noexcept {
	if (ascii_ci_equal(target_without_query.substr(0, 8), "https://")) {
		auto const slash = target_without_query.find('/', 8);
		return (slash != std::string_view::npos) ? target_without_query.substr(slash) : std::string_view{"/"};
	}
	if (ascii_ci_equal(target_without_query.substr(0, 7), "http://")) {
		auto const slash = target_without_query.find('/', 7);
		return (slash != std::string_view::npos) ? target_without_query.substr(slash) : std::string_view{"/"};
	}
	return target_without_query;
}

// ─── Host/authority helpers ─────────────────────────────────────────────────

struct AuthorityHostPortView {
	std::string_view host{}; // preserves IPv6 brackets when present
	std::string_view port{}; // without leading ':', empty when absent
	bool has_port{false};
	bool bracketed_ipv6{false};
	bool invalid_bracket{false};
	bool invalid_suffix{false};
};

[[nodiscard]] constexpr AuthorityHostPortView split_authority_host_port(
	std::string_view authority) noexcept {
	if (authority.starts_with('[')) {
		auto const bracket = authority.find(']');
		if (bracket == std::string_view::npos) {
			return {.host = authority, .bracketed_ipv6 = true, .invalid_bracket = true};
		}
		auto const after = authority.substr(bracket + 1);
		if (after.empty()) {
			return {.host = authority, .bracketed_ipv6 = true};
		}
		if (!after.starts_with(':')) {
			return {
				.host = authority.substr(0, bracket + 1),
				.bracketed_ipv6 = true,
				.invalid_suffix = true,
			};
		}
		return {
			.host = authority.substr(0, bracket + 1),
			.port = after.substr(1),
			.has_port = true,
			.bracketed_ipv6 = true,
		};
	}
	auto const colon = authority.rfind(':');
	if (colon == std::string_view::npos) {
		return {.host = authority};
	}
	return {.host = authority.substr(0, colon), .port = authority.substr(colon + 1), .has_port = true};
}

[[nodiscard]] constexpr std::string_view host_without_port(
	std::string_view authority) noexcept {
	auto const parts = split_authority_host_port(authority);
	return (parts.invalid_bracket || parts.invalid_suffix) ? authority : parts.host;
}

[[nodiscard]] constexpr std::string_view host_without_port_or_ipv6_brackets(
	std::string_view authority) noexcept {
	auto parts = split_authority_host_port(authority);
	if (parts.invalid_bracket || parts.invalid_suffix) {
		return authority;
	}
	auto host = parts.host;
	if (parts.bracketed_ipv6 && host.size() >= 2 && host.front() == '[' && host.back() == ']') {
		host.remove_prefix(1);
		host.remove_suffix(1);
	}
	return host;
}

// ─── URL ─────────────────────────────────────────────────────────────────────

enum class UrlErrorKind : std::uint8_t {
	empty,
	missing_scheme,
	unsupported_scheme,
	missing_host,
	invalid_host,
	invalid_port,
	invalid_target,
	too_long,
};
struct UrlError {
	UrlErrorKind kind{UrlErrorKind::empty};
	std::string message{};
};
struct Url {
	std::string scheme{};
	std::string host{};
	std::uint16_t port{80};
	std::string path{"/"};
	std::string query{}; // raw, without leading '?'
	bool query_present{false};

	[[nodiscard]] static std::expected<Url, UrlError> parse(std::string_view input);
	[[nodiscard]] bool has_query() const noexcept { return query_present || !query.empty(); }
	[[nodiscard]] bool uses_default_port() const noexcept {
		return (scheme == "http" && port == 80) || (scheme == "https" && port == 443);
	}
	[[nodiscard]] std::size_t origin_form_target_size() const noexcept {
		std::size_t n = path.empty() ? 1 : path.size();
		if (has_query()) {
			n += 1 + query.size();
		}
		return n;
	}
	void append_origin_form_target(
		std::string &out) const {
		if (path.empty()) {
			out += '/';
		} else {
			out += path;
		}
		if (has_query()) {
			out += '?';
			out += query;
		}
	}
	[[nodiscard]] std::size_t host_header_value_size(
		std::string_view override_host = {}) const noexcept {
		if (!override_host.empty()) {
			return override_host.size();
		}
		if (uses_default_port()) {
			return host.size();
		}
		std::size_t port_digits = 1;
		for (auto value = port; value >= 10; value /= 10) {
			++port_digits;
		}
		return host.size() + 1 + port_digits;
	}
	void append_host_header_value(
		std::string &out,
		std::string_view override_host = {}) const {
		if (!override_host.empty()) {
			out += override_host;
			return;
		}
		out += host;
		if (!uses_default_port()) {
			out += ':';
			std::array<char, 5> port_buf{};
			auto const [ptr, ec] = std::to_chars(port_buf.data(), port_buf.data() + port_buf.size(), port);
			if (ec == std::errc{}) {
				out.append(port_buf.data(), static_cast<std::size_t>(ptr - port_buf.data()));
			}
		}
	}
	[[nodiscard]] std::string str() const {
		std::string out;
		out.reserve(scheme.size() + 3 + host.size() + 7 + path.size() + query.size() + 1);
		out += scheme;
		out += "://";
		out += host;
		if (!uses_default_port()) {
			out += ':';
			std::array<char, 5> port_buf{};
			auto const [ptr, ec] = std::to_chars(port_buf.data(), port_buf.data() + port_buf.size(), port);
			if (ec == std::errc{}) {
				out.append(port_buf.data(), static_cast<std::size_t>(ptr - port_buf.data()));
			}
		}
		if (path.empty() || path[0] != '/') {
			out += '/';
		}
		out += path;
		if (has_query()) {
			out += '?';
			out += query;
		}
		return out;
	}
	void set_query_param(
		std::string_view name,
		std::string_view value) {
		auto aliases_query = [this](std::string_view s) noexcept {
			if (s.empty() || query.empty()) {
				return false;
			}
			auto const query_begin = reinterpret_cast<std::uintptr_t>(query.data());
			auto const query_end = query_begin + query.size();
			auto const view_begin = reinterpret_cast<std::uintptr_t>(s.data());
			auto const view_end = view_begin + s.size();
			return view_begin < query_end && query_begin < view_end;
		};
		std::optional<std::string> name_copy;
		std::optional<std::string> value_copy;
		if (aliases_query(name)) {
			name_copy.emplace(name);
			name = *name_copy;
		}
		if (aliases_query(value)) {
			value_copy.emplace(value);
			value = *value_copy;
		}
		query.reserve(
			query.size()
			+ (query.empty() ? std::size_t{0} : std::size_t{1})
			+ url_percent_encoded_size(name)
			+ 1
			+ url_percent_encoded_size(value));
		if (!query.empty()) {
			query += '&';
		}
		append_url_percent_encoded(query, name);
		query += '=';
		append_url_percent_encoded(query, value);
		query_present = true;
	}
};
std::expected<Url, UrlError> Url::parse(
	std::string_view input) {
	if (input.empty()) {
		return std::unexpected(UrlError{UrlErrorKind::empty, "empty URL"});
	}
	constexpr std::size_t kMaxUrl = 8192;
	if (input.size() > kMaxUrl) {
		return std::unexpected(UrlError{UrlErrorKind::too_long, "URL exceeds 8192 bytes"});
	}

	input = input.substr(0, input.find('#'));
	auto const scheme_end = input.find("://");
	if (scheme_end == std::string_view::npos) {
		return std::unexpected(UrlError{UrlErrorKind::missing_scheme, "missing '://'"});
	}

	Url url;
	url.scheme = ascii_lower(input.substr(0, scheme_end));

	if (url.scheme != "http" && url.scheme != "https") {
		return std::unexpected(
			UrlError{UrlErrorKind::unsupported_scheme, std::format("unsupported scheme '{}'", url.scheme)});
	}
	url.port = (url.scheme == "https") ? std::uint16_t{443} : std::uint16_t{80};

	auto rest = input.substr(scheme_end + 3);
	if (rest.empty()) {
		return std::unexpected(UrlError{UrlErrorKind::missing_host, "missing host"});
	}

	auto const authority_end = rest.find_first_of("/?");
	auto const authority = (authority_end == std::string_view::npos) ? rest : rest.substr(0, authority_end);

	if (authority.empty()) {
		return std::unexpected(UrlError{UrlErrorKind::missing_host, "missing host"});
	}

	auto const authority_parts = split_authority_host_port(authority);
	if (authority_parts.invalid_bracket) {
		return std::unexpected(UrlError{UrlErrorKind::invalid_host, "unterminated IP literal"});
	}
	if (authority_parts.invalid_suffix) {
		return std::unexpected(UrlError{UrlErrorKind::invalid_port, "std::unexpected character after ']'"});
	}
	url.host = std::string{authority_parts.host};
	if (url.host.empty()) {
		return std::unexpected(UrlError{UrlErrorKind::missing_host, "empty host"});
	}
	if (authority_parts.bracketed_ipv6) {
		if (!detail::is_valid_ip_literal(std::string_view{url.host}.substr(1, url.host.size() - 2))) {
			return std::unexpected(UrlError{UrlErrorKind::invalid_host, "invalid IP literal"});
		}
	} else {
		std::size_t host_size = 0;
		for (std::size_t i = 0; i < url.host.size(); ++i) {
			auto c = static_cast<unsigned char>(url.host[i]);
			if (c == '%') {
				if (i + 2 >= url.host.size()) {
					return std::unexpected(UrlError{UrlErrorKind::invalid_host, "invalid encoded host"});
				}
				auto const hi = conflux::utils::hex_char_to_int(url.host[i + 1]);
				auto const lo = conflux::utils::hex_char_to_int(url.host[i + 2]);
				if (hi < 0 || lo < 0) {
					return std::unexpected(UrlError{UrlErrorKind::invalid_host, "invalid host escape"});
				}
				c = static_cast<unsigned char>(hi * 16 + lo);
				i += 2;
			}
			if (c >= 0x80U) {
				return std::unexpected(
					UrlError{UrlErrorKind::invalid_host, "non-ASCII host unsupported; use an ASCII ACE name"});
			}
			if (c <= 0x20U || c == 0x7FU) {
				return std::unexpected(UrlError{UrlErrorKind::invalid_host, "host contains control or space bytes"});
			}
			if (!detail::is_registered_host_char(static_cast<char>(c))) {
				return std::unexpected(UrlError{UrlErrorKind::invalid_host, "invalid registered host name"});
			}
			if (host_size != i) {
				url.host[host_size] = static_cast<char>(c);
			}
			++host_size;
		}
		if (host_size != url.host.size()) {
			url.host.resize(host_size);
		}
	}
	if (authority_parts.has_port && !authority_parts.port.empty()) {
		auto const port_sv = authority_parts.port;
		std::uint16_t p = 0;
		auto const [ptr, ec] = std::from_chars(port_sv.data(), port_sv.data() + port_sv.size(), p);
		if (ec != std::errc{} || ptr != port_sv.data() + port_sv.size() || p == 0) {
			return std::unexpected(UrlError{UrlErrorKind::invalid_port, std::format("invalid port '{}'", port_sv)});
		}
		url.port = p;
	}

	if (authority_end == std::string_view::npos) {
		url.path = "/";
	} else {
		auto const path_query = split_path_query(rest.substr(authority_end));
		url.path = std::string{path_query.path};
		if (url.path.empty()) {
			url.path = "/";
		}
		url.query = std::string{path_query.query};
		url.query_present = path_query.has_query();
	}
	auto const bad_target_byte = [](char c) noexcept {
		auto const uc = static_cast<unsigned char>(c);
		return uc <= 0x20U || uc == 0x7FU;
	};
	if (std::ranges::any_of(url.path, bad_target_byte) || std::ranges::any_of(url.query, bad_target_byte)) {
		return std::unexpected(
			UrlError{UrlErrorKind::invalid_target, "request target contains control or space bytes"});
	}

	return url;
}
[[nodiscard]] bool ascii_iequals(
	std::string_view lhs,
	std::string_view rhs) noexcept {
	return ascii_ci_equal(lhs, rhs);
}
constexpr std::array<std::string_view, 10> kHopByHopHeaders{
	"connection",
	"keep-alive",
	"proxy-connection",
	"proxy-authenticate",
	"proxy-authorization",
	"te",
	"trailer",
	"trailers",
	"transfer-encoding",
	"upgrade",
};
[[nodiscard]] bool is_hop_by_hop_header(
	std::string_view name) noexcept {
	return std::ranges::any_of(kHopByHopHeaders, [&](std::string_view candidate) {
		return ascii_iequals(name, candidate);
	});
}
[[nodiscard]] bool is_request_controlled_header(
	std::string_view name) noexcept {
	return ascii_iequals(name, "host") || ascii_iequals(name, "content-length") || is_hop_by_hop_header(name);
}
[[nodiscard]] bool is_response_framing_header(
	std::string_view name) noexcept {
	return ascii_iequals(name, "content-length") || is_hop_by_hop_header(name);
}
[[nodiscard]] bool header_token_contains(
	std::string_view header,
	std::string_view token) noexcept {
	if (header.empty()) {
		return false;
	}
	return std::ranges::any_of(header_tokens(header), [&](std::string_view part) {
		return ascii_iequals(part, token);
	});
}

[[nodiscard]] bool is_valid_authority(
	std::string_view authority) noexcept {
	auto const parts = split_authority_host_port(authority);
	if (parts.host.empty()
		|| parts.invalid_bracket
		|| parts.invalid_suffix
		|| !std::ranges::all_of(parts.port, [](char c) { return c >= '0' && c <= '9'; })) {
		return false;
	}
	if (parts.bracketed_ipv6) {
		return detail::is_valid_ip_literal(parts.host.substr(1, parts.host.size() - 2));
	}
	for (std::size_t i = 0; i < parts.host.size(); ++i) {
		auto const c = parts.host[i];
		if (c == '%'
			&& i + 2 < parts.host.size()
			&& conflux::utils::hex_char_to_int(parts.host[i + 1]) >= 0
			&& conflux::utils::hex_char_to_int(parts.host[i + 2]) >= 0) {
			i += 2;
		} else if (!detail::is_registered_host_char(c)) {
			return false;
		}
	}
	return true;
}

namespace detail {

[[nodiscard]] std::string remove_url_dot_segments(
	std::string_view path) {
	std::string out;
	out.reserve(path.size());
	while (!path.empty()) {
		if (path.starts_with("../")) {
			path.remove_prefix(3);
		} else if (path.starts_with("./")) {
			path.remove_prefix(2);
		} else if (path.starts_with("/./")) {
			path.remove_prefix(2);
		} else if (path == "/.") {
			path = "/";
		} else if (path.starts_with("/../") || path == "/..") {
			path = path == "/.." ? std::string_view{"/"} : path.substr(3);
			auto const slash = out.rfind('/');
			out.resize(slash == std::string::npos ? 0 : slash);
		} else if (path == "." || path == "..") {
			path = {};
		} else {
			auto const end = path.find('/', path.front() == '/' ? 1 : 0);
			out += path.substr(0, end);
			path = end == std::string_view::npos ? std::string_view{} : path.substr(end);
		}
	}
	return out;
}

}

[[nodiscard]] std::optional<Url> resolve_url_reference(
	Url const &base,
	std::string_view location) {
	if (location.empty() || std::ranges::any_of(location, [](unsigned char ch) { return ch <= 0x20 || ch == 0x7f; })) {
		return std::nullopt;
	}
	std::string loc{location};
	auto const frag = loc.find('#');
	if (frag != std::string::npos) {
		loc.erase(frag);
	}
	if (loc.empty()) {
		return base;
	}
	if (loc.starts_with("//")) {
		std::string abs_url;
		abs_url.reserve(base.scheme.size() + 1 + loc.size());
		abs_url += base.scheme;
		abs_url += ':';
		abs_url += loc;
		auto abs = Url::parse(abs_url);
		if (abs) {
			abs->path = detail::remove_url_dot_segments(abs->path);
		}
		return abs ? std::optional<Url>{std::move(*abs)} : std::nullopt;
	}
	auto const colon = loc.find(':');
	auto const first_separator = loc.find_first_of("/?");
	if (colon != std::string::npos && (first_separator == std::string::npos || colon < first_separator)) {
		auto abs = Url::parse(loc);
		if (abs) {
			abs->path = detail::remove_url_dot_segments(abs->path);
		}
		return abs ? std::optional<Url>{std::move(*abs)} : std::nullopt;
	}
	Url next = base;
	auto const q = loc.find('?');
	if (q != std::string::npos) {
		next.query = loc.substr(q + 1);
		next.query_present = true;
		loc.erase(q);
		if (loc.empty()) {
			return next;
		}
	} else {
		next.query.clear();
		next.query_present = false;
	}
	if (loc.starts_with('/')) {
		next.path = detail::remove_url_dot_segments(loc);
		return next;
	}
	std::string_view const base_path = next.path.empty() ? std::string_view{"/"} : std::string_view{next.path};
	auto const slash = base_path.rfind('/');
	if (slash == std::string_view::npos) {
		next.path.clear();
		next.path.reserve(1 + loc.size());
		next.path.push_back('/');
		next.path += loc;
	} else {
		std::string new_path;
		new_path.reserve(slash + 1 + loc.size());
		new_path.append(base_path.data(), slash + 1);
		new_path += loc;
		next.path = std::move(new_path);
	}
	next.path = detail::remove_url_dot_segments(next.path);
	return next;
}

template<class Fields>
[[nodiscard]] std::string_view combined_http_field(
	Fields const &headers,
	std::string_view name,
	std::string &combined) {
	combined.clear();
	std::string_view first;
	bool seen = false;
	for (auto const &[key, value]: headers) {
		if (!ascii_iequals(key, name)) {
			continue;
		}
		if (!seen) {
			first = value;
			seen = true;
		} else {
			if (combined.empty()) {
				combined = first;
			}
			combined += ',';
			combined += value;
		}
	}
	return combined.empty() ? first : std::string_view{combined};
}

bool cache_control_has_directive(
	std::string_view cc,
	std::string_view directive) {
	return std::ranges::any_of(conflux::http::header_items(cc), [&](conflux::http::HeaderItem item) {
		if (conflux::http::ascii_iequals(item.name, directive)) {
			return true;
		}
		return std::ranges::any_of(item.params, [&](conflux::http::HeaderParam param) {
			return conflux::http::ascii_iequals(param.name, directive);
		});
	});
}
[[nodiscard]] bool entity_tag_matches(
	std::string_view condition,
	std::string_view etag,
	bool weak = true) noexcept {
	condition = conflux::utils::trim(condition);
	if (condition == "*") {
		return true;
	}
	if (!weak && etag.starts_with("W/")) {
		return false;
	}
	if (weak && etag.starts_with("W/")) {
		etag.remove_prefix(2);
	}
	while (!condition.empty()) {
		condition = conflux::utils::trim(condition);
		auto token = condition;
		if (token.starts_with("W/")) {
			token.remove_prefix(2);
		}
		if (!token.starts_with('"')) {
			return false;
		}
		auto const end = token.find('"', 1);
		if (end == std::string_view::npos) {
			return false;
		}
		auto const candidate =
			weak ? token.substr(0, end + 1) : condition.substr(0, condition.size() - token.size() + end + 1);
		auto remaining = conflux::utils::trim(token.substr(end + 1));
		if (!remaining.empty() && !remaining.starts_with(',')) {
			return false;
		}
		if (candidate == etag) {
			return true;
		}
		condition = remaining.empty() ? remaining : remaining.substr(1);
	}
	return false;
}

template<class Fields>
[[nodiscard]] bool is_connection_nominated_header(
	Fields const &fields,
	std::string_view name,
	std::string_view connection,
	bool multiple) noexcept {
	if (!multiple) {
		return header_token_contains(connection, name);
	}
	return std::ranges::any_of(fields, [&](auto const &field) {
		return ascii_iequals(field.first, "connection") && header_token_contains(field.second, name);
	});
}

} // namespace conflux::http

template<>
inline constexpr bool std::ranges::enable_borrowed_range<conflux::http::HeaderTokenView> = true;
template<>
inline constexpr bool std::ranges::enable_borrowed_range<conflux::http::HeaderParamView> = true;
template<>
inline constexpr bool std::ranges::enable_borrowed_range<conflux::http::HeaderItemView> = true;

static_assert(std::ranges::borrowed_range<conflux::http::HeaderTokenView>);
static_assert(std::ranges::borrowed_range<conflux::http::HeaderParamView>);
static_assert(std::ranges::borrowed_range<conflux::http::HeaderItemView>);
static_assert([] {
	auto tokens = conflux::http::header_tokens(" gzip , br ");
	auto it = tokens.begin();
	if (*it != "gzip") {
		return false;
	}
	++it;
	if (*it != "br") {
		return false;
	}
	++it;
	return it == tokens.end();
}());
static_assert([] {
	auto params = conflux::http::header_params(R"(q=1; note="a;b")");
	auto it = params.begin();
	auto first = *it;
	if (first.name != "q" || first.value != "1" || !first.has_value) {
		return false;
	}
	++it;
	auto second = *it;
	return second.name == "note" && second.value == R"("a;b")" && second.has_value;
}());
static_assert([] {
	auto items = conflux::http::header_items(R"(gzip;q=0.5, br; q=1)");
	auto it = items.begin();
	auto first = *it;
	if (first.name != "gzip") {
		return false;
	}
	auto first_param = *first.params.begin();
	if (first_param.name != "q" || first_param.value != "0.5") {
		return false;
	}
	++it;
	return (*it).name == "br";
}());
