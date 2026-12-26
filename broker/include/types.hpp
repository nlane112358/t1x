#pragma once

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

inline int64_t now_epoch_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

inline std::string to_upper_ascii(std::string_view value) {
    std::string out(value);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char ch) {
        return static_cast<char>(std::toupper(ch));
    });
    return out;
}

inline std::string to_lower_ascii(std::string_view value) {
    std::string out(value);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return out;
}

namespace json_util {

template <typename T>
inline void write_opt(nlohmann::json& j, const char* key, const std::optional<T>& value) {
    if (value.has_value()) {
        j[key] = *value;
    } else {
        j[key] = nullptr;
    }
}

template <typename T>
inline void read_opt(const nlohmann::json& j, const char* key, std::optional<T>& value) {
    const auto it = j.find(key);
    if (it == j.end() || it->is_null()) {
        value.reset();
        return;
    }
    value = it->get<T>();
}

template <typename T>
inline void read_or(const nlohmann::json& j, const char* key, T& value, const T& fallback) {
    const auto it = j.find(key);
    if (it == j.end() || it->is_null()) {
        value = fallback;
        return;
    }
    value = it->get<T>();
}

} // namespace json_util

struct ContractSpec {
    std::int64_t con_id = 0;
    std::string symbol;
    std::string sec_type = "STK";
    std::string exchange = "SMART";
    std::string primary_exchange;
    std::string currency = "USD";
    std::string last_trade_date_or_contract_month;
    double strike = 0.0;
    std::string right;
    std::string multiplier;
    std::string local_symbol;
    std::string trading_class;

    [[nodiscard]] std::string normalized_symbol() const {
        return to_upper_ascii(symbol);
    }

    [[nodiscard]] std::string contract_key() const {
        if (con_id > 0) return "con:" + std::to_string(con_id);
        return normalized_symbol() + "|" + to_upper_ascii(sec_type) + "|" +
               to_upper_ascii(exchange) + "|" + to_upper_ascii(currency) + "|" +
               last_trade_date_or_contract_month + "|" + right + "|" +
               (strike > 0.0 ? std::to_string(strike) : "");
    }
};

inline void to_json(nlohmann::json& j, const ContractSpec& c) {
    j = nlohmann::json{
        {"con_id", c.con_id},
        {"symbol", c.symbol},
        {"sec_type", c.sec_type},
        {"exchange", c.exchange},
        {"primary_exchange", c.primary_exchange},
        {"currency", c.currency},
        {"last_trade_date_or_contract_month", c.last_trade_date_or_contract_month},
        {"strike", c.strike},
        {"right", c.right},
        {"multiplier", c.multiplier},
        {"local_symbol", c.local_symbol},
        {"trading_class", c.trading_class},
    };
}

inline void from_json(const nlohmann::json& j, ContractSpec& c) {
    json_util::read_or<std::int64_t>(j, "con_id", c.con_id, 0);
    json_util::read_or<std::string>(j, "symbol", c.symbol, "");
    json_util::read_or<std::string>(j, "sec_type", c.sec_type, "STK");
    json_util::read_or<std::string>(j, "exchange", c.exchange, "SMART");
    json_util::read_or<std::string>(j, "primary_exchange", c.primary_exchange, "");
    json_util::read_or<std::string>(j, "currency", c.currency, "USD");
    json_util::read_or<std::string>(j, "last_trade_date_or_contract_month", c.last_trade_date_or_contract_month, "");
    json_util::read_or<double>(j, "strike", c.strike, 0.0);
    json_util::read_or<std::string>(j, "right", c.right, "");
    json_util::read_or<std::string>(j, "multiplier", c.multiplier, "");
    json_util::read_or<std::string>(j, "local_symbol", c.local_symbol, "");
    json_util::read_or<std::string>(j, "trading_class", c.trading_class, "");
    c.symbol = to_upper_ascii(c.symbol);
    c.sec_type = to_upper_ascii(c.sec_type);
    c.exchange = to_upper_ascii(c.exchange);
    c.primary_exchange = to_upper_ascii(c.primary_exchange);
    c.currency = to_upper_ascii(c.currency);
    c.right = to_upper_ascii(c.right);
}

struct Position {
    std::string account;
    std::int64_t con_id = 0;
    std::string symbol;
    std::string sec_type;
    std::string exchange;
    std::string currency;
    double position = 0.0;
    double avg_cost = 0.0;
    std::optional<double> market_value;
    std::optional<double> daily_pnl;
    std::optional<double> unrealized_pnl;
    std::optional<double> realized_pnl;
};

