module;
#include <memory>

export module conflux.pg.pool;

import std;
import conflux.types;
import conflux.pg.types;
import conflux.pg.result;
import conflux.pg.connection;
import conflux.work;
import conflux.uring.timeout;
import conflux.file_io;

namespace conflux::pg {
namespace root = conflux::work::root;
using conflux::work::Cancelled;
using conflux::work::WorkPool;
using conflux::work::WorkPoolOptions;
export struct TxOptions {
	enum class Iso : std::uint8_t {
		ReadCommitted,
		RepeatableRead,
		Serializable,
	};
	Iso iso{Iso::ReadCommitted};
	bool read_only{false};
	bool deferrable{false};
	int max_retries{3};
};
namespace detail {

template<class T>
struct awaitable_value;
template<class T>
struct awaitable_value<root::Task<T>> {
	using type = T;
};

template<class T>
using awaitable_value_t = typename awaitable_value<T>::type;
inline std::string begin_sql(
	TxOptions const &opt) {
	std::string s = "BEGIN";
	switch (opt.iso) {
	case TxOptions::Iso::RepeatableRead: s += " ISOLATION LEVEL REPEATABLE READ"; break;
	case TxOptions::Iso::Serializable  : s += " ISOLATION LEVEL SERIALIZABLE"; break;
	default                            : break;
	}
	if (opt.read_only) {
		s += " READ ONLY";
	}
	if (opt.deferrable) {
		s += " DEFERRABLE";
	}
	return s;
}
inline std::chrono::milliseconds retry_backoff(
	int attempt) noexcept {
	constexpr int base_ms = 100;
	constexpr int cap_ms = 2000;
	return std::chrono::milliseconds{std::min(base_ms << std::min(attempt, 4), cap_ms)};
}
inline void ignore_best_effort_failure() noexcept {}

} // namespace detail
export struct PoolConfig {
	ConnectParams conn{};
	std::size_t min_connections{1};
	std::size_t max_connections{8};
	std::chrono::milliseconds acquire_timeout{std::chrono::seconds{5}};
	std::function<root::Task<void>(Connection &)> on_acquire{};
	std::size_t max_waiters{65536};
};
export class Pool : public std::enable_shared_from_this<Pool> {
public:
	class Lease {
		std::shared_ptr<Pool> pool_{};
		std::shared_ptr<Connection> conn_{};

		friend class Pool;
		Lease(
			std::shared_ptr<Pool> p,
			std::shared_ptr<Connection> c) noexcept
			: pool_{std::move(p)}
			, conn_{std::move(c)} {}
		void release_() noexcept {
			if (pool_ && conn_) {
				auto pool = std::move(pool_);
				auto *owner = pool.get();
				owner->return_(std::move(conn_), std::move(pool));
			}
			pool_.reset();
		}

	public:
		Lease() = default;
		Lease(Lease const &) = delete;
		Lease &operator =(Lease const &) = delete;
		Lease(Lease &&) noexcept = default;
		Lease &operator =(
			Lease &&other) noexcept {
			if (this != &other) {
				release_();
				pool_ = std::move(other.pool_);
				conn_ = std::move(other.conn_);
			}
			return *this;
		}
		~Lease() { release_(); }
		[[nodiscard]] Connection &operator *() const noexcept { return *conn_; }
		[[nodiscard]] Connection *operator ->() const noexcept { return conn_.get(); }
		[[nodiscard]] explicit operator bool() const noexcept { return static_cast<bool>(conn_); }
	};
	struct Waiter {
		std::shared_ptr<root::TaskSource<Lease>> src;
		std::atomic_bool active{true};
		std::atomic_bool cancel_requested{false};
		conflux::file_io::FileReader *reader{};
		std::uint64_t timeout_user_data{};
		std::atomic_bool timeout_armed{false};
		std::list<std::shared_ptr<Waiter>>::iterator position{};
		bool queued{false};
		explicit Waiter(
			std::shared_ptr<root::TaskSource<Lease>> s) noexcept
			: src{std::move(s)} {}
	};
	static std::shared_ptr<Pool> create(PoolConfig cfg);
	~Pool() { close(); }
	Pool(Pool const &) = delete;
	Pool &operator =(Pool const &) = delete;
	Pool(Pool &&) = delete;
	Pool &operator =(Pool &&) = delete;

