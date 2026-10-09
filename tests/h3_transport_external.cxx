#include <arpa/inet.h>
#include <catch2/catch_test_macros.hpp>
#include <openssl/err.h>
#include <openssl/quic.h>
#include <openssl/ssl.h>
#include <poll.h>
#include <sys/socket.h>

import std;
import conflux.file_io_sync;
import conflux.openssl_raii;
import conflux.net.config;
import conflux.net.http.types;
import conflux.net.router;
import conflux.tests.external_support;
import conflux.work;

namespace {

using Header = std::pair<std::string_view, std::string>;
constexpr std::uint64_t kExcessiveLoad = 0x107;
constexpr auto kOperationTimeout = std::chrono::seconds{5};

struct BioAddrDeleter {
	void operator ()(
		BIO_ADDR *address) const noexcept {
		BIO_ADDR_free(address);
	}
};

int padded_client_hello(
	SSL *,
	unsigned int,
	unsigned int,
	unsigned char const **output,
	std::size_t *size,
	X509 *,
	std::size_t,
	int *,
	void *) {
	static constexpr std::array<unsigned char, 2048> padding{};
	*output = padding.data();
	*size = padding.size();
	return 1;
}

void append_integer(
	std::string &output,
	std::size_t value,
	unsigned int bits,
	unsigned char prefix) {
	auto const maximum = (std::size_t{1} << bits) - 1;
	output.push_back(static_cast<char>(prefix | std::min(value, maximum)));
	if (value < maximum) {
		return;
	}
	value -= maximum;
	while (value >= 128) {
		output.push_back(static_cast<char>((value & 0x7f) | 0x80));
		value >>= 7;
	}
	output.push_back(static_cast<char>(value));
}

void append_varint(
	std::string &output,
	std::uint64_t value) {
	REQUIRE(value < (std::uint64_t{1} << 62));
	auto const width = value < 64 ? 1u : value < 16384 ? 2u : value < (std::uint64_t{1} << 30) ? 4u : 8u;
	auto const prefix = width == 1 ? 0u : width == 2 ? 0x40u : width == 4 ? 0x80u : 0xc0u;
	for (auto index = width; index > 0; --index) {
		auto byte = static_cast<unsigned char>(value >> ((index - 1) * 8));
		if (index == width) {
			byte = static_cast<unsigned char>(byte | prefix);
		}
		output.push_back(static_cast<char>(byte));
	}
}

std::uint64_t read_varint(
	std::string_view input,
	std::size_t &offset) {
	REQUIRE(offset < input.size());
	auto const first = static_cast<unsigned char>(input[offset]);
	auto const width = std::size_t{1} << (first >> 6);
	REQUIRE(width <= input.size() - offset);
	auto value = std::uint64_t{first & 0x3fu};
	for (std::size_t index = 1; index < width; ++index) {
		value = (value << 8) | static_cast<unsigned char>(input[offset + index]);
	}
	offset += width;
	return value;
}

std::string field_section(
	std::span<Header const> fields) {
	std::string output(2, '\0');
	for (auto const &[name, value]: fields) {
		append_integer(output, name.size(), 3, 0x20);
		output += name;
		append_integer(output, value.size(), 7, 0);
		output += value;
	}
	return output;
}

void append_frame(
	std::string &output,
	std::uint64_t type,
	std::string_view payload) {
	append_varint(output, type);
	append_varint(output, payload.size());
	output += payload;
}

class InitialReorderRelay {
	conflux::file_io_sync::UniqueFd front_{::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)};
	conflux::file_io_sync::UniqueFd back_{::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)};
	sockaddr_in client_{};
	std::optional<std::string> first_initial_;
	std::uint16_t port_{};
	bool reordered_{};
	std::size_t retries_{};

	static bool packet_type(
		std::string_view packet,
		unsigned char type) noexcept {
		return packet.size() >= 5
			&& (static_cast<unsigned char>(packet.front()) & 0xf0u) == type
			&& packet[1] == '\0'
			&& packet[2] == '\0'
			&& packet[3] == '\0'
			&& packet[4] == '\1';
	}

	void send_to_server(
		std::string_view packet) const {
		auto const sent = ::send(back_.fd(), packet.data(), packet.size(), 0);
		CAPTURE(errno);
		REQUIRE(sent == static_cast<ssize_t>(packet.size()));
	}

