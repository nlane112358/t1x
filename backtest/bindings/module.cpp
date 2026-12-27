#include "strategy/backtest.hpp"
#include "strategy/indicator.hpp"
#include "strategy/kalman.hpp"
#include "strategy/registry.hpp"
#include "strategy/strategies/kalman_indicator.hpp"
#include "strategy/strategies/sma_crossover.hpp"
#include "strategy/strategy.hpp"
#include "strategy/types.hpp"

#include <nlohmann/json.hpp>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace py = pybind11;
using namespace strategy;

namespace {

template <typename T>
T unwrap_or_throw(Result<T> res) {
    if (!res.has_value()) {
        throw py::value_error(res.error());
    }
    return std::move(*res);
}

void unwrap_void_or_throw(Result<void> res) {
    if (!res.has_value()) {
        throw py::value_error(res.error());
    }
}

nlohmann::json py_to_json(py::handle obj) {
    if (obj.is_none()) {
        return nlohmann::json::object();
    }
    const py::module_ json_mod = py::module_::import("json");
    const std::string dumped = py::cast<std::string>(json_mod.attr("dumps")(obj));
    return nlohmann::json::parse(dumped);
}

class PyIndicator : public Indicator {
public:
    using Indicator::Indicator;

    std::string_view name() const noexcept override {
        try {
            py::gil_scoped_acquire gil;
            py::function override = py::get_override(this, "name");
            if (override) {
                cached_name_ = py::cast<std::string>(override());
                return cached_name_;
            }
        } catch (...) {
        }
        return "py_indicator";
    }

    void reset() override {
        PYBIND11_OVERRIDE_PURE(void, Indicator, reset);
    }

    std::optional<double> update(const BarData& bar) override {
        PYBIND11_OVERRIDE_PURE(std::optional<double>, Indicator, update, bar);
    }

    std::optional<double> value() const noexcept override {
        try {
            py::gil_scoped_acquire gil;
            py::function override = py::get_override(this, "value");
            if (override) {
                return py::cast<std::optional<double>>(override());
            }
        } catch (...) {
        }
        return std::nullopt;
    }

private:
    mutable std::string cached_name_{"py_indicator"};
};

class PyStrategy : public Strategy {
public:
    using Strategy::Strategy;

    std::string_view id() const noexcept override {
        try {
            py::gil_scoped_acquire gil;
            py::function override = py::get_override(this, "id");
            if (override) {
                cached_id_ = py::cast<std::string>(override());
                return cached_id_;
            }
        } catch (...) {
        }
        return "py-strategy";
    }

    SubscriptionPlan subscriptions() const override {
        PYBIND11_OVERRIDE(SubscriptionPlan, Strategy, subscriptions);
    }

    bool receive_unowned_orders() const noexcept override {
        try {
            py::gil_scoped_acquire gil;
            py::function override = py::get_override(this, "receive_unowned_orders");
            if (override) {
                return py::cast<bool>(override());
            }
        } catch (...) {
        }
        return false;
    }

    void on_start(StrategyContext& ctx) override {
        py::gil_scoped_acquire gil;
        py::function override = py::get_override(this, "on_start");
        if (override) override(py::cast(&ctx, py::return_value_policy::reference));
    }

    void on_stop(StrategyContext& ctx) override {
        py::gil_scoped_acquire gil;
        py::function override = py::get_override(this, "on_stop");
        if (override) override(py::cast(&ctx, py::return_value_policy::reference));
    }

    void on_warmup_bars(
        StrategyContext& ctx,
        const ContractSpec& contract,
        std::span<const BarData> bars) override {
        py::gil_scoped_acquire gil;
        py::function override = py::get_override(this, "on_warmup_bars");
        if (override) {
            std::vector<BarData> copy(bars.begin(), bars.end());
            override(py::cast(&ctx, py::return_value_policy::reference), contract, std::move(copy));
        }
    }

    void on_bar(StrategyContext& ctx, const BarEvent& event) override {
        py::gil_scoped_acquire gil;
        py::function override = py::get_override(this, "on_bar");
        if (override) override(py::cast(&ctx, py::return_value_policy::reference), event);
    }

