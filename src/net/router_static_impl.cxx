module;

module conflux.net.router_static;

import std;
import conflux.types;
import conflux.net.http.server_types;
import conflux.net.http.response;
import conflux.net.http.static_files;
import conflux.net.http.static_core;
import conflux.net.http.static_async;
import conflux.net.config;
import conflux.file_io_sync;
import conflux.utils;

namespace conflux::http {

[[nodiscard]] StaticRouteRegistration make_static_route_registration(
	std::string_view url_prefix,
	std::string root_dir,
	conflux::http::StaticOptions const &sopts,
	StaticFileCacheConfig const &static_file_cache,
	std::shared_ptr<conflux::http::detail::StaticCacheStore> static_cache) {
	while (root_dir.size() > 1 && root_dir.back() == '/') {
		root_dir.pop_back();
	}

	std::string pattern;
	pattern.reserve(url_prefix.size() + sizeof("/{*file}") - 1);
	pattern.append(url_prefix.data(), url_prefix.size());
	if (!pattern.ends_with('/')) {
		pattern += '/';
	}
	pattern += "{*file}";
	auto effective_sopts = sopts;
	if (!effective_sopts.file_cache.enabled) {
		effective_sopts.file_cache = static_file_cache;
	}
	auto root_dir_file = conflux::file_io_sync::blocking_open_directory(root_dir);
	if (!root_dir_file) {
		conflux::utils::eprintln(
			std::format("static root open failed: {}: {}", root_dir, root_dir_file.error().what()));
	}
	auto root_dir_fd = std::make_shared<conflux::file_io_sync::UniqueFd>(
		root_dir_file ? std::move(*root_dir_file) : conflux::file_io_sync::UniqueFd{});
	auto rd = std::move(root_dir);

	StaticRouteRegistration routes{
		.pattern = std::move(pattern),
		.get = [rd, root_dir_fd, sopts = effective_sopts, static_cache](conflux::http::RequestView const &req)
			-> Response { return handle_static_get_request(rd, root_dir_fd, sopts, req, static_cache); },
	};

	if (effective_sopts.allow_put) {
		routes.put = StaticRouteHandler{
			[rd, root_dir_fd, sopts = effective_sopts, static_cache](conflux::http::RequestView const &req)
				-> Response { return handle_static_put(rd, root_dir_fd, sopts, req, static_cache); }};
	}

	if (effective_sopts.allow_delete) {
		routes.del = StaticRouteHandler{
			[rd, root_dir_fd, sopts = effective_sopts, static_cache](conflux::http::RequestView const &req)
				-> Response { return handle_static_delete(rd, root_dir_fd, sopts, req, static_cache); }};
	}

	return routes;
}

} // namespace conflux::http
