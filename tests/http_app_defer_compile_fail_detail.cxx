// Intentionally invalid: the direct defer module does not expose its response
// allocation helper.
import conflux.net.app.defer;
import std;

auto probe() -> decltype(conflux::http::detail::make_deferred_response(std::chrono::milliseconds{1})) {
	return {};
}
