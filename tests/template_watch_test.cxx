#include <catch2/catch_test_macros.hpp>
#include <liburing.h>
#include <unistd.h>

import std;
import conflux.templates;
import conflux.templates.watch;
import conflux.file_io;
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
	~RingContext() {
		if (initialized) {
			::io_uring_queue_exit(&ring);
		}
	}
};

} // namespace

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
