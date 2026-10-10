#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers.hpp>
#include <liburing.h>
#include <unistd.h>

import std;
import conflux.templates;
import conflux.templates.watch;
import conflux.file_io;
import conflux.file_watch;
import conflux.work.uring_executor;
import conflux.uring.completion;

namespace {

struct WatchDir {
	std::string path{"/tmp/conflux_template_watch_XXXXXX"};
	WatchDir() { REQUIRE(::mkdtemp(path.data()) != nullptr); }
	~WatchDir() {
		std::error_code error;
		auto const removed = std::filesystem::remove_all(path, error);
		CHECK_FALSE(error);
		CHECK(removed > 0);
	}
};

struct RingContext {
	io_uring ring{};
	conflux::uring::CompletionTable completions{};
	bool initialized = false;
	explicit RingContext(
		std::size_t completion_capacity = 64)
		: completions{completion_capacity} {}
	~RingContext() {
		if (initialized) {
			::io_uring_queue_exit(&ring);
		}
	}
};

} // namespace

TEST_CASE(
	"file_watch: directory paths reject embedded NUL",
	"[file_watch][review-regression]") {
	WatchDir directory;
	conflux::file_watch::FileWatcher watcher;
	CHECK_THROWS_AS(watcher.watch_directory(directory.path + std::string{"\0ignored", 8}), std::invalid_argument);
}

TEST_CASE(
	"file_watch: stopping drains active and queued polls",
	"[file_watch][review-regression]") {
	bool submitted = false;
	bool foreign_thread = false;
	bool full_queue = false;
	bool replace_watcher = false;
	bool stop_from_callback = false;
	SECTION("queued poll") {}
	SECTION("submitted poll") {
		submitted = true;
	}
	SECTION("foreign thread") {
		submitted = true;
		foreign_thread = true;
	}
	SECTION("full submission queue") {
		full_queue = true;
	}
	SECTION("move assignment") {
		replace_watcher = true;
	}
	SECTION("event callback") {
		stop_from_callback = true;
	}
	RingContext context{2};
	REQUIRE(::io_uring_queue_init(16, &context.ring, 0) == 0);
	context.initialized = true;
	conflux::file_io::FileReader reader{&context.ring, &context.completions, [](std::uint32_t slot, std::uint32_t gen) {
											return (std::uint64_t{gen} << 32U) | slot;
										}};
	conflux::file_io::CurrentFileReaderScope const scope{&reader};
	WatchDir directory;
	std::atomic<unsigned> errors{};
	for (unsigned iteration = 0; iteration < 8; ++iteration) {
		conflux::file_watch::FileWatcher watcher;
		watcher.watch_directory(directory.path);
		watcher.on_error([&](std::exception_ptr) { ++errors; });
		if (stop_from_callback) {
			watcher.on_events([&](std::vector<conflux::file_watch::FileEvent>) { watcher.stop(); });
		}
		watcher.start();
		if (submitted) {
			REQUIRE(::io_uring_submit(&context.ring) >= 0);
		}
		if (full_queue) {
			while (::io_uring_sq_space_left(&context.ring) > 0) {
				auto *sqe = ::io_uring_get_sqe(&context.ring);
				REQUIRE(sqe != nullptr);
				::io_uring_prep_nop(sqe);
				::io_uring_sqe_set_data64(sqe, std::numeric_limits<std::uint64_t>::max());
			}
		}
		if (stop_from_callback) {
			std::ofstream output{std::format("{}/event-{}", directory.path, iteration)};
			output << "event";
			REQUIRE(output.good());
		} else if (foreign_thread) {
			std::jthread worker{[&] { watcher.stop(); }};
			worker.join();
		} else {
			if (replace_watcher) {
				watcher = conflux::file_watch::FileWatcher{};
			}
			watcher.stop();
		}
		auto const result = conflux::work::sync_pump_uring_until(
			context.ring,
			context.completions,
			[&] { return context.completions.pending() == 0; },
			std::chrono::seconds{2},
			conflux::file_io::DefaultUdDecoder{});
		CHECK(result.stop == conflux::work::UringPumpStop::completed);
		CHECK(context.completions.pending() == 0);
		watcher.stop();
		CHECK_THROWS_AS(watcher.watch_directory(directory.path), std::logic_error);
		CHECK_THROWS_AS(watcher.start(), std::logic_error);
	}
	CHECK(errors == 0);
}

