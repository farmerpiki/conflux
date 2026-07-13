import conflux.complete;

int main() {
	conflux::socket_io::TcpStream stream;
	return stream.valid() ? 1 : 0;
}
