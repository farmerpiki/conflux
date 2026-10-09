module conflux.net.router;

import std;
import conflux.types;
import conflux.net.http.types;
import conflux.net.http.server_types;
import conflux.net.http.realtime;
import conflux.net.http.static_files;
import conflux.net.http.static_core;
import conflux.net.router_dispatch;
import conflux.net.router_match;
import conflux.net.router_static;
import conflux.work;
import conflux.net.config;
import conflux.crypto;
import conflux.utils;

namespace {

std::string ws_accept_key(
	std::string_view client_key) {
	static constexpr std::string_view kMagic = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
	std::string input{client_key};
	input += kMagic;
	auto digest = conflux::crypto::sha1(conflux::crypto::to_unsigned_span(input));
	return conflux::crypto::base64_encode(std::span{digest.data(), digest.size()});
}

bool is_valid_client_key(
	std::string_view key) {
	if (key.size() != 24) {
		return false;
	}
	auto decoded = conflux::crypto::base64_decode(key);
	return decoded.size() == 16 && conflux::crypto::base64_encode(conflux::crypto::to_unsigned_span(decoded)) == key;
}

bool is_valid_handshake(
	conflux::http::RequestView const &req) {
	return req.method == "GET"
		&& req.version == "HTTP/1.1"
		&& std::ranges::any_of(
			   req.headers,
			   [](auto const &field) {
				   return conflux::http::ascii_iequals(field.first, "upgrade")
					   && conflux::http::header_token_contains(field.second, "websocket");
			   })
		&& std::ranges::any_of(
			   req.headers,
			   [](auto const &field) {
				   return conflux::http::ascii_iequals(field.first, "connection")
					   && conflux::http::header_token_contains(field.second, "upgrade");
			   })
		&& req.headers.header_count("sec-websocket-version") == 1
		&& req.headers.header_count("sec-websocket-key") == 1
		&& conflux::utils::trim(req.headers.header_value("sec-websocket-version")) == "13"
		&& is_valid_client_key(conflux::utils::trim(req.headers.header_value("sec-websocket-key")));
}

} // namespace

namespace conflux::http {

struct RouteLookupIndex {
	std::vector<std::size_t> generic{};
	conflux::support::TransparentStringMap<std::vector<std::size_t>> by_first_literal{};
	conflux::support::TransparentStringMap<std::size_t> exact{};
};

struct MethodRouteLookupIndex {
	std::string method{};
	RouteLookupIndex routes{};
};

struct PreparedRoutePattern {
	std::vector<conflux::http::detail::Segment> pattern{};
	std::string path_pattern{};
	std::string exact_path{};
	bool has_exact_path{};
};

struct RouterWorkPoolAccess {
	mutable std::mutex mutex_{};
	WorkPool *pool_{};

	void reset(
		WorkPool *pool) {
		std::lock_guard lock{mutex_};
		pool_ = pool;
	}

	[[nodiscard]] RouterWorkPoolAccess const *operator ->() const noexcept { return this; }

	template<typename Job>
	[[nodiscard]] bool enqueue(
		Job &&job) const {
		std::lock_guard lock{mutex_};
		return pool_ != nullptr && pool_->enqueue(std::forward<Job>(job));
	}
};

struct RouterDispatchState {
	struct Route {
		std::string method{};
		std::vector<conflux::http::detail::Segment> pattern{};
		std::string path_pattern{};
		std::string exact_path{};
		bool has_exact_path{};
		Router::Handler handler{};
	};
	struct SseRoute {
		std::vector<conflux::http::detail::Segment> pattern{};
		std::string path_pattern{};
		std::string exact_path{};
		bool has_exact_path{};
		Router::SseHandler handler{};
	};
	struct ContextRoute {
		std::string method{};
		std::vector<conflux::http::detail::Segment> pattern{};
		std::string path_pattern{};
		std::string exact_path{};
		bool has_exact_path{};
		std::shared_ptr<std::chrono::milliseconds> timeout{};
		bool streaming_upload{};
		Router::ContextHandler handler{};
	};
	std::vector<Route> routes{};
	std::vector<SseRoute> sse_routes{};
	std::vector<ContextRoute> context_routes{};
	std::vector<MethodRouteLookupIndex> route_indexes{};
	RouteLookupIndex sse_index{};
	std::vector<MethodRouteLookupIndex> context_route_indexes{};
	std::vector<Router::Middleware> middlewares{};
	std::vector<Router::ContextMiddleware> context_middlewares{};
	Router::Handler not_found_handler{};
	Router::ErrorHandler error_handler{};
	RouterWorkPoolAccess work_pool{};
};

struct Router::Impl {
	std::shared_ptr<RouterDispatchState> dispatch = std::make_shared<RouterDispatchState>();
	std::shared_ptr<WorkPool> work_pool{};
	std::shared_ptr<conflux::http::detail::StaticCacheStore> static_cache{};
	conflux::http::StaticFileCacheConfig static_file_cache{};

