#pragma once

#include "strategy/types.hpp"

#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace strategy {

class EventStream {
public:
    EventStream() = default;
    virtual ~EventStream() = default;

    EventStream(const EventStream&) = delete;
    EventStream& operator=(const EventStream&) = delete;

    // Waits up to `timeout` for the next push event.
    // Returns std::nullopt on timeout, or an error if the stream closed or failed.
    [[nodiscard]] virtual Result<std::optional<BrokerEvent>> next_event(
        std::chrono::milliseconds timeout) = 0;

    virtual void close() = 0;
};

class BrokerClient {
public:
    BrokerClient() = default;
    virtual ~BrokerClient() = default;

    BrokerClient(const BrokerClient&) = delete;
    BrokerClient& operator=(const BrokerClient&) = delete;

    [[nodiscard]] virtual Result<HealthSnapshot> health() = 0;
    [[nodiscard]] virtual Result<std::vector<Position>> positions(bool refresh = false) = 0;
    [[nodiscard]] virtual Result<RiskSnapshot> risk() = 0;
    [[nodiscard]] virtual Result<std::string> server_time() = 0;
    [[nodiscard]] virtual Result<std::map<std::string, AccountSummary>> accounts(bool refresh = false) = 0;
    [[nodiscard]] virtual Result<PnLSnapshot> pnl(std::string_view account = "", bool refresh = false) = 0;
    [[nodiscard]] virtual Result<std::vector<ResolvedContract>> resolve_contract(const ContractSpec& contract) = 0;

    [[nodiscard]] virtual Result<QuoteSnapshot> quote_snapshot(
        const ContractSpec& contract,
        bool regulatory_snapshot = false) = 0;
    [[nodiscard]] virtual Result<QuoteStreamHandle> subscribe_quote(const QuoteSubscription& sub) = 0;
    [[nodiscard]] virtual Result<void> unsubscribe_quote(int req_id) = 0;

    [[nodiscard]] virtual Result<BarsResponse> fetch_bars(const BarsRequest& req) = 0;
    [[nodiscard]] virtual Result<void> unsubscribe_bars(int req_id) = 0;

    [[nodiscard]] virtual Result<PlaceOrderResult> place_order(const OrderRequest& req) = 0;
    [[nodiscard]] virtual Result<CancelOrderResult> cancel_order(long order_id) = 0;
    [[nodiscard]] virtual Result<void> global_cancel() = 0;

    [[nodiscard]] virtual Result<std::vector<OrderRecord>> open_orders(
        bool refresh = true,
        bool all = false) = 0;
    [[nodiscard]] virtual Result<std::vector<ExecutionRecord>> executions(
        const ExecutionsFilter& filter = {},
        bool refresh = true) = 0;

    [[nodiscard]] virtual Result<std::unique_ptr<EventStream>> subscribe_events(
        const std::vector<std::string>& topics = {},
        const std::vector<std::string>& symbols = {}) = 0;
};

struct IpcClientConfig {
    std::filesystem::path socket_path = "/tmp/ibkrd.sock";
    std::chrono::milliseconds rpc_timeout{20000};
    std::size_t max_line_bytes = 1024 * 1024;

    [[nodiscard]] static Result<IpcClientConfig> from_env();
};

class IpcBrokerClient final : public BrokerClient {
public:
    using SocketConnector = std::function<Result<int>()>;

    explicit IpcBrokerClient(IpcClientConfig config, SocketConnector connector = {});
    ~IpcBrokerClient() override;

    [[nodiscard]] const IpcClientConfig& config() const noexcept { return config_; }

    [[nodiscard]] Result<HealthSnapshot> health() override;
    [[nodiscard]] Result<std::vector<Position>> positions(bool refresh = false) override;
    [[nodiscard]] Result<RiskSnapshot> risk() override;
    [[nodiscard]] Result<std::string> server_time() override;
    [[nodiscard]] Result<std::map<std::string, AccountSummary>> accounts(bool refresh = false) override;
    [[nodiscard]] Result<PnLSnapshot> pnl(std::string_view account = "", bool refresh = false) override;
    [[nodiscard]] Result<std::vector<ResolvedContract>> resolve_contract(const ContractSpec& contract) override;

    [[nodiscard]] Result<QuoteSnapshot> quote_snapshot(
        const ContractSpec& contract,
        bool regulatory_snapshot = false) override;
    [[nodiscard]] Result<QuoteStreamHandle> subscribe_quote(const QuoteSubscription& sub) override;
    [[nodiscard]] Result<void> unsubscribe_quote(int req_id) override;

    [[nodiscard]] Result<BarsResponse> fetch_bars(const BarsRequest& req) override;
    [[nodiscard]] Result<void> unsubscribe_bars(int req_id) override;

    [[nodiscard]] Result<PlaceOrderResult> place_order(const OrderRequest& req) override;
    [[nodiscard]] Result<CancelOrderResult> cancel_order(long order_id) override;
    [[nodiscard]] Result<void> global_cancel() override;

    [[nodiscard]] Result<std::vector<OrderRecord>> open_orders(
        bool refresh = true,
        bool all = false) override;
    [[nodiscard]] Result<std::vector<ExecutionRecord>> executions(
        const ExecutionsFilter& filter = {},
        bool refresh = true) override;

    [[nodiscard]] Result<std::unique_ptr<EventStream>> subscribe_events(
        const std::vector<std::string>& topics = {},
        const std::vector<std::string>& symbols = {}) override;

private:
    [[nodiscard]] Result<nlohmann::json> rpc_call(const nlohmann::json& request);
    [[nodiscard]] Result<void> ensure_rpc_connected_locked();
    void close_rpc_locked() noexcept;

    IpcClientConfig config_;
    SocketConnector connector_{};
    std::mutex rpc_mutex_;
    int rpc_fd_ = -1;
    std::string rpc_read_buffer_{};
};

} // namespace strategy
