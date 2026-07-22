module;
#include <libdeflate.h>

export module conflux.net.compress.backend.libdeflate;
import std;
import conflux.types;
export namespace conflux::compress_backends {

std::string libdeflate_gzip_compress(
	std::string_view input) {
	struct CompressorDeleter {
		void operator ()(
			libdeflate_compressor *compressor) const noexcept {
			libdeflate_free_compressor(compressor);
		}
	};
	using UniqueCompressor = std::unique_ptr<libdeflate_compressor, CompressorDeleter>;
	thread_local UniqueCompressor compressor{libdeflate_alloc_compressor(6)};
	if (compressor == nullptr) {
		return {};
	}

	auto const bound = libdeflate_gzip_compress_bound(compressor.get(), input.size());
	std::string out(bound, '\0');
	auto const produced =
		libdeflate_gzip_compress(compressor.get(), input.data(), input.size(), out.data(), out.size());
	if (produced == 0) {
		return {};
	}
	out.resize(produced);
	return out;
}

} // namespace conflux::compress_backends
