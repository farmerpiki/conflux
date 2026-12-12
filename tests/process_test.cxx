// Plain TU — not a module unit.
#include <catch2/catch_test_macros.hpp>
#include <cerrno>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

import std;
import conflux.types;
import conflux.process;
import conflux.work;

using conflux::work::sync_wait;
using conflux::work::WorkPool;

TEST_CASE(
	"process: spawn rejects embedded NUL in its image",
	"[process][review-regression]") {
	using namespace conflux::process;
	std::filesystem::path exe{"/bin/true"};
	std::vector<std::string_view> args;
	SpawnOptions options;
	SECTION("executable") {
		exe = std::string{"/bin/true\0ignored", 17};
	}
	SECTION("argument") {
		args.emplace_back("a\0b", 3);
	}
	SECTION("environment") {
		options.extra_env.emplace_back("A=b\0c", 5);
	}
	SECTION("working directory") {
		options.working_dir = std::string{"/tmp\0ignored", 12};
	}
	auto process = spawn(exe, args, options);
	if (process) {
		auto status = process->wait();
		CHECK(status);
	}
	REQUIRE_FALSE(process);
	CHECK(process.error() == std::errc::invalid_argument);
}
namespace {

std::string drain_stdout(
	conflux::process::Process &proc) {
	int const out = proc.take_stdout_fd();
	std::string buf;
	char tmp[256]{};
	for (;;) {
		auto n = ::read(out, tmp, sizeof(tmp));
		if (n <= 0) {
			break;
		}
		buf.append(tmp, static_cast<std::size_t>(n));
	}
	::close(out);
	return buf;
}

} // namespace
TEST_CASE(
	"process: spawn validates clone flags before child setup",
	"[process][review-regression]") {
	for (std::uint64_t const flags:
		 {std::uint64_t{CLONE_VM},
		  std::uint64_t{CLONE_FILES},
		  std::uint64_t{CLONE_FS},
		  std::uint64_t{CLONE_THREAD},
		  std::uint64_t{CLONE_VFORK},
		  std::uint64_t{SIGCHLD},
		  std::uint64_t{CLONE_NEWNS | CLONE_FILES},
		  std::uint64_t{1} << 63U}) {
		auto process = conflux::process::spawn_clone("/bin/true", {}, {}, flags);
		REQUIRE_FALSE(process.has_value());
		CHECK(process.error() == std::errc::invalid_argument);
	}
	auto process = conflux::process::spawn_clone("/bin/true", {}, {}, 0);
	REQUIRE(process.has_value());
	CHECK(process->wait() == 0);
}

TEST_CASE(
	"process: invalid standard descriptors report EBADF",
	"[process][review-regression]") {
	for (int const fd: {-1, -2, -3, std::numeric_limits<int>::max()}) {
		for (std::size_t stream = 0; stream < 3; ++stream) {
			conflux::process::SpawnOptions options;
			auto const streams = std::array{&options.stdin_, &options.stdout_, &options.stderr_};
			*streams[stream] = conflux::process::Stdio::from_fd(fd);
			errno = EBUSY;
			auto process = conflux::process::spawn("/bin/true", {}, options);
			REQUIRE_FALSE(process.has_value());
			CHECK(process.error() == std::errc::bad_file_descriptor);
		}
	}
}

TEST_CASE(
	"process: extreme descriptor mappings do not overflow",
	"[process][review-regression]") {
	for (auto const &mapping: {
			 std::pair{                   STDIN_FILENO, std::numeric_limits<int>::max()},
			 std::pair{std::numeric_limits<int>::max(),                   STDOUT_FILENO}
    }) {
		conflux::process::SpawnOptions options;
		options.fd_map.push_back(mapping);
		auto process = conflux::process::spawn("/bin/true", {}, options);
		REQUIRE_FALSE(process.has_value());
		CHECK(process.error() == std::errc::invalid_argument);
	}
}