	~Impl() { dispatch->work_pool.reset(nullptr); }

	[[nodiscard]] std::shared_ptr<WorkPool> ensure_work_pool() {
		if (work_pool == nullptr) {
			work_pool = std::make_shared<WorkPool>();
			dispatch->work_pool.reset(work_pool.get());
		}
		return work_pool;
	}
};

namespace {

[[nodiscard]] std::vector<std::size_t> const &empty_route_indices() noexcept {
	static std::vector<std::size_t> const empty{};
	return empty;
}

template<typename Fn>
[[nodiscard]] auto make_shared_one_shot_next(
	Fn &&fn) {
	auto used = std::make_shared<std::atomic_bool>(false);
	return [used, fn = std::forward<Fn>(fn)]<typename... Args>(Args &&...args) mutable -> decltype(auto) {
		if (used->exchange(true, std::memory_order_acq_rel)) {
			throw std::logic_error{"middleware next() called more than once"};
		}
		return fn(std::forward<Args>(args)...);
	};
}

[[nodiscard]] std::optional<std::string_view> first_literal_key(
	std::vector<conflux::http::detail::Segment> const &pattern) noexcept {
	std::size_t index = 0;
	if (pattern.size() > 1 && !pattern[0].is_param && !pattern[0].is_wildcard && pattern[0].value.empty()) {
		index = 1;
	}
	if (index >= pattern.size()) {
		return std::nullopt;
	}
	auto const &segment = pattern[index];
	if (segment.is_param || segment.is_wildcard) {
		return std::nullopt;
	}
	return std::string_view{segment.value};
}

[[nodiscard]] std::optional<std::string_view> first_path_key(
	std::string_view path) noexcept {
	if (path.empty()) {
		return std::nullopt;
	}
	std::size_t pos = (path.front() == '/') ? std::size_t{1} : std::size_t{0};
	auto const next = path.find('/', pos);
	return (next == std::string_view::npos) ? path.substr(pos) : path.substr(pos, next - pos);
}

[[nodiscard]] bool is_exact_literal_pattern(
	std::vector<conflux::http::detail::Segment> const &pattern) noexcept {
	return std::ranges::none_of(pattern, [](conflux::http::detail::Segment const &segment) {
		return segment.is_param || segment.is_wildcard;
	});
}

void index_route_pattern(
	RouteLookupIndex &index,
	std::vector<conflux::http::detail::Segment> const &pattern,
	std::string_view exact_path,
	std::size_t route_index) {
	if (!exact_path.empty()) {
		index.exact.try_emplace(std::string{exact_path}, route_index);
	}
	if (auto key = first_literal_key(pattern)) {
		index.by_first_literal[std::string{*key}].push_back(route_index);
		return;
	}
	index.generic.push_back(route_index);
}

[[nodiscard]] PreparedRoutePattern prepare_route_pattern(
	std::string_view path) {
	auto parsed = conflux::http::detail::parse_route_pattern(path);
	if (parsed.error) {
		throw std::invalid_argument{*parsed.error};
	}
	auto pattern = std::move(parsed.segments);
	auto const has_exact_path = is_exact_literal_pattern(pattern);
	auto path_pattern = conflux::http::detail::segments_to_pattern(pattern);
	return PreparedRoutePattern{
		.pattern = std::move(pattern),
		.path_pattern = std::move(path_pattern),
		.exact_path = has_exact_path ? std::string{path} : std::string{},
		.has_exact_path = has_exact_path,
	};
}

[[nodiscard]] MethodRouteLookupIndex &find_or_add_method_index(
	std::vector<MethodRouteLookupIndex> &indexes,
	std::string_view method) {
	for (auto &index: indexes) {
		if (index.method == method) {
			return index;
		}
	}
	MethodRouteLookupIndex added;
	added.method = std::string{method};
	indexes.push_back(std::move(added));
	return indexes.back();
}

[[nodiscard]] MethodRouteLookupIndex const *find_method_index(
	std::vector<MethodRouteLookupIndex> const &indexes,
	std::string_view method) noexcept {
	for (auto const &index: indexes) {
		if (index.method == method) {
			return &index;
		}
	}
	return nullptr;
}

struct RouteLookupSelection {
	std::optional<std::size_t> exact{};
	std::vector<std::size_t> const *literal{&empty_route_indices()};
	std::vector<std::size_t> const *generic{&empty_route_indices()};
};

[[nodiscard]] RouteLookupSelection select_routes_for_path(
	RouteLookupIndex const &index,
	std::string_view path) noexcept {
	RouteLookupSelection selected;
	selected.generic = &index.generic;
	if (auto exact = index.exact.find(path); exact != index.exact.end()) {
		selected.exact = exact->second;
	}
	if (auto key = first_path_key(path)) {
		if (auto found = index.by_first_literal.find(*key); found != index.by_first_literal.end()) {
			selected.literal = &found->second;
		}
	}
	return selected;
}

template<typename RouteT>
struct IndexedRouteRange {
	std::vector<RouteT> const *routes{};
	std::optional<std::size_t> exact_index{};
	std::vector<std::size_t> const *literal_indices{&empty_route_indices()};
	std::vector<std::size_t> const *generic_indices{&empty_route_indices()};

