// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables)
module;
// NOLINTEND(cppcoreguidelines-avoid-non-const-global-variables)
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables)
export module conflux.process;
import std;
import conflux.types;
import conflux.work;
// NOLINTEND(cppcoreguidelines-avoid-non-const-global-variables)

namespace conflux::process {

using conflux::work::async_run_on;

// ---------------------------------------------------------------------------
// Stdio — describes how stdin/stdout/stderr is connected in the child process.
// ---------------------------------------------------------------------------

export struct Stdio {
	// NOLINTNEXTLINE(performance-enum-size)
	enum class Kind : std::uint8_t {
		Inherit,
		Piped,
		Null,
		Fd,
	} kind{Kind::Inherit};
	int fd{-1};
	[[nodiscard]] static Stdio inherit() noexcept { return {.kind = Kind::Inherit}; }
	[[nodiscard]] static Stdio piped() noexcept { return {.kind = Kind::Piped}; }
	[[nodiscard]] static Stdio null() noexcept { return {.kind = Kind::Null}; }
	[[nodiscard]] static Stdio from_fd(
		int f) noexcept {
		return {.kind = Kind::Fd, .fd = f};
	}
};
// ---------------------------------------------------------------------------
// SpawnOptions
// ---------------------------------------------------------------------------

export struct SpawnOptions {
	std::filesystem::path working_dir{};
	std::vector<std::string> extra_env{}; // "KEY=VALUE" entries; add or override
	bool clear_env{false};
	Stdio stdin_{Stdio::inherit()};
	Stdio stdout_{Stdio::inherit()};
	Stdio stderr_{Stdio::inherit()};
	bool new_session{false}; // setsid() in child
	bool close_other_fds{true}; // close_range(3, ~0U, 0) after fd_map
	int dup3_flags{0}; // flags passed to dup3() (e.g. O_CLOEXEC)
	// Extra fd mappings: {parent_fd, child_fd}. Applied after stdio, before close_range.
	// close_range will close parent_fd originals if close_other_fds=true.
	std::vector<std::pair<int, int>> fd_map{};
	// Called in child after fd setup but before exec. Must use only async-signal-safe
	// functions (setrlimit, setsockopt, etc.). Not called if null.
	void (*pre_exec_fn)() = nullptr;
};
// ---------------------------------------------------------------------------
// Process
// ---------------------------------------------------------------------------

export class Process {
	pid_t pid_{-1};
	int stdin_fd_{-1};
	int stdout_fd_{-1};
	int stderr_fd_{-1};
	void close_pipes() noexcept {
		if (stdin_fd_ >= 0) {
			::close(stdin_fd_);
			stdin_fd_ = -1;
		}
		if (stdout_fd_ >= 0) {
			::close(stdout_fd_);
			stdout_fd_ = -1;
		}
		if (stderr_fd_ >= 0) {
			::close(stderr_fd_);
			stderr_fd_ = -1;
		}
	}

public:
	Process() = default;
	Process(
		pid_t pid,
		int in_fd,
		int out_fd,
		int err_fd) noexcept
		: pid_{pid}
		, stdin_fd_{in_fd}
		, stdout_fd_{out_fd}
		, stderr_fd_{err_fd} {}
	Process(
		Process &&o) noexcept
		: pid_{std::exchange(o.pid_, -1)}
		, stdin_fd_{std::exchange(o.stdin_fd_, -1)}
		, stdout_fd_{std::exchange(o.stdout_fd_, -1)}
		, stderr_fd_{std::exchange(o.stderr_fd_, -1)} {}
	Process &operator =(
		Process &&o) noexcept {
		if (this != &o) {
			close_pipes();
			pid_ = std::exchange(o.pid_, -1);
			stdin_fd_ = std::exchange(o.stdin_fd_, -1);
			stdout_fd_ = std::exchange(o.stdout_fd_, -1);
			stderr_fd_ = std::exchange(o.stderr_fd_, -1);
		}
		return *this;
	}
	Process(Process const &) = delete;
	Process &operator =(Process const &) = delete;
	// Destructor closes pipe fds.  Does NOT wait() — zombie reaping is caller's job.
	~Process() { close_pipes(); }
	[[nodiscard]] pid_t pid() const noexcept { return pid_; }
	std::expected<int, std::error_code> wait() noexcept {
		if (pid_ < 0) {
			return std::unexpected{std::make_error_code(std::errc::no_child_process)};
		}
		int status = 0;
		pid_t r = 0;
		do {
			r = ::waitpid(pid_, &status, 0);
		} while (r < 0 && errno == EINTR);
		if (r < 0) {
			auto const error = std::error_code{errno, std::system_category()};
			if (errno == ECHILD) {
				pid_ = -1;
			}
			return std::unexpected{error};
		}
		pid_ = -1;
		if (WIFEXITED(status)) {
			return WEXITSTATUS(status);
		}
		if (WIFSIGNALED(status)) {
			return -WTERMSIG(status);
		}
		return -1;
	}
	[[nodiscard]] std::expected<std::optional<int>, std::error_code> try_wait() noexcept {
		if (pid_ < 0) {
			return std::unexpected{std::make_error_code(std::errc::no_child_process)};
		}
		int status = 0;
		pid_t r = 0;
		do {
			r = ::waitpid(pid_, &status, WNOHANG);
		} while (r < 0 && errno == EINTR);
		if (r == 0) {
			return std::nullopt;
		}
		if (r < 0) {
			auto const error = std::error_code{errno, std::system_category()};
			if (errno == ECHILD) {
				pid_ = -1;
			}
			return std::unexpected{error};
		}
		pid_ = -1;
		if (WIFEXITED(status)) {
			return WEXITSTATUS(status);
		}
		if (WIFSIGNALED(status)) {
			return -WTERMSIG(status);
		}
		return -1;
	}
	void send_signal(
		int sig) const noexcept {
		if (pid_ > 0) {
			::kill(pid_, sig);
		}
	}
	void terminate() const noexcept { send_signal(SIGTERM); }
	void kill_process() const noexcept { send_signal(SIGKILL); }
	// Detach: caller takes responsibility for reaping the zombie.
	void detach() noexcept { pid_ = -1; }
	[[nodiscard]] int stdin_fd() const noexcept { return stdin_fd_; }
	[[nodiscard]] int stdout_fd() const noexcept { return stdout_fd_; }
	[[nodiscard]] int stderr_fd() const noexcept { return stderr_fd_; }
	// Transfer ownership — caller must ::close() the returned fd.
	int take_stdin_fd() noexcept { return std::exchange(stdin_fd_, -1); }
	int take_stdout_fd() noexcept { return std::exchange(stdout_fd_, -1); }
	int take_stderr_fd() noexcept { return std::exchange(stderr_fd_, -1); }
};
export struct RunLimits {
	std::optional<std::chrono::milliseconds> timeout{};
	std::optional<std::size_t> max_combined_output_bytes{};
};
export struct RunResult {
	enum class StopReason : std::uint8_t {
		ProcessExited,
		TimedOut,
		OutputLimitExceeded,
	};

