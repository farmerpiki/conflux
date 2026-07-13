// Intentionally invalid: importing the HTTP facade does not expose App
// implementation helpers.
import conflux.http;

auto probe() -> decltype(conflux::http::detail::shared_new<int>(1)) {
	return {};
}
