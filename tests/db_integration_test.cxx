// Plain TU — env-gated PostgreSQL integration tests (require PG_TEST_CONNINFO).
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers.hpp>
#include <catch2/matchers/catch_matchers_exception.hpp>
#include <libpq-fe.h>
#include <liburing.h>

import std;
import conflux.types;
import conflux.work;
import conflux.file_io;
import conflux.pg;

using namespace conflux::pg;
using conflux::uring::CompletionTable;
using conflux::work::Cancelled;
using conflux::work::root::Task;
using conflux::work::WorkPool;
using conflux::work::WorkPoolOptions;

namespace {

constexpr std::uint64_t pack_ud(
	std::uint32_t slot,
	std::uint32_t gen) noexcept {
	return (static_cast<std::uint64_t>(gen) << 32U) | slot;
}

TEST_CASE(
	"db: pool rejects contradictory capacity settings",
	"[db]") {
	CHECK_THROWS_AS(Pool::create(PoolConfig{.min_connections = 0, .max_connections = 0}), std::invalid_argument);
	CHECK_THROWS_AS(Pool::create(PoolConfig{.min_connections = 2, .max_connections = 1}), std::invalid_argument);
}
struct RingFixture {
	::io_uring ring{};
	CompletionTable completions{};
	conflux::file_io::FileReader reader;
	bool ring_ok{false};
	RingFixture()
		: reader{&ring, &completions, [](std::uint32_t slot, std::uint32_t gen) noexcept {
					 return pack_ud(slot, gen);
				 }} {}
	static std::unique_ptr<RingFixture> make(
		unsigned entries = 128) {
		auto fx = std::make_unique<RingFixture>();
		if (::io_uring_queue_init(entries, &fx->ring, 0) < 0) {
			return {};
		}
		fx->ring_ok = true;
		return fx;
	}
	~RingFixture() {
		if (ring_ok) {
			::io_uring_queue_exit(&ring);
		}
	}
	RingFixture(RingFixture const &) = delete;
	RingFixture &operator =(RingFixture const &) = delete;
	RingFixture(RingFixture &&) = delete;
	RingFixture &operator =(RingFixture &&) = delete;
};
std::unique_ptr<RingFixture> require_ring_fixture() {
	auto fx = RingFixture::make();
	INFO("conflux requires a host that permits io_uring_queue_init");
	REQUIRE(fx != nullptr);
	return fx;
}
std::optional<std::string> conninfo() {
	char const *p = std::getenv("PG_TEST_CONNINFO");
	if (p == nullptr || *p == '\0') {
		return std::nullopt;
	}
	return std::string{p};
}
std::shared_ptr<Connection> connect_or_skip(
	RingFixture &fx,
	std::string const &ci) {
	ConnectParams const cp{.conninfo = ci, .connect_deadline = std::chrono::seconds{10}};
	return conflux::file_io::block_on(fx.reader, Connection::connect(cp), std::chrono::seconds{30});
}
struct TempQueryDir {
	std::filesystem::path path{
		std::filesystem::temp_directory_path()
		/ std::format("conflux_db_stream_{}", std::chrono::steady_clock::now().time_since_epoch().count())};
	TempQueryDir() { std::filesystem::create_directories(path); }
	~TempQueryDir() {
		std::error_code error;
		std::filesystem::remove_all(path, error);
	}
	TempQueryDir(TempQueryDir const &) = delete;
	TempQueryDir &operator =(TempQueryDir const &) = delete;
	TempQueryDir(TempQueryDir &&) = delete;
	TempQueryDir &operator =(TempQueryDir &&) = delete;
	void write(
		std::string_view name,
		std::string_view sql) const {
		std::ofstream output{path / std::format("{}.psql", name)};
		if (!output) {
			throw std::runtime_error{"query fixture open failed"};
		}
		output << sql;
		if (!output) {
			throw std::runtime_error{"query fixture write failed"};
		}
	}
};

} // namespace
TEST_CASE(
	"db: connect happy path + simple SELECT",
	"[db][integration]") {
	auto ci = conninfo();
	if (!ci) {
		SKIP("PG_TEST_CONNINFO not set");
	}
	auto fx = require_ring_fixture();
	conflux::file_io::CurrentFileReaderScope const scope{&fx->reader};

	auto conn = connect_or_skip(*fx, *ci);
	REQUIRE(conn);
	REQUIRE(conn->ok());
	CHECK(conn->backend_pid() != 0);

	auto r = conflux::file_io::block_on(fx->reader, conn->query("SELECT 1::int8 AS v"), std::chrono::seconds{30});
	REQUIRE(r.ok());
	REQUIRE(r.rows() == 1);
	REQUIRE(r.cols() == 1);
	CHECK(r[0].as<std::int64_t>(0) == 1);
	CHECK(r.column_name(0) == "v");

	// P11b: connect enforces UTF-8 client_encoding.
	char const *enc = ::PQparameterStatus(conn->raw(), "client_encoding");
	REQUIRE(enc != nullptr);
	CHECK(std::string_view{enc} == "UTF8");
}

TEST_CASE(
	"db: single-row query streams through bounded channel and leaves connection reusable",
	"[db][integration]") {
	auto ci = conninfo();
	if (!ci) {
		SKIP("PG_TEST_CONNINFO not set");
	}
	auto fx = require_ring_fixture();
	conflux::file_io::CurrentFileReaderScope const scope{&fx->reader};
	auto conn = connect_or_skip(*fx, *ci);
	TempQueryDir const queries;
	queries.write("rows", "SELECT generate_series(1, 8)::int8 AS v");
	queries.write("error", "SELECT * FROM conflux_missing_stream_table");
	QueryCache const cache{queries.path};
	auto rows_sql = cache.load_or_throw("rows");
	auto error_sql = cache.load_or_throw("error");

	auto rows = conn->async_query_rows(rows_sql, {}, 1);
	std::vector<std::int64_t> values;
	while (auto result = conflux::file_io::block_on(fx->reader, rows.next(), std::chrono::seconds{30})) {
		REQUIRE(result->ok());
		REQUIRE(result->status() == PGRES_SINGLE_TUPLE);
		REQUIRE(result->rows() == 1);
		values.push_back((*result)[0].as<std::int64_t>(0));
	}
	CHECK(values == std::vector<std::int64_t>{1, 2, 3, 4, 5, 6, 7, 8});

	{
		auto abandoned = conn->async_query_rows(rows_sql, {}, 1);
		auto first = conflux::file_io::block_on(fx->reader, abandoned.next(), std::chrono::seconds{30});
		REQUIRE(first);
		CHECK((*first)[0].as<std::int64_t>(0) == 1);
	}
	auto reused = conflux::file_io::block_on(fx->reader, conn->query(rows_sql), std::chrono::seconds{30});
	CHECK(reused.rows() == 8);

	auto failed = conn->async_query_rows(error_sql, {}, 1);
	CHECK_THROWS_AS(conflux::file_io::block_on(fx->reader, failed.next(), std::chrono::seconds{30}), PgError);
	auto reused_after_error = conflux::file_io::block_on(fx->reader, conn->query(rows_sql), std::chrono::seconds{30});
	CHECK(reused_after_error.rows() == 8);
}

TEST_CASE(
	"db: Row as_opt returns nullopt on null or parse failure",
	"[db][integration]") {
	auto ci = conninfo();
	if (!ci) {
		SKIP("PG_TEST_CONNINFO not set");
	}
	auto fx = require_ring_fixture();
	conflux::file_io::CurrentFileReaderScope const scope{&fx->reader};

	auto conn = connect_or_skip(*fx, *ci);
	auto r = conflux::file_io::block_on(
		fx->reader,
		conn->query("SELECT NULL::text AS empty, 'not-int'::text AS bad, '42'::text AS ok"),
		std::chrono::seconds{30});
	REQUIRE(r.ok());
	REQUIRE(r.rows() == 1);
	CHECK_FALSE(r[0].as_opt<std::int64_t>(0).has_value());
	CHECK_FALSE(r[0].as_opt<std::int64_t>(1).has_value());
	CHECK(r[0].as_opt<std::int64_t>(2) == std::optional<std::int64_t>{42});
	CHECK_THROWS_AS(r[0].as<std::int64_t>(1), PgError);
}