	struct Iterator {
		using value_type = RouteT;
		using difference_type = std::ptrdiff_t;
		using iterator_concept = std::input_iterator_tag;
		using iterator_category = std::input_iterator_tag;

		std::vector<RouteT> const *routes{};
		std::optional<std::size_t> exact_index{};
		std::vector<std::size_t> const *literal_indices{};
		std::vector<std::size_t> const *generic_indices{};
		bool exact_done{};
		std::size_t literal_pos{};
		std::size_t generic_pos{};

		[[nodiscard]] bool done() const noexcept {
			return (!exact_index || exact_done)
				&& literal_pos >= literal_indices->size()
				&& generic_pos >= generic_indices->size();
		}

		[[nodiscard]] std::size_t current_index() const noexcept {
			auto current = exact_index && !exact_done ? *exact_index : std::numeric_limits<std::size_t>::max();
			if (literal_pos < literal_indices->size()) {
				current = std::min(current, (*literal_indices)[literal_pos]);
			}
			if (generic_pos < generic_indices->size()) {
				current = std::min(current, (*generic_indices)[generic_pos]);
			}
			return current;
		}

		[[nodiscard]] RouteT const &operator *() const noexcept { return (*routes)[current_index()]; }

		Iterator &operator ++() noexcept {
			auto const current = current_index();
			if (exact_index && !exact_done && *exact_index == current) {
				exact_done = true;
			}
			if (literal_pos < literal_indices->size() && (*literal_indices)[literal_pos] == current) {
				++literal_pos;
			}
			if (generic_pos < generic_indices->size() && (*generic_indices)[generic_pos] == current) {
				++generic_pos;
			}
			return *this;
		}

		void operator ++(
			int) noexcept {
			++(*this);
		}

		[[nodiscard]] bool operator ==(
			std::default_sentinel_t) const noexcept {
			return done();
		}

		[[nodiscard]] bool operator !=(
			std::default_sentinel_t) const noexcept {
			return !done();
		}
	};

	[[nodiscard]] bool empty() const noexcept {
		return !exact_index && literal_indices->empty() && generic_indices->empty();
	}

	[[nodiscard]] Iterator begin() const noexcept {
		return Iterator{
			.routes = routes,
			.exact_index = exact_index,
			.literal_indices = literal_indices,
			.generic_indices = generic_indices,
		};
	}

