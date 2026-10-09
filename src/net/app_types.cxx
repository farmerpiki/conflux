module;

export module conflux.net.app.types;

import std;
import conflux.types;
import conflux.net.config;
import conflux.net.http.types;
import conflux.net.http.response;
import conflux.net.http.json_string;
import conflux.net.http.server_types;
#if CONFLUX_HAS_JSON
import conflux.json;
import conflux.json.boundary;
#endif

export namespace conflux::http {

class ExtractorFailure final : public std::exception {
public:
	explicit ExtractorFailure(
		Response response)
		: response_(std::move(response)) {}

	[[nodiscard]] char const *what() const noexcept override { return "HTTP extractor failure"; }
	[[nodiscard]] Response response() && { return std::move(response_); }

private:
	Response response_;
};

struct AppRunOptions {
	std::uint16_t port = kConfigDefaultPort;
};

struct AppRateLimitOptions {
	unsigned requests{100};
	std::chrono::seconds window{60};
	unsigned burst{0};
	std::size_t max_clients{65536};
};

#if CONFLUX_HAS_JSON
struct AppJsonOptions {
	conflux::json::boundary::DecodeOptions decode{};
	conflux::json::boundary::DumpOptions dump{};
	std::size_t max_body_size{};
	bool direct_typed_decode{true};
};
#endif

class Problem {
public:
	Problem() = default;
	explicit Problem(
		int status,
		std::string_view title,
		std::string_view code = {},
		std::string_view detail = {})
		: response_(Response::problem_json({}, status, std::string{Response::status_text_for(status)}))
		, code_(code)
		, title_(title)
		, detail_(detail) {
		rebuild_response();
	}

	[[nodiscard]] std::string_view code() const noexcept { return code_; }
	[[nodiscard]] std::string_view type() const noexcept { return type_; }
	[[nodiscard]] std::string_view title() const noexcept { return title_; }
	[[nodiscard]] std::string_view detail() const noexcept { return detail_; }
	[[nodiscard]] std::string_view instance() const noexcept { return instance_; }
	[[nodiscard]] std::span<std::pair<std::string, std::string> const> extensions() const noexcept {
		return extensions_;
	}
	[[nodiscard]] std::span<std::pair<std::string, std::string> const> fields() const noexcept { return fields_; }
	[[nodiscard]] int status() const noexcept { return response_.status; }
	[[nodiscard]] Response const &response() {
		rebuild_response();
		return response_;
	}
	[[nodiscard]] Response take_response() && {
		rebuild_response();
		return std::move(response_);
	}

	[[nodiscard]] decltype(auto) code(
		this auto &&self,
		std::string_view value) {
		self.code_ = std::string{value};
		self.dirty_ = true;
		return builder_result(std::forward<decltype(self)>(self));
	}
	[[nodiscard]] decltype(auto) status(
		this auto &&self,
		int value) {
		self.response_.status_text = std::string{Response::status_text_for(value)};
		self.response_.status = value;
		self.dirty_ = true;
		return builder_result(std::forward<decltype(self)>(self));
	}
	[[nodiscard]] decltype(auto) type_uri(
		this auto &&self,
		std::string_view value) {
		self.type_ = std::string{value};
		self.dirty_ = true;
		return builder_result(std::forward<decltype(self)>(self));
	}
	[[nodiscard]] decltype(auto) title_text(
		this auto &&self,
		std::string_view value) {
		self.title_ = std::string{value};
		self.dirty_ = true;
		return builder_result(std::forward<decltype(self)>(self));
	}
	[[nodiscard]] decltype(auto) detail_text(
		this auto &&self,
		std::string_view value) {
		self.detail_ = std::string{value};
		self.dirty_ = true;
		return builder_result(std::forward<decltype(self)>(self));
	}
	[[nodiscard]] decltype(auto) instance_uri(
		this auto &&self,
		std::string_view value) {
		self.instance_ = std::string{value};
		self.dirty_ = true;
		return builder_result(std::forward<decltype(self)>(self));
	}
	[[nodiscard]] decltype(auto) extension(
		this auto &&self,
		std::string_view name,
		std::string_view value) {
		self.extensions_.emplace_back(name, value);
		self.dirty_ = true;
		return builder_result(std::forward<decltype(self)>(self));
	}
	[[nodiscard]] decltype(auto) field(
		this auto &&self,
		std::string_view name,
		std::string_view detail) {
		self.fields_.emplace_back(name, detail);
		self.dirty_ = true;
		return builder_result(std::forward<decltype(self)>(self));
	}
	[[nodiscard]] decltype(auto) header(
		this auto &&self,
		std::string_view name,
		std::string_view value) {
		self.response_.headers[name] = std::string{value};
		return builder_result(std::forward<decltype(self)>(self));
	}

private:
	Response response_;
	std::string code_{};
	std::string type_{"about:blank"};
	std::string title_{};
	std::string detail_{};
	std::string instance_{};
	std::vector<std::pair<std::string, std::string>> extensions_{};
	std::vector<std::pair<std::string, std::string>> fields_{};
	bool dirty_{true};

