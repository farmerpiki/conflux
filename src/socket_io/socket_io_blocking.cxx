module;
#include <cerrno>
#include <cstddef>
#include <cstdint>

#include <liburing.h>

export module conflux.socket_io.blocking;

import std;
import conflux.types;
import conflux.uring;
import conflux.socket_io;
import conflux.socket_io.coro;
import conflux.work;
import conflux.work.race;
import conflux.work.uring_executor;

namespace wroot = conflux::work::root;

namespace conflux::socket_io {

export struct SyncWaitSocketTaskTimeout final : std::runtime_error {
	SyncWaitSocketTaskTimeout()
		: std::runtime_error{"conflux.socket_io: sync_wait_socket_task budget exhausted"} {}
};

template<typename T, class Task>
T sync_wait_socket_task_impl(
	SocketTaskRing &ring,
	Task task,
	std::optional<std::chrono::milliseconds> budget = std::nullopt) {
	try {
		return conflux::work::sync_wait_uring_task(
			*ring.raw().ring().raw(),
			ring.completions(),
			std::move(task),
			conflux::work::UringTaskWaitOptions{.wait_budget = budget});
	} catch (conflux::work::UringTaskWaitTimeout const &) { throw SyncWaitSocketTaskTimeout{}; }
}

export template<typename T>
T sync_wait_socket_task(
	SocketTaskRing &ring,
	wroot::Task<T> task,
	std::optional<std::chrono::milliseconds> budget = std::nullopt) {
	return sync_wait_socket_task_impl<T>(ring, std::move(task), budget);
}

export template<typename T>
T sync_wait_socket_task(
	SocketTaskRing &ring,
	wroot::JoinTask<T> task,
	std::optional<std::chrono::milliseconds> budget = std::nullopt) {
	return sync_wait_socket_task_impl<T>(ring, std::move(task), budget);
}

export template<typename T>
conflux::work::race::race_result<T> sync_wait_socket_race(
	SocketTaskRing &ring,
	wroot::Task<conflux::work::race::race_result<T>> task,
	std::optional<std::chrono::milliseconds> budget = std::nullopt) {
	return sync_wait_socket_task(ring, std::move(task), budget);
}

} // namespace conflux::socket_io