	[[nodiscard]] std::default_sentinel_t end() const noexcept { return {}; }
};

template<typename RouteT>
[[nodiscard]] IndexedRouteRange<RouteT> indexed_route_range(
	std::vector<RouteT> const &routes,
	RouteLookupSelection selected) noexcept {
	return IndexedRouteRange<RouteT>{
		.routes = &routes,
		.exact_index = selected.exact,
		.literal_indices = selected.literal,
		.generic_indices = selected.generic,
	};
}

[[nodiscard]] RouteLookupSelection select_method_routes(
	std::vector<MethodRouteLookupIndex> const &indexes,
	std::string_view method,
	std::string_view path) noexcept {
	auto const *index = find_method_index(indexes, method);
	if (!index) {
		return {};
	}
	return select_routes_for_path(index->routes, path);
}

template<typename RouteT>
struct CombinedIndexedRouteRange {
	IndexedRouteRange<RouteT> primary{};
	IndexedRouteRange<RouteT> fallback{};

	struct Iterator {
		using value_type = RouteT;
		using difference_type = std::ptrdiff_t;
		using iterator_concept = std::input_iterator_tag;
		using iterator_category = std::input_iterator_tag;

		CombinedIndexedRouteRange const *owner{};
		std::size_t phase{};
		typename IndexedRouteRange<RouteT>::Iterator current{};

		void skip_empty() noexcept {
			while (owner != nullptr && phase < 2 && current == std::default_sentinel) {
				++phase;
				if (phase == 1) {
					current = owner->fallback.begin();
				}
			}
		}

		[[nodiscard]] RouteT const &operator *() const noexcept { return *current; }

		Iterator &operator ++() noexcept {
			++current;
			skip_empty();
			return *this;
		}

		void operator ++(
			int) noexcept {
			++(*this);
		}

		[[nodiscard]] bool operator ==(
			std::default_sentinel_t) const noexcept {
			return owner == nullptr || phase >= 2;
		}

		[[nodiscard]] bool operator !=(
			std::default_sentinel_t) const noexcept {
			return !(*this == std::default_sentinel);
		}
	};

	[[nodiscard]] Iterator begin() const noexcept {
		Iterator it{.owner = this, .phase = 0, .current = primary.begin()};
		it.skip_empty();
		return it;
	}

	[[nodiscard]] bool empty() const noexcept { return primary.empty() && fallback.empty(); }