	template<class Self>
	[[nodiscard]] static decltype(auto) builder_result(
		Self &&self) {
		if constexpr (std::is_lvalue_reference_v<Self>) {
			return (self);
		} else {
			return Problem{std::move(self)};
		}
	}

	void rebuild_response() {
		if (!dirty_) {
			return;
		}
		detail::ProblemBodyBuilder body;
		body.member("type", type_.empty() ? std::string_view{"about:blank"} : std::string_view{type_});
		body.member("title", title_);
		std::array<char, std::numeric_limits<int>::digits10 + 3> status_buffer{};
		auto const [end, error] =
			std::to_chars(status_buffer.data(), status_buffer.data() + status_buffer.size(), response_.status);
		auto _ = error;
		body.raw_member("status", std::string_view{status_buffer.data(), end});
		if (!detail_.empty()) {
			body.member("detail", detail_);
		}
		if (!instance_.empty()) {
			body.member("instance", instance_);
		}
		if (!code_.empty()) {
			body.member("code", code_);
		}
		for (auto const &[name, value]: extensions_) {
			body.member(name, value);
		}
		if (!fields_.empty()) {
			detail::ProblemBodyBuilder fields_body;
			for (auto const &[name, value]: fields_) {
				fields_body.member(name, value);
			}
			auto fields_json = fields_body.finish();
			body.raw_member("fields", fields_json);
		}
		response_.content_type = std::string{Response::kContentTypeProblemJson};
		response_.set_text_body(body.finish());
		dirty_ = false;
	}
};

} // namespace conflux::http

namespace conflux::http::detail {

template<class T>
concept response_builder_like = requires(T &self) {
	self.response.headers;
	self.response.content_type;
};

struct ResponseBuilderOps {
	template<class Self>
	[[nodiscard]] static decltype(auto) builder_result(
		Self &&self) {
		if constexpr (std::is_lvalue_reference_v<Self>) {
			return (self);
		} else {
			return std::remove_cvref_t<Self>{std::move(self)};
		}
	}

	[[nodiscard]] auto &header(
		this auto &self,
		std::string_view name,
		std::string value)
		requires response_builder_like<std::remove_reference_t<decltype(self)>>
	{
		self.response.headers[name] = std::move(value);
		return self;
	}

	[[nodiscard]] auto &header(
		this auto &self,
		std::string_view name,
		std::string_view value)
		requires response_builder_like<std::remove_reference_t<decltype(self)>>
	{
		return self.header(name, std::string{value});
	}

	[[nodiscard]] auto &header(
		this auto &self,
		std::string_view name,
		char const *value)
		requires response_builder_like<std::remove_reference_t<decltype(self)>>
	{
		return self.header(name, std::string{value});
	}

	[[nodiscard]] decltype(auto) header(
		this auto &&self,
		std::string_view name,
		std::string value)
		requires response_builder_like<std::remove_reference_t<decltype(self)>>
			  && std::is_rvalue_reference_v<decltype(self)>
	{
		self.response.headers[name] = std::move(value);
		return builder_result(std::forward<decltype(self)>(self));
	}

	[[nodiscard]] decltype(auto) header(
		this auto &&self,
		std::string_view name,
		std::string_view value)
		requires response_builder_like<std::remove_reference_t<decltype(self)>>
			  && std::is_rvalue_reference_v<decltype(self)>
	{
		return std::forward<decltype(self)>(self).header(name, std::string{value});
	}

