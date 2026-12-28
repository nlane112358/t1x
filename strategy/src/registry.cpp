#include "strategy/registry.hpp"
#include "strategy/strategies/adaptive_trend.hpp"
#include "strategy/strategies/bayesian_momentum.hpp"
#include "strategy/strategies/kalman_indicator.hpp"
#include "strategy/strategies/sma_crossover.hpp"
#include "strategy/strategies/vol_managed_reversion.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <utility>

namespace strategy {

namespace {

std::string normalize_registry_name(std::string_view name) {
    const auto first = name.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) return {};
    const auto last = name.find_last_not_of(" \t\r\n");
    return to_lower_ascii(name.substr(first, last - first + 1));
}

class MonitorStrategy final : public Strategy {
public:
    explicit MonitorStrategy(std::string instance_id, std::vector<ContractSpec> watch_contracts)
        : id_(std::move(instance_id)),
          contracts_(std::move(watch_contracts)) {}

    [[nodiscard]] static Result<std::unique_ptr<Strategy>> from_json_config(const nlohmann::json& cfg) {
        if (!cfg.is_object()) {
            return std::unexpected("monitor strategy config must be a JSON object");
        }
        std::string instance_id = cfg.value("id", std::string("monitor"));
        if (instance_id.empty()) {
            return std::unexpected("monitor strategy id must not be empty");
        }
        std::vector<ContractSpec> contracts;
        if (cfg.contains("symbols") && cfg.at("symbols").is_array()) {
            for (const auto& item : cfg.at("symbols")) {
                contracts.push_back(ContractSpec::stock(item.get<std::string>()));
            }
        }
        return std::make_unique<MonitorStrategy>(std::move(instance_id), std::move(contracts));
    }

    [[nodiscard]] std::string_view id() const noexcept override { return id_; }
    [[nodiscard]] bool receive_unowned_orders() const noexcept override { return true; }

    [[nodiscard]] SubscriptionPlan subscriptions() const override {
        SubscriptionPlan plan;
        plan.contracts = contracts_;
        for (const auto& c : contracts_) {
            plan.quotes.push_back(QuoteSubscription{.contract = c});
        }
        return plan;
    }

    void on_start(StrategyContext& ctx) override {
        spdlog::info(
            "[{}] monitor started connected={} trading_ready={} positions={}",
            id_,
            ctx.is_connected(),
            ctx.is_trading_ready(),
            ctx.positions().size());
    }

    void on_order_status(StrategyContext&, const OrderRecord& order) override {
        spdlog::info(
            "[{}] order_status id={} ref={} symbol={} action={} status={} filled={}/{}",
            id_,
            order.order_id,
            order.client_order_id,
            order.contract.symbol,
            order.action,
            order.status,
            order.filled,
            order.total_quantity);
    }

    void on_execution(StrategyContext&, const ExecutionRecord& execution) override {
        spdlog::info(
            "[{}] execution exec_id={} symbol={} side={} shares={} price={}",
            id_,
            execution.exec_id,
            execution.contract.symbol,
            execution.side,
            execution.shares,
            execution.price);
    }

    void on_risk(StrategyContext&, const RiskEvent& event) override {
        spdlog::warn("[{}] risk event type={} reason={}", id_, event.raw_type, event.reason);
    }

private:
    std::string id_;
    std::vector<ContractSpec> contracts_;
};

} // namespace

StrategyRegistry& StrategyRegistry::global() {
    static StrategyRegistry instance;
    static const bool initialized = [] {
        register_builtin_strategies(instance);
        return true;
    }();
    (void)initialized;
    return instance;
}

Result<void> StrategyRegistry::register_factory(std::string name, StrategyFactory factory) {
    const std::string key = normalize_registry_name(name);
    if (key.empty()) {
        return std::unexpected("strategy registration name must not be empty");
    }
    if (!factory) {
        return std::unexpected("strategy factory for '" + key + "' must not be null");
    }

    std::lock_guard lock(mutex_);
    if (factories_.contains(key)) {
        return std::unexpected("duplicate strategy registration: '" + key + "'");
    }
    factories_.emplace(key, std::move(factory));
    return {};
}

bool StrategyRegistry::contains(std::string_view name) const {
    const std::string key = normalize_registry_name(name);
    std::lock_guard lock(mutex_);
    return factories_.contains(key);
}

std::vector<std::string> StrategyRegistry::registered_names() const {
    std::vector<std::string> names;
    {
        std::lock_guard lock(mutex_);
        names.reserve(factories_.size());
        for (const auto& [name, _] : factories_) {
            names.push_back(name);
        }
    }
    std::sort(names.begin(), names.end());
    return names;
}

Result<std::unique_ptr<Strategy>> StrategyRegistry::create(
    std::string_view name,
    const nlohmann::json& config) const {
    const std::string key = normalize_registry_name(name);
    StrategyFactory factory;
    {
        std::lock_guard lock(mutex_);
        const auto it = factories_.find(key);
        if (it == factories_.end()) {
            return std::unexpected("unknown strategy '" + std::string(name) + "'");
        }
        factory = it->second;
    }

    auto instance = factory(config);
    if (!instance) return std::unexpected(instance.error());
    if (!*instance) {
        return std::unexpected("strategy factory for '" + key + "' returned null instance");
    }
    return instance;
}

void register_builtin_strategies(StrategyRegistry& registry) {
    (void)registry.register_type<SmaCrossoverStrategy>("sma_crossover");
    (void)registry.register_type<AdaptiveTrendStrategy>("adaptive_trend");
    (void)registry.register_type<BayesianMomentumStrategy>("bayesian_momentum");
    (void)registry.register_type<VolatilityManagedReversionStrategy>("vol_managed_reversion");
    (void)registry.register_type<KalmanIndicatorStrategy>("kalman_indicator");
    (void)registry.register_type<KalmanIndicatorStrategy>("kalman");
    (void)registry.register_type<MonitorStrategy>("monitor");
}

} // namespace strategy
