#include "events.hpp"
#include "types.hpp"

#include <algorithm>
#include <utility>

EventSubscriber::EventSubscriber(
    std::unordered_set<std::string> topics,
    std::unordered_set<std::string> symbols,
    std::function<void()> on_notify,
    size_t max_queue_size)
    : topics_(std::move(topics)),
      symbols_(std::move(symbols)),
      max_queue_size_(std::max<size_t>(1, max_queue_size)),
      on_notify_(std::move(on_notify)) {}

bool EventSubscriber::matches(const std::string& topic, const std::string& symbol) const {
    if (!topics_.empty() && !topics_.contains(topic)) return false;
    if (!symbols_.empty() && !symbol.empty() && !symbols_.contains(to_upper_ascii(symbol))) {
        return false;
    }
    if (!symbols_.empty() && symbol.empty() && (topic == "tick" || topic == "bar")) {
        return false;
    }
    return true;
}

bool EventSubscriber::push(std::string line) {
    std::lock_guard lock(mutex_);
    if (closed_) return false;
    const bool was_empty = queue_.empty();
    if (queue_.size() >= max_queue_size_) {
        queue_.pop_front();
        ++dropped_;
    }
    queue_.push_back(std::move(line));
    return was_empty;
}

std::pair<std::vector<std::string>, uint64_t> EventSubscriber::drain() {
    std::lock_guard lock(mutex_);
    std::vector<std::string> lines;
    lines.reserve(queue_.size());
    while (!queue_.empty()) {
        lines.push_back(std::move(queue_.front()));
        queue_.pop_front();
    }
    const uint64_t dropped = dropped_;
    dropped_ = 0;
    return {std::move(lines), dropped};
}

void EventSubscriber::close() {
    std::function<void()> notify;
    {
        std::lock_guard lock(mutex_);
        if (closed_) return;
        closed_ = true;
        queue_.clear();
        notify = std::move(on_notify_);
        on_notify_ = nullptr;
    }
    if (notify) notify();
}

bool EventSubscriber::is_closed() const {
    std::lock_guard lock(mutex_);
    return closed_;
}

std::function<void()> EventSubscriber::notifier() const {
    std::lock_guard lock(mutex_);
    return on_notify_;
}

std::vector<std::string> EventSubscriber::topics() const {
    std::vector<std::string> out(topics_.begin(), topics_.end());
    std::sort(out.begin(), out.end());
    return out;
}

EventBus::EventBus(size_t max_queue_per_subscriber)
    : max_queue_per_subscriber_(max_queue_per_subscriber) {}

std::shared_ptr<EventSubscriber> EventBus::subscribe(
    std::unordered_set<std::string> topics,
    std::unordered_set<std::string> symbols,
    std::function<void()> on_notify) {
    std::unordered_set<std::string> upper_symbols;
    upper_symbols.reserve(symbols.size());
    for (const auto& s : symbols) {
        if (!s.empty()) upper_symbols.insert(to_upper_ascii(s));
    }

    auto sub = std::make_shared<EventSubscriber>(
        std::move(topics),
        std::move(upper_symbols),
        std::move(on_notify),
        max_queue_per_subscriber_);
    {
        std::lock_guard lock(mutex_);
        subscribers_.push_back(sub);
    }
    return sub;
}

void EventBus::unsubscribe(const std::shared_ptr<EventSubscriber>& subscriber) {
    if (!subscriber) return;
    subscriber->close();
    std::lock_guard lock(mutex_);
    std::erase(subscribers_, subscriber);
}

void EventBus::publish(
    const std::string& topic,
    const nlohmann::json& data,
    const std::string& symbol) {
    std::vector<std::function<void()>> to_notify;
    std::string serialized;

    {
        std::lock_guard lock(mutex_);
        std::erase_if(subscribers_, [](const auto& sub) { return !sub || sub->is_closed(); });
        if (subscribers_.empty()) return;

        const uint64_t seq = next_seq_++;
        const int64_t ts = now_epoch_ms();
        serialized = nlohmann::json{
            {"event", topic},
            {"seq", seq},
            {"ts", ts},
            {"data", data},
        }.dump();

        for (const auto& sub : subscribers_) {
            if (!sub->matches(topic, symbol)) continue;
            if (sub->push(serialized)) {
                if (auto fn = sub->notifier()) to_notify.push_back(std::move(fn));
            }
        }
    }

    for (auto& fn : to_notify) {
        fn();
    }
}

void EventBus::close_all() {
    std::vector<std::shared_ptr<EventSubscriber>> subs;
    {
        std::lock_guard lock(mutex_);
        subs = std::move(subscribers_);
        subscribers_.clear();
    }
    for (auto& sub : subs) {
        if (sub) sub->close();
    }
}

size_t EventBus::subscriber_count() const {
    std::lock_guard lock(mutex_);
    return subscribers_.size();
}
