module conflux.json;

import std;
import std.compat;
import conflux.types;

namespace conflux::json {

std::expected<void, JsonError> JsonStringToken::append_decoded_to(
	std::string &out) const {
	if (unquoted_) {
		out.append(raw_lexeme_.data(), raw_lexeme_.size());
		return {};
	}
	if (raw_lexeme_.size() < 2) {
		return {};
	}
	std::string_view body = raw_lexeme_.substr(1, raw_lexeme_.size() - 2);
	if (!has_escapes_) {
		out.append(body.data(), body.size());
		return {};
	}
	auto res = detail::decode_str_body(
		body,
		[&](std::string_view chunk) { out.append(chunk.data(), chunk.size()); },
		max_string_size_);
	if (!res) {
		return std::unexpected(std::move(res).error());
	}
	return {};
}

std::expected<std::string_view, JsonError> JsonStringToken::decode_into(
	std::span<char> buf) const {
	auto output_error = [] {
		return JsonError{
			.stage = JsonStage::decode,
			.code = JsonIssueCode::output_too_large,
			.message = "destination buffer is too small for decoded string"};
	};
	std::string_view body = raw_lexeme_;
	if (!unquoted_) {
		body = raw_lexeme_.size() >= 2 ? raw_lexeme_.substr(1, raw_lexeme_.size() - 2) : std::string_view{};
	}
	if (!has_escapes_) {
		if (body.size() > buf.size()) {
			return std::unexpected(output_error());
		}
		std::ranges::copy(body, buf.data());
		return std::string_view{buf.data(), body.size()};
	}
	std::size_t written = 0;
	bool overflow = false;
	auto res = detail::decode_str_body(
		body,
		[&](std::string_view chunk) {
			if (overflow || chunk.size() > buf.size() - written) {
				overflow = true;
				return;
			}
			std::ranges::copy(chunk, buf.data() + written);
			written += chunk.size();
		},
		max_string_size_);
	if (!res) {
		return std::unexpected(std::move(res).error());
	}
	if (overflow) {
		return std::unexpected(output_error());
	}
	return std::string_view{buf.data(), written};
}

} // namespace conflux::json