TEST_CASE(
	"template: watcher move assignment stops the replaced worker",
	"[template][review-regression]") {
	RingContext context;
	REQUIRE(::io_uring_queue_init(16, &context.ring, 0) == 0);
	context.initialized = true;
	conflux::file_io::FileReader reader{
		&context.ring,
		&context.completions,
		[](std::uint32_t slot, std::uint32_t gen) noexcept { return (static_cast<std::uint64_t>(gen) << 32U) | slot; }};
	conflux::file_io::CurrentFileReaderScope const scope{&reader};
	WatchDir old_dir;
	WatchDir new_dir;
	conflux::templates::Environment old_env{old_dir.path};
	conflux::templates::Environment new_env{new_dir.path};
	std::promise<void> reloaded;
	auto completed = reloaded.get_future();
	std::promise<void> new_reloaded;
	auto new_completed = new_reloaded.get_future();
	using conflux::templates::watch::TemplateWatcher;
	using conflux::templates::watch::TemplateWatchOptions;
	TemplateWatcher watcher{old_env, old_dir.path, TemplateWatchOptions{.debounce = std::chrono::milliseconds{0}}};
	TemplateWatcher replacement{new_env, new_dir.path, TemplateWatchOptions{.debounce = std::chrono::milliseconds{0}}};
	auto lifetime = std::make_shared<int>(0);
	auto const old_lifetime = std::weak_ptr<int>{lifetime};
	watcher.on_reload([lifetime, &reloaded] { reloaded.set_value(); });
	lifetime.reset();
	watcher.start();
	watcher.request_reload();
	REQUIRE(completed.wait_for(std::chrono::seconds{2}) == std::future_status::ready);
	watcher = std::move(replacement);
	CHECK(old_lifetime.expired());
	watcher.on_reload([&new_reloaded] { new_reloaded.set_value(); });
	watcher.start();
	watcher.request_reload();
	REQUIRE(new_completed.wait_for(std::chrono::seconds{2}) == std::future_status::ready);
	auto &self = watcher;
	watcher = std::move(self);
	watcher.stop();
}

TEST_CASE(
	"template: throwing reload callbacks are reported and the worker continues",
	"[template][review-regression]") {
	bool fail_reload = false;
	bool fail_reporting = false;
	SECTION("reload callback") {}
	SECTION("failed reload callback") {
		fail_reload = true;
	}
	SECTION("error callback also throws") {
		fail_reporting = true;
	}
	RingContext context;
	REQUIRE(::io_uring_queue_init(16, &context.ring, 0) == 0);
	context.initialized = true;
	conflux::file_io::FileReader reader{
		&context.ring,
		&context.completions,
		[](std::uint32_t slot, std::uint32_t gen) noexcept { return (static_cast<std::uint64_t>(gen) << 32U) | slot; }};
	conflux::file_io::CurrentFileReaderScope const scope{&reader};
	WatchDir directory;
	if (fail_reload) {
		std::ofstream broken{directory.path + "/broken.html"};
		broken << "{% if ok %}broken";
		REQUIRE(broken.good());
	}
	conflux::templates::Environment env{directory.path};
	std::promise<std::exception_ptr> first_error;
	auto reported = first_error.get_future();
	std::promise<void> second_error;
	auto continued = second_error.get_future();
	std::atomic<unsigned> errors{};
	using conflux::templates::watch::TemplateWatcher;
	using conflux::templates::watch::TemplateWatchOptions;
	TemplateWatcher watcher{env, directory.path, TemplateWatchOptions{.debounce = std::chrono::milliseconds{0}}};
	watcher.on_reload([] { throw std::runtime_error{"reload callback failed"}; });
	watcher.on_reload_failed(
		[](conflux::templates::TemplateBuildReport const &) { throw std::runtime_error{"reload callback failed"}; });
	watcher.on_watch_error([&](std::exception_ptr error) {
		auto const count = errors.fetch_add(1, std::memory_order_relaxed) + 1;
		if (count == 1) {
			first_error.set_value(error);
		} else if (count == 2) {
			second_error.set_value();
		}
		if (fail_reporting) {
			throw std::runtime_error{"error callback failed"};
		}
	});
	watcher.start();
	watcher.request_reload();
	REQUIRE(reported.wait_for(std::chrono::seconds{2}) == std::future_status::ready);
	CHECK_THROWS_WITH(std::rethrow_exception(reported.get()), "reload callback failed");
	watcher.request_reload();
	REQUIRE(continued.wait_for(std::chrono::seconds{2}) == std::future_status::ready);
	watcher.stop();
	CHECK(errors == 2);
}