	[[nodiscard]] std::default_sentinel_t end() const noexcept { return {}; }
};

template<typename RouteT>
[[nodiscard]] CombinedIndexedRouteRange<RouteT> selected_request_routes(
	std::vector<RouteT> const &routes,
	std::vector<MethodRouteLookupIndex> const &indexes,
	std::string_view method,
	std::string_view path,
	bool is_head) noexcept {
	auto primary_method = is_head ? std::string_view{"HEAD"} : method;
	return CombinedIndexedRouteRange<RouteT>{
		.primary = indexed_route_range(routes, select_method_routes(indexes, primary_method, path)),
		.fallback = indexed_route_range(
			routes,
			is_head ? select_method_routes(indexes, std::string_view{"GET"}, path) : RouteLookupSelection{}),
	};
}

template<typename RouteT>
void append_route_info(
	std::vector<conflux::http::RouteInfo> &result,
	std::string_view method,
	RouteT const &route) {
	conflux::http::RouteInfo info;
	info.method = std::string{method};
	info.path_pattern = route.path_pattern;
	for (auto const &seg: route.pattern) {
		if (seg.is_param || seg.is_wildcard) {
			info.path_params.push_back(seg.value);
		}
	}
	result.push_back(std::move(info));
}

template<typename RouteT>
void append_route_infos(
	std::vector<conflux::http::RouteInfo> &result,
	std::vector<RouteT> const &routes) {
	for (auto const &route: routes) {
		append_route_info(result, route.method, route);
	}
}

template<typename ImplT>
[[nodiscard]] Response dispatch_router_sync(
	ImplT const &impl,
	conflux::http::RequestView const &req,
	std::string_view path_sv,
	bool is_head) {
	auto routes = selected_request_routes(impl.routes, impl.route_indexes, req.method, path_sv, is_head);
	auto sse_routes = indexed_route_range(
		impl.sse_routes,
		is_head ? RouteLookupSelection{} : select_routes_for_path(impl.sse_index, path_sv));
	return conflux::http::detail::dispatch_immediate_routes(
		req,
		path_sv,
		is_head,
		routes,
		sse_routes,
		impl.not_found_handler,
		impl.error_handler,
		impl.work_pool);
}

template<typename ImplT>
[[nodiscard]] std::optional<Response> dispatch_router_async(
	ImplT const &impl,
	conflux::http::RequestView const &req,
	conflux::http::RequestContext const &ctx,
	std::string_view path_sv,
	bool is_head) {
	auto routes =
		selected_request_routes(impl.context_routes, impl.context_route_indexes, req.method, path_sv, is_head);
	return conflux::http::detail::dispatch_context_routes(req, ctx, path_sv, routes, is_head);
}

template<typename ImplT>
[[nodiscard]] bool has_matching_context_route(
	ImplT const &impl,
	conflux::http::RequestView const &req,
	conflux::http::RequestContext const &ctx,
	std::string_view path_sv,
	bool is_head) {
	auto routes =
		selected_request_routes(impl.context_routes, impl.context_route_indexes, req.method, path_sv, is_head);
	for (auto const &route: routes) {
		if (route.streaming_upload != static_cast<bool>(ctx.upload_body)) {
			continue;
		}
		conflux::http::HttpFieldsView matched_params;
		if (route.has_exact_path) {
			if (route.exact_path == path_sv) {
				return true;
			}
		} else if (conflux::http::detail::match_segments(route.pattern, path_sv, matched_params)) {
			return true;
		}
	}
	return false;
}

template<typename ImplT>
[[nodiscard]] conflux::work::root::Task<Response> dispatch_router_context_task(
	std::shared_ptr<ImplT> impl,
	conflux::http::OwnedRequest owned_req,
	conflux::http::RequestContext ctx) {
	conflux::http::RequestView const req{owned_req};
	bool const is_head = (req.method == "HEAD");
	std::string_view const path_sv = conflux::http::path_without_query(req.path);
	if (!impl->context_middlewares.empty()) {
		Router::ContextHandler inner =
			[impl](
				conflux::http::RequestView const &r,
				conflux::http::RequestContext const &c) -> conflux::work::root::Task<Response> {
			bool const next_is_head = (r.method == "HEAD");
			std::string_view const next_path = conflux::http::path_without_query(r.path);
			auto routes = selected_request_routes(
				impl->context_routes,
				impl->context_route_indexes,
				r.method,
				next_path,
				next_is_head);
			if (auto deferred_task =
					conflux::http::detail::dispatch_context_route_tasks(r, c, next_path, routes, next_is_head)) {
				auto resp = co_await std::move(deferred_task->task);
				co_return resp;
			}
			co_return dispatch_router_sync(*impl, r, next_path, next_is_head);
		};
		struct Step {
			std::shared_ptr<ImplT> impl_;
			Router::ContextHandler inner_;
			std::size_t idx_{0};

			Step(
				std::shared_ptr<ImplT> impl,
				Router::ContextHandler const *inner)
				: impl_(std::move(impl))
				, inner_(*inner) {}

			conflux::work::root::Task<Response> call(
				std::shared_ptr<Step> self,
				conflux::http::RequestView const &r,
				conflux::http::RequestContext const &c) {
				if (idx_ == impl_->context_middlewares.size()) {
					co_return co_await inner_(r, c);
				}
				auto const &mw = impl_->context_middlewares[idx_++];
				Router::ContextHandler next_handler =
					[self = std::move(self)](
						conflux::http::RequestView const &next_req,
						conflux::http::RequestContext const &next_ctx) mutable -> conflux::work::root::Task<Response> {
					co_return co_await self->call(self, next_req, next_ctx);
				};
				auto next = make_shared_one_shot_next(std::move(next_handler));
				co_return co_await mw(r, c, next);
			}
		};
		auto step = std::make_shared<Step>(impl, &inner);
		co_return co_await step->call(step, req, ctx);
	}
	if (auto resp = dispatch_router_async(*impl, req, ctx, path_sv, is_head)) {
		co_return std::move(*resp);
	}
	co_return dispatch_router_sync(*impl, req, path_sv, is_head);
}

} // namespace

Router::ContextHandler Router::Group::wrap_context(
	ContextHandler h) const {
	for (int i = static_cast<int>(context_middlewares_.size()) - 1; i >= 0; --i) {
		auto mw = context_middlewares_[static_cast<std::size_t>(i)];
		h = [mw = std::move(mw), n = std::move(h)](
				conflux::http::RequestView const &r,
				conflux::http::RequestContext const &c) -> conflux::work::root::Task<Response> {
			co_return co_await mw(r, c, n);
		};
	}
	for (int i = static_cast<int>(middlewares_.size()) - 1; i >= 0; --i) {
		auto mw = middlewares_[static_cast<std::size_t>(i)];
		h = [mw = std::move(mw), n = std::move(h)](
				conflux::http::RequestView const &r,
				conflux::http::RequestContext const &c) -> conflux::work::root::Task<Response> {
			Handler next = [n, c](conflux::http::RequestView const &next_req) -> Response {
				auto invoke_owned = [](ContextHandler handler,
									   OwnedRequest owned,
									   RequestContext context) -> conflux::work::root::Task<Response> {
					RequestView const view{owned};
					co_return co_await handler(view, context);
				};
				return Router::defer_http_task(invoke_owned(n, next_req.to_owned(), c));
			};
			co_return mw(r, next);
		};
	}
	return h;
}

Router::Router()
	: impl_(std::make_unique<Impl>()) {}

Router::Router(
	conflux::http::Config const &cfg)
	: impl_(std::make_unique<Impl>()) {
	impl_->static_file_cache = cfg.static_file_cache;
}

Router::~Router() {}

Router::Router(
	Router &&o) noexcept
	: impl_(std::move(o.impl_)) {}

Router &Router::operator =(
	Router &&o) noexcept {
	impl_ = std::move(o.impl_);
	return *this;
}

void Router::add_prepared(
	std::string_view method,
	std::string_view path,
	Handler handler) {
	auto prepared = prepare_route_pattern(path);
	auto const route_index = impl_->dispatch->routes.size();
	index_route_pattern(
		find_or_add_method_index(impl_->dispatch->route_indexes, method).routes,
		prepared.pattern,
		prepared.exact_path,
		route_index);
	impl_->dispatch->routes.push_back({
		.method = std::string{method},
		.pattern = std::move(prepared.pattern),
		.path_pattern = std::move(prepared.path_pattern),
		.exact_path = std::move(prepared.exact_path),
		.has_exact_path = prepared.has_exact_path,
		.handler = std::move(handler),
	});
}

void Router::add_prepared(
	conflux::http::HttpMethod method,
	std::string_view path,
	Handler handler) {
	add_prepared(conflux::http::http_method_name(method), path, std::move(handler));
}

void Router::add_context_prepared(
	std::string_view method,
	std::string_view path,
	ContextHandler handler) {
	add_context_prepared(method, path, nullptr, std::move(handler));
}

void Router::add_context_prepared(
	std::string_view method,
	std::string_view path,
	std::shared_ptr<std::chrono::milliseconds> timeout,
	ContextHandler handler,
	bool streaming_upload) {
	auto prepared = prepare_route_pattern(path);
	auto const route_index = impl_->dispatch->context_routes.size();
	index_route_pattern(
		find_or_add_method_index(impl_->dispatch->context_route_indexes, method).routes,
		prepared.pattern,
		prepared.exact_path,
		route_index);
	impl_->dispatch->context_routes.push_back({
		.method = std::string{method},
		.pattern = std::move(prepared.pattern),
		.path_pattern = std::move(prepared.path_pattern),
		.exact_path = std::move(prepared.exact_path),
		.has_exact_path = prepared.has_exact_path,
		.timeout = std::move(timeout),
		.streaming_upload = streaming_upload,
		.handler = std::move(handler),
	});
}

void Router::add_context_prepared(
	conflux::http::HttpMethod method,
	std::string_view path,
	ContextHandler handler) {
	add_context_prepared(conflux::http::http_method_name(method), path, std::move(handler));
}

void Router::add_context_prepared(
	conflux::http::HttpMethod method,
	std::string_view path,
	std::shared_ptr<std::chrono::milliseconds> timeout,
	ContextHandler handler) {
	add_context_prepared(conflux::http::http_method_name(method), path, std::move(timeout), std::move(handler));
}

void Router::use_prepared(
	Middleware mw) {
	impl_->dispatch->middlewares.push_back(std::move(mw));
}

void Router::use_context_prepared(
	ContextMiddleware mw) {
	impl_->dispatch->context_middlewares.push_back(std::move(mw));
}

void Router::set_not_found_handler(
	Handler handler) {
	impl_->dispatch->not_found_handler = std::move(handler);
}

void Router::set_error_handler(
	ErrorHandler handler) {
	impl_->dispatch->error_handler = std::move(handler);
}

void Router::sse_prepared(
	std::string_view path,
	SseHandler handler) {
	(void)impl_->ensure_work_pool();
	auto prepared = prepare_route_pattern(path);
	auto const route_index = impl_->dispatch->sse_routes.size();
	index_route_pattern(impl_->dispatch->sse_index, prepared.pattern, prepared.exact_path, route_index);
	impl_->dispatch->sse_routes.push_back({
		.pattern = std::move(prepared.pattern),
		.path_pattern = std::move(prepared.path_pattern),
		.exact_path = std::move(prepared.exact_path),
		.has_exact_path = prepared.has_exact_path,
		.handler = std::move(handler),
	});
}

[[nodiscard]] bool Router::has_context_routes() const noexcept {
	return !impl_->dispatch->context_routes.empty() || !impl_->dispatch->context_middlewares.empty();
}

Router &Router::set_work_pool(
	std::shared_ptr<WorkPool> pool) {
	impl_->dispatch->work_pool.reset(pool.get());
	impl_->work_pool = std::move(pool);
	return *this;
}

[[nodiscard]] std::shared_ptr<WorkPool> Router::work_pool() const {
	return impl_->work_pool;
}

Router &Router::set_static_file_cache(
	conflux::http::StaticFileCacheConfig cfg) {
	impl_->static_file_cache = cfg;
	return *this;
}

Router &Router::ws_prepared(
	std::string_view path,
	WsHandler handler) {
	(void)impl_->ensure_work_pool();
	add_prepared(
		conflux::http::HttpMethod::get,
		path,
		Handler{[h = std::move(handler)](conflux::http::RequestView const &req) mutable -> Response {
			if (!is_valid_handshake(req)) {
				return Response::bad_request();
			}
			auto key = conflux::utils::trim(req.headers.header_value("sec-websocket-key"));
			auto up = std::make_shared<conflux::http::WsUpgrade>();
			up->accept_key = ws_accept_key(key);
			up->handler = h;
			Response r{.status = 101, .status_text = "Switching Protocols"};
			r.set_ws_upgrade(std::move(up));
			return r;
		}});
	return *this;
}

[[nodiscard]] std::vector<conflux::http::RouteInfo> Router::route_infos() const {
	std::vector<conflux::http::RouteInfo> result;
	result.reserve(
		impl_->dispatch->routes.size() + impl_->dispatch->context_routes.size() + impl_->dispatch->sse_routes.size());
	append_route_infos(result, impl_->dispatch->routes);
	append_route_infos(result, impl_->dispatch->context_routes);
	for (auto const &route: impl_->dispatch->sse_routes) {
		append_route_info(result, "GET", route);
	}
	return result;
}

[[nodiscard]] Response Router::defer_http_task(
	conflux::work::root::Task<Response> task) {
	return conflux::http::detail::router_defer_http_task(std::move(task));
}

[[nodiscard]] Response Router::run_async_http_task(
	conflux::work::root::Task<Response> task) {
	return defer_http_task(std::move(task));
}

void Router::launch_sse_handler(
	std::shared_ptr<WorkPool> const &pool,
	SseHandler handler,
	conflux::http::OwnedRequest matched,
	std::shared_ptr<conflux::http::SseChannel> const &channel) {
	conflux::http::detail::router_launch_sse_handler(pool, std::move(handler), std::move(matched), channel);
}

[[nodiscard]] Response Router::run_middlewares(
	conflux::http::RequestView const &req,
	Handler const &inner) const {
	struct Step {
		Router::Impl const *impl_;
		Handler const *inner_;
		std::size_t idx_{0};

		Step(
			Router::Impl const *impl,
			Handler const *inner)
			: impl_(impl)
			, inner_(inner) {}

		Response call(
			conflux::http::RequestView const &r) {
			if (idx_ == impl_->dispatch->middlewares.size()) {
				return (*inner_)(r);
			}
			auto const &mw = impl_->dispatch->middlewares[idx_++];
			std::atomic_bool used{false};
			Handler next{[this, &used](conflux::http::RequestView const &next_req) -> Response {
				if (used.exchange(true, std::memory_order_acq_rel)) {
					throw std::logic_error{"middleware next() called more than once"};
				}
				return call(next_req);
			}};
			return mw(r, next);
		}
	};
	Step s{impl_.get(), &inner};
	return s.call(req);
}

Router &Router::serve_static(
	std::string_view url_prefix,
	std::string root_dir,
	conflux::http::StaticOptions const &sopts) {
	if (!impl_->static_cache) {
		impl_->static_cache = std::make_shared<conflux::http::detail::StaticCacheStore>();
	}
	auto routes = make_static_route_registration(
		url_prefix,
		std::move(root_dir),
		sopts,
		impl_->static_file_cache,
		impl_->static_cache);
	add_prepared("HEAD", routes.pattern, routes.get);
	add_prepared(conflux::http::HttpMethod::get, routes.pattern, std::move(routes.get));
	if (routes.put) {
		add_prepared(conflux::http::HttpMethod::put, routes.pattern, std::move(*routes.put));
	}
	if (routes.del) {
		add_prepared(conflux::http::HttpMethod::delete_, routes.pattern, std::move(*routes.del));
	}
	return *this;
}

[[nodiscard]] Response Router::dispatch(
	conflux::http::OwnedRequest const &req) const {
	conflux::http::RequestView const req_view{req};
	return dispatch(req_view);
}

[[nodiscard]] Response Router::dispatch(
	conflux::http::RequestView const &req) const {
	// HEAD is dispatched as GET; response body is suppressed before sending.
	bool const is_head = (req.method == "HEAD");

	// Strip query std::string before matching.
	auto const path_sv = conflux::http::path_without_query(std::string_view{req.path});

	if (impl_->dispatch->middlewares.empty()) {
		auto resp = dispatch_router_sync(*impl_->dispatch, req, path_sv, is_head);
		resp.head_only = resp.head_only || is_head;
		return resp;
	}

	// Inner handler: performs route matching + 404. Middleware wraps this whole thing.
	Handler inner = [this](conflux::http::RequestView const &r) -> Response {
		bool const next_is_head = (r.method == "HEAD");
		std::string_view const next_path = conflux::http::path_without_query(r.path);
		return dispatch_router_sync(*impl_->dispatch, r, next_path, next_is_head);
	};

	auto resp = run_middlewares(req, inner);
	resp.head_only = resp.head_only || is_head;
	return resp;
}

[[nodiscard]] std::optional<Response> Router::dispatch_context(
	conflux::http::RequestView const &req,
	conflux::http::RequestContext const &ctx) const {
	bool const is_head = (req.method == "HEAD");
	std::string_view const path_sv = conflux::http::path_without_query(req.path);
	if (ctx.upload_body && !has_matching_context_route(*impl_->dispatch, req, ctx, path_sv, is_head)) {
		return std::nullopt;
	}
	if (!impl_->dispatch->middlewares.empty()) {
		Handler inner = [this, ctx](conflux::http::RequestView const &r) -> Response {
			bool const is_head = (r.method == "HEAD");
			std::string_view const path_sv = conflux::http::path_without_query(r.path);
			if (!impl_->dispatch->context_middlewares.empty()) {
				return defer_http_task(dispatch_router_context_task(impl_->dispatch, r.to_owned(), ctx));
			}
			if (auto resp = dispatch_router_async(*impl_->dispatch, r, ctx, path_sv, is_head)) {
				return std::move(*resp);
			}
			return dispatch_router_sync(*impl_->dispatch, r, path_sv, is_head);
		};
		auto resp = run_middlewares(req, inner);
		resp.head_only = resp.head_only || is_head;
		return resp;
	}
	if (!impl_->dispatch->context_middlewares.empty()) {
		return defer_http_task(dispatch_router_context_task(impl_->dispatch, req.to_owned(), ctx));
	}
	return dispatch_router_async(*impl_->dispatch, req, ctx, path_sv, is_head);
}

} // namespace conflux::http
