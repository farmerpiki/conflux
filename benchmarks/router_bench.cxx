import std;
import conflux.types;

import conflux.net.compress;
import conflux.net.http;
import bench_common;
namespace benchmark_detail {

inline std::atomic<std::size_t> sink{};
struct Config {
	bool list_only = false;
	std::string filter;
	enum class Format : std::uint8_t {
		table,
		json,
	};
	Format format = Format::table;
	BenchArgs bench_args{};
};
using BenchFn = std::function<std::size_t()>;
struct Case {
	std::string_view name;
	std::string_view description;
	std::size_t default_iterations;
	BenchFn run;
};
[[gnu::const]] std::size_t iterations_for_payload(
	std::size_t payload_size) {
	if (payload_size <= 512) {
		return 50000;
	}
	if (payload_size <= 4096) {
		return 20000;
	}
	if (payload_size <= 16384) {
		return 5000;
	}
	return 1000;
}
bool force_gzip_backend(
	conflux::http::GzipBackend backend) {
	conflux::http::set_compression_calibration(conflux::http::CompressionCalibration::disabled);
	return conflux::http::set_gzip_backend(backend);
}
void print_usage() {
	std::println("Usage: conflux_benchmarks [--list] [--filter SUBSTR] [--iterations N] [--format table|json]");
}
Config parse_args(
	std::span<char *> args) {
	Config cfg;
	cfg.bench_args = bench_parse_args(args);
	for (std::size_t i = 1; i < args.size(); ++i) {
		std::string_view arg = args[i];
		if (arg == "--list") {
			cfg.list_only = true;
			continue;
		}
		if (arg == "--help" || arg == "-h") {
			print_usage();
			std::exit(0);
		}
		if (arg == "--filter") {
			if (i + 1 >= args.size()) {
				throw std::invalid_argument{"--filter requires a value"};
			}
			cfg.filter = args[++i];
			continue;
		}
		if (arg == "--iterations") {
			if (i + 1 >= args.size()) {
				throw std::invalid_argument{"--iterations requires a value"};
			}
			++i;
			continue;
		}
		if (arg == "--warmup" || arg == "--config-name" || arg == "--samples" || arg == "--batch") {
			if (i + 1 >= args.size()) {
				throw std::invalid_argument{std::format("{} requires a value", arg)};
			}
			++i;
			continue;
		}
		if (arg == "--format") {
			if (i + 1 >= args.size()) {
				throw std::invalid_argument{"--format requires a value"};
			}
			auto const value = std::string_view{args[++i]};
			if (value == "table") {
				cfg.format = Config::Format::table;
			} else if (value == "json") {
				cfg.format = Config::Format::json;
			} else {
				throw std::invalid_argument{"--format must be table or json"};
			}
			continue;
		}
		if (arg == "--json") {
			cfg.format = Config::Format::json;
			continue;
		}
		throw std::invalid_argument{std::format("unknown argument: {}", arg)};
	}
	return cfg;
}
[[gnu::pure]] bool matches_filter(
	Case const &bench,
	std::string_view filter) {
	return filter.empty() || bench.name.contains(filter) || bench.description.contains(filter);
}
[[gnu::const]] std::size_t warmup_iterations(
	std::size_t iterations) {
	return std::clamp(iterations / 10, std::size_t{1}, std::size_t{1000});
}
BenchStats measure_case(
	Case const &bench,
	std::size_t warmup,
	std::size_t iterations,
	BenchArgs const &args) {
	BenchSamplePlan const plan = bench_sample_plan(iterations, warmup, args.samples, args.batch);
	auto stats = bench_measure_batched([&] { sink.fetch_add(bench.run(), std::memory_order_relaxed); }, plan);
	stats.config = args.config_name;
	stats.variant = bench.name;
	stats.throughput = stats.ns_per_iter > 0.0 ? 1e9 / stats.ns_per_iter : 0.0;
	return stats;
}
void print_list(
	std::vector<Case> const &cases) {
	for (auto const &bench: cases) {
		std::println("{:32} {}", bench.name, bench.description);
	}
}
void print_header(
	Config::Format format) {
	if (format == Config::Format::table) {
		std::println("{:32} {:>12} {:>14} {:>14}", "Benchmark", "Iterations", "Total (ms)", "ns/iter");
	}
}
void print_stats(
	BenchStats const &stats,
	Config::Format format) {
	if (format == Config::Format::table) {
		auto const total_ms = static_cast<double>(stats.total_ns) / 1'000'000.0;
		std::println("{:32} {:>12} {:>14.3f} {:>14.1f}", stats.variant, stats.iterations, total_ms, stats.ns_per_iter);
	} else {
		bench_print(stats, true, false);
	}
}
Case make_httpfields_lookup_case() {
	auto headers = std::make_shared<conflux::http::HttpFields>(true);
	headers->emplace_back("Content-Type", "application/json");
	headers->emplace_back("Accept-Encoding", "br, zstd, gzip");
	headers->emplace_back("X-Request-Id", "abc-123");
	headers->emplace_back("X-Forwarded-For", "127.0.0.1");
	return Case{
		.name = "micro/httpfields_lookup",
		.description = "Case-insensitive hot-path header lookup",
		.default_iterations = 2000000,
		.run = [headers] {
			return headers->operator []("accept-encoding").size()
				 + headers->operator []("content-type").size()
				 + headers->operator []("missing").size();
		}};
}
Case make_typed_field_extract_case() {
	auto req = std::make_shared<conflux::http::OwnedRequest>();
	req->headers.set("X-Limit", "128");
	req->query.emplace_back("page", "42");
	req->query.emplace_back("enabled", "true");
	req->cookies.emplace_back("sid", "abc-123");
	return Case{
		.name = "micro/typed_field_extract",
		.description = "Typed request field extraction from cached request fields",
		.default_iterations = 2000000,
		.run = [req] {
			auto page = req->query_as<std::uint32_t>("page");
			auto limit = req->header_as<std::uint32_t>("x-limit");
			auto enabled = req->query_as<bool>("enabled");
			auto sid = req->cookie_as<std::string_view>("sid");
			return static_cast<std::size_t>(page.value_or(0))
				 + static_cast<std::size_t>(limit.value_or(0))
				 + static_cast<std::size_t>(enabled.value_or(false))
				 + sid.value_or(std::string_view{}).size();
		}};
}
Case make_router_exact_case() {
	struct State {
		conflux::http::Router router;
		conflux::http::OwnedRequest req;
	};
	auto state = std::make_shared<State>();
	state->router.get("/health", [](conflux::http::RequestView const &) {
		return conflux::http::Response::text("ok");
	});
	state->req.method = "GET";
	state->req.path = "/health";
	state->req.version = "HTTP/1.1";
	state->req.remote_addr = "127.0.0.1";
	return Case{
		.name = "micro/router_dispatch_exact",
		.description = "Exact-path route dispatch without middleware",
		.default_iterations = 500000,
		.run = [state] { return state->router.dispatch(state->req).text_body().size(); }};
}
Case make_router_params_case() {
	struct State {
		conflux::http::Router router;
		conflux::http::OwnedRequest req;
	};
	auto state = std::make_shared<State>();
	state->router.get("/users/{user}/posts/{post}", [](conflux::http::RequestView const &req) {
		return conflux::http::Response::text(std::format("{}:{}", req.params["user"], req.params["post"]));
	});
	state->req.method = "GET";
	state->req.path = "/users/alice/posts/42";
	state->req.version = "HTTP/1.1";
	state->req.remote_addr = "127.0.0.1";
	return Case{
		.name = "micro/router_dispatch_params",
		.description = "Parameterized route matching with two captures",
		.default_iterations = 300000,
		.run = [state] { return state->router.dispatch(state->req).text_body().size(); }};
}
Case make_router_dense_head_exact_case() {
	struct State {
		conflux::http::Router router;
		conflux::http::OwnedRequest req;
	};
	auto state = std::make_shared<State>();
	constexpr std::size_t route_count = 1024;
	for (std::size_t i = 0; i < route_count; ++i) {
		state->router.get(std::format("/dense/head/{:04}", i), [i](conflux::http::RequestView const &) {
			return conflux::http::Response::text(std::format("route-{}", i));
		});
	}
	state->req.method = "HEAD";
	state->req.path = "/dense/head/0999";
	state->req.version = "HTTP/1.1";
	state->req.remote_addr = "127.0.0.1";
	return Case{
		.name = "micro/router_dispatch_dense_head_exact",
		.description = "HEAD dispatch over a dense exact-route GET table",
		.default_iterations = 500000,
		.run = [state] {
			auto resp = state->router.dispatch(state->req);
			return static_cast<std::size_t>(resp.status)
				 + static_cast<std::size_t>(resp.head_only)
				 + resp.text_body().size();
		}};
}
Case make_compress_case() {
	struct State {
		conflux::http::Router router;
		conflux::http::OwnedRequest req;
		std::shared_ptr<std::string> payload{std::make_shared<std::string>()};
	};
	auto state = std::make_shared<State>();
	state->payload->assign(4096, 'x');
	state->router.use(conflux::http::compress_middleware({.min_body_size = 0}));
	state->router.get("/data", [payload = state->payload](conflux::http::RequestView const &) {
		return conflux::http::Response::text(*payload);
	});
	state->req.method = "GET";
	state->req.path = "/data";
	state->req.version = "HTTP/1.1";
	state->req.remote_addr = "127.0.0.1";
	state->req.headers["Accept-Encoding"] = "br, zstd, gzip";
	return Case{
		.name = "micro/compress_middleware",
		.description = "Compression negotiation and body rewrite on a text response",
		.default_iterations = 20000,
		.run = [state] {
			auto resp = state->router.dispatch(state->req);
			return resp.text_body().size() + resp.headers["Content-Encoding"].size();
		}};
}
Case make_compress_negotiation_miss_case() {
	struct State {
		conflux::http::Router router;
		conflux::http::OwnedRequest req;
		std::shared_ptr<std::string> payload{std::make_shared<std::string>()};
	};
	auto state = std::make_shared<State>();
	state->payload->assign(4096, 'x');
	state->router.use(conflux::http::compress_middleware({.min_body_size = 0}));
	state->router.get("/data", [payload = state->payload](conflux::http::RequestView const &) {
		return conflux::http::Response::text(*payload);
	});
	state->req.method = "GET";
	state->req.path = "/data";
	state->req.version = "HTTP/1.1";
	state->req.remote_addr = "127.0.0.1";
	state->req.headers["Accept-Encoding"] = "identity";
	return Case{
		.name = "micro/compress_negotiation_miss",
		.description = "Compression middleware with no matching encoding",
		.default_iterations = 200000,
		.run = [state] {
			auto resp = state->router.dispatch(state->req);
			return resp.text_body().size() + resp.headers["Content-Encoding"].size();
		}};
}
Case make_compress_below_threshold_case() {
	struct State {
		conflux::http::Router router;
		conflux::http::OwnedRequest req;
		std::shared_ptr<std::string> payload{std::make_shared<std::string>()};
	};
	auto state = std::make_shared<State>();
	state->payload->assign(128, 'x');
	state->router.use(conflux::http::compress_middleware({.min_body_size = 256}));
	state->router.get("/data", [payload = state->payload](conflux::http::RequestView const &) {
		return conflux::http::Response::text(*payload);
	});
	state->req.method = "GET";
	state->req.path = "/data";
	state->req.version = "HTTP/1.1";
	state->req.remote_addr = "127.0.0.1";
	state->req.headers["Accept-Encoding"] = "br, zstd, gzip";
	return Case{
		.name = "micro/compress_below_threshold",
		.description = "Compression middleware fast path for bodies below min size",
		.default_iterations = 300000,
		.run = [state] {
			auto resp = state->router.dispatch(state->req);
			return resp.text_body().size() + resp.headers["Content-Encoding"].size();
		}};
}
Case make_codec_payload_case_owned(
	std::string codec_name,
	std::size_t payload_size) {
	struct State {
		std::string name;
		std::string description;
		conflux::http::Router router;
		conflux::http::OwnedRequest req;
		std::shared_ptr<std::string> payload{std::make_shared<std::string>()};
	};
	auto state = std::make_shared<State>();
	state->name = std::format("codec/{}/{}B", codec_name, payload_size);
	state->description =
		std::format("Compression path pinned to {} for {} std::byte text payloads", codec_name, payload_size);
	state->payload->assign(payload_size, 'x');
	state->router.use(conflux::http::compress_middleware({.min_body_size = 0}));
	state->router.get("/data", [payload = state->payload](conflux::http::RequestView const &) {
		return conflux::http::Response::text(*payload);
	});
	state->req.method = "GET";
	state->req.path = "/data";
	state->req.version = "HTTP/1.1";
	state->req.remote_addr = "127.0.0.1";
	state->req.headers["Accept-Encoding"] = codec_name;
	return Case{
		.name = state->name,
		.description = state->description,
		.default_iterations = iterations_for_payload(payload_size),
		.run = [state] {
			auto resp = state->router.dispatch(state->req);
			return resp.text_body().size() + resp.headers["Content-Encoding"].size();
		}};
}
[[nodiscard]] std::string load_corpus(
	std::string_view relative_path) {
	auto const path = std::filesystem::path{__FILE__}.parent_path() / "corpus" / relative_path;
	std::ifstream input{path, std::ios::binary};
	if (!input) {
		throw std::runtime_error{std::format("cannot open compression corpus: {}", path.string())};
	}
	std::ostringstream bytes;
	bytes << input.rdbuf();
	return std::move(bytes).str();
}
Case make_codec_corpus_case(
	std::string codec_name,
	std::string corpus_name,
	std::shared_ptr<std::string const> payload) {
	struct State {
		std::string name;
		std::string description;
		conflux::http::Router router;
		conflux::http::OwnedRequest req;
		std::shared_ptr<std::string const> payload;
	};
	auto state = std::make_shared<State>();
	state->name = std::format("codec/{}/corpus/{}", codec_name, corpus_name);
	state->description = std::format(
		"Compression path pinned to {} for the {} JSON corpus ({} bytes)",
		codec_name,
		corpus_name,
		payload->size());
	state->payload = std::move(payload);
	state->router.use(conflux::http::compress_middleware({.min_body_size = 0}));
	state->router.get("/data", [payload = state->payload](conflux::http::RequestView const &) {
		return conflux::http::Response::json(*payload);
	});
	state->req.method = "GET";
	state->req.path = "/data";
	state->req.version = "HTTP/1.1";
	state->req.remote_addr = "127.0.0.1";
	state->req.headers["Accept-Encoding"] = codec_name;
	return Case{
		.name = state->name,
		.description = state->description,
		.default_iterations = iterations_for_payload(state->payload->size()),
		.run = [state] {
			auto resp = state->router.dispatch(state->req);
			return resp.text_body().size() + resp.headers["Content-Encoding"].size();
		}};
}
Case make_gzip_backend_payload_case(
	conflux::http::GzipBackend backend,
	std::size_t payload_size) {
	struct State {
		std::string name;
		std::string description;
		conflux::http::Router router;
		conflux::http::OwnedRequest req;
		std::shared_ptr<std::string> payload{std::make_shared<std::string>()};
		conflux::http::GzipBackend backend;
		bool configured = false;
	};
	auto state = std::make_shared<State>();
	state->backend = backend;
	state->name = std::format("backend/{}/{}B", conflux::http::gzip_backend_name(backend), payload_size);
	state->description = std::format(
		"Gzip backend {} on {} std::byte text payloads",
		conflux::http::gzip_backend_name(backend),
		payload_size);
	state->payload->assign(payload_size, 'x');
	state->router.use(conflux::http::compress_middleware({.min_body_size = 0}));
	state->router.get("/data", [payload = state->payload](conflux::http::RequestView const &) {
		return conflux::http::Response::text(*payload);
	});
	state->req.method = "GET";
	state->req.path = "/data";
	state->req.version = "HTTP/1.1";
	state->req.remote_addr = "127.0.0.1";
	state->req.headers["Accept-Encoding"] = "gzip";
	return Case{
		.name = state->name,
		.description = state->description,
		.default_iterations = iterations_for_payload(payload_size),
		.run = [state] {
			bool const ok = state->configured || force_gzip_backend(state->backend);
			if (!ok) {
				return std::size_t{0};
			}
			state->configured = true;
			auto resp = state->router.dispatch(state->req);
			return resp.text_body().size() + resp.headers["Content-Encoding"].size();
		}};
}
Case make_route_json_case() {
	struct State {
		conflux::http::Router router;
		conflux::http::OwnedRequest req;
	};
	auto state = std::make_shared<State>();
	state->router.get("/api/users/{user}/posts/{post}", [](conflux::http::RequestView const &req) {
		return conflux::http::Response::json(
			std::format(R"({{"user":"{}","post":"{}","ok":true}})", req.params["user"], req.params["post"]));
	});
	state->req.method = "GET";
	state->req.path = "/api/users/alice/posts/42";
	state->req.version = "HTTP/1.1";
	state->req.remote_addr = "127.0.0.1";
	return Case{
		.name = "flow/route_json_only",
		.description = "Route params plus JSON body construction without middleware",
		.default_iterations = 200000,
		.run = [state] { return state->router.dispatch(state->req).text_body().size(); }};
}
Case make_route_json_with_header_middleware_case() {
	struct State {
		conflux::http::Router router;
		conflux::http::OwnedRequest req;
	};
	auto state = std::make_shared<State>();
	state->router.use([](conflux::http::RequestView const &req, conflux::http::Router::Handler const &next) {
		auto resp = next(req);
		resp.headers["X-Bench"] = "flow";
		return resp;
	});
	state->router.get("/api/users/{user}/posts/{post}", [](conflux::http::RequestView const &req) {
		return conflux::http::Response::json(
			std::format(R"({{"user":"{}","post":"{}","ok":true}})", req.params["user"], req.params["post"]));
	});
	state->req.method = "GET";
	state->req.path = "/api/users/alice/posts/42";
	state->req.version = "HTTP/1.1";
	state->req.remote_addr = "127.0.0.1";
	return Case{
		.name = "flow/route_json_with_header_mw",
		.description = "Route params and JSON construction with a lightweight middleware wrapper",
		.default_iterations = 150000,
		.run = [state] {
			auto resp = state->router.dispatch(state->req);
			return resp.text_body().size() + resp.headers["X-Bench"].size();
		}};
}
Case make_route_json_with_compress_negotiation_case() {
	struct State {
		conflux::http::Router router;
		conflux::http::OwnedRequest req;
	};
	auto state = std::make_shared<State>();
	state->router.use(conflux::http::compress_middleware({.min_body_size = 0}));
	state->router.get("/api/users/{user}/posts/{post}", [](conflux::http::RequestView const &req) {
		return conflux::http::Response::json(
			std::format(R"({{"user":"{}","post":"{}","ok":true}})", req.params["user"], req.params["post"]));
	});
	state->req.method = "GET";
	state->req.path = "/api/users/alice/posts/42";
	state->req.version = "HTTP/1.1";
	state->req.remote_addr = "127.0.0.1";
	state->req.headers["Accept-Encoding"] = "identity";
	return Case{
		.name = "flow/route_json_with_compress_miss",
		.description = "Route params and JSON body through compression middleware with no matching codec",
		.default_iterations = 150000,
		.run = [state] {
			auto resp = state->router.dispatch(state->req);
			return resp.text_body().size() + resp.headers["Content-Encoding"].size();
		}};
}
Case make_flow_route_case() {
	struct State {
		conflux::http::Router router;
		conflux::http::OwnedRequest req;
	};
	auto state = std::make_shared<State>();
	state->router.use([](conflux::http::RequestView const &req, conflux::http::Router::Handler const &next) {
		auto resp = next(req);
		resp.headers["X-Bench"] = "flow";
		return resp;
	});
	state->router.use(conflux::http::compress_middleware({.min_body_size = 0}));
	state->router.get("/api/users/{user}/posts/{post}", [](conflux::http::RequestView const &req) {
		return conflux::http::Response::json(
			std::format(R"({{"user":"{}","post":"{}","ok":true}})", req.params["user"], req.params["post"]));
	});
	state->req.method = "GET";
	state->req.path = "/api/users/alice/posts/42";
	state->req.version = "HTTP/1.1";
	state->req.remote_addr = "127.0.0.1";
	state->req.headers["Accept-Encoding"] = "br, zstd, gzip";
	return Case{
		.name = "flow/api_route_with_middleware",
		.description = "Full in-process request flow through middleware, params, and response shaping",
		.default_iterations = 100000,
		.run = [state] {
			auto resp = state->router.dispatch(state->req);
			return resp.text_body().size() + resp.headers["X-Bench"].size();
		}};
}
Case make_flow_not_found_case() {
	struct State {
		conflux::http::Router router;
		conflux::http::OwnedRequest req;
	};
	auto state = std::make_shared<State>();
	state->router.use(
		[](conflux::http::RequestView const &req, conflux::http::Router::Handler const &next) { return next(req); });
	state->router.get("/api/health", [](conflux::http::RequestView const &) {
		return conflux::http::Response::text("ok");
	});
	state->req.method = "GET";
	state->req.path = "/api/missing/resource";
	state->req.version = "HTTP/1.1";
	state->req.remote_addr = "127.0.0.1";
	return Case{
		.name = "flow/not_found_request",
		.description = "Miss path through the router stack",
		.default_iterations = 200000,
		.run = [state] {
			auto resp = state->router.dispatch(state->req);
			return static_cast<std::size_t>(resp.status) + resp.text_body().size();
		}};
}
std::vector<Case> build_cases() {
	std::vector<Case> cases;
	cases.push_back(make_httpfields_lookup_case());
	cases.push_back(make_typed_field_extract_case());
	cases.push_back(make_router_exact_case());
	cases.push_back(make_router_params_case());
	cases.push_back(make_router_dense_head_exact_case());
	cases.push_back(make_compress_case());
	cases.push_back(make_compress_negotiation_miss_case());
	cases.push_back(make_compress_below_threshold_case());
	cases.push_back(make_route_json_case());
	cases.push_back(make_route_json_with_header_middleware_case());
	cases.push_back(make_route_json_with_compress_negotiation_case());
	cases.push_back(make_flow_route_case());
	cases.push_back(make_flow_not_found_case());
#if CONFLUX_HAS_COMPRESS || CONFLUX_HAS_ZSTD
	auto const api_response =
		std::make_shared<std::string const>(load_corpus("route_payloads/content_generation_response.json"));
	auto const github_events = std::make_shared<std::string const>(load_corpus("github_events.json"));
#endif
#if CONFLUX_HAS_COMPRESS
	cases.push_back(make_codec_payload_case_owned("gzip", 512));
	cases.push_back(make_codec_payload_case_owned("gzip", 4096));
	cases.push_back(make_codec_payload_case_owned("gzip", 16384));
	cases.push_back(make_codec_payload_case_owned("gzip", 65536));
	cases.push_back(make_codec_corpus_case("gzip", "api_response", api_response));
	cases.push_back(make_codec_corpus_case("gzip", "github_events", github_events));
#endif
#if CONFLUX_HAS_ZSTD
	cases.push_back(make_codec_payload_case_owned("zstd", 512));
	cases.push_back(make_codec_payload_case_owned("zstd", 4096));
	cases.push_back(make_codec_payload_case_owned("zstd", 16384));
	cases.push_back(make_codec_payload_case_owned("zstd", 65536));
	cases.push_back(make_codec_corpus_case("zstd", "api_response", api_response));
	cases.push_back(make_codec_corpus_case("zstd", "github_events", github_events));
#endif
#if CONFLUX_HAS_COMPRESS
	cases.push_back(make_gzip_backend_payload_case(conflux::http::GzipBackend::zlib, 512));
	cases.push_back(make_gzip_backend_payload_case(conflux::http::GzipBackend::zlib, 4096));
	cases.push_back(make_gzip_backend_payload_case(conflux::http::GzipBackend::zlib, 16384));
	cases.push_back(make_gzip_backend_payload_case(conflux::http::GzipBackend::zlib, 65536));
#endif
#if CONFLUX_HAS_LIBDEFLATE
	cases.push_back(make_gzip_backend_payload_case(conflux::http::GzipBackend::libdeflate, 512));
	cases.push_back(make_gzip_backend_payload_case(conflux::http::GzipBackend::libdeflate, 4096));
	cases.push_back(make_gzip_backend_payload_case(conflux::http::GzipBackend::libdeflate, 16384));
	cases.push_back(make_gzip_backend_payload_case(conflux::http::GzipBackend::libdeflate, 65536));
#endif
#if CONFLUX_HAS_ZLIB_NG
	cases.push_back(make_gzip_backend_payload_case(conflux::http::GzipBackend::zlib_ng, 512));
	cases.push_back(make_gzip_backend_payload_case(conflux::http::GzipBackend::zlib_ng, 4096));
	cases.push_back(make_gzip_backend_payload_case(conflux::http::GzipBackend::zlib_ng, 16384));
	cases.push_back(make_gzip_backend_payload_case(conflux::http::GzipBackend::zlib_ng, 65536));
#endif
#if CONFLUX_HAS_ISAL
	cases.push_back(make_gzip_backend_payload_case(conflux::http::GzipBackend::isa_l, 512));
	cases.push_back(make_gzip_backend_payload_case(conflux::http::GzipBackend::isa_l, 4096));
	cases.push_back(make_gzip_backend_payload_case(conflux::http::GzipBackend::isa_l, 16384));
	cases.push_back(make_gzip_backend_payload_case(conflux::http::GzipBackend::isa_l, 65536));
#endif
	return cases;
}

} // namespace benchmark_detail
int main(
	int argc,
	char **argv) {
	if (argc >= 2 && std::string_view{argv[1]} == "--bench-info") {
		std::print(
			"{}\n",
			R"({"name":"router","parser":"standard","configs":[{"name":"default","extra":{"claim_scope":"diagnostic","interpretation":"Single config covering route hot-path micros, repeated-byte compression ceilings, and paired realistic API-response/GitHub-events JSON corpus rows for the supported dynamic codecs, gzip and zstd. Brotli remains a precompressed static-sidecar format."},"target_ms":500,"max_iterations":1000000,"calibration_iterations":16,"args":["--iterations","0"]}]})");
		return 0;
	}
	try {
		auto const cfg = benchmark_detail::parse_args({argv, static_cast<std::size_t>(argc)});
		auto cases = benchmark_detail::build_cases();

		std::vector<benchmark_detail::Case const *> selected;
		selected.reserve(cases.size());
		for (auto const &bench: cases) {
			if (benchmark_detail::matches_filter(bench, cfg.filter)) {
				selected.push_back(&bench);
			}
		}

		if (cfg.list_only) {
			benchmark_detail::print_list(cases);
			return 0;
		}
		if (selected.empty()) {
			throw std::runtime_error{"no benchmark cases matched the current filter"};
		}

		benchmark_detail::print_header(cfg.format);
		for (auto const *bench: selected) {
			auto const iterations =
				cfg.bench_args.iterations == 0 ? bench->default_iterations : cfg.bench_args.iterations;
			auto const warmup = cfg.bench_args.iterations == 0 ? benchmark_detail::warmup_iterations(iterations) :
																 cfg.bench_args.warmup;
			auto const stats = benchmark_detail::measure_case(*bench, warmup, iterations, cfg.bench_args);
			benchmark_detail::print_stats(stats, cfg.format);
		}
		std::println(std::cerr, "sink={}", benchmark_detail::sink.load(std::memory_order_relaxed));
		return 0;
	} catch (std::exception const &ex) {
		std::println(std::cerr, "conflux_benchmarks: {}", ex.what());
		benchmark_detail::print_usage();
		return 1;
	}
}
