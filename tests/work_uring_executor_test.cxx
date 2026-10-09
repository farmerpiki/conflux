#include <catch2/catch_test_macros.hpp>
#include <liburing.h>

import std;

import conflux.work;
import conflux.work.uring_executor;
import conflux.uring;
import conflux.uring.completion;
import conflux.file_io;

namespace {

namespace work = conflux::work;
namespace root = conflux::work::root;

[[nodiscard]] root::Task<int> ready_int(
	int value) {
	co_return value;
}

[[nodiscard]] root::Task<int> wait_then_int(
	root::Task<void> gate,
	int value) {
	co_await std::move(gate);
	co_return value;
}

[[nodiscard]] root::Task<int> nop_then_int(
	work::UringExecutorContext &ctx,
	int value) {
	auto task_source = root::make_task_source<int>();
	auto task = std::move(task_source.first);
	auto src = std::move(task_source.second);
	auto shared_src = std::make_shared<root::TaskSource<int>>(std::move(src));
	auto [slot, gen] = ctx.completions().reserve([shared_src, value](conflux::uring::IoResult result) mutable {
		if (result.res < 0) {
			auto _ = shared_src->try_set_error(std::error_code{-result.res, std::generic_category()});
			return;
		}
		auto _ = shared_src->try_set_value(root::Success<int>{value});
	});
	auto sqe = ctx.ring().try_get_sqe();
	if (!sqe) {
		auto _ = shared_src->try_set_error(std::make_error_code(std::errc::resource_unavailable_try_again));
		co_return co_await std::move(task);
	}
	sqe.prep_nop().user_data(conflux::uring::UserData{ctx.encode(slot, gen)});
	co_return co_await std::move(task);
}

[[nodiscard]] root::Task<bool> context_after_nop(
	work::UringExecutorContext &ctx) {
	auto value = co_await nop_then_int(ctx, 42);
	co_return value == 42
		&& ctx.on_owner_thread()
		&& ctx.ring().valid()
		&& ctx.encode(3, 7) == ((std::uint64_t{7} << 32U) | 3U);
}

[[nodiscard]] std::unique_ptr<work::UringExecutor> make_executor_or_skip(
	work::UringExecutorOptions options = {}) {
	auto exec = work::try_make_uring_executor(options);
	if (!exec) {
		SKIP(std::format("io_uring executor unavailable: {}", exec.error().message()));
	}
	return std::move(*exec);
}

} // namespace

TEST_CASE(
	"work uring executor: extreme budgets preserve ready results",
	"[work][uring_executor][review-regression]") {
	::io_uring ring{};
	conflux::uring::CompletionTable completions;
	auto const done = [] { return true; };
	for (auto budget: {std::chrono::milliseconds::min(), std::chrono::milliseconds::max()}) {
		CHECK(work::sync_pump_uring_until(ring, completions, done, budget).stop == work::UringPumpStop::completed);
		work::UringTaskWaitOptions const options{.wait_budget = budget, .cleanup_budget = budget};
		CHECK(work::sync_wait_uring_task(ring, completions, ready_int(42), options) == 42);
		CHECK(work::sync_wait_uring_task(ring, completions, root::require_join(ready_int(43)), options) == 43);
	}
}

TEST_CASE(
	"work uring executor: invalid options fail before ring startup",
	"[work][uring_executor]") {
	auto exec = work::try_make_uring_executor(work::UringExecutorOptions{.max_submission_queue = 0});
	REQUIRE_FALSE(exec.has_value());
	CHECK(exec.error() == std::make_error_code(std::errc::invalid_argument));
}

TEST_CASE(
	"work uring executor: submitted task runs on owner thread",
	"[work][uring_executor]") {
	auto exec = make_executor_or_skip();
	auto caller = std::this_thread::get_id();
	auto task = exec->async_submit([caller](work::UringExecutorContext &ctx) -> root::Task<bool> {
		co_return ctx.on_owner_thread() && std::this_thread::get_id() != caller;
	});
	CHECK(work::sync_wait(std::move(task)));
}

TEST_CASE(
	"work uring executor: multi-producer submissions complete",
	"[work][uring_executor]") {
	auto exec = make_executor_or_skip();
	std::atomic<int> completed{0};
	std::array<std::jthread, 4> threads{};
	for (auto &thread: threads) {
		thread = std::jthread{[&] {
			auto task =
				exec->async_submit([](work::UringExecutorContext &) -> root::Task<int> { return ready_int(1); });
			completed.fetch_add(work::sync_wait(std::move(task)), std::memory_order_relaxed);
		}};
	}
	for (auto &thread: threads) {
		thread.join();
	}
	CHECK(completed.load(std::memory_order_relaxed) == 4);
}

