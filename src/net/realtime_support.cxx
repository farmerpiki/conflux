module;
#include <cerrno>
#include <poll.h>
#include <sys/socket.h>
#if CONFLUX_HAS_TLS
	#include <openssl/err.h>
	#include <openssl/ssl.h>
#endif

export module conflux.net.http.realtime:support;

import std;
import conflux.utils;

#if CONFLUX_BUILD_FUZZ
import conflux.crypto;
#endif

#if CONFLUX_BUILD_FUZZ
export namespace conflux::http::realtime_support {

#else
namespace conflux::http::realtime_support {
#endif

#if CONFLUX_BUILD_FUZZ
std::string ws_accept_key(
	std::string_view client_key) {
	static constexpr std::string_view kMagic = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
	std::string input{client_key};
	input += kMagic;
	auto digest = conflux::crypto::sha1(conflux::crypto::to_unsigned_span(input));
	return conflux::crypto::base64_encode(std::span{digest.data(), digest.size()});
}
#endif

std::string ws_build_frame(
	std::uint8_t opcode,
	std::span<std::byte const> payload) {
	std::array<std::uint8_t, 10> hdr{};
	std::size_t hdr_len = 0;
	hdr[hdr_len++] = 0x80U | opcode;
	std::size_t const len = payload.size();
	if (len < 126) {
		hdr[hdr_len++] = static_cast<std::uint8_t>(len);
	} else if (len <= 0xFFFF) {
		hdr[hdr_len++] = 126;
		hdr[hdr_len++] = static_cast<std::uint8_t>(len >> 8);
		hdr[hdr_len++] = static_cast<std::uint8_t>(len & 0xFF);
	} else {
		hdr[hdr_len++] = 127;
		for (int s = 56; s >= 0; s -= 8) {
			hdr[hdr_len++] = static_cast<std::uint8_t>((len >> s) & 0xFF);
		}
	}
	std::string frame;
	frame.reserve(hdr_len + len);
	frame.append(reinterpret_cast<char const *>(hdr.data()), hdr_len);
	frame.append(reinterpret_cast<char const *>(payload.data()), len);
	return frame;
}

bool ws_send_frame(
	int fd,
	std::uint8_t opcode,
	std::span<std::byte const> payload) {
	auto frame = ws_build_frame(opcode, payload);
	std::size_t sent = 0;
	while (sent < frame.size()) {
		auto const flags = MSG_NOSIGNAL | (opcode == 8 ? MSG_DONTWAIT : 0);
		auto n = ::send(fd, frame.data() + sent, frame.size() - sent, flags);
		if (n < 0 && errno == EINTR) {
			continue;
		}
		if (n <= 0) {
			return false;
		}
		sent += static_cast<std::size_t>(n);
	}
	return true;
}

#if CONFLUX_HAS_TLS
[[nodiscard]] bool ws_tls_wait_fd(
	int fd,
	short events,
	std::atomic_flag const &closed) {
	pollfd pfd{.fd = fd, .events = events, .revents = 0};
	while (!closed.test()) {
		auto const ready = ::poll(&pfd, 1, 100);
		if (ready > 0) {
			return (pfd.revents & (events | POLLHUP | POLLERR)) != 0;
		}
		if (ready < 0 && errno != EINTR) {
			conflux::utils::eprintln(std::format("ws_tls_wait_fd: poll failed fd={} errno={}", fd, errno));
			return false;
		}
	}
	return false;
}
bool ws_tls_send_frame(
	SSL *ssl,
	int fd,
	std::mutex &tls_mutex,
	std::atomic_flag const &closed,
	std::uint8_t opcode,
	std::span<std::byte const> payload) {
	auto frame = ws_build_frame(opcode, payload);
	std::size_t sent = 0;
	while (sent < frame.size()) {
		auto const chunk =
			std::min<std::size_t>(frame.size() - sent, static_cast<std::size_t>(std::numeric_limits<int>::max()));
		int n{};
		int err{};
		{
			std::scoped_lock lock{tls_mutex};
			ERR_clear_error();
			errno = 0;
			n = SSL_write(ssl, frame.data() + sent, static_cast<int>(chunk));
			if (n <= 0) {
				err = SSL_get_error(ssl, n);
			}
		}
		if (n > 0) {
			sent += static_cast<std::size_t>(n);
			continue;
		}
		if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
			if (!ws_tls_wait_fd(fd, err == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT, closed)) {
				return false;
			}
			continue;
		}
		return false;
	}
	return true;
}
#endif

[[nodiscard]] bool is_valid_close_code(
	std::uint16_t code) {
	if (code < 1000U) {
		return false;
	}
	if (code <= 1003U) {
		return true;
	}
	if (code <= 1006U) {
		return false;
	}
	if (code <= 1014U) {
		return true;
	}
	if (code <= 4999U) {
		return code >= 3000U;
	}
	return false;
}

bool utf8_is_valid(
	std::string_view s) {
	std::size_t i = 0;
	while (i < s.size()) {
		auto const b = static_cast<std::uint8_t>(s[i]);
		std::size_t extra{};
		std::uint32_t min_cp{};
		std::uint32_t cp{};
		if (b < 0x80U) {
			++i;
			continue;
		}
		if ((b & 0xE0U) == 0xC0U) {
			extra = 1;
			min_cp = 0x80U;
			cp = b & 0x1FU;
		} else if ((b & 0xF0U) == 0xE0U) {
			extra = 2;
			min_cp = 0x800U;
			cp = b & 0x0FU;
		} else if ((b & 0xF8U) == 0xF0U) {
			extra = 3;
			min_cp = 0x10000U;
			cp = b & 0x07U;
		} else {
			return false;
		}
		if (i + extra >= s.size()) {
			return false;
		}
		for (std::size_t k = 1; k <= extra; ++k) {
			auto const c = static_cast<std::uint8_t>(s[i + k]);
			if ((c & 0xC0U) != 0x80U) {
				return false;
			}
			cp = (cp << 6U) | (c & 0x3FU);
		}
		if (cp < min_cp) {
			return false;
		}
		if (cp >= 0xD800U && cp <= 0xDFFFU) {
			return false;
		}
		if (cp > 0x10FFFFU) {
			return false;
		}
		i += extra + 1;
	}
	return true;
}

struct FrameHeader {
	std::uint8_t opcode{};
	bool fin{};
	bool masked{};
	std::uint64_t payload_len{};
	std::array<std::uint8_t, 4> mask{};
	std::size_t header_size{};
};

enum class FrameParseStatus : std::uint8_t {
	Ok,
	Incomplete,
	ProtocolError,
	ControlTooLarge,
};

FrameParseStatus parse_frame_header(
	std::span<std::byte const> buf,
	FrameHeader &out) {
	if (buf.size() < 2) {
		return FrameParseStatus::Incomplete;
	}
	auto const b0 = to_integer<std::uint8_t>(buf[0]);
	auto const b1 = to_integer<std::uint8_t>(buf[1]);
	out.fin = (b0 & 0x80U) != 0;
	out.opcode = b0 & 0x0FU;
	out.masked = (b1 & 0x80U) != 0;
	std::uint64_t plen = b1 & 0x7FU;
	bool const is_control = (out.opcode & 0x08U) != 0;

	if ((b0 & 0x70U) != 0) {
		return FrameParseStatus::ProtocolError;
	}
	if ((out.opcode >= 0x3U && out.opcode <= 0x7U) || out.opcode >= 0xBU) {
		return FrameParseStatus::ProtocolError;
	}
	if (is_control && (!out.fin || plen > 125)) {
		return FrameParseStatus::ControlTooLarge;
	}
	if (!out.masked) {
		return FrameParseStatus::ProtocolError;
	}

	std::size_t off = 2;
	if (plen == 126) {
		if (buf.size() < off + 2) {
			return FrameParseStatus::Incomplete;
		}
		plen = (static_cast<std::uint64_t>(to_integer<std::uint8_t>(buf[off])) << 8U)
			 | static_cast<std::uint64_t>(to_integer<std::uint8_t>(buf[off + 1]));
		if (plen < 126) {
			return FrameParseStatus::ProtocolError;
		}
		off += 2;
	} else if (plen == 127) {
		if (buf.size() < off + 8) {
			return FrameParseStatus::Incomplete;
		}
		if ((to_integer<std::uint8_t>(buf[off]) & 0x80U) != 0) {
			return FrameParseStatus::ProtocolError;
		}
		plen = 0;
		for (std::size_t i = 0; i < 8; ++i) {
			plen = (plen << 8U) | to_integer<std::uint8_t>(buf[off + i]);
		}
		if (plen <= 0xFFFF) {
			return FrameParseStatus::ProtocolError;
		}
		off += 8;
	}
	if (buf.size() < off + 4) {
		return FrameParseStatus::Incomplete;
	}
	out.mask = {
		to_integer<std::uint8_t>(buf[off]),
		to_integer<std::uint8_t>(buf[off + 1]),
		to_integer<std::uint8_t>(buf[off + 2]),
		to_integer<std::uint8_t>(buf[off + 3])};
	off += 4;
	out.payload_len = plen;
	out.header_size = off;
	return FrameParseStatus::Ok;
}

} // namespace conflux::http::realtime_support