TEST_CASE(
	"template: watcher callbacks can destroy their owner",
	"[template][fresh-review]") {
	bool fail_reload = false;
	SECTION("successful reload") {}
	SECTION("failed reload") {
		fail_reload = true;
	}
	RingContext context;
	REQUIRE(::io_uring_queue_init(16, &context.ring, 0) == 0);
	context.initialized = true;
	conflux::file_io::FileReader reader{
		&context.ring,
		&context.completions,
		[](std::uint32_t slot, std::uint32_t gen) noexcept { return (static_cast<std::uint64_t>(gen) << 32U) | slot; }};
	conflux::file_io::CurrentFileReaderScope const scope{&reader};
	WatchDir dir;
	if (fail_reload) {
		std::ofstream broken{dir.path + "/broken.html"};
		broken << "{% if ok %}broken";
		REQUIRE(broken.good());
	}
	conflux::templates::Environment env{dir.path};
	auto disposed = std::make_shared<std::promise<void>>();
	auto completed = disposed->get_future();
	struct CompletionSignal {
		std::shared_ptr<std::promise<void>> done;
		explicit CompletionSignal(
			std::shared_ptr<std::promise<void>> signal)
			: done{std::move(signal)} {}
		~CompletionSignal() { done->set_value(); }
	};
	std::promise<void> release_callback;
	auto released = release_callback.get_future().share();
	using conflux::templates::watch::TemplateWatcher;
	using conflux::templates::watch::TemplateWatchOptions;
	std::mutex owner_mutex;
	std::shared_ptr<TemplateWatcher> owner;
	auto watcher = std::make_shared<TemplateWatcher>(
		env,
		dir.path,
		TemplateWatchOptions{.debounce = std::chrono::milliseconds{0}});
	owner = watcher;
	{
		auto lifetime = std::make_shared<CompletionSignal>(disposed);
		auto destroy = [lifetime, released, &owner, &owner_mutex] {
			released.wait();
			std::scoped_lock const lock{owner_mutex};
			owner.reset();
		};
		if (fail_reload) {
			watcher->on_reload_failed([destroy](conflux::templates::TemplateBuildReport const &) { destroy(); });
		} else {
			watcher->on_reload(destroy);
		}
	}
	watcher->start();
	watcher->request_reload();
	watcher.reset();
	release_callback.set_value();
	auto const status = completed.wait_for(std::chrono::seconds{2});
	if (status != std::future_status::ready) {
		std::shared_ptr<TemplateWatcher> remaining;
		{
			std::scoped_lock const lock{owner_mutex};
			remaining = owner;
		}
		if (remaining) {
			remaining->stop();
		}
	}
	REQUIRE(status == std::future_status::ready);
	std::scoped_lock const lock{owner_mutex};
	CHECK(owner == nullptr);
}
