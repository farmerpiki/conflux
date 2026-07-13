import conflux.complete;

int main() {
	auto error = conflux::http::ContentLengthParseError::malformed;
	return error == conflux::http::ContentLengthParseError::malformed ? 0 : 1;
}
