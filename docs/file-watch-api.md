# File Watch API

Import `conflux.file_watch` and link `conflux::file_watch`. The Linux-only
`conflux::file_watch::FileWatcher` uses inotify for directory notifications and
an active Conflux file-I/O ring for asynchronous delivery.

## Events and registration

```cpp
enum class FileEventKind {
    created, modified, removed, moved_from, moved_to, overflow,
};

struct FileEvent {
    FileEventKind kind;
    std::string path;
    std::uint32_t cookie;
    bool is_directory;
};

struct WatchOptions {
    std::uint32_t mask;
};

void watch_directory(std::string path, WatchOptions = {});
```

The default mask reports create, modify/close-write, delete, and rename events.
`path` combines the registered directory with the optional inotify entry name;
rename cookies allow callers to correlate `moved_from` and `moved_to` events.
Queue overflow is reported explicitly. A watch removed by the kernel is also
removed from the watcher's registry.

Construction and `watch_directory` throw `std::system_error` when inotify setup
or registration fails. Registrations may be added before or after `start()`.

## Delivery and lifecycle

```cpp
void on_events(std::function<void(std::vector<FileEvent>)>);
void on_error(std::function<void(std::exception_ptr)>);
void start();
void stop() noexcept;
```

`start()` requires `conflux::file_io::current_file_reader()` to be active. It
throws `std::logic_error` when no ring context exists and `std::runtime_error`
when the ring cannot accept the poll operation. Repeated `start()` calls while
active are harmless.

`stop()` is idempotent and requests cancellation of its multishot poll on the
reader's owner lane, including when called from another thread. Without an active
poll it closes the descriptor immediately. With an active or queued poll, it
keeps the descriptor alive until the terminal completion is dispatched, so a
queued operation cannot attach to a reused descriptor. Keep the reader, ring,
and completion table alive and pump them until accepted cancellation and poll
completions have drained. Cancellation or handoff failures are sent to `on_error`.

A stopped watcher is
one-shot and cannot be restarted; construct another watcher instead. New watch
registrations after stop throw `std::logic_error`. Descriptor access is
synchronized with callbacks and concurrent stop calls so shutdown cannot race
a read or registration onto a reused descriptor.
Destruction and move assignment stop the old watcher through the same path.
Callbacks already running when stop begins may finish; later event delivery is
suppressed.

Callbacks execute from the ring completion path. Keep them bounded and
non-blocking. Read/poll failures and exceptions from event processing are sent
to `on_error` when installed rather than escaping the completion path.