TEST_CASE(
	"process: stdio swaps preserve their original sources",
	"[process][review-regression]") {
	std::array<int, 2> first{};
	std::array<int, 2> second{};
	REQUIRE(::pipe2(first.data(), O_CLOEXEC) == 0);
	REQUIRE(::pipe2(second.data(), O_CLOEXEC) == 0);
	auto const pid = ::fork();
	REQUIRE(pid >= 0);
	if (pid == 0) {
		if (::dup2(first[1], STDOUT_FILENO) < 0 || ::dup2(second[1], STDERR_FILENO) < 0) {
			::_exit(1);
		}
		conflux::process::SpawnOptions opts;
		opts.stdout_ = conflux::process::Stdio::from_fd(STDERR_FILENO);
		opts.stderr_ = conflux::process::Stdio::from_fd(STDOUT_FILENO);
		auto process = conflux::process::spawn("/bin/sh", {"-c", "echo out; echo err >&2"}, opts);
		::_exit(process && process->wait() == 0 ? 0 : 1);
	}
	REQUIRE(::close(first[1]) == 0);
	REQUIRE(::close(second[1]) == 0);
	std::array<char, 32> first_output{};
	std::array<char, 32> second_output{};
	auto const first_size = ::read(first[0], first_output.data(), first_output.size());
	auto const second_size = ::read(second[0], second_output.data(), second_output.size());
	REQUIRE(::close(first[0]) == 0);
	REQUIRE(::close(second[0]) == 0);
	int status = 0;
	REQUIRE(::waitpid(pid, &status, 0) == pid);
	REQUIRE(WIFEXITED(status));
	REQUIRE(WEXITSTATUS(status) == 0);
	REQUIRE(first_size >= 0);
	REQUIRE(second_size >= 0);
	CHECK(std::string_view{first_output.data(), static_cast<std::size_t>(first_size)} == "err\n");
	CHECK(std::string_view{second_output.data(), static_cast<std::size_t>(second_size)} == "out\n");
}
TEST_CASE(
	"process: run echo",
	"[process]") {
	auto result = conflux::process::run("/bin/echo", {"hello"});
	REQUIRE(result.has_value());
	CHECK(result->exit_code == 0);
	CHECK(result->stdout_out == "hello\n");
	CHECK(result->stderr_out.empty());
	CHECK(result->stop_reason == conflux::process::RunResult::StopReason::ProcessExited);
}

TEST_CASE(
	"process: run closes unused piped stdin",
	"[process][fresh-review]") {
	auto result = conflux::process::run(
		"/bin/cat",
		{},
		conflux::process::SpawnOptions{.stdin_ = conflux::process::Stdio::piped()},
		conflux::process::RunLimits{.timeout = std::chrono::seconds{1}});
	REQUIRE(result.has_value());
	CHECK(result->exit_code == 0);
	CHECK(result->stop_reason == conflux::process::RunResult::StopReason::ProcessExited);
	CHECK(result->stdout_out.empty());
	CHECK(result->stderr_out.empty());
}

TEST_CASE(
	"process: run reports unavailable child status",
	"[process][review-regression]") {
	bool ignore_signal = true;
	conflux::process::RunLimits limits;
	bool output_limit = false;
	SECTION("ignored SIGCHLD without a deadline") {}
	SECTION("SA_NOCLDWAIT without a deadline") {
		ignore_signal = false;
	}
	SECTION("ignored SIGCHLD with a deadline") {
		limits.timeout = std::chrono::seconds{1};
	}
	SECTION("ignored SIGCHLD after output limit termination") {
		limits.max_combined_output_bytes = 1;
		output_limit = true;
	}
	auto const pid = ::fork();
	REQUIRE(pid >= 0);
	if (pid == 0) {
		if (::alarm(5) != 0) {
			::_exit(3);
		}
		struct sigaction action{};
		action.sa_handler = ignore_signal ? SIG_IGN : SIG_DFL;
		action.sa_flags = ignore_signal ? 0 : SA_NOCLDWAIT;
		if (::sigemptyset(&action.sa_mask) < 0 || ::sigaction(SIGCHLD, &action, nullptr) < 0) {
			::_exit(1);
		}
		auto const result =
			output_limit ? conflux::process::run("/bin/sh", {"-c", "while :; do printf output; done"}, {}, limits) :
						   conflux::process::run("/bin/echo", {"hello"}, {}, limits);
		::_exit(!result && result.error() == std::errc::no_child_process ? 0 : 2);
	}
	int status = 0;
	pid_t waited = 0;
	do {
		waited = ::waitpid(pid, &status, 0);
	} while (waited < 0 && errno == EINTR);
	REQUIRE(waited == pid);
	REQUIRE(WIFEXITED(status));
	CHECK(WEXITSTATUS(status) == 0);
}