	[[nodiscard]] decltype(auto) header(
		this auto &&self,
		std::string_view name,
		char const *value)
		requires response_builder_like<std::remove_reference_t<decltype(self)>>
			  && std::is_rvalue_reference_v<decltype(self)>
	{
		return std::forward<decltype(self)>(self).header(name, std::string{value});
	}

	[[nodiscard]] auto &location(
		this auto &self,
		std::string value)
		requires response_builder_like<std::remove_reference_t<decltype(self)>>
	{
		self.response.headers["Location"] = std::move(value);
		return self;
	}

	[[nodiscard]] auto &location(
		this auto &self,
		std::string_view value)
		requires response_builder_like<std::remove_reference_t<decltype(self)>>
	{
		return self.location(std::string{value});
	}

	[[nodiscard]] auto &location(
		this auto &self,
		char const *value)
		requires response_builder_like<std::remove_reference_t<decltype(self)>>
	{
		return self.location(std::string{value});
	}

	[[nodiscard]] decltype(auto) location(
		this auto &&self,
		std::string value)
		requires response_builder_like<std::remove_reference_t<decltype(self)>>
			  && std::is_rvalue_reference_v<decltype(self)>
	{
		self.response.headers["Location"] = std::move(value);
		return builder_result(std::forward<decltype(self)>(self));
	}

	[[nodiscard]] decltype(auto) location(
		this auto &&self,
		std::string_view value)
		requires response_builder_like<std::remove_reference_t<decltype(self)>>
			  && std::is_rvalue_reference_v<decltype(self)>
	{
		return std::forward<decltype(self)>(self).location(std::string{value});
	}

	[[nodiscard]] decltype(auto) location(
		this auto &&self,
		char const *value)
		requires response_builder_like<std::remove_reference_t<decltype(self)>>
			  && std::is_rvalue_reference_v<decltype(self)>
	{
		return std::forward<decltype(self)>(self).location(std::string{value});
	}

	[[nodiscard]] auto &content_type(
		this auto &self,
		std::string value)
		requires response_builder_like<std::remove_reference_t<decltype(self)>>
	{
		self.response.content_type = std::move(value);
		return self;
	}

	[[nodiscard]] auto &content_type(
		this auto &self,
		std::string_view value)
		requires response_builder_like<std::remove_reference_t<decltype(self)>>
	{
		return self.content_type(std::string{value});
	}

	[[nodiscard]] auto &content_type(
		this auto &self,
		char const *value)
		requires response_builder_like<std::remove_reference_t<decltype(self)>>
	{
		return self.content_type(std::string{value});
	}

	[[nodiscard]] decltype(auto) content_type(
		this auto &&self,
		std::string value)
		requires response_builder_like<std::remove_reference_t<decltype(self)>>
			  && std::is_rvalue_reference_v<decltype(self)>
	{
		self.response.content_type = std::move(value);
		return builder_result(std::forward<decltype(self)>(self));
	}

	[[nodiscard]] decltype(auto) content_type(
		this auto &&self,
		std::string_view value)
		requires response_builder_like<std::remove_reference_t<decltype(self)>>
			  && std::is_rvalue_reference_v<decltype(self)>
	{
		return std::forward<decltype(self)>(self).content_type(std::string{value});
	}

	[[nodiscard]] decltype(auto) content_type(
		this auto &&self,
		char const *value)
		requires response_builder_like<std::remove_reference_t<decltype(self)>>
			  && std::is_rvalue_reference_v<decltype(self)>
	{
		return std::forward<decltype(self)>(self).content_type(std::string{value});
	}

	[[nodiscard]] auto &cookie(
		this auto &self,
		CookieBuilder value)
		requires response_builder_like<std::remove_reference_t<decltype(self)>>
	{
		self.response.set_cookie(std::move(value));
		return self;
	}

	[[nodiscard]] decltype(auto) cookie(
		this auto &&self,
		CookieBuilder value)
		requires response_builder_like<std::remove_reference_t<decltype(self)>>
			  && std::is_rvalue_reference_v<decltype(self)>
	{
		self.response.set_cookie(std::move(value));
		return builder_result(std::forward<decltype(self)>(self));
	}
};

} // namespace conflux::http::detail