TEST_CASE(
	"db: bad credentials reject with PgError",
	"[db][integration]") {
	auto ci = conninfo();
	if (!ci) {
		SKIP("PG_TEST_CONNINFO not set");
	}
	auto fx = require_ring_fixture();
	conflux::file_io::CurrentFileReaderScope const scope{&fx->reader};

	ConnectParams const cp{
		.conninfo = "host=127.0.0.1 port=1 user=nope dbname=nope connect_timeout=2",
		.connect_deadline = std::chrono::seconds{5},
	};
	CHECK_THROWS_AS(conflux::file_io::block_on(fx->reader, Connection::connect(cp), std::chrono::seconds{30}), PgError);
}
TEST_CASE(
	"db: query with mixed null/text params + UPSERT + 23505",
	"[db][integration]") {
	auto ci = conninfo();
	if (!ci) {
		SKIP("PG_TEST_CONNINFO not set");
	}
	auto fx = require_ring_fixture();
	conflux::file_io::CurrentFileReaderScope const scope{&fx->reader};

	auto conn = connect_or_skip(*fx, *ci);

	(void)conflux::file_io::block_on(
		fx->reader,
		conn->query(R"(CREATE TEMP TABLE t (id int8 PRIMARY KEY, name text, note text))"),
		std::chrono::seconds{30});

	{
		Params p;
		p.add(std::int64_t{1}).add("alpha").add_null();
		auto r = conflux::file_io::block_on(
			fx->reader,
			conn->query("INSERT INTO t (id, name, note) VALUES ($1, $2, $3)", std::move(p)),
			std::chrono::seconds{30});
		REQUIRE(r.ok());
		CHECK(r.command_tag() == "1");
	}

	{
		Params p;
		p.add(std::int64_t{1});
		auto r = conflux::file_io::block_on(
			fx->reader,
			conn->query("SELECT name, note FROM t WHERE id = $1", std::move(p)),
			std::chrono::seconds{30});
		REQUIRE(r.ok());
		REQUIRE(r.rows() == 1);
		CHECK(r[0].as<std::string>(0) == "alpha");
		CHECK(r[0].is_null(1));
	}

	{
		Params p;
		p.add(std::int64_t{1}).add("dup").add_null();
		try {
			(void)conflux::file_io::block_on(
				fx->reader,
				conn->query("INSERT INTO t (id, name, note) VALUES ($1, $2, $3)", std::move(p)),
				std::chrono::seconds{30});
			FAIL("expected unique violation");
		} catch (PgError const &e) { CHECK(e.is_unique_violation()); }
	}

	{
		Params p;
		p.add(std::int64_t{1}).add("upserted");
		auto r = conflux::file_io::block_on(
			fx->reader,
			conn->query(
				R"(INSERT INTO t(id,name)VALUES($1,$2)
ON CONFLICT(id)DO UPDATE SET name=EXCLUDED.name)",
				std::move(p)),
			std::chrono::seconds{30});
		REQUIRE(r.ok());
	}

	{
		auto r = conflux::file_io::block_on(
			fx->reader,
			conn->query("SELECT name FROM t WHERE id = 1"),
			std::chrono::seconds{30});
		REQUIRE(r.rows() == 1);
		CHECK(r[0].as<std::string>(0) == "upserted");
	}
}
TEST_CASE(
	"db: prepare + exec_prepared round trip",
	"[db][integration]") {
	auto ci = conninfo();
	if (!ci) {
		SKIP("PG_TEST_CONNINFO not set");
	}
	auto fx = require_ring_fixture();
	conflux::file_io::CurrentFileReaderScope const scope{&fx->reader};

	auto conn = connect_or_skip(*fx, *ci);

	conflux::file_io::block_on(
		fx->reader,
		conn->prepare("p_add", "SELECT $1::int8 + $2::int8"),
		std::chrono::seconds{30});

	{
		Params p;
		p.add(std::int64_t{40}).add(std::int64_t{2});
		auto r = conflux::file_io::block_on(
			fx->reader,
			conn->exec_prepared("p_add", std::move(p)),
			std::chrono::seconds{30});
		REQUIRE(r.rows() == 1);
		CHECK(r[0].as<std::int64_t>(0) == 42);
	}
	{
		Params p;
		p.add(std::int64_t{100}).add(std::int64_t{-1});
		auto r = conflux::file_io::block_on(
			fx->reader,
			conn->exec_prepared("p_add", std::move(p)),
			std::chrono::seconds{30});
		REQUIRE(r.rows() == 1);
		CHECK(r[0].as<std::int64_t>(0) == 99);
	}
}
TEST_CASE(
	"db: pipeline query ordering",
	"[db][integration]") {
	auto ci = conninfo();
	if (!ci) {
		SKIP("PG_TEST_CONNINFO not set");
	}
	auto fx = require_ring_fixture();
	conflux::file_io::CurrentFileReaderScope const scope{&fx->reader};

	auto conn = connect_or_skip(*fx, *ci);
	auto pipeline = conflux::file_io::block_on(fx->reader, conn->pipeline(), std::chrono::seconds{30});

	auto f1 = pipeline.query("SELECT 11::int8");
	auto f2 = pipeline.query("SELECT 22::int8");
	auto f3 = pipeline.query("SELECT 33::int8");

	conflux::file_io::block_on(fx->reader, pipeline.sync(), std::chrono::seconds{30});

	auto r1 = conflux::file_io::block_on(fx->reader, std::move(f1), std::chrono::seconds{30});
	auto r2 = conflux::file_io::block_on(fx->reader, std::move(f2), std::chrono::seconds{30});
	auto r3 = conflux::file_io::block_on(fx->reader, std::move(f3), std::chrono::seconds{30});

	REQUIRE(r1.rows() == 1);
	REQUIRE(r2.rows() == 1);
	REQUIRE(r3.rows() == 1);
	CHECK(r1[0].as<std::int64_t>(0) == 11);
	CHECK(r2[0].as<std::int64_t>(0) == 22);
	CHECK(r3[0].as<std::int64_t>(0) == 33);
}
TEST_CASE(
	"db: completed query can enter pipeline from its awaiting coroutine",
	"[db][integration]") {
	auto ci = conninfo();
	if (!ci) {
		SKIP("PG_TEST_CONNINFO not set");
	}
	auto fx = require_ring_fixture();
	conflux::file_io::CurrentFileReaderScope const scope{&fx->reader};

	auto conn = connect_or_skip(*fx, *ci);
	auto sequence = [](std::shared_ptr<Connection> connection) -> Task<std::array<std::int64_t, 2>> {
		auto first = co_await connection->query("SELECT 41::int8");
		auto pipeline = co_await connection->pipeline();
		auto pending = pipeline.query("SELECT 42::int8");
		co_await pipeline.sync();
		auto second = co_await std::move(pending);
		co_return std::array{first[0].as<std::int64_t>(0), second[0].as<std::int64_t>(0)};
	};

	auto result = conflux::file_io::block_on(fx->reader, sequence(conn), std::chrono::seconds{30});
	auto const expected = std::array<std::int64_t, 2>{41, 42};
	CHECK(result == expected);
}
TEST_CASE(
	"db: pipeline exec_cached prepares and executes on the wire",
	"[db][integration]") {
	auto ci = conninfo();
	if (!ci) {
		SKIP("PG_TEST_CONNINFO not set");
	}
	auto fx = require_ring_fixture();
	conflux::file_io::CurrentFileReaderScope const scope{&fx->reader};

	auto conn = connect_or_skip(*fx, *ci);
	StatementCache sc;
	auto stmt = sc.get("SELECT $1::int8 + $2::int8");

	auto pipeline = conflux::file_io::block_on(fx->reader, conn->pipeline(), std::chrono::seconds{30});
	Params p1;
	p1.add(std::int64_t{20}).add(std::int64_t{22});
	Params p2;
	p2.add(std::int64_t{100}).add(std::int64_t{23});
	auto f1 = pipeline.exec_cached(stmt, std::move(p1));
	auto f2 = pipeline.exec_cached(stmt, std::move(p2));

	conflux::file_io::block_on(fx->reader, pipeline.sync(), std::chrono::seconds{30});

	auto r1 = conflux::file_io::block_on(fx->reader, std::move(f1), std::chrono::seconds{30});
	auto r2 = conflux::file_io::block_on(fx->reader, std::move(f2), std::chrono::seconds{30});

	REQUIRE(r1.rows() == 1);
	REQUIRE(r2.rows() == 1);
	CHECK(r1[0].as<std::int64_t>(0) == 42);
	CHECK(r2[0].as<std::int64_t>(0) == 123);
}

