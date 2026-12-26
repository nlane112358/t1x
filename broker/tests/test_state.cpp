#include "state.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <variant>

using namespace std::chrono_literals;

namespace {

Position make_position(
    std::string account,
    std::int64_t con_id,
    std::string symbol,
    std::string exchange,
    double qty,
    double avg_cost) {
    return Position{
        .account = std::move(account),
        .con_id = con_id,
        .symbol = std::move(symbol),
        .sec_type = "STK",
        .exchange = std::move(exchange),
        .currency = "USD",
        .position = qty,
        .avg_cost = avg_cost,
    };
}

} // namespace

TEST(WatchStateTest, UpsertKeysByAccountAndConId) {
    WatchState state;
    state.upsert_position(make_position("U1", 100, "AAPL", "NASDAQ", 10.0, 180.0));
    state.upsert_position(make_position("U1", 200, "MSFT", "NASDAQ", 5.0, 410.0));
    state.upsert_position(make_position("U2", 100, "AAPL", "NASDAQ", 20.0, 182.0));

    auto snap = state.snapshot();
    EXPECT_EQ(snap.positions.size(), 3U);

    state.upsert_position(make_position("U1", 100, "AAPL", "SMART", 25.0, 185.0));
    auto updated = state.snapshot();
    EXPECT_EQ(updated.positions.size(), 3U);

    // Earlier snapshot remains isolated.
    EXPECT_DOUBLE_EQ(snap.positions.at({"U1", 100}).position, 10.0);

    const auto list = updated.position_list();
    ASSERT_EQ(list.size(), 3U);
    EXPECT_EQ(list[0].account, "U1");
    EXPECT_EQ(list[0].con_id, 100);
    EXPECT_EQ(list[0].exchange, "SMART");
    EXPECT_DOUBLE_EQ(list[0].position, 25.0);
    EXPECT_DOUBLE_EQ(list[0].avg_cost, 185.0);
    EXPECT_EQ(list[1].account, "U1");
    EXPECT_EQ(list[1].con_id, 200);
    EXPECT_EQ(list[2].account, "U2");
    EXPECT_EQ(list[2].con_id, 100);
}

TEST(WatchStateTest, ZeroPositionRemovesOnlyMatchingKey) {
    WatchState state;
    state.upsert_position(make_position("U1", 100, "AAPL", "NASDAQ", 10.0, 180.0));
    state.upsert_position(make_position("U2", 100, "AAPL", "NASDAQ", 20.0, 182.0));

    state.upsert_position(make_position("U1", 100, "AAPL", "NASDAQ", 0.0, 0.0));
    auto snap = state.snapshot();
    ASSERT_EQ(snap.positions.size(), 1U);
    EXPECT_TRUE(snap.positions.contains({"U2", 100}));

    state.upsert_position(make_position("U2", 100, "AAPL", "NASDAQ", -0.0, 0.0));
    EXPECT_TRUE(state.snapshot().positions.empty());
}

TEST(WatchStateTest, PositionJsonIncludesConIdAndExchange) {
    const Position pos = make_position("DU1", 265598, "AAPL", "NASDAQ", 100.0, 185.25);
    const nlohmann::json encoded = pos;
    EXPECT_EQ(encoded.at("account"), "DU1");
    EXPECT_EQ(encoded.at("con_id"), 265598);
    EXPECT_EQ(encoded.at("symbol"), "AAPL");
    EXPECT_EQ(encoded.at("sec_type"), "STK");
    EXPECT_EQ(encoded.at("exchange"), "NASDAQ");
    EXPECT_EQ(encoded.at("currency"), "USD");
    EXPECT_DOUBLE_EQ(encoded.at("position").get<double>(), 100.0);
    EXPECT_DOUBLE_EQ(encoded.at("avg_cost").get<double>(), 185.25);
}

TEST(CommandQueueTest, FifoOrderingAndCapacityEnforcement) {
    asio::io_context io;
    CommandQueue queue(2);

    auto slot1 = std::make_shared<OneShotSlot<std::string>>(io.get_executor(), 1s);
    auto slot2 = std::make_shared<OneShotSlot<std::string>>(io.get_executor(), 1s);
    auto slot3 = std::make_shared<OneShotSlot<std::string>>(io.get_executor(), 1s);

    EXPECT_TRUE(queue.try_push(ServerTimeCmd{ReplySender<std::string>(slot1)}));
    EXPECT_TRUE(queue.try_push(ServerTimeCmd{ReplySender<std::string>(slot2)}));
    EXPECT_FALSE(queue.try_push(ServerTimeCmd{ReplySender<std::string>(slot3)}));

    const auto deadline = std::chrono::steady_clock::now() + 50ms;
    auto first = queue.pop_wait_until(deadline, [] { return false; });
    ASSERT_TRUE(first.has_value());
    std::get<ServerTimeCmd>(*first).reply.send(std::string("first"));

    auto second = queue.pop_wait_until(deadline, [] { return false; });
    ASSERT_TRUE(second.has_value());
    std::get<ServerTimeCmd>(*second).reply.send(std::string("second"));

    OneShotSlot<std::string>::Result r1;
    OneShotSlot<std::string>::Result r2;
    asio::co_spawn(io, [&]() -> asio::awaitable<void> {
        r1 = co_await slot1->wait();
        r2 = co_await slot2->wait();
    }, asio::detached);
    io.run();

    ASSERT_TRUE(r1.has_value());
    ASSERT_TRUE(r2.has_value());
    EXPECT_EQ(*r1, "first");
    EXPECT_EQ(*r2, "second");
}

