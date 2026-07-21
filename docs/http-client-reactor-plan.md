# Persistent HTTP Client Reactor Plan

Status: deferred design; no `HttpClientReactor` is implemented.

The pooled blocking `HttpClient`, one-shot `async_blocking_send(...)` helper,
and the low-level
`async_send(..., SocketTaskRing&, ...)` transport already cover temporary and
caller-owned ring integration. This record contains only the remaining decision
about a persistent daemon-style client reactor.

## Gate

Do not begin implementation until the state machine and ring-owner contract
below receive a separate review. The existing blocking connection pool is
separate from this reactor's ring-owned transport.

## Proposed Surface

```cpp
namespace conflux::http {

struct HttpClientReactorOptions {
  unsigned ring_entries = 256;
  std::size_t max_queue_depth = 1024;
};

class HttpClientReactor {
public:
  explicit HttpClientReactor(
      HttpClientOptions client_opts = {},
      HttpClientReactorOptions reactor_opts = {});
  ~HttpClientReactor();

  HttpClientReactor(HttpClientReactor const&) = delete;
  HttpClientReactor& operator=(HttpClientReactor const&) = delete;
  HttpClientReactor(HttpClientReactor&&) = delete;
  HttpClientReactor& operator=(HttpClientReactor&&) = delete;

  [[nodiscard]] ClientResult send(ClientRequest request);
  void request_stop() noexcept;
};

} // namespace conflux::http
```

Do not expose `Task<ClientResult> async_send(...)` from the first persistent
version. Moving a task across a foreign reactor thread needs a precise
task-source and cancellation bridge; a blocking `send(ClientRequest)` is enough
for daemon worker threads.

## Required State Machine

- `starting`: the ring thread is being created; the constructor either waits
  for readiness or reports initialization failure.
- `running`: submissions are accepted up to `max_queue_depth`.
- `stopping`: new submissions fail; queued but unstarted requests complete with
  cancellation-style `ClientResult` errors.
- `draining`: in-flight requests complete or are cancelled on the ring owner.
- `stopped`: the thread is joined and late submissions fail immediately.

Each queued request owns its `ClientRequest`, `ClientResult` completion state,
and any cancellation handle needed by the running socket task. The reactor owns
a reactor-thread `HttpClient`, `io_uring`, `CompletionTable`, `SocketTaskRing`,
wake descriptor, and bounded submission queue. It must not retain references to
caller-owned clients or requests.

## Ring-Owner Contract

`SocketTaskRingOptions::submit_on_ring_owner` enqueues a `RingOpFn` and wakes the
reactor. It must:

- return `false` after stopping begins;
- never invoke the callback inline on the caller thread;
- preserve FIFO order for callbacks from one caller thread;
- turn wake failure into a stopping transition and complete affected requests;
- drain late CQEs before destroying `CompletionTable`.

## Cancellation And Timeouts

The first version should rely on `ClientRequest::timeouts()` for HTTP phase
deadlines. Do not add a reactor timeout unless cancellation reaches the active
DNS/connect/write/read operation and leaves the reactor reusable.

Any later external-cancellation surface must prove that cancellation is routed
through the owner lane, completes the waiting caller in every HTTP phase, and
cannot make destruction hang.

## Acceptance Checks

- Multiple sequential requests complete on one reactor.
- Concurrent submissions from several caller threads respect the queue bound.
- Queue-full and post-stop submissions return deterministic `ClientResult`
  errors.
- Destruction settles queued work and in-flight connect/read work.
- A request timeout can be followed by a successful request on the same
  reactor.
- Owner callbacks never run inline on a caller thread.
- The chosen module/component has public import and package coverage.
- HTTP client docs distinguish `blocking_send`, `async_blocking_send`,
  low-level `async_send`, and the persistent reactor.

## Non-Goals

- Replacing `SocketTaskRing`.
- Changing HTTP server internals or `ClientResult`.
- Adding PostgreSQL reactor behavior.
- Introducing another HTTP parser/client implementation.
- Changing blocking connection-pool semantics, or adding retries or request
  streaming as incidental reactor work.