export namespace conflux::http {

struct Created : detail::ResponseBuilderOps {
	Response response;
};

template<class T>
struct CreatedBody : Created {
	using value_type = std::remove_cvref_t<T>;

	constexpr explicit CreatedBody(
		Response response)
		: Created{.response = std::move(response)} {}
};

template<class T>
struct Json {
	using value_type = std::remove_cvref_t<T>;

	value_type value;

	constexpr Json(
		value_type v)
		: value(std::move(v)) {}

	[[nodiscard]] constexpr value_type const &operator *() const noexcept { return value; }
	[[nodiscard]] constexpr value_type const *operator ->() const noexcept { return std::addressof(value); }
};

template<class T>
Json(T) -> Json<std::remove_cvref_t<T>>;

template<std::size_t N>
struct FixedString {
	char value[N]{};

	consteval FixedString(
		char const (&text)[N]) {
		std::copy_n(text, N, value);
	}

	[[nodiscard]] constexpr std::string_view view() const noexcept { return {value, N - 1}; }
};

template<FixedString Name, class T = std::string_view>
struct Path {
	using value_type = T;

	T value{};

	[[nodiscard]] static constexpr std::string_view name() noexcept { return Name.view(); }
	[[nodiscard]] constexpr T const &get() const noexcept { return value; }
	[[nodiscard]] constexpr T const &operator *() const noexcept { return value; }
	template<class U>
		requires requires(T const &v, U &&fallback) { v.value_or(std::forward<U>(fallback)); }
	[[nodiscard]] constexpr decltype(auto) value_or(
		U &&fallback) const {
		return value.value_or(std::forward<U>(fallback));
	}
};

template<std::size_t Index, class T = std::string_view>
struct PathAt {
	using value_type = T;
	static constexpr std::size_t index = Index;

	T value{};

	[[nodiscard]] constexpr T const &get() const noexcept { return value; }
	[[nodiscard]] constexpr T const &operator *() const noexcept { return value; }
};

template<FixedString Name, class T = std::string_view>
struct Query {
	using value_type = T;

	T value{};

	[[nodiscard]] static constexpr std::string_view name() noexcept { return Name.view(); }
	[[nodiscard]] constexpr T const &get() const noexcept { return value; }
	[[nodiscard]] constexpr T const &operator *() const noexcept { return value; }
	template<class U>
		requires requires(T const &v, U &&fallback) { v.value_or(std::forward<U>(fallback)); }
	[[nodiscard]] constexpr decltype(auto) value_or(
		U &&fallback) const {
		return value.value_or(std::forward<U>(fallback));
	}
};

template<FixedString Name, class T = std::string_view>
struct RequiredQuery {
	using value_type = T;

	T value{};

	[[nodiscard]] static constexpr std::string_view name() noexcept { return Name.view(); }
	[[nodiscard]] constexpr T const &get() const noexcept { return value; }
	[[nodiscard]] constexpr T const &operator *() const noexcept { return value; }
	template<class U>
		requires requires(T const &v, U &&fallback) { v.value_or(std::forward<U>(fallback)); }
	[[nodiscard]] constexpr decltype(auto) value_or(
		U &&fallback) const {
		return value.value_or(std::forward<U>(fallback));
	}
};

template<FixedString Name, class T = std::string_view>
using OptionalQuery = Query<Name, std::optional<T>>;

template<FixedString Name, class T = std::string_view>
struct Header {
	using value_type = T;

	T value{};

	[[nodiscard]] static constexpr std::string_view name() noexcept { return Name.view(); }
	[[nodiscard]] constexpr T const &get() const noexcept { return value; }
	[[nodiscard]] constexpr T const &operator *() const noexcept { return value; }
	template<class U>
		requires requires(T const &v, U &&fallback) { v.value_or(std::forward<U>(fallback)); }
	[[nodiscard]] constexpr decltype(auto) value_or(
		U &&fallback) const {
		return value.value_or(std::forward<U>(fallback));
	}
};

template<FixedString Name, class T = std::string_view>
struct RequiredHeader {
	using value_type = T;

	T value{};

