# Process wait results

Process waits now report system errors separately from child exit codes:

- `Process::wait()` returns `std::expected<int, std::error_code>`.
- `Process::try_wait()` returns `std::expected<std::optional<int>, std::error_code>`.
- `async_wait_in()` returns `Task<std::expected<int, std::error_code>>`.

Check the expected result before reading the exit code. For a nonblocking wait,
an empty optional inside a successful result means the child is still running.
An unsuccessful expected result contains the wait error.

```cxx
auto status = process.try_wait();
if (!status) {
    handle_wait_error(status.error());
} else if (*status) {
    handle_exit_code(**status);
}
```

`run()` and `async_run_in()` keep their existing return types and now propagate
wait failures. When `SIGCHLD` is ignored, `SA_NOCLDWAIT` is enabled, or another
reaper has consumed the child's status, they return
`std::errc::no_child_process`. This replaces indefinite polling or misleading
timeout results. Wait operations on an empty, detached, or already-reaped
`Process` report the same error.