    void on_bar_update(StrategyContext& ctx, const BarEvent& event) override {
        py::gil_scoped_acquire gil;
        py::function override = py::get_override(this, "on_bar_update");
        if (override) override(py::cast(&ctx, py::return_value_policy::reference), event);
    }

    void on_tick(StrategyContext& ctx, const TickEvent& event) override {
        py::gil_scoped_acquire gil;
        py::function override = py::get_override(this, "on_tick");
        if (override) override(py::cast(&ctx, py::return_value_policy::reference), event);
    }

    void on_order_status(StrategyContext& ctx, const OrderRecord& order) override {
        py::gil_scoped_acquire gil;
        py::function override = py::get_override(this, "on_order_status");
        if (override) override(py::cast(&ctx, py::return_value_policy::reference), order);
    }

    void on_execution(StrategyContext& ctx, const ExecutionRecord& execution) override {
        py::gil_scoped_acquire gil;
        py::function override = py::get_override(this, "on_execution");
        if (override) override(py::cast(&ctx, py::return_value_policy::reference), execution);
    }

    void on_position(StrategyContext& ctx, std::span<const Position> positions) override {
        py::gil_scoped_acquire gil;
        py::function override = py::get_override(this, "on_position");
        if (override) {
            std::vector<Position> copy(positions.begin(), positions.end());
            override(py::cast(&ctx, py::return_value_policy::reference), std::move(copy));
        }
    }

private:
    mutable std::string cached_id_{"py-strategy"};
};

// Adapter so a Python-owned Indicator instance can be injected into KalmanIndicatorStrategy
// without transferring unique_ptr ownership away from Python's GC.
class SharedPyIndicatorAdapter final : public Indicator {
public:
    explicit SharedPyIndicatorAdapter(py::object py_ind) : py_ind_(std::move(py_ind)) {}

    std::string_view name() const noexcept override {
        py::gil_scoped_acquire gil;
        name_ = py::cast<const Indicator*>(py_ind_)->name();
        return name_;
    }

    void reset() override {
        py::gil_scoped_acquire gil;
        py::cast<Indicator*>(py_ind_)->reset();
    }

    std::optional<double> update(const BarData& bar) override {
        py::gil_scoped_acquire gil;
        return py::cast<Indicator*>(py_ind_)->update(bar);
    }

    std::optional<double> value() const noexcept override {
        py::gil_scoped_acquire gil;
        return py::cast<const Indicator*>(py_ind_)->value();
    }

private:
    py::object py_ind_;
    mutable std::string name_{};
};

} // namespace