	[[nodiscard]] static constexpr std::string_view name() noexcept { return Name.view(); }
	[[nodiscard]] constexpr T const &get() const noexcept { return value; }
	[[nodiscard]] constexpr T const &operator *() const noexcept { return value; }
	template<class U>
		requires requires(T const &v, U &&fallback) { v.value_or(std::forward<U>(fallback)); }
	[[nodiscard]] constexpr decltype(auto) value_or(
		U &&fallback) const {
		return value.value_or(std::forward<U>(fallback));
	}
};

template<FixedString Name, class T = std::string_view>
using OptionalHeader = Header<Name, std::optional<T>>;

template<FixedString Name, class T = std::string_view>
struct Cookie {
	using value_type = T;

	T value{};

	[[nodiscard]] static constexpr std::string_view name() noexcept { return Name.view(); }
	[[nodiscard]] constexpr T const &get() const noexcept { return value; }
	[[nodiscard]] constexpr T const &operator *() const noexcept { return value; }
	template<class U>
		requires requires(T const &v, U &&fallback) { v.value_or(std::forward<U>(fallback)); }
	[[nodiscard]] constexpr decltype(auto) value_or(
		U &&fallback) const {
		return value.value_or(std::forward<U>(fallback));
	}
};

template<FixedString Name, class T = std::string_view>
struct RequiredCookie {
	using value_type = T;

	T value{};

	[[nodiscard]] static constexpr std::string_view name() noexcept { return Name.view(); }
	[[nodiscard]] constexpr T const &get() const noexcept { return value; }
	[[nodiscard]] constexpr T const &operator *() const noexcept { return value; }
	template<class U>
		requires requires(T const &v, U &&fallback) { v.value_or(std::forward<U>(fallback)); }
	[[nodiscard]] constexpr decltype(auto) value_or(
		U &&fallback) const {
		return value.value_or(std::forward<U>(fallback));
	}
};

template<FixedString Name, class T = std::string_view>
using OptionalCookie = Cookie<Name, std::optional<T>>;

template<FixedString Name, class T = std::string_view>
struct Form {
	using value_type = T;

	T value{};

	[[nodiscard]] static constexpr std::string_view name() noexcept { return Name.view(); }
	[[nodiscard]] constexpr T const &get() const noexcept { return value; }
	[[nodiscard]] constexpr T const &operator *() const noexcept { return value; }
	template<class U>
		requires requires(T const &v, U &&fallback) { v.value_or(std::forward<U>(fallback)); }
	[[nodiscard]] constexpr decltype(auto) value_or(
		U &&fallback) const {
		return value.value_or(std::forward<U>(fallback));
	}
};

template<FixedString Name, class T = std::string_view>
struct RequiredForm {
	using value_type = T;

	T value{};

	[[nodiscard]] static constexpr std::string_view name() noexcept { return Name.view(); }
	[[nodiscard]] constexpr T const &get() const noexcept { return value; }
	[[nodiscard]] constexpr T const &operator *() const noexcept { return value; }
	template<class U>
		requires requires(T const &v, U &&fallback) { v.value_or(std::forward<U>(fallback)); }
	[[nodiscard]] constexpr decltype(auto) value_or(
		U &&fallback) const {
		return value.value_or(std::forward<U>(fallback));
	}
};

template<FixedString Name, class T = std::string_view>
using OptionalForm = Form<Name, std::optional<T>>;

#if CONFLUX_HAS_JSON
template<class T>
struct QueryParams {
	using value_type = std::remove_cvref_t<T>;

	value_type value;

	[[nodiscard]] constexpr value_type const &get() const noexcept { return value; }
	[[nodiscard]] constexpr value_type const &operator *() const noexcept { return value; }
	[[nodiscard]] constexpr value_type const *operator ->() const noexcept { return std::addressof(value); }
};

template<class T>
struct FormParams {
	using value_type = std::remove_cvref_t<T>;

	value_type value;

	[[nodiscard]] constexpr value_type const &get() const noexcept { return value; }
	[[nodiscard]] constexpr value_type const &operator *() const noexcept { return value; }
	[[nodiscard]] constexpr value_type const *operator ->() const noexcept { return std::addressof(value); }
};
#endif

struct BodyText {
	std::string_view value{};

	[[nodiscard]] constexpr std::string_view get() const noexcept { return value; }
	[[nodiscard]] constexpr std::string_view operator *() const noexcept { return value; }
};

struct BodyBytes {
	std::span<std::byte const> value{};