TEST(CommandQueueTest, PopWaitUntilTimesOutWhenEmpty) {
    CommandQueue queue(4);
    const auto start = std::chrono::steady_clock::now();
    auto cmd = queue.pop_wait_until(start + 25ms, [] { return false; });
    EXPECT_FALSE(cmd.has_value());
    EXPECT_GE(std::chrono::steady_clock::now() - start, 20ms);
}

TEST(CommandQueueTest, WakesOnPredicateAndReceivesCrossThreadPush) {
    asio::io_context io;
    CommandQueue queue(4);
    std::atomic<bool> should_wake{false};

    std::jthread waker([&] {
        std::this_thread::sleep_for(20ms);
        should_wake.store(true);
        queue.wake();
    });

    const auto wake_start = std::chrono::steady_clock::now();
    auto none = queue.pop_wait_until(wake_start + 5s, [&] { return should_wake.load(); });
    EXPECT_FALSE(none.has_value());
    EXPECT_LT(std::chrono::steady_clock::now() - wake_start, 1s);

    auto slot = std::make_shared<OneShotSlot<std::string>>(io.get_executor(), 1s);
    std::jthread producer([&] {
        std::this_thread::sleep_for(20ms);
        EXPECT_TRUE(queue.try_push(ServerTimeCmd{ReplySender<std::string>(slot)}));
    });

    auto received = queue.pop_wait_until(std::chrono::steady_clock::now() + 5s, [] { return false; });
    ASSERT_TRUE(received.has_value());
    EXPECT_TRUE(std::holds_alternative<ServerTimeCmd>(*received));
}

TEST(CommandQueueTest, CloseClearsPendingCommandsAndRejectsPushes) {
    asio::io_context io;
    CommandQueue queue(4);
    auto queued_slot = std::make_shared<OneShotSlot<std::string>>(io.get_executor(), 1s);
    ASSERT_TRUE(queue.try_push(ServerTimeCmd{ReplySender<std::string>(queued_slot)}));

    queue.close();
    EXPECT_TRUE(queue.is_closed());

    auto rejected_slot = std::make_shared<OneShotSlot<std::string>>(io.get_executor(), 1s);
    EXPECT_FALSE(queue.try_push(ServerTimeCmd{ReplySender<std::string>(rejected_slot)}));

    OneShotSlot<std::string>::Result queued_result;
    asio::co_spawn(io, [&]() -> asio::awaitable<void> {
        queued_result = co_await queued_slot->wait();
    }, asio::detached);
    io.run();

    ASSERT_FALSE(queued_result.has_value());
    EXPECT_EQ(queued_result.error(), "broker unavailable");
}

TEST(OneShotSlotTest, ResolvesValueAndFirstWriteWins) {
    asio::io_context io;
    auto slot = std::make_shared<OneShotSlot<std::string>>(io.get_executor(), 1s);

    slot->resolve(std::string("first"));
    slot->resolve(std::string("second"));

    OneShotSlot<std::string>::Result result;
    asio::co_spawn(io, [&]() -> asio::awaitable<void> {
        result = co_await slot->wait();
    }, asio::detached);
    io.run();

    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(*result, "first");
}

TEST(OneShotSlotTest, TimesOutWhenUnresolved) {
    asio::io_context io;
    auto slot = std::make_shared<OneShotSlot<std::string>>(io.get_executor(), 30ms);

    OneShotSlot<std::string>::Result result;
    asio::co_spawn(io, [&]() -> asio::awaitable<void> {
        result = co_await slot->wait();
    }, asio::detached);
    io.run();

    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), "broker request timed out");
}

TEST(OneShotSlotTest, ReplySenderAbandonsOnDestructionAndMoveAssign) {
    asio::io_context io;
    auto slot_a = std::make_shared<OneShotSlot<std::string>>(io.get_executor(), 1s);
    auto slot_b = std::make_shared<OneShotSlot<std::string>>(io.get_executor(), 1s);

    {
        ReplySender<std::string> sender_a(slot_a);
        ReplySender<std::string> moved_a(std::move(sender_a));
        ReplySender<std::string> sender_b(slot_b);
        // Overwriting moved_a abandons slot_a while keeping slot_b alive.
        moved_a = std::move(sender_b);
        moved_a.send(std::string("delivered"));
    }

    OneShotSlot<std::string>::Result result_a;
    OneShotSlot<std::string>::Result result_b;
    asio::co_spawn(io, [&]() -> asio::awaitable<void> {
        result_a = co_await slot_a->wait();
        result_b = co_await slot_b->wait();
    }, asio::detached);
    io.run();

    ASSERT_FALSE(result_a.has_value());
    EXPECT_EQ(result_a.error(), "broker unavailable");
    ASSERT_TRUE(result_b.has_value());
    EXPECT_EQ(*result_b, "delivered");
}

TEST(OneShotSlotTest, ResolvesFromAnotherThread) {
    asio::io_context io;
    auto slot = std::make_shared<OneShotSlot<std::string>>(io.get_executor(), 5s);

    std::jthread resolver([slot] {
        std::this_thread::sleep_for(20ms);
        slot->resolve(std::string("from-worker"));
    });

    OneShotSlot<std::string>::Result result;
    const auto start = std::chrono::steady_clock::now();
    asio::co_spawn(io, [&]() -> asio::awaitable<void> {
        result = co_await slot->wait();
    }, asio::detached);
    io.run();

    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(*result, "from-worker");
    EXPECT_LT(std::chrono::steady_clock::now() - start, 1s);
}
