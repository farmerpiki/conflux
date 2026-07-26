import conflux;
import std;

int main() {
	namespace http = conflux::http;

	auto app = http::app();
	app.get("/", [] { return http::text("connect to /ws\n"); });
	app.ws("/ws", [](http::RequestView const &, http::WsConn &ws) {
		// The upgraded connection runs on a WebSocket worker; recv() blocks
		// that connection's worker, never an HTTP ring thread.
		while (auto frame = ws.recv()) {
			if (frame->opcode == http::WsConn::Opcode::Text) {
				if (!ws.send_text(frame->payload)) {
					break;
				}
			}
		}
	});

	return http::exit_code(std::move(app).run({.port = 9096}));
}