TEST_CASE(
	"process: closed standard descriptors preserve spawn errors",
	"[process][review-regression]") {
	unsigned closed = 3;
	bool success = false;
	SECTION("stdin and stdout closed") {}
	SECTION("stdout and stderr closed") {
		closed = 6;
	}
	SECTION("all standard descriptors closed") {
		closed = 7;
	}
	SECTION("successful exec with standard descriptors closed") {
		closed = 7;
		success = true;
	}
	auto const pid = ::fork();
	REQUIRE(pid >= 0);
	if (pid == 0) {
		if (::alarm(5) != 0) {
			::_exit(3);
		}
		for (int fd = 0; fd <= STDERR_FILENO; ++fd) {
			if ((closed & (1U << fd)) != 0 && ::close(fd) < 0) {
				::_exit(1);
			}
		}
		conflux::process::SpawnOptions opts;
		opts.stdin_ = conflux::process::Stdio::null();
		opts.stdout_ = conflux::process::Stdio::null();
		opts.stderr_ = conflux::process::Stdio::null();
		auto process = success ?
						   conflux::process::spawn(
							   "/bin/sh",
							   {"-c", "test -e /proc/self/fd/0 && test -e /proc/self/fd/1 && test -e /proc/self/fd/2"},
							   opts) :
						   conflux::process::spawn("/nonexistent/binary_xyz", {}, opts);
		bool const correct = success ? process && process->wait() == 0 :
									   !process && process.error() == std::errc::no_such_file_or_directory;
		::_exit(correct ? 0 : 2);
	}
	int status = 0;
	pid_t waited = 0;
	do {
		waited = ::waitpid(pid, &status, 0);
	} while (waited < 0 && errno == EINTR);
	REQUIRE(waited == pid);
	REQUIRE(WIFEXITED(status));
	CHECK(WEXITSTATUS(status) == 0);
}
TEST_CASE(
	"process: run exit code",
	"[process]") {
	auto result = conflux::process::run("/bin/sh", {"-c", "exit 42"});
	REQUIRE(result.has_value());
	CHECK(result->exit_code == 42);
}
TEST_CASE(
	"process: run captures stderr",
	"[process]") {
	auto result = conflux::process::run("/bin/sh", {"-c", "echo err >&2"});
	REQUIRE(result.has_value());
	CHECK(result->exit_code == 0);
	CHECK(result->stdout_out.empty());
	CHECK(result->stderr_out == "err\n");
}
TEST_CASE(
	"process: run captures large output",
	"[process]") {
	// Output > pipe buffer (64 KB) to verify poll() deadlock prevention.
	auto result =
		conflux::process::run("/bin/sh", {"-c", "dd if=/dev/zero bs=1024 count=128 2>/dev/null | tr '\\0' 'x'"});
	REQUIRE(result.has_value());
	CHECK(result->exit_code == 0);
	CHECK(result->stdout_out.size() == 128UZ * 1024UZ);
}
TEST_CASE(
	"process: run enforces explicit limits",
	"[process]") {
	SECTION("timeout terminates the process group") {
		auto const started = std::chrono::steady_clock::now();
		auto result = conflux::process::run(
			"/bin/sh",
			{"-c", "sleep 5 &"},
			conflux::process::SpawnOptions{},
			conflux::process::RunLimits{.timeout = std::chrono::milliseconds{100}});
		REQUIRE(result.has_value());
		CHECK(result->stop_reason == conflux::process::RunResult::StopReason::TimedOut);
		CHECK(result->exit_code == 0);
		CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds{2});
	}
	SECTION("timeout still applies after captured streams close") {
		auto const started = std::chrono::steady_clock::now();
		auto result = conflux::process::run(
			"/bin/sh",
			{"-c", "exec >/dev/null 2>&1; sleep 5"},
			conflux::process::SpawnOptions{},
			conflux::process::RunLimits{.timeout = std::chrono::milliseconds{100}});
		REQUIRE(result.has_value());
		CHECK(result->stop_reason == conflux::process::RunResult::StopReason::TimedOut);
		CHECK(result->exit_code == -SIGKILL);
		CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds{2});
	}
	SECTION("combined output cap") {
		auto result = conflux::process::run(
			"/bin/sh",
			{"-c", "while :; do printf stdout; printf stderr >&2; done"},
			conflux::process::SpawnOptions{},
			conflux::process::RunLimits{
				.timeout = std::chrono::seconds{5},
				.max_combined_output_bytes = 4096UZ,
			});
		REQUIRE(result.has_value());
		CHECK(result->stop_reason == conflux::process::RunResult::StopReason::OutputLimitExceeded);
		CHECK(result->exit_code == -SIGKILL);
		CHECK(result->stdout_out.size() + result->stderr_out.size() == 4096UZ);
	}
	SECTION("zero output cap retains no output") {
		auto result = conflux::process::run(
			"/bin/printf",
			{"emitted"},
			conflux::process::SpawnOptions{},
			conflux::process::RunLimits{.max_combined_output_bytes = 0UZ});
		REQUIRE(result.has_value());
		CHECK(result->stop_reason == conflux::process::RunResult::StopReason::OutputLimitExceeded);
		CHECK(result->stdout_out.empty());
		CHECK(result->stderr_out.empty());
	}
	SECTION("negative timeout is rejected") {
		auto result = conflux::process::run(
			"/bin/true",
			{},
			conflux::process::SpawnOptions{},
			conflux::process::RunLimits{.timeout = std::chrono::milliseconds{-1}});
		REQUIRE_FALSE(result.has_value());
		CHECK(result.error() == std::make_error_code(std::errc::invalid_argument));
	}
}
TEST_CASE(
	"process: spawn and wait",
	"[process]") {
	conflux::process::SpawnOptions const opts;
	auto proc = conflux::process::spawn("/bin/sleep", {"0"}, opts);
	REQUIRE(proc.has_value());
	CHECK(proc->pid() > 0);
	auto const code = proc->wait();
	REQUIRE(code.has_value());
	CHECK(code == 0);
}
TEST_CASE(
	"process: spawn non-existent exe fails",
	"[process]") {
	auto proc = conflux::process::spawn("/nonexistent/binary_xyz", {});
	CHECK(!proc.has_value());
}
TEST_CASE(
	"process: working_dir",
	"[process]") {
	conflux::process::SpawnOptions opts;
	opts.working_dir = "/tmp";
	auto result = conflux::process::run("/bin/pwd", {}, opts);
	REQUIRE(result.has_value());
	CHECK(result->exit_code == 0);
	// /tmp might be a symlink; just check it ends with "tmp\n".
	CHECK(result->stdout_out.ends_with("tmp\n"));
}
TEST_CASE(
	"process: env override",
	"[process]") {
	conflux::process::SpawnOptions opts;
	opts.extra_env = {"MY_TEST_VAR=hello"};
	auto result = conflux::process::run("/bin/sh", {"-c", "echo $MY_TEST_VAR"}, opts);
	REQUIRE(result.has_value());
	CHECK(result->stdout_out == "hello\n");
}
TEST_CASE(
	"process: clear_env",
	"[process]") {
	conflux::process::SpawnOptions opts;
	opts.clear_env = true;
	opts.extra_env = {"PATH=/bin:/usr/bin"};
	auto result = conflux::process::run("/bin/sh", {"-c", "echo ${HOME:-unset}"}, opts);
	REQUIRE(result.has_value());
	CHECK(result->stdout_out == "unset\n");
}
TEST_CASE(
	"process: stdin piped",
	"[process]") {
	conflux::process::SpawnOptions opts;
	opts.stdin_ = conflux::process::Stdio::piped();
	auto proc = conflux::process::spawn("/bin/cat", {}, opts);
	REQUIRE(proc.has_value());

	int const in_fd = proc->take_stdin_fd();
	std::string const msg = "test input\n";
	[[maybe_unused]] auto wr1 = ::write(in_fd, msg.data(), msg.size());
	::close(in_fd);

	auto const code = proc->wait();
	REQUIRE(code.has_value());
	CHECK(code == 0);
}
TEST_CASE(
	"process: fd_map",
	"[process]") {
	// Create a pipe, map read-end into child at fd 3, read it back via echo.
	int pipefd[2]{};
	REQUIRE(::pipe2(pipefd, O_CLOEXEC) == 0);

	std::string const msg = "fd_map_test";
	[[maybe_unused]] auto wr2 = ::write(pipefd[1], msg.data(), msg.size());
	::close(pipefd[1]);

	conflux::process::SpawnOptions opts;
	opts.fd_map = {
		{pipefd[0], 3}
    };
	opts.stdout_ = conflux::process::Stdio::piped();
	auto proc = conflux::process::spawn("/bin/sh", {"-c", "cat /proc/self/fd/3"}, opts);
	::close(pipefd[0]); // parent no longer needs read end
	REQUIRE(proc.has_value());

	int const out_fd = proc->take_stdout_fd();
	std::string out;
	char buf[256]{};
	for (;;) {
		auto n = ::read(out_fd, buf, sizeof(buf));
		if (n <= 0) {
			break;
		}
		out.append(buf, static_cast<std::size_t>(n));
	}
	::close(out_fd);
	CHECK(proc->wait() == 0);
	CHECK(out == msg);
}
TEST_CASE(
	"process: fd_map preserves same fd across exec",
	"[process]") {
	int pipefd[2]{};
	REQUIRE(::pipe2(pipefd, O_CLOEXEC) == 0);

	int const child_fd = ::fcntl(pipefd[0], F_DUPFD_CLOEXEC, 10);
	REQUIRE(child_fd >= 10);
	::close(pipefd[0]);

	std::string const msg = "same_fd_map_test";
	[[maybe_unused]] auto wr = ::write(pipefd[1], msg.data(), msg.size());
	::close(pipefd[1]);

	conflux::process::SpawnOptions opts;
	opts.fd_map = {
		{child_fd, child_fd}
    };
	opts.stdout_ = conflux::process::Stdio::piped();
	auto proc = conflux::process::spawn("/bin/sh", {"-c", std::format("cat /proc/self/fd/{}", child_fd)}, opts);
	::close(child_fd);
	REQUIRE(proc.has_value());

	int const out_fd = proc->take_stdout_fd();
	std::string out;
	char buf[256]{};
	for (;;) {
		auto n = ::read(out_fd, buf, sizeof(buf));
		if (n <= 0) {
			break;
		}
		out.append(buf, static_cast<std::size_t>(n));
	}
	::close(out_fd);
	CHECK(proc->wait() == 0);
	CHECK(out == msg);
}

