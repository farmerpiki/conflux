// Plain TU - not a module unit. std::thread lambda -> module TU-local rule.
#include <catch2/catch_test_macros.hpp>
#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <liburing.h>
#include <unistd.h>

import std;
import conflux.types;
import conflux.file_io.pipe_pool;
import conflux.file_io.reader;
import conflux.file_io.driver;

using conflux::uring::CompletionTable;
using conflux::uring::FileHandle;

namespace {

[[nodiscard]] std::string temp_file_root() {
	if (char const *env = std::getenv("CONFLUX_FILE_IO_TMPDIR"); env != nullptr && env[0] != '\0') {
		return std::string{env};
	}
	return "/tmp";
}

constexpr std::uint64_t pack_ud(
	std::uint32_t slot,
	std::uint32_t gen) noexcept {
	return (static_cast<std::uint64_t>(gen) << 32U) | slot;
}

struct RingFixture {
	::io_uring ring{};
	CompletionTable completions{};
	conflux::file_io::FileReader reader;
	bool ring_ok{false};
	RingFixture()
		: reader{&ring, &completions, [](std::uint32_t slot, std::uint32_t gen) noexcept {
					 return pack_ud(slot, gen);
				 }} {}
	static std::unique_ptr<RingFixture> make(
		unsigned entries = 64) {
		auto fx = std::make_unique<RingFixture>();
		if (::io_uring_queue_init(entries, &fx->ring, 0) < 0) {
			return {};
		}
		fx->ring_ok = true;
		return fx;
	}
	~RingFixture() {
		if (ring_ok) {
			::io_uring_queue_exit(&ring);
		}
	}
	RingFixture(RingFixture const &) = delete;
	RingFixture &operator =(RingFixture const &) = delete;
	RingFixture(RingFixture &&) = delete;
	RingFixture &operator =(RingFixture &&) = delete;
};

std::unique_ptr<RingFixture> require_ring_fixture() {
	auto fx = RingFixture::make();
	INFO("conflux requires a host that permits io_uring_queue_init");
	REQUIRE(fx != nullptr);
	return fx;
}

struct TempFile {
	std::string path;
	int fd{-1};
	static TempFile create(
		std::string_view content = {}) {
		TempFile t;
		t.path = std::format("{}/conflux_file_io_test_XXXXXX", temp_file_root());
		t.fd = ::mkstemp(t.path.data());
		REQUIRE(t.fd >= 0);
		if (!content.empty()) {
			ssize_t const w = ::write(t.fd, content.data(), content.size());
			REQUIRE(w == static_cast<ssize_t>(content.size()));
		}
		return t;
	}
	~TempFile() {
		if (fd >= 0) {
			::close(fd);
		}
		if (!path.empty()) {
			::unlink(path.c_str());
		}
	}
	TempFile() = default;
	TempFile(TempFile const &) = delete;
	TempFile &operator =(TempFile const &) = delete;
	TempFile(
		TempFile &&o) noexcept
		: path{std::move(o.path)}
		, fd{std::exchange(o.fd, -1)} {}
	TempFile &operator =(TempFile &&) = delete;
};

struct PipeGuard {
	int fds[4];
	~PipeGuard() {
		for (int const fd: fds) {
			if (fd >= 0) {
				::close(fd);
			}
		}
	}
};

void dispatch_splice_completions(
	RingFixture &fx,
	unsigned count,
	bool reverse = false) {
	REQUIRE(::io_uring_sq_ready(&fx.ring) == count);
	REQUIRE(::io_uring_submit(&fx.ring) == static_cast<int>(count));
	struct Completed {
		std::uint64_t user_data;
		int res;
		unsigned flags;
	};
	std::array<Completed, 2> completed{};
	for (unsigned i = 0; i < count; ++i) {
		io_uring_cqe *cqe = nullptr;
		__kernel_timespec timeout{.tv_sec = 5, .tv_nsec = 0};
		REQUIRE(::io_uring_wait_cqe_timeout(&fx.ring, &cqe, &timeout) == 0);
		completed[i] = Completed{.user_data = cqe->user_data, .res = cqe->res, .flags = cqe->flags};
		::io_uring_cqe_seen(&fx.ring, cqe);
	}
	for (unsigned i = 0; i < count; ++i) {
		auto const &cqe = completed[reverse ? count - i - 1 : i];
		auto const [slot, gen] = conflux::file_io::DefaultUdDecoder{}(cqe.user_data);
		fx.completions.dispatch(slot, gen, cqe.res, conflux::uring::CqeFlags{cqe.flags});
	}
}

} // namespace

