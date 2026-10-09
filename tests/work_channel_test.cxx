// Plain TU — not a module unit.
#include <catch2/catch_test_macros.hpp>

import std;
import conflux.work.channel;
import conflux.work.root;

namespace work = conflux::work;
namespace root = conflux::work::root;

TEST_CASE(
	"bounded channel discards values outside its mutex",
	"[work][channel][review-regression]") {
	auto [sender, receiver] = work::make_bounded_channel<std::shared_ptr<void>>(1);
	bool destroyed = false;
	struct Value {
		work::BoundedChannelSender<std::shared_ptr<void>> &sender;
		bool &destroyed;
		~Value() { destroyed = sender.closed(); }
	};
	auto value = std::make_shared<Value>(sender, destroyed);
	REQUIRE(sender.try_send(std::move(value)) == work::ChannelSendResult::sent);
	receiver = {};
	CHECK(destroyed);
	CHECK(sender.size() == 0);
}

TEST_CASE(
	"bounded channel rejects zero capacity",
	"[work][channel]") {
	CHECK_THROWS_AS(work::make_bounded_channel<int>(0), std::invalid_argument);
}

TEST_CASE(
	"bounded channel preserves FIFO order and rejects overflow",
	"[work][channel]") {
	auto [sender, receiver] = work::make_bounded_channel<int>(2);
	CHECK(sender.try_send(10) == work::ChannelSendResult::sent);
	CHECK(sender.try_send(20) == work::ChannelSendResult::sent);
	CHECK(sender.try_send(30) == work::ChannelSendResult::full);
	CHECK(receiver.size() == 2);

	auto first = root::value(receiver.next());
	auto second = root::value(receiver.next());
	REQUIRE(first);
	REQUIRE(second);
	CHECK(*first == 10);
	CHECK(*second == 20);

	auto stats = receiver.stats();
	CHECK(stats.high_watermark == 2);
	CHECK(stats.full_rejections == 1);
	CHECK(stats.received == 2);
}

TEST_CASE(
	"bounded channel does not consume a value rejected by backpressure",
	"[work][channel]") {
	auto [sender, receiver] = work::make_bounded_channel<std::string>(1);
	REQUIRE(sender.try_send(std::string{"first"}) == work::ChannelSendResult::sent);
	std::string retryable = "retry me";
	CHECK(sender.try_send(std::move(retryable)) == work::ChannelSendResult::full);
	CHECK(retryable == "retry me");
	CHECK(root::value(receiver.next()) == std::optional<std::string>{"first"});
	CHECK(sender.try_send(std::move(retryable)) == work::ChannelSendResult::sent);
	CHECK(retryable.empty());
}

TEST_CASE(
	"bounded channel writable wait resumes after queued value is consumed",
	"[work][channel]") {
	auto [sender, receiver] = work::make_bounded_channel<int>(1);
	REQUIRE(sender.try_send(1) == work::ChannelSendResult::sent);
	auto writable = sender.async_wait_writable();
	CHECK_FALSE(writable.control().ready());
	CHECK(root::value(receiver.next()) == std::optional{1});
	CHECK(writable.control().ready());
	CHECK(root::blocking_join(std::move(writable)).is_success());
	CHECK(sender.try_send(2) == work::ChannelSendResult::sent);
}

TEST_CASE(
	"bounded channel writable wait reports receiver abandonment",
	"[work][channel]") {
	auto [sender, receiver] = work::make_bounded_channel<int>(1);
	REQUIRE(sender.try_send(1) == work::ChannelSendResult::sent);
	auto writable = sender.async_wait_writable();
	receiver = {};
	auto outcome = root::blocking_join(std::move(writable));
	REQUIRE(outcome.is_failure());
	try {
		std::rethrow_exception(outcome.failure().error);
		FAIL("receiver abandonment should fail a writable wait");
	} catch (work::ChannelError const &error) { CHECK(error.code() == work::ChannelErrorCode::receiver_gone); }
}

TEST_CASE(
	"bounded channel writable wait reports channel close",
	"[work][channel]") {
	auto [sender, receiver] = work::make_bounded_channel<int>(1);
	REQUIRE(sender.try_send(1) == work::ChannelSendResult::sent);
	auto writable = sender.async_wait_writable();
	sender.close();
	auto outcome = root::blocking_join(std::move(writable));
	REQUIRE(outcome.is_failure());
	try {
		std::rethrow_exception(outcome.failure().error);
		FAIL("channel close should fail a writable wait");
	} catch (work::ChannelError const &error) { CHECK(error.code() == work::ChannelErrorCode::closed); }
}

TEST_CASE(
	"bounded channel fulfills a waiting receiver without queueing",
	"[work][channel]") {
	auto [sender, receiver] = work::make_bounded_channel<std::string>(1);
	auto next = receiver.next();
	CHECK_FALSE(next.control().ready());
	CHECK(sender.try_send("ready") == work::ChannelSendResult::sent);
	CHECK(next.control().ready());

	auto value = root::value(std::move(next));
	REQUIRE(value);
	CHECK(*value == "ready");
	CHECK(receiver.size() == 0);
	CHECK(receiver.stats().delivered_to_waiter == 1);
}

