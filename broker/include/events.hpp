#pragma once

#include <nlohmann/json.hpp>

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

class EventSubscriber {
public:
    EventSubscriber(
        std::unordered_set<std::string> topics,
        std::unordered_set<std::string> symbols,
        std::function<void()> on_notify,
        size_t max_queue_size = 1024);

    [[nodiscard]] bool matches(const std::string& topic, const std::string& symbol) const;

    // Enqueues an event line; returns true if the subscriber should be notified.
    bool push(std::string line);

    // Drains all queued NDJSON lines (without trailing '\n') and returns dropped count.
    std::pair<std::vector<std::string>, uint64_t> drain();

    void close();
    [[nodiscard]] bool is_closed() const;
    [[nodiscard]] std::function<void()> notifier() const;
    [[nodiscard]] std::vector<std::string> topics() const;

private:
    const std::unordered_set<std::string> topics_;
    const std::unordered_set<std::string> symbols_;
    const size_t max_queue_size_;

    mutable std::mutex mutex_;
    std::function<void()> on_notify_;
    std::deque<std::string> queue_;
    uint64_t dropped_ = 0;
    bool closed_ = false;
};

class EventBus {
public:
    explicit EventBus(size_t max_queue_per_subscriber = 1024);

    std::shared_ptr<EventSubscriber> subscribe(
        std::unordered_set<std::string> topics,
        std::unordered_set<std::string> symbols,
        std::function<void()> on_notify);

    void unsubscribe(const std::shared_ptr<EventSubscriber>& subscriber);

    void publish(
        const std::string& topic,
        const nlohmann::json& data,
        const std::string& symbol = "");

    void close_all();

    [[nodiscard]] size_t subscriber_count() const;

private:
    const size_t max_queue_per_subscriber_;
    mutable std::mutex mutex_;
    uint64_t next_seq_ = 1;
    std::vector<std::shared_ptr<EventSubscriber>> subscribers_;
};
