// Intentionally invalid: importing the HTTP facade does not expose WebSocket
// handshake and frame-processing internals.
import conflux.http;

auto probe() -> decltype(conflux::http::detail::ws_accept_key("key")) {
	return {};
}