public:
	explicit InitialReorderRelay(
		std::uint16_t server_port) {
		REQUIRE(front_.valid());
		REQUIRE(back_.valid());
		sockaddr_in address{.sin_family = AF_INET, .sin_port = 0, .sin_addr = {.s_addr = htonl(INADDR_LOOPBACK)}};
		REQUIRE(::bind(front_.fd(), reinterpret_cast<sockaddr const *>(&address), sizeof(address)) == 0);
		socklen_t length = sizeof(address);
		REQUIRE(::getsockname(front_.fd(), reinterpret_cast<sockaddr *>(&address), &length) == 0);
		port_ = ntohs(address.sin_port);
		address.sin_port = htons(server_port);
		REQUIRE(::connect(back_.fd(), reinterpret_cast<sockaddr const *>(&address), sizeof(address)) == 0);
	}

	[[nodiscard]] std::uint16_t port() const noexcept { return port_; }
	[[nodiscard]] bool reordered() const noexcept { return reordered_; }
	[[nodiscard]] std::size_t retries() const noexcept { return retries_; }
	[[nodiscard]] std::array<int, 2> descriptors() const noexcept { return {front_.fd(), back_.fd()}; }

	void forward_available() {
		std::array<char, 65536> buffer{};
		for (;;) {
			socklen_t length = sizeof(client_);
			auto const received = ::recvfrom(
				front_.fd(),
				buffer.data(),
				buffer.size(),
				0,
				reinterpret_cast<sockaddr *>(&client_),
				&length);
			if (received < 0) {
				if (errno == EINTR) {
					continue;
				}
				auto const drained = errno == EAGAIN || errno == EWOULDBLOCK;
				CAPTURE(errno);
				REQUIRE(drained);
				break;
			}
			std::string_view const packet{buffer.data(), static_cast<std::size_t>(received)};
			if (!reordered_ && packet_type(packet, 0xc0)) {
				if (!first_initial_) {
					first_initial_ = std::string{packet};
					continue;
				}
				send_to_server(packet);
				send_to_server(*first_initial_);
				first_initial_.reset();
				reordered_ = true;
			} else {
				send_to_server(packet);
			}
		}
		for (;;) {
			auto const received = ::recv(back_.fd(), buffer.data(), buffer.size(), 0);
			if (received < 0) {
				if (errno == EINTR) {
					continue;
				}
				auto const drained = errno == EAGAIN || errno == EWOULDBLOCK;
				CAPTURE(errno);
				REQUIRE(drained);
				break;
			}
			std::string_view const packet{buffer.data(), static_cast<std::size_t>(received)};
			if (packet_type(packet, 0xf0)) {
				++retries_;
			}
			auto const sent = ::sendto(
				front_.fd(),
				packet.data(),
				packet.size(),
				0,
				reinterpret_cast<sockaddr const *>(&client_),
				sizeof(client_));
			CAPTURE(errno);
			REQUIRE(sent == received);
		}
	}
};

struct H3Response {
	std::string body;
	bool reset{};
	std::uint64_t error_code{};
};

class NativeH3Client {
	conflux::file_io_sync::UniqueFd socket_{::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)};
	conflux::openssl_raii::UniqueSslCtx context_{SSL_CTX_new(OSSL_QUIC_client_method())};
	conflux::openssl_raii::UniqueSsl connection_;
	std::vector<conflux::openssl_raii::UniqueSsl> critical_streams_;
	InitialReorderRelay *relay_{};

	void advance(
		std::chrono::steady_clock::time_point deadline) {
		REQUIRE(std::chrono::steady_clock::now() < deadline);
		std::array<pollfd, 3> descriptors{{{.fd = socket_.fd(), .events = POLLIN, .revents = 0}}};
		auto count = nfds_t{1};
		if (relay_) {
			auto const relay_fds = relay_->descriptors();
			descriptors[1] = {.fd = relay_fds[0], .events = POLLIN, .revents = 0};
			descriptors[2] = {.fd = relay_fds[1], .events = POLLIN, .revents = 0};
			count = 3;
		}
		auto const polled = ::poll(descriptors.data(), count, 5);
		auto const valid = polled >= 0 || errno == EINTR;
		CAPTURE(errno);
		REQUIRE(valid);
		if (relay_) {
			relay_->forward_available();
		}
		REQUIRE(SSL_handle_events(connection_.get()) == 1);
	}

	void write(
		SSL *stream,
		std::string_view data) {
		auto const deadline = std::chrono::steady_clock::now() + kOperationTimeout;
		while (!data.empty()) {
			std::size_t written{};
			ERR_clear_error();
			auto const result = SSL_write_ex(stream, data.data(), data.size(), &written);
			auto const error = SSL_get_error(stream, result);
			if (result == 1) {
				REQUIRE(written > 0);
				data.remove_prefix(written);
				continue;
			}
			auto const pending = error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE;
			CAPTURE(error);
			REQUIRE(pending);
			advance(deadline);
		}
	}