inline void to_json(nlohmann::json& j, const Position& p) {
    j = nlohmann::json{
        {"account", p.account},
        {"con_id", p.con_id},
        {"symbol", p.symbol},
        {"sec_type", p.sec_type},
        {"exchange", p.exchange},
        {"currency", p.currency},
        {"position", p.position},
        {"avg_cost", p.avg_cost},
    };
    json_util::write_opt(j, "market_value", p.market_value);
    json_util::write_opt(j, "daily_pnl", p.daily_pnl);
    json_util::write_opt(j, "unrealized_pnl", p.unrealized_pnl);
    json_util::write_opt(j, "realized_pnl", p.realized_pnl);
}

struct AccountSummary {
    std::string account;
    std::string base_currency;
    std::optional<double> net_liquidation;
    std::optional<double> buying_power;
    std::optional<double> available_funds;
    std::optional<double> init_margin_req;
    std::optional<double> maint_margin_req;
    std::optional<double> excess_liquidity;
    std::optional<double> gross_position_value;
    std::optional<double> total_cash_value;
    std::map<std::string, double> cash_by_currency;
    int64_t updated_at_ms = 0;
};

inline void to_json(nlohmann::json& j, const AccountSummary& a) {
    j = nlohmann::json{
        {"account", a.account},
        {"base_currency", a.base_currency},
        {"cash_by_currency", a.cash_by_currency},
        {"updated_at_ms", a.updated_at_ms},
    };
    json_util::write_opt(j, "net_liquidation", a.net_liquidation);
    json_util::write_opt(j, "buying_power", a.buying_power);
    json_util::write_opt(j, "available_funds", a.available_funds);
    json_util::write_opt(j, "init_margin_req", a.init_margin_req);
    json_util::write_opt(j, "maint_margin_req", a.maint_margin_req);
    json_util::write_opt(j, "excess_liquidity", a.excess_liquidity);
    json_util::write_opt(j, "gross_position_value", a.gross_position_value);
    json_util::write_opt(j, "total_cash_value", a.total_cash_value);
}

struct AccountPnL {
    std::string account;
    std::optional<double> daily_pnl;
    std::optional<double> unrealized_pnl;
    std::optional<double> realized_pnl;
    int64_t updated_at_ms = 0;
};

inline void to_json(nlohmann::json& j, const AccountPnL& p) {
    j = nlohmann::json{
        {"account", p.account},
        {"updated_at_ms", p.updated_at_ms},
    };
    json_util::write_opt(j, "daily_pnl", p.daily_pnl);
    json_util::write_opt(j, "unrealized_pnl", p.unrealized_pnl);
    json_util::write_opt(j, "realized_pnl", p.realized_pnl);
}

struct PositionPnL {
    std::string account;
    int con_id = 0;
    std::string symbol;
    double position = 0.0;
    std::optional<double> daily_pnl;
    std::optional<double> unrealized_pnl;
    std::optional<double> realized_pnl;
    std::optional<double> value;
    int64_t updated_at_ms = 0;
};

inline void to_json(nlohmann::json& j, const PositionPnL& p) {
    j = nlohmann::json{
        {"account", p.account},
        {"con_id", p.con_id},
        {"symbol", p.symbol},
        {"position", p.position},
        {"updated_at_ms", p.updated_at_ms},
    };
    json_util::write_opt(j, "daily_pnl", p.daily_pnl);
    json_util::write_opt(j, "unrealized_pnl", p.unrealized_pnl);
    json_util::write_opt(j, "realized_pnl", p.realized_pnl);
    json_util::write_opt(j, "value", p.value);
}

struct ResolvedContract {
    ContractSpec contract;
    std::string market_name;
    std::string long_name;
    double min_tick = 0.0;
    std::string order_types;
    std::string valid_exchanges;
    std::string industry;
    std::string category;
    std::string subcategory;
    std::string time_zone_id;
    std::string trading_hours;
    std::string liquid_hours;
    int under_con_id = 0;
    int price_magnifier = 0;
};

inline void to_json(nlohmann::json& j, const ResolvedContract& r) {
    j = nlohmann::json{
        {"contract", r.contract},
        {"market_name", r.market_name},
        {"long_name", r.long_name},
        {"min_tick", r.min_tick},
        {"order_types", r.order_types},
        {"valid_exchanges", r.valid_exchanges},
        {"industry", r.industry},
        {"category", r.category},
        {"subcategory", r.subcategory},
        {"time_zone_id", r.time_zone_id},
        {"trading_hours", r.trading_hours},
        {"liquid_hours", r.liquid_hours},
        {"under_con_id", r.under_con_id},
        {"price_magnifier", r.price_magnifier},
    };
}

