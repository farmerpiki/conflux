# API Naming Audit

Status: three deferred component-level decisions remain.

Canonical execution-name families are defined in `docs/execution-model.md` and
`docs/concurrency-naming-model.md`:

- `blocking_*` names runtime-free operations that may block the caller thread;
- `sync_*` names synchronous surfaces backed by Conflux executor/runtime work;
- `async_*` names coroutine/task APIs.

The preview cleanup removed the old function aliases and suffix-style async
spellings. Do not restore compatibility aliases for those completed renames.

## Remaining Decisions

| Current surface | Decision gate |
|---|---|
| `conflux.file_io_sync` | Consider a module/target rename such as `conflux.file_io.blocking` only with a component-local CMake, package, docs, and migration pass. The exported functions already use `blocking_*`. |
| `conflux.net.async_client` | Keep unless the HTTP client modules are reorganized; module names do not have to mirror function-prefix order. |
| `conflux.net.http.static_async` | Split public static-route registration from internal static I/O before deciding whether this internal module name should change. |

Internal helpers such as `client_detail::do_blocking_request` do not justify a
public naming branch. Rename them only when their implementation is already in
scope.

## Review Rules

1. Keep module/target renames separate from function renames unless a component
   is already being split.
2. Update code, tests, examples, component metadata, and docs in the same
   component-local change.
3. Do not use `blocking_*` merely because an API is not a coroutine.
4. Do not rename executor-owned synchronous chains to `blocking_*`; use
   `sync_*`.
5. Keep ordinary value APIs and immediate router operations unprefixed.
6. Do not advertise deprecated public compatibility aliases in the preview
   surface.