public:
	explicit NativeH3Client(
		std::uint16_t port,
		InitialReorderRelay *relay = nullptr)
		: relay_(relay) {
		REQUIRE(socket_.valid());
		REQUIRE(context_);
		SSL_CTX_set_verify(context_.get(), SSL_VERIFY_NONE, nullptr);
		if (relay_) {
			REQUIRE(
				SSL_CTX_add_custom_ext(
					context_.get(),
					0xffa5,
					SSL_EXT_CLIENT_HELLO,
					padded_client_hello,
					nullptr,
					nullptr,
					nullptr,
					nullptr)
				== 1);
		}
		connection_.reset(SSL_new(context_.get()));
		REQUIRE(connection_);
		conflux::openssl_raii::UniqueBio datagram{BIO_new_dgram(socket_.fd(), BIO_NOCLOSE)};
		REQUIRE(datagram);
		SSL_set_bio(connection_.get(), datagram.get(), datagram.get());
		auto const transferred = datagram.release();
		REQUIRE(transferred != nullptr);
		std::unique_ptr<BIO_ADDR, BioAddrDeleter> const peer{BIO_ADDR_new()};
		REQUIRE(peer);
		auto const loopback = htonl(INADDR_LOOPBACK);
		REQUIRE(BIO_ADDR_rawmake(peer.get(), AF_INET, &loopback, sizeof(loopback), htons(port)) == 1);
		REQUIRE(SSL_set1_initial_peer_addr(connection_.get(), peer.get()) == 1);
		REQUIRE(SSL_set_blocking_mode(connection_.get(), 0) == 1);
		REQUIRE(SSL_set_default_stream_mode(connection_.get(), SSL_DEFAULT_STREAM_MODE_NONE) == 1);
		REQUIRE(SSL_set_incoming_stream_policy(connection_.get(), SSL_INCOMING_STREAM_POLICY_ACCEPT, 0) == 1);
		constexpr std::array<unsigned char, 3> protocols{2, 'h', '3'};
		REQUIRE(SSL_set_alpn_protos(connection_.get(), protocols.data(), protocols.size()) == 0);
		auto const deadline = std::chrono::steady_clock::now() + kOperationTimeout;
		for (;;) {
			ERR_clear_error();
			auto const result = SSL_connect(connection_.get());
			auto const error = SSL_get_error(connection_.get(), result);
			if (result == 1) {
				break;
			}
			auto const pending = error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE;
			CAPTURE(error);
			REQUIRE(pending);
			advance(deadline);
		}
		for (auto const type: {0u, 2u, 3u}) {
			conflux::openssl_raii::UniqueSsl stream{SSL_new_stream(connection_.get(), SSL_STREAM_FLAG_UNI)};
			REQUIRE(stream);
			std::string payload;
			append_varint(payload, type);
			if (type == 0) {
				append_frame(payload, 4, {});
			}
			write(stream.get(), payload);
			critical_streams_.push_back(std::move(stream));
		}
	}

	[[nodiscard]] H3Response post(
		std::string_view path,
		std::span<Header const> trailers = {}) {
		conflux::openssl_raii::UniqueSsl const stream{SSL_new_stream(connection_.get(), 0)};
		REQUIRE(stream);
		std::array<Header, 5> const headers{
			{{":method", "POST"},
			 {":scheme", "https"},
			 {":authority", "localhost"},
			 {":path", std::string{path}},
			 {"x-policy", "initial"}}
        };
		std::string request;
		append_frame(request, 1, field_section(headers));
		append_frame(request, 0, "abc");
		if (!trailers.empty()) {
			append_frame(request, 1, field_section(trailers));
		}
		write(stream.get(), request);
		REQUIRE(SSL_stream_conclude(stream.get(), 0) == 1);
		auto const deadline = std::chrono::steady_clock::now() + kOperationTimeout;
		std::string response;
		for (;;) {
			std::array<char, 4096> buffer{};
			std::size_t received{};
			ERR_clear_error();
			auto const result = SSL_read_ex(stream.get(), buffer.data(), buffer.size(), &received);
			auto const error = SSL_get_error(stream.get(), result);
			if (result == 1) {
				response.append(buffer.data(), received);
				continue;
			}
			if (SSL_get_stream_read_state(stream.get()) == SSL_STREAM_STATE_RESET_REMOTE) {
				std::uint64_t code{};
				REQUIRE(SSL_get_stream_read_error_code(stream.get(), &code) == 1);
				CHECK(response.empty());
				return {.reset = true, .error_code = code};
			}
			if (error == SSL_ERROR_ZERO_RETURN) {
				break;
			}
			auto const pending = error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE;
			CAPTURE(error);
			REQUIRE(pending);
			advance(deadline);
		}
		H3Response result;
		std::size_t offset{};
		while (offset < response.size()) {
			auto const type = read_varint(response, offset);
			auto const length = read_varint(response, offset);
			REQUIRE(length <= response.size() - offset);
			if (type == 0) {
				result.body.append(response, offset, static_cast<std::size_t>(length));
			}
			offset += static_cast<std::size_t>(length);
		}
		return result;
	}
};

}

