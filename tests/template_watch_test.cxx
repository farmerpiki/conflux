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
		auto const result = ::rmdir(path.c_str());
		CHECK(result == 0);
	}
};

} // namespace

TEST_CASE(
	"template: watcher move assignment stops the replaced worker",
	"[template][review-regression]") {
	struct RingContext {
		io_uring ring{};
		conflux::uring::CompletionTable completions{};
		bool initialized = false;
		~RingContext() {
			if (initialized) {
				::io_uring_queue_exit(&ring);
			}
		}
	} context;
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