struct QuoteSnapshot {
    int req_id = 0;
    std::string symbol;
    int con_id = 0;
    std::string sec_type;
    std::string currency;
    std::optional<double> bid;
    std::optional<double> bid_size;
    std::optional<double> ask;
    std::optional<double> ask_size;
    std::optional<double> last;
    std::optional<double> last_size;
    std::optional<double> open;
    std::optional<double> high;
    std::optional<double> low;
    std::optional<double> close;
    std::optional<double> volume;
    std::optional<std::string> last_timestamp;
    int64_t updated_at_ms = 0;

    [[nodiscard]] std::optional<double> reference_price(std::string_view action = "") const {
        const auto valid = [](const std::optional<double>& p) -> std::optional<double> {
            if (p && std::isfinite(*p) && *p > 0.0) return p;
            return std::nullopt;
        };
        const std::string upper_action = to_upper_ascii(action);
        if (upper_action == "BUY") {
            if (auto a = valid(ask)) return a;
            if (auto l = valid(last)) return l;
            if (auto b = valid(bid)) return b;
        } else if (upper_action == "SELL") {
            if (auto b = valid(bid)) return b;
            if (auto l = valid(last)) return l;
            if (auto a = valid(ask)) return a;
        } else {
            if (auto l = valid(last)) return l;
            if (valid(bid) && valid(ask)) return (*bid + *ask) * 0.5;
            if (auto a = valid(ask)) return a;
            if (auto b = valid(bid)) return b;
        }
        return valid(close);
    }
};

inline void to_json(nlohmann::json& j, const QuoteSnapshot& q) {
    j = nlohmann::json{
        {"req_id", q.req_id},
        {"symbol", q.symbol},
        {"con_id", q.con_id},
        {"sec_type", q.sec_type},
        {"currency", q.currency},
        {"updated_at_ms", q.updated_at_ms},
    };
    json_util::write_opt(j, "bid", q.bid);
    json_util::write_opt(j, "bid_size", q.bid_size);
    json_util::write_opt(j, "ask", q.ask);
    json_util::write_opt(j, "ask_size", q.ask_size);
    json_util::write_opt(j, "last", q.last);
    json_util::write_opt(j, "last_size", q.last_size);
    json_util::write_opt(j, "open", q.open);
    json_util::write_opt(j, "high", q.high);
    json_util::write_opt(j, "low", q.low);
    json_util::write_opt(j, "close", q.close);
    json_util::write_opt(j, "volume", q.volume);
    json_util::write_opt(j, "last_timestamp", q.last_timestamp);
}

struct QuoteRequest {
    ContractSpec contract;
    bool stream = false;
    bool regulatory_snapshot = false;
    bool unsubscribe = false;
    int req_id = 0;
    std::string tick_by_tick; // "", "Last", "AllLast", "BidAsk", "MidPoint"
    int number_of_ticks = 0;
    bool ignore_size = false;
    std::string generic_ticks;
};

struct BarData {
    std::string time;
    double open = 0.0;
    double high = 0.0;
    double low = 0.0;
    double close = 0.0;
    double volume = 0.0;
    int count = 0;
    double wap = 0.0;
};

inline void to_json(nlohmann::json& j, const BarData& b) {
    j = nlohmann::json{
        {"time", b.time},
        {"open", b.open},
        {"high", b.high},
        {"low", b.low},
        {"close", b.close},
        {"volume", b.volume},
        {"count", b.count},
        {"wap", b.wap},
    };
}

struct BarsRequest {
    ContractSpec contract;
    std::string end_date_time;
    std::string duration = "1 D";
    std::string bar_size = "5 mins";
    std::string what_to_show = "TRADES";
    bool use_rth = true;
    int format_date = 1;
    bool keep_up_to_date = false;
    bool unsubscribe = false;
    int req_id = 0;
};

struct BarsResponse {
    int req_id = 0;
    bool streaming = false;
    ContractSpec contract;
    std::string start_date;
    std::string end_date;
    std::vector<BarData> bars;
};

inline void to_json(nlohmann::json& j, const BarsResponse& r) {
    j = nlohmann::json{
        {"req_id", r.req_id},
        {"streaming", r.streaming},
        {"contract", r.contract},
        {"start_date", r.start_date},
        {"end_date", r.end_date},
        {"bars", r.bars},
    };
}