TEST_CASE(
	"file_io: splice_to_fd streams file into external pipe",
	"[file_io][uring]") {
	auto fx = require_ring_fixture();

	conflux::file_io::PipePool pipes{2};
	auto pipe = pipes.try_acquire();
	REQUIRE(pipe.has_value());

	std::string const content(8UL * 1024, 'S');
	auto tf = TempFile::create(content);

	int sink_pipe[2] = {-1, -1};
	REQUIRE(::pipe2(sink_pipe, O_CLOEXEC) == 0);
	::fcntl(sink_pipe[1], F_SETPIPE_SZ, 1 << 20);

	FileHandle const handle = conflux::file_io::block_on(
		fx->reader,
		fx->reader.async_open(AT_FDCWD, tf.path, O_RDONLY | O_CLOEXEC),
		std::chrono::seconds{5});
	REQUIRE(handle.valid());

	std::size_t const delivered = conflux::file_io::block_on(
		fx->reader,
		fx->reader.splice_to_fd(handle, 0, content.size() + 1, sink_pipe[1], std::move(*pipe)),
		std::chrono::seconds{5});
	CHECK(delivered == content.size());

	std::string drained(content.size(), '\0');
	std::size_t off = 0;
	while (off < drained.size()) {
		ssize_t const n = ::read(sink_pipe[0], drained.data() + off, drained.size() - off);
		if (n <= 0) {
			break;
		}
		off += static_cast<std::size_t>(n);
	}
	::close(sink_pipe[0]);
	::close(sink_pipe[1]);
	CHECK(off == content.size());
	CHECK(drained == content);
}

TEST_CASE(
	"file_io: failed splices cannot contaminate a reused pipe",
	"[file_io][uring][review-regression]") {
	conflux::file_io::PipePool pool{1};
	auto fx = require_ring_fixture();
	auto pipe = pool.try_acquire();
	REQUIRE(pipe.has_value());
	int sink[2]{-1, -1};
	REQUIRE(::pipe2(sink, O_CLOEXEC | O_NONBLOCK) == 0);
	PipeGuard const guard{sink[0], sink[1], -1, -1};
	int const capacity = ::fcntl(sink[1], F_GETPIPE_SZ);
	REQUIRE(capacity > 0);
	std::string filled(static_cast<std::size_t>(capacity), 'X');
	REQUIRE(::write(sink[1], filled.data(), filled.size()) == capacity);
	auto first = TempFile::create(std::string(4096, 'S'));
	int const first_fd = ::dup(first.fd);
	REQUIRE(first_fd >= 0);
	auto const first_handle = FileHandle::from_fd(first_fd);
	auto task = fx->reader.splice_to_fd(first_handle, 0, 4096, sink[1], std::move(*pipe));
	dispatch_splice_completions(*fx, 2, true);
	try {
		auto const _ = conflux::file_io::block_on(fx->reader, std::move(task), std::chrono::seconds{5});
		FAIL("full destination must reject the transfer");
	} catch (conflux::IoError const &error) { CHECK(error.errnum() == EAGAIN); }
	CHECK(pool.available() == 1);
	pipe = pool.try_acquire();
	REQUIRE(pipe.has_value());
	REQUIRE(::read(sink[0], filled.data(), filled.size()) == capacity);
	std::string const content(4096, 'P');
	auto second = TempFile::create(content);
	int const second_fd = ::dup(second.fd);
	REQUIRE(second_fd >= 0);
	auto const second_handle = FileHandle::from_fd(second_fd);
	CHECK(
		conflux::file_io::block_on(
			fx->reader,
			fx->reader.splice_to_fd(second_handle, 0, content.size(), sink[1], std::move(*pipe)),
			std::chrono::seconds{5})
		== content.size());
	std::string output(content.size(), '\0');
	REQUIRE(::read(sink[0], output.data(), output.size()) == static_cast<ssize_t>(output.size()));
	CHECK(output == content);
}

