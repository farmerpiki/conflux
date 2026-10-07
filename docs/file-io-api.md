# Conflux Async File I/O API Reference

- **Module:** `conflux.file_io`
- **Primary leaf module:** `conflux.file_io.reader`
- **Namespace:** `conflux::file_io`
- **Component:** `conflux::file_io`
- **Backend:** caller-owned `io_uring` plus `CompletionTable`

`FileReader` is the lower-level async file, socket, and control-SQE surface. It
is a complete/advanced API, not the first-contact file API. Liburing-free
consumers should use `conflux.file_io_sync` instead.

## `FileReader`

```cpp
class FileReader {
public:
    std::shared_ptr<work::RingLane> owner_lane();
    root::Task<FileHandle> async_open(int dir_fd, std::string path,
                                      int flags, mode_t mode = 0);
    root::JoinTask<std::size_t> read_into(FileHandle const& fh,
                                          std::uint64_t offset,
                                          std::span<std::byte> out);
    root::JoinTask<std::size_t> write_into(FileHandle const& fh,
                                           std::uint64_t offset,
                                           std::span<std::byte const> data);

    root::Task<std::size_t> async_send_zc(FileHandle const& fh,
                                          void const* buf,
                                          std::size_t len,
                                          int flags = 0,
                                          unsigned zc_flags = 0);
};
```

The caller owns the ring, completion table, handles, and buffers. Buffers passed
to read/write/socket operations must remain valid until the returned task
resolves. Borrowed-buffer read/write operations return `JoinTask`, so dropping a
live operation terminates instead of silently detaching. `async_send_zc(...)`
waits for the zero-copy notification before the
task resolves; `async_unsafe_send_zc_sent(...)` resolves on the first send CQE
and requires the caller to keep storage alive by other means.

`splice_to_fd` tracks file input and destination output independently, drains
buffered bytes before refilling its pipe, and detects EOF only from a zero-byte
input completion. It waits for both linked completions before resolving a chunk.
Failed transfers discard their pipe pair; the pool recreates it on acquisition
so buffered bytes cannot reach another transfer. Call `PipePair::discard()`
before releasing a manually used pair that may still contain data.

`FixedBufferPool::capacity()` counts only successfully registered slabs.
`ok()` reports whether at least one usable slab exists, while `error()` retains
an allocation or registration error that stopped initialization. Partial pools
remain usable at their reported capacity. `IopollStorageRing::create` requires
the requested capacity and propagates the pool's initialization error.

`owner_lane()` lazily creates a shared executor on the reader's owning thread.
Foreign-thread submissions wake the ring with `io_uring_register_sync_msg` and
run when its completion table is dispatched; they do not write to the ring's
submission queue. This handoff requires host support for that syscall. Obtain
the lane on the owner before sharing it with other threads. Stop producers and
drain accepted jobs before destroying the reader, ring, or completion table.
Destroy the reader after its owner has stopped using it, while the ring and
completion table remain live. Destruction stops new lane submissions; it does
not execute queued jobs.
Persistent wake notifications are excluded from `CompletionTable::pending()`
and `cancel_all()`; the reader releases its notification at destruction.

## Cancellation And Timeouts

`FileReader::poll_add_multi(fd, mask, callback)` returns
`std::optional<std::uint64_t>`. An empty result means the submission queue was
full; a successful result contains the poll's encoded user-data token, suitable
for `async_poll_remove`. The token may be zero. Keep the polled descriptor alive
until the terminal completion, including when cancelling before submission.
See the [multishot token migration note](migration/poll-multishot-token.md).

Async file and socket operations are best effort to cancel after submission.
`FileReader::async_cancel(...)` and `async_cancel_fd(...)` request kernel
cancellation; a matching CQE may still arrive and the owning task/result decides
whether it is still live. Cancelling before an operation is admitted prevents
future submission.

Timeouts are explicit operations such as `async_timeout(...)`,
`async_link_timeout(...)`, `async_timeout_remove(...)`, and
`async_timeout_update(...)`, or caller-owned deadline/race logic around the
returned task. Ordinary file reads do not carry a hidden per-read deadline.

The synchronous file and socket wait bridges preserve strict task ownership.
When their outer wait budget expires for a `JoinTask`, they request cancellation
and continue pumping until the task reaches CQE-backed terminal completion.
Only then do they throw their timeout exception. Cleanup has a fixed five-second
default bound; failure to establish terminal completion within that bound
terminates instead of returning while caller storage may still be registered
with the kernel. Prefer operation-level linked timeouts when timeout is an
expected application result; the outer budget is a bounded wait watchdog.
These bridges translate task cancellation to `conflux::work::Cancelled`; the
lower-level `sync_wait_uring_task(...)` retains `root::CancelledError` and its
`CancelReason`.
