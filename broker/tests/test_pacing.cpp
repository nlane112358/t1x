#include "pacing.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <string>

using namespace std::chrono_literals;

TEST(PacingTrackerTest, EnforcesPerSecondMessageLimitAndPrunes) {
    PacingTracker tracker(PacingLimits{.max_messages_per_1s = 2});
    const auto t0 = PacingTracker::Clock::now();

    EXPECT_TRUE(tracker.check_and_record_message(t0).has_value());
    EXPECT_TRUE(tracker.check_and_record_message(t0 + 100ms).has_value());
    const auto blocked = tracker.check_and_record_message(t0 + 200ms);
    EXPECT_FALSE(blocked.has_value());
    EXPECT_NE(blocked.error().find("rate limit"), std::string::npos);

    // After 1s, oldest entry expires.
    EXPECT_TRUE(tracker.check_and_record_message(t0 + 1000ms).has_value());
    EXPECT_EQ(tracker.stats(t0 + 1000ms).messages_last_1s, 2U);
}

TEST(PacingTrackerTest, EnforcesHistoricalIdenticalAndContractRules) {
    PacingTracker tracker(PacingLimits{
        .max_messages_per_1s = 50,
        .max_historical_per_10m = 10,
        .max_historical_per_contract_2s = 2,
        .identical_historical_cooldown = 15s,
    });
    const auto t0 = PacingTracker::Clock::now();

    EXPECT_TRUE(tracker.check_and_record_historical("AAPL|r1", "AAPL", t0).has_value());
    // Identical request within 15s rejected without consuming contract quota.
    const auto dup = tracker.check_and_record_historical("AAPL|r1", "AAPL", t0 + 1s);
    EXPECT_FALSE(dup.has_value());
    EXPECT_NE(dup.error().find("identical"), std::string::npos);

    EXPECT_TRUE(tracker.check_and_record_historical("AAPL|r2", "AAPL", t0 + 100ms).has_value());
    // Third request for same contract within 2s rejected.
    const auto burst = tracker.check_and_record_historical("AAPL|r3", "AAPL", t0 + 500ms);
    EXPECT_FALSE(burst.has_value());
    EXPECT_NE(burst.error().find("per contract"), std::string::npos);

    // After 2s, new non-identical request succeeds.
    EXPECT_TRUE(tracker.check_and_record_historical("AAPL|r3", "AAPL", t0 + 2100ms).has_value());
    // After 15s, identical request r1 is allowed again.
    EXPECT_TRUE(tracker.check_and_record_historical("AAPL|r1", "AAPL", t0 + 15s).has_value());
}

TEST(PacingTrackerTest, EnforcesTenMinuteHistoricalCapAndViolationCooldown) {
    PacingTracker tracker(PacingLimits{
        .max_messages_per_1s = 50,
        .max_historical_per_10m = 2,
        .max_historical_per_contract_2s = 6,
        .identical_historical_cooldown = 15s,
        .base_violation_cooldown = 10s,
        .max_violation_cooldown = 40s,
    });
    const auto t0 = PacingTracker::Clock::now();

    EXPECT_TRUE(tracker.check_and_record_historical("r1", "AAPL", t0).has_value());
    EXPECT_TRUE(tracker.check_and_record_historical("r2", "MSFT", t0 + 1s).has_value());
    EXPECT_FALSE(tracker.check_and_record_historical("r3", "SPY", t0 + 2s).has_value());

    // After 10 minutes, window resets.
    EXPECT_TRUE(tracker.check_and_record_historical("r3", "SPY", t0 + 10min).has_value());

    // Violation triggers exponential cooldown.
    tracker.record_pacing_violation(t0 + 10min);
    const auto cooled = tracker.check_and_record_historical("r4", "QQQ", t0 + 10min + 5s);
    EXPECT_FALSE(cooled.has_value());
    EXPECT_NE(cooled.error().find("cooldown"), std::string::npos);
    EXPECT_EQ(tracker.stats(t0 + 10min + 5s).violations, 1U);

    // Second violation doubles cooldown to 20s.
    tracker.record_pacing_violation(t0 + 10min + 11s);
    EXPECT_FALSE(tracker.check_and_record_historical("r4", "QQQ", t0 + 10min + 30s).has_value());
    EXPECT_TRUE(tracker.check_and_record_historical("r4", "QQQ", t0 + 10min + 31s).has_value());
}

TEST(PacingTrackerTest, TracksStreamingLineCapsAndReset) {
    PacingTracker tracker(PacingLimits{
        .max_messages_per_1s = 50,
        .max_mkt_data_lines = 2,
        .max_tick_by_tick_lines = 1,
    });
    const auto t0 = PacingTracker::Clock::now();

    EXPECT_TRUE(tracker.acquire_mkt_data_line(1, t0).has_value());
    EXPECT_TRUE(tracker.acquire_mkt_data_line(2, t0).has_value());
    EXPECT_FALSE(tracker.acquire_mkt_data_line(3, t0).has_value());
    tracker.release_mkt_data_line(1);
    EXPECT_TRUE(tracker.acquire_mkt_data_line(3, t0).has_value());

    EXPECT_TRUE(tracker.acquire_tick_by_tick_line(10, t0).has_value());
    EXPECT_FALSE(tracker.acquire_tick_by_tick_line(11, t0).has_value());
    tracker.register_bar_stream(20);

    const auto stats = tracker.stats(t0);
    EXPECT_EQ(stats.active_mkt_data_lines, 2U);
    EXPECT_EQ(stats.active_tick_by_tick_lines, 1U);
    EXPECT_EQ(stats.active_bar_streams, 1U);

    tracker.reset_active_streams();
    const auto cleared = tracker.stats(t0);
    EXPECT_EQ(cleared.active_mkt_data_lines, 0U);
    EXPECT_EQ(cleared.active_tick_by_tick_lines, 0U);
    EXPECT_EQ(cleared.active_bar_streams, 0U);
}
