#include <cerrno>
#include <fcntl.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#include <catch2/catch_test_macros.hpp>

import std;
import conflux.types;
import conflux.net.http.types;
import conflux.file_map;
import conflux.net.http.realtime;
import conflux.net.http.response;
import conflux.work;

namespace chttp = conflux::http;
using namespace conflux::http;
using chttp::DeferredResponse;
using chttp::Response;

static_assert(std::same_as<decltype(std::declval<chttp::CookieBuilder &>().http_only()), chttp::CookieBuilder &>);
static_assert(std::same_as<decltype(std::declval<chttp::CookieBuilder>().http_only()), chttp::CookieBuilder>);
static_assert(std::same_as<
			  decltype(std::declval<chttp::CookieBuilder>().path("/").http_only().same_site(chttp::SameSite::Lax)),
			  chttp::CookieBuilder>);

namespace {

struct SinglePassHeaderTokens {
	std::span<std::string_view const> values{};
	mutable std::size_t position{};

	struct Iterator {
		using value_type = std::string_view;
		using difference_type = std::ptrdiff_t;
		using iterator_concept = std::input_iterator_tag;
		using iterator_category = std::input_iterator_tag;

		SinglePassHeaderTokens const *range{};

		[[nodiscard]] std::string_view operator *() const noexcept { return range->values[range->position]; }
		Iterator &operator ++() noexcept {
			++range->position;
			return *this;
		}
		void operator ++(
			int) noexcept {
			++(*this);
		}
		[[nodiscard]] friend bool operator ==(
			Iterator const &iterator,
			std::default_sentinel_t) noexcept {
			return iterator.range->position == iterator.range->values.size();
		}
	};

	[[nodiscard]] Iterator begin() const noexcept { return {.range = this}; }
	[[nodiscard]] std::default_sentinel_t end() const noexcept { return {}; }
};

static_assert(std::ranges::input_range<SinglePassHeaderTokens const>);
static_assert(!std::ranges::forward_range<SinglePassHeaderTokens const>);

[[nodiscard]] std::uint64_t read_eventfd_value(
	int fd) {
	std::uint64_t value{};
	auto const n = ::read(fd, &value, sizeof(value));
	REQUIRE(n == static_cast<ssize_t>(sizeof(value)));
	return value;
}

void make_eventfd_nonblocking(
	int fd) {
	auto const flags = ::fcntl(fd, F_GETFL, 0);
	REQUIRE(flags >= 0);
	REQUIRE(
		::fcntl(fd, F_SETFL, static_cast<int>(static_cast<unsigned>(flags) | static_cast<unsigned>(O_NONBLOCK))) == 0);
}

[[nodiscard]] bool eventfd_would_block(
	int fd) {
	std::uint64_t value{};
	auto const n = ::read(fd, &value, sizeof(value));
	return n < 0 && errno == EAGAIN;
}

} // namespace

TEST_CASE(
	"http response: first-contact alias and status-code overloads are available",
	"[http.response]") {
	static_assert(std::same_as<chttp::Response, conflux::http::Response>);

	CHECK(conflux::http::Response::status_text_for(kHttpBadRequest) == "Bad Request");
	CHECK(conflux::http::Response::status_text_for(408) == "Request Timeout");
	CHECK(conflux::http::Response::status_text_for(417) == "Expectation Failed");
	CHECK(conflux::http::Response::status_text_for(599).empty());

	auto text = chttp::Response::text("bad", kHttpBadRequest);
	CHECK(text.status == kHttpBadRequest);
	CHECK(text.status_text == "Bad Request");
	CHECK(text.text_body() == "bad");

	auto json = chttp::Response::json("{}", kHttpCreated);
	CHECK(json.status == kHttpCreated);
	CHECK(json.status_text == "Created");
	CHECK(json.content_type == "application/json");

	auto custom = chttp::Response::with_body("x", "application/problem+json", 599);
	CHECK(custom.status == 599);
	CHECK(custom.status_text.empty());
	CHECK(custom.content_type == "application/problem+json");
}

TEST_CASE(
	"http response: factories escape detail strings in generated HTML bodies",
	"[http.response]") {
	auto not_found = conflux::http::Response::not_found("/x?<bad>&\"'");
	CHECK(not_found.status == kHttpNotFound);
	CHECK(not_found.text_body().find("&lt;bad&gt;&amp;&quot;&#39;") != std::string_view::npos);

	auto bad = conflux::http::Response::bad_request("<bad>&\"'");
	CHECK(bad.status == kHttpBadRequest);
	CHECK(bad.text_body().find("&lt;bad&gt;&amp;&quot;&#39;") != std::string_view::npos);

	auto internal = conflux::http::Response::internal_error("<boom>");
	CHECK(internal.status == kHttpInternalServerError);
	CHECK(internal.text_body().find("&lt;boom&gt;") != std::string_view::npos);
}

