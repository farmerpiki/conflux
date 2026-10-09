// HTTP/2 end-to-end tests.
// Starts a real HTTPS/H2 server (TLS + ALPN "h2"), then exercises it with a
// minimal synchronous nghttp2 client over a blocking TLS socket.
// No external tools required — nghttp2 lib is used directly.
//
// Plain-TU intentionally (not a module unit).  See TRICKS.md #4.
#include <arpa/inet.h>
#include <catch2/catch_test_macros.hpp>
#include <conflux/detail/discard.hxx>
#include <netinet/in.h>
#include <nghttp2/nghttp2.h>
#include <openssl/ssl.h>
#include <sys/socket.h>
#include <unistd.h>

import std;
import conflux.types;
import conflux.net.app;
import conflux.net.config;
import conflux.net.http.types;
import conflux.net.http.realtime;
import conflux.net.http_server;
import conflux.net.router;
import conflux.net.tls;
import conflux.work;
import conflux.tests.external_support;

using conflux::work::WorkPool;
namespace {

// ---------------------------------------------------------------------------
// H2Response + H2Client
// ---------------------------------------------------------------------------

struct H2Response {
	int status = 0;
	std::string body;
	bool closed = false;
	std::uint32_t error_code = 0;
	bool connection_error = false;
	std::vector<std::pair<std::string, std::string>> trailers;
	std::vector<std::pair<std::string, std::string>> headers;
};
// Minimal synchronous nghttp2 client over a blocking TLS socket.
// Call get()/post() for serial requests; for concurrent streams use
// submit_get()/pump_all().
struct H2Client {
	// Internal body state for nghttp2 data provider.
	struct ReqBody {
		std::string data;
		std::size_t off{0};
		std::size_t frame_size{0};
		bool hold_open{};
	};
	// --- public API ---

