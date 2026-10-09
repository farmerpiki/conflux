export module conflux.http:problem;

import std;
import conflux.net.http.types;
import conflux.net.http.response;
import conflux.net.app.types;
import conflux.utils;

export namespace conflux::http::problem {

[[nodiscard]] Problem make(
	int status,
	std::string_view status_text,
	std::string_view code,
	std::string_view detail) {
	return Problem{status, status_text, code, detail};
}

[[nodiscard]] Problem bad_request(
	std::string_view detail = {}) {
	return make(kHttpBadRequest, "Bad Request", {}, detail);
}

[[nodiscard]] Problem bad_request(
	std::string_view code,
	std::string_view detail) {
	return make(kHttpBadRequest, "Bad Request", code, detail);
}

[[nodiscard]] Problem not_found(
	std::string_view detail = {}) {
	return make(kHttpNotFound, "Not Found", {}, detail);
}

[[nodiscard]] Problem not_found(
	std::string_view code,
	std::string_view detail) {
	return make(kHttpNotFound, "Not Found", code, detail);
}

[[nodiscard]] Problem unauthorized(
	std::string_view www_authenticate,
	std::string_view code,
	std::string_view detail) {
	if (!is_valid_header_value(www_authenticate) || conflux::utils::trim(www_authenticate).empty()) {
		throw std::invalid_argument{"WWW-Authenticate challenge must be a nonempty valid field value"};
	}
	return make(kHttpUnauthorized, "Unauthorized", code, detail).header("WWW-Authenticate", www_authenticate);
}

[[nodiscard]] Problem forbidden(
	std::string_view code,
	std::string_view detail) {
	return make(kHttpForbidden, "Forbidden", code, detail);
}

[[nodiscard]] Problem unprocessable_entity(
	std::string_view code,
	std::string_view detail) {
	return make(kHttpUnprocessableEntity, "Unprocessable Entity", code, detail);
}

[[nodiscard]] Problem content_too_large(
	std::string_view code = "content_too_large",
	std::string_view detail = "request body is larger than the configured limit") {
	return make(kHttpRequestEntityTooLarge, "Content Too Large", code, detail);
}

[[nodiscard]] Problem uri_too_long(
	std::string_view code = "uri_too_long",
	std::string_view detail = "request target is too long") {
	return make(kHttpUriTooLong, "URI Too Long", code, detail);
}

[[nodiscard]] Problem header_fields_too_large(
	std::string_view code = "header_fields_too_large",
	std::string_view detail = "request headers are too large") {
	return make(kHttpRequestHeaderFieldsTooLarge, "Request Header Fields Too Large", code, detail);
}

[[nodiscard]] Problem gateway_timeout(
	std::string_view code = "gateway_timeout",
	std::string_view detail = "request timed out") {
	return make(kHttpGatewayTimeout, "Gateway Timeout", code, detail);
}

[[nodiscard]] Problem internal_error(
	std::string_view code,
	std::string_view detail) {
	return make(kHttpInternalServerError, "Internal Server Error", code, detail);
}

} // namespace conflux::http::problem