TEST_CASE(
	"http response: set_cookie and append_vary preserve HTTP header semantics",
	"[http.response]") {
	conflux::http::Response resp;
	resp.set_cookie("session", "abc", "Path=/; HttpOnly");
	resp.set_cookie("theme", "dark");
	resp.set_cookie(
		chttp::CookieBuilder{"remember", "yes"}
			.path("/")
			.http_only()
			.secure()
			.same_site(chttp::SameSite::Lax)
			.max_age(std::chrono::hours{1}));
	CHECK(resp.set_cookies.size() == 3);
	CHECK(resp.set_cookies[0] == "session=abc; Path=/; HttpOnly");
	CHECK(resp.set_cookies[1] == "theme=dark");
	CHECK(resp.set_cookies[2] == "remember=yes; Path=/; HttpOnly; Secure; SameSite=Lax; Max-Age=3600");

	resp.append_vary("Origin");
	resp.append_vary("origin");
	resp.append_vary("Accept-Encoding");
	CHECK(resp.headers["vary"] == "Origin, Accept-Encoding");

	resp.headers["vary"] = "*";
	resp.append_vary("Origin");
	CHECK(resp.headers["vary"] == "*");
}

TEST_CASE(
	"http response: streamed file handle rejects wrong erased type",
	"[http.response]") {
	auto handle = chttp::StreamedFileHandle::from(std::make_shared<int>(17));
	REQUIRE(handle);
	REQUIRE(handle.get_if<int>() != nullptr);
	CHECK(*handle.get_if<int>() == 17);
	CHECK(handle.get_if<double>() == nullptr);
}

TEST_CASE(
	"http response: join_header_tokens renders comma-separated field values",
	"[http.response]") {
	std::vector<std::string> tokens{"GET", "POST", "OPTIONS"};
	CHECK(conflux::http::join_header_tokens(tokens) == "GET, POST, OPTIONS");
	CHECK(conflux::http::join_header_tokens(std::array<std::string_view, 1>{"Origin"}) == "Origin");
	CHECK(conflux::http::join_header_tokens(std::array<std::string_view, 0>{}).empty());
}

TEST_CASE(
	"http response: join_header_tokens consumes single-pass ranges once",
	"[http.response]") {
	std::array<std::string_view, 3> const values{"GET", "POST", "OPTIONS"};
	SinglePassHeaderTokens const tokens{.values = values};
	CHECK(conflux::http::join_header_tokens(tokens) == "GET, POST, OPTIONS");
	CHECK(tokens.position == values.size());
	CHECK(conflux::http::join_header_tokens(SinglePassHeaderTokens{}).empty());
}

TEST_CASE(
	"http response: content_length follows body kind and explicit HEAD hint",
	"[http.response]") {
	conflux::http::Response resp = conflux::http::Response::text("hello");
	CHECK(resp.content_length() == 5);
	CHECK(resp.text_body() == "hello");

	resp.content_length_hint = 123;
	CHECK(resp.content_length() == 123);

	resp.set_text_body("changed");
	resp.content_length_hint = 0;
	CHECK(resp.content_length() == 7);
	CHECK(resp.take_text_body() == "changed");
	CHECK(resp.text_body().empty());
}