	int exit_code{};
	std::string stdout_out{};
	std::string stderr_out{};
	StopReason stop_reason{StopReason::ProcessExited};
};
// ---------------------------------------------------------------------------
// Internal helpers
// ---------------------------------------------------------------------------

namespace detail {

class OwnedFd {
	int fd_{-1};

public:
	OwnedFd() noexcept = default;
	explicit OwnedFd(
		int fd) noexcept
		: fd_{fd} {}
	OwnedFd(OwnedFd const &) = delete;
	OwnedFd &operator =(OwnedFd const &) = delete;
	OwnedFd(
		OwnedFd &&other) noexcept
		: fd_{std::exchange(other.fd_, -1)} {}
	OwnedFd &operator =(
		OwnedFd &&other) noexcept {
		if (this != &other) {
			reset(std::exchange(other.fd_, -1));
		}
		return *this;
	}
	~OwnedFd() noexcept { reset(); }

	[[nodiscard]] int get() const noexcept { return fd_; }
	[[nodiscard]] int release() noexcept { return std::exchange(fd_, -1); }
	[[nodiscard]] explicit operator bool() const noexcept { return fd_ >= 0; }
	void reset(
		int fd = -1) noexcept {
		if (fd_ >= 0) {
			auto const _ = ::close(fd_);
		}
		fd_ = fd;
	}
};

struct ChildFdMapEntry {
	OwnedFd source{};
	int destination{-1};
};

struct ChildFdMapPlan {
	std::vector<ChildFdMapEntry> entries{};
	std::vector<int> preserved{};
	std::error_code error{};
};

} // namespace detail

namespace {

using detail::ChildFdMapEntry;
using detail::ChildFdMapPlan;
using detail::OwnedFd;

// Build envp from environ (unless clear_env) + extra_env overrides.
std::vector<std::string> build_env(
	std::vector<std::string> const &extra_env,
	bool clear_env) {
	std::vector<std::string> env_strs;
	if (!clear_env) {
		// NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic)
		for (char *const *e = environ; *e != nullptr; ++e) {
			env_strs.emplace_back(*e);
		}
		// NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)
	}
	for (auto const &entry: extra_env) {
		// Strip any existing entry with the same KEY= prefix.
		auto const eq_pos = entry.find('=');
		if (eq_pos == std::string::npos) {
			continue;
		}
		std::string_view key{entry.data(), eq_pos + 1}; // includes '='
		std::erase_if(env_strs, [&](std::string const &s) { return std::string_view{s}.substr(0, key.size()) == key; });
		env_strs.push_back(entry);
	}
	return env_strs;
}

struct PreparedSpawnImage {
	std::vector<std::string> arg_strs{};
	std::vector<char *> argv_ptrs{};
	std::vector<std::string> env_strs{};
	std::vector<char *> envp_ptrs{};
};

[[nodiscard]] PreparedSpawnImage prepare_spawn_image(
	std::filesystem::path const &exe,
	std::vector<std::string_view> const &args,
	SpawnOptions const &opts) {
	PreparedSpawnImage image;
	image.arg_strs.reserve(args.size() + 1);
	image.arg_strs.emplace_back(exe.string());
	std::ranges::transform(args, std::back_inserter(image.arg_strs), [](std::string_view arg) {
		return std::string{arg};
	});

	image.argv_ptrs.reserve(image.arg_strs.size() + 1);
	std::ranges::transform(image.arg_strs, std::back_inserter(image.argv_ptrs), [](std::string &s) {
		return s.data();
	});
	image.argv_ptrs.push_back(nullptr);

	image.env_strs = build_env(opts.extra_env, opts.clear_env);
	image.envp_ptrs.reserve(image.env_strs.size() + 1);
	std::ranges::transform(image.env_strs, std::back_inserter(image.envp_ptrs), [](std::string &s) {
		return s.data();
	});
	image.envp_ptrs.push_back(nullptr);
	return image;
}
// Prepare stdio fd for child: returns the fd to dup3 into 0/1/2, or -1 for inherit, or -2 for /dev/null.
// pipe_fds: if kind==Piped, filled with pipe2(); returns pipe_fds[read_end] for stdin, [write_end] for out/err.
// parent_fd: set to the parent's end of the pipe.
using PipeFds = std::array<OwnedFd, 2>;

struct SpawnStdioPlan {
	PipeFds in_pipe{};
	PipeFds out_pipe{};
	PipeFds err_pipe{};
	std::array<OwnedFd, 3> preserved_sources{};
	int parent_in{-1};
	int parent_out{-1};
	int parent_err{-1};
	int child_in{-1};
	int child_out{-1};
	int child_err{-1};
	std::error_code error{};
};

int setup_stdio(
	Stdio const &s,
	bool is_stdin,
	PipeFds &pipe_fds,
	int &parent_fd) {
	switch (s.kind) {
	case Stdio::Kind::Inherit: return -1;
	case Stdio::Kind::Null   : return -2;
	case Stdio::Kind::Fd     : return s.fd;
	case Stdio::Kind::Piped:
		std::array<int, 2> raw_pipe{-1, -1};
		if (::pipe2(raw_pipe.data(), O_CLOEXEC) < 0) {
			return -3;
		}
		pipe_fds[0].reset(raw_pipe[0]);
		pipe_fds[1].reset(raw_pipe[1]);
		if (is_stdin) {
			parent_fd = pipe_fds[1].get();
			return pipe_fds[0].get();
		}
		parent_fd = pipe_fds[0].get();
		return pipe_fds[1].get();
	}
	return -1;
}

void close_stdio_pipes(
	PipeFds &in_pipe,
	PipeFds &out_pipe,
	PipeFds &err_pipe) noexcept {
	for (auto *pipe: {&in_pipe, &out_pipe, &err_pipe}) {
		pipe->front().reset();
		pipe->back().reset();
	}
}

[[nodiscard]] SpawnStdioPlan prepare_spawn_stdio(
	SpawnOptions const &opts) {
	SpawnStdioPlan stdio;
	for (auto const &stream: {opts.stdin_, opts.stdout_, opts.stderr_}) {
		if (stream.kind == Stdio::Kind::Fd) {
			if (stream.fd < 0) {
				stdio.error = std::make_error_code(std::errc::bad_file_descriptor);
				return stdio;
			}
			if (::fcntl(stream.fd, F_GETFD) < 0) {
				stdio.error = std::error_code{errno, std::system_category()};
				return stdio;
			}
		}
	}
	stdio.child_in = setup_stdio(opts.stdin_, true, stdio.in_pipe, stdio.parent_in);
	stdio.child_out = setup_stdio(opts.stdout_, false, stdio.out_pipe, stdio.parent_out);
	stdio.child_err = setup_stdio(opts.stderr_, false, stdio.err_pipe, stdio.parent_err);

	if (stdio.child_in == -3 || stdio.child_out == -3 || stdio.child_err == -3) {
		auto const err = errno;
		close_stdio_pipes(stdio.in_pipe, stdio.out_pipe, stdio.err_pipe);
		stdio.error = std::error_code{err, std::system_category()};
		return stdio;
	}

	auto const sources = std::array{stdio.child_in, stdio.child_out, stdio.child_err};
	auto const targets = std::array{&stdio.child_in, &stdio.child_out, &stdio.child_err};
	for (std::size_t dst = 1; dst < targets.size(); ++dst) {
		int const src = sources[dst];
		auto const source_index = static_cast<std::size_t>(src);
		if (src >= 0 && source_index < dst && sources[source_index] != -1 && sources[source_index] != src) {
			int const copy = ::fcntl(src, F_DUPFD_CLOEXEC, 3);
			if (copy < 0) {
				stdio.error = std::error_code{errno, std::system_category()};
				return stdio;
			}
			stdio.preserved_sources[dst].reset(copy);
			*targets[dst] = copy;
		}
	}

	return stdio;
}

// Child-side: set up one stdio fd (called between fork/exec; async-signal-safe only).
// Returns false on error.
bool child_setup_fd(
	int src_fd,
	int dst_fd,
	int flags) noexcept {
	if (src_fd == -1) {
		return true;
	} // inherit
	if (src_fd == -2) {
		int const null_fd =
			::open("/dev/null", O_RDWR | O_CLOEXEC); // NOLINT(cppcoreguidelines-pro-type-vararg,hicpp-vararg)
		if (null_fd < 0) {
			return false;
		}
		if (null_fd != dst_fd) {
			if (::dup3(null_fd, dst_fd, flags) < 0) {
				::close(null_fd);
				return false;
			}
			::close(null_fd);
		} else {
			return ::fcntl(dst_fd, F_SETFD, (flags & O_CLOEXEC) != 0 ? FD_CLOEXEC : 0) >= 0;
		}
		return true;
	}
	if (src_fd == dst_fd) {
		return ::fcntl(dst_fd, F_SETFD, (flags & O_CLOEXEC) != 0 ? FD_CLOEXEC : 0) >= 0;
	}
	return ::dup3(src_fd, dst_fd, flags) >= 0;
}

} // namespace
namespace {

constexpr int kExecFailed = 127;

[[noreturn]] void child_exit_with_errno(
	int exec_err_fd,
	int err) noexcept {
	ssize_t written = 0;
	do {
		written = ::write(exec_err_fd, reinterpret_cast<char const *>(&err), sizeof(int));
	} while (written < 0 && errno == EINTR);
	::_exit(kExecFailed);
}

void apply_child_fd_map(
	ChildFdMapPlan const &fd_map,
	int dup3_flags,
	int exec_err_fd) noexcept {
	for (auto const &entry: fd_map.entries) {
		if (::dup3(entry.source.get(), entry.destination, dup3_flags) < 0) {
			child_exit_with_errno(exec_err_fd, errno);
		}
	}
}

void close_unpreserved_fds(
	std::span<int const> preserved,
	int exec_err_fd) noexcept {
	auto close_range_checked = [&](unsigned first, unsigned last) {
		if (first <= last && ::syscall(SYS_close_range, first, last, 0UL) < 0) {
			child_exit_with_errno(exec_err_fd, errno);
		}
	};
	unsigned next = 3;
	for (int const fd: preserved) {
		if (fd < 3) {
			continue;
		}
		auto const keep = static_cast<unsigned>(fd);
		if (keep > next) {
			close_range_checked(next, keep - 1U);
		}
		if (keep >= next) {
			next = keep + 1U;
		}
	}
	close_range_checked(next, ~0U);
}

void close_fd_map_sources(
	ChildFdMapPlan &plan) noexcept {
	for (auto &entry: plan.entries) {
		entry.source.reset();
	}
}

[[nodiscard]] ChildFdMapPlan prepare_child_fd_map(
	SpawnOptions const &opts,
	SpawnStdioPlan const &stdio,
	PipeFds &exec_err_pipe) {
	ChildFdMapPlan plan;
	std::vector<int> destinations;
	destinations.reserve(opts.fd_map.size());
	int highest_fd = std::max({STDERR_FILENO, exec_err_pipe[0].get(), exec_err_pipe[1].get()});
	for (auto const &[src, dst]: opts.fd_map) {
		if (src < 0 || dst < 0 || std::ranges::find(destinations, dst) != destinations.end()) {
			plan.error = std::make_error_code(std::errc::invalid_argument);
			return plan;
		}
		destinations.push_back(dst);
		highest_fd = std::max({highest_fd, src, dst});
	}
	for (int const fd: {stdio.child_in, stdio.child_out, stdio.child_err}) {
		highest_fd = std::max(highest_fd, fd);
	}
	if (highest_fd == std::numeric_limits<int>::max()) {
		plan.error = std::make_error_code(std::errc::invalid_argument);
		return plan;
	}
	if (exec_err_pipe[1].get() <= STDERR_FILENO
		|| std::ranges::find(destinations, exec_err_pipe[1].get()) != destinations.end()) {
		int const relocated = ::fcntl(exec_err_pipe[1].get(), F_DUPFD_CLOEXEC, highest_fd + 1);
		if (relocated < 0) {
			plan.error = std::error_code{errno, std::system_category()};
			return plan;
		}
		exec_err_pipe[1].reset(relocated);
		highest_fd = relocated;
	}
	plan.entries.reserve(opts.fd_map.size());
	for (auto const &[src, dst]: opts.fd_map) {
		if (highest_fd == std::numeric_limits<int>::max()) {
			plan.error = std::make_error_code(std::errc::invalid_argument);
			return plan;
		}
		int const copy = ::fcntl(src, F_DUPFD_CLOEXEC, highest_fd + 1);
		if (copy < 0) {
			plan.error = std::error_code{errno, std::system_category()};
			close_fd_map_sources(plan);
			plan.entries.clear();
			return plan;
		}
		highest_fd = copy;
		plan.entries.emplace_back(ChildFdMapEntry{.source = OwnedFd{copy}, .destination = dst});
	}
	plan.preserved = std::move(destinations);
	plan.preserved.push_back(exec_err_pipe[1].get());
	std::ranges::sort(plan.preserved);
	auto const duplicates = std::ranges::unique(plan.preserved);
	plan.preserved.erase(duplicates.begin(), duplicates.end());
	return plan;
}

std::expected<Process, std::error_code> finish_parent_spawn(
	pid_t pid,
	PipeFds &in_pipe,
	PipeFds &out_pipe,
	PipeFds &err_pipe,
	PipeFds &exec_err_pipe,
	int parent_in,
	int parent_out,
	int parent_err) {
	in_pipe[0].reset();
	out_pipe[1].reset();
	err_pipe[1].reset();
	exec_err_pipe[1].reset();

	int child_errno = 0;
	std::size_t received = 0;
	std::error_code handshake_error;
	while (received < sizeof(child_errno)) {
		auto const n = ::read(
			exec_err_pipe[0].get(),
			reinterpret_cast<char *>(&child_errno) + received,
			sizeof(child_errno) - received);
		if (n > 0) {
			received += static_cast<std::size_t>(n);
			continue;
		}
		if (n == 0) {
			if (received != 0) {
				handshake_error = std::make_error_code(std::errc::io_error);
			}
			break;
		}
		if (errno != EINTR) {
			handshake_error = std::error_code{errno, std::system_category()};
			break;
		}
	}
	exec_err_pipe[0].reset();

	if (received == sizeof(child_errno) || handshake_error) {
		while (::waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
		if (handshake_error) {
			return std::unexpected{handshake_error};
		}
		return std::unexpected{
			std::error_code{child_errno, std::system_category()}
        };
	}

	return Process{
		pid,
		parent_in >= 0 ? in_pipe[1].release() : -1,
		parent_out >= 0 ? out_pipe[0].release() : -1,
		parent_err >= 0 ? err_pipe[0].release() : -1};
}

[[noreturn]] void run_child_spawn_path(
	std::filesystem::path const &exe,
	SpawnOptions const &opts,
	std::vector<char *> const &argv_ptrs,
	std::vector<char *> const &envp_ptrs,
	int child_in,
	int child_out,
	int child_err,
	PipeFds const &exec_err_pipe,
	ChildFdMapPlan const &fd_map) {
	if (opts.new_session) {
		if (::setsid() < 0) {
			child_exit_with_errno(exec_err_pipe[1].get(), errno);
		}
	}

	if (!opts.working_dir.empty()) {
		if (::chdir(opts.working_dir.c_str()) < 0) {
			child_exit_with_errno(exec_err_pipe[1].get(), errno);
		}
	}

	if (!child_setup_fd(child_in, STDIN_FILENO, opts.dup3_flags)
		|| !child_setup_fd(child_out, STDOUT_FILENO, opts.dup3_flags)
		|| !child_setup_fd(child_err, STDERR_FILENO, opts.dup3_flags)) {
		child_exit_with_errno(exec_err_pipe[1].get(), errno);
	}

	apply_child_fd_map(fd_map, opts.dup3_flags, exec_err_pipe[1].get());

	if (opts.close_other_fds) {
		close_unpreserved_fds(fd_map.preserved, exec_err_pipe[1].get());
	}

	if (opts.pre_exec_fn != nullptr) {
		opts.pre_exec_fn();
	}

	::execvpe(exe.c_str(), argv_ptrs.data(), envp_ptrs.data());
	child_exit_with_errno(exec_err_pipe[1].get(), errno);
}

} // namespace
// ---------------------------------------------------------------------------
// spawn_clone — core implementation
// ---------------------------------------------------------------------------

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
export std::expected<Process, std::error_code> spawn_clone(
	std::filesystem::path const &exe,
	std::vector<std::string_view> const &args,
	SpawnOptions const &opts,
	std::uint64_t clone_flags) {
	constexpr std::uint64_t supported_flags =
		CLONE_NEWCGROUP | CLONE_NEWIPC | CLONE_NEWNET | CLONE_NEWNS | CLONE_NEWPID | CLONE_NEWUSER | CLONE_NEWUTS;
	if ((clone_flags & ~supported_flags) != 0) {
		return std::unexpected{std::make_error_code(std::errc::invalid_argument)};
	}
	auto const contains_nul = [](std::string_view value) { return value.find('\0') != std::string_view::npos; };
	if (contains_nul(exe.native())
		|| contains_nul(opts.working_dir.native())
		|| std::ranges::any_of(args, contains_nul)
		|| std::ranges::any_of(opts.extra_env, contains_nul)) {
		return std::unexpected{std::make_error_code(std::errc::invalid_argument)};
	}
	auto image = prepare_spawn_image(exe, args, opts);

	auto stdio = prepare_spawn_stdio(opts);
	if (stdio.error) {
		return std::unexpected{stdio.error};
	}

	// Error-reporting pipe: child writes errno if exec fails; parent detects success via EOF.
	PipeFds exec_err_pipe{};
	std::array<int, 2> raw_exec_err_pipe{-1, -1};
	if (::pipe2(raw_exec_err_pipe.data(), O_CLOEXEC) < 0) {
		close_stdio_pipes(stdio.in_pipe, stdio.out_pipe, stdio.err_pipe);
		return std::unexpected{
			std::error_code{errno, std::system_category()}
        };
	}
	exec_err_pipe[0].reset(raw_exec_err_pipe[0]);
	exec_err_pipe[1].reset(raw_exec_err_pipe[1]);
	auto fd_map = prepare_child_fd_map(opts, stdio, exec_err_pipe);
	if (fd_map.error) {
		close_stdio_pipes(stdio.in_pipe, stdio.out_pipe, stdio.err_pipe);
		return std::unexpected{fd_map.error};
	}

	// Fork.
	auto const clone_bits = static_cast<unsigned long>(SIGCHLD) | static_cast<unsigned long>(clone_flags);
	// NOLINTBEGIN(cppcoreguidelines-pro-type-vararg,hicpp-vararg,google-runtime-int)
	auto const pid =
		static_cast<pid_t>(::syscall(SYS_clone, static_cast<long>(clone_bits), nullptr, nullptr, nullptr, 0L));
	// NOLINTEND(cppcoreguidelines-pro-type-vararg,hicpp-vararg,google-runtime-int)
	if (pid < 0) {
		int const err = errno;
		close_stdio_pipes(stdio.in_pipe, stdio.out_pipe, stdio.err_pipe);
		close_fd_map_sources(fd_map);
		return std::unexpected{
			std::error_code{err, std::system_category()}
        };
	}

	if (pid == 0) {
		run_child_spawn_path(
			exe,
			opts,
			image.argv_ptrs,
			image.envp_ptrs,
			stdio.child_in,
			stdio.child_out,
			stdio.child_err,
			exec_err_pipe,
			fd_map);
	}

	// ---- PARENT ----
	close_fd_map_sources(fd_map);
	return finish_parent_spawn(
		pid,
		stdio.in_pipe,
		stdio.out_pipe,
		stdio.err_pipe,
		exec_err_pipe,
		stdio.parent_in,
		stdio.parent_out,
		stdio.parent_err);
}
// ---------------------------------------------------------------------------
// spawn — convenience wrapper with default clone flags
// ---------------------------------------------------------------------------

export std::expected<Process, std::error_code> spawn(
	std::filesystem::path const &exe,
	std::vector<std::string_view> const &args,
	SpawnOptions const &opts = {}) {
	return spawn_clone(exe, args, opts, 0);
}
export template<typename Target>
[[nodiscard]] auto async_spawn_in(
	Target &target,
	std::filesystem::path exe,
	std::vector<std::string> args,
	SpawnOptions opts = {}) -> conflux::work::root::Task<std::expected<Process, std::error_code>> {
	return async_run_on(target, [exe = std::move(exe), args = std::move(args), opts = std::move(opts)]() mutable {
		std::vector<std::string_view> views;
		views.reserve(args.size());
		std::ranges::transform(args, std::back_inserter(views), [](std::string const &a) {
			return std::string_view{a};
		});
		return spawn(exe, views, opts);
	});
}

// ---------------------------------------------------------------------------
// run — spawn + drain stdout/stderr + wait
// ---------------------------------------------------------------------------

namespace {

[[nodiscard]] std::error_code set_nonblocking(
	OwnedFd const &fd) noexcept {
	int const flags = ::fcntl(fd.get(), F_GETFL);
	if (flags < 0) {
		return {errno, std::system_category()};
	}
	if (::fcntl(fd.get(), F_SETFL, flags | O_NONBLOCK) < 0) {
		return {errno, std::system_category()};
	}
	return {};
}

[[nodiscard]] std::error_code kill_spawned_process(
	pid_t pid,
	bool process_group) noexcept {
	if (::kill(process_group ? -pid : pid, SIGKILL) == 0 || errno == ESRCH) {
		return {};
	}
	auto const group_error = std::error_code{errno, std::system_category()};
	if (process_group && (::kill(pid, SIGKILL) == 0 || errno == ESRCH)) {
		return group_error;
	}
	return {errno, std::system_category()};
}

} // namespace

export std::expected<RunResult, std::error_code> run(
	std::filesystem::path const &exe,
	std::vector<std::string_view> const &args,
	SpawnOptions opts = {},
	RunLimits limits = {}) {
	if (limits.timeout && *limits.timeout < std::chrono::milliseconds::zero()) {
		return std::unexpected{std::make_error_code(std::errc::invalid_argument)};
	}
	bool const bounded = limits.timeout.has_value() || limits.max_combined_output_bytes.has_value();
	if (bounded) {
		opts.new_session = true;
	}
	opts.stdout_ = Stdio::piped();
	opts.stderr_ = Stdio::piped();

	auto process = spawn(exe, args, opts);
	if (!process) {
		return std::unexpected{process.error()};
	}
	OwnedFd stdin_fd{process->take_stdin_fd()};
	stdin_fd.reset();

	OwnedFd stdout_fd{process->take_stdout_fd()};
	OwnedFd stderr_fd{process->take_stderr_fd()};
	pid_t const spawned_pid = process->pid();
	RunResult result;
	auto abort = [&](std::error_code error) -> std::expected<RunResult, std::error_code> {
		auto const kill_error = kill_spawned_process(spawned_pid, opts.new_session);
		stdout_fd.reset();
		stderr_fd.reset();
		if (kill_error) {
			return std::unexpected{kill_error};
		}
		auto const _ = process->wait();
		return std::unexpected{error};
	};
	if (auto const error = set_nonblocking(stdout_fd)) {
		return abort(error);
	}
	if (auto const error = set_nonblocking(stderr_fd)) {
		return abort(error);
	}

	std::optional<std::chrono::steady_clock::time_point> deadline;
	if (limits.timeout) {
		auto const now = std::chrono::steady_clock::now();
		auto const latest_timeout =
			std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::time_point::max() - now);
		deadline = now + std::min(*limits.timeout, latest_timeout);
	}
	std::size_t captured_bytes = 0;
	std::optional<int> process_exit_code;
	auto drain = [&](OwnedFd &fd, std::string &output) -> std::error_code {
		std::array<char, 16 * 1024> bytes{};
		for (std::size_t reads = 0; fd && reads < 64; ++reads) {
			if (deadline && std::chrono::steady_clock::now() >= *deadline) {
				result.stop_reason = RunResult::StopReason::TimedOut;
				return {};
			}
			auto const count = ::read(fd.get(), bytes.data(), bytes.size());
			if (count > 0) {
				auto const size = static_cast<std::size_t>(count);
				if (!limits.max_combined_output_bytes) {
					output.append(bytes.data(), size);
					captured_bytes += size;
					continue;
				}
				auto const remaining = *limits.max_combined_output_bytes - captured_bytes;
				auto const accepted = std::min(size, remaining);
				output.append(bytes.data(), accepted);
				captured_bytes += accepted;
				if (accepted < size) {
					result.stop_reason = RunResult::StopReason::OutputLimitExceeded;
					return {};
				}
				continue;
			}
			if (count == 0) {
				fd.reset();
				return {};
			}
			if (errno == EINTR) {
				continue;
			}
			if (errno == EAGAIN) {
				return {};
			}
			return {errno, std::system_category()};
		}
		return {};
	};