TEST_CASE(
	"db: pipeline rejects exec_cached while sync in progress",
	"[db][integration]") {
	auto ci = conninfo();
	if (!ci) {
		SKIP("PG_TEST_CONNINFO not set");
	}
	auto fx = require_ring_fixture();
	conflux::file_io::CurrentFileReaderScope const scope{&fx->reader};

	auto conn = connect_or_skip(*fx, *ci);
	StatementCache sc;
	auto stmt = sc.get("SELECT 44::int8");
	auto pipeline = conflux::file_io::block_on(fx->reader, conn->pipeline(), std::chrono::seconds{30});

	auto slow = pipeline.query("SELECT pg_sleep(0.2)");
	auto sync = pipeline.sync();
	auto rejected = pipeline.exec_cached(stmt);

	CHECK_THROWS_AS(conflux::file_io::block_on(fx->reader, std::move(rejected), std::chrono::seconds{30}), PgError);
	conflux::file_io::block_on(fx->reader, std::move(sync), std::chrono::seconds{30});
	auto r = conflux::file_io::block_on(fx->reader, std::move(slow), std::chrono::seconds{30});
	REQUIRE(r.ok());
}

TEST_CASE(
	"db: pipeline preparation failures reject every queued query",
	"[db][integration][review-regression]") {
	auto ci = conninfo();
	if (!ci) {
		SKIP("PG_TEST_CONNINFO not set");
	}
	auto fx = require_ring_fixture();
	conflux::file_io::CurrentFileReaderScope const scope{&fx->reader};
	auto conn = connect_or_skip(*fx, *ci);
	auto pipeline = conflux::file_io::block_on(fx->reader, conn->pipeline(), std::chrono::seconds{30});
	auto first = std::make_shared<StatementCache::Entry const>(StatementCache::Entry{
		.name = "collision",
		.sql = std::make_shared<std::string const>("SELECT 1"),
		.param_types = {}});
	auto second = std::make_shared<StatementCache::Entry const>(StatementCache::Entry{
		.name = "collision",
		.sql = std::make_shared<std::string const>("SELECT 2"),
		.param_types = {}});
	auto a = pipeline.exec_cached(first);
	auto b = pipeline.exec_cached(second);
	CHECK_THROWS_AS(conflux::file_io::block_on(fx->reader, pipeline.sync(), std::chrono::seconds{30}), PgError);
	CHECK_THROWS_AS(conflux::file_io::block_on(fx->reader, std::move(a), std::chrono::seconds{30}), PgError);
	CHECK_THROWS_AS(conflux::file_io::block_on(fx->reader, std::move(b), std::chrono::seconds{30}), PgError);
}

TEST_CASE(
	"db: libpq text inputs reject embedded NUL without truncating",
	"[db][integration][review-regression]") {
	auto ci = conninfo();
	if (!ci) {
		SKIP("PG_TEST_CONNINFO not set");
	}
	auto fx = require_ring_fixture();
	conflux::file_io::CurrentFileReaderScope const scope{&fx->reader};
	auto conn = connect_or_skip(*fx, *ci);
	std::string const sql{"SELECT 1\0ignored", 16};
	std::string const name{"test\0ignored", 12};
	SECTION("query") {
		CHECK_THROWS_AS(conflux::file_io::block_on(fx->reader, conn->query(sql), std::chrono::seconds{30}), PgError);
	}
	SECTION("prepare SQL") {
		CHECK_THROWS_AS(
			conflux::file_io::block_on(fx->reader, conn->prepare("test", sql), std::chrono::seconds{30}),
			PgError);
	}
	SECTION("prepare name") {
		CHECK_THROWS_AS(
			conflux::file_io::block_on(fx->reader, conn->prepare(name, "SELECT 1"), std::chrono::seconds{30}),
			PgError);
	}
	SECTION("execute name") {
		conflux::file_io::block_on(fx->reader, conn->prepare("test", "SELECT 1"), std::chrono::seconds{30});
		CHECK_THROWS_AS(
			conflux::file_io::block_on(fx->reader, conn->exec_prepared(name), std::chrono::seconds{30}),
			PgError);
	}
	SECTION("pipeline") {
		auto pipeline = conflux::file_io::block_on(fx->reader, conn->pipeline(), std::chrono::seconds{30});
		auto query = pipeline.query(sql);
		CHECK_THROWS_AS(conflux::file_io::block_on(fx->reader, pipeline.sync(), std::chrono::seconds{30}), PgError);
		CHECK_THROWS_AS(conflux::file_io::block_on(fx->reader, std::move(query), std::chrono::seconds{30}), PgError);
		return;
	}
	auto result = conflux::file_io::block_on(fx->reader, conn->query("SELECT 42"), std::chrono::seconds{30});
	CHECK(result[0].as<int>(0) == 42);
}