TEST_CASE(
	"file_io: partial splices drain buffered data before advancing input",
	"[file_io][uring][review-regression]") {
	conflux::file_io::PipePool pool{1};
	auto fx = require_ring_fixture();
	auto pipe = pool.try_acquire();
	REQUIRE(pipe.has_value());
	constexpr std::size_t page = 4096;
	REQUIRE(::fcntl(pipe->write_fd(), F_SETPIPE_SZ, 2 * page) == 2 * page);
	int sink[2]{-1, -1};
	REQUIRE(::pipe2(sink, O_CLOEXEC | O_NONBLOCK) == 0);
	PipeGuard const guard{sink[0], sink[1], -1, -1};
	REQUIRE(::fcntl(sink[1], F_SETPIPE_SZ, 2 * page) == 2 * page);
	std::string const prefix(page, 'X');
	REQUIRE(::write(sink[1], prefix.data(), prefix.size()) == page);
	std::string const content = std::string(page, 'A') + std::string(page, 'B') + std::string(page, 'C');
	auto file = TempFile::create(content);
	int const fd = ::dup(file.fd);
	REQUIRE(fd >= 0);
	auto const handle = FileHandle::from_fd(fd);
	auto task = fx->reader.splice_to_fd(handle, 0, content.size() + 1, sink[1], std::move(*pipe));
	dispatch_splice_completions(*fx, 2, true);
	std::string output(2 * page, '\0');
	REQUIRE(::read(sink[0], output.data(), output.size()) == static_cast<ssize_t>(output.size()));
	CHECK(output == prefix + std::string(page, 'A'));
	dispatch_splice_completions(*fx, 1);
	output.resize(page);
	REQUIRE(::read(sink[0], output.data(), output.size()) == page);
	CHECK(output == std::string(page, 'B'));
	dispatch_splice_completions(*fx, 2);
	CHECK(conflux::file_io::block_on(fx->reader, std::move(task), std::chrono::seconds{5}) == content.size());
	REQUIRE(::read(sink[0], output.data(), output.size()) == page);
	CHECK(output == std::string(page, 'C'));
	CHECK(pool.available() == 1);
}