PYBIND11_MODULE(_core, m) {
    m.doc() = "C++23 polymorphic strategy and backtest bindings for t1x";

    py::enum_<Side>(m, "Side")
        .value("Buy", Side::Buy)
        .value("Sell", Side::Sell);

    py::enum_<OrderType>(m, "OrderType")
        .value("Market", OrderType::Market)
        .value("Limit", OrderType::Limit)
        .value("Stop", OrderType::Stop)
        .value("StopLimit", OrderType::StopLimit);

    py::enum_<TimeInForce>(m, "TimeInForce")
        .value("Day", TimeInForce::Day)
        .value("Gtc", TimeInForce::Gtc)
        .value("Ioc", TimeInForce::Ioc)
        .value("Fok", TimeInForce::Fok);

    py::class_<ContractSpec>(m, "ContractSpec")
        .def(py::init<>())
        .def_static(
            "stock",
            &ContractSpec::stock,
            py::arg("symbol"),
            py::arg("exchange") = "SMART",
            py::arg("currency") = "USD")
        .def_static(
            "future",
            &ContractSpec::future,
            py::arg("symbol"),
            py::arg("contract_month"),
            py::arg("exchange"),
            py::arg("currency") = "USD",
            py::arg("multiplier") = "")
        .def_readwrite("con_id", &ContractSpec::con_id)
        .def_readwrite("symbol", &ContractSpec::symbol)
        .def_readwrite("sec_type", &ContractSpec::sec_type)
        .def_readwrite("exchange", &ContractSpec::exchange)
        .def_readwrite("currency", &ContractSpec::currency)
        .def_readwrite("multiplier", &ContractSpec::multiplier)
        .def("normalized_symbol", &ContractSpec::normalized_symbol)
        .def("__repr__", [](const ContractSpec& c) {
            return "<ContractSpec " + c.normalized_symbol() + " (" + c.sec_type + ")>";
        });

    py::class_<BarData>(m, "BarData")
        .def(
            py::init([](std::string time,
                        double open,
                        double high,
                        double low,
                        double close,
                        double volume,
                        int count,
                        double wap) {
                return BarData{
                    .time = std::move(time),
                    .open = open,
                    .high = high,
                    .low = low,
                    .close = close,
                    .volume = volume,
                    .count = count,
                    .wap = wap > 0.0 ? wap : ((high + low + close) / 3.0),
                };
            }),
            py::arg("time"),
            py::arg("open"),
            py::arg("high"),
            py::arg("low"),
            py::arg("close"),
            py::arg("volume") = 0.0,
            py::arg("count") = 0,
            py::arg("wap") = 0.0)
        .def_readwrite("time", &BarData::time)
        .def_readwrite("open", &BarData::open)
        .def_readwrite("high", &BarData::high)
        .def_readwrite("low", &BarData::low)
        .def_readwrite("close", &BarData::close)
        .def_readwrite("volume", &BarData::volume)
        .def_readwrite("count", &BarData::count)
        .def_readwrite("wap", &BarData::wap)
        .def("__repr__", [](const BarData& b) {
            return "<BarData " + b.time + " close=" + std::to_string(b.close) + ">";
        });

    py::class_<BarEvent>(m, "BarEvent")
        .def_readonly("req_id", &BarEvent::req_id)
        .def_readonly("contract", &BarEvent::contract)
        .def_readonly("symbol", &BarEvent::symbol)
        .def_readonly("bar", &BarEvent::bar)
        .def_readonly("closed", &BarEvent::closed);

    py::class_<TickEvent>(m, "TickEvent")
        .def_readonly("req_id", &TickEvent::req_id)
        .def_readonly("symbol", &TickEvent::symbol)
        .def_readonly("con_id", &TickEvent::con_id)
        .def_readonly("price", &TickEvent::price)
        .def_readonly("bid", &TickEvent::bid)
        .def_readonly("ask", &TickEvent::ask);

    py::class_<Position>(m, "Position")
        .def_readonly("account", &Position::account)
        .def_readonly("con_id", &Position::con_id)
        .def_readonly("symbol", &Position::symbol)
        .def_readonly("position", &Position::position)
        .def_readonly("avg_cost", &Position::avg_cost)
        .def_readonly("market_value", &Position::market_value)
        .def_readonly("unrealized_pnl", &Position::unrealized_pnl)
        .def_readonly("realized_pnl", &Position::realized_pnl);

    py::class_<AccountSummary>(m, "AccountSummary")
        .def_readonly("account", &AccountSummary::account)
        .def_readonly("base_currency", &AccountSummary::base_currency)
        .def_readonly("net_liquidation", &AccountSummary::net_liquidation)
        .def_readonly("buying_power", &AccountSummary::buying_power)
        .def_readonly("available_funds", &AccountSummary::available_funds)
        .def_readonly("total_cash_value", &AccountSummary::total_cash_value);

    py::class_<OrderRequest>(m, "OrderRequest")
        .def(py::init<>())
        .def_readwrite("client_order_id", &OrderRequest::client_order_id)
        .def_readwrite("contract", &OrderRequest::contract)
        .def_readwrite("action", &OrderRequest::action)
        .def_readwrite("quantity", &OrderRequest::quantity)
        .def_readwrite("order_type", &OrderRequest::order_type)
        .def_readwrite("limit_price", &OrderRequest::limit_price)
        .def_readwrite("stop_price", &OrderRequest::stop_price)
        .def_readwrite("tif", &OrderRequest::tif)
        .def_readwrite("take_profit_price", &OrderRequest::take_profit_price)
        .def_readwrite("stop_loss_price", &OrderRequest::stop_loss_price)
        .def_readwrite("child_tif", &OrderRequest::child_tif)
        .def("is_bracket", &OrderRequest::is_bracket);

    py::class_<OrderBuilder>(m, "OrderBuilder")
        .def(py::init<Side, ContractSpec, double>(), py::arg("side"), py::arg("contract"), py::arg("quantity"))
        .def_static("buy", &OrderBuilder::buy, py::arg("contract"), py::arg("quantity"))
        .def_static("sell", &OrderBuilder::sell, py::arg("contract"), py::arg("quantity"))
        .def("client_id", &OrderBuilder::client_id, py::return_value_policy::reference_internal)
        .def("market", &OrderBuilder::market, py::return_value_policy::reference_internal)
        .def("limit", &OrderBuilder::limit, py::return_value_policy::reference_internal)
        .def("stop", &OrderBuilder::stop, py::return_value_policy::reference_internal)
        .def("stop_limit", &OrderBuilder::stop_limit, py::return_value_policy::reference_internal)
        .def("tif", &OrderBuilder::tif, py::return_value_policy::reference_internal)
        .def("take_profit", &OrderBuilder::take_profit, py::return_value_policy::reference_internal)
        .def(
            "stop_loss",
            &OrderBuilder::stop_loss,
            py::arg("stop_price"),
            py::arg("limit_price") = std::nullopt,
            py::return_value_policy::reference_internal)
        .def(
            "bracket",
            &OrderBuilder::bracket,
            py::arg("take_profit_price"),
            py::arg("stop_loss_price"),
            py::arg("child_tif") = TimeInForce::Gtc,
            py::return_value_policy::reference_internal)
        .def("build", &OrderBuilder::build);

    py::class_<OrderRecord>(m, "OrderRecord")
        .def_readonly("order_id", &OrderRecord::order_id)
        .def_readonly("parent_id", &OrderRecord::parent_id)
        .def_readonly("client_order_id", &OrderRecord::client_order_id)
        .def_readonly("contract", &OrderRecord::contract)
        .def_readonly("action", &OrderRecord::action)
        .def_readonly("order_type", &OrderRecord::order_type)
        .def_readonly("total_quantity", &OrderRecord::total_quantity)
        .def_readonly("limit_price", &OrderRecord::limit_price)
        .def_readonly("stop_price", &OrderRecord::stop_price)
        .def_readonly("tif", &OrderRecord::tif)
        .def_readonly("status", &OrderRecord::status)
        .def_readonly("filled", &OrderRecord::filled)
        .def_readonly("remaining", &OrderRecord::remaining)
        .def_readonly("avg_fill_price", &OrderRecord::avg_fill_price)
        .def_readonly("is_bracket_exit_leg", &OrderRecord::is_bracket_exit_leg)
        .def("is_terminal", &OrderRecord::is_terminal)
        .def("is_working", &OrderRecord::is_working);

    py::class_<PlaceOrderResult>(m, "PlaceOrderResult")
        .def_readonly("order_id", &PlaceOrderResult::order_id)
        .def_readonly("take_profit_order_id", &PlaceOrderResult::take_profit_order_id)
        .def_readonly("stop_loss_order_id", &PlaceOrderResult::stop_loss_order_id)
        .def_readonly("client_order_id", &PlaceOrderResult::client_order_id)
        .def_readonly("status", &PlaceOrderResult::status)
        .def_readonly("orders", &PlaceOrderResult::orders);

    py::class_<ExecutionRecord>(m, "ExecutionRecord")
        .def_readonly("exec_id", &ExecutionRecord::exec_id)
        .def_readonly("order_id", &ExecutionRecord::order_id)
        .def_readonly("client_order_id", &ExecutionRecord::client_order_id)
        .def_readonly("contract", &ExecutionRecord::contract)
        .def_readonly("side", &ExecutionRecord::side)
        .def_readonly("shares", &ExecutionRecord::shares)
        .def_readonly("price", &ExecutionRecord::price)
        .def_readonly("time", &ExecutionRecord::time)
        .def_readonly("commission", &ExecutionRecord::commission)
        .def_readonly("realized_pnl", &ExecutionRecord::realized_pnl);

    py::class_<QuoteSubscription>(m, "QuoteSubscription")
        .def(py::init<>())
        .def_readwrite("contract", &QuoteSubscription::contract)
        .def_readwrite("tick_by_tick", &QuoteSubscription::tick_by_tick);

    py::class_<BarSubscription>(m, "BarSubscription")
        .def(
            py::init([](ContractSpec contract, std::string duration, std::string bar_size, bool use_rth) {
                BarSubscription sub{};
                sub.contract = std::move(contract);
                sub.duration = std::move(duration);
                sub.bar_size = std::move(bar_size);
                sub.use_rth = use_rth;
                return sub;
            }),
            py::arg("contract"),
            py::arg("duration") = "1 D",
            py::arg("bar_size") = "5 mins",
            py::arg("use_rth") = true)
        .def_readwrite("contract", &BarSubscription::contract)
        .def_readwrite("duration", &BarSubscription::duration)
        .def_readwrite("bar_size", &BarSubscription::bar_size)
        .def_readwrite("use_rth", &BarSubscription::use_rth)
        .def_readwrite("keep_up_to_date", &BarSubscription::keep_up_to_date)
        .def_readwrite("emit_on_bar_close", &BarSubscription::emit_on_bar_close)
        .def_readwrite("max_history", &BarSubscription::max_history);

    py::class_<SubscriptionPlan>(m, "SubscriptionPlan")
        .def(
            py::init([](std::vector<ContractSpec> contracts,
                        std::vector<QuoteSubscription> quotes,
                        std::vector<BarSubscription> bars) {
                return SubscriptionPlan{
                    .contracts = std::move(contracts),
                    .quotes = std::move(quotes),
                    .bars = std::move(bars),
                };
            }),
            py::arg("contracts") = std::vector<ContractSpec>{},
            py::arg("quotes") = std::vector<QuoteSubscription>{},
            py::arg("bars") = std::vector<BarSubscription>{})
        .def_readwrite("contracts", &SubscriptionPlan::contracts)
        .def_readwrite("quotes", &SubscriptionPlan::quotes)
        .def_readwrite("bars", &SubscriptionPlan::bars);

    // --- StrategyContext ---
    py::class_<StrategyContext>(m, "StrategyContext")
        .def("strategy_id", [](const StrategyContext& ctx) { return std::string(ctx.strategy_id()); })
        .def("now_ms", &StrategyContext::now_ms)
        .def("is_connected", &StrategyContext::is_connected)
        .def("is_trading_ready", &StrategyContext::is_trading_ready)
        .def("round_to_min_tick", &StrategyContext::round_to_min_tick)
        .def("closed_bars", [](const StrategyContext& ctx, const std::string& symbol) {
            const auto span = ctx.closed_bars(symbol);
            return std::vector<BarData>(span.begin(), span.end());
        })
        .def("positions", &StrategyContext::positions)
        .def("net_position", py::overload_cast<const ContractSpec&>(&StrategyContext::net_position, py::const_))
        .def("net_position_by_symbol", [](const StrategyContext& ctx, const std::string& sym) {
            return ctx.net_position(sym);
        })
        .def("account_summary", [](const StrategyContext& ctx, const std::string& acct) {
            return ctx.account_summary(acct);
        }, py::arg("account") = "")
        .def(
            "working_orders",
            &StrategyContext::working_orders,
            py::arg("only_this_strategy") = true,
            py::arg("include_exit_legs") = true)
        .def(
            "has_working_orders",
            &StrategyContext::has_working_orders,
            py::arg("contract"),
            py::arg("only_this_strategy") = true,
            py::arg("include_exit_legs") = true)
        .def("submit_order", [](StrategyContext& ctx, OrderRequest req) {
            return unwrap_or_throw(ctx.submit_order(std::move(req)));
        })
        .def("cancel_order", [](StrategyContext& ctx, long order_id) {
            return unwrap_or_throw(ctx.cancel_order(order_id));
        })
        .def("cancel_strategy_orders", [](StrategyContext& ctx) {
            return unwrap_or_throw(ctx.cancel_strategy_orders());
        })
        .def("request_stop", &StrategyContext::request_stop, py::arg("reason") = "");

    // --- Polymorphic Indicator Hierarchy ---
    py::class_<Indicator, PyIndicator>(m, "Indicator")
        .def(py::init<>())
        .def("name", [](const Indicator& ind) { return std::string(ind.name()); })
        .def("reset", &Indicator::reset)
        .def("update", &Indicator::update)
        .def("value", &Indicator::value);

    py::class_<EmaSpreadIndicator, Indicator>(m, "EmaSpreadIndicator")
        .def(
            py::init<std::size_t, std::size_t, double, std::string>(),
            py::arg("fast_period") = 8,
            py::arg("slow_period") = 21,
            py::arg("clip") = 3.0,
            py::arg("name") = "");

    py::class_<RocIndicator, Indicator>(m, "RocIndicator")
        .def(
            py::init<std::size_t, double, std::string>(),
            py::arg("period") = 10,
            py::arg("clip") = 3.0,
            py::arg("name") = "");

    py::class_<RsiIndicator, Indicator>(m, "RsiIndicator")
        .def(
            py::init<std::size_t, std::string>(),
            py::arg("period") = 14,
            py::arg("name") = "");

    py::class_<BollingerZScoreIndicator, Indicator>(m, "BollingerZScoreIndicator")
        .def(
            py::init<std::size_t, double, std::string>(),
            py::arg("period") = 20,
            py::arg("clip") = 3.0,
            py::arg("name") = "");

    py::class_<VwapDeviationIndicator, Indicator>(m, "VwapDeviationIndicator")
        .def(
            py::init<std::size_t, double, std::string>(),
            py::arg("period") = 20,
            py::arg("clip") = 3.0,
            py::arg("name") = "");

    // --- KalmanRegressor ---
    py::class_<KalmanConfig>(m, "KalmanConfig")
        .def(py::init<>())
        .def_readwrite("initial_variance", &KalmanConfig::initial_variance)
        .def_readwrite("process_noise", &KalmanConfig::process_noise)
        .def_readwrite("measurement_noise", &KalmanConfig::measurement_noise)
        .def_readwrite("min_measurement_noise", &KalmanConfig::min_measurement_noise)
        .def_readwrite("adaptive_measurement_noise", &KalmanConfig::adaptive_measurement_noise)
        .def_readwrite("measurement_ewma_alpha", &KalmanConfig::measurement_ewma_alpha)
        .def_readwrite("weight_decay", &KalmanConfig::weight_decay)
        .def_readwrite("non_negative_weights", &KalmanConfig::non_negative_weights)
        .def_readwrite("max_abs_weight", &KalmanConfig::max_abs_weight);

    py::class_<KalmanPrediction>(m, "KalmanPrediction")
        .def_readonly("mean", &KalmanPrediction::mean)
        .def_readonly("variance", &KalmanPrediction::variance)
        .def_readonly("std_dev", &KalmanPrediction::std_dev)
        .def_readonly("z_score", &KalmanPrediction::z_score);

    py::class_<KalmanRegressor>(m, "KalmanRegressor")
        .def(
            py::init<std::size_t, KalmanConfig, bool>(),
            py::arg("dimension"),
            py::arg("config") = KalmanConfig{},
            py::arg("has_intercept") = false)
        .def("reset", &KalmanRegressor::reset)
        .def("dimension", &KalmanRegressor::dimension)
        .def("update_count", &KalmanRegressor::update_count)
        .def("measurement_noise", &KalmanRegressor::measurement_noise)
        .def("weights", &KalmanRegressor::weights)
        .def("weight_stds", &KalmanRegressor::weight_stds)
        .def("covariance", &KalmanRegressor::covariance)
        .def("predict", [](const KalmanRegressor& kf, const std::vector<double>& features) {
            return unwrap_or_throw(kf.predict(features));
        })
        .def("update", [](KalmanRegressor& kf, const std::vector<double>& features, double target) {
            return unwrap_or_throw(kf.update(features, target));
        });

    // --- Polymorphic Strategy Hierarchy ---
    py::class_<Strategy, PyStrategy>(m, "Strategy")
        .def(py::init<>())
        .def("id", [](const Strategy& s) { return std::string(s.id()); })
        .def("subscriptions", &Strategy::subscriptions)
        .def("receive_unowned_orders", &Strategy::receive_unowned_orders);

    py::class_<SmaCrossoverStrategy, Strategy>(m, "SmaCrossoverStrategy")
        .def(
            py::init([](py::handle cfg_obj) {
                const auto cfg = unwrap_or_throw(
                    SmaCrossoverStrategy::parse_config(py_to_json(cfg_obj)));
                return std::make_unique<SmaCrossoverStrategy>(cfg);
            }),
            py::arg("config") = py::dict())
        .def("fast_sma", &SmaCrossoverStrategy::fast_sma)
        .def("slow_sma", &SmaCrossoverStrategy::slow_sma)
        .def("sample_count", &SmaCrossoverStrategy::sample_count);

    py::class_<KalmanStepSnapshot>(m, "KalmanStepSnapshot")
        .def_readonly("time", &KalmanStepSnapshot::time)
        .def_readonly("close", &KalmanStepSnapshot::close)
        .def_readonly("realized_return", &KalmanStepSnapshot::realized_return)
        .def_readonly("predicted_return", &KalmanStepSnapshot::predicted_return)
        .def_readonly("predicted_std", &KalmanStepSnapshot::predicted_std)
        .def_readonly("z_score", &KalmanStepSnapshot::z_score)
        .def_readonly("measurement_noise", &KalmanStepSnapshot::measurement_noise)
        .def_readonly("target_position", &KalmanStepSnapshot::target_position)
        .def_readonly("is_warmup", &KalmanStepSnapshot::is_warmup)
        .def_readonly("indicator_values", &KalmanStepSnapshot::indicator_values)
        .def_readonly("weights", &KalmanStepSnapshot::weights)
        .def_readonly("weight_stds", &KalmanStepSnapshot::weight_stds);

    py::class_<KalmanIndicatorStrategy, Strategy>(m, "KalmanIndicatorStrategy")
        .def(
            py::init([](py::handle cfg_obj, py::object py_indicators) {
                const nlohmann::json j = py_to_json(cfg_obj);
                const auto cfg = unwrap_or_throw(KalmanIndicatorStrategy::parse_config(j));

                std::vector<std::unique_ptr<Indicator>> indicators;
                if (!py_indicators.is_none()) {
                    for (py::handle item : py_indicators) {
                        indicators.push_back(
                            std::make_unique<SharedPyIndicatorAdapter>(py::reinterpret_borrow<py::object>(item)));
                    }
                } else if (j.contains("indicators")) {
                    for (const auto& spec : j.at("indicators")) {
                        indicators.push_back(unwrap_or_throw(create_indicator(spec)));
                    }
                } else {
                    indicators = create_default_indicators();
                }
                return std::make_unique<KalmanIndicatorStrategy>(cfg, std::move(indicators));
            }),
            py::arg("config") = py::dict(),
            py::arg("indicators") = py::none())
        .def("feature_names", &KalmanIndicatorStrategy::feature_names)
        .def("history", &KalmanIndicatorStrategy::history)
        .def("clear_history", &KalmanIndicatorStrategy::clear_history)
        .def("weights", [](const KalmanIndicatorStrategy& s) { return s.filter().weights(); })
        .def("weight_stds", [](const KalmanIndicatorStrategy& s) { return s.filter().weight_stds(); })
        .def("measurement_noise", [](const KalmanIndicatorStrategy& s) {
            return s.filter().measurement_noise();
        });

    m.def(
        "registered_strategies",
        [] { return StrategyRegistry::global().registered_names(); },
        "List built-in C++ strategy names registered in StrategyRegistry");

    m.def(
        "create_strategy",
        [](const std::string& name, py::handle cfg_obj) {
            return unwrap_or_throw(StrategyRegistry::global().create(name, py_to_json(cfg_obj)));
        },
        py::arg("name"),
        py::arg("config") = py::dict(),
        "Instantiate a registered C++ Strategy by name and JSON/dict configuration");

    // --- Backtest Engine ---
    py::class_<BacktestConfig>(m, "BacktestConfig")
        .def(py::init<>())
        .def_readwrite("initial_cash", &BacktestConfig::initial_cash)
        .def_readwrite("slippage_bps", &BacktestConfig::slippage_bps)
        .def_readwrite("commission_per_share", &BacktestConfig::commission_per_share)
        .def_readwrite("min_commission_per_order", &BacktestConfig::min_commission_per_order)
        .def_readwrite("max_commission_pct", &BacktestConfig::max_commission_pct)
        .def_readwrite("warmup_bars", &BacktestConfig::warmup_bars)
        .def_readwrite("bars_per_year", &BacktestConfig::bars_per_year)
        .def_readwrite("min_tick", &BacktestConfig::min_tick)
        .def_readwrite("con_id", &BacktestConfig::con_id)
        .def_readwrite("account", &BacktestConfig::account)
        .def_readwrite("flatten_on_finish", &BacktestConfig::flatten_on_finish);

    py::class_<EquityPoint>(m, "EquityPoint")
        .def_readonly("time", &EquityPoint::time)
        .def_readonly("close", &EquityPoint::close)
        .def_readonly("cash", &EquityPoint::cash)
        .def_readonly("position", &EquityPoint::position)
        .def_readonly("market_value", &EquityPoint::market_value)
        .def_readonly("equity", &EquityPoint::equity)
        .def_readonly("realized_pnl", &EquityPoint::realized_pnl)
        .def_readonly("unrealized_pnl", &EquityPoint::unrealized_pnl)
        .def_readonly("drawdown_pct", &EquityPoint::drawdown_pct);

    py::class_<BacktestMetrics>(m, "BacktestMetrics")
        .def_readonly("initial_equity", &BacktestMetrics::initial_equity)
        .def_readonly("final_equity", &BacktestMetrics::final_equity)
        .def_readonly("total_return_pct", &BacktestMetrics::total_return_pct)
        .def_readonly("buy_and_hold_return_pct", &BacktestMetrics::buy_and_hold_return_pct)
        .def_readonly("annualized_return_pct", &BacktestMetrics::annualized_return_pct)
        .def_readonly("annualized_volatility_pct", &BacktestMetrics::annualized_volatility_pct)
        .def_readonly("sharpe_ratio", &BacktestMetrics::sharpe_ratio)
        .def_readonly("sortino_ratio", &BacktestMetrics::sortino_ratio)
        .def_readonly("max_drawdown_pct", &BacktestMetrics::max_drawdown_pct)
        .def_readonly("calmar_ratio", &BacktestMetrics::calmar_ratio)
        .def_readonly("total_commissions", &BacktestMetrics::total_commissions)
        .def_readonly("turnover", &BacktestMetrics::turnover)
        .def_readonly("total_bars", &BacktestMetrics::total_bars)
        .def_readonly("warmup_bars", &BacktestMetrics::warmup_bars)
        .def_readonly("traded_bars", &BacktestMetrics::traded_bars)
        .def_readonly("total_fills", &BacktestMetrics::total_fills);

    py::class_<BacktestResult>(m, "BacktestResult")
        .def_readonly("metrics", &BacktestResult::metrics)
        .def_readonly("equity_curve", &BacktestResult::equity_curve)
        .def_readonly("executions", &BacktestResult::executions)
        .def_readonly("orders", &BacktestResult::orders);

    m.def(
        "run_backtest",
        [](Strategy& strategy,
           const ContractSpec& contract,
           const std::vector<BarData>& bars,
           const BacktestConfig& config) {
            return unwrap_or_throw(run_backtest(strategy, contract, bars, config));
        },
        py::arg("strategy"),
        py::arg("contract"),
        py::arg("bars"),
        py::arg("config") = BacktestConfig{},
        "Run a zero-lookahead historical backtest on a C++ or Python Strategy instance");

    (void)unwrap_void_or_throw;
}