TEST_CASE(
	"db: pipeline owns connection until teardown",
	"[db][integration]") {
	auto ci = conninfo();
	if (!ci) {
		SKIP("PG_TEST_CONNINFO not set");
	}
	auto fx = require_ring_fixture();
	conflux::file_io::CurrentFileReaderScope const scope{&fx->reader};

	auto conn = connect_or_skip(*fx, *ci);
	{
		auto pipeline = conflux::file_io::block_on(fx->reader, conn->pipeline(), std::chrono::seconds{30});
		CHECK_THROWS_AS(
			conflux::file_io::block_on(fx->reader, conn->query("SELECT 1::int8"), std::chrono::seconds{30}),
			PgError);
	}

	auto r = conflux::file_io::block_on(fx->reader, conn->query("SELECT 2::int8"), std::chrono::seconds{30});
	REQUIRE(r.rows() == 1);
	CHECK(r[0].as<std::int64_t>(0) == 2);
}
TEST_CASE(
	"db: pipeline isolates per-query failures",
	"[db][integration]") {
	auto ci = conninfo();
	if (!ci) {
		SKIP("PG_TEST_CONNINFO not set");
	}
	auto fx = require_ring_fixture();
	conflux::file_io::CurrentFileReaderScope const scope{&fx->reader};

	auto conn = connect_or_skip(*fx, *ci);
	auto pipeline = conflux::file_io::block_on(fx->reader, conn->pipeline(), std::chrono::seconds{30});

	auto ok1 = pipeline.query("SELECT 7::int8");
	auto bad = pipeline.query("SELECT * FROM definitely_missing_table_for_pipeline_test");
	auto after = pipeline.query("SELECT 9::int8");

	conflux::file_io::block_on(fx->reader, pipeline.sync(), std::chrono::seconds{30});

	auto r1 = conflux::file_io::block_on(fx->reader, std::move(ok1), std::chrono::seconds{30});
	REQUIRE(r1.rows() == 1);
	CHECK(r1[0].as<std::int64_t>(0) == 7);

	CHECK_THROWS_AS(conflux::file_io::block_on(fx->reader, std::move(bad), std::chrono::seconds{30}), PgError);
	CHECK_THROWS_AS(conflux::file_io::block_on(fx->reader, std::move(after), std::chrono::seconds{30}), PgError);
}
TEST_CASE(
	"db: pipeline teardown rejects queued work",
	"[db][integration]") {
	auto ci = conninfo();
	if (!ci) {
		SKIP("PG_TEST_CONNINFO not set");
	}
	auto fx = require_ring_fixture();
	conflux::file_io::CurrentFileReaderScope const scope{&fx->reader};

	auto conn = connect_or_skip(*fx, *ci);
	std::optional<Task<Result>> pending{};
	{
		auto pipeline = conflux::file_io::block_on(fx->reader, conn->pipeline(), std::chrono::seconds{30});
		pending.emplace(pipeline.query("SELECT 123::int8"));
	}
	REQUIRE(pending);
	CHECK_THROWS_AS(conflux::file_io::block_on(fx->reader, std::move(*pending), std::chrono::seconds{30}), PgError);
}
TEST_CASE(
	"db: server-side disconnect surfaces as connection_lost",
	"[db][integration]") {
	auto ci = conninfo();
	if (!ci) {
		SKIP("PG_TEST_CONNINFO not set");
	}
	auto fx = require_ring_fixture();
	conflux::file_io::CurrentFileReaderScope const scope{&fx->reader};

	auto conn = connect_or_skip(*fx, *ci);

	try {
		(void)conflux::file_io::block_on(
			fx->reader,
			conn->query("SELECT pg_terminate_backend(pg_backend_pid())"),
			std::chrono::seconds{30});
		FAIL("expected backend termination to surface as PgError");
	} catch (PgError const &e) {
		// PG ends the session abruptly: SQLSTATE 57P01 (admin shutdown)
		// or class 08 from the broken socket. Accept either as "lost".
		bool const lost_or_admin = e.is_connection_lost() || e.sqlstate.starts_with("57P");
		CHECK(lost_or_admin);
	}
}
TEST_CASE(
	"db: cancel_inflight stops a long-running query",
	"[db][integration]") {
	auto ci = conninfo();
	if (!ci) {
		SKIP("PG_TEST_CONNINFO not set");
	}
	auto fx = require_ring_fixture();
	conflux::file_io::CurrentFileReaderScope const scope{&fx->reader};

	auto conn = connect_or_skip(*fx, *ci);

	std::atomic_flag sleep_done{};
	std::exception_ptr sleep_err;
	[](std::atomic_flag *done, std::exception_ptr *err, decltype(conn->query("")) qt) -> Task<void> {
		try {
			co_await std::move(qt);
		} catch (...) { *err = std::current_exception(); }
		done->test_and_set(std::memory_order_release);
	}(&sleep_done, &sleep_err, conn->query("SELECT pg_sleep(10)"))
																							 .detach();

	WorkPool cancel_pool{WorkPoolOptions{.threads = 1}};
	std::this_thread::sleep_for(std::chrono::milliseconds{100});
	conflux::file_io::block_on(fx->reader, conn->cancel_inflight(cancel_pool), std::chrono::seconds{30});
	conflux::file_io::pump_until(fx->reader, sleep_done, std::chrono::seconds{10});

	REQUIRE(sleep_err);
	try {
		rethrow_exception(sleep_err);
	} catch (PgError const &e) {
		// Cancelled query → SQLSTATE 57014 (query_canceled)
		CHECK(e.sqlstate == "57014");
	} catch (...) { FAIL("expected PgError on cancelled query"); }
}
TEST_CASE(
	"db: pool acquire/release LIFO reuse + lazy growth",
	"[db][integration]") {
	auto ci = conninfo();
	if (!ci) {
		SKIP("PG_TEST_CONNINFO not set");
	}
	auto fx = require_ring_fixture();
	conflux::file_io::CurrentFileReaderScope const scope{&fx->reader};

	PoolConfig cfg{
		.conn = ConnectParams{.conninfo = *ci, .connect_deadline = std::chrono::seconds{10}},
		.min_connections = 1,
		.max_connections = 2,
		.acquire_timeout = std::chrono::seconds{5},
	};
	auto pool = Pool::create(std::move(cfg));

	{
		std::optional<Pool::Lease> lease1{
			conflux::file_io::block_on(fx->reader, pool->acquire(), std::chrono::seconds{30})};
		REQUIRE(lease1);
		int const pid1 = (*lease1)->backend_pid();

		std::optional<Pool::Lease> lease2{
			conflux::file_io::block_on(fx->reader, pool->acquire(), std::chrono::seconds{30})};
		REQUIRE(lease2);
		int const pid2 = (*lease2)->backend_pid();
		CHECK(pid1 != pid2);

		// Release in order 1 then 2 — LIFO means next acquire returns conn 2.
		lease1.reset();
		lease2.reset();

		std::optional<Pool::Lease> lease3{
			conflux::file_io::block_on(fx->reader, pool->acquire(), std::chrono::seconds{30})};
		REQUIRE(lease3);
		CHECK((*lease3)->backend_pid() == pid2);
	}

	pool->close();
}
TEST_CASE(
	"db: pool max_connections pressure times out queued acquire and recovers",
	"[db][integration][pressure]") {
	auto ci = conninfo();
	if (!ci) {
		SKIP("PG_TEST_CONNINFO not set");
	}
	auto fx = require_ring_fixture();
	conflux::file_io::CurrentFileReaderScope const scope{&fx->reader};

	PoolConfig cfg{
		.conn = ConnectParams{.conninfo = *ci, .connect_deadline = std::chrono::seconds{10}},
		.min_connections = 0,
		.max_connections = 1,
		.acquire_timeout = std::chrono::milliseconds{150},
	};
	auto pool = Pool::create(std::move(cfg));

	std::optional<Pool::Lease> held{conflux::file_io::block_on(fx->reader, pool->acquire(), std::chrono::seconds{30})};
	REQUIRE(held);
	CHECK(pool->total() == 1);
	CHECK(pool->idle() == 0);

	try {
		(void)conflux::file_io::block_on(fx->reader, pool->acquire(), std::chrono::seconds{5});
		FAIL("expected acquire timeout under max_connections pressure");
	} catch (PgError const &e) { CHECK(std::string_view{e.what()}.find("acquire timeout") != std::string_view::npos); }

	held.reset();
	CHECK(pool->total() == 1);
	CHECK(pool->idle() == 1);

	std::optional<Pool::Lease> recovered{
		conflux::file_io::block_on(fx->reader, pool->acquire(), std::chrono::seconds{30})};
	REQUIRE(recovered);
	auto r = conflux::file_io::block_on(fx->reader, (*recovered)->query("SELECT 5::int8"), std::chrono::seconds{30});
	REQUIRE(r.rows() == 1);
	CHECK(r[0].as<std::int64_t>(0) == 5);

	recovered.reset();
	pool->close();
}
TEST_CASE(
	"db: pool lease move assignment returns replaced connection",
	"[db][integration][pressure]") {
	auto ci = conninfo();
	if (!ci) {
		SKIP("PG_TEST_CONNINFO not set");
	}
	auto fx = require_ring_fixture();
	conflux::file_io::CurrentFileReaderScope const scope{&fx->reader};

	PoolConfig cfg{
		.conn = ConnectParams{.conninfo = *ci, .connect_deadline = std::chrono::seconds{10}},
		.min_connections = 0,
		.max_connections = 2,
		.acquire_timeout = std::chrono::milliseconds{150},
	};
	auto pool = Pool::create(std::move(cfg));

	std::optional<Pool::Lease> first{conflux::file_io::block_on(fx->reader, pool->acquire(), std::chrono::seconds{30})};
	REQUIRE(first);
	CHECK(pool->total() == 1);
	CHECK(pool->idle() == 0);

	Pool::Lease second = conflux::file_io::block_on(fx->reader, pool->acquire(), std::chrono::seconds{30});
	CHECK(pool->total() == 2);
	CHECK(pool->idle() == 0);

	*first = std::move(second);
	CHECK(pool->total() == 2);
	CHECK(pool->idle() == 1);

	std::optional<Pool::Lease> returned{
		conflux::file_io::block_on(fx->reader, pool->acquire(), std::chrono::seconds{30})};
	REQUIRE(returned);
	CHECK(pool->idle() == 0);
	auto r = conflux::file_io::block_on(fx->reader, (*returned)->query("SELECT 9::int8"), std::chrono::seconds{30});
	REQUIRE(r.rows() == 1);
	CHECK(r[0].as<std::int64_t>(0) == 9);

	returned.reset();
	first.reset();
	pool->close();
}
TEST_CASE(
	"db: pool off-owner lease drop releases capacity",
	"[db][integration][pressure]") {
	auto ci = conninfo();
	if (!ci) {
		SKIP("PG_TEST_CONNINFO not set");
	}
	auto fx = require_ring_fixture();
	conflux::file_io::CurrentFileReaderScope const scope{&fx->reader};

	PoolConfig cfg{
		.conn = ConnectParams{.conninfo = *ci, .connect_deadline = std::chrono::seconds{10}},
		.min_connections = 0,
		.max_connections = 1,
		.acquire_timeout = std::chrono::seconds{5},
	};
	auto pool = Pool::create(std::move(cfg));

	std::optional<Pool::Lease> held{conflux::file_io::block_on(fx->reader, pool->acquire(), std::chrono::seconds{30})};
	REQUIRE(held);
	CHECK(pool->total() == 1);

	std::jthread off_owner_drop{[lease = std::move(held)]() mutable { lease.reset(); }};
	off_owner_drop.join();
	conflux::file_io::block_on(
		fx->reader,
		fx->reader.async_timeout(std::chrono::milliseconds{1}),
		std::chrono::seconds{1});

	CHECK(pool->total() == 0);
	CHECK(pool->idle() == 0);

	std::optional<Pool::Lease> recovered{
		conflux::file_io::block_on(fx->reader, pool->acquire(), std::chrono::seconds{30})};
	REQUIRE(recovered);
	auto r = conflux::file_io::block_on(fx->reader, (*recovered)->query("SELECT 8::int8"), std::chrono::seconds{30});
	REQUIRE(r.rows() == 1);
	CHECK(r[0].as<std::int64_t>(0) == 8);

	recovered.reset();
	pool->close();
}
TEST_CASE(
	"db: pool queued acquire cancellation completes and does not consume next lease",
	"[db][integration][pressure]") {
	auto ci = conninfo();
	if (!ci) {
		SKIP("PG_TEST_CONNINFO not set");
	}
	auto fx = require_ring_fixture();
	conflux::file_io::CurrentFileReaderScope const scope{&fx->reader};

	PoolConfig cfg{
		.conn = ConnectParams{.conninfo = *ci, .connect_deadline = std::chrono::seconds{10}},
		.min_connections = 0,
		.max_connections = 1,
		.acquire_timeout = std::chrono::seconds{10},
	};
	auto pool = Pool::create(std::move(cfg));

	std::optional<Pool::Lease> held{conflux::file_io::block_on(fx->reader, pool->acquire(), std::chrono::seconds{30})};
	REQUIRE(held);

	auto pending = pool->acquire();
	pending.cancel();
	CHECK_THROWS_AS(conflux::file_io::block_on(fx->reader, std::move(pending), std::chrono::seconds{1}), Cancelled);

	held.reset();
	std::optional<Pool::Lease> next{conflux::file_io::block_on(fx->reader, pool->acquire(), std::chrono::seconds{30})};
	REQUIRE(next);
	auto r = conflux::file_io::block_on(fx->reader, (*next)->query("SELECT 6::int8"), std::chrono::seconds{30});
	REQUIRE(r.rows() == 1);
	CHECK(r[0].as<std::int64_t>(0) == 6);

	next.reset();
	pool->close();
}
TEST_CASE(
	"db: pool successful queued acquire cancels timeout",
	"[db][integration][pressure]") {
	auto ci = conninfo();
	if (!ci) {
		SKIP("PG_TEST_CONNINFO not set");
	}
	auto fx = require_ring_fixture();
	conflux::file_io::CurrentFileReaderScope const scope{&fx->reader};

	PoolConfig cfg{
		.conn = ConnectParams{.conninfo = *ci, .connect_deadline = std::chrono::seconds{10}},
		.min_connections = 0,
		.max_connections = 1,
		.acquire_timeout = std::chrono::seconds{60},
	};
	auto pool = Pool::create(std::move(cfg));

	std::optional<Pool::Lease> held{conflux::file_io::block_on(fx->reader, pool->acquire(), std::chrono::seconds{30})};
	REQUIRE(held);

	auto pending = pool->acquire();
	CHECK(fx->completions.pending() >= 1);
	held.reset();

	std::optional<Pool::Lease> next{
		conflux::file_io::block_on(fx->reader, std::move(pending), std::chrono::seconds{30})};
	REQUIRE(next);

	auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds{1};
	while (fx->completions.pending() != 0 && std::chrono::steady_clock::now() < deadline) {
		conflux::file_io::block_on(
			fx->reader,
			fx->reader.async_timeout(std::chrono::milliseconds{10}),
			std::chrono::seconds{1});
	}
	CHECK(fx->completions.pending() == 0);

	next.reset();
	pool->close();
}
TEST_CASE(
	"db: pool replaces lost connection after backend termination",
	"[db][integration][pressure]") {
	auto ci = conninfo();
	if (!ci) {
		SKIP("PG_TEST_CONNINFO not set");
	}
	auto fx = require_ring_fixture();
	conflux::file_io::CurrentFileReaderScope const scope{&fx->reader};

	PoolConfig cfg{
		.conn = ConnectParams{.conninfo = *ci, .connect_deadline = std::chrono::seconds{10}},
		.min_connections = 0,
		.max_connections = 1,
		.acquire_timeout = std::chrono::seconds{5},
	};
	auto pool = Pool::create(std::move(cfg));

	std::optional<Pool::Lease> lost{conflux::file_io::block_on(fx->reader, pool->acquire(), std::chrono::seconds{30})};
	REQUIRE(lost);
	int const lost_pid = (*lost)->backend_pid();
	CHECK(lost_pid != 0);

	try {
		(void)conflux::file_io::block_on(
			fx->reader,
			(*lost)->query("SELECT pg_terminate_backend(pg_backend_pid())"),
			std::chrono::seconds{30});
		FAIL("expected backend termination to surface as PgError");
	} catch (PgError const &e) {
		bool const lost_or_admin = e.is_connection_lost() || e.sqlstate.starts_with("57P");
		CHECK(lost_or_admin);
	}
	lost.reset();
	CHECK(pool->idle() == 0);
	CHECK(pool->total() == 0);

	std::optional<Pool::Lease> replacement{
		conflux::file_io::block_on(fx->reader, pool->acquire(), std::chrono::seconds{30})};
	REQUIRE(replacement);
	CHECK((*replacement)->backend_pid() != 0);
	auto r = conflux::file_io::block_on(fx->reader, (*replacement)->query("SELECT 7::int8"), std::chrono::seconds{30});
	REQUIRE(r.rows() == 1);
	CHECK(r[0].as<std::int64_t>(0) == 7);

	replacement.reset();
	pool->close();
}