TEST_CASE(
	"file_io: splice_to_fd leaves the SQ unchanged without room for its pair",
	"[file_io][uring]") {
	auto fx = RingFixture::make(4);
	if (!fx) {
		SKIP("io_uring init failed");
	}

	conflux::file_io::PipePool pipes{1};
	auto pipe = pipes.try_acquire();
	REQUIRE(pipe.has_value());
	auto tf = TempFile::create("payload");
	int const file_fd = ::dup(tf.fd);
	REQUIRE(file_fd >= 0);
	FileHandle const handle = FileHandle::from_fd(file_fd);

	while (::io_uring_sq_space_left(&fx->ring) > 1) {
		auto *sqe = ::io_uring_get_sqe(&fx->ring);
		REQUIRE(sqe != nullptr);
		::io_uring_prep_nop(sqe);
	}
	auto const ready_before = ::io_uring_sq_ready(&fx->ring);
	[[maybe_unused]] auto task = fx->reader.splice_to_fd(handle, 0, 7, STDOUT_FILENO, std::move(*pipe));
	CHECK(::io_uring_sq_ready(&fx->ring) == ready_before);
}
TEST_CASE(
	"file_io: PipePool acquire/release recycles pairs",
	"[file_io][unit]") {
	conflux::file_io::PipePool pool{3};
	CHECK(pool.capacity() == 3);
	CHECK(pool.available() == 3);

	auto a = pool.try_acquire();
	auto b = pool.try_acquire();
	auto c = pool.try_acquire();
	auto d = pool.try_acquire();
	REQUIRE(a.has_value());
	REQUIRE(b.has_value());
	REQUIRE(c.has_value());
	CHECK_FALSE(d.has_value());
	CHECK(a->read_fd() >= 0);
	CHECK(a->write_fd() >= 0);
	CHECK(a->capacity() > 0);

	a.reset();
	CHECK(pool.available() == 1);
}
TEST_CASE(
	"file_io: async_tee copies data between pipes",
	"[file_io][async]") {
	auto fx = RingFixture::make();
	if (!fx) {
		SKIP("io_uring init failed");
	}

	int src_pipe[2] = {-1, -1};
	int dst_pipe[2] = {-1, -1};
	if (::pipe2(src_pipe, O_CLOEXEC) < 0 || ::pipe2(dst_pipe, O_CLOEXEC) < 0) {
		if (src_pipe[0] >= 0) {
			::close(src_pipe[0]);
			::close(src_pipe[1]);
		}
		SKIP("pipe2 failed");
	}
	PipeGuard const guard{src_pipe[0], src_pipe[1], dst_pipe[0], dst_pipe[1]};
	std::string const payload(64, 'T');
	ssize_t const written = ::write(src_pipe[1], payload.data(), payload.size());
	REQUIRE(written == static_cast<ssize_t>(payload.size()));

	std::size_t got = 0;
	bool ok = false;
	int err = 0;
	try {
		got = conflux::file_io::block_on(
			fx->reader,
			fx->reader.async_tee(src_pipe[0], dst_pipe[1], payload.size()),
			std::chrono::seconds{5});
		ok = true;
	} catch (std::system_error const &se) { err = se.code().value(); } catch (...) {
	}

	bool const passed = ok || err == EINVAL || err == ENOSYS;
	CHECK(passed);
	if (ok) {
		CHECK(got == payload.size());
		std::string dst_buf(payload.size(), '\0');
		ssize_t const n = ::read(dst_pipe[0], dst_buf.data(), dst_buf.size());
		CHECK(n == static_cast<ssize_t>(payload.size()));
		CHECK(dst_buf == payload);
	}
}
TEST_CASE(
	"file_io: async_pipe creates a functional pipe",
	"[file_io][async]") {
	auto fx = RingFixture::make();
	if (!fx) {
		SKIP("io_uring init failed");
	}

	std::pair<int, int> fds{-1, -1};
	bool ok = false;
	int err = 0;
	try {
#if defined(__clang__) || defined(__GNUC__)
	#pragma GCC diagnostic push
	#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif
		fds = conflux::file_io::block_on(fx->reader, fx->reader.async_pipe(O_CLOEXEC), std::chrono::seconds{5});
#if defined(__clang__) || defined(__GNUC__)
	#pragma GCC diagnostic pop
#endif
		ok = true;
	} catch (std::system_error const &se) { err = se.code().value(); } catch (...) {
	}

	bool const passed = ok || err == EINVAL || err == ENOSYS;
	CHECK(passed);
	if (ok) {
		CHECK(fds.first >= 0);
		CHECK(fds.second >= 0);
		std::string const msg = "ping";
		ssize_t const w = ::write(fds.second, msg.data(), msg.size());
		CHECK(w == static_cast<ssize_t>(msg.size()));
		std::array<char, 8> buf{};
		ssize_t const n = ::read(fds.first, buf.data(), buf.size());
		CHECK(n == static_cast<ssize_t>(msg.size()));
		CHECK(std::string_view{buf.data(), static_cast<std::size_t>(n)} == msg);
		::close(fds.first);
		::close(fds.second);
	}
}
