// conflux::http::Response caching middleware: in-memory LRU cache with TTL.
// Only caches GET requests with 200 responses and no Set-Cookie headers.
// Cache key is the full request path (including query string).
// TTL is taken from the response Cache-Control max-age if present; otherwise
// falls back to ResponseCacheOptions::default_ttl.
module;
#include <memory>
#include <mutex>

export module conflux.net.response_cache;
import std;
import conflux.types;
import conflux.utils;
import conflux.net.http.types;
import conflux.net.router;
import conflux.net.http.response;
export namespace conflux::http {

struct ResponseCacheOptions {
	// Maximum number of entries in the LRU cache.
	std::size_t max_entries{256};
	// Maximum total bytes of cached response bodies (0 = unlimited).
	std::size_t max_bytes{64ULL * 1024 * 1024};
	// Default TTL when the response has no Cache-Control max-age.
	std::chrono::seconds default_ttl{60};
	// When true, Vary: * responses are not cached.
	bool respect_vary{true};
};
// Internal cache entry type (not exported; module-scope to avoid GCC TU-local error).
struct RespCacheEntry {
	conflux::http::Response resp;
	std::string base_key;
	std::shared_ptr<std::vector<std::string> const> vary;
	std::chrono::steady_clock::time_point stored_at;
	std::chrono::steady_clock::time_point expires;
	std::chrono::seconds initial_age{};
};

class RespLruCache {
	struct Variants {
		std::shared_ptr<std::vector<std::string> const> headers;
		std::size_t entries{};
	};

public:
	explicit RespLruCache(
		std::size_t max_entries,
		std::size_t max_bytes)
		: max_(max_entries)
		, max_bytes_(max_bytes)
		, entries_(std::max<std::size_t>(max_entries, 1)) {}
	std::shared_ptr<RespCacheEntry const> get(
		std::string_view key) {
		auto *entry = entries_.find(key);
		if (entry == nullptr) {
			return {};
		}
		if (std::chrono::steady_clock::now() < (*entry)->expires) {
			return *entry;
		}
		forget_(**entry);
		auto _ = entries_.erase(key);
		return {};
	}
	[[nodiscard]] bool put(
		std::string_view key,
		std::shared_ptr<RespCacheEntry const> entry) {
		if (max_ == 0) {
			return false;
		}
		auto const bytes = entry->resp.text_body().size();
		if (max_bytes_ > 0 && bytes > max_bytes_) {
			return false;
		}
		if (auto it = variants_.find(entry->base_key); it != variants_.end() && *it->second.headers != *entry->vary) {
			auto _ = entries_.erase_if([&](std::string_view, auto const &old) {
				if (old->base_key != entry->base_key) {
					return false;
				}
				forget_(*old);
				return true;
			});
		}
		if (auto *old = entries_.find(key)) {
			forget_(**old);
			auto _ = entries_.erase(key);
		}
		while ((max_bytes_ > 0 && bytes > max_bytes_ - total_bytes_) || entries_.size() >= max_) {
			if (!entries_.evict_lru([this](std::string_view, auto const &old) { forget_(*old); })) {
				return false;
			}
		}
		auto [group, inserted] = variants_.try_emplace(entry->base_key, Variants{entry->vary, 0});
		auto _ = inserted;
		auto stored = entries_.insert_or_assign(key, std::move(entry));
		++group->second.entries;
		total_bytes_ += (*stored)->resp.text_body().size();
		return true;
	}
	void invalidate(
		std::string_view base_key) {
		++generation_;
		auto _ = entries_.erase_if([&](std::string_view, auto const &entry) {
			if (entry->base_key != base_key) {
				return false;
			}
			forget_(*entry);
			return true;
		});
	}
	[[nodiscard]] std::uint64_t generation() const noexcept { return generation_; }
	[[nodiscard]] std::shared_ptr<std::vector<std::string> const> vary_for(
		std::string_view base_key) const {
		auto it = variants_.find(base_key);
		return it == variants_.end() ? nullptr : it->second.headers;
	}

private:
	void forget_(
		RespCacheEntry const &entry) noexcept {
		total_bytes_ -= entry.resp.text_body().size();
		auto it = variants_.find(entry.base_key);
		if (it != variants_.end() && --it->second.entries == 0) {
			variants_.erase(it);
		}
	}
	std::size_t max_;
	std::size_t max_bytes_;
	std::size_t total_bytes_{};
	std::uint64_t generation_{};
	conflux::support::StringLruMap<std::shared_ptr<RespCacheEntry const>> entries_;
	conflux::support::TransparentStringMap<Variants> variants_;
};
namespace response_cache_detail {

bool cache_control_directive_contains(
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
// Parse max-age from a Cache-Control header value. Returns 0 if not found.
std::chrono::seconds parse_max_age(
	std::string_view cc,
	std::string_view directive = "max-age") {
	std::chrono::seconds result{0};
	for (auto const item: conflux::http::header_items(cc)) {
		if (!item.has_value || !conflux::http::ascii_iequals(item.name, directive)) {
			continue;
		}
		if (item.params.begin() != item.params.end()) {
			break;
		}
		auto const val = conflux::utils::trim(item.value);
		long v = 0;
		auto [ptr, ec] = std::from_chars(val.data(), val.data() + val.size(), v);
		if (ec == std::errc{} && ptr == val.data() + val.size() && v >= 0) {
			result = std::chrono::seconds{v};
		}
		break;
	}
	return result;
}
// Parse a Vary header value into a sorted, lowercased, deduped list of header names.
// Returns empty vector for empty input or "*".
std::vector<std::string> parse_vary(
	std::string_view vary) {
	std::vector<std::string> out;
	for (auto const token: conflux::http::header_tokens(vary)) {
		if (!token.empty() && token != "*") {
			out.push_back(ascii_lower(token));
		}
	}
	std::ranges::sort(out);
	auto dup = std::ranges::unique(out);
	out.erase(dup.begin(), dup.end());
	return out;
}
void append_len_field(
	std::string &out,
	std::size_t value) {
	std::array<char, 20> buf{};
	auto const [ptr, ec] = std::to_chars(buf.data(), buf.data() + buf.size(), value);
	auto _ = ec;
	out.append(buf.data(), static_cast<std::size_t>(ptr - buf.data()));
	out.push_back(':');
}
std::size_t field_size(
	std::size_t size) noexcept {
	std::size_t digits = 1;
	for (auto remaining = size; remaining >= 10; remaining /= 10) {
		++digits;
	}
	return size + digits + 1;
}
std::string build_base_key(
	conflux::http::RequestView const &req) {
	auto const host = req.headers["host"];
	std::string key;
	key.reserve(2 + field_size(host.size()) + field_size(req.path.size()) + req.query_string.size());
	key.push_back('b');
	key.push_back(req.is_tls ? 's' : 'h');
	append_len_field(key, host.size());
	key.append(host);
	append_len_field(key, req.path.size());
	key.append(req.path);
	key.append(req.query_string);
	return key;
}
std::string build_variant_key(
	std::string_view base,
	std::span<std::string const> vary,
	HttpFieldsView const &headers) {
	std::size_t capacity = 1 + field_size(base.size()) + field_size(vary.size()) - vary.size();
	for (auto const &name: vary) {
		capacity += field_size(name.size()) + field_size(headers[name].size());
	}
	std::string key;
	key.reserve(capacity);
	key.push_back('v');
	append_len_field(key, base.size());
	key.append(base);
	append_len_field(key, vary.size());
	for (auto const &name: vary) {
		append_len_field(key, name.size());
		key.append(name);
		auto const value = headers[name];
		append_len_field(key, value.size());
		key.append(value);
	}
	return key;
}
std::optional<std::chrono::seconds> initial_age(
	HttpFields const &headers) {
	using namespace std::chrono;
	seconds age{};
	auto const age_header = headers["Age"];
	if (!age_header.empty()) {
		seconds::rep value{};
		auto [end, error] = std::from_chars(age_header.data(), age_header.data() + age_header.size(), value);
		if (error != std::errc{} || end != age_header.data() + age_header.size() || value < 0) {
			return {};
		}
		age = seconds{value};
	}
	auto const date = headers["Date"];
	if (date.empty()) {
		return age;
	}
	if (date.size() != 29
		|| date.substr(3, 2) != ", "
		|| date[7] != ' '
		|| date[11] != ' '
		|| date[16] != ' '
		|| date[19] != ':'
		|| date[22] != ':'
		|| date.substr(25) != " GMT") {
		return {};
	}
	constexpr std::array<std::string_view, 12>
		months{"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
	auto month_it = std::ranges::find(months, date.substr(8, 3));
	std::array<int, 5> fields{};
	constexpr std::array<std::pair<std::size_t, std::size_t>, 5> ranges{
		{{5, 2}, {12, 4}, {17, 2}, {20, 2}, {23, 2}}
    };
	for (std::size_t i = 0; i < fields.size(); ++i) {
		auto const part = date.substr(ranges[i].first, ranges[i].second);
		auto [end, error] = std::from_chars(part.data(), part.data() + part.size(), fields[i]);
		if (error != std::errc{} || end != part.data() + part.size()) {
			return {};
		}
	}
	if (month_it == months.end()
		|| fields[0] < 1
		|| fields[0] > 31
		|| fields[1] < 1
		|| fields[1] > 9999
		|| fields[2] < 0
		|| fields[2] > 23
		|| fields[3] < 0
		|| fields[3] > 59
		|| fields[4] < 0
		|| fields[4] > 59) {
		return {};
	}
	year_month_day const calendar{
		year{fields[1]},
		month{static_cast<unsigned>(month_it - months.begin()) + 1},
		day{static_cast<unsigned>(fields[0])}};
	if (!calendar.ok()) {
		return {};
	}
	auto const timestamp = sys_days{calendar} + hours{fields[2]} + minutes{fields[3]} + seconds{fields[4]};
	return std::max(age, std::max(seconds{0}, floor<seconds>(system_clock::now()) - timestamp));
}

} // namespace response_cache_detail
Router::Middleware response_cache_middleware(
	ResponseCacheOptions opts = {}) {
	auto cache = std::make_shared<RespLruCache>(opts.max_entries, opts.max_bytes);
	auto mtx = std::shared_ptr<std::mutex>{new std::mutex()};

	return [opts, cache, mtx](
			   conflux::http::RequestView const &req,
			   conflux::http::Router::Handler const &next) -> conflux::http::Response {
		bool const is_head = req.method == "HEAD";
		if (req.method != "GET" && !is_head) {
			auto resp = next(req);
			if (req.method != "OPTIONS" && req.method != "TRACE") {
				auto invalidate =
					[cache, mtx, key = response_cache_detail::build_base_key(req)](Response const &result) {
						if (result.status >= 200 && result.status < 400) {
							std::scoped_lock const lock{*mtx};
							cache->invalidate(key);
						}
					};
				if (resp.is_deferred()) {
					resp.deferred_response_ptr()->on_complete(std::move(invalidate));
				} else {
					invalidate(resp);
				}
			}
			return resp;
		}
		auto const request_cache_control = req.headers["cache-control"];
		bool const request_max_age_zero =
			response_cache_detail::cache_control_directive_contains(request_cache_control, "max-age")
			&& response_cache_detail::parse_max_age(request_cache_control).count() == 0;
		bool const bypass = !req.headers["authorization"].empty()
						 || !req.headers["cookie"].empty()
						 || response_cache_detail::cache_control_directive_contains(request_cache_control, "no-cache")
						 || request_max_age_zero;
		if (bypass) {
			return next(req);
		}

		auto const base_key = response_cache_detail::build_base_key(req);
		std::shared_ptr<RespCacheEntry const> entry;
		std::uint64_t generation{};
		std::shared_ptr<std::vector<std::string> const> vary;
		{
			std::scoped_lock const lock{*mtx};
			generation = cache->generation();
			entry = cache->get(base_key);
			if (!entry) {
				vary = cache->vary_for(base_key);
			}
		}
		if (!entry && vary && !vary->empty()) {
			auto const key = response_cache_detail::build_variant_key(base_key, *vary, req.headers);
			std::scoped_lock const lock{*mtx};
			entry = cache->get(key);
		}
		if (entry) {
			auto resp = entry->resp;
			auto const resident_age =
				std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - entry->stored_at);
			std::array<char, 20> age_buffer{};
			auto const [end, error] = std::to_chars(
				age_buffer.data(),
				age_buffer.data() + age_buffer.size(),
				(entry->initial_age + resident_age).count());
			auto _ = error;
			resp.headers["Age"] = std::string{age_buffer.data(), end};
			if (is_head) {
				resp.head_only = true;
			}
			return resp;
		}

		auto resp = next(req);

		if (is_head || response_cache_detail::cache_control_directive_contains(request_cache_control, "no-store")) {
			return resp;
		}
		if (resp.status != 200) {
			return resp;
		}
		if (!resp.set_cookies.empty()) {
			return resp;
		}
		if (!resp.is_text()) {
			return resp;
		}
		auto cc = std::as_const(resp.headers)["Cache-Control"];
		if (response_cache_detail::cache_control_directive_contains(cc, "no-store")) {
			return resp;
		}
		if (response_cache_detail::cache_control_directive_contains(cc, "no-cache")) {
			return resp; // no-cache requires revalidation which this cache cannot perform
		}
		if (response_cache_detail::cache_control_directive_contains(cc, "private")) {
			return resp;
		}
		auto vary_hdr = std::as_const(resp.headers)["Vary"];
		if (opts.respect_vary && vary_hdr.find('*') != std::string_view::npos) {
			return resp;
		}
		auto vary_list = response_cache_detail::parse_vary(vary_hdr);

		auto const age_directive =
			response_cache_detail::cache_control_directive_contains(cc, "s-maxage") ? "s-maxage" : "max-age";
		auto ttl = response_cache_detail::parse_max_age(cc, age_directive);
		if (ttl.count() == 0 && response_cache_detail::cache_control_directive_contains(cc, age_directive)) {
			return resp; // max-age=0: do not cache
		}
		if (ttl.count() == 0) {
			ttl = opts.default_ttl;
		}

		auto const age = response_cache_detail::initial_age(std::as_const(resp.headers));
		if (!age || ttl <= *age) {
			return resp;
		}
		auto const stored_at = std::chrono::steady_clock::now();
		ttl = std::min(
			ttl - *age,
			std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::time_point::max() - stored_at));
		auto store_key =
			vary_list.empty() ? base_key : response_cache_detail::build_variant_key(base_key, vary_list, req.headers);
		auto stored = std::make_shared<RespCacheEntry const>(RespCacheEntry{
			.resp = resp,
			.base_key = base_key,
			.vary = std::make_shared<std::vector<std::string> const>(std::move(vary_list)),
			.stored_at = stored_at,
			.expires = stored_at + ttl,
			.initial_age = *age});
		{
			std::scoped_lock const lock{*mtx};
			if (generation == cache->generation()) {
				auto _ = cache->put(store_key, std::move(stored));
			}
		}
		return resp;
	};
}

} // namespace conflux::http
