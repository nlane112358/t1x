#include "events.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <string>
#include <unordered_set>

using json = nlohmann::json;

TEST(EventBusTest, FiltersByTopicAndSymbolAndAssignsMonotonicSeq) {
    EventBus bus(16);
    std::atomic<int> notify_all{0};
    std::atomic<int> notify_aapl{0};

    auto sub_all = bus.subscribe({}, {}, [&] { notify_all.fetch_add(1); });
    auto sub_aapl = bus.subscribe({"tick"}, {"aapl"}, [&] { notify_aapl.fetch_add(1); });

    EXPECT_EQ(bus.subscriber_count(), 2U);

    bus.publish("tick", json{{"price", 150.0}}, "MSFT");
    bus.publish("tick", json{{"price", 180.0}}, "AAPL");
    bus.publish("position", json{{"count", 1}});

    // Edge-triggered notify fires once on empty->non-empty transition.
    EXPECT_EQ(notify_all.load(), 1);
    EXPECT_EQ(notify_aapl.load(), 1);

    auto [all_lines, all_dropped] = sub_all->drain();
    EXPECT_EQ(all_dropped, 0U);
    ASSERT_EQ(all_lines.size(), 3U);
    EXPECT_EQ(json::parse(all_lines[0]).at("seq"), 1);
    EXPECT_EQ(json::parse(all_lines[1]).at("seq"), 2);
    EXPECT_EQ(json::parse(all_lines[2]).at("seq"), 3);

    auto [aapl_lines, aapl_dropped] = sub_aapl->drain();
    EXPECT_EQ(aapl_dropped, 0U);
    ASSERT_EQ(aapl_lines.size(), 1U);
    const json evt = json::parse(aapl_lines[0]);
    EXPECT_EQ(evt.at("event"), "tick");
    EXPECT_EQ(evt.at("data").at("price"), 180.0);

    bus.unsubscribe(sub_aapl);
    EXPECT_EQ(bus.subscriber_count(), 1U);
    EXPECT_TRUE(sub_aapl->is_closed());
}

TEST(EventBusTest, DropsOldestEventsWhenBoundedQueueOverflows) {
    EventBus bus(2);
    auto sub = bus.subscribe({"tick"}, {}, nullptr);

    bus.publish("tick", json{{"i", 1}}, "AAPL");
    bus.publish("tick", json{{"i", 2}}, "AAPL");
    bus.publish("tick", json{{"i", 3}}, "AAPL");

    auto [lines, dropped] = sub->drain();
    EXPECT_EQ(dropped, 1U);
    ASSERT_EQ(lines.size(), 2U);
    EXPECT_EQ(json::parse(lines[0]).at("data").at("i"), 2);
    EXPECT_EQ(json::parse(lines[1]).at("data").at("i"), 3);

    bus.close_all();
    EXPECT_EQ(bus.subscriber_count(), 0U);
    EXPECT_TRUE(sub->is_closed());
}