struct OrderRequest {
    std::string client_order_id;
    ContractSpec contract;
    std::string action; // "BUY" or "SELL"
    double quantity = 0.0;
    std::string order_type; // "MKT", "LMT", "STP", "STP LMT"
    std::optional<double> limit_price;
    std::optional<double> stop_price;
    std::string tif = "DAY";
    bool outside_rth = false;
    std::string account;
    std::optional<double> take_profit_price;
    std::optional<double> stop_loss_price;
    std::optional<double> stop_loss_limit_price;
    std::string child_tif = "GTC";

    [[nodiscard]] bool is_bracket() const noexcept {
        return take_profit_price.has_value() || stop_loss_price.has_value();
    }
};

inline void from_json(const nlohmann::json& j, OrderRequest& r) {
    r.client_order_id = j.at("client_order_id").get<std::string>();
    if (j.contains("contract") && j.at("contract").is_object()) {
        r.contract = j.at("contract").get<ContractSpec>();
    } else {
        from_json(j, r.contract);
    }
    r.action = to_upper_ascii(j.at("action").get<std::string>());
    r.quantity = j.at("quantity").get<double>();
    r.order_type = to_upper_ascii(j.at("order_type").get<std::string>());
    json_util::read_opt(j, "limit_price", r.limit_price);
    json_util::read_opt(j, "stop_price", r.stop_price);
    json_util::read_or<std::string>(j, "tif", r.tif, "DAY");
    r.tif = to_upper_ascii(r.tif);
    json_util::read_or<bool>(j, "outside_rth", r.outside_rth, false);
    json_util::read_or<std::string>(j, "account", r.account, "");
    json_util::read_opt(j, "take_profit_price", r.take_profit_price);
    json_util::read_opt(j, "stop_loss_price", r.stop_loss_price);
    json_util::read_opt(j, "stop_loss_limit_price", r.stop_loss_limit_price);
    json_util::read_or<std::string>(j, "child_tif", r.child_tif, "GTC");
    r.child_tif = to_upper_ascii(r.child_tif);
}

struct OrderRecord {
    long order_id = 0;
    long long perm_id = 0;
    long parent_id = 0;
    int client_id = 0;
    std::string client_order_id;
    std::string account;
    ContractSpec contract;
    std::string action;
    std::string order_type;
    double total_quantity = 0.0;
    std::optional<double> limit_price;
    std::optional<double> stop_price;
    std::string tif;
    std::string status;
    double filled = 0.0;
    double remaining = 0.0;
    double avg_fill_price = 0.0;
    double last_fill_price = 0.0;
    std::string why_held;
    std::string warning_text;
    bool is_bracket_exit_leg = false;
    int64_t updated_at_ms = 0;

    [[nodiscard]] bool is_terminal() const noexcept {
        return status == "Filled" || status == "Cancelled" ||
               status == "ApiCancelled" || status == "Inactive";
    }
};

inline void to_json(nlohmann::json& j, const OrderRecord& o) {
    j = nlohmann::json{
        {"order_id", o.order_id},
        {"perm_id", o.perm_id},
        {"parent_id", o.parent_id},
        {"client_id", o.client_id},
        {"client_order_id", o.client_order_id},
        {"account", o.account},
        {"contract", o.contract},
        {"action", o.action},
        {"order_type", o.order_type},
        {"total_quantity", o.total_quantity},
        {"tif", o.tif},
        {"status", o.status},
        {"filled", o.filled},
        {"remaining", o.remaining},
        {"avg_fill_price", o.avg_fill_price},
        {"last_fill_price", o.last_fill_price},
        {"why_held", o.why_held},
        {"warning_text", o.warning_text},
        {"is_bracket_exit_leg", o.is_bracket_exit_leg},
        {"updated_at_ms", o.updated_at_ms},
    };
    json_util::write_opt(j, "limit_price", o.limit_price);
    json_util::write_opt(j, "stop_price", o.stop_price);
}

struct PlaceOrderResult {
    long order_id = 0;
    std::optional<long> take_profit_order_id;
    std::optional<long> stop_loss_order_id;
    std::string client_order_id;
    std::string status;
    std::vector<OrderRecord> orders;
};

inline void to_json(nlohmann::json& j, const PlaceOrderResult& r) {
    j = nlohmann::json{
        {"order_id", r.order_id},
        {"client_order_id", r.client_order_id},
        {"status", r.status},
        {"orders", r.orders},
    };
    json_util::write_opt(j, "take_profit_order_id", r.take_profit_order_id);
    json_util::write_opt(j, "stop_loss_order_id", r.stop_loss_order_id);
}