	[[nodiscard]] constexpr std::span<std::byte const> get() const noexcept { return value; }
	[[nodiscard]] constexpr std::span<std::byte const> operator *() const noexcept { return value; }
	[[nodiscard]] std::string_view text_view() const noexcept {
		if (value.empty()) {
			return {};
		}
		return {reinterpret_cast<char const *>(value.data()), value.size()};
	}
};

struct OwnedBodyBytes {
	std::string value;

	[[nodiscard]] std::string const &get() const noexcept { return value; }
	[[nodiscard]] std::string const &operator *() const noexcept { return value; }
};

#if CONFLUX_HAS_JSON
struct JsonDocument {
	using value_type = json::Document;

	value_type value;

	[[nodiscard]] value_type const &get() const noexcept { return value; }
	[[nodiscard]] value_type const &operator *() const noexcept { return value; }
	[[nodiscard]] value_type const *operator ->() const noexcept { return std::addressof(value); }
};

struct JsonPatch {
	using value_type = json::Document;

	value_type value;

	[[nodiscard]] value_type const &get() const noexcept { return value; }
	[[nodiscard]] value_type const &operator *() const noexcept { return value; }
	[[nodiscard]] value_type const *operator ->() const noexcept { return std::addressof(value); }
};

struct MergePatch {
	using value_type = json::Document;

	value_type value;

	[[nodiscard]] value_type const &get() const noexcept { return value; }
	[[nodiscard]] value_type const &operator *() const noexcept { return value; }
	[[nodiscard]] value_type const *operator ->() const noexcept { return std::addressof(value); }
};
#endif

struct Multipart {
	conflux::http::HttpFieldsView form;
	std::span<conflux::http::UploadedFile const> files;

	[[nodiscard]] std::string_view form_value(
		std::string_view name) const {
		return form[name];
	}

	[[nodiscard]] conflux::http::UploadedFile const *file(
		std::string_view name) const noexcept {
		for (auto const &item: files) {
			if (item.name == name) {
				return std::addressof(item);
			}
		}
		return nullptr;
	}
};

enum class BodyMode : std::uint8_t {
	none,
	buffered_raw,
	buffered_multipart,
	streaming_raw,
	streaming_multipart,
};

[[nodiscard]] constexpr std::string_view body_mode_name(
	BodyMode mode) noexcept {
	switch (mode) {
	case BodyMode::none               : return "none";
	case BodyMode::buffered_raw       : return "buffered_raw";
	case BodyMode::buffered_multipart : return "buffered_multipart";
	case BodyMode::streaming_raw      : return "streaming_raw";
	case BodyMode::streaming_multipart: return "streaming_multipart";
	}
	return "none";
}

struct RequestId {
	std::string_view value{};

	[[nodiscard]] constexpr std::string_view get() const noexcept { return value; }
	[[nodiscard]] constexpr std::string_view operator *() const noexcept { return value; }
};

struct ConnectionInfo {
	std::string_view remote_addr{};
	bool is_tls{};
};

struct TraceContext {
	std::string_view traceparent{};
};

struct BearerToken {
	std::string_view token{};

	[[nodiscard]] constexpr std::string_view get() const noexcept { return token; }
	[[nodiscard]] constexpr std::string_view operator *() const noexcept { return token; }
};

struct RequiredBearerToken {
	std::string_view token{};

	[[nodiscard]] constexpr std::string_view get() const noexcept { return token; }
	[[nodiscard]] constexpr std::string_view operator *() const noexcept { return token; }
};

struct OptionalBearerToken {
	std::optional<std::string_view> token{};

	[[nodiscard]] constexpr std::optional<std::string_view> get() const noexcept { return token; }
	[[nodiscard]] constexpr std::optional<std::string_view> operator *() const noexcept { return token; }
};

struct BasicAuth {
	std::string username;
	std::string password;
};

struct RequiredBasicAuth {
	BasicAuth credentials;

	[[nodiscard]] BasicAuth const &get() const noexcept { return credentials; }
	[[nodiscard]] BasicAuth const &operator *() const noexcept { return credentials; }
	[[nodiscard]] BasicAuth const *operator ->() const noexcept { return std::addressof(credentials); }
};

struct OptionalBasicAuth {
	std::optional<BasicAuth> credentials;

