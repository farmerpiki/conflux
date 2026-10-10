export module conflux.templates.watch;

import std;
import conflux.types;
import conflux.utils;
import conflux.templates;
import conflux.file_watch;

export namespace conflux::templates::watch {

struct TemplateWatchOptions {
	conflux::file_watch::WatchOptions file_watch{};
	std::chrono::milliseconds debounce{50};
	std::vector<std::string> extensions{".html", ".htm", ".txt"};
	bool reload_on_directory_event = true;
	bool reload_on_overflow = true;
};

class TemplateWatcher {
public:
	TemplateWatcher(Environment &env, std::string template_dir);
	TemplateWatcher(Environment &env, std::string template_dir, TemplateWatchOptions options);
	~TemplateWatcher();
	TemplateWatcher(TemplateWatcher const &) = delete;
	TemplateWatcher &operator =(TemplateWatcher const &) = delete;
	TemplateWatcher(TemplateWatcher &&) noexcept = default;
	TemplateWatcher &operator =(TemplateWatcher &&other) noexcept;

	void on_reload(std::function<void()> cb);
	void on_reload_failed(std::function<void(TemplateBuildReport const &)> cb);
	void on_watch_error(std::function<void(std::exception_ptr)> cb);
	void start();
	void stop() noexcept;
	void request_reload();

private:
	struct Impl;
	std::shared_ptr<Impl> impl_;
};

} // namespace conflux::templates::watch

namespace conflux::templates::watch {

static bool extension_allowed(
	std::string const &path,
	std::vector<std::string> const &extensions) {
	if (extensions.empty()) {
		return true;
	}
	auto const ext = std::filesystem::path{path}.extension().string();
	return std::find(extensions.begin(), extensions.end(), ext) != extensions.end();
}

struct TemplateWatcher::Impl {
	Environment *env = nullptr;
	std::string template_dir;
	TemplateWatchOptions options;
	std::unique_ptr<conflux::file_watch::FileWatcher> watcher;
	std::jthread worker;
	std::mutex mtx;
	std::condition_variable_any cv;
	std::function<void()> on_reload_cb;
	std::function<void(TemplateBuildReport const &)> on_reload_failed_cb;
	std::function<void(std::exception_ptr)> on_watch_error_cb;
	bool started = false;
	bool stopped = false;
	bool dirty = false;

	Impl(
		Environment &env_,
		std::string template_dir_,
		TemplateWatchOptions options_)
		: env{&env_}
		, template_dir{std::move(template_dir_)}
		, options{std::move(options_)} {}

	~Impl() { stop(); }

	void emit_reload() {
		std::function<void()> cb;
		{
			std::scoped_lock const lk{mtx};
			cb = on_reload_cb;
		}
		if (cb) {
			cb();
		}
	}

	void emit_reload_failed(
		TemplateBuildReport const &report) {
		std::function<void(TemplateBuildReport const &)> cb;
		{
			std::scoped_lock const lk{mtx};
			cb = on_reload_failed_cb;
		}
		if (cb) {
			cb(report);
		}
	}

	void emit_watch_error(
		std::exception_ptr eptr) {
		std::function<void(std::exception_ptr)> cb;
		{
			std::scoped_lock const lk{mtx};
			cb = on_watch_error_cb;
		}
		if (cb) {
			cb(eptr);
		}
	}

	[[nodiscard]] bool should_reload(
		conflux::file_watch::FileEvent const &ev) const {
		if (ev.kind == conflux::file_watch::FileEventKind::overflow) {
			return options.reload_on_overflow;
		}
		if (ev.is_directory) {
			return options.reload_on_directory_event;
		}
		return extension_allowed(ev.path, options.extensions);
	}

	void mark_dirty() {
		{
			std::scoped_lock const lk{mtx};
			if (stopped) {
				return;
			}
			dirty = true;
		}
		cv.notify_one();
	}

