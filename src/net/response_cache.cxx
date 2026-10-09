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
import conflux.net.http.parse_helpers;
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

// Parse max-age from a Cache-Control header value. Returns 0 if not found.
std::chrono::seconds parse_max_age(
	std::string_view cc,
	std::string_view directive = "max-age") {
	std::chrono::seconds result{0};
	bool seen = false;
	for (auto const item: conflux::http::header_items(cc)) {
		if (!conflux::http::ascii_iequals(item.name, directive)) {
			continue;
		}
		if (seen || !item.has_value) {
			return std::chrono::seconds{0};
		}
		seen = true;
		if (item.params.begin() != item.params.end()) {
			return std::chrono::seconds{0};
		}
		auto val = conflux::utils::trim(item.value);
		std::string decoded;
		if (val.size() >= 2 && val.front() == '"' && val.back() == '"') {
			val = val.substr(1, val.size() - 2);
			if (val.contains('\\')) {
				decoded.reserve(val.size());
				for (std::size_t i = 0; i < val.size(); ++i) {
					if (val[i] == '\\' && ++i == val.size()) {
						return std::chrono::seconds{0};
					}
					decoded.push_back(val[i]);
				}
				val = decoded;
			}
		}
		long v = 0;
		auto [ptr, ec] = std::from_chars(val.data(), val.data() + val.size(), v);
		if (ec == std::errc{} && ptr == val.data() + val.size() && v >= 0) {
			result = std::chrono::seconds{v};
		} else {
			return std::chrono::seconds{0};
		}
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
	std::string_view host,
	std::string_view path,
	std::string_view query,
	bool query_present,
	bool tls) {
	auto const authority = split_authority_host_port(host);
	auto port = authority.port;
	if (authority.has_port && !port.empty()) {
		auto const first_digit = port.find_first_not_of('0');
		port = first_digit == std::string_view::npos ? port.substr(port.size() - 1) : port.substr(first_digit);
		if (port == (tls ? "443" : "80")) {
			port = {};
		}
	}
	auto const authority_size = authority.host.size() + (port.empty() ? 0 : port.size() + 1);
	std::string key;
	key.reserve(2 + field_size(authority_size) + field_size(path.size()) + query.size());
	key.push_back(query_present ? 'q' : 'b');
	key.push_back(tls ? 's' : 'h');
	append_len_field(key, authority_size);
	for (char const c: authority.host) {
		key.push_back(c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c);
	}
	if (!port.empty()) {
		key.push_back(':');
		key.append(port);
	}
	append_len_field(key, path.size());
	key.append(path);
	key.append(query);
	return key;
}
std::string build_variant_key(
	std::string_view base,
	std::span<std::string const> vary,
	HttpFieldsView const &headers) {
	std::size_t capacity = 1 + field_size(base.size()) + field_size(vary.size()) - vary.size();
	for (auto const &name: vary) {
		capacity += field_size(name.size())
				  + field_size(static_cast<std::size_t>(std::ranges::count_if(headers, [&](auto const &field) {
						return ascii_iequals(field.first, name);
					})));
		for (auto const &[field, value]: headers) {
			if (ascii_iequals(field, name)) {
				capacity += field_size(value.size());
			}
		}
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
		append_len_field(key, static_cast<std::size_t>(std::ranges::count_if(headers, [&](auto const &field) {
							 return ascii_iequals(field.first, name);
						 })));
		for (auto const &[field, value]: headers) {
			if (ascii_iequals(field, name)) {
				append_len_field(key, value.size());
				key.append(value);
			}
		}
	}
	return key;
}
std::optional<std::chrono::seconds> initial_age(
	HttpFields const &headers) {
	using namespace std::chrono;
	seconds age{};
	auto const age_header = headers.header_value("Age");
	if (!age_header.empty()) {
		seconds::rep value{};
		auto [end, error] = std::from_chars(age_header.data(), age_header.data() + age_header.size(), value);
		if (error != std::errc{} || end != age_header.data() + age_header.size() || value < 0) {
			return {};
		}
		age = seconds{value};
	}
	auto const date = headers.header_value("Date");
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
		auto const parsed = parse_http_date(date);
		if (!parsed) {
			return {};
		}
		auto const timestamp = sys_seconds{seconds{*parsed}};
		return std::max(age, std::max(seconds{0}, floor<seconds>(system_clock::now()) - timestamp));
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
		|| fields[4] > 60) {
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

[[nodiscard]] Response store_response(
	Response resp,
	ResponseCacheOptions const &opts,
	RespLruCache &cache,
	std::mutex &mutex,
	std::string const &base_key,
	HttpFieldsView const &request_headers,
	std::uint64_t generation) {
	if (resp.status != 200) {
		return resp;
	}
	if (!resp.set_cookies.empty() || std::ranges::any_of(resp.headers, [](auto const &field) {
			return ascii_iequals(field.first, "set-cookie");
		})) {
		return resp;
	}
	if (!resp.is_text()) {
		return resp;
	}
	std::string response_policy;
	auto cc = combined_http_field(resp.headers, "Cache-Control", response_policy);
	if (cache_control_has_directive(cc, "no-store")) {
		return resp;
	}
	if (cache_control_has_directive(cc, "no-cache")) {
		return resp;
	}
	if (cache_control_has_directive(cc, "private")) {
		return resp;
	}
	std::string vary_fields;
	auto vary_hdr = combined_http_field(resp.headers, "Vary", vary_fields);
	if (opts.respect_vary && vary_hdr.find('*') != std::string_view::npos) {
		return resp;
	}
	auto vary_list = response_cache_detail::parse_vary(vary_hdr);

	auto const age_directive = cache_control_has_directive(cc, "s-maxage") ? "s-maxage" : "max-age";
	auto ttl = response_cache_detail::parse_max_age(cc, age_directive);
	if (ttl.count() == 0 && cache_control_has_directive(cc, age_directive)) {
		return resp;
	}
	if (ttl.count() == 0) {
		if (resp.headers.header_count("Expires") != 0) {
			if (resp.headers.header_count("Expires") != 1 || resp.headers.header_count("Date") > 1) {
				return resp;
			}
			auto const expires = parse_http_date(resp.headers.header_value("Expires"));
			auto const date = resp.headers.header_count("Date") != 0 ?
								  parse_http_date(resp.headers.header_value("Date")) :
								  std::optional{std::chrono::system_clock::to_time_t(std::chrono::system_clock::now())};
			if (!expires || !date || *expires <= *date) {
				return resp;
			}
			ttl = std::chrono::seconds{*expires - *date};
		} else {
			ttl = opts.default_ttl;
		}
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
		vary_list.empty() ? base_key : response_cache_detail::build_variant_key(base_key, vary_list, request_headers);
	auto stored = std::make_shared<RespCacheEntry const>(RespCacheEntry{
		.resp = resp,
		.base_key = base_key,
		.vary = std::make_shared<std::vector<std::string> const>(std::move(vary_list)),
		.stored_at = stored_at,
		.expires = stored_at + ttl,
		.initial_age = *age});
	{
		std::scoped_lock const lock{mutex};
		if (generation == cache.generation()) {
			auto _ = cache.put(store_key, std::move(stored));
		}
	}
	return resp;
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
				auto const host = std::string{req.headers.header_value("host")};
				auto origin = Url::parse(
					std::format(
						"{}://{}/",
						req.is_tls ? "https" : "http",
						host.empty() ? "cache.invalid" : std::string_view{host}));
				std::optional<Url> base;
				if (origin) {
					base = std::move(*origin);
					base->path = req.path;
					base->query = req.query_string;
					base->query_present = req.has_query();
				}
				auto invalidate = [cache,
								   mtx,
								   host,
								   tls = req.is_tls,
								   base = std::move(base),
								   key = response_cache_detail::build_base_key(
									   host,
									   req.path,
									   req.query_string,
									   req.has_query(),
									   req.is_tls)](Response const &result) {
					if (result.status < 200 || result.status >= 400) {
						return;
					}
					std::vector<std::string> keys;
					if (base) {
						for (auto const &[name, value]: result.headers) {
							if (!ascii_iequals(name, "location") && !ascii_iequals(name, "content-location")) {
								continue;
							}
							if (host.empty()
								&& (value.starts_with("//") || value.find("://") != std::string_view::npos)) {
								continue;
							}
							auto destination = resolve_url_reference(*base, value);
							if (destination
								&& destination->scheme == base->scheme
								&& ascii_iequals(destination->host, base->host)
								&& destination->port == base->port) {
								keys.push_back(
									response_cache_detail::build_base_key(
										host,
										destination->path,
										destination->query,
										destination->has_query(),
										tls));
							}
						}
					}
					std::scoped_lock lock{*mtx};
					cache->invalidate(key);
					for (auto const &destination: keys) {
						cache->invalidate(destination);
					}
				};
				if (resp.is_deferred()) {
					return DeferredResponse::transform(
						std::move(resp),
						[invalidate = std::move(invalidate)](Response ready) {
							invalidate(ready);
							return ready;
						});
				}
				invalidate(resp);
			}
			return resp;
		}
		std::string request_policy;
		auto const request_cache_control = combined_http_field(req.headers, "cache-control", request_policy);
		bool const only_cached = cache_control_has_directive(request_cache_control, "only-if-cached");
		auto fetch_or_timeout = [&] { return only_cached ? Response::gateway_timeout() : next(req); };
		bool const request_max_age_zero = cache_control_has_directive(request_cache_control, "max-age")
									   && response_cache_detail::parse_max_age(request_cache_control).count() == 0;
		bool legacy_no_cache{};
		if (req.headers.header_count("cache-control") == 0) {
			std::string pragma;
			legacy_no_cache =
				cache_control_has_directive(combined_http_field(req.headers, "pragma", pragma), "no-cache");
		}
		bool const bypass = legacy_no_cache
						 || req.headers.header_count("authorization") != 0
						 || req.headers.header_count("cookie") != 0
						 || req.headers.header_count("if-match") != 0
						 || req.headers.header_count("if-unmodified-since") != 0
						 || cache_control_has_directive(request_cache_control, "no-cache")
						 || request_max_age_zero;
		if (bypass) {
			return fetch_or_timeout();
		}

		auto base_key = response_cache_detail::build_base_key(
			req.headers.header_value("host"),
			req.path,
			req.query_string,
			req.has_query(),
			req.is_tls);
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
			auto const resident_age =
				std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - entry->stored_at);
			auto const request_age = response_cache_detail::parse_max_age(request_cache_control);
			if (cache_control_has_directive(request_cache_control, "max-age")
				&& entry->initial_age + resident_age > request_age) {
				return fetch_or_timeout();
			}
			if (cache_control_has_directive(request_cache_control, "min-fresh")
				&& std::chrono::duration_cast<std::chrono::seconds>(entry->expires - std::chrono::steady_clock::now())
					   < response_cache_detail::parse_max_age(request_cache_control, "min-fresh")) {
				return fetch_or_timeout();
			}
			auto resp = entry->resp;
			std::array<char, 20> age_buffer{};
			auto const [end, error] = std::to_chars(
				age_buffer.data(),
				age_buffer.data() + age_buffer.size(),
				(entry->initial_age + resident_age).count());
			auto _ = error;
			for (auto &field: resp.headers) {
				if (ascii_iequals(field.first, "Age")) {
					field.first = "Age";
				}
			}
			resp.headers.set("Age", std::string{age_buffer.data(), end});
			std::string conditions;
			auto const if_none_match = combined_http_field(req.headers, "if-none-match", conditions);
			bool not_modified =
				!if_none_match.empty() && entity_tag_matches(if_none_match, resp.headers.header_value("ETag"));
			if (req.headers.header_count("if-none-match") == 0) {
				auto const modified = parse_http_date(resp.headers.header_value("Last-Modified"));
				auto const since = parse_http_date(req.headers.header_value("if-modified-since"));
				not_modified = modified && since && *modified <= *since;
			}
			if (not_modified) {
				resp.content_length_hint = resp.content_length();
				resp.status = 304;
				resp.status_text = "Not Modified";
				resp.set_text_body({});
				resp.trailers.clear();
			}
			if (not_modified || is_head) {
				for (;;) {
					auto const it = std::ranges::find_if(resp.headers, [&](auto const &field) {
						return ascii_iequals(field.first, "Content-Digest")
							|| (not_modified
								&& (ascii_iequals(field.first, "Content-MD5")
									|| ascii_iequals(field.first, "Content-Range")
									|| ascii_iequals(field.first, "Trailer")));
					});
					if (it == resp.headers.end()) {
						break;
					}
					auto const key = it->first;
					resp.headers.erase(key);
				}
			}
			if (is_head) {
				resp.head_only = true;
			}
			return resp;
		}

		auto resp = fetch_or_timeout();

		if (is_head || cache_control_has_directive(request_cache_control, "no-store")) {
			return resp;
		}
		if (!resp.is_deferred()) {
			return response_cache_detail::store_response(
				std::move(resp),
				opts,
				*cache,
				*mtx,
				base_key,
				req.headers,
				generation);
		}
		return DeferredResponse::transform(
			std::move(resp),
			[opts, cache, mtx, base_key = std::move(base_key), headers = req.headers.to_owned(), generation](
				Response ready) {
				return response_cache_detail::store_response(
					std::move(ready),
					opts,
					*cache,
					*mtx,
					base_key,
					HttpFieldsView{headers},
					generation);
			});
	};
}

} // namespace conflux::http
