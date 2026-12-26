#pragma once

#include "types.hpp"

#include <chrono>
#include <cstdint>
#include <deque>
#include <expected>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

struct PacingLimits {
    size_t max_messages_per_1s = 45;         // IBKR enforces 50 msg/s
    size_t max_historical_per_10m = 60;      // IBKR hard rule: 60 / 10 min
    size_t max_historical_per_contract_2s = 6; // IBKR: 6 identical contract reqs / 2s
    std::chrono::seconds identical_historical_cooldown{15};
    size_t max_mkt_data_lines = 100;         // Standard IBKR line cap
    size_t max_tick_by_tick_lines = 5;       // IBKR tick-by-tick cap
    std::chrono::seconds base_violation_cooldown{15};
    std::chrono::seconds max_violation_cooldown{120};
};

class PacingTracker {
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;

    explicit PacingTracker(PacingLimits limits = {});

    std::expected<void, std::string> check_and_record_message(TimePoint now = Clock::now());

    std::expected<void, std::string> check_and_record_historical(
        const std::string& request_key,
        const std::string& contract_key,
        TimePoint now = Clock::now());

    std::expected<void, std::string> acquire_mkt_data_line(int req_id, TimePoint now = Clock::now());
    void release_mkt_data_line(int req_id);

    std::expected<void, std::string> acquire_tick_by_tick_line(int req_id, TimePoint now = Clock::now());
    void release_tick_by_tick_line(int req_id);

    void register_bar_stream(int req_id);
    void unregister_bar_stream(int req_id);

    void record_pacing_violation(TimePoint now = Clock::now());
    void reset_active_streams();

    [[nodiscard]] PacingStats stats(TimePoint now = Clock::now()) const;

private:
    void prune_locked(TimePoint now) const;

    PacingLimits limits_;
    mutable std::mutex mutex_;
    mutable std::deque<TimePoint> message_times_;
    mutable std::deque<TimePoint> historical_times_;
    mutable std::unordered_map<std::string, TimePoint> identical_historical_;
    mutable std::unordered_map<std::string, std::deque<TimePoint>> contract_historical_;
    std::unordered_set<int> mkt_data_lines_;
    std::unordered_set<int> tick_by_tick_lines_;
    std::unordered_set<int> bar_streams_;
    uint64_t violations_ = 0;
    uint32_t violation_streak_ = 0;
    TimePoint cooldown_until_{};
    TimePoint last_violation_at_{};
};