TEST_CASE(
	"db: transaction query deadline cancels and rolls back",
	"[db][integration][pressure]") {
	auto ci = conninfo();
	if (!ci) {
		SKIP("PG_TEST_CONNINFO not set");
	}
	auto fx = require_ring_fixture();
	conflux::file_io::CurrentFileReaderScope const scope{&fx->reader};

	auto conn = connect_or_skip(*fx, *ci);
	conflux::file_io::block_on(
		fx->reader,
		conn->query(R"(CREATE TEMP TABLE tx_deadline_test (id int8 PRIMARY KEY, v text))"),
		std::chrono::seconds{30});

	try {
		conflux::file_io::block_on(
			fx->reader,
			with_transaction(
				*conn,
				TxOptions{},
				[](Connection &c) -> Task<void> {
					co_await c.query("INSERT INTO tx_deadline_test VALUES (1, 'pending')");
					co_await c.query(
						"SELECT pg_sleep(10)",
						{},
						QueryOptions{.deadline = std::make_optional(std::chrono::milliseconds{100})});
				}),
			std::chrono::seconds{30});
		FAIL("expected query deadline inside transaction");
	} catch (PgError const &e) { CHECK(e.sqlstate == "57014"); }

	auto r = conflux::file_io::block_on(
		fx->reader,
		conn->query("SELECT count(*) FROM tx_deadline_test WHERE id = 1"),
		std::chrono::seconds{30});
	REQUIRE(r.rows() == 1);
	CHECK(r[0].as<std::int64_t>(0) == 0);
}

TEST_CASE(
	"db: transactions retain temporary bodies across suspension",
	"[db][integration][review-regression]") {
	auto ci = conninfo();
	if (!ci) {
		SKIP("PG_TEST_CONNINFO not set");
	}
	auto fx = require_ring_fixture();
	conflux::file_io::CurrentFileReaderScope const scope{&fx->reader};
	auto conn = connect_or_skip(*fx, *ci);
	std::weak_ptr<int> weak;
	auto value = std::make_shared<int>(42);
	weak = value;
	auto transaction = with_transaction(*conn, TxOptions{}, [value = std::move(value)](Connection &) -> Task<int> {
		co_return *value;
	});
	CHECK_FALSE(weak.expired());
	CHECK(conflux::file_io::block_on(fx->reader, std::move(transaction), std::chrono::seconds{30}) == 42);
	CHECK(weak.expired());
}