	void reload_loop(
		std::stop_token stop) {
		std::unique_lock lk{mtx};
		for (;;) {
			cv.wait(lk, stop, [this, &stop] { return dirty || stop.stop_requested(); });
			if (stop.stop_requested()) {
				break;
			}
			dirty = false;
			auto const debounce = options.debounce;
			if (debounce.count() > 0) {
				auto deadline = std::chrono::steady_clock::now() + debounce;
				while (!stop.stop_requested() && cv.wait_until(lk, stop, deadline, [this] { return dirty; })) {
					dirty = false;
					deadline = std::chrono::steady_clock::now() + debounce;
				}
			}
			if (stop.stop_requested()) {
				break;
			}
			lk.unlock();
			try {
				auto result = env->blocking_reload_all_checked();
				if (result) {
					emit_reload();
				} else {
					emit_reload_failed(result.error());
				}
			} catch (...) {
				try {
					emit_watch_error(std::current_exception());
				} catch (...) { conflux::utils::eprintln("TemplateWatcher::reload_loop: error callback threw"); }
			}
			lk.lock();
		}
	}

	void start(
		std::shared_ptr<Impl> const &self) {
		{
			std::scoped_lock const lk{mtx};
			if (started) {
				return;
			}
			started = true;
			stopped = false;
			dirty = false;
		}
		try {
			auto fw = std::make_unique<conflux::file_watch::FileWatcher>();
			fw->watch_directory(template_dir, options.file_watch);
			auto weak = std::weak_ptr<Impl>{self};
			fw->on_events([weak](std::vector<conflux::file_watch::FileEvent> const &events) {
				auto locked = weak.lock();
				if (!locked) {
					return;
				}
				for (auto const &ev: events) {
					if (locked->should_reload(ev)) {
						locked->mark_dirty();
						return;
					}
				}
			});
			fw->on_error([weak](std::exception_ptr eptr) {
				auto locked = weak.lock();
				if (locked) {
					locked->emit_watch_error(std::move(eptr));
				}
			});
			{
				std::scoped_lock const lk{mtx};
				watcher = std::move(fw);
				worker = std::jthread{[weak](std::stop_token stop) {
					auto locked = weak.lock();
					if (locked) {
						locked->reload_loop(stop);
					}
				}};
			}
			watcher->start();
		} catch (...) {
			stop();
			throw;
		}
	}

	void stop() noexcept {
		{
			std::scoped_lock const lk{mtx};
			if (stopped && !started) {
				return;
			}
			stopped = true;
			started = false;
			dirty = false;
		}
		cv.notify_all();
		if (watcher) {
			watcher->stop();
		}
		if (worker.joinable()) {
			worker.request_stop();
			cv.notify_all();
			if (worker.get_id() != std::this_thread::get_id()) {
				worker.join();
			} else {
				worker.detach();
			}
		}
		watcher.reset();
	}
};

TemplateWatcher::TemplateWatcher(
	Environment &env,
	std::string template_dir)
	: TemplateWatcher{env, std::move(template_dir), {}} {}

TemplateWatcher::TemplateWatcher(
	Environment &env,
	std::string template_dir,
	TemplateWatchOptions options)
	: impl_{std::make_shared<Impl>(env, std::move(template_dir), std::move(options))} {}

TemplateWatcher::~TemplateWatcher() {
	stop();
}

TemplateWatcher &TemplateWatcher::operator =(
	TemplateWatcher &&other) noexcept {
	if (this != &other) {
		stop();
		impl_ = std::move(other.impl_);
	}
	return *this;
}

void TemplateWatcher::on_reload(
	std::function<void()> cb) {
	std::scoped_lock const lk{impl_->mtx};
	impl_->on_reload_cb = std::move(cb);
}

void TemplateWatcher::on_reload_failed(
	std::function<void(TemplateBuildReport const &)> cb) {
	std::scoped_lock const lk{impl_->mtx};
	impl_->on_reload_failed_cb = std::move(cb);
}

void TemplateWatcher::on_watch_error(
	std::function<void(std::exception_ptr)> cb) {
	std::scoped_lock const lk{impl_->mtx};
	impl_->on_watch_error_cb = std::move(cb);
}

void TemplateWatcher::start() {
	impl_->start(impl_);
}

void TemplateWatcher::stop() noexcept {
	if (impl_) {
		impl_->stop();
	}
}

void TemplateWatcher::request_reload() {
	impl_->mark_dirty();
}

} // namespace conflux::templates::watch
