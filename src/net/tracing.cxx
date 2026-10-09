// conflux::http::OwnedRequest tracing middleware: W3C traceparent propagation + before/after hooks.
// Parses incoming traceparent header (trace-id, parent-id), generates a new
// std::span-id for this hop, and exposes the context to before/after callbacks.
// The outgoing traceparent is set in the response header.
export module conflux.net.tracing;
import std;
import conflux.types;
import conflux.net.http.types;
import conflux.net.router;
import conflux.net.http.response;
import conflux.utils;

export namespace conflux::http {

using conflux::utils::fast_random_bytes;

template<typename>
class TraceCallback;
template<typename R, typename... Args>
class TraceCallback<R(Args...)> {
	struct Concept {
		virtual ~Concept() = default;
		virtual R invoke(Args... args) = 0;
		[[nodiscard]] virtual std::unique_ptr<Concept> clone() const = 0;
	};
	template<typename F>
	struct Model final : Concept {
		F fn;
		explicit Model(
			F f)
			: fn(std::move(f)) {}
		R invoke(
			Args... args) override {
			if constexpr (std::is_void_v<R>) {
				fn(std::forward<Args>(args)...);
			} else {
				return fn(std::forward<Args>(args)...);
			}
		}
		[[nodiscard]] std::unique_ptr<Concept> clone() const override { return std::make_unique<Model>(fn); }
	};
	std::unique_ptr<Concept> impl_{};

public:
	TraceCallback() = default;
	template<typename F>
		requires(!std::same_as<std::remove_cvref_t<F>, TraceCallback> && std::invocable<F &, Args...>)
	TraceCallback(
		F &&fn)
		: impl_(std::make_unique<Model<std::remove_cvref_t<F>>>(std::forward<F>(fn))) {}
	TraceCallback(
		TraceCallback const &other)
		: impl_(other.impl_ ? other.impl_->clone() : nullptr) {}
	TraceCallback(TraceCallback &&) noexcept = default;
	TraceCallback &operator =(
		TraceCallback const &other) {
		if (this == &other) {
			return *this;
		}
		impl_ = other.impl_ ? other.impl_->clone() : nullptr;
		return *this;
	}
	TraceCallback &operator =(TraceCallback &&) noexcept = default;
	explicit operator bool() const noexcept { return static_cast<bool>(impl_); }
	R operator ()(
		Args... args) const {
		return impl_->invoke(std::forward<Args>(args)...);
	}
};
struct TracingContext {
	std::string trace_id; // 32 hex chars
	std::string span_id; // 16 hex chars (this hop)
	std::string parent_id; // 16 hex chars (caller's std::span), may be empty
	std::string traceparent; // full W3C header value: "00-trace-std::span-01"
};
struct TracingOptions {
	// Called before the downstream handler. May modify the request (e.g. inject trace headers).
	TraceCallback<void(conflux::http::OwnedRequest &, TracingContext const &)> on_start{};
	// Called after the downstream handler. May modify the response (e.g. add trace headers).
	TraceCallback<void(conflux::http::OwnedRequest const &, conflux::http::Response &, TracingContext const &)>
		on_end{};
	// Forward the traceparent header in the response.
	bool propagate_in_response{true};
};
namespace tracing_detail {

std::string gen_hex(
	std::size_t nbytes) {
	std::vector<unsigned char> buf(nbytes);
	fast_random_bytes(buf);
	static constexpr std::string_view kHex = "0123456789abcdef";
	std::string out;
	out.reserve(nbytes * 2);
	for (auto b: buf) {
		out += kHex[b >> 4];
		out += kHex[b & 0xF];
	}
	return out;
}
// Parse W3C traceparent: "00-<trace_id>-<parent_id>-<flags>".
// Returns {trace_id, parent_id} or empty strings on parse failure.
std::pair<std::string, std::string> parse_traceparent(
	std::string_view tp) {
	// version(2)-trace_id(32)-parent_id(16)-flags(2) separated by '-'
	if (tp.size() < 55 || tp[2] != '-' || tp[35] != '-' || tp[52] != '-') {
		return {};
	}
	auto is_hex = [](std::string_view s) {
		return std::ranges::all_of(s, [](unsigned char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
	};
	auto trace_id = tp.substr(3, 32);
	auto parent_id = tp.substr(36, 16);
	if (!is_hex(tp.substr(0, 2))
		|| tp.substr(0, 2) == "ff"
		|| !is_hex(tp.substr(53, 2))
		|| (tp.substr(0, 2) == "00" && tp.size() != 55)
		|| (tp.size() > 55 && tp[55] != '-')
		|| !is_hex(trace_id)
		|| !is_hex(parent_id)
		|| std::ranges::all_of(trace_id, [](char c) { return c == '0'; })
		|| std::ranges::all_of(parent_id, [](char c) { return c == '0'; })) {
		return {};
	}
	return {std::string{trace_id}, std::string{parent_id}};
}

} // namespace tracing_detail
Router::Middleware tracing_middleware(
	TracingOptions opts = {}) {
	return [opts = std::move(opts)](
			   conflux::http::RequestView const &req,
			   conflux::http::Router::Handler const &next) -> conflux::http::Response {
		TracingContext ctx;
		std::string_view flags = "01";
		// Parse incoming traceparent.
		auto incoming_tp = req.headers.header_value("traceparent");
		if (!incoming_tp.empty() && req.headers.header_count("traceparent") == 1) {
			auto [tid, pid] = tracing_detail::parse_traceparent(incoming_tp);
			ctx.trace_id = std::move(tid);
			ctx.parent_id = std::move(pid);
			if (!ctx.trace_id.empty()) {
				flags = incoming_tp.substr(53, 2);
			}
		}
		if (ctx.trace_id.empty()) {
			ctx.trace_id = tracing_detail::gen_hex(16);
		}
		ctx.span_id = tracing_detail::gen_hex(8);
		ctx.traceparent = std::format("00-{}-{}-{}", ctx.trace_id, ctx.span_id, flags);

		if (!opts.on_start && !opts.on_end) {
			auto headers = std::make_shared<HttpFields>(true);
			headers->reserve(req.headers.size() + 1);
			for (auto const &[name, value]: req.headers) {
				if (!ascii_iequals(name, "traceparent")) {
					headers->append(std::string{name}, std::string{value});
				}
			}
			headers->append("traceparent", ctx.traceparent);
			auto modified = req;
			modified.headers = HttpFieldsView{*headers};
			auto resp = next(modified);
			if (auto const &deferred = resp.deferred_response_ptr()) {
				deferred->keep_alive(headers);
			}
			if (opts.propagate_in_response) {
				resp.headers.erase_header("Traceparent");
				resp.headers.append("Traceparent", ctx.traceparent);
			}
			return resp;
		}
		auto modified = std::make_shared<OwnedRequest>(req.to_owned());
		modified->headers.erase_header("traceparent");
		modified->headers.append("traceparent", ctx.traceparent);
		if (opts.on_start) {
			opts.on_start(*modified, ctx);
		}

		auto resp = next(*modified);
		if (auto const &deferred = resp.deferred_response_ptr()) {
			deferred->keep_alive(modified);
		}
		if (resp.is_deferred() && opts.on_end) {
			return DeferredResponse::transform(
				std::move(resp),
				[opts, modified = std::move(modified), ctx = std::move(ctx)](Response ready) {
					if (opts.propagate_in_response) {
						ready.headers.erase_header("Traceparent");
						ready.headers.append("Traceparent", ctx.traceparent);
					}
					opts.on_end(*modified, ready, ctx);
					return ready;
				});
		}

		if (opts.propagate_in_response) {
			resp.headers.erase_header("Traceparent");
			resp.headers.append("Traceparent", ctx.traceparent);
		}
		if (opts.on_end) {
			opts.on_end(*modified, resp, ctx);
		}
		return resp;
	};
}

} // namespace conflux::http
