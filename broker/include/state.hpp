#pragma once

#include "types.hpp"

#include <boost/asio.hpp>
#include <nlohmann/json.hpp>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <expected>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace asio = boost::asio;

using PositionKey = std::pair<std::string, std::int64_t>;

struct DaemonSnapshot {
    bool connected = false;
    std::optional<int> server_version;
    std::optional<long> next_order_id;
    std::string default_account;
    std::map<PositionKey, Position> positions;
    std::map<std::string, AccountSummary> accounts;
    std::map<std::string, AccountPnL> account_pnl;
    std::map<std::int64_t, PositionPnL> position_pnl;
    std::map<int, QuoteSnapshot> quotes;
    std::map<long, OrderRecord> open_orders;
    std::map<std::string, ExecutionRecord> executions;
    RiskStatus risk;
    PacingStats pacing;
    std::optional<std::string> last_error;

    [[nodiscard]] std::vector<Position> position_list() const {
        std::vector<Position> out;
        out.reserve(positions.size());
        for (const auto& [_, pos] : positions) {
            out.push_back(pos);
        }
        return out;
    }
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

    void upsert_position(Position pos) {
        std::unique_lock lock(mutex_);
        const PositionKey key{pos.account, pos.con_id};
        if (pos.position == 0.0) {
            state_.positions.erase(key);
        } else {
            state_.positions[key] = std::move(pos);
        }
    }

    void replace_positions(const std::vector<Position>& positions) {
        std::unique_lock lock(mutex_);
        state_.positions.clear();
        for (const auto& pos : positions) {
            if (pos.position == 0.0) continue;
            state_.positions[{pos.account, pos.con_id}] = pos;
        }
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
            self->timer_.cancel();
        });
    }

    asio::awaitable<Result> wait() {
        {
            std::lock_guard lock(mutex_);
            if (result_) co_return std::move(*result_);
        }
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

struct RefreshAccountCmd {
    bool force_wait = false;
    ReplySender<std::map<std::string, AccountSummary>> reply;
};

struct RefreshPnLCmd {
    std::string account;
    bool force_wait = false;
    ReplySender<nlohmann::json> reply;
};

struct ContractDetailsCmd {
    ContractSpec contract;
    ReplySender<std::vector<ResolvedContract>> reply;
};

struct QuoteCmd {
    QuoteRequest request;
    ReplySender<nlohmann::json> reply;
};

struct BarsCmd {
    BarsRequest request;
    ReplySender<BarsResponse> reply;
};

struct PlaceOrderCmd {
    OrderRequest request;
    ReplySender<PlaceOrderResult> reply;
};

struct CancelOrderCmd {
    long order_id = 0;
    ReplySender<CancelOrderResult> reply;
};

struct GlobalCancelCmd {
    ReplySender<nlohmann::json> reply;
};

struct OpenOrdersCmd {
    bool all = false;
    ReplySender<std::vector<OrderRecord>> reply;
};

struct ExecutionsCmd {
    ExecutionsFilter filter;
    ReplySender<std::vector<ExecutionRecord>> reply;
};

using Command = std::variant<
    RefreshPositionsCmd,
    ServerTimeCmd,
    RefreshAccountCmd,
    RefreshPnLCmd,
    ContractDetailsCmd,
    QuoteCmd,
    BarsCmd,
    PlaceOrderCmd,
    CancelOrderCmd,
    GlobalCancelCmd,
    OpenOrdersCmd,
    ExecutionsCmd>;

class CommandQueue {
public:
    explicit CommandQueue(std::size_t capacity = 128) : capacity_(capacity) {}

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
