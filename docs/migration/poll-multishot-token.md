# Multishot poll cancellation tokens

`FileReader::poll_add_multi` now returns `std::optional<std::uint64_t>` instead
of `bool`. This exposes the exact user-data token needed to cancel a poll and
allows `FileWatcher::stop` to release kernel poll resources before ring teardown.

Use `auto token = reader.poll_add_multi(fd, mask, callback)` and test `if (token)`
to check admission. Replace assignments to `bool` with `auto` or `.has_value()`.
Pass `*token` to `async_poll_remove` when cancellation is needed. A contained
zero is a valid token; checking its numeric value does not test admission.

Watcher shutdown now requests cancellation on the reader's owner lane. Keep the
reader, ring, and completion table alive and dispatch their completions until
shutdown drains. Active watchers retain their descriptor until their terminal
poll completion instead of closing it while an operation still refers to it.