TEST_CASE(
	"db: with_transaction commit and rollback",
	"[db][integration]") {
	auto ci = conninfo();
	if (!ci) {
		SKIP("PG_TEST_CONNINFO not set");
	}
	auto fx = require_ring_fixture();
	conflux::file_io::CurrentFileReaderScope const scope{&fx->reader};

	auto conn = connect_or_skip(*fx, *ci);
	conflux::file_io::block_on(
		fx->reader,
		conn->query(R"(CREATE TEMP TABLE tx_test (id int8 PRIMARY KEY, v text))"),
		std::chrono::seconds{30});

	// Commit path: row must persist.
	conflux::file_io::block_on(
		fx->reader,
		with_transaction(
			*conn,
			TxOptions{},
			[](Connection &c) -> Task<void> { co_await c.query("INSERT INTO tx_test VALUES (1, 'committed')"); }),
		std::chrono::seconds{30});
	{
		auto r = conflux::file_io::block_on(
			fx->reader,
			conn->query("SELECT v FROM tx_test WHERE id = 1"),
			std::chrono::seconds{30});
		REQUIRE(r.rows() == 1);
		CHECK(r[0].as<std::string>(0) == "committed");
	}

	// Rollback path: thrown exception must roll back the INSERT.
	try {
		conflux::file_io::block_on(
			fx->reader,
			with_transaction(
				*conn,
				TxOptions{},
				[](Connection &c) -> Task<void> {
					co_await c.query("INSERT INTO tx_test VALUES (2, 'rolledback')");
					throw std::runtime_error{"deliberate"};
				}),
			std::chrono::seconds{30});
		FAIL("expected exception");
	} catch (std::runtime_error const &e) { CHECK(std::string_view{e.what()} == "deliberate"); }
	{
		auto r = conflux::file_io::block_on(
			fx->reader,
			conn->query("SELECT count(*) FROM tx_test WHERE id = 2"),
			std::chrono::seconds{30});
		REQUIRE(r.rows() == 1);
		CHECK(r[0].as<std::int64_t>(0) == 0);
	}
}
TEST_CASE(
	"db: QueryCache integrated load/use",
	"[db][integration]") {
	auto ci = conninfo();
	if (!ci) {
		SKIP("PG_TEST_CONNINFO not set");
	}
	auto fx = require_ring_fixture();
	conflux::file_io::CurrentFileReaderScope const scope{&fx->reader};

	auto root = std::filesystem::temp_directory_path()
			  / std::format("conflux_db_qc_int_{}", std::chrono::steady_clock::now().time_since_epoch().count());
	std::filesystem::create_directories(root);
	{
		std::ofstream out{root / "select_two.psql"};
		out << "SELECT 2::int8";
	}

	QueryCache const qc{root};
	auto sql = qc.load_or_throw("select_two");
	REQUIRE(sql);

	auto conn = connect_or_skip(*fx, *ci);
	auto r = conflux::file_io::block_on(fx->reader, conn->query(*sql), std::chrono::seconds{30});
	REQUIRE(r.rows() == 1);
	CHECK(r[0].as<std::int64_t>(0) == 2);

	std::error_code ec;
	std::filesystem::remove_all(root, ec);
}
TEST_CASE(
	"db: QueryCache async load outlives cache object",
	"[db][integration]") {
	auto fx = require_ring_fixture();
	conflux::file_io::CurrentFileReaderScope const scope{&fx->reader};

	auto dir = std::filesystem::temp_directory_path()
			 / std::format("conflux_db_qc_async_{}", std::chrono::steady_clock::now().time_since_epoch().count());
	std::filesystem::create_directories(dir);
	{
		std::ofstream out{dir / "select_async.psql"};
		out << "SELECT 12::int8";
	}

	std::optional<Task<std::shared_ptr<std::string const>>> pending;
	{
		QueryCache qc{dir};
		pending.emplace(qc.load_async("select_async"));
	}

	auto sql = conflux::file_io::block_on(fx->reader, std::move(*pending), std::chrono::seconds{30});
	REQUIRE(sql);
	CHECK(*sql == "SELECT 12::int8");

	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
}
TEST_CASE(
	"db: cancel_inflight zero-arg uses connection cancel pool",
	"[db][integration]") {
	auto ci = conninfo();
	if (!ci) {
		SKIP("PG_TEST_CONNINFO not set");
	}
	auto fx = require_ring_fixture();
	conflux::file_io::CurrentFileReaderScope const scope{&fx->reader};

	auto conn = connect_or_skip(*fx, *ci);

	std::atomic_flag done{};
	std::exception_ptr err;
	[](std::atomic_flag *d, std::exception_ptr *e, decltype(conn->query("")) qt) -> Task<void> {
		try {
			co_await std::move(qt);
		} catch (...) { *e = std::current_exception(); }
		d->test_and_set(std::memory_order_release);
	}(&done, &err, conn->query("SELECT pg_sleep(10)"))
																						.detach();

	std::this_thread::sleep_for(std::chrono::milliseconds{100});
	conflux::file_io::block_on(fx->reader, conn->cancel_inflight(), std::chrono::seconds{30});
	conflux::file_io::pump_until(fx->reader, done, std::chrono::seconds{10});

	REQUIRE(err);
	try {
		rethrow_exception(err);
	} catch (PgError const &e) { CHECK(e.sqlstate == "57014"); } catch (...) {
		FAIL("expected PgError");
	}
}
TEST_CASE(
	"db: query with deadline cancels slow query",
	"[db][integration]") {
	auto ci = conninfo();
	if (!ci) {
		SKIP("PG_TEST_CONNINFO not set");
	}
	auto fx = require_ring_fixture();
	conflux::file_io::CurrentFileReaderScope const scope{&fx->reader};

	auto conn = connect_or_skip(*fx, *ci);

	QueryOptions const opts{.deadline = std::chrono::milliseconds{200}};
	auto observed = [](Task<Result> query, std::thread::id owner) -> Task<bool> {
		try {
			auto result = co_await std::move(query);
			co_return false;
		} catch (PgError const &error) {
			if (error.sqlstate != "57014") {
				throw;
			}
			co_return std::this_thread::get_id() == owner;
		}
	}(conn->query("SELECT pg_sleep(10)", Params{}, opts), std::this_thread::get_id());
	CHECK(conflux::file_io::block_on(fx->reader, std::move(observed), std::chrono::seconds{30}));
}

TEST_CASE(
	"db: delayed deadline cancel does not cancel the next query",
	"[db][integration]") {
	auto ci = conninfo();
	if (!ci) {
		SKIP("PG_TEST_CONNINFO not set");
	}
	auto fx = require_ring_fixture();
	conflux::file_io::CurrentFileReaderScope const scope{&fx->reader};

	auto cancel_pool = std::make_shared<WorkPool>(WorkPoolOptions{.threads = 1});
	std::atomic_bool release_cancel_pool{false};
	std::atomic_bool blocker_started{false};
	REQUIRE(cancel_pool->enqueue([&] {
		blocker_started.store(true, std::memory_order_release);
		blocker_started.notify_one();
		release_cancel_pool.wait(false, std::memory_order_acquire);
	}));
	blocker_started.wait(false, std::memory_order_acquire);

	ConnectParams params{.conninfo = *ci, .connect_deadline = std::chrono::seconds{10}, .cancel_pool = cancel_pool};
	auto conn = conflux::file_io::block_on(fx->reader, Connection::connect(params), std::chrono::seconds{30});

	std::jthread unblocker{[&] {
		std::this_thread::sleep_for(std::chrono::milliseconds{150});
		release_cancel_pool.store(true, std::memory_order_release);
		release_cancel_pool.notify_one();
	}};

	QueryOptions const opts{.deadline = std::chrono::milliseconds{10}};
	try {
		(void)conflux::file_io::block_on(
			fx->reader,
			conn->query("SELECT pg_sleep(0.05)", Params{}, opts),
			std::chrono::seconds{30});
		FAIL("expected deadline cancellation");
	} catch (PgError const &e) { CHECK(e.sqlstate == "57014"); }

	auto r = conflux::file_io::block_on(
		fx->reader,
		conn->query("SELECT pg_sleep(0.2), 42::int8 AS v"),
		std::chrono::seconds{30});
	REQUIRE(r.ok());
	REQUIRE(r.rows() == 1);
	CHECK(r[0].as<std::int64_t>(1) == 42);
	release_cancel_pool.store(true, std::memory_order_release);
}