	root::Task<Lease> acquire();
	void close() noexcept;
	[[nodiscard]] std::size_t total() const noexcept { return total_.load(std::memory_order_acquire); }
	[[nodiscard]] std::size_t idle() const noexcept { return idle_.size(); }

private:
	explicit Pool(
		PoolConfig cfg)
		: cfg_{std::move(cfg)}
		, owner_{std::this_thread::get_id()} {
		if (auto *reader = conflux::file_io::current_file_reader()) {
			owner_lane_ = reader->owner_lane();
		}
	}
	void return_(std::shared_ptr<Connection> conn, std::shared_ptr<Pool> keep_alive) noexcept;
	void try_dispatch_waiters_();
	void grow_if_needed_();
	void start_connection_(std::shared_ptr<root::TaskSource<Lease>> src = {});
	void remove_waiter_(std::shared_ptr<Waiter> const &waiter) noexcept;
	void cancel_waiter_(std::shared_ptr<Waiter> const &waiter) noexcept;
	void cancel_waiter_timeout_(std::shared_ptr<Waiter> const &waiter) noexcept;
	void dispatch_lease_(
		std::shared_ptr<root::TaskSource<Lease>> const &src,
		std::shared_ptr<Connection> conn) noexcept;

	PoolConfig cfg_{};
	std::thread::id owner_{};
	std::vector<std::shared_ptr<Connection>> idle_{};
	std::list<std::shared_ptr<Waiter>> waiters_{};
	std::shared_ptr<conflux::work::RingLane> owner_lane_{};
	bool dispatching_{false};
	std::atomic_size_t total_{0};
	bool closed_{false};
};
export template<class Body>
	requires requires(Body &b, Connection &c) {
		typename detail::awaitable_value<std::invoke_result_t<Body &, Connection &>>::type;
	}
auto with_transaction(
	Connection &c,
	TxOptions opt,
	Body body) -> root::Task<detail::awaitable_value_t<std::invoke_result_t<Body &, Connection &>>> {
	using R = detail::awaitable_value_t<std::invoke_result_t<Body &, Connection &>>;
	std::string const begin_stmt = detail::begin_sql(opt);
	for (int attempt = 0;; ++attempt) {
		if (attempt > 0) {
			if (auto *reader = conflux::file_io::current_file_reader(); reader != nullptr) {
				co_await conflux::uring::async_timeout(
					reader->ring(),
					*reader->completions(),
					[reader](std::uint32_t slot, std::uint32_t gen) noexcept { return reader->encode_ud(slot, gen); },
					detail::retry_backoff(attempt - 1));
			}
		}
		co_await c.query(begin_stmt);
		std::exception_ptr err{};
		if constexpr (std::same_as<R, void>) {
			try {
				co_await body(c);
			} catch (...) { err = std::current_exception(); }
			if (!err) {
				try {
					co_await c.query("COMMIT");
					co_return;
				} catch (...) { err = std::current_exception(); }
			}
		} else {
			std::optional<R> result{};
			try {
				result.emplace(co_await body(c));
			} catch (...) { err = std::current_exception(); }
			if (!err) {
				try {
					co_await c.query("COMMIT");
					co_return std::move(*result);
				} catch (...) { err = std::current_exception(); }
			}
		}
		try {
			co_await c.query("ROLLBACK");
		} catch (...) { detail::ignore_best_effort_failure(); }
		bool const retryable = [&] {
			try {
				std::rethrow_exception(err);
			} catch (PgError const &e) {
				return (e.is_serialization() || e.is_deadlock()) && attempt < opt.max_retries;
			} catch (...) { detail::ignore_best_effort_failure(); }
			return false;
		}();
		if (!retryable) {
			std::rethrow_exception(err);
		}
	}
}
export template<class Body>
	requires requires(Body &b, Connection &c) {
		typename detail::awaitable_value<std::invoke_result_t<Body &, Connection &>>::type;
	}
auto with_transaction(
	Pool &p,
	TxOptions opt,
	Body body) -> root::Task<detail::awaitable_value_t<std::invoke_result_t<Body &, Connection &>>> {
	using R = detail::awaitable_value_t<std::invoke_result_t<Body &, Connection &>>;
	auto lease = co_await p.acquire();
	if constexpr (std::same_as<R, void>) {
		co_await with_transaction(*lease, opt, std::forward<Body>(body));
	} else {
		co_return co_await with_transaction(*lease, opt, std::forward<Body>(body));
	}
}
// ===========================================================================
// Pool implementation
// ===========================================================================

std::shared_ptr<Pool> Pool::create(
	PoolConfig cfg) {
	if (cfg.max_connections == 0) {
		throw std::invalid_argument{"conflux.pg: max_connections must be positive"};
	}
	if (cfg.min_connections > cfg.max_connections) {
		throw std::invalid_argument{"conflux.pg: min_connections exceeds max_connections"};
	}
	if (cfg.conn.cancel_pool == nullptr) {
		cfg.conn.cancel_pool = std::make_shared<WorkPool>(WorkPoolOptions{.threads = 1});
	}
	auto p = std::shared_ptr<Pool>(new Pool{std::move(cfg)});
	p->grow_if_needed_();
	return p;
}
// NOLINTNEXTLINE(bugprone-exception-escape) — try-block guards the only throwing call.
void Pool::close() noexcept {
	if (closed_) {
		return;
	}
	closed_ = true;
	while (!waiters_.empty()) {
		auto waiter = waiters_.front();
		remove_waiter_(waiter);
		if (waiter->active.exchange(false, std::memory_order_acq_rel)) {
			cancel_waiter_timeout_(waiter);
			auto _ = waiter->src->try_set_cancelled(root::work_errc::cancelled_requested);
		}
	}
	idle_.clear();
}
root::Task<Pool::Lease> Pool::acquire() {
	auto [task, shared_src] = root::make_shared_task_source<Lease>(root::SubmitOptions{.enable_cancellation = false});
	if (std::this_thread::get_id() != owner_) {
		auto _ = shared_src->try_set_exception(
			std::make_exception_ptr(PgError{"conflux.pg: pool acquire off owner std::thread"}));
		return std::move(task);
	}
	if (closed_) {
		auto _ = shared_src->try_set_exception(std::make_exception_ptr(PgError{"conflux.pg: pool closed"}));
		return std::move(task);
	}
	if (!waiters_.empty()) {
		try_dispatch_waiters_();
		if (closed_) {
			auto _ = shared_src->try_set_exception(std::make_exception_ptr(PgError{"conflux.pg: pool closed"}));
			return std::move(task);
		}
	}
	if (!idle_.empty()) {
		auto conn = std::move(idle_.back());
		idle_.pop_back();
		dispatch_lease_(shared_src, std::move(conn));
		return std::move(task);
	}
	if (total_ < cfg_.max_connections && waiters_.empty()) {
		start_connection_(shared_src);
		return std::move(task);
	}
	if (waiters_.size() >= cfg_.max_waiters) {
		auto _ = shared_src->try_set_exception(std::make_exception_ptr(PgError{"conflux.pg: acquire queue full"}));
		return std::move(task);
	}
	auto *reader = conflux::file_io::current_file_reader();
	if (reader == nullptr) {
		auto _ = shared_src->try_set_exception(
			std::make_exception_ptr(PgError{"conflux.pg: no current FileReader for queued acquire"}));
		return std::move(task);
	}
	auto waiter = std::make_shared<Waiter>(shared_src);
	waiter->reader = reader;
	waiter->position = waiters_.insert(waiters_.end(), waiter);
	waiter->queued = true;
	owner_lane_ = reader->owner_lane();
	std::weak_ptr<Pool> const weak_pool{shared_from_this()};
	std::weak_ptr<Waiter> const weak_waiter{waiter};
	if (cfg_.acquire_timeout.count() > 0) {
		auto armed = conflux::uring::async_timeout_with_user_data(
			reader->ring(),
			*reader->completions(),
			[reader](std::uint32_t slot, std::uint32_t gen) noexcept { return reader->encode_ud(slot, gen); },
			cfg_.acquire_timeout);
		waiter->timeout_user_data = armed.user_data;
		waiter->timeout_armed.store(armed.armed, std::memory_order_release);
		[](std::weak_ptr<Pool> pool, std::shared_ptr<Waiter> waiter, root::Task<void> timeout) -> root::Task<void> {
			std::exception_ptr error;
			try {
				co_await std::move(timeout);
				error = std::make_exception_ptr(PgError{"conflux.pg: acquire timeout"});
			} catch (std::exception const &ex) {
				error =
					std::make_exception_ptr(PgError{std::format("conflux.pg: acquire timer failed: {}", ex.what())});
			} catch (...) { error = std::current_exception(); }
			waiter->timeout_armed.store(false, std::memory_order_release);
			if (waiter->active.exchange(false, std::memory_order_acq_rel)) {
				if (auto owner = pool.lock()) {
					owner->remove_waiter_(waiter);
				}
				if (waiter->cancel_requested.load(std::memory_order_acquire)) {
					auto _ = waiter->src->try_set_cancelled(root::work_errc::cancelled_requested);
				} else {
					auto _ = waiter->src->try_set_exception(std::move(error));
				}
			}
		}(weak_pool, waiter, std::move(armed.task))
																									  .detach();
	}
	auto _ = shared_src->install_cancel_hook([weak_pool, weak_waiter, lane = owner_lane_](root::CancelReason) noexcept {
		if (auto waiter = weak_waiter.lock()) {
			waiter->cancel_requested.store(true, std::memory_order_release);
			bool const queued = lane->enqueue([weak_pool, waiter] {
				if (auto pool = weak_pool.lock()) {
					pool->cancel_waiter_(waiter);
				}
			});
			if (!queued) {
				root::emit_carrier_diagnostic("conflux.pg: acquire cancellation owner enqueue failed");
				std::terminate();
			}
		}
	});
	return std::move(task);
}
// NOLINTNEXTLINE(bugprone-exception-escape) — try-block guards the only throwing call.
void Pool::return_(
	std::shared_ptr<Connection> conn,
	std::shared_ptr<Pool> keep_alive) noexcept {
	if (std::this_thread::get_id() != owner_) {
		if (conn) {
			struct ReturnState {
				std::shared_ptr<Pool> pool;
				std::shared_ptr<Connection> conn;
			};
			auto pending = std::make_shared<ReturnState>(ReturnState{std::move(keep_alive), std::move(conn)});
			auto lane = owner_lane_;
			bool const queued = lane->enqueue([pending]() mutable {
				auto self = std::move(pending->pool);
				auto conn = std::move(pending->conn);
				conn->close();
				if (self.use_count() == 1) {
					self->close();
				}
				self->return_(std::move(conn), self);
			});
			if (!queued) {
				root::emit_carrier_diagnostic("conflux.pg: lease return owner enqueue failed");
				std::terminate();
			}
		}
		return;
	}
	if (closed_ || !conn || !conn->ok()) {
		if (conn) {
			conn->close();
		}
		if (total_ > 0) {
			total_.fetch_sub(1, std::memory_order_acq_rel);
		}
	} else {
		idle_.push_back(std::move(conn));
	}
	try {
		try_dispatch_waiters_();
	} catch (...) { detail::ignore_best_effort_failure(); }
}
// NOLINTNEXTLINE(misc-no-recursion) — mutual indirect recursion through Lease RAII and async on_acquire boundary; no
// stack cycle in steady state.
void Pool::remove_waiter_(
	std::shared_ptr<Waiter> const &waiter) noexcept {
	if (!waiter->queued) {
		return;
	}
	waiter->queued = false;
	waiters_.erase(waiter->position);
}
void Pool::cancel_waiter_(
	std::shared_ptr<Waiter> const &waiter) noexcept {
	if (!waiter->active.exchange(false, std::memory_order_acq_rel)) {
		return;
	}
	remove_waiter_(waiter);
	cancel_waiter_timeout_(waiter);
	auto _ = waiter->src->try_set_cancelled(root::work_errc::cancelled_requested);
}
void Pool::try_dispatch_waiters_() {
	if (dispatching_ || closed_) {
		return;
	}
	dispatching_ = true;
	try {
		while (!closed_ && !waiters_.empty() && (!idle_.empty() || total_ < cfg_.max_connections)) {
			auto waiter = waiters_.front();
			if (waiter->cancel_requested.load(std::memory_order_acquire)) {
				cancel_waiter_(waiter);
				continue;
			}
			remove_waiter_(waiter);
			if (!waiter->active.exchange(false, std::memory_order_acq_rel)) {
				continue;
			}
			cancel_waiter_timeout_(waiter);
			if (!idle_.empty()) {
				auto conn = std::move(idle_.back());
				idle_.pop_back();
				dispatch_lease_(waiter->src, std::move(conn));
			} else {
				start_connection_(waiter->src);
			}
		}
	} catch (...) {
		dispatching_ = false;
		throw;
	}
	dispatching_ = false;
}
void Pool::cancel_waiter_timeout_(
	std::shared_ptr<Waiter> const &waiter) noexcept {
	if (waiter->reader == nullptr || !waiter->timeout_armed.exchange(false, std::memory_order_acq_rel)) {
		return;
	}
	auto *reader = waiter->reader;
	auto const user_data = waiter->timeout_user_data;
	[](conflux::file_io::FileReader *reader, std::uint64_t user_data) -> root::Task<void> {
		try {
			co_await conflux::uring::async_timeout_remove(
				reader->ring(),
				*reader->completions(),
				[reader](std::uint32_t slot, std::uint32_t gen) noexcept { return reader->encode_ud(slot, gen); },
				user_data);
		} catch (...) { detail::ignore_best_effort_failure(); }
	}(reader, user_data)
																			 .detach();
	waiter->timeout_user_data = 0;
}
void Pool::start_connection_(
	std::shared_ptr<root::TaskSource<Lease>> src) {
	if (!owner_lane_) {
		if (auto *reader = conflux::file_io::current_file_reader()) {
			owner_lane_ = reader->owner_lane();
		}
	}
	auto task = Connection::connect(cfg_.conn);
	if (!src && task.control().ready()) {
		auto conn = root::join_ready(std::move(task)).value();
		idle_.push_back(std::move(conn));
		total_.fetch_add(1, std::memory_order_acq_rel);
		return;
	}
	total_.fetch_add(1, std::memory_order_acq_rel);
	[](std::shared_ptr<Pool> self,
	   std::shared_ptr<root::TaskSource<Lease>> src,
	   root::Task<std::shared_ptr<Connection>> task) -> root::Task<void> {
		try {
			auto conn = co_await std::move(task);
			if (self->closed_) {
				self->total_.fetch_sub(1, std::memory_order_acq_rel);
				if (src) {
					auto _ = src->try_set_cancelled(root::work_errc::cancelled_requested);
				}
				co_return;
			}
			if (src) {
				self->dispatch_lease_(src, std::move(conn));
			} else {
				self->idle_.push_back(std::move(conn));
			}
		} catch (...) {
			self->total_.fetch_sub(1, std::memory_order_acq_rel);
			if (src) {
				auto _ = src->try_set_exception(std::current_exception());
			}
		}
		self->try_dispatch_waiters_();
	}(shared_from_this(), std::move(src), std::move(task))
															.detach();
}
void Pool::grow_if_needed_() {
	auto const missing = cfg_.min_connections - total_.load(std::memory_order_acquire);
	for (std::size_t i = 0; i < missing; ++i) {
		start_connection_();
	}
}
// NOLINTNEXTLINE(bugprone-exception-escape,misc-no-recursion)
void Pool::dispatch_lease_(
	std::shared_ptr<root::TaskSource<Lease>> const &src,
	std::shared_ptr<Connection> conn) noexcept {
	if (!cfg_.on_acquire) {
		// If commit fails (waiter timed out), ~Lease fires → return_ → try_dispatch_waiters_.
		auto _ = src->try_set_value(
			root::Success<Lease>{
				Lease{shared_from_this(), std::move(conn)}
        });
		return;
	}
	auto self = shared_from_this();
	try {
		[](std::shared_ptr<Pool> self,
		   std::shared_ptr<root::TaskSource<Lease>> src,
		   std::shared_ptr<Connection> conn,
		   root::Task<void> on_acq_task) -> root::Task<void> {
			try {
				co_await std::move(on_acq_task);
				if (self->closed_) {
					conn->close();
					self->total_.fetch_sub(1, std::memory_order_acq_rel);
					auto _ = src->try_set_cancelled(root::work_errc::cancelled_requested);
					co_return;
				}
				auto _ = src->try_set_value(
					root::Success<Lease>{
						Lease{self, std::move(conn)}
                });
			} catch (Cancelled const &) {
				conn->close();
				self->total_.fetch_sub(1, std::memory_order_acq_rel);
				auto _ = src->try_set_cancelled(root::work_errc::cancelled_requested);
			} catch (...) {
				conn->close();
				self->total_.fetch_sub(1, std::memory_order_acq_rel);
				auto _ = src->try_set_exception(std::current_exception());
			}
			self->try_dispatch_waiters_();
		}(self, src, conn, cfg_.on_acquire(*conn))
												.detach();
	} catch (...) {
		conn->close();
		self->total_.fetch_sub(1, std::memory_order_acq_rel);
		auto _ = src->try_set_exception(std::current_exception());
		try_dispatch_waiters_();
	}
}

} // namespace conflux::pg