TEST_CASE(
	"process: fd_map preserves cyclic sources with default descriptor cleanup",
	"[process]") {
	int first[2]{};
	int second[2]{};
	REQUIRE(::pipe2(first, O_CLOEXEC) == 0);
	REQUIRE(::pipe2(second, O_CLOEXEC) == 0);
	REQUIRE(::write(first[1], "first", 5) == 5);
	REQUIRE(::write(second[1], "second", 6) == 6);
	::close(first[1]);
	::close(second[1]);

	conflux::process::SpawnOptions opts;
	opts.fd_map = {
		{ first[0], second[0]},
		{second[0],  first[0]}
    };
	opts.stdout_ = conflux::process::Stdio::piped();
	auto proc = conflux::process::spawn(
		"/bin/sh",
		{"-c", std::format("cat /proc/self/fd/{}; cat /proc/self/fd/{}", first[0], second[0])},
		opts);
	::close(first[0]);
	::close(second[0]);
	REQUIRE(proc.has_value());

	auto const out = drain_stdout(*proc);
	CHECK(proc->wait() == 0);
	CHECK(out == "secondfirst");
}
TEST_CASE(
	"process: try_wait returns std::nullopt while running",
	"[process]") {
	auto proc = conflux::process::spawn("/bin/sleep", {"5"});
	REQUIRE(proc.has_value());
	auto r = proc->try_wait();
	REQUIRE(r.has_value());
	CHECK_FALSE(r->has_value());
	proc->terminate();
	auto const _ = proc->wait();
}

