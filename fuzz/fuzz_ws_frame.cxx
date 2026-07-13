// libFuzzer driver for ws_detail::parse_frame_header.
// Invariants:
//   Ok → header_size ≤ buf.size(); 0 ≤ header_size ≤ 14; payload_len fits uint64
//   Incomplete/ProtocolError/ControlTooLarge → must not crash, must not read past buf

import std;
import conflux.types;
import conflux.net.http.realtime;

using namespace std;
namespace ws_detail = conflux::http::realtime_support;
extern "C" int LLVMFuzzerTestOneInput(
	std::uint8_t const *data,
	std::size_t size) {
	ws_detail::FrameHeader hdr{};
	auto const st = ws_detail::parse_frame_header(as_bytes(span{data, size}), hdr);
	if (st == ws_detail::FrameParseStatus::Ok) {
		if (hdr.header_size > size) {
			__builtin_trap();
		}
		if (hdr.header_size > 14) {
			__builtin_trap();
		}
		if (hdr.header_size < 6) {
			__builtin_trap();
		}
	}
	return 0;
}
