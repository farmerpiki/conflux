import conflux.complete;

int main() {
	conflux::net::detail::ActiveTaskCancelRelay relay;
	return relay.is_cancelled() ? 1 : 0;
}
