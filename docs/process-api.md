# Process API

Import `conflux.process` and link `conflux::process` for Linux process spawning,
captured execution, and work-pool integration. This component is part of the
`complete` profile rather than the smaller application profiles.

## Captured execution

`run(executable, arguments, spawn_options, limits)` starts a process, captures
standard output and standard error concurrently, waits for the process, and
returns `std::expected<RunResult, std::error_code>`. `async_run_in` has the same
contract and performs the blocking work on the supplied work target.

`RunLimits` has two independent optional bounds:

- `timeout` bounds the execution and capture phase after the executable has
  started successfully;
- `max_combined_output_bytes` bounds the total bytes retained across standard
  output and standard error.

An unset bound is unlimited. A zero output bound retains no output and stops if
the child emits any byte. The retained output is always at most the requested
combined limit.

`RunResult::stop_reason` is exactly one of:

- `ProcessExited` when the process completed without intervention by `run`;
- `TimedOut` when the deadline expired;
- `OutputLimitExceeded` when retaining another byte would cross the combined
  output limit.

A bounded run creates a new child session even if `SpawnOptions::new_session`
was false. When a bound is reached, `run` sends `SIGKILL` to that process group,
closes its capture pipes, and waits for the child. This includes descendants
started through a shell, so they cannot keep the capture operation alive after
the limit is reached. Captured output in the result is the partial output
retained before termination.

Spawn, exec, pipe, polling, waiting, and termination failures are returned as
`std::unexpected(std::error_code)`. A child process's non-zero or signal exit is
represented by `RunResult::exit_code`; normal exits are non-negative and signal
exits are the negative signal number.

If `SIGCHLD` is ignored, `SA_NOCLDWAIT` is enabled, or another reaper consumes the
child's status, `run` returns `std::errc::no_child_process` instead of waiting
indefinitely or reporting a timeout. It requires exclusive ownership of child
reaping to return an exit status.

`run` always manages standard output and standard error as captured pipes.
Other `SpawnOptions`, including the working directory, environment, standard
input, descriptor mappings, and the pre-exec hook, still apply.

When standard input is `Stdio::piped()`, `run` closes its unused writer immediately
so the child receives EOF. Use `spawn` to supply input through a caller-owned pipe.

`SpawnOptions::fd_map` is applied before the default inherited-descriptor
cleanup. Every mapped destination remains open when `close_other_fds` is true,
including mappings above standard input/output/error. Mapping cycles are
supported. Sources and destinations must be non-negative, and destinations
must be unique; invalid mappings fail the spawn operation before `exec`.
Mappings containing `INT_MAX` are rejected with `std::errc::invalid_argument`
because descriptor relocation requires a representable higher descriptor.

`Stdio::from_fd` requires an open, non-negative descriptor. Invalid descriptors
fail spawning with `std::errc::bad_file_descriptor`, including negative values
that previously collided with internal stdio modes.

`spawn_clone` accepts zero or combinations of `CLONE_NEWCGROUP`, `CLONE_NEWIPC`,
`CLONE_NEWNET`, `CLONE_NEWNS`, `CLONE_NEWPID`, `CLONE_NEWUSER`, and `CLONE_NEWUTS`.
Other flags return `std::errc::invalid_argument` before child setup. The function
always uses `SIGCHLD`; shared-memory, shared-descriptor, thread, and flags
requiring additional clone arguments are unsupported. Namespace creation still
depends on kernel support and the caller's privileges.

## Manual lifecycle

Use `spawn` when the caller needs to own standard streams, signals, waiting, or
another lifecycle policy. It returns a move-only `Process`. The caller must
eventually call `wait`, arrange equivalent reaping, or explicitly call `detach`
and take responsibility for reaping the child.

`wait()` returns `std::expected<int, std::error_code>`; `try_wait()` returns
`std::expected<std::optional<int>, std::error_code>`. A successful empty optional
means the child is still running. Both operations retry interrupted waits and
report other wait errors separately from exit codes. A missing or already-reaped
child reports `std::errc::no_child_process` and clears the stored PID.

`async_spawn_in` and `async_wait_in` move those blocking operations onto a work
target without changing ownership or lifecycle semantics. `async_wait_in`
returns a task containing the same expected result as `wait()`. See the
[wait-result migration note](migration/process-wait-errors.md) for call-site changes.
