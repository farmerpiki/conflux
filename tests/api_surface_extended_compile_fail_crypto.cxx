import conflux.extended;

int main() {
	auto encoded = conflux::crypto::base64_encode({});
	return encoded.empty() ? 0 : 1;
}
