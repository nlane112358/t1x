#pragma once

#include "config.hpp"
#include "types.hpp"

#include <expected>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

class RiskEngine {
public:
    explicit RiskEngine(const Config& config);

    [[nodiscard]] std::expected<void, std::string> check_trading_enabled() const;

    // Validates all pre-trade risk controls and atomically reserves client_order_id
    // (plus bracket child suffixes ":tp" / ":sl") if accepted.
    std::expected<void, std::string> check_and_reserve(
        const OrderRequest& req,
        std::optional<double> market_ref_price,
        const std::vector<Position>& positions,
        const std::map<long, OrderRecord>& open_orders);

    // Releases a reservation only if transport failed before calling placeOrder.
    void release_reservation(const OrderRequest& req);

    // Hydrates seen client_order_ids from TWS openOrder / execDetails orderRef callbacks.
    void record_seen_client_order_id(const std::string& client_order_id);

    // Evaluates daily drawdown kill-switch. Returns true only on transition to tripped.
    bool evaluate_pnl(double daily_pnl, std::optional<double> net_liquidation);

    void update_net_liquidation(double net_liquidation);

    [[nodiscard]] bool is_kill_switch_tripped() const;
    [[nodiscard]] RiskStatus status() const;

private:
    bool allow_trading_ = false;
    bool read_only_api_ = true;
    RiskConfig config_;

    mutable std::mutex mutex_;
    std::unordered_set<std::string> seen_client_order_ids_;
    bool kill_switch_tripped_ = false;
    std::string kill_switch_reason_;
    std::optional<double> last_daily_pnl_;
    std::optional<double> last_net_liquidation_;
};