	while (stdout_fd || stderr_fd || !process_exit_code) {
		if (!stdout_fd && !stderr_fd && !process_exit_code) {
			auto const status = process->try_wait();
			if (!status) {
				if (status.error() == std::errc::no_child_process) {
					return std::unexpected{status.error()};
				}
				return abort(status.error());
			}
			process_exit_code = *status;
		}
		if (!stdout_fd && !stderr_fd && process_exit_code) {
			break;
		}
		int poll_timeout = -1;
		if (deadline) {
			auto const remaining =
				std::chrono::ceil<std::chrono::milliseconds>(*deadline - std::chrono::steady_clock::now());
			if (remaining <= std::chrono::milliseconds::zero()) {
				result.stop_reason = RunResult::StopReason::TimedOut;
				break;
			}
			poll_timeout = static_cast<int>(std::min<std::int64_t>(remaining.count(), std::numeric_limits<int>::max()));
		}

		std::array<pollfd, 2> descriptors{};
		std::size_t descriptor_count = 0;
		if (stdout_fd) {
			descriptors[descriptor_count++] = {.fd = stdout_fd.get(), .events = POLLIN, .revents = 0};
		}
		if (stderr_fd) {
			descriptors[descriptor_count++] = {.fd = stderr_fd.get(), .events = POLLIN, .revents = 0};
		}
		if (descriptor_count == 0) {
			poll_timeout = poll_timeout < 0 ? 10 : std::min(poll_timeout, 10);
		}
		int const poll_result = ::poll(descriptors.data(), static_cast<nfds_t>(descriptor_count), poll_timeout);
		if (poll_result < 0 && errno == EINTR) {
			continue;
		}
		if (poll_result < 0) {
			return abort({errno, std::system_category()});
		}
		if (poll_result == 0) {
			if (deadline && std::chrono::steady_clock::now() >= *deadline) {
				result.stop_reason = RunResult::StopReason::TimedOut;
				break;
			}
			continue;
		}
		for (auto const &descriptor: std::span{descriptors}.first(descriptor_count)) {
			if (descriptor.revents == 0) {
				continue;
			}
			auto &fd = descriptor.fd == stdout_fd.get() ? stdout_fd : stderr_fd;
			auto &output = descriptor.fd == stdout_fd.get() ? result.stdout_out : result.stderr_out;
			if (auto const error = drain(fd, output)) {
				return abort(error);
			}
			if (result.stop_reason != RunResult::StopReason::ProcessExited) {
				break;
			}
		}
		if (result.stop_reason != RunResult::StopReason::ProcessExited) {
			break;
		}
	}