	[[nodiscard]] std::optional<BasicAuth> const &get() const noexcept { return credentials; }
	[[nodiscard]] std::optional<BasicAuth> const &operator *() const noexcept { return credentials; }
};

template<class T>
struct State {
	T *value{};

	[[nodiscard]] constexpr explicit operator bool() const noexcept { return value != nullptr; }
	[[nodiscard]] constexpr T *try_get() const noexcept { return value; }
	[[nodiscard]] constexpr T &get() const noexcept { return *value; }
	[[nodiscard]] constexpr T &operator *() const noexcept { return *value; }
	[[nodiscard]] constexpr T *operator ->() const noexcept { return value; }
};

struct ValidationIssue {
	std::string code{};
	std::string message{};
	std::string method{};
	std::string path{};
	std::string source_file{};
	std::uint_least32_t source_line{};
	std::string related_source_file{};
	std::uint_least32_t related_source_line{};
};

struct ValidationReport {
	std::vector<ValidationIssue> issues;
	std::vector<conflux::http::ConfigIssue> config_issues;
	std::vector<conflux::runtime::CapabilityIssue> capability_issues;
	bool capability_issues_block_startup = false;

	[[nodiscard]] bool ok() const noexcept {
		return issues.empty() && config_issues.empty() && !capability_issues_block_startup;
	}
	explicit operator bool() const noexcept { return ok(); }
	[[nodiscard]] std::string summary() const {
		if (issues.empty() && config_issues.empty() && capability_issues.empty()) {
			return {};
		}
		std::string out;
		auto append = [&](std::string text) {
			if (!out.empty()) {
				out += '\n';
			}
			out += std::move(text);
		};
		for (auto const &issue: issues) {
			auto const code = issue.code.empty() ? "app.validation" : issue.code;
			append(std::format("{} {} [{}]: {}", issue.method, issue.path, code, issue.message));
		}
		for (auto const &issue: config_issues) {
			append(conflux::http::config_issue_summary(issue));
		}
		for (auto const &issue: capability_issues) {
			append(std::format("capability.{}: {}", issue.feature, issue.message));
		}
		return out;
	}
	[[nodiscard]] std::string detailed_summary() const {
		if (issues.empty() && config_issues.empty() && capability_issues.empty()) {
			return {};
		}
		std::string out;
		auto append = [&](std::string text) {
			if (!out.empty()) {
				out += '\n';
			}
			out += std::move(text);
		};
		for (auto const &issue: issues) {
			auto const code = issue.code.empty() ? "app.validation" : issue.code;
			std::string line = std::format("{} {} [{}]: {}", issue.method, issue.path, code, issue.message);
			if (!issue.source_file.empty()) {
				line += std::format(" at {}:{}", issue.source_file, issue.source_line);
			}
			if (!issue.related_source_file.empty()) {
				line += std::format(" related {}:{}", issue.related_source_file, issue.related_source_line);
			}
			append(std::move(line));
		}
		for (auto const &issue: config_issues) {
			append(conflux::http::config_issue_summary(issue));
		}
		for (auto const &issue: capability_issues) {
			append(std::format("capability.{}: {} {}", issue.feature, issue.message, issue.hint));
		}
		return out;
	}
};

struct AppRouteInfo {
	std::string method;
	std::string path;
	std::string name;
	std::string handler_kind;
	std::string source_file;
	std::uint_least32_t source_line{};
	std::vector<std::string> extractors;
	std::vector<std::string> path_params;
	std::vector<std::pair<std::string, std::string>> path_param_types;
	std::size_t required_state_count{};
	std::vector<std::string> consumes;
	std::vector<std::string> produces;
	std::string request_body_schema;
	std::string response_schema;
	int success_status{kHttpOk};
	bool problem_response{};
	std::size_t max_body_size{};
	std::chrono::milliseconds timeout{};
	std::size_t middleware_count{};
	std::string rate_limit;
	std::string bearer_token_policy;
	std::string openapi_summary;
	bool allow_get_body{};
	BodyMode body_mode{BodyMode::none};
};

struct AppStaticMountInfo {
	std::string url_prefix;
	std::string root_dir;
	std::string source_file;
	std::uint_least32_t source_line{};
};

} // namespace conflux::http
