#pragma once

#include <boost/asio.hpp>
#include <nlohmann/json.hpp>

#include <chrono>
#include <condition_variable>
#include <deque>
#include <expected>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace asio = boost::asio;

struct Position {
    std::string account;
    std::string symbol;
    std::string sec_type;
    std::string currency;
    double position = 0.0;
    double avg_cost = 0.0;
};

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Position, account, symbol, sec_type, currency, position, avg_cost)

struct DaemonSnapshot {
    bool connected = false;
    std::optional<int> server_version;
    std::vector<Position> positions;
    std::optional<std::string> last_error;
};

class WatchState {
public:
    [[nodiscard]] DaemonSnapshot snapshot() const {
        std::shared_lock lock(mutex_);
        return state_;
    }

    template <typename Fn>
    void modify(Fn&& fn) {
        std::unique_lock lock(mutex_);
        std::forward<Fn>(fn)(state_);
    }

private:
    mutable std::shared_mutex mutex_;
    DaemonSnapshot state_;
};

template <typename T>
class OneShotSlot : public std::enable_shared_from_this<OneShotSlot<T>> {
public:
    using Result = std::expected<T, std::string>;

    OneShotSlot(asio::any_io_executor executor, std::chrono::steady_clock::duration timeout)
        : executor_(std::move(executor)), timer_(executor_, timeout) {}

    void resolve(Result value) {
        {
            std::lock_guard lock(mutex_);
            if (result_) return;
            result_.emplace(std::move(value));
        }

        asio::post(executor_, [self = this->shared_from_this()] {
            boost::system::error_code ignored;
            self->timer_.cancel(ignored);
        });
    }

    asio::awaitable<Result> wait() {
        boost::system::error_code ec;
        co_await timer_.async_wait(asio::redirect_error(asio::use_awaitable, ec));

        std::lock_guard lock(mutex_);
        if (result_) co_return std::move(*result_);
        co_return std::unexpected("broker request timed out");
    }

private:
    asio::any_io_executor executor_;
    asio::steady_timer timer_;
    std::mutex mutex_;
    std::optional<Result> result_;
};

template <typename T>
class ReplySender {
public:
    explicit ReplySender(std::shared_ptr<OneShotSlot<T>> slot) : slot_(std::move(slot)) {}

    ReplySender(ReplySender&& other) noexcept : slot_(std::move(other.slot_)) {}
    ReplySender& operator=(ReplySender&& other) noexcept {
        if (this != &other) {
            abandon();
            slot_ = std::move(other.slot_);
        }
        return *this;
    }

    ReplySender(const ReplySender&) = delete;
    ReplySender& operator=(const ReplySender&) = delete;

    ~ReplySender() { abandon(); }

    void send(std::expected<T, std::string> result) {
        if (!slot_) return;
        slot_->resolve(std::move(result));
        slot_.reset();
    }

private:
    void abandon() noexcept {
        if (!slot_) return;
        try {
            slot_->resolve(std::unexpected("broker unavailable"));
        } catch (...) {
        }
        slot_.reset();
    }

    std::shared_ptr<OneShotSlot<T>> slot_;
};

struct RefreshPositionsCmd {
    ReplySender<std::vector<Position>> reply;
};

struct ServerTimeCmd {
    ReplySender<std::string> reply;
};

using Command = std::variant<RefreshPositionsCmd, ServerTimeCmd>;

class CommandQueue {
public:
    explicit CommandQueue(std::size_t capacity = 64) : capacity_(capacity) {}

    bool try_push(Command command) {
        {
            std::lock_guard lock(mutex_);
            if (closed_ || queue_.size() >= capacity_) return false;
            queue_.push_back(std::move(command));
        }
        condition_.notify_one();
        return true;
    }

    void wake() { condition_.notify_all(); }

    void close() {
        {
            std::lock_guard lock(mutex_);
            if (closed_) return;
            closed_ = true;
            queue_.clear();
        }
        condition_.notify_all();
    }

    template <typename Predicate>
    std::optional<Command> pop_wait_until(
        std::chrono::steady_clock::time_point deadline,
        Predicate&& should_wake) {
        std::unique_lock lock(mutex_);
        condition_.wait_until(lock, deadline, [&] {
            return closed_ || !queue_.empty() || should_wake();
        });
        if (queue_.empty()) return std::nullopt;

        Command command = std::move(queue_.front());
        queue_.pop_front();
        return command;
    }

    [[nodiscard]] bool is_closed() const {
        std::lock_guard lock(mutex_);
        return closed_;
    }

private:
    const std::size_t capacity_;
    mutable std::mutex mutex_;
    std::condition_variable condition_;
    std::deque<Command> queue_;
    bool closed_ = false;
};
