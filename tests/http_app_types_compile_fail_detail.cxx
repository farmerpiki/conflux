// Intentionally invalid: the direct App types module does not expose response
// builder implementation machinery.
import conflux.net.app.types;

auto probe() -> conflux::http::detail::ResponseBuilderOps {
	return {};
}