TEST_CASE(
	"process: waits distinguish externally reaped children from running processes",
	"[process][review-regression]") {
	auto proc = conflux::process::spawn("/bin/true", {});
	REQUIRE(proc.has_value());
	int status = 0;
	pid_t waited = 0;
	do {
		waited = ::waitpid(proc->pid(), &status, 0);
	} while (waited < 0 && errno == EINTR);
	REQUIRE(waited == proc->pid());
	SECTION("nonblocking wait") {
		auto const result = proc->try_wait();
		REQUIRE_FALSE(result.has_value());
		CHECK(result.error() == std::errc::no_child_process);
		CHECK(proc->pid() == -1);
	}
	SECTION("blocking wait") {
		auto const result = proc->wait();
		REQUIRE_FALSE(result.has_value());
		CHECK(result.error() == std::errc::no_child_process);
		CHECK(proc->pid() == -1);
	}
	SECTION("work pool wait") {
		WorkPool pool;
		auto const result = sync_wait(conflux::process::async_wait_in(pool, std::move(*proc)));
		REQUIRE_FALSE(result.has_value());
		CHECK(result.error() == std::errc::no_child_process);
	}
}
TEST_CASE(
	"process: new_session",
	"[process]") {
	conflux::process::SpawnOptions opts;
	opts.new_session = true;
	auto result = conflux::process::run("/bin/sh", {"-c", "echo $SHLVL"}, opts);
	REQUIRE(result.has_value());
	CHECK(result->exit_code == 0);
}
TEST_CASE(
	"process: async_run_in uses work pool",
	"[process]") {
	WorkPool pool;
	auto result = sync_wait(
		conflux::process::async_run_in(
			pool,
			"/bin/echo",
			{"hello from pool"},
			conflux::process::SpawnOptions{},
			conflux::process::RunLimits{
				.timeout = std::chrono::seconds{1},
				.max_combined_output_bytes = 1024UZ,
			}));
	REQUIRE(result.has_value());
	CHECK(result->exit_code == 0);
	CHECK(result->stdout_out == "hello from pool\n");
	CHECK(result->stderr_out.empty());
	CHECK(result->stop_reason == conflux::process::RunResult::StopReason::ProcessExited);
}
TEST_CASE(
	"process: async_spawn_in and async_wait_in use work pool",
	"[process]") {
	WorkPool pool;
	auto proc = sync_wait(conflux::process::async_spawn_in(pool, "/bin/sleep", {"0"}));
	REQUIRE(proc.has_value());
	CHECK(proc->pid() > 0);
	CHECK(sync_wait(conflux::process::async_wait_in(pool, std::move(*proc))) == 0);
}
TEST_CASE(
	"process: pid returns positive for live process",
	"[process]") {
	auto proc = conflux::process::spawn("/bin/sleep", {"10"});
	REQUIRE(proc.has_value());
	CHECK(proc->pid() > 0);
	proc->kill_process();
	auto const _ = proc->wait();
}
TEST_CASE(
	"process: terminate sends SIGTERM, wait returns negative",
	"[process]") {
	auto proc = conflux::process::spawn("/bin/sleep", {"10"});
	REQUIRE(proc.has_value());
	proc->terminate();
	auto const exit_code = proc->wait();
	REQUIRE(exit_code.has_value());
	CHECK(exit_code == -SIGTERM);
}
TEST_CASE(
	"process: kill_process sends SIGKILL, wait returns negative",
	"[process]") {
	auto proc = conflux::process::spawn("/bin/sleep", {"10"});
	REQUIRE(proc.has_value());
	proc->kill_process();
	auto const exit_code = proc->wait();
	REQUIRE(exit_code.has_value());
	CHECK(exit_code == -SIGKILL);
}
TEST_CASE(
	"process: stdin piped writes reach child stdout",
	"[process]") {
	conflux::process::SpawnOptions opts;
	opts.stdin_ = conflux::process::Stdio::piped();
	opts.stdout_ = conflux::process::Stdio::piped();
	auto proc = conflux::process::spawn("/bin/cat", {}, opts);
	REQUIRE(proc.has_value());

	int const in_fd = proc->take_stdin_fd();
	int const out_fd = proc->take_stdout_fd();

	std::string const msg = "hello from parent";
	[[maybe_unused]] auto wr = ::write(in_fd, msg.data(), msg.size());
	::close(in_fd);

	std::string out;
	char buf[256]{};
	for (;;) {
		auto n = ::read(out_fd, buf, sizeof(buf));
		if (n <= 0) {
			break;
		}
		out.append(buf, static_cast<std::size_t>(n));
	}
	::close(out_fd);
	CHECK(proc->wait() == 0);
	CHECK(out == msg);
}
TEST_CASE(
	"process: detach leaves zombie reaped by OS",
	"[process]") {
	auto proc = conflux::process::spawn("/bin/true", {});
	REQUIRE(proc.has_value());
	pid_t const pid = proc->pid();
	CHECK(pid > 0);
	proc->detach();
	CHECK(proc->pid() == -1);
	// Reap the now-detached zombie so the process table is clean.
	::waitpid(pid, nullptr, 0);
}
TEST_CASE(
	"process: close_other_fds=true prevents fd inheritance",
	"[process]") {
	// Open /dev/null then dup to a high fd number (>= 100) without O_CLOEXEC
	// so it would normally survive exec if not explicitly closed.
	int const base = ::open("/dev/null", O_RDONLY);
	REQUIRE(base >= 0);
	int const high = ::fcntl(base, F_DUPFD, 100);
	::close(base);
	REQUIRE(high >= 100);

	conflux::process::SpawnOptions opts;
	opts.stdout_ = conflux::process::Stdio::piped();
	// close_other_fds defaults to true — child must not inherit high fd.
	auto proc = conflux::process::spawn(
		"/bin/sh",
		{"-c", std::format("test -e /proc/self/fd/{} && echo open || echo closed", high)},
		opts);
	REQUIRE(proc.has_value());
	std::string const out = drain_stdout(*proc);
	::close(high);
	CHECK(proc->wait() == 0);
	CHECK(out == "closed\n");
}
TEST_CASE(
	"process: close_other_fds=false allows fd inheritance",
	"[process]") {
	int const base = ::open("/dev/null", O_RDONLY);
	REQUIRE(base >= 0);
	int const high = ::fcntl(base, F_DUPFD, 100);
	::close(base);
	REQUIRE(high >= 100);

	conflux::process::SpawnOptions opts;
	opts.stdout_ = conflux::process::Stdio::piped();
	opts.close_other_fds = false;
	auto proc = conflux::process::spawn(
		"/bin/sh",
		{"-c", std::format("test -e /proc/self/fd/{} && echo open || echo closed", high)},
		opts);
	REQUIRE(proc.has_value());
	std::string const out = drain_stdout(*proc);
	::close(high);
	CHECK(proc->wait() == 0);
	CHECK(out == "open\n");
}