TEST_CASE(
	"work uring executor: completion table CQE dispatch completes child task",
	"[work][uring_executor]") {
	auto exec = make_executor_or_skip();
	auto task =
		exec->async_submit([](work::UringExecutorContext &ctx) -> root::Task<int> { return nop_then_int(ctx, 42); });
	CHECK(work::sync_wait(std::move(task)) == 42);
}

TEST_CASE(
	"work uring executor: file_io helper installs ambient reader",
	"[work][uring_executor][file_io]") {
	auto exec = make_executor_or_skip();
	auto task = conflux::file_io::async_file_io(*exec, [](conflux::file_io::FileReader &reader) -> root::Task<bool> {
		bool const installed = conflux::file_io::current_file_reader() == &reader;
		co_await reader.async_nop();
		co_return installed &&conflux::file_io::current_file_reader() == &reader;
	});
	CHECK(work::sync_wait(std::move(task)));
}

TEST_CASE(
	"work uring executor: file_io helper forbids nested blocking pump",
	"[work][uring_executor][file_io]") {
	auto exec = make_executor_or_skip();
	auto task = conflux::file_io::async_file_io(*exec, [](conflux::file_io::FileReader &reader) -> root::Task<bool> {
		std::atomic_flag done{};
		done.test_and_set(std::memory_order_release);
		try {
			conflux::file_io::pump_until(reader, done, std::chrono::milliseconds{1});
		} catch (std::logic_error const &) { co_return true; }
		co_return false;
	});
	CHECK(work::sync_wait(std::move(task)));
}

TEST_CASE(
	"work uring executor: queue capacity rejection returns failed task",
	"[work][uring_executor]") {
	auto exec = make_executor_or_skip(work::UringExecutorOptions{.max_submission_queue = 1});
	auto [gate_task, gate_src] = root::make_task_source<void>();
	auto first =
		exec->async_submit([gate = std::move(gate_task)](work::UringExecutorContext &) mutable -> root::Task<int> {
			return wait_then_int(std::move(gate), 1);
		});
	auto second = exec->async_submit([](work::UringExecutorContext &) -> root::Task<int> { return ready_int(2); });
	CHECK_THROWS_AS(work::sync_wait(std::move(second)), std::system_error);
	auto _ = gate_src.try_set_value(root::Success<void>{});
	CHECK(work::sync_wait(std::move(first)) == 1);
}

TEST_CASE(
	"work uring executor: submit after stop returns cancelled task",
	"[work][uring_executor]") {
	auto exec = make_executor_or_skip();
	exec->stop();
	auto task = exec->async_submit([](work::UringExecutorContext &) -> root::Task<int> { return ready_int(1); });
	CHECK_THROWS_AS(work::sync_wait(std::move(task)), work::Cancelled);
	exec->join();
}

TEST_CASE(
	"work uring executor: context survives a task suspension",
	"[work][uring_executor]") {
	auto exec = make_executor_or_skip();
	auto task = exec->async_submit([](work::UringExecutorContext &ctx) { return context_after_nop(ctx); });
	CHECK(work::sync_wait(std::move(task)));
}

TEST_CASE(
	"work uring executor: pump budget interrupts a completion backlog",
	"[work][uring_executor]") {
	auto ring = conflux::uring::Ring::init(64, {});
	if (!ring) {
		SKIP(std::format("io_uring unavailable: {}", ring.error()));
	}
	conflux::uring::CompletionTable completions;
	unsigned completed = 0;
	for (unsigned i = 0; i < 64; ++i) {
		auto [slot, gen] = completions.reserve([&completed](conflux::uring::IoResult) {
			if (completed++ == 0) {
				std::this_thread::sleep_for(std::chrono::milliseconds{50});
			}
		});
		auto sqe = ring->get_sqe();
		REQUIRE(sqe);
		sqe.prep_nop().user_data(conflux::uring::UserData{(std::uint64_t{gen} << 32U) | slot});
	}
	REQUIRE(ring->submit_and_wait(64) >= 0);
	auto done = [&completed] { return completed == 64; };
	auto const result = work::sync_pump_uring_until(*ring->raw(), completions, done, std::chrono::milliseconds{25});
	CHECK(result.stop == work::UringPumpStop::budget_exhausted);
	CHECK(completed < 64);
	auto const cleanup = work::sync_pump_uring_until(*ring->raw(), completions, done, std::chrono::seconds{1});
	CHECK(cleanup.stop == work::UringPumpStop::completed);
	CHECK(completed == 64);
}