TEST_CASE(
	"http response: status factories set expected status, text, headers, and body kinds",
	"[http.response]") {
	{
		auto resp = conflux::http::Response::html("<p>ok</p>", 201, "Created");
		CHECK(resp.status == 201);
		CHECK(resp.status_text == "Created");
		CHECK(resp.content_type == "text/html; charset=utf-8");
		CHECK(resp.text_body() == "<p>ok</p>");
	}
	{
		auto resp = conflux::http::Response::json("{\"ok\":true}", 202, "Accepted");
		CHECK(resp.status == 202);
		CHECK(resp.status_text == "Accepted");
		CHECK(resp.content_type == "application/json");
		CHECK(resp.text_body() == "{\"ok\":true}");
	}
	{
		auto resp = conflux::http::Response::redirect("/next", kHttpPermanentRedirect);
		CHECK(resp.status == kHttpPermanentRedirect);
		CHECK(resp.status_text == "Permanent Redirect");
		CHECK(resp.headers["location"] == "/next");
	}
	{
		auto resp = conflux::http::Response::method_not_allowed({"GET", "POST"});
		CHECK(resp.status == kHttpMethodNotAllowed);
		CHECK(resp.headers["allow"] == "GET, POST");
	}
	{
		auto resp = conflux::http::Response::method_not_allowed();
		CHECK(resp.status == kHttpMethodNotAllowed);
		CHECK(resp.headers.header_count("Allow") == 1);
		CHECK(resp.headers.header_value("Allow").empty());
	}
	{
		auto resp = conflux::http::Response::unauthorized("Basic realm=\"test\"");
		CHECK(resp.status == kHttpUnauthorized);
		CHECK(resp.headers["www-authenticate"] == "Basic realm=\"test\"");
	}
	{
		auto resp = conflux::http::Response::forbidden("<no>");
		CHECK(resp.status == kHttpForbidden);
		CHECK(resp.status_text == "Forbidden");
		CHECK(resp.text_body().find("&lt;no&gt;") != std::string_view::npos);
	}
	{
		auto resp = conflux::http::Response::unprocessable_entity("bad field");
		CHECK(resp.status == kHttpUnprocessableEntity);
		CHECK(resp.status_text == "Unprocessable Entity");
		CHECK(resp.text_body().find("bad field") != std::string_view::npos);
	}
	{
		auto resp = conflux::http::Response::uri_too_long();
		CHECK(resp.status == kHttpUriTooLong);
		CHECK(resp.status_text == "URI Too Long");
	}
	{
		auto resp = conflux::http::Response::header_fields_too_large();
		CHECK(resp.status == kHttpRequestHeaderFieldsTooLarge);
		CHECK(resp.status_text == "Request Header Fields Too Large");
	}
	{
		auto resp = conflux::http::Response::bad_gateway("upstream failed");
		CHECK(resp.status == kHttpBadGateway);
		CHECK(resp.text_body() == "upstream failed");
	}
	{
		auto resp = conflux::http::Response::content_too_large();
		CHECK(resp.status == kHttpRequestEntityTooLarge);
		CHECK(resp.status_text == "Content Too Large");
	}
	{
		auto resp = conflux::http::Response::no_content();
		CHECK(resp.status == kHttpNoContent);
		CHECK(resp.status_text == "No Content");
	}
	{
		auto resp = conflux::http::Response::not_modified(R"("abc")");
		CHECK(resp.status == kHttpNotModified);
		CHECK(resp.status_text == "Not Modified");
		CHECK(resp.headers["etag"] == R"("abc")");
	}
	{
		auto ch = std::make_shared<conflux::http::SseChannel>();
		auto resp = conflux::http::Response::sse(ch);
		CHECK(resp.status == kHttpOk);
		CHECK(resp.content_type == "text/event-stream");
		CHECK(resp.is_sse());
		CHECK(resp.sse_channel_ptr() == ch);
	}
	{
		auto deferred = std::make_shared<conflux::http::DeferredResponse>(std::chrono::milliseconds{10000});
		auto resp = conflux::http::Response::deferred(deferred);
		CHECK(resp.is_deferred());
		CHECK(resp.deferred_response_ptr() == deferred);
	}
}

