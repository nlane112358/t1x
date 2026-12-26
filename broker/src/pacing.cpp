#include "pacing.hpp"

#include <algorithm>

using namespace std::chrono_literals;

PacingTracker::PacingTracker(PacingLimits limits) : limits_(limits) {}

void PacingTracker::prune_locked(TimePoint now) const {
    while (!message_times_.empty() && now - message_times_.front() >= 1s) {
        message_times_.pop_front();
    }

    while (!historical_times_.empty() && now - historical_times_.front() >= 10min) {
        historical_times_.pop_front();
    }

    for (auto it = identical_historical_.begin(); it != identical_historical_.end();) {
        if (now - it->second >= limits_.identical_historical_cooldown) {
            it = identical_historical_.erase(it);
        } else {
            ++it;
        }
    }

    for (auto it = contract_historical_.begin(); it != contract_historical_.end();) {
        auto& q = it->second;
        while (!q.empty() && now - q.front() >= 2s) {
            q.pop_front();
        }
        if (q.empty()) {
            it = contract_historical_.erase(it);
        } else {
            ++it;
        }
    }
}

std::expected<void, std::string> PacingTracker::check_and_record_message(TimePoint now) {
    std::lock_guard lock(mutex_);
    prune_locked(now);

    if (message_times_.size() >= limits_.max_messages_per_1s) {
        return std::unexpected(
            "IBKR outbound message rate limit reached (" +
            std::to_string(limits_.max_messages_per_1s) + "/s)");
    }
    message_times_.push_back(now);
    return {};
}

std::expected<void, std::string> PacingTracker::check_and_record_historical(
    const std::string& request_key,
    const std::string& contract_key,
    TimePoint now) {
    std::lock_guard lock(mutex_);
    prune_locked(now);

    if (now < cooldown_until_) {
        const auto remaining_s = std::chrono::duration_cast<std::chrono::seconds>(
            cooldown_until_ - now + 999ms).count();
        return std::unexpected(
            "IBKR historical pacing cooldown active (" + std::to_string(remaining_s) + "s remaining)");
    }

    if (message_times_.size() >= limits_.max_messages_per_1s) {
        return std::unexpected(
            "IBKR outbound message rate limit reached (" +
            std::to_string(limits_.max_messages_per_1s) + "/s)");
    }

    if (historical_times_.size() >= limits_.max_historical_per_10m) {
        return std::unexpected(
            "IBKR historical pacing limit reached (" +
            std::to_string(limits_.max_historical_per_10m) + " requests per 10 minutes)");
    }

    if (identical_historical_.contains(request_key)) {
        return std::unexpected(
            "IBKR historical pacing limit: identical request made within " +
            std::to_string(limits_.identical_historical_cooldown.count()) + "s");
    }

    if (const auto it = contract_historical_.find(contract_key); it != contract_historical_.end()) {
        if (it->second.size() >= limits_.max_historical_per_contract_2s) {
            return std::unexpected(
                "IBKR historical pacing limit: max " +
                std::to_string(limits_.max_historical_per_contract_2s) +
                " requests per contract within 2s");
        }
    }

    message_times_.push_back(now);
    historical_times_.push_back(now);
    identical_historical_[request_key] = now;
    contract_historical_[contract_key].push_back(now);
    return {};
}

std::expected<void, std::string> PacingTracker::acquire_mkt_data_line(int req_id, TimePoint now) {
    std::lock_guard lock(mutex_);
    prune_locked(now);

    if (mkt_data_lines_.contains(req_id)) return {};
    if (mkt_data_lines_.size() >= limits_.max_mkt_data_lines) {
        return std::unexpected(
            "IBKR market data line cap reached (" +
            std::to_string(limits_.max_mkt_data_lines) + " active streams)");
    }
    if (message_times_.size() >= limits_.max_messages_per_1s) {
        return std::unexpected(
            "IBKR outbound message rate limit reached (" +
            std::to_string(limits_.max_messages_per_1s) + "/s)");
    }
    message_times_.push_back(now);
    mkt_data_lines_.insert(req_id);
    return {};
}

void PacingTracker::release_mkt_data_line(int req_id) {
    std::lock_guard lock(mutex_);
    mkt_data_lines_.erase(req_id);
}

std::expected<void, std::string> PacingTracker::acquire_tick_by_tick_line(int req_id, TimePoint now) {
    std::lock_guard lock(mutex_);
    prune_locked(now);

    if (tick_by_tick_lines_.contains(req_id)) return {};
    if (tick_by_tick_lines_.size() >= limits_.max_tick_by_tick_lines) {
        return std::unexpected(
            "IBKR tick-by-tick stream cap reached (" +
            std::to_string(limits_.max_tick_by_tick_lines) + " active streams)");
    }
    if (message_times_.size() >= limits_.max_messages_per_1s) {
        return std::unexpected(
            "IBKR outbound message rate limit reached (" +
            std::to_string(limits_.max_messages_per_1s) + "/s)");
    }
    message_times_.push_back(now);
    tick_by_tick_lines_.insert(req_id);
    return {};
}

void PacingTracker::release_tick_by_tick_line(int req_id) {
    std::lock_guard lock(mutex_);
    tick_by_tick_lines_.erase(req_id);
}

void PacingTracker::register_bar_stream(int req_id) {
    std::lock_guard lock(mutex_);
    bar_streams_.insert(req_id);
}

void PacingTracker::unregister_bar_stream(int req_id) {
    std::lock_guard lock(mutex_);
    bar_streams_.erase(req_id);
}

void PacingTracker::record_pacing_violation(TimePoint now) {
    std::lock_guard lock(mutex_);
    ++violations_;
    if (last_violation_at_ != TimePoint{} && now - last_violation_at_ <= 10min) {
        violation_streak_ = std::min(violation_streak_ + 1, 4u);
    } else {
        violation_streak_ = 0;
    }
    last_violation_at_ = now;
    const auto backoff_mult = std::chrono::seconds::rep{1} << violation_streak_;
    const auto cooldown = std::min<std::chrono::seconds>(
        limits_.base_violation_cooldown * backoff_mult,
        limits_.max_violation_cooldown);
    cooldown_until_ = now + cooldown;
}

void PacingTracker::reset_active_streams() {
    std::lock_guard lock(mutex_);
    mkt_data_lines_.clear();
    tick_by_tick_lines_.clear();
    bar_streams_.clear();
}

PacingStats PacingTracker::stats(TimePoint now) const {
    std::lock_guard lock(mutex_);
    prune_locked(now);

    int64_t cooldown_ms = 0;
    if (now < cooldown_until_) {
        cooldown_ms = std::chrono::duration_cast<std::chrono::milliseconds>(cooldown_until_ - now).count();
    }

    return PacingStats{
        .messages_last_1s = message_times_.size(),
        .max_messages_per_1s = limits_.max_messages_per_1s,
        .historical_last_10m = historical_times_.size(),
        .max_historical_per_10m = limits_.max_historical_per_10m,
        .active_mkt_data_lines = mkt_data_lines_.size(),
        .max_mkt_data_lines = limits_.max_mkt_data_lines,
        .active_tick_by_tick_lines = tick_by_tick_lines_.size(),
        .max_tick_by_tick_lines = limits_.max_tick_by_tick_lines,
        .active_bar_streams = bar_streams_.size(),
        .violations = violations_,
        .cooldown_remaining_ms = cooldown_ms,
    };
}
