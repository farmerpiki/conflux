module;
#include <cstring>
#include <libpq-fe.h>
#include <poll.h>

module conflux.pg.connection;

import std;
import conflux.file_io;
import conflux.pg.params;
import conflux.pg.result;
import conflux.pg.types;
import conflux.work;

namespace conflux::pg {
namespace root = conflux::work::root;
using conflux::uring::IoResult;

void Pipeline::start_wire_sync_(
	std::shared_ptr<SyncState> const &st) {
	auto const pipe = st->pipe;
	if (!pipe || pipe->closed || !pipe->conn || !pipe->conn->conn_) {
		fail_wire_sync_(st, std::make_exception_ptr(PgError{"conflux.pg: pipeline closed"}));
		if (pipe && pipe->conn) {
			pipe->conn->op_done_();
		}
		return;
	}
#if !defined(LIBPQ_HAS_PIPELINING)
	fail_wire_sync_(st, std::make_exception_ptr(PgError{"conflux.pg: libpq pipeline mode unavailable"}));
	pipe->conn->op_done_();
#else
	auto const conn = pipe->conn;
	if (::PQenterPipelineMode(conn->conn_.get()) == 0) {
		fail_wire_sync_(
			st,
			std::make_exception_ptr(detail::from_conn(conn->conn_.get(), "conflux.pg: PQenterPipelineMode")));
		conn->op_done_();
		return;
	}
	st->entered_pipeline = true;
	std::unordered_map<std::string, std::shared_ptr<StatementCache::Entry const>> planned_prepares;
	while (!st->batch.empty()) {
		auto &item = st->batch.front();
		int send = 0;
		if (item.kind == PendingKind::exec_cached) {
			if (!item.stmt || !item.stmt->sql) {
				auto _ =
					item.dst->try_set_exception(std::make_exception_ptr(PgError{"conflux.pg: null cached statement"}));
				st->batch.pop_front();
				continue;
			}
			if (item.stmt->name.find('\0') != std::string::npos || item.stmt->sql->find('\0') != std::string::npos) {
				fail_wire_sync_(st, std::make_exception_ptr(PgError{"conflux.pg: SQL or statement name contains NUL"}));
				conn->op_done_();
				return;
			}
			if (auto prepared = conn->prepared_statements_.find(item.stmt->name);
				prepared != conn->prepared_statements_.end()) {
				if (!same_statement_identity(*prepared->second, *item.stmt)) {
					fail_wire_sync_(st, statement_name_collision(item.stmt->name));
					conn->op_done_();
					return;
				}
			} else if (auto planned = planned_prepares.find(item.stmt->name); planned != planned_prepares.end()) {
				if (!same_statement_identity(*planned->second, *item.stmt)) {
					fail_wire_sync_(st, statement_name_collision(item.stmt->name));
					conn->op_done_();
					return;
				}
			} else {
				send = ::PQsendPrepare(
					conn->conn_.get(),
					item.stmt->name.c_str(),
					item.stmt->sql->c_str(),
					static_cast<int>(item.stmt->param_types.size()),
					item.stmt->param_types.empty() ? nullptr : item.stmt->param_types.data());
				if (send == 0) {
					fail_wire_sync_(
						st,
						std::make_exception_ptr(detail::from_conn(conn->conn_.get(), "conflux.pg: PQsendPrepare")));
					conn->op_done_();
					return;
				}
				planned_prepares.emplace(item.stmt->name, item.stmt);
				st->wire_results.push_back(
					WireResult{
						.kind = WireResultKind::prepare,
						.dst = item.dst,
						.label = "conflux.pg: pipeline prepare",
						.prepared_name = item.stmt->name,
						.stmt = item.stmt,
					});
			}
			int const n = item.params.count();
			send = ::PQsendQueryPrepared(
				conn->conn_.get(),
				item.stmt->name.c_str(),
				n,
				item.params.values(),
				item.params.lengths(),
				item.params.formats(),
				item.params.result_format());
			if (send == 0) {
				fail_wire_sync_(
					st,
					std::make_exception_ptr(detail::from_conn(conn->conn_.get(), "conflux.pg: PQsendQueryPrepared")));
				conn->op_done_();
				return;
			}
		} else {
			if (item.sql.find('\0') != std::string::npos) {
				fail_wire_sync_(st, std::make_exception_ptr(PgError{"conflux.pg: SQL contains NUL"}));
				conn->op_done_();
				return;
			}
			int const n = item.params.count();
			send = ::PQsendQueryParams(
				conn->conn_.get(),
				item.sql.c_str(),
				n,
				item.params.types(),
				item.params.values(),
				item.params.lengths(),
				item.params.formats(),
				item.params.result_format());
			if (send == 0) {
				fail_wire_sync_(
					st,
					std::make_exception_ptr(detail::from_conn(conn->conn_.get(), "conflux.pg: PQsendQueryParams")));
				conn->op_done_();
				return;
			}
		}
		st->wire_results.push_back(
			WireResult{
				.kind = WireResultKind::query,
				.dst = item.dst,
				.label = "conflux.pg: pipeline query",
			});
		st->batch.pop_front();
	}
	if (::PQpipelineSync(conn->conn_.get()) == 0) {
		fail_wire_sync_(
			st,
			std::make_exception_ptr(detail::from_conn(conn->conn_.get(), "conflux.pg: PQpipelineSync")));
		conn->op_done_();
		return;
	}
	after_wire_send_drive_flush_(st);
#endif
}
void Pipeline::after_wire_send_drive_flush_(
	std::shared_ptr<SyncState> const &st) {
#if defined(LIBPQ_HAS_PIPELINING)
	auto const pipe = st->pipe;
	auto const conn = pipe ? pipe->conn : nullptr;
	if (!conn || !conn->conn_) {
		fail_wire_sync_(st, std::make_exception_ptr(PgError{"conflux.pg: connection closed"}));
		if (conn) {
			conn->op_done_();
		}
		return;
	}
	int const f = ::PQflush(conn->conn_.get());
	if (f < 0) {
		fail_wire_sync_(st, std::make_exception_ptr(detail::from_conn(conn->conn_.get(), "conflux.pg: PQflush")));
		conn->op_done_();
		return;
	}
	if (f == 0) {
		drive_wire_consume_loop_(st);
		return;
	}
	int const fd = ::PQsocket(conn->conn_.get());
	auto self = conn;
	bool const armed = conn->reader_->poll_add_oneshot(fd, POLLOUT, [self, st](IoResult r) mutable {
		if (self->closed_) {
			fail_wire_sync_(st, std::make_exception_ptr(PgError{"conflux.pg: connection closed"}));
			self->op_done_();
			return;
		}
		if (r.res < 0) {
			fail_wire_sync_(
				st,
				std::make_exception_ptr(PgError{std::format("conflux.pg: poll write: {}", strerror(-r.res))}));
			self->op_done_();
			return;
		}
		after_wire_send_drive_flush_(st);
	});
	if (!armed) {
		fail_wire_sync_(st, std::make_exception_ptr(PgError{"conflux.pg: io_uring SQ full"}));
		conn->op_done_();
	}
#else
	(void)st;
#endif
}
void Pipeline::drive_wire_consume_loop_(
	std::shared_ptr<SyncState> const &st) {
#if defined(LIBPQ_HAS_PIPELINING)
	auto const pipe = st->pipe;
	auto const conn = pipe ? pipe->conn : nullptr;
	if (!conn || !conn->conn_) {
		fail_wire_sync_(st, std::make_exception_ptr(PgError{"conflux.pg: connection closed"}));
		if (conn) {
			conn->op_done_();
		}
		return;
	}
	if (::PQconsumeInput(conn->conn_.get()) == 0) {
		fail_wire_sync_(
			st,
			std::make_exception_ptr(detail::from_conn(conn->conn_.get(), "conflux.pg: PQconsumeInput")));
		conn->op_done_();
		return;
	}
	bool retried_after_null = false;
	while (::PQisBusy(conn->conn_.get()) == 0) {
		PGResultPtr next{::PQgetResult(conn->conn_.get())};
		if (!next) {
			if (!retried_after_null) {
				retried_after_null = true;
				continue;
			}
			break;
		}
		retried_after_null = false;
		auto const status = ::PQresultStatus(next.get());
		if (status == PGRES_PIPELINE_SYNC) {
			if (st->next_wire_result != st->wire_results.size()) {
				fail_wire_sync_(st, std::make_exception_ptr(PgError{"conflux.pg: pipeline sync before all results"}));
				conn->op_done_();
				return;
			}
			if (::PQexitPipelineMode(conn->conn_.get()) == 0) {
				fail_wire_sync_(
					st,
					std::make_exception_ptr(detail::from_conn(conn->conn_.get(), "conflux.pg: PQexitPipelineMode")));
				conn->op_done_();
				return;
			}
			st->entered_pipeline = false;
			auto _ = st->done->try_set_value(root::Success<void>{});
			finish_sync_(pipe, true);
			conn->op_done_();
			return;
		}
		if (st->next_wire_result >= st->wire_results.size()) {
			fail_wire_sync_(st, std::make_exception_ptr(PgError{"conflux.pg: std::unexpected extra pipeline result"}));
			conn->op_done_();
			return;
		}
		auto &wire = st->wire_results[st->next_wire_result++];
		if (status == PGRES_PIPELINE_ABORTED) {
			auto _ = wire.dst->try_set_exception(
				std::make_exception_ptr(PgError{wire.label + ": pipeline command aborted", {}, status}));
			continue;
		}
		if (status == PGRES_FATAL_ERROR || status == PGRES_BAD_RESPONSE || status == PGRES_NONFATAL_ERROR) {
			auto err = detail::from_result(next.get(), wire.label);
			auto _ = wire.dst->try_set_exception(std::make_exception_ptr(std::move(err)));
			continue;
		}
		if (wire.kind == WireResultKind::prepare) {
			if (status == PGRES_COMMAND_OK) {
				if (wire.stmt) {
					conn->prepared_statements_[wire.prepared_name] = std::move(wire.stmt);
				}
			} else {
				auto _ = wire.dst->try_set_exception(
					std::make_exception_ptr(PgError{wire.label + ": std::unexpected result status", {}, status}));
			}
			continue;
		}
		if (status == PGRES_COMMAND_OK || status == PGRES_TUPLES_OK) {
			auto _ = wire.dst->try_set_value(root::Success<Result>{Result{std::move(next)}});
		} else {
			auto _ = wire.dst->try_set_exception(
				std::make_exception_ptr(PgError{wire.label + ": std::unexpected result status", {}, status}));
		}
	}
	int const fd = ::PQsocket(conn->conn_.get());
	auto self = conn;
	bool const armed = conn->reader_->poll_add_oneshot(fd, POLLIN, [self, st](IoResult r) mutable {
		if (self->closed_) {
			fail_wire_sync_(st, std::make_exception_ptr(PgError{"conflux.pg: connection closed"}));
			self->op_done_();
			return;
		}
		if (r.res < 0) {
			fail_wire_sync_(
				st,
				std::make_exception_ptr(PgError{std::format("conflux.pg: poll read: {}", strerror(-r.res))}));
			self->op_done_();
			return;
		}
		drive_wire_consume_loop_(st);
	});
	if (!armed) {
		fail_wire_sync_(st, std::make_exception_ptr(PgError{"conflux.pg: io_uring SQ full"}));
		conn->op_done_();
	}
#else
	(void)st;
#endif
}
void Pipeline::fail_wire_sync_(
	std::shared_ptr<SyncState> const &st,
	std::exception_ptr error) noexcept {
	if (!st) {
		return;
	}
	for (; st->next_wire_result < st->wire_results.size(); ++st->next_wire_result) {
		auto _ = st->wire_results[st->next_wire_result].dst->try_set_exception(error);
	}
	while (!st->batch.empty()) {
		auto item = std::move(st->batch.front());
		st->batch.pop_front();
		auto _ = item.dst->try_set_exception(error);
	}
	if (st->entered_pipeline && st->pipe && st->pipe->conn && st->pipe->conn->conn_) {
#if defined(LIBPQ_HAS_PIPELINING)
		if (::PQexitPipelineMode(st->pipe->conn->conn_.get()) == 0) {
			st->pipe->conn->closed_ = true;
			st->pipe->conn->conn_.reset();
		}
#endif
		st->entered_pipeline = false;
	}
	auto _ = st->done->try_set_exception(error);
	finish_sync_(st->pipe, false);
}
void Pipeline::finish_sync_(
	std::shared_ptr<State> const &pipe,
	bool success) noexcept {
	if (!pipe) {
		return;
	}
	pipe->syncing = false;
	pipe->active_sync.reset();
	if (pipe->closed && pipe->conn) {
		pipe->conn->pipeline_mode_ = false;
	}
	if (!success) {
		while (!pipe->pending.empty()) {
			auto dst = std::move(pipe->pending.front().dst);
			pipe->pending.pop_front();
			auto _ = dst->try_set_exception(std::make_exception_ptr(PgError{"conflux.pg: pipeline sync failed"}));
		}
	}
}
void Pipeline::close_() noexcept {
	auto const st = state_;
	if (!st || st->closed) {
		return;
	}
	st->closed = true;
	while (!st->pending.empty()) {
		auto dst = std::move(st->pending.front().dst);
		st->pending.pop_front();
		auto _ = dst->try_set_exception(std::make_exception_ptr(PgError{"conflux.pg: pipeline closed"}));
	}
	if (st->active_sync) {
		while (!st->active_sync->batch.empty()) {
			auto rem = std::move(st->active_sync->batch.front());
			st->active_sync->batch.pop_front();
			auto _ = rem.dst->try_set_exception(std::make_exception_ptr(PgError{"conflux.pg: pipeline closed"}));
		}
		for (std::size_t i = st->active_sync->next_wire_result; i < st->active_sync->wire_results.size(); ++i) {
			auto _ = st->active_sync->wire_results[i].dst->try_set_exception(
				std::make_exception_ptr(PgError{"conflux.pg: pipeline closed"}));
		}
		auto _ =
			st->active_sync->done->try_set_exception(std::make_exception_ptr(PgError{"conflux.pg: pipeline closed"}));
	}
	if (!st->conn || !st->conn->conn_ || st->active_sync) {
		return;
	}
	st->conn->pipeline_mode_ = false;
}

} // namespace conflux::pg