TEST_CASE(
	"http response: non-text body setters, accessors, and take helpers preserve variant boundaries",
	"[http.response]") {
	conflux::http::Response resp;
	CHECK(resp.is_text());
	CHECK(resp.text_body().empty());

	auto sse = std::make_shared<conflux::http::SseChannel>();
	resp.set_sse_channel(sse);
	CHECK(resp.is_sse());
	CHECK_FALSE(resp.is_text());
	CHECK(resp.sse_channel_ptr() == sse);
	CHECK(resp.content_length() == 0);
	CHECK(resp.take_sse_channel() == sse);
	CHECK_FALSE(resp.sse_channel_ptr());

	auto close_observed = std::make_shared<conflux::http::SseChannel>();
	int closed = 0;
	close_observed->on_close([&] { ++closed; });
	close_observed->close();
	close_observed->close();
	CHECK(closed == 1);
	close_observed->on_close([&] { ++closed; });
	CHECK(closed == 2);

	auto drop_newest = std::make_shared<conflux::http::SseChannel>(4, conflux::http::SseOverflowPolicy::DropNewest);
	CHECK(drop_newest->overflow_policy_vocabulary() == conflux::http::OverflowPolicy::drop_newest);
	CHECK(drop_newest->send("1234"));
	CHECK_FALSE(drop_newest->send("5"));
	CHECK(drop_newest->pressure_metrics().dropped_newest == 1);

	conflux::http::SseChannel view_channel;
	std::string frame = "data: before\n\n";
	CHECK(view_channel.send_view(frame));
	frame.assign("data: after\n\n");
	CHECK(view_channel.drain() == "data: before\n\n");

	auto drop_oldest = std::make_shared<conflux::http::SseChannel>(4, conflux::http::SseOverflowPolicy::DropOldest);
	CHECK(drop_oldest->overflow_policy_vocabulary() == conflux::http::OverflowPolicy::drop_oldest);
	CHECK(drop_oldest->send("1234"));
	CHECK(drop_oldest->send("5"));
	CHECK(drop_oldest->pressure_metrics().dropped_oldest == 1);
	CHECK_FALSE(drop_oldest->send("12345"));
	CHECK(drop_oldest->drain() == "5");
	CHECK(drop_oldest->pressure_metrics().dropped_oldest == 1);
	CHECK(drop_oldest->pressure_metrics().dropped_newest == 1);

	conflux::http::SseChannel event_channel;
	CHECK(event_channel.send_event("message", "first\r\nsecond\nthird"));
	CHECK(event_channel.drain() == "event: message\ndata: first\ndata: second\ndata: third\n\n");
	CHECK_THROWS_AS(event_channel.send_event("bad\nevent", "data"), std::invalid_argument);

	conflux::http::SseBroadcaster broadcaster;
	auto subscriber = broadcaster.subscribe();
	broadcaster.broadcast("message", "first\nsecond");
	CHECK(subscriber->drain() == "event: message\ndata: first\ndata: second\n\n");
	CHECK_THROWS_AS(broadcaster.broadcast("bad\revent", "data"), std::invalid_argument);
	broadcaster.broadcast_data("first\rsecond");
	CHECK(subscriber->drain() == "data: first\ndata: second\n\n");

	auto disconnect = std::make_shared<conflux::http::SseChannel>(
		4,
		conflux::http::sse_overflow_policy(conflux::http::OverflowPolicy::close_connection));
	CHECK(disconnect->send("1234"));
	CHECK_FALSE(disconnect->send("5"));
	CHECK(disconnect->is_closed());
	CHECK(disconnect->pressure_metrics().disconnected_for_pressure == 1);

	auto ws = std::make_shared<conflux::http::WsUpgrade>();
	ws->accept_key = "accept";
	resp.set_ws_upgrade(ws);
	CHECK(resp.is_ws_upgrade());
	CHECK(resp.ws_upgrade_ptr() == ws);
	CHECK(resp.take_ws_upgrade() == ws);
	CHECK_FALSE(resp.ws_upgrade_ptr());

	int sockets[2]{};
	REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
	{
		conflux::http::WsConn conn{sockets[0]};
		int closed = 0;
		conn.on_close([&] { ++closed; });
		CHECK(conn.send_text("hello"));
		auto bytes = std::string_view{"bytes"};
		CHECK(conn.send_binary(std::as_bytes(std::span{bytes.data(), bytes.size()})));
		CHECK(conn.send_ping("p"));
		conn.close();
		conn.close();
		CHECK(closed == 1);
		conn.on_close([&] { ++closed; });
		CHECK(closed == 2);
	}
	::close(sockets[1]);

	auto *mapped_region = ::mmap(nullptr, 8, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	REQUIRE(mapped_region != MAP_FAILED);
	auto mapped = std::make_shared<conflux::file_map::MappedBody>(conflux::file_map::MappedBody{
		.lease = conflux::file_map::make_mapped_file_lease(mapped_region, 8, 8),
		.offset = 3,
		.size = 42});
	resp.set_mapped_file(mapped);
	CHECK(resp.is_mapped_file());
	CHECK(resp.mapped_file_ptr() == mapped);
	CHECK(resp.content_length() == 5);
	CHECK(resp.take_mapped_file() == mapped);
	CHECK_FALSE(resp.mapped_file_ptr());

	auto streamed = std::make_shared<chttp::StreamedFile>();
	streamed->send_offset = 5;
	streamed->send_size = 77;
	streamed->total_size = 100;
	resp.set_streamed_file(streamed);
	CHECK(resp.is_streamed_file());
	CHECK(resp.streamed_file_ptr() == streamed);
	CHECK(resp.content_length() == 77);
	CHECK(resp.take_streamed_file() == streamed);
	CHECK_FALSE(resp.streamed_file_ptr());

	auto deferred = std::make_shared<conflux::http::DeferredResponse>(std::chrono::milliseconds{10000});
	resp.set_deferred_response(deferred);
	CHECK(resp.is_deferred());
	CHECK(resp.deferred_response_ptr() == deferred);
	CHECK(resp.take_deferred_response() == deferred);
	CHECK_FALSE(resp.deferred_response_ptr());

	resp.text_body_mut() = "reset to text";
	CHECK(resp.is_text());
	CHECK(resp.text_body() == "reset to text");
}

TEST_CASE(
	"WsConn failed send close callback can reenter send",
	"[ws][realtime]") {
	int sockets[2]{};
	REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
	::close(sockets[1]);

	conflux::http::WsConn conn{sockets[0]};
	bool callback_ran = false;
	std::future<void> reentrant_done;
	std::jthread reentrant_thread;
	conn.on_close([&] {
		callback_ran = true;
		std::promise<void> done;
		reentrant_done = done.get_future();
		reentrant_thread = std::jthread{[&conn, done = std::move(done)] mutable {
			(void)conn.send_text("final");
			done.set_value();
		}};
		CHECK(reentrant_done.wait_for(std::chrono::milliseconds{250}) == std::future_status::ready);
	});
	CHECK_FALSE(conn.send_text("trigger"));
	CHECK(callback_ran);
	REQUIRE(reentrant_done.valid());
	CHECK(reentrant_done.wait_for(std::chrono::milliseconds{250}) == std::future_status::ready);
}

TEST_CASE(
	"http response: streamed file completion callbacks run once",
	"[http][response]") {
	auto streamed = std::make_shared<chttp::StreamedFile>();
	std::vector<chttp::StreamedFileResult> observed;
	streamed->on_complete([&](chttp::StreamedFileResult result) { observed.push_back(result); });

	streamed->notify_complete();
	streamed->notify_failed();
	streamed->on_complete([&](chttp::StreamedFileResult result) { observed.push_back(result); });

	REQUIRE(observed.size() == 2);
	CHECK(observed[0] == chttp::StreamedFileResult::completed);
	CHECK(observed[1] == chttp::StreamedFileResult::completed);
}

TEST_CASE(
	"http response: conflux::http::DeferredResponse complete wakes eventfd once and stores first response",
	"[http.response]") {
	conflux::http::DeferredResponse deferred{std::chrono::milliseconds{10000}};
	make_eventfd_nonblocking(deferred.eventfd_fd());

	deferred.complete(conflux::http::Response::text("first"));
	deferred.complete(conflux::http::Response::text("second"));

	CHECK(deferred.is_ready());
	CHECK(read_eventfd_value(deferred.eventfd_fd()) == 1);
	CHECK(eventfd_would_block(deferred.eventfd_fd()));

	auto ready = deferred.take_ready();
	REQUIRE(ready.has_value());
	CHECK(ready->text_body() == "first");
	CHECK_FALSE(deferred.is_ready());
	CHECK_FALSE(deferred.take_ready().has_value());
}

TEST_CASE(
	"http response: conflux::http::DeferredResponse deadline expiry wakes eventfd and materializes gateway timeout",
	"[http.response]") {
	conflux::http::DeferredResponse deferred{std::chrono::milliseconds{10000}};
	make_eventfd_nonblocking(deferred.eventfd_fd());

	auto const now = std::chrono::steady_clock::now();
	deferred.set_deadline(now + std::chrono::seconds{1});
	CHECK(read_eventfd_value(deferred.eventfd_fd()) == 1);
	CHECK_FALSE(deferred.expire_if_past_deadline(now));
	CHECK(eventfd_would_block(deferred.eventfd_fd()));

	deferred.set_deadline(now - std::chrono::milliseconds{1});
	CHECK(read_eventfd_value(deferred.eventfd_fd()) == 1);
	CHECK(eventfd_would_block(deferred.eventfd_fd()));
	CHECK(deferred.expire_if_past_deadline(now));
	CHECK(read_eventfd_value(deferred.eventfd_fd()) == 1);
	CHECK(eventfd_would_block(deferred.eventfd_fd()));

	auto ready = deferred.take_ready();
	REQUIRE(ready.has_value());
	CHECK(ready->status == kHttpGatewayTimeout);
	CHECK(ready->status_text == "Gateway Timeout");
}

TEST_CASE(
	"http response: conflux::http::DeferredResponse cancellation methods propagate reasons",
	"[http.response]") {
	namespace root = conflux::work::root;

	auto [deadline_ctl, deadline_src] = root::make_task_control_source<conflux::http::Response>();
	conflux::http::DeferredResponse deadline{std::chrono::milliseconds{10000}};
	deadline.attach_cancel(deadline_ctl);
	deadline.cancel_deadline();
	CHECK(deadline_ctl.cancel_requested());
	REQUIRE(deadline_ctl.cancellation_reason().has_value());
	CHECK(*deadline_ctl.cancellation_reason() == root::CancelReason::deadline);
	(void)deadline_src.try_set_cancelled(root::CancelReason::deadline);

	auto [disconnect_ctl, disconnect_src] = root::make_task_control_source<conflux::http::Response>();
	conflux::http::DeferredResponse disconnect{std::chrono::milliseconds{10000}};
	disconnect.attach_cancel(disconnect_ctl);
	disconnect.cancel_disconnect();
	CHECK(disconnect_ctl.cancel_requested());
	REQUIRE(disconnect_ctl.cancellation_reason().has_value());
	CHECK(*disconnect_ctl.cancellation_reason() == root::CancelReason::requested);
	(void)disconnect_src.try_set_cancelled(root::CancelReason::requested);

	auto [shutdown_ctl, shutdown_src] = root::make_task_control_source<conflux::http::Response>();
	conflux::http::DeferredResponse shutdown{std::chrono::milliseconds{10000}};
	shutdown.attach_cancel(shutdown_ctl);
	shutdown.cancel_shutdown();
	CHECK(shutdown_ctl.cancel_requested());
	REQUIRE(shutdown_ctl.cancellation_reason().has_value());
	CHECK(*shutdown_ctl.cancellation_reason() == root::CancelReason::shutdown);
	(void)shutdown_src.try_set_cancelled(root::CancelReason::shutdown);
}

TEST_CASE(
	"http response: conflux::http::DeferredResponse deadline expiry cancels attached task with deadline reason",
	"[http.response]") {
	namespace root = conflux::work::root;

	auto [ctl, src] = root::make_task_control_source<conflux::http::Response>();
	conflux::http::DeferredResponse deferred{std::chrono::milliseconds{10000}};
	deferred.attach_cancel(ctl);

	auto const now = std::chrono::steady_clock::now();
	deferred.set_deadline(now - std::chrono::milliseconds{1});
	REQUIRE(deferred.expire_if_past_deadline(now));
	CHECK(ctl.cancel_requested());
	REQUIRE(ctl.cancellation_reason().has_value());
	CHECK(*ctl.cancellation_reason() == root::CancelReason::deadline);
	(void)src.try_set_cancelled(root::CancelReason::deadline);
}

TEST_CASE(
	"http response: conflux::http::DeferredResponse deadline expiry invokes attached task cancel hook",
	"[http.response]") {
	namespace root = conflux::work::root;

	std::atomic<int> observed{-1};
	auto [task, src] =
		root::make_cancellable_task_source<conflux::http::Response>([&observed](root::CancelReason reason) noexcept {
			observed.store(static_cast<int>(reason), std::memory_order_release);
		});
	conflux::http::DeferredResponse deferred{std::chrono::milliseconds{10000}};
	deferred.attach_cancel(task.control());

	auto const now = std::chrono::steady_clock::now();
	deferred.set_deadline(now - std::chrono::milliseconds{1});
	REQUIRE(deferred.expire_if_past_deadline(now));
	CHECK(observed.load(std::memory_order_acquire) == static_cast<int>(root::CancelReason::deadline));
	(void)src.try_set_cancelled(root::CancelReason::deadline);
}

TEST_CASE(
	"http response: conflux::http::DeferredResponse cancellation forwards through cancellable wrapper",
	"[http.response]") {
	namespace root = conflux::work::root;

	std::atomic<int> observed{-1};
	auto [child, child_src] =
		root::make_cancellable_task_source<conflux::http::Response>([&observed](root::CancelReason reason) noexcept {
			observed.store(static_cast<int>(reason), std::memory_order_release);
		});
	auto wrapper = root::make_cancellable_task(
		[child = std::move(child)](root::Cancellation cancel) mutable -> root::Task<conflux::http::Response> {
			(void)cancel;
			return std::move(child);
		});
	conflux::http::DeferredResponse deferred{std::chrono::milliseconds{10000}};
	deferred.attach_cancel(wrapper.control());

	auto const now = std::chrono::steady_clock::now();
	deferred.set_deadline(now - std::chrono::milliseconds{1});
	REQUIRE(deferred.expire_if_past_deadline(now));
	CHECK(observed.load(std::memory_order_acquire) == static_cast<int>(root::CancelReason::deadline));
	(void)child_src.try_set_cancelled(root::CancelReason::deadline);
}

TEST_CASE(
	"http response: deferred observers see completion before publication") {
	conflux::http::DeferredResponse response;
	int calls = 0;
	auto const first = response.on_complete([&calls](conflux::http::Response const &ready) {
		++calls;
		CHECK(ready.status == 204);
	});
	response.complete(conflux::http::Response::no_content());
	auto const late = response.on_complete([&calls](conflux::http::Response const &ready) {
		++calls;
		CHECK(ready.status == 204);
	});
	CHECK(first);
	CHECK(late);
	CHECK(calls == 2);
	auto const ready = response.take_ready();
	REQUIRE(ready.has_value());
	CHECK(ready->status == 204);
}

TEST_CASE(
	"http response: deferred observers can re-enter and consumption stays terminal") {
	conflux::http::DeferredResponse response;
	int calls{};
	bool const registered = response.on_complete([&](conflux::http::Response const &ready) {
		CHECK_FALSE(response.is_ready());
		CHECK(response.deadline() > std::chrono::steady_clock::now());
		CHECK_FALSE(response.take_ready());
		CHECK(ready.text_body() == "final");
		++calls;
	});
	REQUIRE(registered);
	response.complete(conflux::http::Response::text("final"));
	CHECK(calls == 1);
	auto ready = response.take_ready();
	REQUIRE(ready);
	CHECK(ready->text_body() == "final");
	CHECK_FALSE(response.on_complete([&](conflux::http::Response const &) { ++calls; }));
	response.complete(conflux::http::Response::text("second"));
	CHECK_FALSE(response.take_ready());
	CHECK_FALSE(response.expire_if_past_deadline(std::chrono::steady_clock::time_point::max()));
	CHECK(calls == 1);
}

TEST_CASE(
	"http response: deferred publication waits for concurrent and reentrant observers") {
	for (bool const expired: {false, true}) {
		conflux::http::DeferredResponse response;
		std::binary_semaphore entered{0};
		std::binary_semaphore release{0};
		std::atomic<int> calls{};
		REQUIRE(response.on_complete([&](conflux::http::Response const &) {
			entered.release();
			release.acquire();
			if (response.on_complete([&](conflux::http::Response const &) { ++calls; })) {
				++calls;
			}
		}));
		if (expired) {
			response.set_deadline(std::chrono::steady_clock::now());
		}
		std::jthread producer{[&] {
			if (expired) {
				auto const _ = response.expire_if_past_deadline(std::chrono::steady_clock::now());
			} else {
				response.complete(conflux::http::Response::text("final"));
			}
		}};
		entered.acquire();
		CHECK_FALSE(response.is_ready());
		CHECK_FALSE(response.take_ready());
		CHECK(response.on_complete([&](conflux::http::Response const &) { ++calls; }));
		release.release();
		producer.join();
		CHECK(calls == 3);
		auto const ready = response.take_ready();
		REQUIRE(ready);
		CHECK(ready->status == (expired ? 504 : 200));
		CHECK_FALSE(response.on_complete([](conflux::http::Response const &) {}));
	}
}

TEST_CASE(
	"http response: empty SSE frames do not consume queue entries") {
	conflux::http::SseChannel channel{4, conflux::http::SseOverflowPolicy::DropNewest};
	for (std::size_t i = 0; i < 4096; ++i) {
		REQUIRE(channel.send(std::string{}));
	}
	CHECK(channel.drain().empty());
	REQUIRE(channel.send("1234"));
	CHECK(channel.send(std::string{}));
	CHECK(channel.dropped_count() == 0);
	auto frames = channel.drain();
	CHECK(frames == "1234");
	channel.close();
	CHECK_FALSE(channel.send(std::string{}));
}

TEST_CASE(
	"http response: nested deferred observers receive only the terminal response") {
	conflux::http::DeferredResponse outer;
	auto inner = std::make_shared<conflux::http::DeferredResponse>();
	std::vector<int> statuses;
	REQUIRE(outer.on_complete([&](auto const &response) { statuses.push_back(response.status); }));
	outer.complete(conflux::http::Response::deferred(inner));
	CHECK(statuses.empty());
	auto wrapper = outer.take_ready();
	REQUIRE(wrapper.has_value());
	REQUIRE(wrapper->is_deferred());
	REQUIRE(outer.on_complete([&](auto const &response) { statuses.push_back(response.status); }));
	inner->complete(conflux::http::Response::unauthorized("Bearer"));
	auto const expected = std::vector<int>{401, 401};
	CHECK(statuses == expected);
}

TEST_CASE(
	"http response: deferred transformations preserve metadata deadline and cancellation") {
	namespace root = conflux::work::root;
	for (bool const expire: {false, true}) {
		auto [control, source] = root::make_task_control_source<conflux::http::Response>();
		auto pending = std::make_shared<conflux::http::DeferredResponse>();
		pending->attach_cancel(control);
		auto response = conflux::http::Response::deferred(pending);
		response.headers["Cache-Control"] = "no-transform";
		response.set_cookie("test", "value");
		auto transformed = conflux::http::DeferredResponse::transform(std::move(response), [](auto ready) {
			ready.headers["X-Transformed"] = "yes";
			return ready;
		});
		auto target = transformed.deferred_response_ptr();
		CHECK(target->deadline() == pending->deadline());
		if (expire) {
			target->set_deadline(std::chrono::steady_clock::now() - std::chrono::milliseconds{1});
			REQUIRE(target->expire_if_past_deadline(std::chrono::steady_clock::now()));
			CHECK(control.cancel_requested());
			CHECK(control.cancellation_reason() == root::CancelReason::deadline);
		} else {
			pending->complete(conflux::http::Response::text("payload"));
			auto ready = target->take_ready();
			REQUIRE(ready.has_value());
			CHECK(ready->headers["Cache-Control"] == "no-transform");
			CHECK(ready->headers["X-Transformed"] == "yes");
			CHECK(ready->set_cookies.size() == 1);
			CHECK(ready->text_body() == "payload");
			target->cancel_shutdown();
			CHECK(control.cancellation_reason() == root::CancelReason::shutdown);
		}
		auto _ = source.try_set_cancelled(expire ? root::CancelReason::deadline : root::CancelReason::shutdown);
	}
}

TEST_CASE(
	"http response: transformed deadlines follow shortening without extending earlier targets or retaining targets") {
	auto source = std::make_shared<DeferredResponse>(std::chrono::seconds{60});
	auto first_response = DeferredResponse::transform(Response::deferred(source), [](auto ready) { return ready; });
	auto first = first_response.deferred_response_ptr();
	auto second_response = DeferredResponse::transform(std::move(first_response), [](auto ready) { return ready; });
	auto second = second_response.deferred_response_ptr();
	CHECK(first->deadline() == source->deadline());
	CHECK(second->deadline() == source->deadline());
	auto const now = std::chrono::steady_clock::now();
	auto const earlier = now + std::chrono::seconds{5};
	first->set_deadline(earlier);
	source->set_deadline(now + std::chrono::seconds{10});
	CHECK(first->deadline() == earlier);
	CHECK(second->deadline() == earlier);
	auto const shortened = now + std::chrono::seconds{2};
	source->set_deadline(shortened);
	CHECK(first->deadline() == shortened);
	CHECK(second->deadline() == shortened);
	std::weak_ptr const weak_first{first};
	std::weak_ptr const weak_second{second};
	first.reset();
	second.reset();
	second_response = Response::text("released");
	CHECK(weak_first.expired());
	CHECK(weak_second.expired());
	source->set_deadline(now + std::chrono::seconds{1});
}

TEST_CASE(
	"HttpFields erase stabilizes a key borrowed from its own storage") {
	for (bool insensitive: {false, true}) {
		for (auto const length: {1, 64, 512}) {
			for (bool value_alias: {false, true}) {
				HttpFields fields{insensitive};
				std::string const key(static_cast<std::size_t>(length), 'a');
				std::string const other(static_cast<std::size_t>(length), 'b');
				fields.append(key, key);
				fields.append(other, "retained");
				fields.append(key, "removed");
				auto const view =
					value_alias ? std::string_view{fields.begin()->second} : std::string_view{fields.begin()->first};
				CHECK(fields.erase(view) == 2);
				REQUIRE(fields.size() == 1);
				CHECK(fields.begin()->first == other);
			}
		}
	}
}

TEST_CASE(
	"http response: extreme deferred timeouts saturate without clock overflow") {
	chttp::DeferredResponse future{std::chrono::milliseconds::max()};
	CHECK(future.deadline() == std::chrono::steady_clock::time_point::max());
	CHECK_FALSE(future.expire_if_past_deadline(std::chrono::steady_clock::now()));
	chttp::DeferredResponse past{std::chrono::milliseconds::min()};
	CHECK(past.deadline() == std::chrono::steady_clock::time_point::min());
	CHECK(past.expire_if_past_deadline(std::chrono::steady_clock::now()));
}