TEST_CASE(
	"h3: fragmented ClientHello received out of order completes Retry and a public request") {
	conflux::http::Router router;
	router.post("/echo", [](conflux::http::RequestView const &request) {
		return conflux::http::Response::text(std::string{request.body});
	});
	conflux::tests::Http3ServerFixture const server{std::move(router)};
	InitialReorderRelay relay{server.port()};
	NativeH3Client client{relay.port(), &relay};
	auto const response = client.post("/echo");
	CHECK(relay.reordered());
	CHECK(relay.retries() >= 1);
	CHECK_FALSE(response.reset);
	CHECK(response.body == "abc");
}

TEST_CASE(
	"h3: native requests preserve empty query presence through buffered and streaming dispatch",
	"[h3][uri]") {
	conflux::http::Router router;
	router.post("/query/{id}", [](conflux::http::OwnedRequest const &req) {
		return conflux::http::Response::text(std::format("{}:{}:{}", req.query_present, req.query_string, req.body));
	});
	router.add_upload_context_with_timeout(
		"POST",
		"/stream/{id}",
		nullptr,
		[](conflux::http::RequestView req,
		   conflux::http::RequestContext const &ctx) -> conflux::work::Task<conflux::http::Response> {
			conflux::http::UploadBody upload{ctx.upload_body};
			std::string payload;
			while (true) {
				auto chunk = co_await upload.read();
				if (!chunk) {
					co_return conflux::http::upload_error_response(chunk.error());
				}
				if (!*chunk) {
					break;
				}
				payload += (*chunk)->text_view();
			}
			co_return conflux::http::Response::text(
				std::format("{}:{}:{}", req.to_owned().query_present, req.query_string, payload));
		});
	conflux::tests::Http3ServerFixture const origin{std::move(router)};
	NativeH3Client client{origin.port()};
	for (std::string_view const suffix: {"", "?", "?x=1"}) {
		for (std::string_view const path: {"/query/1", "/stream/1"}) {
			auto const response = client.post(std::format("{}{}", path, suffix));
			REQUIRE_FALSE(response.reset);
			CHECK(
				response.body == std::format("{}:{}:abc", !suffix.empty(), suffix.empty() ? suffix : suffix.substr(1)));
		}
	}
}

TEST_CASE(
	"h3: trailers obey cumulative count and bytes and individual field limits") {
	enum class Limit {
		count,
		line,
		aggregate,
	};
	for (auto const limit: {Limit::count, Limit::line, Limit::aggregate}) {
		CAPTURE(limit);
		conflux::http::Config config{};
		std::vector<Header> accepted;
		std::vector<Header> rejected;
		switch (limit) {
		case Limit::count:
			config.parser_limits.max_headers = 7;
			accepted = {
				{ "x-policy", "trailing"},
				{"x-trailer",     "tail"}
            };
			rejected = accepted;
			rejected.emplace_back("x-extra", "extra");
			break;
		case Limit::line:
			config.parser_limits.max_header_line_size = 32;
			accepted = {
				{"x-trailer", std::string(21, 'a')}
            };
			rejected = {
				{"x-trailer", std::string(22, 'b')}
            };
			break;
		case Limit::aggregate:
			config.parser_limits.max_header_block_size = 128;
			accepted = {
				{"x-trailer", std::string(48, 'a')}
            };
			rejected = {
				{"x-trailer", std::string(49, 'b')}
            };
			break;
		}
		auto const calls = std::make_shared<std::atomic_size_t>(0);
		conflux::http::Router router;
		router.post("/trailers", [calls](conflux::http::RequestView const &request) {
			calls->fetch_add(1, std::memory_order_relaxed);
			return conflux::http::Response::text(
				std::format(
					"{}|{}|{}|{}",
					request.headers["x-policy"],
					request.headers.count("x-policy"),
					request.headers.count("x-trailer"),
					request.body));
		});
		conflux::tests::Http3ServerFixture const server{config, std::move(router)};
		NativeH3Client client{server.port()};
		auto const good = client.post("/trailers", accepted);
		REQUIRE_FALSE(good.reset);
		CHECK(good.body == "initial|1|0|abc");
		CHECK(calls->load(std::memory_order_relaxed) == 1);
		auto const bad = client.post("/trailers", rejected);
		REQUIRE(bad.reset);
		CHECK(bad.error_code == kExcessiveLoad);
		CHECK(calls->load(std::memory_order_relaxed) == 1);
		auto const next = client.post("/trailers");
		REQUIRE_FALSE(next.reset);
		CHECK(next.body == "initial|1|0|abc");
		CHECK(calls->load(std::memory_order_relaxed) == 2);
	}
}