	if (result.stop_reason != RunResult::StopReason::ProcessExited) {
		auto const kill_error = kill_spawned_process(spawned_pid, true);
		stdout_fd.reset();
		stderr_fd.reset();
		auto const status =
			process_exit_code ? std::expected<int, std::error_code>{*process_exit_code} : process->wait();
		if (kill_error) {
			return std::unexpected{kill_error};
		}
		if (!status) {
			return std::unexpected{status.error()};
		}
		result.exit_code = *status;
		return result;
	}
	result.exit_code = *process_exit_code;
	return result;
}
export template<typename Target>
[[nodiscard]] auto async_run_in(
	Target &target,
	std::filesystem::path exe,
	std::vector<std::string> args,
	SpawnOptions opts = {},
	RunLimits limits = {}) -> conflux::work::root::Task<std::expected<RunResult, std::error_code>> {
	return async_run_on(
		target,
		[exe = std::move(exe), args = std::move(args), opts = std::move(opts), limits = std::move(limits)]() mutable {
			std::vector<std::string_view> views;
			views.reserve(args.size());
			std::ranges::transform(args, std::back_inserter(views), [](std::string const &a) {
				return std::string_view{a};
			});
			return run(exe, views, std::move(opts), std::move(limits));
		});
}

export template<typename Target>
[[nodiscard]] auto async_wait_in(
	Target &target,
	Process proc) -> conflux::work::root::Task<std::expected<int, std::error_code>> {
	return async_run_on(target, [proc = std::move(proc)]() mutable { return proc.wait(); });
}

} // namespace conflux::process