TEST_CASE(
	"db: ConnectParams can share an explicit cancel pool",
	"[db][integration]") {
	auto ci = conninfo();
	if (!ci) {
		SKIP("PG_TEST_CONNINFO not set");
	}
	auto fx = require_ring_fixture();
	conflux::file_io::CurrentFileReaderScope const scope{&fx->reader};

	auto cancel_pool = std::make_shared<WorkPool>(WorkPoolOptions{.threads = 1});
	ConnectParams params{.conninfo = *ci, .cancel_pool = cancel_pool};
	auto conn = conflux::file_io::block_on(fx->reader, Connection::connect(params), std::chrono::seconds{30});

	std::atomic_flag done{};
	std::exception_ptr err;
	[](std::atomic_flag *d, std::exception_ptr *e, decltype(conn->query("")) qt) -> Task<void> {
		try {
			co_await std::move(qt);
		} catch (...) { *e = std::current_exception(); }
		d->test_and_set(std::memory_order_release);
	}(&done, &err, conn->query("SELECT pg_sleep(10)"))
																						.detach();

	std::this_thread::sleep_for(std::chrono::milliseconds{100});
	conflux::file_io::block_on(fx->reader, conn->cancel_inflight(), std::chrono::seconds{30});
	conflux::file_io::pump_until(fx->reader, done, std::chrono::seconds{10});

	REQUIRE(err);
	try {
		rethrow_exception(err);
	} catch (PgError const &e) { CHECK(e.sqlstate == "57014"); } catch (...) {
		FAIL("expected PgError");
	}
}
TEST_CASE(
	"db: exec_cached auto-prepares on first call and reuses on second",
	"[db][integration]") {
	auto ci = conninfo();
	if (!ci) {
		SKIP("PG_TEST_CONNINFO not set");
	}
	auto fx = require_ring_fixture();
	conflux::file_io::CurrentFileReaderScope const scope{&fx->reader};

	auto conn = connect_or_skip(*fx, *ci);

	StatementCache sc;
	auto stmt = sc.get("SELECT $1::int8 + $2::int8");

	{
		Params p;
		p.add(std::int64_t{10}).add(std::int64_t{32});
		auto r =
			conflux::file_io::block_on(fx->reader, conn->exec_cached(stmt, std::move(p)), std::chrono::seconds{30});
		REQUIRE(r.rows() == 1);
		CHECK(r[0].as<std::int64_t>(0) == 42);
	}
	{
		Params p;
		p.add(std::int64_t{1}).add(std::int64_t{99});
		auto r =
			conflux::file_io::block_on(fx->reader, conn->exec_cached(stmt, std::move(p)), std::chrono::seconds{30});
		REQUIRE(r.rows() == 1);
		CHECK(r[0].as<std::int64_t>(0) == 100);
	}
}

TEST_CASE(
	"db: pool warmup propagates immediate connection failures",
	"[db]") {
	SECTION("missing owner reader") {
		conflux::file_io::CurrentFileReaderScope const scope{nullptr};
		CHECK_THROWS_AS(Pool::create(PoolConfig{}), PgError);
	}
	SECTION("invalid libpq parameters") {
		auto fx = require_ring_fixture();
		conflux::file_io::CurrentFileReaderScope const scope{&fx->reader};
		CHECK_THROWS_AS(Pool::create(PoolConfig{.conn = {.conninfo = "invalid connection parameters"}}), PgError);
	}
}

TEST_CASE(
	"db: queued pool acquisition rejects unavailable deadlines",
	"[db][integration][pressure]") {
	auto ci = conninfo();
	if (!ci) {
		SKIP("PG_TEST_CONNINFO not set");
	}
	auto fx = require_ring_fixture();
	conflux::file_io::CurrentFileReaderScope const scope{&fx->reader};
	auto pool = Pool::create(PoolConfig{.conn = {.conninfo = *ci}, .min_connections = 0, .max_connections = 1});
	auto held = conflux::file_io::block_on(fx->reader, pool->acquire(), std::chrono::seconds{10});
	SECTION("missing current reader") {
		conflux::file_io::CurrentFileReaderScope const absent{nullptr};
		auto pending = pool->acquire();
		REQUIRE(pending.control().ready());
		CHECK_THROWS_AS(conflux::work::root::join_ready(std::move(pending)).value(), PgError);
	}
	SECTION("submission queue full") {
		while (auto *sqe = ::io_uring_get_sqe(&fx->ring)) {
			::io_uring_prep_nop(sqe);
			::io_uring_sqe_set_data64(sqe, std::numeric_limits<std::uint64_t>::max());
		}
		auto pending = pool->acquire();
		REQUIRE(pending.control().ready());
		CHECK_THROWS_AS(conflux::work::root::join_ready(std::move(pending)).value(), PgError);
	}
	SECTION("cancellation wake works with a full submission queue") {
		auto pending = pool->acquire();
		while (auto *sqe = ::io_uring_get_sqe(&fx->ring)) {
			::io_uring_prep_nop(sqe);
			::io_uring_sqe_set_data64(sqe, std::numeric_limits<std::uint64_t>::max());
		}
		auto control = pending.control();
		std::jthread cancel{[control]() mutable { auto _ = control.request_cancel(); }};
		cancel.join();
		REQUIRE(::io_uring_submit(&fx->ring) >= 0);
		CHECK_THROWS_AS(conflux::file_io::block_on(fx->reader, std::move(pending), std::chrono::seconds{1}), Cancelled);
		while (fx->completions.pending() != 0) {
			conflux::file_io::block_on(
				fx->reader,
				fx->reader.async_timeout(std::chrono::milliseconds{1}),
				std::chrono::seconds{1});
		}
	}

	pool->close();
}

TEST_CASE(
	"db: pool cancellation from another thread resumes on the owner",
	"[db][integration][pressure]") {
	auto ci = conninfo();
	if (!ci) {
		SKIP("PG_TEST_CONNINFO not set");
	}
	auto fx = require_ring_fixture();
	conflux::file_io::CurrentFileReaderScope const scope{&fx->reader};
	std::chrono::milliseconds acquire_timeout{std::chrono::seconds{60}};
	SECTION("with acquisition deadline") {}
	SECTION("without acquisition deadline") {
		acquire_timeout = std::chrono::milliseconds{0};
	}
	auto pool = Pool::create(
		PoolConfig{
			.conn = {.conninfo = *ci},
			.min_connections = 0,
			.max_connections = 1,
			.acquire_timeout = acquire_timeout,
			.max_waiters = 1});
	auto held = conflux::file_io::block_on(fx->reader, pool->acquire(), std::chrono::seconds{10});
	auto pending = pool->acquire();
	auto control = pending.control();
	auto observed = [](Task<Pool::Lease> task, std::thread::id owner) -> Task<bool> {
		try {
			auto lease = co_await std::move(task);
			co_return false;
		} catch (conflux::work::root::CancelledError const &) { co_return std::this_thread::get_id() == owner; }
	}(std::move(pending), std::this_thread::get_id());
	std::jthread cancel_thread{[control]() mutable { auto _ = control.request_cancel(); }};
	cancel_thread.join();
	CHECK(conflux::file_io::block_on(fx->reader, std::move(observed), std::chrono::seconds{1}));
	auto next = pool->acquire();
	CHECK_FALSE(next.control().ready());
	held = Pool::Lease{};
	auto lease = conflux::file_io::block_on(fx->reader, std::move(next), std::chrono::seconds{1});
	CHECK(static_cast<bool>(lease));
	pool->close();
	while (fx->completions.pending() != 0) {
		conflux::file_io::block_on(
			fx->reader,
			fx->reader.async_timeout(std::chrono::milliseconds{1}),
			std::chrono::seconds{1});
	}
}

TEST_CASE(
	"db: expired pool waiters release queue capacity while connections stay occupied",
	"[db][integration][pressure]") {
	auto ci = conninfo();
	if (!ci) {
		SKIP("PG_TEST_CONNINFO not set");
	}
	auto fx = require_ring_fixture();
	conflux::file_io::CurrentFileReaderScope const scope{&fx->reader};
	auto pool = Pool::create(
		PoolConfig{
			.conn = {.conninfo = *ci},
			.min_connections = 0,
			.max_connections = 1,
			.acquire_timeout = std::chrono::milliseconds{10},
			.max_waiters = 1});
	auto held = conflux::file_io::block_on(fx->reader, pool->acquire(), std::chrono::seconds{10});
	for (int i = 0; i < 4; ++i) {
		auto pending = pool->acquire();
		auto rejected = pool->acquire();
		REQUIRE(rejected.control().ready());
		try {
			auto _ = conflux::work::root::join_ready(std::move(rejected)).value();
			FAIL("expected bounded queue rejection");
		} catch (PgError const &error) {
			CHECK(std::string_view{error.what()}.find("queue full") != std::string_view::npos);
		}
		try {
			conflux::file_io::block_on(fx->reader, std::move(pending), std::chrono::seconds{1});
			FAIL("expected acquire timeout");
		} catch (PgError const &error) {
			CHECK(std::string_view{error.what()}.find("acquire timeout") != std::string_view::npos);
		}
	}
	pool->close();
	while (fx->completions.pending() != 0) {
		conflux::file_io::block_on(
			fx->reader,
			fx->reader.async_timeout(std::chrono::milliseconds{1}),
			std::chrono::seconds{1});
	}
}

