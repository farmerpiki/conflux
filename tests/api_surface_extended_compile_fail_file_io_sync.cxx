import conflux.extended;

int main() {
	conflux::file_io_sync::UniqueFd fd;
	return fd.valid() ? 1 : 0;
}