	H2Client(H2Client const &) = delete;
	H2Client &operator =(H2Client const &) = delete;
	explicit H2Client(
		std::uint16_t port)
		: ctx_(SSL_CTX_new(TLS_client_method()))
		, fd_(::socket(AF_INET, SOCK_STREAM, 0)) {
		SSL_CTX_set_verify(ctx_.get(), SSL_VERIFY_NONE, nullptr);
		// Advertise "h2" in ALPN.
		static constexpr unsigned char kAlpn[] = "\x02h2";
		SSL_CTX_set_alpn_protos(ctx_.get(), kAlpn, sizeof(kAlpn) - 1);

		timeval tv{.tv_sec = 5, .tv_usec = 0};
		::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

		sockaddr_in addr{};
		addr.sin_family = AF_INET;
		addr.sin_port = htons(port);
		::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
		if (::connect(fd_, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
			throw std::runtime_error{"H2Client: connect failed"};
		}

		ssl_.reset(SSL_new(ctx_.get()));
		auto bio = conflux::net_tls::socket_bio_no_sigpipe(fd_);
		if (!bio) {
			throw std::runtime_error{"H2Client: TLS socket BIO creation failed"};
		}
		SSL_set_bio(ssl_.get(), bio.get(), bio.get());
		auto const _ = bio.release();
		SSL_ctrl(
			ssl_.get(),
			SSL_CTRL_SET_TLSEXT_HOSTNAME,
			TLSEXT_NAMETYPE_host_name,
			const_cast<void *>(static_cast<void const *>("localhost")));
		if (SSL_connect(ssl_.get()) != 1) {
			throw std::runtime_error{"H2Client: TLS handshake failed"};
		}

		// Verify ALPN negotiated "h2".
		unsigned char const *proto = nullptr;
		unsigned int proto_len = 0;
		SSL_get0_alpn_selected(ssl_.get(), &proto, &proto_len);
		if (proto_len != 2 || proto[0] != 'h' || proto[1] != '2') {
			throw std::runtime_error{"H2Client: server did not negotiate h2"};
		}

		nghttp2_session_callbacks *cbs = nullptr;
		nghttp2_session_callbacks_new(&cbs);
		nghttp2_session_callbacks_set_send_callback(cbs, send_cb);
		nghttp2_session_callbacks_set_on_header_callback(cbs, on_header_cb);
		nghttp2_session_callbacks_set_on_data_chunk_recv_callback(cbs, on_data_chunk_cb);
		nghttp2_session_callbacks_set_on_stream_close_callback(cbs, on_stream_close_cb);
		nghttp2_session_callbacks_set_on_frame_recv_callback(cbs, on_frame_recv_cb);
		nghttp2_option *opts = nullptr;
		nghttp2_option_new(&opts);
		nghttp2_option_set_no_http_messaging(opts, 1);
		nghttp2_session_client_new2(&session_, cbs, this, opts);
		nghttp2_option_del(opts);
		nghttp2_session_callbacks_del(cbs);

		// Send client connection preface (magic bytes + empty SETTINGS).
		nghttp2_submit_settings(session_, NGHTTP2_FLAG_NONE, nullptr, 0);
		nghttp2_session_send(session_);
	}
	std::int32_t submit_partial_post(
		std::string_view path,
		std::string body) {
		auto state = std::make_unique<ReqBody>(ReqBody{.data = std::move(body), .hold_open = true});
		nghttp2_data_provider provider{};
		provider.source.ptr = state.get();
		provider.read_callback = read_cb;
		auto const sid = submit_request("POST", path, &provider);
		req_bodies_.emplace(sid, std::move(state));
		REQUIRE(nghttp2_session_send(session_) == 0);
		return sid;
	}
	void cancel_pending(
		std::int32_t sid) {
		REQUIRE(nghttp2_submit_rst_stream(session_, NGHTTP2_FLAG_NONE, sid, NGHTTP2_CANCEL) == 0);
		REQUIRE(nghttp2_session_send(session_) == 0);
		pump_until_closed(sid);
	}

	~H2Client() {
		if (session_ != nullptr) {
			nghttp2_session_del(session_);
		}
		if (ssl_) {
			SSL_shutdown(ssl_.get());
			ssl_.reset();
		}
		ctx_.reset();
		if (fd_ >= 0) {
			::close(fd_);
		}
	}
	// Submit a GET and block until response received.
	H2Response get(
		std::string_view path) {
		std::int32_t const sid = submit_request("GET", path, nullptr);
		pump_until_closed(sid);
		return responses_[sid];
	}
	H2Response get_with_headers(
		std::string_view path,
		std::vector<std::pair<std::string, std::string>> extra_headers) {
		std::int32_t const sid = submit_request("GET", path, nullptr, std::move(extra_headers));
		pump_until_closed(sid);
		return responses_[sid];
	}
	H2Response raw_request(
		std::vector<std::pair<std::string, std::string>> headers) {
		std::int32_t const sid = submit_raw_headers(std::move(headers));
		pump_until_closed(sid);
		return responses_[sid];
	}
	static ssize_t request_trailer_read_cb(
		nghttp2_session *session,
		std::int32_t stream_id,
		std::uint8_t *,
		std::size_t,
		std::uint32_t *flags,
		nghttp2_data_source *source,
		void *) {
		if (source->ptr != nullptr && !*static_cast<bool *>(source->ptr)) {
			return NGHTTP2_ERR_DEFERRED;
		}
		*flags = NGHTTP2_DATA_FLAG_EOF | NGHTTP2_DATA_FLAG_NO_END_STREAM;
		std::array<nghttp2_nv, 2> const trailers{
			{{reinterpret_cast<std::uint8_t *>(const_cast<char *>("x-policy")),
			  reinterpret_cast<std::uint8_t *>(const_cast<char *>("trailer")),
			  8,
			  7,
			  NGHTTP2_NV_FLAG_NONE},
			 {reinterpret_cast<std::uint8_t *>(const_cast<char *>("x-trailer")),
			  reinterpret_cast<std::uint8_t *>(const_cast<char *>("value")),
			  9,
			  5,
			  NGHTTP2_NV_FLAG_NONE}}
        };
		if (nghttp2_submit_trailer(session, stream_id, trailers.data(), trailers.size()) != 0) {
			return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
		}
		return 0;
	}
	H2Response post_with_trailers(
		std::string_view path) {
		nghttp2_data_provider provider{};
		provider.read_callback = request_trailer_read_cb;
		auto const sid = submit_request(
			"POST",
			path,
			&provider,
			{
				{"x-policy", "initial"}
        });
		pump_until_closed(sid);
		return responses_[sid];
	}
	std::array<H2Response, 2> interleaved_request_trailers() {
		bool complete{};
		nghttp2_data_provider provider{};
		provider.source.ptr = &complete;
		provider.read_callback = request_trailer_read_cb;
		std::string wire;
		auto collect = [&] {
			std::uint8_t const *data{};
			for (;;) {
				auto const size = nghttp2_session_mem_send(session_, &data);
				REQUIRE(size >= 0);
				if (size == 0) {
					break;
				}
				wire.append(reinterpret_cast<char const *>(data), static_cast<std::size_t>(size));
			}
		};
		auto const first = submit_request(
			"POST",
			"/trailers",
			&provider,
			{
				{"x-policy", "initial"}
        });
		collect();
		auto const second = submit_request("GET", "/ping", nullptr);
		collect();
		complete = true;
		REQUIRE(nghttp2_session_resume_data(session_, first) == 0);
		collect();
		REQUIRE(SSL_write(ssl_.get(), wire.data(), static_cast<int>(wire.size())) == static_cast<int>(wire.size()));
		std::array const streams{first, second};
		pump_all(streams);
		return {responses_[first], responses_[second]};
	}

	H2Response get_with_continuation(
		bool insert_priority,
		bool split_records) {
		auto const stream = submit_request("GET", "/ping", nullptr);
		std::string wire;
		std::size_t split{};
		bool changed{};
		for (;;) {
			std::uint8_t const *data{};
			auto const size = nghttp2_session_mem_send(session_, &data);
			REQUIRE(size >= 0);
			if (size == 0) {
				break;
			}
			auto const count = static_cast<std::size_t>(size);
			if (!changed && count > 10 && data[3] == NGHTTP2_HEADERS) {
				auto const first_size = (count - 9) / 2;
				std::string head{reinterpret_cast<char const *>(data), 9};
				auto set_length = [&](std::size_t length) {
					for (std::size_t i = 0; i < 3; ++i) {
						head[i] = static_cast<char>(length >> (16U - 8U * static_cast<unsigned>(i)));
					}
				};
				set_length(first_size);
				head[4] = static_cast<char>(data[4] & ~static_cast<unsigned>(NGHTTP2_FLAG_END_HEADERS));
				wire += head;
				wire.append(reinterpret_cast<char const *>(data + 9), first_size);
				split = wire.size();
				if (insert_priority) {
					std::string priority(13, '\0');
					priority[2] = 4;
					priority[3] = NGHTTP2_PRIORITY;
					priority.replace(5, 4, head.substr(5, 4));
					wire += priority;
				}
				head[3] = NGHTTP2_CONTINUATION;
				head[4] = NGHTTP2_FLAG_END_HEADERS;
				set_length(count - 9 - first_size);
				wire += head;
				wire.append(reinterpret_cast<char const *>(data + 9 + first_size), count - 9 - first_size);
				changed = true;
			} else {
				wire.append(reinterpret_cast<char const *>(data), count);
			}
		}
		REQUIRE(changed);
		if (split_records) {
			REQUIRE(SSL_write(ssl_.get(), wire.data(), static_cast<int>(split)) == static_cast<int>(split));
			std::this_thread::sleep_for(std::chrono::milliseconds{20});
			REQUIRE(
				SSL_write(ssl_.get(), wire.data() + split, static_cast<int>(wire.size() - split))
				== static_cast<int>(wire.size() - split));
		} else {
			REQUIRE(SSL_write(ssl_.get(), wire.data(), static_cast<int>(wire.size())) == static_cast<int>(wire.size()));
		}
		pump_until_closed(stream);
		return responses_[stream];
	}
	H2Response get_after_invalid_priority(
		std::string_view path,
		bool invalid_size) {
		auto const rejected = submit_request("GET", path, nullptr);
		auto const valid = submit_request("GET", path, nullptr);
		std::string wire;
		bool inserted{};
		for (;;) {
			std::uint8_t const *data{};
			auto const count = nghttp2_session_mem_send(session_, &data);
			if (count < 0) {
				throw std::runtime_error{"H2Client: encoding failed"};
			}
			if (count == 0) {
				break;
			}
			wire.append(reinterpret_cast<char const *>(data), static_cast<std::size_t>(count));
			if (!inserted) {
				std::array<char, 14> frame{};
				frame[2] = invalid_size ? 4 : 5;
				frame[3] = NGHTTP2_PRIORITY;
				for (std::size_t i = 0; i < 4; ++i) {
					frame[5 + i] = static_cast<char>(
						static_cast<std::uint32_t>(rejected) >> (24U - 8U * static_cast<unsigned>(i)));
					frame[9 + i] = frame[5 + i];
				}
				wire.append(frame.data(), invalid_size ? std::size_t{13} : std::size_t{14});
				inserted = true;
			}
		}
		if (SSL_write(ssl_.get(), wire.data(), static_cast<int>(wire.size())) != static_cast<int>(wire.size())) {
			throw std::runtime_error{"H2Client: combined frame write failed"};
		}
		pump_until_closed(valid);
		return responses_[valid];
	}

	// Submit a POST with body and block until response received.
	// ReqBody must outlive the pump — kept in req_bodies_ for stability.
	H2Response post(
		std::string_view path,
		std::string_view body_data) {
		return post_with_headers(path, body_data, {});
	}
	H2Response post_after_reset_data(
		std::string_view body) {
		auto source = std::make_unique<ReqBody>(ReqBody{.data = std::string(49152, 'x')});
		nghttp2_data_provider provider{};
		provider.read_callback = read_cb;
		provider.source.ptr = source.get();
		auto const stream = submit_request("POST", "/echo", &provider);
		req_bodies_.emplace(stream, std::move(source));
		std::string wire;
		bool inserted{};
		for (;;) {
			std::uint8_t const *data{};
			auto const size = nghttp2_session_mem_send(session_, &data);
			REQUIRE(size >= 0);
			if (size == 0) {
				break;
			}
			wire.append(reinterpret_cast<char const *>(data), static_cast<std::size_t>(size));
			if (!inserted && size >= 9 && data[3] == NGHTTP2_HEADERS) {
				std::array<char, 13> reset{};
				reset[2] = 4;
				reset[3] = NGHTTP2_RST_STREAM;
				for (unsigned i = 0; i < 4; ++i) {
					reset[5 + i] = static_cast<char>(static_cast<std::uint32_t>(stream) >> (24U - 8U * i));
				}
				reset[12] = NGHTTP2_CANCEL;
				wire.append(reset.data(), reset.size());
				inserted = true;
			}
		}
		REQUIRE(inserted);
		REQUIRE(nghttp2_session_get_remote_window_size(session_) < 32768);
		REQUIRE(SSL_write(ssl_.get(), wire.data(), static_cast<int>(wire.size())) == static_cast<int>(wire.size()));
		REQUIRE(nghttp2_submit_rst_stream(session_, NGHTTP2_FLAG_NONE, stream, NGHTTP2_CANCEL) == 0);
		return post("/echo", body);
	}

	H2Response post_with_frame_size(
		std::string_view path,
		std::string_view body_data,
		std::size_t frame_size) {
		return post_with_headers_and_frame_size(path, body_data, {}, frame_size);
	}
	H2Response post_with_headers_and_frame_size(
		std::string_view path,
		std::string_view body_data,
		std::vector<std::pair<std::string, std::string>> extra_headers,
		std::size_t frame_size) {
		auto rb =
			std::make_unique<ReqBody>(ReqBody{.data = std::string{body_data}, .off = 0, .frame_size = frame_size});
		ReqBody *rb_ptr = rb.get();
		nghttp2_data_provider prd{};
		prd.read_callback = read_cb;
		prd.source.ptr = rb_ptr;

		std::int32_t const sid = submit_request("POST", path, &prd, std::move(extra_headers));
		req_bodies_.emplace(sid, std::move(rb));
		pump_until_closed(sid);
		return responses_[sid];
	}
	H2Response post_with_content_length(
		std::string_view path,
		std::string_view body_data,
		std::size_t content_length) {
		return post_with_headers(
			path,
			body_data,
			{
				{"content-length", std::to_string(content_length)}
        });
	}
	H2Response post_with_headers(
		std::string_view path,
		std::string_view body_data,
		std::vector<std::pair<std::string, std::string>> extra_headers) {
		auto rb = std::make_unique<ReqBody>(ReqBody{.data = std::string{body_data}, .off = 0});
		ReqBody *rb_ptr = rb.get();
		nghttp2_data_provider prd{};
		prd.read_callback = read_cb;
		prd.source.ptr = rb_ptr;

		std::int32_t const sid = submit_request("POST", path, &prd, std::move(extra_headers));
		req_bodies_.emplace(sid, std::move(rb)); // pointer still valid after move
		pump_until_closed(sid);
		return responses_[sid];
	}
	// Submit a GET without pumping (for concurrent-stream tests).
	std::int32_t submit_get(
		std::string_view path) {
		return submit_request("GET", path, nullptr);
	}
	std::int32_t submit_stalled_post(
		std::string_view path) {
		nghttp2_data_provider provider{};
		provider.read_callback = [](nghttp2_session *,
									std::int32_t,
									std::uint8_t *,
									std::size_t,
									std::uint32_t *,
									nghttp2_data_source *,
									void *) -> ssize_t { return NGHTTP2_ERR_DEFERRED; };
		auto const sid = submit_request("POST", path, &provider);
		REQUIRE(nghttp2_session_send(session_) == 0);
		return sid;
	}
	void ping_and_pump() {
		REQUIRE(nghttp2_submit_ping(session_, NGHTTP2_FLAG_NONE, nullptr) == 0);
		pump_once();
	}
	void split_data_records() noexcept { split_data_records_ = true; }
	void pump_headers(
		std::span<std::int32_t const> sids) {
		auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
		auto ready = [&] { return std::ranges::all_of(sids, [&](auto sid) { return responses_[sid].status != 0; }); };
		while (!ready() && std::chrono::steady_clock::now() < deadline) {
			pump_once();
		}
		REQUIRE(ready());
	}
	// Pump until all listed streams are closed (or timeout).
	void pump_all(
		std::span<std::int32_t const> sids) {
		auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
		auto all_done = [&] { return std::ranges::all_of(sids, [&](std::int32_t s) { return responses_[s].closed; }); };
		while (!all_done() && std::chrono::steady_clock::now() < deadline) {
			pump_once();
		}
		REQUIRE(all_done());
	}
	std::map<std::int32_t, H2Response> responses_;

private:
	conflux::net_tls::UniqueSslCtx ctx_;
	conflux::net_tls::UniqueSsl ssl_;
	int fd_ = -1;
	nghttp2_session *session_ = nullptr;
	std::map<std::int32_t, std::unique_ptr<ReqBody>> req_bodies_;
	bool goaway_received_ = false;
	std::uint32_t goaway_error_code_ = 0;
	bool split_data_records_ = false;
	std::int32_t submit_request(
		std::string_view method,
		std::string_view path,
		nghttp2_data_provider const *prd,
		std::vector<std::pair<std::string, std::string>> extra_headers = {}) {
		std::string ms{method};
		std::string ps{path};
		std::vector<std::pair<std::string, std::string>> nv_store;
		nv_store.emplace_back(":method", ms);
		nv_store.emplace_back(":path", ps);
		nv_store.emplace_back(":scheme", "https");
		nv_store.emplace_back(":authority", "localhost");
		for (auto &h: extra_headers) {
			nv_store.push_back(std::move(h));
		}

		std::vector<nghttp2_nv> nva;
		nva.reserve(nv_store.size());
		for (auto &[n, v]: nv_store) {
			nva.push_back(
				{reinterpret_cast<std::uint8_t *>(n.data()),
				 reinterpret_cast<std::uint8_t *>(v.data()),
				 n.size(),
				 v.size(),
				 NGHTTP2_NV_FLAG_NONE});
		}

		std::int32_t const sid = nghttp2_submit_request(session_, nullptr, nva.data(), nva.size(), prd, nullptr);
		if (sid < 0) {
			throw std::runtime_error{"nghttp2_submit_request failed"};
		}
		return sid;
	}
	std::int32_t submit_raw_request(
		std::vector<std::pair<std::string, std::string>> headers,
		nghttp2_data_provider const *prd) {
		std::vector<nghttp2_nv> nva;
		nva.reserve(headers.size());
		for (auto &[n, v]: headers) {
			nva.push_back(
				{reinterpret_cast<std::uint8_t *>(n.data()),
				 reinterpret_cast<std::uint8_t *>(v.data()),
				 n.size(),
				 v.size(),
				 NGHTTP2_NV_FLAG_NONE});
		}
		std::int32_t const sid = nghttp2_submit_request(session_, nullptr, nva.data(), nva.size(), prd, nullptr);
		if (sid < 0) {
			throw std::runtime_error{"nghttp2_submit_request failed"};
		}
		return sid;
	}
	std::int32_t submit_raw_headers(
		std::vector<std::pair<std::string, std::string>> headers) {
		std::vector<nghttp2_nv> nva;
		nva.reserve(headers.size());
		for (auto &[n, v]: headers) {
			nva.push_back(
				{reinterpret_cast<std::uint8_t *>(n.data()),
				 reinterpret_cast<std::uint8_t *>(v.data()),
				 n.size(),
				 v.size(),
				 NGHTTP2_NV_FLAG_NONE});
		}
		std::int32_t const sid =
			nghttp2_submit_headers(session_, NGHTTP2_FLAG_END_STREAM, -1, nullptr, nva.data(), nva.size(), nullptr);
		if (sid < 0) {
			throw std::runtime_error{"nghttp2_submit_headers failed"};
		}
		return sid;
	}
	void pump_once() {
		nghttp2_session_send(session_);

		std::array<char, 16384> buf{};
		int const n = SSL_read(ssl_.get(), buf.data(), static_cast<int>(buf.size()));
		if (n > 0) {
			nghttp2_session_mem_recv(
				session_,
				reinterpret_cast<std::uint8_t const *>(buf.data()),
				static_cast<std::size_t>(n));
		}
		// n <= 0: timeout or close — caller checks stream state
	}
	void pump_until_closed(
		std::int32_t sid) {
		auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
		while (!responses_[sid].closed && !goaway_received_ && std::chrono::steady_clock::now() < deadline) {
			pump_once();
		}
		if (goaway_received_ && !responses_[sid].closed) {
			responses_[sid].closed = true;
			responses_[sid].connection_error = true;
			responses_[sid].error_code = goaway_error_code_;
		}
		REQUIRE(responses_[sid].closed);
	}
	// --- nghttp2 static callbacks ---

	static ssize_t send_cb(
		nghttp2_session * /*unused*/,
		std::uint8_t const *data,
		std::size_t length,
		int /*unused*/,
		void *ud) {
		auto *c = static_cast<H2Client *>(ud);
		if (c->split_data_records_ && length > 9 && data[3] == NGHTTP2_DATA) {
			if (SSL_write(c->ssl_.get(), data, 9) != 9) {
				return NGHTTP2_ERR_CALLBACK_FAILURE;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds{20});
			auto const rest = static_cast<int>(length - 9);
			return SSL_write(c->ssl_.get(), data + 9, rest) == rest ?
					   static_cast<ssize_t>(length) :
					   static_cast<ssize_t>(NGHTTP2_ERR_CALLBACK_FAILURE);
		}
		int const n = SSL_write(c->ssl_.get(), data, static_cast<int>(length));
		return n > 0 ? static_cast<ssize_t>(n) : static_cast<ssize_t>(NGHTTP2_ERR_CALLBACK_FAILURE);
	}
	static int on_header_cb(
		nghttp2_session * /*unused*/,
		nghttp2_frame const *frame,
		std::uint8_t const *name,
		std::size_t namelen,
		std::uint8_t const *value,
		std::size_t valuelen,
		std::uint8_t /*unused*/,
		void *ud) {
		auto *c = static_cast<H2Client *>(ud);
		std::string_view const n{reinterpret_cast<char const *>(name), namelen};
		std::string_view const v{reinterpret_cast<char const *>(value), valuelen};
		if (frame->headers.cat == NGHTTP2_HCAT_HEADERS) {
			// Trailer HEADERS frame (follows DATA frames) — capture all fields.
			c->responses_[frame->hd.stream_id].trailers.emplace_back(std::string{n}, std::string{v});
		} else if (n == ":status") {
			int st = 0;
			std::from_chars(v.data(), v.data() + v.size(), st);
			c->responses_[frame->hd.stream_id].status = st;
		} else {
			c->responses_[frame->hd.stream_id].headers.emplace_back(std::string{n}, std::string{v});
		}
		return 0;
	}
	static int on_data_chunk_cb(
		nghttp2_session * /*unused*/,
		std::uint8_t /*unused*/,
		std::int32_t stream_id,
		std::uint8_t const *data,
		std::size_t len,
		void *ud) {
		auto *c = static_cast<H2Client *>(ud);
		c->responses_[stream_id].body.append(reinterpret_cast<char const *>(data), len);
		return 0;
	}
	static int on_stream_close_cb(
		nghttp2_session * /*unused*/,
		std::int32_t stream_id,
		std::uint32_t error_code,
		void *ud) {
		auto *c = static_cast<H2Client *>(ud);
		c->responses_[stream_id].closed = true;
		c->responses_[stream_id].error_code = error_code;
		return 0;
	}
	static int on_frame_recv_cb(
		nghttp2_session * /*unused*/,
		nghttp2_frame const *frame,
		void *ud) {
		auto *c = static_cast<H2Client *>(ud);
		if (frame->hd.type == NGHTTP2_GOAWAY) {
			c->goaway_received_ = true;
			c->goaway_error_code_ = frame->goaway.error_code;
		}
		return 0;
	}
	static ssize_t read_cb(
		nghttp2_session * /*unused*/,
		std::int32_t /*unused*/,
		std::uint8_t *buf,
		std::size_t length,
		std::uint32_t *data_flags,
		nghttp2_data_source *source,
		void * /*unused*/) {
		auto &rb = *static_cast<ReqBody *>(source->ptr);
		if (rb.hold_open && rb.off == rb.data.size()) {
			return NGHTTP2_ERR_DEFERRED;
		}
		auto remaining = rb.data.size() - rb.off;
		auto to_copy = (remaining < length ? remaining : length);
		if (rb.frame_size != 0 && to_copy > rb.frame_size) {
			to_copy = rb.frame_size;
		}
		std::memcpy(
			buf,
			rb.data.data() + rb.off, // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
			to_copy);
		rb.off += to_copy;
		if (!rb.hold_open && rb.off >= rb.data.size()) {
			*data_flags |= NGHTTP2_DATA_FLAG_EOF;
		}
		return static_cast<ssize_t>(to_copy);
	}
};
conflux::http::Router make_router() {
	conflux::http::Router r = conflux::tests::make_external_test_router();
	return r;
}

} // namespace
// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

TEST_CASE(
	"h2: ALPN negotiates h2 (connection setup succeeds)") {
	conflux::tests::HttpsServerFixture const fx{make_router()};
	// H2Client constructor throws if ALPN does not yield "h2".
	REQUIRE_NOTHROW(H2Client{fx.port()});
}
TEST_CASE(
	"h2: GET /ping returns 200 with JSON body") {
	conflux::tests::HttpsServerFixture const fx{make_router()};
	H2Client client{fx.port()};
	auto resp = client.get("/ping");
	REQUIRE(resp.status == 200);
	REQUIRE(resp.body == R"({"ok":true})");
}
TEST_CASE(
	"h2: GET with path param echoes name") {
	conflux::tests::HttpsServerFixture const fx{make_router()};
	H2Client client{fx.port()};
	auto resp = client.get("/hello/conflux");
	REQUIRE(resp.status == 200);
	REQUIRE(resp.body == "hello conflux");
}
TEST_CASE(
	"h2: POST body is echoed") {
	conflux::tests::HttpsServerFixture const fx{make_router()};
	H2Client client{fx.port()};
	auto resp = client.post("/echo", "hello h2 world");
	REQUIRE(resp.status == 200);
	REQUIRE(resp.body == "hello h2 world");
}

TEST_CASE(
	"h2: fragmented DATA payload is not reinterpreted as a frame header") {
	conflux::tests::HttpsServerFixture const fx{make_router()};
	H2Client client{fx.port()};
	client.split_data_records();
	std::string const body{"\0\0\0\x02\0\0\0\0\0", 9};
	auto const response = client.post("/echo", body);
	REQUIRE(response.status == 200);
	CHECK(response.body == body);
}

TEST_CASE(
	"h2: authority and split cookies reach handlers") {
	conflux::http::Router router;
	router.get("/metadata", [](conflux::http::OwnedRequest const &req) {
		return conflux::http::Response::text(
			std::format("{}|{}|{}", req.headers["host"], req.cookies["first"], req.cookies["second"]));
	});
	conflux::tests::HttpsServerFixture const fx{std::move(router)};
	H2Client client{fx.port()};
	auto const response = client.raw_request({
		{   ":method",          "GET"},
		{     ":path",    "/metadata"},
		{   ":scheme",        "https"},
		{":authority", "example.test"},
		{    "cookie",    "first=one"},
		{    "cookie",   "second=two"}
    });
	REQUIRE(response.status == 200);
	CHECK(response.body == "example.test|one|two");
}

TEST_CASE(
	"h2: upload handlers receive the effective authority") {
	conflux::http::Router router;
	router.add_upload_context_with_timeout(
		"POST",
		"/upload",
		nullptr,
		[](conflux::http::RequestView req,
		   conflux::http::RequestContext const &ctx) -> conflux::work::Task<conflux::http::Response> {
			conflux::http::UploadBody body{ctx.upload_body};
			std::string payload;
			for (;;) {
				auto next = co_await body.read();
				if (!next) {
					co_return conflux::http::upload_error_response(next.error());
				}
				if (!*next) {
					break;
				}
				payload += (*next)->text_view();
			}
			co_return conflux::http::Response::text(std::format("{}|{}", req.headers["host"], payload));
		});
	conflux::tests::HttpsServerFixture const fx{std::move(router)};
	H2Client client{fx.port()};
	auto const response = client.post("/upload", "body");
	REQUIRE(response.status == 200);
	CHECK(response.body == "localhost|body");
}

TEST_CASE(
	"h2: unsupported streamed files return an explicit error") {
	conflux::http::Router router;
	router.get("/file", [](conflux::http::OwnedRequest const &) {
		auto file = std::make_shared<conflux::http::StreamedFile>();
		file->send_size = 77;
		file->total_size = 77;
		conflux::http::Response response;
		response.set_streamed_file(std::move(file));
		return response;
	});
	conflux::tests::HttpsServerFixture const fx{std::move(router)};
	H2Client client{fx.port()};
	auto const response = client.get("/file");
	CHECK(response.status == 500);
	CHECK(!response.body.empty());
}

TEST_CASE(
	"h2: concurrent idle SSE streams wake independently") {
	auto first = std::make_shared<conflux::http::SseChannel>();
	auto second = std::make_shared<conflux::http::SseChannel>();
	conflux::http::Router router;
	router.get("/first", [first](conflux::http::OwnedRequest const &) { return conflux::http::Response::sse(first); });
	router.get("/second", [second](conflux::http::OwnedRequest const &) {
		return conflux::http::Response::sse(second);
	});
	conflux::tests::HttpsServerFixture const fx{std::move(router)};
	H2Client client{fx.port()};
	std::array const streams{client.submit_get("/first"), client.submit_get("/second")};
	client.pump_headers(streams);
	REQUIRE(first->send("data: first\n\n"));
	first->close();
	client.pump_all(std::span{streams}.first(1));
	CHECK(client.responses_[streams[0]].body == "data: first\n\n");
	CHECK(!client.responses_[streams[1]].closed);
	REQUIRE(second->send("data: second\n\n"));
	second->close();
	client.pump_all(streams);
	CHECK(client.responses_[streams[1]].body == "data: second\n\n");
}
TEST_CASE(
	"h2: POST body split into tiny DATA frames is echoed") {
	conflux::tests::HttpsServerFixture const fx{make_router()};
	H2Client client{fx.port()};
	std::string body(4096, 'h');
	auto resp = client.post_with_frame_size("/echo", body, 1);
	REQUIRE(resp.status == 200);
	REQUIRE(resp.body == body);
}
TEST_CASE(
	"h2: streaming upload body reads DATA frames without buffered request body") {
	conflux::http::Router router;
	router.add_upload_context_with_timeout(
		"POST",
		"/stream-upload",
		nullptr,
		[](conflux::http::RequestView req,
		   conflux::http::RequestContext const &ctx) -> conflux::work::Task<conflux::http::Response> {
			conflux::http::UploadBody body{ctx.upload_body};
			std::string payload;
			while (true) {
				auto read = co_await body.read();
				if (!read) {
					co_return conflux::http::upload_error_response(read.error());
				}
				if (!*read) {
					break;
				}
				payload += (*read)->text_view();
			}
			co_return conflux::http::Response::text(
				std::format("{}:{}:{}:{}", req.body.empty(), req.form.size(), req.files.size(), payload));
		});
	conflux::tests::HttpsServerFixture const fx{std::move(router)};
	H2Client client{fx.port()};
	auto resp = client.post_with_headers_and_frame_size(
		"/stream-upload",
		"a=b",
		{
			{"content-type", "application/x-www-form-urlencoded"}
    },
		1);
	REQUIRE(resp.status == 200);
	REQUIRE(resp.body == "true:0:0:a=b");
}
TEST_CASE(
	"h2: multipart upload parses boundaries split across DATA frames") {
	conflux::http::Router router;
	router.add_upload_context_with_timeout(
		"POST",
		"/multipart-upload",
		nullptr,
		[](conflux::http::RequestView req,
		   conflux::http::RequestContext const &ctx) -> conflux::work::Task<conflux::http::Response> {
			conflux::http::MultipartUpload upload{ctx.upload_body, req.header("content-type")};
			std::string result;
			while (true) {
				auto next = co_await upload.read();
				if (!next) {
					co_return conflux::http::upload_error_response(next.error());
				}
				if (!*next) {
					break;
				}
				if (auto const *begin = std::get_if<conflux::http::MultipartPartBegin>(&**next)) {
					result += std::format("[{}:{}]", begin->name, begin->filename);
				} else if (auto const *data = std::get_if<conflux::http::MultipartPartData>(&**next)) {
					result += data->text_view();
				} else {
					result += "[/]";
				}
			}
			co_return conflux::http::Response::text(result);
		});
	conflux::tests::HttpsServerFixture const fx{std::move(router)};
	H2Client client{fx.port()};
	auto const body = std::string{
		"--h2-boundary \t\r\n"
		"Content-Disposition: form-data; name=\"upload\"; filename=\"h2.txt\"\r\n\r\n"
		"h2-file\r\n"
		"--h2-boundary-- \t\r\n"};
	auto resp = client.post_with_headers_and_frame_size(
		"/multipart-upload",
		body,
		{
			{"content-type", "multipart/form-data; boundary=h2-boundary"}
    },
		1);
	REQUIRE(resp.status == 200);
	REQUIRE(resp.body == "[upload:h2.txt]h2-file[/]");
}
TEST_CASE(
	"h2: streaming upload early response cancels remaining DATA") {
	conflux::http::Router router;
	router.add_upload_context_with_timeout(
		"POST",
		"/stream-upload",
		nullptr,
		[](conflux::http::RequestView, conflux::http::RequestContext const &)
			-> conflux::work::Task<conflux::http::Response> { co_return conflux::http::Response::text("done"); });
	conflux::tests::HttpsServerFixture const fx{std::move(router)};
	H2Client client{fx.port()};
	std::string body(64 * 1024, 'x');
	auto resp = client.post_with_frame_size("/stream-upload", body, 1024);
	REQUIRE(resp.closed);
	CHECK(resp.error_code == NGHTTP2_NO_ERROR);
	CHECK(resp.status == 200);
	CHECK(resp.body == "done");
}
TEST_CASE(
	"h2: streaming upload immediate handler error cancels remaining DATA") {
	conflux::http::Router router;
	router.add_upload_context_with_timeout(
		"POST",
		"/stream-upload",
		nullptr,
		[](conflux::http::RequestView,
		   conflux::http::RequestContext const &) -> conflux::work::Task<conflux::http::Response> {
			co_return conflux::http::Response::content_too_large();
		});
	conflux::tests::HttpsServerFixture const fx{std::move(router)};
	H2Client client{fx.port()};
	std::string body(64 * 1024, 'x');
	auto resp = client.post_with_frame_size("/stream-upload", body, 1024);
	REQUIRE(resp.closed);
	CHECK(resp.error_code == NGHTTP2_NO_ERROR);
	CHECK(resp.status == 413);
	auto const metrics = fx.metrics();
	CHECK(metrics.uploads.canceled_by_handler == 1);
}
TEST_CASE(
	"h2: route-local upload body limit increments body-too-large metric") {
	auto observed = std::make_shared<std::atomic<int>>(-1);
	auto app = conflux::http::App::default_server();
	app.post(
		   "/stream-upload",
		   [observed](conflux::http::UploadBody body) -> conflux::work::Task<conflux::http::Response> {
			   while (true) {
				   auto read = co_await body.read();
				   if (!read) {
					   observed->store(static_cast<int>(read.error().kind), std::memory_order_release);
					   co_return conflux::http::upload_error_response(read.error());
				   }
				   if (!*read) {
					   break;
				   }
			   }
			   co_return conflux::http::Response::text("unexpected");
		   })
		.max_body_size(3);
	REQUIRE(app.validate().ok());
	conflux::tests::HttpsServerFixture const fx{std::move(conflux::http::router(app))};
	H2Client client{fx.port()};
	auto resp = client.post_with_frame_size("/stream-upload", "abcdef", 2);
	REQUIRE(resp.closed);
	CHECK(resp.error_code == NGHTTP2_NO_ERROR);
	CHECK(
		observed->load(std::memory_order_acquire) == static_cast<int>(conflux::http::UploadErrorKind::body_too_large));
	CHECK(resp.status == 413);
	auto const metrics = fx.metrics();
	CHECK(metrics.uploads.body_too_large == 1);
	CHECK(metrics.uploads.queue_backpressure_events == 0);
}
TEST_CASE(
	"h2: route-local upload content-length limit rejects before handler") {
	auto handler_started = std::make_shared<std::atomic<bool>>(false);
	auto app = conflux::http::App::default_server();
	app.post(
		   "/stream-upload",
		   [handler_started](conflux::http::UploadBody body) -> conflux::work::Task<conflux::http::Response> {
			   handler_started->store(true, std::memory_order_release);
			   auto discarded = co_await body.discard();
			   if (!discarded) {
				   co_return conflux::http::upload_error_response(discarded.error());
			   }
			   co_return conflux::http::Response::text("unexpected");
		   })
		.max_body_size(3);
	REQUIRE(app.validate().ok());
	conflux::tests::HttpsServerFixture const fx{std::move(conflux::http::router(app))};
	H2Client client{fx.port()};
	auto resp = client.post_with_content_length("/stream-upload", "abcdef", 6);
	REQUIRE(resp.closed);
	CHECK(resp.status == 413);
	CHECK(resp.error_code == NGHTTP2_NO_ERROR);
	CHECK_FALSE(handler_started->load(std::memory_order_acquire));
	auto const metrics = fx.metrics();
	CHECK(metrics.uploads.canceled_by_handler == 0);
}
TEST_CASE(
	"h2: content-length over max body resets stream") {
	conflux::http::Config cfg = conflux::http::Config::test();
	cfg.max_body_size = 8;
	conflux::tests::HttpsServerFixture const fx{cfg, make_router()};
	H2Client client{fx.port()};
	auto resp = client.post_with_content_length("/echo", "", 9);
	REQUIRE(resp.closed);
	CHECK(resp.status == 0);
	CHECK(resp.error_code == NGHTTP2_CANCEL);
}
TEST_CASE(
	"h2: DATA over max body resets stream") {
	conflux::http::Config cfg = conflux::http::Config::test();
	cfg.max_body_size = 8;
	conflux::tests::HttpsServerFixture const fx{cfg, make_router()};
	H2Client client{fx.port()};
	auto resp = client.post("/echo", "012345678");
	REQUIRE(resp.closed);
	CHECK(resp.status == 0);
	CHECK(resp.error_code == NGHTTP2_CANCEL);
}
TEST_CASE(
	"h2: header count over parser limit resets stream") {
	conflux::http::Config cfg = conflux::http::Config::test();
	cfg.parser_limits.max_headers = 16;
	conflux::tests::HttpsServerFixture const fx{cfg, make_router()};
	H2Client client{fx.port()};
	auto ok = client.get("/ping");
	REQUIRE(ok.status == 200);
	std::vector<std::pair<std::string, std::string>> headers;
	for (int i = 0; i < 20; ++i) {
		headers.emplace_back(std::format("x-extra-{}", i), "1");
	}
	auto resp = client.get_with_headers("/ping", std::move(headers));
	REQUIRE(resp.closed);
	CHECK(resp.status == 0);
	CHECK(resp.error_code == NGHTTP2_ENHANCE_YOUR_CALM);
}
TEST_CASE(
	"h2: header list bytes over parser limit resets stream") {
	conflux::http::Config cfg = conflux::http::Config::test();
	cfg.parser_limits.max_header_block_size = 256;
	conflux::tests::HttpsServerFixture const fx{cfg, make_router()};
	H2Client client{fx.port()};
	auto ok = client.get("/ping");
	REQUIRE(ok.status == 200);
	auto resp = client.get_with_headers(
		"/ping",
		{
			{"x-large", std::string(256, 'x')}
    });
	REQUIRE(resp.closed);
	CHECK(resp.status == 0);
	CHECK(resp.error_code == NGHTTP2_ENHANCE_YOUR_CALM);
}
TEST_CASE(
	"h2: duplicate pseudo-header resets stream") {
	conflux::tests::HttpsServerFixture const fx{make_router()};
	H2Client client{fx.port()};
	auto resp = client.raw_request({
		{   ":method",       "GET"},
		{     ":path",     "/ping"},
		{     ":path",    "/other"},
		{   ":scheme",     "https"},
		{":authority", "localhost"}
    });
	REQUIRE(resp.closed);
	CHECK(resp.status == 0);
	CHECK(resp.error_code == NGHTTP2_PROTOCOL_ERROR);
}
TEST_CASE(
	"h2: pseudo-header after regular header resets stream") {
	conflux::tests::HttpsServerFixture const fx{make_router()};
	H2Client client{fx.port()};
	auto resp = client.raw_request({
		{   ":method",       "GET"},
		{  "x-before",         "1"},
		{     ":path",     "/ping"},
		{   ":scheme",     "https"},
		{":authority", "localhost"}
    });
	REQUIRE(resp.closed);
	CHECK(resp.status == 0);
	CHECK(resp.error_code == NGHTTP2_PROTOCOL_ERROR);
}
TEST_CASE(
	"h2: forbidden connection header resets stream") {
	conflux::tests::HttpsServerFixture const fx{make_router()};
	H2Client client{fx.port()};
	auto resp = client.get_with_headers(
		"/ping",
		{
			{"connection", "keep-alive"}
    });
	REQUIRE(resp.closed);
	CHECK(resp.status == 0);
	CHECK(resp.error_code == NGHTTP2_PROTOCOL_ERROR);
}
TEST_CASE(
	"h2: invalid TE header resets stream") {
	conflux::tests::HttpsServerFixture const fx{make_router()};
	H2Client client{fx.port()};
	auto resp = client.get_with_headers(
		"/ping",
		{
			{"te", "gzip"}
    });
	REQUIRE(resp.closed);
	CHECK(resp.status == 0);
	CHECK(resp.error_code == NGHTTP2_PROTOCOL_ERROR);
}
TEST_CASE(
	"h2: content-length mismatch resets stream") {
	conflux::tests::HttpsServerFixture const fx{make_router()};
	H2Client client{fx.port()};
	auto resp = client.post_with_content_length("/echo", "abc", 2);
	REQUIRE(resp.closed);
	CHECK(resp.status == 0);
	CHECK(resp.error_code == NGHTTP2_PROTOCOL_ERROR);
}
TEST_CASE(
	"h2: unknown route returns 404") {
	conflux::tests::HttpsServerFixture const fx{make_router()};
	H2Client client{fx.port()};
	auto resp = client.get("/does-not-exist");
	REQUIRE(resp.status == 404);
}
TEST_CASE(
	"h2: multiple sequential requests on same connection") {
	conflux::tests::HttpsServerFixture const fx{make_router()};
	H2Client client{fx.port()};

	for (int i = 0; i < 5; ++i) {
		auto resp = client.get("/ping");
		REQUIRE(resp.status == 200);
		REQUIRE(resp.body == R"({"ok":true})");
	}
}
TEST_CASE(
	"h2: multiple concurrent streams") {
	conflux::tests::HttpsServerFixture const fx{make_router()};
	H2Client client{fx.port()};

	// Submit three requests without pumping between them.
	std::array<std::int32_t, 3> sids{
		client.submit_get("/ping"),
		client.submit_get("/hello/world"),
		client.submit_get("/ping"),
	};

	client.pump_all(sids);

	REQUIRE(client.responses_[sids[0]].status == 200);
	REQUIRE(client.responses_[sids[0]].body == R"({"ok":true})");
	REQUIRE(client.responses_[sids[1]].status == 200);
	REQUIRE(client.responses_[sids[1]].body == "hello world");
	REQUIRE(client.responses_[sids[2]].status == 200);
	REQUIRE(client.responses_[sids[2]].body == R"({"ok":true})");
}
TEST_CASE(
	"h2: deferred response completes over HTTP/2") {
	auto pool = std::make_shared<WorkPool>();
	conflux::http::Router router;
	router.get("/deferred", [pool](conflux::http::OwnedRequest const &) {
		auto deferred = std::make_shared<conflux::http::DeferredResponse>();
		auto queued = pool->enqueue([deferred] {
			auto resp = conflux::http::Response::text("deferred h2 ok");
			resp.headers["x-deferred"] = "yes";
			deferred->complete(std::move(resp));
		});
		if (!queued) {
			return conflux::http::Response::internal_error("pool enqueue failed");
		}
		return conflux::http::Response::deferred(std::move(deferred));
	});
	conflux::tests::HttpsServerFixture const fx{std::move(router)};
	H2Client client{fx.port()};
	auto resp = client.get("/deferred");
	REQUIRE(resp.status == 200);
	REQUIRE(resp.body == "deferred h2 ok");
}
TEST_CASE(
	"h2: sync middleware over async app route completes inner deferred response") {
	auto app = conflux::http::App::default_server();
	app.use(
		[](conflux::http::RequestView const &req, conflux::http::Router::Handler const &next) { return next(req); });
	app.get(
		"/async-through-sync",
		[](conflux::http::RequestView const &) -> conflux::work::Task<conflux::http::Response> {
			co_return conflux::http::Response::text("async through sync middleware");
		});
	conflux::tests::HttpsServerFixture const fx{std::move(conflux::http::router(app))};
	H2Client client{fx.port()};
	auto resp = client.get("/async-through-sync");
	REQUIRE(resp.status == 200);
	REQUIRE(resp.body == "async through sync middleware");
}
TEST_CASE(
	"h2: SSE delivers all events over HTTP/2 before channel close") {
	conflux::http::Router r;
	r.get("/ping", [](conflux::http::OwnedRequest const &) { return conflux::http::Response::json(R"({"ok":true})"); });
	r.sse("/events", [](conflux::http::OwnedRequest const &, std::shared_ptr<conflux::http::SseChannel> const &ch) {
		auto _ = ch->send("data: alpha\n\n");
		CONFLUX_DISCARD(ch->send("data: beta\n\n"));
		CONFLUX_DISCARD(ch->send("data: gamma\n\n"));
		ch->close();
	});
	conflux::tests::HttpsServerFixture const fx{std::move(r)};
	H2Client client{fx.port()};
	auto resp = client.get("/events");
	REQUIRE(resp.status == 200);
	REQUIRE(resp.body == "data: alpha\n\ndata: beta\n\ndata: gamma\n\n");
	REQUIRE(resp.closed);
}
TEST_CASE(
	"h2: SSE send_event delivers typed event") {
	conflux::http::Router r;
	r.get("/ping", [](conflux::http::OwnedRequest const &) { return conflux::http::Response::json(R"({"ok":true})"); });
	r.sse("/typed", [](conflux::http::OwnedRequest const &, std::shared_ptr<conflux::http::SseChannel> const &ch) {
		auto _ = ch->send_event("update", "payload42");
		ch->close();
	});
	conflux::tests::HttpsServerFixture const fx{std::move(r)};
	H2Client client{fx.port()};
	auto resp = client.get("/typed");
	REQUIRE(resp.status == 200);
	REQUIRE(resp.body == "event: update\ndata: payload42\n\n");
	REQUIRE(resp.closed);
}
TEST_CASE(
	"h2: response trailers arrive after body") {
	conflux::http::Router router;
	router.get("/ping", [](conflux::http::OwnedRequest const &) {
		return conflux::http::Response::json(R"({"ok":true})");
	});
	router.get("/with-trailers", [](conflux::http::OwnedRequest const &) {
		conflux::http::Response resp;
		resp.status = 200;
		resp.status_text = "OK";
		resp.content_type = "text/plain; charset=utf-8";
		resp.set_text_body("hello trailers");
		resp.trailers = {
			{"x-checksum", "crc32:deadbeef"},
			{  "x-server",        "conflux"}
        };
		return resp;
	});
	conflux::tests::HttpsServerFixture const fx{std::move(router)};
	H2Client client{fx.port()};
	auto resp = client.get("/with-trailers");
	REQUIRE(resp.status == 200);
	REQUIRE(resp.body == "hello trailers");
	auto has_trailer = [&](std::string_view key, std::string_view val) {
		return std::ranges::any_of(resp.trailers, [&](auto const &kv) { return kv.first == key && kv.second == val; });
	};
	REQUIRE(has_trailer("x-checksum", "crc32:deadbeef"));
	REQUIRE(has_trailer("x-server", "conflux"));
}
TEST_CASE(
	"h2: large body (>65535 bytes) is fully received via flow control") {
	// Default H2 initial window is 65535 bytes.  A 128 KiB response forces the
	// server to pause and the client to send WINDOW_UPDATE before delivery completes.
	static constexpr std::size_t kBodySize = 128 * 1024;
	std::string large_body(kBodySize, 'X');
	conflux::http::Router r;
	r.get("/ping", [](conflux::http::OwnedRequest const &) { return conflux::http::Response::json(R"({"ok":true})"); });
	r.get("/big", [&large_body](conflux::http::OwnedRequest const &) {
		return conflux::http::Response::text(large_body);
	});
	conflux::tests::HttpsServerFixture const fx{std::move(r)};
	H2Client client{fx.port()};
	auto resp = client.get("/big");
	REQUIRE(resp.status == 200);
	REQUIRE(resp.body.size() == kBodySize);
	REQUIRE(resp.body == large_body);
}
TEST_CASE(
	"h2: HTTP/1.1 client can still connect to h2-capable server") {
	conflux::tests::HttpsServerFixture fx{make_router()};
	// Force an HTTP/1.1 client against the h2-capable TLS listener; must still get a 200.
	auto [status, body] = fx.curl_https("/ping");
	REQUIRE(status == 0);
	REQUIRE(body == R"({"ok":true})");
}

TEST_CASE(
	"h2: HEAD and body-forbidden statuses preserve response semantics") {
	conflux::http::Router router;
	router.get("/body", [](conflux::http::RequestView const &) {
		return conflux::http::Response::text("representation");
	});
	router.get("/empty", [](conflux::http::RequestView const &) { return conflux::http::Response::no_content(); });
	router.get("/modified", [](conflux::http::RequestView const &) {
		auto response = conflux::http::Response::not_modified("\"tag\"");
		response.content_length_hint = 14;
		return response;
	});
	conflux::tests::HttpsServerFixture const fixture{std::move(router)};
	H2Client client{fixture.port()};
	auto head = client.raw_request({
		{   ":method",      "HEAD"},
		{   ":scheme",     "https"},
		{":authority", "localhost"},
		{     ":path",     "/body"}
    });
	CHECK(head.status == 200);
	CHECK(head.body.empty());
	auto header = [](H2Response const &response, std::string_view name) -> std::string_view {
		for (auto const &[key, value]: response.headers) {
			if (key == name) {
				return value;
			}
		}
		return {};
	};
	CHECK(header(head, "content-length") == "14");
	CHECK(!header(head, "date").empty());
	auto const empty = client.get("/empty");
	CHECK(empty.status == 204);
	CHECK(empty.body.empty());
	CHECK(header(empty, "content-length").empty());
	auto const modified = client.get("/modified");
	CHECK(modified.status == 304);
	CHECK(modified.body.empty());
	CHECK(header(modified, "content-length") == "14");
}

TEST_CASE(
	"h2: incomplete request deadline survives connection control traffic") {
	auto cfg = conflux::http::Config::test();
	cfg.request_timeout_ms = 300;
	conflux::tests::HttpsServerFixture const server{cfg, make_router()};
	H2Client client{server.port()};
	auto const stream = client.submit_stalled_post("/echo");
	auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds{3};
	while (!client.responses_[stream].closed && std::chrono::steady_clock::now() < deadline) {
		client.ping_and_pump();
		std::this_thread::sleep_for(std::chrono::milliseconds{50});
	}
	CHECK(client.responses_[stream].closed);
	CHECK(client.responses_[stream].error_code == NGHTTP2_CANCEL);
	CHECK(client.get("/ping").status == 200);
}

TEST_CASE(
	"h2: buffered and streaming requests preserve empty query presence",
	"[h2][uri]") {
	conflux::http::Router router;
	router.get("/query/{id}", [](conflux::http::OwnedRequest const &req) {
		return conflux::http::Response::text(std::format("{}:{}", req.query_present, req.query_string));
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
	conflux::tests::HttpsServerFixture const origin{std::move(router)};
	H2Client client{origin.port()};
	for (std::string_view const suffix: {"", "?", "?x=1"}) {
		auto const expected = std::format("{}:{}", !suffix.empty(), suffix.empty() ? suffix : suffix.substr(1));
		auto const buffered = client.get(std::format("/query/1{}", suffix));
		REQUIRE(buffered.status == 200);
		CHECK(buffered.body == expected);
		auto const streamed = client.post(std::format("/stream/1{}", suffix), "abc");
		REQUIRE(streamed.status == 200);
		CHECK(streamed.body == expected + ":abc");
	}
}
TEST_CASE(
	"h2: status 205 emits no content and zero length") {
	conflux::http::Router router;
	router.get("/reset", [](conflux::http::RequestView const &) {
		return conflux::http::Response::text("forbidden", 205);
	});
	conflux::tests::HttpsServerFixture const server{std::move(router)};
	H2Client client{server.port()};
	auto const response = client.get("/reset");
	CHECK(response.status == 205);
	CHECK(response.body.empty());
	CHECK(std::ranges::any_of(response.headers, [](auto const &field) {
		return field.first == "content-length" && field.second == "0";
	}));
}

TEST_CASE(
	"h2: empty response delivers trailers") {
	conflux::http::Router router;
	router.get("/empty-trailers", [](conflux::http::RequestView const &) {
		auto response = conflux::http::Response::text("");
		response.trailers.append("X-Checksum", "empty");
		return response;
	});
	conflux::tests::HttpsServerFixture const fx{std::move(router)};
	H2Client client{fx.port()};
	auto const response = client.get("/empty-trailers");
	CHECK(response.status == 200);
	CHECK(response.body.empty());
	CHECK(
		std::ranges::find(response.trailers, std::pair<std::string, std::string>{"x-checksum", "empty"})
		!= response.trailers.end());
}
TEST_CASE(
	"h2: completed empty upload can respond within receive callbacks") {
	conflux::http::Router router;
	router.add_upload_context_with_timeout(
		"POST",
		"/empty-upload",
		nullptr,
		[](conflux::http::RequestView,
		   conflux::http::RequestContext const &ctx) -> conflux::work::Task<conflux::http::Response> {
			auto result = co_await conflux::http::UploadBody{ctx.upload_body}.read();
			if (!result) {
				co_return conflux::http::upload_error_response(result.error());
			}
			co_return conflux::http::Response::text(*result ? "data" : "empty");
		});
	conflux::tests::HttpsServerFixture const fx{std::move(router)};
	H2Client client{fx.port()};
	auto const response = client.raw_request({
		{       ":method",          "POST"},
		{       ":scheme",         "https"},
		{    ":authority",     "localhost"},
		{		 ":path", "/empty-upload"},
		{"content-length",             "0"}
    });
	CHECK(response.status == 200);
	CHECK(response.error_code == NGHTTP2_NO_ERROR);
	CHECK(response.body == "empty");
}

TEST_CASE(
	"h2: invalid PRIORITY does not discard adjacent valid requests") {
	for (bool invalid_size: {false, true}) {
		conflux::http::Router router;
		router.get("/ping", [](conflux::http::RequestView const &) { return conflux::http::Response::text("ok"); });
		conflux::tests::HttpsServerFixture const fx{std::move(router)};
		H2Client client{fx.port()};
		auto const response = client.get_after_invalid_priority("/ping", invalid_size);
		CHECK(response.status == 200);
		CHECK(response.body == "ok");
	}
}

TEST_CASE(
	"h2: request trailers remain separate from application headers") {
	conflux::http::Router router;
	router.post("/trailers", [](conflux::http::RequestView const &req) {
		return conflux::http::Response::text(
			std::format(
				"{}|{}|{}",
				req.headers["x-policy"],
				req.headers.count("x-policy"),
				req.headers.count("x-trailer")));
	});
	conflux::tests::HttpsServerFixture const server{std::move(router)};
	H2Client client{server.port()};
	auto response = client.post_with_trailers("/trailers");
	CHECK(response.status == 200);
	CHECK(response.body == "initial|1|0");
}

TEST_CASE(
	"h2: coalesced interleaved initial headers and trailers are accepted") {
	conflux::http::Router router;
	router.post("/trailers", [](conflux::http::RequestView const &req) {
		return conflux::http::Response::text(std::string{req.headers["x-policy"]});
	});
	router.get("/ping", [](conflux::http::RequestView const &) { return conflux::http::Response::text("pong"); });
	conflux::tests::HttpsServerFixture const server{std::move(router)};
	H2Client client{server.port()};
	auto const responses = client.interleaved_request_trailers();
	CHECK(responses[0].status == 200);
	CHECK(responses[0].body == "initial");
	CHECK(responses[1].status == 200);
	CHECK(responses[1].body == "pong");
}
TEST_CASE(
	"h2: individual header and target admission limits are enforced") {
	auto cfg = conflux::http::Config::test();
	cfg.parser_limits.max_header_line_size = 128;
	cfg.parser_limits.max_request_line_size = 96;
	conflux::tests::HttpsServerFixture const server{cfg, make_router()};
	H2Client client{server.port()};
	auto const large = client.get_with_headers(
		"/ping",
		{
			{"x-large", std::string(128, 'x')}
    });
	CHECK(large.error_code != 0);
	auto const target = client.get("/ping?" + std::string(100, 'x'));
	CHECK(target.error_code != 0);
	CHECK(client.get("/ping").status == 200);
}

TEST_CASE(
	"h2: malformed priority cannot interrupt a CONTINUATION sequence") {
	for (bool const split: {false, true}) {
		for (bool const interrupted: {false, true}) {
			conflux::http::Router router;
			router.get("/ping", [](conflux::http::RequestView const &) { return conflux::http::Response::text("ok"); });
			conflux::tests::HttpsServerFixture const fixture{std::move(router)};
			H2Client client{fixture.port()};
			auto response = client.get_with_continuation(interrupted, split);
			if (interrupted) {
				CHECK(response.connection_error);
				CHECK(response.error_code == NGHTTP2_PROTOCOL_ERROR);
			} else {
				CHECK(response.status == 200);
				CHECK(response.body == "ok");
			}
		}
	}
}

TEST_CASE(
	"h2: discarded DATA on a reset stream restores connection flow control") {
	conflux::tests::HttpsServerFixture const server{make_router()};
	H2Client client{server.port()};
	std::string const body(192 * 1024, 'u');
	auto const response = client.post_after_reset_data(body);
	CHECK(response.status == 200);
	CHECK(response.body == body);
}

TEST_CASE(
	"h2: grouped context routes unwrap immediately completed deferred responses") {
	conflux::http::Router router;
	router.group("/group", [](conflux::http::Router::Group &group) {
		group.use([](conflux::http::RequestView const &request, conflux::http::Router::Handler const &next) {
			return next(request);
		});
		group.get_context(
			"/context",
			[](conflux::http::RequestView const &,
			   conflux::http::RequestContext const &) -> conflux::work::Task<conflux::http::Response> {
				co_return conflux::http::Response::text("grouped");
			});
	});
	conflux::tests::HttpsServerFixture const server{std::move(router)};
	H2Client client{server.port()};
	auto const response = client.get("/group/context");
	CHECK(response.status == 200);
	CHECK(response.body == "grouped");
}

TEST_CASE(
	"h2: application header lookups ignore field-name casing") {
	conflux::http::Router router;
	router.get("/headers", [](conflux::http::RequestView const &request) {
		return conflux::http::Response::text(
			std::format("{}|{}", request.headers["Authorization"], request.headers["Content-Type"]));
	});
	conflux::tests::HttpsServerFixture const server{std::move(router)};
	H2Client client{server.port()};
	auto const response = client.get_with_headers(
		"/headers",
		{
			{"authorization",   "Bearer x"},
			{ "content-type", "text/plain"}
    });
	REQUIRE(response.status == 200);
	CHECK(response.body == "Bearer x|text/plain");
}

TEST_CASE(
	"h2: SSE termination delivers trailers for empty and populated channels") {
	for (bool const populated: {false, true}) {
		for (bool const deferred: {false, true}) {
			conflux::http::Router router;
			router.get("/events", [=](conflux::http::RequestView const &) {
				auto channel = std::make_shared<conflux::http::SseChannel>();
				if (populated) {
					REQUIRE(channel->send("data: event\n\n"));
				}
				channel->close();
				auto response = conflux::http::Response::sse(channel);
				response.trailers.append("X-Checksum", "finished");
				if (!deferred) {
					return response;
				}
				auto completion = std::make_shared<conflux::http::DeferredResponse>();
				completion->complete(std::move(response));
				return conflux::http::Response::deferred(std::move(completion));
			});
			conflux::tests::HttpsServerFixture const fx{std::move(router)};
			H2Client client{fx.port()};
			auto const response = client.get("/events");
			CHECK(response.status == 200);
			CHECK(response.body == (populated ? "data: event\n\n" : ""));
			CHECK(response.closed);
			CHECK(response.error_code == 0);
			CHECK(
				std::ranges::find(response.trailers, std::pair<std::string, std::string>{"x-checksum", "finished"})
				!= response.trailers.end());
		}
	}
}
TEST_CASE(
	"h2: aggregate buffered body budget resets excess streams and releases capacity") {
	auto cfg = conflux::http::Config::test();
	cfg.max_h2_buffered_body_bytes = 1024;
	conflux::http::Router router;
	auto calls = std::make_shared<std::atomic<unsigned>>(0);
	router.post("/body", [calls](conflux::http::RequestView const &req) {
		calls->fetch_add(1);
		return conflux::http::Response::text(std::to_string(req.body.size()));
	});
	router.get("/ping", [](conflux::http::RequestView const &) { return conflux::http::Response::text("pong"); });
	conflux::tests::HttpsServerFixture const fx{cfg, std::move(router)};
	H2Client client{fx.port()};
	auto const pending = client.submit_partial_post("/body", std::string(800, 'a'));
	auto const excess = client.post("/body", std::string(512, 'b'));
	CHECK(excess.closed);
	CHECK(excess.error_code == NGHTTP2_ENHANCE_YOUR_CALM);
	CHECK(calls->load() == 0);
	client.cancel_pending(pending);
	for (unsigned i = 0; i < 2; ++i) {
		auto const response = client.post("/body", std::string(1024, 'c'));
		CHECK(response.status == 200);
		CHECK(response.body == "1024");
	}
	CHECK(client.get("/ping").body == "pong");
	CHECK(calls->load() == 2);
	CHECK(fx.metrics().uploads.streams_started == 0);
}

TEST_CASE(
	"h2: duplicate Content-Type is rejected and split Cookies agree with application parsing") {
	conflux::http::Router router;
	router.post("/fields", [](conflux::http::RequestView const &req) {
		return conflux::http::Response::text(
			std::string{req.cookies["first"]} + ":" + std::string{req.cookies["second"]});
	});
	conflux::tests::HttpsServerFixture const server{std::move(router)};
	H2Client client{server.port()};
	auto const bad = client.post_with_headers(
		"/fields",
		"x",
		{
			{"content-type",                        "text/plain"},
			{"content-type", "application/x-www-form-urlencoded"}
    });
	CHECK(bad.status == 0);
	CHECK(bad.error_code == NGHTTP2_PROTOCOL_ERROR);
	auto const good = client.post_with_headers(
		"/fields",
		"",
		{
			{"cookie",  "first=one"},
			{"cookie", "second=two"}
    });
	CHECK(good.status == 200);
	CHECK(good.body == "one:two");
}

TEST_CASE(
	"h2: short deferred deadlines expire promptly before late completion") {
	auto pool = std::make_shared<WorkPool>(conflux::work::WorkPoolOptions{.threads = 1});
	conflux::http::Router router;
	router.get("/deadline", [pool](conflux::http::RequestView const &) {
		auto response = std::make_shared<conflux::http::DeferredResponse>(std::chrono::milliseconds{20});
		if (!pool->enqueue([response] {
				std::this_thread::sleep_for(std::chrono::milliseconds{100});
				response->complete(conflux::http::Response::text("late"));
			})) {
			return conflux::http::Response::internal_error();
		}
		return conflux::http::Response::deferred(response);
	});
	conflux::tests::HttpsServerFixture server{std::move(router)};
	H2Client client{server.port()};
	auto const started = std::chrono::steady_clock::now();
	auto const response = client.get("/deadline");
	CHECK(response.status == 504);
	CHECK(std::chrono::steady_clock::now() - started < std::chrono::milliseconds{500});
}

TEST_CASE(
	"h2: Proxy-Connection response fields are suppressed") {
	conflux::http::Router router;
	router.get("/headers", [](conflux::http::RequestView const &) {
		auto response = conflux::http::Response::text("retained body");
		response.headers.append("Proxy-Connection", "keep-alive");
		response.headers.append("pRoXy-CoNnEcTiOn", "close");
		response.headers["X-End"] = "retained";
		return response;
	});
	conflux::tests::HttpsServerFixture const server{std::move(router)};
	H2Client client{server.port()};
	auto const response = client.get("/headers");
	REQUIRE(response.status == 200);
	CHECK(response.error_code == 0);
	CHECK(response.body == "retained body");
	CHECK(std::ranges::none_of(response.headers, [](auto const &field) {
		return conflux::http::ascii_iequals(field.first, "proxy-connection");
	}));
	CHECK(std::ranges::any_of(response.headers, [](auto const &field) {
		return field.first == "x-end" && field.second == "retained";
	}));
}

TEST_CASE(
	"h2: TE trailers values use case-insensitive token matching") {
	conflux::http::Router router;
	router.get("/te", [](conflux::http::RequestView const &request) {
		return conflux::http::Response::text(std::string{request.headers.header_value("te")});
	});
	conflux::tests::HttpsServerFixture const server{std::move(router)};
	H2Client client{server.port()};
	for (std::string_view const value: {"trailers", "Trailers", "TRAILERS", "tRaIlErS"}) {
		CAPTURE(value);
		auto const response = client.get_with_headers(
			"/te",
			{
				{"te", std::string{value}}
        });
		REQUIRE(response.status == 200);
		CHECK(response.error_code == 0);
		CHECK(response.body == value);
	}
	for (std::string_view const value: {"gzip", "trailers, gzip", "trailers;q=1"}) {
		CAPTURE(value);
		H2Client invalid_client{server.port()};
		auto const response = invalid_client.get_with_headers(
			"/te",
			{
				{"te", std::string{value}}
        });
		CHECK(response.status == 0);
		CHECK(response.error_code == NGHTTP2_PROTOCOL_ERROR);
	}
	CHECK(client.get("/te").status == 200);
}
