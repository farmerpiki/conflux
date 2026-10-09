module;
#include <cstring>
#include <libpq-fe.h>
#include <poll.h>

module conflux.pg.connection;

import std;
import conflux.work;
import conflux.file_io;
import conflux.pg.types;
import conflux.pg.params;
import conflux.pg.result;

namespace conflux::pg {
namespace root = conflux::work::root;
using conflux::uring::IoResult;

struct detail::QueryRowsState {
	std::shared_ptr<Connection> connection;
	conflux::work::BoundedChannelSender<Result> sender;
	std::optional<Result> pending{};
	bool emitting{true};
};

conflux::work::BoundedChannelReceiver<Result> Connection::async_query_rows(
	std::string_view sql,
	Params params,
	std::size_t capacity) {
	return start_query_rows_(std::make_shared<std::string const>(sql), std::move(params), capacity);
}

conflux::work::BoundedChannelReceiver<Result> Connection::async_query_rows(
	std::shared_ptr<std::string const> sql,
	Params params,
	std::size_t capacity) {
	return start_query_rows_(std::move(sql), std::move(params), capacity);
}

conflux::work::BoundedChannelReceiver<Result> Connection::start_query_rows_(
	std::shared_ptr<std::string const> sql,
	Params params,
	std::size_t capacity) {
	auto [sender, receiver] = conflux::work::make_bounded_channel<Result>(capacity);
	if (closed_ || !conn_) {
		sender.fail(PgError{"conflux.pg: connection closed"});
		return std::move(receiver);
	}
	if (!sql) {
		sender.fail(PgError{"conflux.pg: null SQL handle"});
		return std::move(receiver);
	}
	if (std::this_thread::get_id() != owner_) {
		sender.fail(PgError{"conflux.pg: async_query_rows off owner std::thread"});
		return std::move(receiver);
	}
	if (pipeline_mode_) {
		sender.fail(PgError{"conflux.pg: async_query_rows while pipeline active"});
		return std::move(receiver);
	}
	auto state = std::make_shared<detail::QueryRowsState>(
		detail::QueryRowsState{.connection = shared_from_this(), .sender = std::move(sender)});
	enqueue_job_([state, sql = std::move(sql), params = std::move(params)]() mutable {
		state->connection->run_query_rows_(*sql, params, state);
	});
	return std::move(receiver);
}

void Connection::run_query_rows_(
	std::string const &sql,
	Params const &params,
	std::shared_ptr<detail::QueryRowsState> const &state) {
	if (sql.find('\0') != std::string::npos) {
		fail_stream_(state, std::make_exception_ptr(PgError{"conflux.pg: SQL contains NUL"}));
		op_done_();
		return;
	}
	if (state->sender.closed()) {
		op_done_();
		return;
	}
	int const n = params.count();
	int const send = ::PQsendQueryParams(
		conn_.get(),
		sql.c_str(),
		n,
		params.types(),
		params.values(),
		params.lengths(),
		params.formats(),
		params.result_format());
	if (send == 0) {
		fail_stream_(state, std::make_exception_ptr(detail::from_conn(conn_.get(), "conflux.pg: PQsendQueryParams")));
		op_done_();
		return;
	}
	if (::PQsetSingleRowMode(conn_.get()) == 0) {
		fail_stream_(state, std::make_exception_ptr(PgError{"conflux.pg: PQsetSingleRowMode"}));
	}
	after_stream_send_drive_flush_(state);
}

void Connection::after_stream_send_drive_flush_(
	std::shared_ptr<detail::QueryRowsState> const &state) {
	if (closed_ || !conn_) {
		fail_stream_(state, std::make_exception_ptr(PgError{"conflux.pg: connection closed"}));
		op_done_();
		return;
	}
	int const flushed = ::PQflush(conn_.get());
	if (flushed < 0) {
		fail_stream_(state, std::make_exception_ptr(detail::from_conn(conn_.get(), "conflux.pg: PQflush")));
		op_done_();
		return;
	}
	if (flushed == 0) {
		drive_stream_consume_loop_(state);
		return;
	}
	int const fd = ::PQsocket(conn_.get());
	if (fd < 0) {
		fail_stream_(state, std::make_exception_ptr(detail::from_conn(conn_.get(), "conflux.pg: PQsocket")));
		op_done_();
		return;
	}
	auto self = shared_from_this();
	bool const armed = reader_->poll_add_oneshot(fd, POLLOUT, [self, state](IoResult result) {
		if (result.res < 0) {
			self->fail_stream_(
				state,
				std::make_exception_ptr(PgError{std::format("conflux.pg: poll write: {}", strerror(-result.res))}));
			self->op_done_();
			return;
		}
		self->after_stream_send_drive_flush_(state);
	});
	if (!armed) {
		fail_stream_(state, std::make_exception_ptr(PgError{"conflux.pg: io_uring SQ full"}));
		op_done_();
	}
}

void Connection::wait_for_stream_capacity_(
	std::shared_ptr<detail::QueryRowsState> const &state) {
	[](std::shared_ptr<detail::QueryRowsState> state, root::Task<void> writable) -> root::Task<void> {
		try {
			co_await std::move(writable);
		} catch (...) {
			state->emitting = false;
			state->pending.reset();
		}
		state->connection->drive_stream_consume_loop_(state);
	}(state, state->sender.async_wait_writable())
																						.detach();
}

void Connection::fail_stream_(
	std::shared_ptr<detail::QueryRowsState> const &state,
	std::exception_ptr error) noexcept {
	if (state->emitting) {
		state->sender.fail(std::move(error));
	}
	state->emitting = false;
	state->pending.reset();
}

void Connection::drive_stream_consume_loop_(
	std::shared_ptr<detail::QueryRowsState> const &state) {
	if (closed_ || !conn_) {
		fail_stream_(state, std::make_exception_ptr(PgError{"conflux.pg: connection closed"}));
		op_done_();
		return;
	}
	if (state->pending && state->emitting) {
		auto sent = state->sender.try_send(std::move(*state->pending));
		if (sent == conflux::work::ChannelSendResult::full) {
			wait_for_stream_capacity_(state);
			return;
		}
		state->pending.reset();
		if (sent != conflux::work::ChannelSendResult::sent) {
			state->emitting = false;
		}
	}
	if (::PQconsumeInput(conn_.get()) == 0) {
		fail_stream_(state, std::make_exception_ptr(detail::from_conn(conn_.get(), "conflux.pg: PQconsumeInput")));
		op_done_();
		return;
	}
	while (::PQisBusy(conn_.get()) == 0) {
		PGResultPtr next{::PQgetResult(conn_.get())};
		if (!next) {
			if (state->emitting) {
				state->sender.close();
			}
			op_done_();
			return;
		}
		auto const status = ::PQresultStatus(next.get());
		if (status == PGRES_SINGLE_TUPLE) {
			if (!state->emitting) {
				continue;
			}
			Result row{std::move(next)};
			auto sent = state->sender.try_send(std::move(row));
			if (sent == conflux::work::ChannelSendResult::full) {
				state->pending.emplace(std::move(row));
				wait_for_stream_capacity_(state);
				return;
			}
			if (sent != conflux::work::ChannelSendResult::sent) {
				state->emitting = false;
			}
			continue;
		}
		if (status == PGRES_TUPLES_OK || status == PGRES_COMMAND_OK) {
			continue;
		}
		if (status == PGRES_FATAL_ERROR || status == PGRES_BAD_RESPONSE || status == PGRES_NONFATAL_ERROR) {
			fail_stream_(state, std::make_exception_ptr(detail::from_result(next.get(), "conflux.pg: query rows")));
			while (PGResultPtr drain{::PQgetResult(conn_.get())}) {}
			op_done_();
			return;
		}
		fail_stream_(
			state,
			std::make_exception_ptr(
				PgError{
					std::format("conflux.pg: std::unexpected query rows status {}", static_cast<int>(status)),
					{},
					status}));
		close();
		op_done_();
		return;
	}
	int const fd = ::PQsocket(conn_.get());
	if (fd < 0) {
		fail_stream_(state, std::make_exception_ptr(detail::from_conn(conn_.get(), "conflux.pg: PQsocket")));
		op_done_();
		return;
	}
	auto self = shared_from_this();
	bool const armed = reader_->poll_add_oneshot(fd, POLLIN, [self, state](IoResult result) {
		if (result.res < 0) {
			self->fail_stream_(
				state,
				std::make_exception_ptr(PgError{std::format("conflux.pg: poll read: {}", strerror(-result.res))}));
			self->op_done_();
			return;
		}
		self->drive_stream_consume_loop_(state);
	});
	if (!armed) {
		fail_stream_(state, std::make_exception_ptr(PgError{"conflux.pg: io_uring SQ full"}));
		op_done_();
	}
}

}
