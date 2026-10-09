import conflux.net.cookie_signing;

auto probe() {
	return ::verify_cookie("session", "value.signature", "secret");
}