TEST_CASE(
	"db: queued pool acquires recover lost capacity without a new caller",
	"[db][integration][pressure]") {
	auto ci = conninfo();
	if (!ci) {
		SKIP("PG_TEST_CONNINFO not set");
	}
	auto fx = require_ring_fixture();
	conflux::file_io::CurrentFileReaderScope const scope{&fx->reader};
	auto pool = Pool::create(
		PoolConfig{
			.conn = {.conninfo = *ci},
			.min_connections = 0,
			.max_connections = 1,
			.acquire_timeout = std::chrono::seconds{10}});
	std::optional<Pool::Lease> held{conflux::file_io::block_on(fx->reader, pool->acquire(), std::chrono::seconds{10})};
	auto pending = pool->acquire();
	SECTION("broken connection returned on owner") {
		(*held)->close();
		held.reset();
	}
	SECTION("lease dropped on another thread") {
		std::jthread drop{[lease = std::move(held)]() mutable { lease.reset(); }};
		drop.join();
	}
	auto recovered = conflux::file_io::block_on(fx->reader, std::move(pending), std::chrono::seconds{2});
	REQUIRE(static_cast<bool>(recovered));
	auto result = conflux::file_io::block_on(fx->reader, recovered->query("SELECT 42::int8"), std::chrono::seconds{2});
	CHECK(result[0].as<std::int64_t>(0) == 42);
	pool->close();
	while (fx->completions.pending() != 0) {
		conflux::file_io::block_on(
			fx->reader,
			fx->reader.async_timeout(std::chrono::milliseconds{1}),
			std::chrono::seconds{1});
	}
}

TEST_CASE(
	"db: cancellation bursts preserve pool capacity",
	"[db][integration][pressure]") {
	auto ci = conninfo();
	if (!ci) {
		SKIP("PG_TEST_CONNINFO not set");
	}
	auto fx = RingFixture::make(8);
	REQUIRE(fx);
	conflux::file_io::CurrentFileReaderScope scope{&fx->reader};
	auto pool = Pool::create(
		PoolConfig{
			.conn = {.conninfo = *ci},
			.min_connections = 0,
			.max_connections = 1,
			.acquire_timeout = std::chrono::milliseconds{500}});
	auto held = conflux::file_io::block_on(fx->reader, pool->acquire(), std::chrono::seconds{5});
	std::vector<Task<Pool::Lease>> tasks;
	for (int i = 0; i < 9; ++i) {
		tasks.push_back(pool->acquire());
		REQUIRE(::io_uring_submit(&fx->ring) >= 0);
	}
	std::jthread cancel{[&] {
		for (std::size_t i = 0; i < 8; ++i) {
			auto control = tasks[i].control();
			auto _ = control.request_cancel();
		}
	}};
	cancel.join();
	conflux::file_io::block_on(
		fx->reader,
		fx->reader.async_timeout(std::chrono::milliseconds{10}),
		std::chrono::seconds{1});
	for (std::size_t i = 0; i < 8; ++i) {
		REQUIRE(tasks[i].control().ready());
		CHECK_THROWS_AS(
			conflux::work::root::join_ready(std::move(tasks[i])).value(),
			conflux::work::root::CancelledError);
	}
	CHECK_FALSE(tasks.back().control().ready());
	held = Pool::Lease{};
	auto lease = conflux::file_io::block_on(fx->reader, std::move(tasks.back()), std::chrono::seconds{1});
	CHECK(static_cast<bool>(lease));
	pool->close();
	while (fx->completions.pending() != 0) {
		conflux::file_io::block_on(
			fx->reader,
			fx->reader.async_timeout(std::chrono::milliseconds{10}),
			std::chrono::seconds{2});
	}
}
TEST_CASE(
	"db: last foreign lease destroys pool on owner",
	"[db][integration][pressure]") {
	auto ci = conninfo();
	if (!ci) {
		SKIP("PG_TEST_CONNINFO not set");
	}
	auto fx = require_ring_fixture();
	conflux::file_io::CurrentFileReaderScope scope{&fx->reader};
	auto pool = Pool::create(PoolConfig{.conn = {.conninfo = *ci}, .min_connections = 0, .max_connections = 1});
	auto held = conflux::file_io::block_on(fx->reader, pool->acquire(), std::chrono::seconds{5});
	auto observed = [](Task<Pool::Lease> pending, std::thread::id owner) -> Task<bool> {
		try {
			auto lease = co_await std::move(pending);
			co_return false;
		} catch (conflux::work::root::CancelledError const &) { co_return std::this_thread::get_id() == owner; }
	}(pool->acquire(), std::this_thread::get_id());
	pool.reset();
	std::jthread drop{[lease = std::move(held)]() mutable { lease = Pool::Lease{}; }};
	SECTION("producer finishes before the owner pumps") {
		drop.join();
	}
	SECTION("owner pumps concurrently with the producer") {}
	CHECK_FALSE(observed.control().ready());
	CHECK(conflux::file_io::block_on(fx->reader, std::move(observed), std::chrono::seconds{1}));
	if (drop.joinable()) {
		drop.join();
	}
	while (fx->completions.pending() != 0) {
		conflux::file_io::block_on(
			fx->reader,
			fx->reader.async_timeout(std::chrono::milliseconds{10}),
			std::chrono::seconds{2});
	}
}
TEST_CASE(
	"db: acquire rechecks close after inline waiter completion",
	"[db][integration][pressure]") {
	auto ci = conninfo();
	if (!ci) {
		SKIP("PG_TEST_CONNINFO not set");
	}
	auto fx = require_ring_fixture();
	conflux::file_io::CurrentFileReaderScope scope{&fx->reader};
	int acquisitions = 0;
	auto [hook_task, hook_source] =
		conflux::work::root::make_task_source<void>(conflux::work::root::SubmitOptions{.enable_cancellation = false});
	auto pool = Pool::create(
		PoolConfig{
			.conn = {.conninfo = *ci},
			.min_connections = 0,
			.max_connections = 1,
			.on_acquire = [&](Connection &) -> Task<void> {
				if (++acquisitions == 2) {
					co_await std::move(hook_task);
				}
				co_return;
			}});
	auto held = conflux::file_io::block_on(fx->reader, pool->acquire(), std::chrono::seconds{5});
	auto rejected = [](Task<Pool::Lease> pending, std::shared_ptr<Pool> pool) -> Task<bool> {
		try {
			auto lease = co_await std::move(pending);
			co_return false;
		} catch (PgError const &) {}
		auto next = pool->acquire();
		if (!next.control().ready()) {
			co_return false;
		}
		try {
			auto lease = conflux::work::root::join_ready(std::move(next)).value();
			co_return false;
		} catch (PgError const &) { co_return true; }
	}(pool->acquire(), pool);
	auto pending = pool->acquire();
	auto control = pending.control();
	auto closer = [](Task<Pool::Lease> pending, std::shared_ptr<Pool> pool) -> Task<void> {
		try {
			auto lease = co_await std::move(pending);
		} catch (conflux::work::root::CancelledError const &) { pool->close(); }
		co_return;
	}(std::move(pending), pool);
	std::jthread cancel{[control]() mutable { auto _ = control.request_cancel(); }};
	cancel.join();
	held = Pool::Lease{};
	auto _ = hook_source.try_set_exception(std::make_exception_ptr(PgError{"acquire hook failure"}));
	REQUIRE(rejected.control().ready());
	CHECK(conflux::work::root::join_ready(std::move(rejected)).value());
	REQUIRE(closer.control().ready());
	conflux::work::root::join_ready(std::move(closer)).value();
	conflux::file_io::block_on(
		fx->reader,
		fx->reader.async_timeout(std::chrono::milliseconds{1}),
		std::chrono::seconds{1});
	while (fx->completions.pending() != 0) {
		conflux::file_io::block_on(
			fx->reader,
			fx->reader.async_timeout(std::chrono::milliseconds{10}),
			std::chrono::seconds{2});
	}
}