TEST_CASE(
	"bounded channel drains queued values before normal EOF",
	"[work][channel]") {
	auto [sender, receiver] = work::make_bounded_channel<int>(2);
	REQUIRE(sender.try_send(1) == work::ChannelSendResult::sent);
	REQUIRE(sender.try_send(2) == work::ChannelSendResult::sent);
	sender.close();
	CHECK(sender.closed());
	CHECK(sender.try_send(3) == work::ChannelSendResult::closed);

	REQUIRE(root::value(receiver.next()) == std::optional{1});
	REQUIRE(root::value(receiver.next()) == std::optional{2});
	CHECK_FALSE(root::value(receiver.next()).has_value());
	CHECK(receiver.stats().terminal_reads == 1);
}

TEST_CASE(
	"bounded channel drains queued values before propagating failure",
	"[work][channel]") {
	auto [sender, receiver] = work::make_bounded_channel<int>(1);
	REQUIRE(sender.try_send(7) == work::ChannelSendResult::sent);
	sender.fail(std::runtime_error{"stream failed"});
	REQUIRE(root::value(receiver.next()) == std::optional{7});
	auto failure = root::blocking_join(receiver.next());
	REQUIRE(failure.is_failure());
	try {
		std::rethrow_exception(failure.failure().error);
		FAIL("channel failure should propagate");
	} catch (std::runtime_error const &error) { CHECK(std::string_view{error.what()} == "stream failed"); }
}

TEST_CASE(
	"bounded channel closes when the last sender is dropped",
	"[work][channel]") {
	auto [sender, receiver] = work::make_bounded_channel<int>(1);
	auto clone = sender;
	sender = {};
	auto pending = receiver.next();
	CHECK_FALSE(pending.control().ready());
	clone = {};
	CHECK(pending.control().ready());
	CHECK_FALSE(root::value(std::move(pending)).has_value());
}

TEST_CASE(
	"bounded channel rejects producers after receiver abandonment",
	"[work][channel]") {
	auto [sender, receiver] = work::make_bounded_channel<int>(1);
	receiver = {};
	CHECK(sender.try_send(1) == work::ChannelSendResult::receiver_gone);
	CHECK(sender.stats().receiver_gone_rejections == 1);
}

TEST_CASE(
	"bounded channel rejects a concurrent receive without disturbing the first",
	"[work][channel]") {
	auto [sender, receiver] = work::make_bounded_channel<int>(1);
	auto first = receiver.next();
	auto second = receiver.next();
	auto concurrent = root::blocking_join(std::move(second));
	REQUIRE(concurrent.is_failure());
	try {
		std::rethrow_exception(concurrent.failure().error);
		FAIL("concurrent receive should fail");
	} catch (work::ChannelError const &error) { CHECK(error.code() == work::ChannelErrorCode::concurrent_receive); }
	REQUIRE(sender.try_send(42) == work::ChannelSendResult::sent);
	CHECK(root::value(std::move(first)) == std::optional{42});
}

TEST_CASE(
	"bounded channel cancels a pending receive when receiver is destroyed",
	"[work][channel]") {
	auto [sender, receiver] = work::make_bounded_channel<int>(1);
	auto pending = receiver.next();
	receiver = {};
	auto outcome = root::blocking_join(std::move(pending));
	CHECK(outcome.is_cancelled());
	CHECK(sender.try_send(1) == work::ChannelSendResult::receiver_gone);
}

TEST_CASE(
	"bounded channel accepts concurrent producers",
	"[work][channel][concurrency]") {
	auto [sender, receiver] = work::make_bounded_channel<int>(256);
	auto left = sender;
	auto right = sender;
	std::jthread a{[left = std::move(left)]() mutable {
		for (int i = 0; i < 100; ++i) {
			if (left.try_send(std::move(i)) != work::ChannelSendResult::sent) {
				std::terminate();
			}
		}
	}};
	std::jthread b{[right = std::move(right)]() mutable {
		for (int i = 100; i < 200; ++i) {
			if (right.try_send(std::move(i)) != work::ChannelSendResult::sent) {
				std::terminate();
			}
		}
	}};
	a.join();
	b.join();
	sender.close();

	std::array<bool, 200> seen{};
	std::size_t count = 0;
	while (auto value = root::value(receiver.next())) {
		REQUIRE(*value >= 0);
		REQUIRE(*value < static_cast<int>(seen.size()));
		CHECK_FALSE(seen[static_cast<std::size_t>(*value)]);
		seen[static_cast<std::size_t>(*value)] = true;
		++count;
	}
	CHECK(count == 200);
	CHECK(std::ranges::all_of(seen, std::identity{}));
}