struct CancelOrderResult {
    long order_id = 0;
    std::string status;
};

inline void to_json(nlohmann::json& j, const CancelOrderResult& r) {
    j = nlohmann::json{{"order_id", r.order_id}, {"status", r.status}};
}

struct ExecutionRecord {
    std::string exec_id;
    long order_id = 0;
    long long perm_id = 0;
    int client_id = 0;
    std::string client_order_id;
    std::string account;
    ContractSpec contract;
    std::string side;
    double shares = 0.0;
    double price = 0.0;
    double cum_qty = 0.0;
    double avg_price = 0.0;
    std::string exchange;
    std::string time;
    std::optional<double> commission;
    std::optional<std::string> commission_currency;
    std::optional<double> realized_pnl;
};

inline void to_json(nlohmann::json& j, const ExecutionRecord& e) {
    j = nlohmann::json{
        {"exec_id", e.exec_id},
        {"order_id", e.order_id},
        {"perm_id", e.perm_id},
        {"client_id", e.client_id},
        {"client_order_id", e.client_order_id},
        {"account", e.account},
        {"contract", e.contract},
        {"side", e.side},
        {"shares", e.shares},
        {"price", e.price},
        {"cum_qty", e.cum_qty},
        {"avg_price", e.avg_price},
        {"exchange", e.exchange},
        {"time", e.time},
    };
    json_util::write_opt(j, "commission", e.commission);
    json_util::write_opt(j, "commission_currency", e.commission_currency);
    json_util::write_opt(j, "realized_pnl", e.realized_pnl);
}

struct ExecutionsFilter {
    int client_id = 0;
    std::string account;
    std::string time;
    std::string symbol;
    std::string sec_type;
    std::string exchange;
    std::string side;
};

struct PacingStats {
    size_t messages_last_1s = 0;
    size_t max_messages_per_1s = 0;
    size_t historical_last_10m = 0;
    size_t max_historical_per_10m = 0;
    size_t active_mkt_data_lines = 0;
    size_t max_mkt_data_lines = 0;
    size_t active_tick_by_tick_lines = 0;
    size_t max_tick_by_tick_lines = 0;
    size_t active_bar_streams = 0;
    uint64_t violations = 0;
    int64_t cooldown_remaining_ms = 0;
};

inline void to_json(nlohmann::json& j, const PacingStats& s) {
    j = nlohmann::json{
        {"messages_last_1s", s.messages_last_1s},
        {"max_messages_per_1s", s.max_messages_per_1s},
        {"historical_last_10m", s.historical_last_10m},
        {"max_historical_per_10m", s.max_historical_per_10m},
        {"active_mkt_data_lines", s.active_mkt_data_lines},
        {"max_mkt_data_lines", s.max_mkt_data_lines},
        {"active_tick_by_tick_lines", s.active_tick_by_tick_lines},
        {"max_tick_by_tick_lines", s.max_tick_by_tick_lines},
        {"active_bar_streams", s.active_bar_streams},
        {"violations", s.violations},
        {"cooldown_remaining_ms", s.cooldown_remaining_ms},
    };
}

struct RiskStatus {
    bool trading_enabled = false;
    bool allow_trading = false;
    bool read_only_api = true;
    bool kill_switch_tripped = false;
    std::string kill_switch_reason;
    std::optional<double> last_daily_pnl;
    std::optional<double> last_net_liquidation;
    double max_order_notional = 0.0;
    double max_position_size = 0.0;
    double max_daily_drawdown = 0.0;
    double max_daily_drawdown_pct = 0.0;
    std::vector<std::string> symbol_allowlist;
    size_t tracked_client_order_ids = 0;
};

inline void to_json(nlohmann::json& j, const RiskStatus& r) {
    j = nlohmann::json{
        {"trading_enabled", r.trading_enabled},
        {"allow_trading", r.allow_trading},
        {"read_only_api", r.read_only_api},
        {"kill_switch_tripped", r.kill_switch_tripped},
        {"kill_switch_reason", r.kill_switch_reason},
        {"max_order_notional", r.max_order_notional},
        {"max_position_size", r.max_position_size},
        {"max_daily_drawdown", r.max_daily_drawdown},
        {"max_daily_drawdown_pct", r.max_daily_drawdown_pct},
        {"symbol_allowlist", r.symbol_allowlist},
        {"tracked_client_order_ids", r.tracked_client_order_ids},
    };
    json_util::write_opt(j, "last_daily_pnl", r.last_daily_pnl);
    json_util::write_opt(j, "last_net_liquidation", r.last_net_liquidation);
}
