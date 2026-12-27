#include "strategy/types.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <utility>

namespace strategy {

namespace {

template <typename T>
void write_opt(nlohmann::json& j, const char* key, const std::optional<T>& value) {
    if (value.has_value()) {
        j[key] = *value;
    } else {
        j[key] = nullptr;
    }
}

template <typename T>
void read_opt(const nlohmann::json& j, const char* key, std::optional<T>& value) {
    const auto it = j.find(key);
    if (it == j.end() || it->is_null()) {
        value.reset();
        return;
    }
    value = it->get<T>();
}

template <typename T>
void read_or(const nlohmann::json& j, const char* key, T& value, const T& fallback) {
    const auto it = j.find(key);
    if (it == j.end() || it->is_null()) {
        value = fallback;
        return;
    }
    value = it->get<T>();
}

std::string trim_ascii(std::string_view raw) {
    const auto first = raw.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) return {};
    const auto last = raw.find_last_not_of(" \t\r\n");
    return std::string(raw.substr(first, last - first + 1));
}

std::optional<double> valid_positive_price(const std::optional<double>& value) noexcept {
    if (value.has_value() && std::isfinite(*value) && *value > 0.0) {
        return value;
    }
    return std::nullopt;
}

} // namespace

std::int64_t now_epoch_ms() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string to_upper_ascii(std::string_view value) {
    std::string out(value);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char ch) {
        return static_cast<char>(std::toupper(ch));
    });
    return out;
}

std::string to_lower_ascii(std::string_view value) {
    std::string out(value);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return out;
}

std::string_view to_string(Side side) noexcept {
    switch (side) {
        case Side::Buy: return "BUY";
        case Side::Sell: return "SELL";
    }
    return "BUY";
}

Result<Side> parse_side(std::string_view raw) {
    const std::string upper = to_upper_ascii(trim_ascii(raw));
    if (upper == "BUY" || upper == "BOT") return Side::Buy;
    if (upper == "SELL" || upper == "SLD") return Side::Sell;
    return std::unexpected("invalid order side: " + std::string(raw));
}

std::string_view to_string(OrderType type) noexcept {
    switch (type) {
        case OrderType::Market: return "MKT";
        case OrderType::Limit: return "LMT";
        case OrderType::Stop: return "STP";
        case OrderType::StopLimit: return "STP LMT";
    }
    return "LMT";
}

Result<OrderType> parse_order_type(std::string_view raw) {
    const std::string upper = to_upper_ascii(trim_ascii(raw));
    if (upper == "MKT" || upper == "MARKET") return OrderType::Market;
    if (upper == "LMT" || upper == "LIMIT") return OrderType::Limit;
    if (upper == "STP" || upper == "STOP") return OrderType::Stop;
    if (upper == "STP LMT" || upper == "STOP_LIMIT" || upper == "STOPLIMIT") {
        return OrderType::StopLimit;
    }
    return std::unexpected("invalid order type: " + std::string(raw));
}

std::string_view to_string(TimeInForce tif) noexcept {
    switch (tif) {
        case TimeInForce::Day: return "DAY";
        case TimeInForce::Gtc: return "GTC";
        case TimeInForce::Ioc: return "IOC";
        case TimeInForce::Fok: return "FOK";
    }
    return "DAY";
}

Result<TimeInForce> parse_tif(std::string_view raw) {
    const std::string upper = to_upper_ascii(trim_ascii(raw));
    if (upper == "DAY") return TimeInForce::Day;
    if (upper == "GTC") return TimeInForce::Gtc;
    if (upper == "IOC") return TimeInForce::Ioc;
    if (upper == "FOK") return TimeInForce::Fok;
    return std::unexpected("invalid time in force: " + std::string(raw));
}

ContractSpec ContractSpec::stock(
    std::string symbol,
    std::string exchange,
    std::string currency) {
    ContractSpec spec;
    spec.symbol = to_upper_ascii(trim_ascii(symbol));
    spec.sec_type = "STK";
    spec.exchange = to_upper_ascii(trim_ascii(exchange));
    spec.currency = to_upper_ascii(trim_ascii(currency));
    return spec;
}

ContractSpec ContractSpec::future(
    std::string symbol,
    std::string contract_month,
    std::string exchange,
    std::string currency,
    std::string multiplier) {
    ContractSpec spec;
    spec.symbol = to_upper_ascii(trim_ascii(symbol));
    spec.sec_type = "FUT";
    spec.last_trade_date_or_contract_month = trim_ascii(contract_month);
    spec.exchange = to_upper_ascii(trim_ascii(exchange));
    spec.currency = to_upper_ascii(trim_ascii(currency));
    spec.multiplier = trim_ascii(multiplier);
    return spec;
}

std::string ContractSpec::normalized_symbol() const {
    return to_upper_ascii(symbol);
}

std::string ContractSpec::contract_key() const {
    if (con_id > 0) return "con:" + std::to_string(con_id);
    return normalized_symbol() + "|" + to_upper_ascii(sec_type) + "|" +
           to_upper_ascii(exchange) + "|" + to_upper_ascii(currency) + "|" +
           last_trade_date_or_contract_month + "|" + to_upper_ascii(right) + "|" +
           (strike > 0.0 ? std::to_string(strike) : "");
}

bool ContractSpec::matches(const ContractSpec& other) const {
    if (con_id > 0 && other.con_id > 0) {
        return con_id == other.con_id;
    }
    const std::string lhs_sec = sec_type.empty() ? "STK" : to_upper_ascii(sec_type);
    const std::string rhs_sec = other.sec_type.empty() ? "STK" : to_upper_ascii(other.sec_type);
    const std::string lhs_ccy = currency.empty() ? "USD" : to_upper_ascii(currency);
    const std::string rhs_ccy = other.currency.empty() ? "USD" : to_upper_ascii(other.currency);
    if (normalized_symbol() != other.normalized_symbol() ||
        lhs_sec != rhs_sec ||
        lhs_ccy != rhs_ccy) {
        return false;
    }
    if (!last_trade_date_or_contract_month.empty() &&
        !other.last_trade_date_or_contract_month.empty() &&
        last_trade_date_or_contract_month != other.last_trade_date_or_contract_month) {
        return false;
    }
    if (!right.empty() && !other.right.empty() &&
        to_upper_ascii(right) != to_upper_ascii(other.right)) {
        return false;
    }
    if (strike > 0.0 && other.strike > 0.0 && std::abs(strike - other.strike) > 1e-9) {
        return false;
    }
    return true;
}

void to_json(nlohmann::json& j, const ContractSpec& c) {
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

void from_json(const nlohmann::json& j, ContractSpec& c) {
    read_or<std::int64_t>(j, "con_id", c.con_id, 0);
    read_or<std::string>(j, "symbol", c.symbol, "");
    read_or<std::string>(j, "sec_type", c.sec_type, "STK");
    read_or<std::string>(j, "exchange", c.exchange, "SMART");
    read_or<std::string>(j, "primary_exchange", c.primary_exchange, "");
    read_or<std::string>(j, "currency", c.currency, "USD");
    read_or<std::string>(j, "last_trade_date_or_contract_month", c.last_trade_date_or_contract_month, "");
    read_or<double>(j, "strike", c.strike, 0.0);
    read_or<std::string>(j, "right", c.right, "");
    read_or<std::string>(j, "multiplier", c.multiplier, "");
    read_or<std::string>(j, "local_symbol", c.local_symbol, "");
    read_or<std::string>(j, "trading_class", c.trading_class, "");
    c.symbol = to_upper_ascii(c.symbol);
    c.sec_type = to_upper_ascii(c.sec_type);
    c.exchange = to_upper_ascii(c.exchange);
    c.primary_exchange = to_upper_ascii(c.primary_exchange);
    c.currency = to_upper_ascii(c.currency);
    c.right = to_upper_ascii(c.right);
}

bool Position::matches(const ContractSpec& contract) const {
    if (con_id > 0 && contract.con_id > 0) {
        return con_id == contract.con_id;
    }
    const std::string pos_sec = sec_type.empty() ? "STK" : to_upper_ascii(sec_type);
    const std::string req_sec = contract.sec_type.empty() ? "STK" : to_upper_ascii(contract.sec_type);
    const std::string pos_ccy = currency.empty() ? "USD" : to_upper_ascii(currency);
    const std::string req_ccy = contract.currency.empty() ? "USD" : to_upper_ascii(contract.currency);
    return to_upper_ascii(symbol) == contract.normalized_symbol() &&
           pos_sec == req_sec &&
           pos_ccy == req_ccy;
}

void to_json(nlohmann::json& j, const Position& p) {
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
    write_opt(j, "market_value", p.market_value);
    write_opt(j, "daily_pnl", p.daily_pnl);
    write_opt(j, "unrealized_pnl", p.unrealized_pnl);
    write_opt(j, "realized_pnl", p.realized_pnl);
}

void from_json(const nlohmann::json& j, Position& p) {
    read_or<std::string>(j, "account", p.account, "");
    read_or<std::int64_t>(j, "con_id", p.con_id, 0);
    read_or<std::string>(j, "symbol", p.symbol, "");
    read_or<std::string>(j, "sec_type", p.sec_type, "STK");
    read_or<std::string>(j, "exchange", p.exchange, "");
    read_or<std::string>(j, "currency", p.currency, "USD");
    read_or<double>(j, "position", p.position, 0.0);
    read_or<double>(j, "avg_cost", p.avg_cost, 0.0);
    read_opt(j, "market_value", p.market_value);
    read_opt(j, "daily_pnl", p.daily_pnl);
    read_opt(j, "unrealized_pnl", p.unrealized_pnl);
    read_opt(j, "realized_pnl", p.realized_pnl);
    p.symbol = to_upper_ascii(p.symbol);
    p.sec_type = to_upper_ascii(p.sec_type);
    p.exchange = to_upper_ascii(p.exchange);
    p.currency = to_upper_ascii(p.currency);
}

void to_json(nlohmann::json& j, const AccountSummary& a) {
    j = nlohmann::json{
        {"account", a.account},
        {"base_currency", a.base_currency},
        {"cash_by_currency", a.cash_by_currency},
        {"updated_at_ms", a.updated_at_ms},
    };
    write_opt(j, "net_liquidation", a.net_liquidation);
    write_opt(j, "buying_power", a.buying_power);
    write_opt(j, "available_funds", a.available_funds);
    write_opt(j, "init_margin_req", a.init_margin_req);
    write_opt(j, "maint_margin_req", a.maint_margin_req);
    write_opt(j, "excess_liquidity", a.excess_liquidity);
    write_opt(j, "gross_position_value", a.gross_position_value);
    write_opt(j, "total_cash_value", a.total_cash_value);
}

void from_json(const nlohmann::json& j, AccountSummary& a) {
    read_or<std::string>(j, "account", a.account, "");
    read_or<std::string>(j, "base_currency", a.base_currency, "");
    read_or<std::map<std::string, double>>(j, "cash_by_currency", a.cash_by_currency, {});
    read_or<std::int64_t>(j, "updated_at_ms", a.updated_at_ms, 0);
    read_opt(j, "net_liquidation", a.net_liquidation);
    read_opt(j, "buying_power", a.buying_power);
    read_opt(j, "available_funds", a.available_funds);
    read_opt(j, "init_margin_req", a.init_margin_req);
    read_opt(j, "maint_margin_req", a.maint_margin_req);
    read_opt(j, "excess_liquidity", a.excess_liquidity);
    read_opt(j, "gross_position_value", a.gross_position_value);
    read_opt(j, "total_cash_value", a.total_cash_value);
}

void to_json(nlohmann::json& j, const AccountPnL& p) {
    j = nlohmann::json{
        {"account", p.account},
        {"updated_at_ms", p.updated_at_ms},
    };
    write_opt(j, "daily_pnl", p.daily_pnl);
    write_opt(j, "unrealized_pnl", p.unrealized_pnl);
    write_opt(j, "realized_pnl", p.realized_pnl);
}

void from_json(const nlohmann::json& j, AccountPnL& p) {
    read_or<std::string>(j, "account", p.account, "");
    read_or<std::int64_t>(j, "updated_at_ms", p.updated_at_ms, 0);
    read_opt(j, "daily_pnl", p.daily_pnl);
    read_opt(j, "unrealized_pnl", p.unrealized_pnl);
    read_opt(j, "realized_pnl", p.realized_pnl);
}

void to_json(nlohmann::json& j, const PositionPnL& p) {
    j = nlohmann::json{
        {"account", p.account},
        {"con_id", p.con_id},
        {"symbol", p.symbol},
        {"position", p.position},
        {"updated_at_ms", p.updated_at_ms},
    };
    write_opt(j, "daily_pnl", p.daily_pnl);
    write_opt(j, "unrealized_pnl", p.unrealized_pnl);
    write_opt(j, "realized_pnl", p.realized_pnl);
    write_opt(j, "value", p.value);
}

void from_json(const nlohmann::json& j, PositionPnL& p) {
    read_or<std::string>(j, "account", p.account, "");
    read_or<std::int64_t>(j, "con_id", p.con_id, 0);
    read_or<std::string>(j, "symbol", p.symbol, "");
    read_or<double>(j, "position", p.position, 0.0);
    read_or<std::int64_t>(j, "updated_at_ms", p.updated_at_ms, 0);
    read_opt(j, "daily_pnl", p.daily_pnl);
    read_opt(j, "unrealized_pnl", p.unrealized_pnl);
    read_opt(j, "realized_pnl", p.realized_pnl);
    read_opt(j, "value", p.value);
    p.symbol = to_upper_ascii(p.symbol);
}

void from_json(const nlohmann::json& j, PnLSnapshot& s) {
    read_or<std::string>(j, "account", s.account, "");
    read_opt(j, "account_pnl", s.account_pnl);
    read_or<std::vector<PositionPnL>>(j, "positions", s.positions, {});
    read_or<bool>(j, "kill_switch_tripped", s.kill_switch_tripped, false);
}

double ResolvedContract::round_price(double price) const noexcept {
    if (!std::isfinite(price) || !std::isfinite(min_tick) || min_tick <= 0.0) {
        return price;
    }
    const double inv = std::round(1.0 / min_tick);
    if (inv > 0.0 && std::abs(inv * min_tick - 1.0) <= 1e-9) {
        return std::round(price * inv) / inv;
    }
    return std::round(price / min_tick) * min_tick;
}

void to_json(nlohmann::json& j, const ResolvedContract& r) {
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

void from_json(const nlohmann::json& j, ResolvedContract& r) {
    if (j.contains("contract") && j.at("contract").is_object()) {
        r.contract = j.at("contract").get<ContractSpec>();
    }
    read_or<std::string>(j, "market_name", r.market_name, "");
    read_or<std::string>(j, "long_name", r.long_name, "");
    read_or<double>(j, "min_tick", r.min_tick, 0.0);
    read_or<std::string>(j, "order_types", r.order_types, "");
    read_or<std::string>(j, "valid_exchanges", r.valid_exchanges, "");
    read_or<std::string>(j, "industry", r.industry, "");
    read_or<std::string>(j, "category", r.category, "");
    read_or<std::string>(j, "subcategory", r.subcategory, "");
    read_or<std::string>(j, "time_zone_id", r.time_zone_id, "");
    read_or<std::string>(j, "trading_hours", r.trading_hours, "");
    read_or<std::string>(j, "liquid_hours", r.liquid_hours, "");
    read_or<int>(j, "under_con_id", r.under_con_id, 0);
    read_or<int>(j, "price_magnifier", r.price_magnifier, 0);
}

std::optional<double> QuoteSnapshot::mid_price() const noexcept {
    const auto b = valid_positive_price(bid);
    const auto a = valid_positive_price(ask);
    if (b.has_value() && a.has_value()) {
        return (*b + *a) * 0.5;
    }
    return std::nullopt;
}

std::optional<double> QuoteSnapshot::reference_price(std::string_view action) const {
    const std::string upper = to_upper_ascii(trim_ascii(action));
    if (upper == "BUY") {
        if (auto a = valid_positive_price(ask)) return a;
        if (auto l = valid_positive_price(last)) return l;
        if (auto b = valid_positive_price(bid)) return b;
    } else if (upper == "SELL") {
        if (auto b = valid_positive_price(bid)) return b;
        if (auto l = valid_positive_price(last)) return l;
        if (auto a = valid_positive_price(ask)) return a;
    } else {
        if (auto l = valid_positive_price(last)) return l;
        if (auto m = mid_price()) return m;
        if (auto a = valid_positive_price(ask)) return a;
        if (auto b = valid_positive_price(bid)) return b;
    }
    return valid_positive_price(close);
}

std::optional<double> QuoteSnapshot::reference_price(Side side) const {
    return reference_price(to_string(side));
}

void to_json(nlohmann::json& j, const QuoteSnapshot& q) {
    j = nlohmann::json{
        {"req_id", q.req_id},
        {"symbol", q.symbol},
        {"con_id", q.con_id},
        {"sec_type", q.sec_type},
        {"currency", q.currency},
        {"updated_at_ms", q.updated_at_ms},
    };
    write_opt(j, "bid", q.bid);
    write_opt(j, "bid_size", q.bid_size);
    write_opt(j, "ask", q.ask);
    write_opt(j, "ask_size", q.ask_size);
    write_opt(j, "last", q.last);
    write_opt(j, "last_size", q.last_size);
    write_opt(j, "open", q.open);
    write_opt(j, "high", q.high);
    write_opt(j, "low", q.low);
    write_opt(j, "close", q.close);
    write_opt(j, "volume", q.volume);
    write_opt(j, "last_timestamp", q.last_timestamp);
}

void from_json(const nlohmann::json& j, QuoteSnapshot& q) {
    read_or<int>(j, "req_id", q.req_id, 0);
    read_or<std::string>(j, "symbol", q.symbol, "");
    read_or<std::int64_t>(j, "con_id", q.con_id, 0);
    read_or<std::string>(j, "sec_type", q.sec_type, "");
    read_or<std::string>(j, "currency", q.currency, "");
    read_or<std::int64_t>(j, "updated_at_ms", q.updated_at_ms, 0);
    read_opt(j, "bid", q.bid);
    read_opt(j, "bid_size", q.bid_size);
    read_opt(j, "ask", q.ask);
    read_opt(j, "ask_size", q.ask_size);
    read_opt(j, "last", q.last);
    read_opt(j, "last_size", q.last_size);
    read_opt(j, "open", q.open);
    read_opt(j, "high", q.high);
    read_opt(j, "low", q.low);
    read_opt(j, "close", q.close);
    read_opt(j, "volume", q.volume);
    read_opt(j, "last_timestamp", q.last_timestamp);
    q.symbol = to_upper_ascii(q.symbol);
    q.sec_type = to_upper_ascii(q.sec_type);
    q.currency = to_upper_ascii(q.currency);
}

void from_json(const nlohmann::json& j, QuoteStreamHandle& h) {
    read_or<int>(j, "req_id", h.req_id, 0);
    read_or<bool>(j, "streaming", h.streaming, false);
    read_or<std::string>(j, "mode", h.mode, "");
    read_or<std::string>(j, "tick_type", h.tick_type, "");
    read_or<std::string>(j, "symbol", h.symbol, "");
    h.symbol = to_upper_ascii(h.symbol);
}

void to_json(nlohmann::json& j, const BarData& b) {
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

void from_json(const nlohmann::json& j, BarData& b) {
    read_or<std::string>(j, "time", b.time, "");
    read_or<double>(j, "open", b.open, 0.0);
    read_or<double>(j, "high", b.high, 0.0);
    read_or<double>(j, "low", b.low, 0.0);
    read_or<double>(j, "close", b.close, 0.0);
    read_or<double>(j, "volume", b.volume, 0.0);
    read_or<int>(j, "count", b.count, 0);
    read_or<double>(j, "wap", b.wap, 0.0);
}

void to_json(nlohmann::json& j, const BarsResponse& r) {
    j = nlohmann::json{
        {"req_id", r.req_id},
        {"streaming", r.streaming},
        {"contract", r.contract},
        {"start_date", r.start_date},
        {"end_date", r.end_date},
        {"bars", r.bars},
    };
}

void from_json(const nlohmann::json& j, BarsResponse& r) {
    read_or<int>(j, "req_id", r.req_id, 0);
    read_or<bool>(j, "streaming", r.streaming, false);
    if (j.contains("contract") && j.at("contract").is_object()) {
        r.contract = j.at("contract").get<ContractSpec>();
    }
    read_or<std::string>(j, "start_date", r.start_date, "");
    read_or<std::string>(j, "end_date", r.end_date, "");
    read_or<std::vector<BarData>>(j, "bars", r.bars, {});
}

void to_json(nlohmann::json& j, const OrderRequest& r) {
    j = nlohmann::json{
        {"client_order_id", r.client_order_id},
        {"contract", r.contract},
        {"action", to_upper_ascii(r.action)},
        {"quantity", r.quantity},
        {"order_type", to_upper_ascii(r.order_type)},
        {"tif", to_upper_ascii(r.tif)},
        {"outside_rth", r.outside_rth},
        {"account", r.account},
        {"child_tif", to_upper_ascii(r.child_tif)},
    };
    write_opt(j, "limit_price", r.limit_price);
    write_opt(j, "stop_price", r.stop_price);
    write_opt(j, "take_profit_price", r.take_profit_price);
    write_opt(j, "stop_loss_price", r.stop_loss_price);
    write_opt(j, "stop_loss_limit_price", r.stop_loss_limit_price);
}

void from_json(const nlohmann::json& j, OrderRequest& r) {
    read_or<std::string>(j, "client_order_id", r.client_order_id, "");
    if (j.contains("contract") && j.at("contract").is_object()) {
        r.contract = j.at("contract").get<ContractSpec>();
    } else {
        from_json(j, r.contract);
    }
    r.action = to_upper_ascii(j.at("action").get<std::string>());
    r.quantity = j.at("quantity").get<double>();
    r.order_type = to_upper_ascii(j.at("order_type").get<std::string>());
    read_opt(j, "limit_price", r.limit_price);
    read_opt(j, "stop_price", r.stop_price);
    read_or<std::string>(j, "tif", r.tif, "DAY");
    r.tif = to_upper_ascii(r.tif);
    read_or<bool>(j, "outside_rth", r.outside_rth, false);
    read_or<std::string>(j, "account", r.account, "");
    read_opt(j, "take_profit_price", r.take_profit_price);
    read_opt(j, "stop_loss_price", r.stop_loss_price);
    read_opt(j, "stop_loss_limit_price", r.stop_loss_limit_price);
    read_or<std::string>(j, "child_tif", r.child_tif, "GTC");
    r.child_tif = to_upper_ascii(r.child_tif);
}

OrderBuilder::OrderBuilder(Side side, ContractSpec contract, double quantity) {
    req_.action = std::string(to_string(side));
    req_.contract = std::move(contract);
    req_.quantity = quantity;
    req_.order_type = "MKT";
}

OrderBuilder OrderBuilder::buy(ContractSpec contract, double quantity) {
    return OrderBuilder(Side::Buy, std::move(contract), quantity);
}

OrderBuilder OrderBuilder::sell(ContractSpec contract, double quantity) {
    return OrderBuilder(Side::Sell, std::move(contract), quantity);
}

OrderBuilder& OrderBuilder::client_id(std::string id) {
    req_.client_order_id = std::move(id);
    return *this;
}

OrderBuilder& OrderBuilder::market() {
    req_.order_type = "MKT";
    req_.limit_price.reset();
    req_.stop_price.reset();
    return *this;
}

OrderBuilder& OrderBuilder::limit(double price) {
    req_.order_type = "LMT";
    req_.limit_price = price;
    req_.stop_price.reset();
    return *this;
}

OrderBuilder& OrderBuilder::stop(double stop_price) {
    req_.order_type = "STP";
    req_.stop_price = stop_price;
    req_.limit_price.reset();
    return *this;
}

OrderBuilder& OrderBuilder::stop_limit(double stop_price, double limit_price) {
    req_.order_type = "STP LMT";
    req_.stop_price = stop_price;
    req_.limit_price = limit_price;
    return *this;
}

OrderBuilder& OrderBuilder::tif(TimeInForce value) {
    req_.tif = std::string(to_string(value));
    return *this;
}

OrderBuilder& OrderBuilder::outside_rth(bool allow) {
    req_.outside_rth = allow;
    return *this;
}

OrderBuilder& OrderBuilder::account(std::string acct) {
    req_.account = std::move(acct);
    return *this;
}

OrderBuilder& OrderBuilder::take_profit(double price) {
    req_.take_profit_price = price;
    return *this;
}

OrderBuilder& OrderBuilder::stop_loss(double stop_price, std::optional<double> limit_price) {
    req_.stop_loss_price = stop_price;
    req_.stop_loss_limit_price = limit_price;
    return *this;
}

OrderBuilder& OrderBuilder::bracket(
    double take_profit_price,
    double stop_loss_price,
    TimeInForce child_tif) {
    req_.take_profit_price = take_profit_price;
    req_.stop_loss_price = stop_loss_price;
    req_.child_tif = std::string(to_string(child_tif));
    return *this;
}

OrderRequest OrderBuilder::build() const {
    return req_;
}

double OrderRecord::working_quantity() const noexcept {
    if (is_terminal()) return 0.0;
    if (remaining > 0.0) return remaining;
    return std::max(0.0, total_quantity - filled);
}

void to_json(nlohmann::json& j, const OrderRecord& o) {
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
    write_opt(j, "limit_price", o.limit_price);
    write_opt(j, "stop_price", o.stop_price);
}

void from_json(const nlohmann::json& j, OrderRecord& o) {
    read_or<long>(j, "order_id", o.order_id, 0);
    read_or<long long>(j, "perm_id", o.perm_id, 0);
    read_or<long>(j, "parent_id", o.parent_id, 0);
    read_or<int>(j, "client_id", o.client_id, 0);
    read_or<std::string>(j, "client_order_id", o.client_order_id, "");
    read_or<std::string>(j, "account", o.account, "");
    if (j.contains("contract") && j.at("contract").is_object()) {
        o.contract = j.at("contract").get<ContractSpec>();
    }
    read_or<std::string>(j, "action", o.action, "");
    read_or<std::string>(j, "order_type", o.order_type, "");
    read_or<double>(j, "total_quantity", o.total_quantity, 0.0);
    read_opt(j, "limit_price", o.limit_price);
    read_opt(j, "stop_price", o.stop_price);
    read_or<std::string>(j, "tif", o.tif, "");
    read_or<std::string>(j, "status", o.status, "");
    read_or<double>(j, "filled", o.filled, 0.0);
    read_or<double>(j, "remaining", o.remaining, 0.0);
    read_or<double>(j, "avg_fill_price", o.avg_fill_price, 0.0);
    read_or<double>(j, "last_fill_price", o.last_fill_price, 0.0);
    read_or<std::string>(j, "why_held", o.why_held, "");
    read_or<std::string>(j, "warning_text", o.warning_text, "");
    read_or<bool>(j, "is_bracket_exit_leg", o.is_bracket_exit_leg, false);
    read_or<std::int64_t>(j, "updated_at_ms", o.updated_at_ms, 0);
    o.action = to_upper_ascii(o.action);
    o.order_type = to_upper_ascii(o.order_type);
    o.tif = to_upper_ascii(o.tif);
}

void to_json(nlohmann::json& j, const PlaceOrderResult& r) {
    j = nlohmann::json{
        {"order_id", r.order_id},
        {"client_order_id", r.client_order_id},
        {"status", r.status},
        {"orders", r.orders},
    };
    write_opt(j, "take_profit_order_id", r.take_profit_order_id);
    write_opt(j, "stop_loss_order_id", r.stop_loss_order_id);
}

void from_json(const nlohmann::json& j, PlaceOrderResult& r) {
    read_or<long>(j, "order_id", r.order_id, 0);
    read_opt(j, "take_profit_order_id", r.take_profit_order_id);
    read_opt(j, "stop_loss_order_id", r.stop_loss_order_id);
    read_or<std::string>(j, "client_order_id", r.client_order_id, "");
    read_or<std::string>(j, "status", r.status, "");
    read_or<std::vector<OrderRecord>>(j, "orders", r.orders, {});
}

void to_json(nlohmann::json& j, const CancelOrderResult& r) {
    j = nlohmann::json{
        {"order_id", r.order_id},
        {"status", r.status},
    };
}

void from_json(const nlohmann::json& j, CancelOrderResult& r) {
    read_or<long>(j, "order_id", r.order_id, 0);
    read_or<std::string>(j, "status", r.status, "");
}

void to_json(nlohmann::json& j, const ExecutionRecord& e) {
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
    write_opt(j, "commission", e.commission);
    write_opt(j, "commission_currency", e.commission_currency);
    write_opt(j, "realized_pnl", e.realized_pnl);
}

void from_json(const nlohmann::json& j, ExecutionRecord& e) {
    read_or<std::string>(j, "exec_id", e.exec_id, "");
    read_or<long>(j, "order_id", e.order_id, 0);
    read_or<long long>(j, "perm_id", e.perm_id, 0);
    read_or<int>(j, "client_id", e.client_id, 0);
    read_or<std::string>(j, "client_order_id", e.client_order_id, "");
    read_or<std::string>(j, "account", e.account, "");
    if (j.contains("contract") && j.at("contract").is_object()) {
        e.contract = j.at("contract").get<ContractSpec>();
    }
    read_or<std::string>(j, "side", e.side, "");
    read_or<double>(j, "shares", e.shares, 0.0);
    read_or<double>(j, "price", e.price, 0.0);
    read_or<double>(j, "cum_qty", e.cum_qty, 0.0);
    read_or<double>(j, "avg_price", e.avg_price, 0.0);
    read_or<std::string>(j, "exchange", e.exchange, "");
    read_or<std::string>(j, "time", e.time, "");
    read_opt(j, "commission", e.commission);
    read_opt(j, "commission_currency", e.commission_currency);
    read_opt(j, "realized_pnl", e.realized_pnl);
}

void to_json(nlohmann::json& j, const PacingStats& s) {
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

void from_json(const nlohmann::json& j, PacingStats& s) {
    read_or<std::size_t>(j, "messages_last_1s", s.messages_last_1s, 0);
    read_or<std::size_t>(j, "max_messages_per_1s", s.max_messages_per_1s, 0);
    read_or<std::size_t>(j, "historical_last_10m", s.historical_last_10m, 0);
    read_or<std::size_t>(j, "max_historical_per_10m", s.max_historical_per_10m, 0);
    read_or<std::size_t>(j, "active_mkt_data_lines", s.active_mkt_data_lines, 0);
    read_or<std::size_t>(j, "max_mkt_data_lines", s.max_mkt_data_lines, 0);
    read_or<std::size_t>(j, "active_tick_by_tick_lines", s.active_tick_by_tick_lines, 0);
    read_or<std::size_t>(j, "max_tick_by_tick_lines", s.max_tick_by_tick_lines, 0);
    read_or<std::size_t>(j, "active_bar_streams", s.active_bar_streams, 0);
    read_or<std::uint64_t>(j, "violations", s.violations, 0);
    read_or<std::int64_t>(j, "cooldown_remaining_ms", s.cooldown_remaining_ms, 0);
}

void to_json(nlohmann::json& j, const RiskStatus& r) {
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
    write_opt(j, "last_daily_pnl", r.last_daily_pnl);
    write_opt(j, "last_net_liquidation", r.last_net_liquidation);
}

void from_json(const nlohmann::json& j, RiskStatus& r) {
    read_or<bool>(j, "trading_enabled", r.trading_enabled, false);
    read_or<bool>(j, "allow_trading", r.allow_trading, false);
    read_or<bool>(j, "read_only_api", r.read_only_api, true);
    read_or<bool>(j, "kill_switch_tripped", r.kill_switch_tripped, false);
    read_or<std::string>(j, "kill_switch_reason", r.kill_switch_reason, "");
    read_opt(j, "last_daily_pnl", r.last_daily_pnl);
    read_opt(j, "last_net_liquidation", r.last_net_liquidation);
    read_or<double>(j, "max_order_notional", r.max_order_notional, 0.0);
    read_or<double>(j, "max_position_size", r.max_position_size, 0.0);
    read_or<double>(j, "max_daily_drawdown", r.max_daily_drawdown, 0.0);
    read_or<double>(j, "max_daily_drawdown_pct", r.max_daily_drawdown_pct, 0.0);
    read_or<std::vector<std::string>>(j, "symbol_allowlist", r.symbol_allowlist, {});
    read_or<std::size_t>(j, "tracked_client_order_ids", r.tracked_client_order_ids, 0);
}

void from_json(const nlohmann::json& j, RiskSnapshot& s) {
    if (j.contains("risk") && j.at("risk").is_object()) {
        s.risk = j.at("risk").get<RiskStatus>();
    }
    if (j.contains("pacing") && j.at("pacing").is_object()) {
        s.pacing = j.at("pacing").get<PacingStats>();
    }
}

void from_json(const nlohmann::json& j, HealthSnapshot& h) {
    read_or<bool>(j, "connected", h.connected, false);
    read_opt(j, "server_version", h.server_version);
    read_opt(j, "next_order_id", h.next_order_id);
    read_or<std::string>(j, "default_account", h.default_account, "");
    read_or<std::size_t>(j, "position_count", h.position_count, 0);
    read_or<std::size_t>(j, "account_count", h.account_count, 0);
    read_or<std::size_t>(j, "open_order_count", h.open_order_count, 0);
    read_or<std::size_t>(j, "execution_count", h.execution_count, 0);
    read_or<std::size_t>(j, "subscriber_count", h.subscriber_count, 0);
    if (j.contains("risk") && j.at("risk").is_object()) {
        h.risk = j.at("risk").get<RiskStatus>();
    }
    if (j.contains("pacing") && j.at("pacing").is_object()) {
        h.pacing = j.at("pacing").get<PacingStats>();
    }
    read_opt(j, "last_error", h.last_error);
}

Result<BrokerEvent> parse_broker_event_json(const nlohmann::json& envelope) {
    try {
        if (!envelope.is_object()) {
            return std::unexpected("broker event envelope must be a JSON object");
        }
        const auto topic_it = envelope.find("event");
        if (topic_it == envelope.end() || !topic_it->is_string()) {
            return std::unexpected("broker event missing string 'event' field");
        }
        const auto data_it = envelope.find("data");
        if (data_it == envelope.end() || !data_it->is_object()) {
            return std::unexpected("broker event missing object 'data' field");
        }

        const std::string topic = topic_it->get<std::string>();
        const nlohmann::json& data = *data_it;
        EventHeader header{};
        read_or<std::uint64_t>(envelope, "seq", header.seq, 0);
        read_or<std::int64_t>(envelope, "ts", header.ts_ms, 0);

        if (topic == "tick") {
            if (const auto err_it = data.find("error"); err_it != data.end() && !err_it->is_null()) {
                RiskEvent err{};
                err.header = header;
                err.type = RiskEventType::StreamError;
                read_or<std::string>(data, "source", err.raw_type, "tick");
                read_or<std::string>(data, "symbol", err.symbol, "");
                err.symbol = to_upper_ascii(err.symbol);
                err.reason = err_it->get<std::string>();
                read_opt(data, "req_id", err.stream_req_id);
                read_opt(data, "code", err.error_code);
                return BrokerEvent{std::move(err)};
            }

            TickEvent tick{};
            tick.header = header;
            read_or<std::string>(data, "source", tick.source, "");
            read_or<int>(data, "req_id", tick.req_id, 0);
            read_or<std::string>(data, "symbol", tick.symbol, "");
            tick.symbol = to_upper_ascii(tick.symbol);
            read_or<std::int64_t>(data, "con_id", tick.con_id, 0);
            read_or<std::string>(data, "field", tick.field, "");
            read_opt(data, "price", tick.price);
            read_opt(data, "size", tick.size);
            read_opt(data, "bid", tick.bid);
            read_opt(data, "ask", tick.ask);
            read_opt(data, "bid_size", tick.bid_size);
            read_opt(data, "ask_size", tick.ask_size);
            read_opt(data, "mid_point", tick.mid_point);
            read_or<std::string>(data, "exchange", tick.exchange, "");
            read_or<std::string>(data, "special_conditions", tick.special_conditions, "");
            read_opt(data, "value", tick.timestamp_value);
            read_opt(data, "time", tick.exchange_time);
            if (data.contains("quote") && data.at("quote").is_object()) {
                tick.quote = data.at("quote").get<QuoteSnapshot>();
            }
            return BrokerEvent{std::move(tick)};
        }

        if (topic == "bar") {
            if (const auto err_it = data.find("error"); err_it != data.end() && !err_it->is_null()) {
                RiskEvent err{};
                err.header = header;
                err.type = RiskEventType::StreamError;
                read_or<std::string>(data, "source", err.raw_type, "bar");
                read_or<std::string>(data, "symbol", err.symbol, "");
                err.symbol = to_upper_ascii(err.symbol);
                err.reason = err_it->get<std::string>();
                read_opt(data, "req_id", err.stream_req_id);
                read_opt(data, "code", err.error_code);
                return BrokerEvent{std::move(err)};
            }

            BarEvent bar{};
            bar.header = header;
            read_or<int>(data, "req_id", bar.req_id, 0);
            read_or<std::string>(data, "symbol", bar.symbol, "");
            bar.symbol = to_upper_ascii(bar.symbol);
            bar.contract.symbol = bar.symbol;
            bar.bar = data.at("bar").get<BarData>();
            bar.closed = true;
            return BrokerEvent{std::move(bar)};
        }

        if (topic == "position") {
            PositionEvent pos{};
            pos.header = header;
            read_or<std::vector<Position>>(data, "positions", pos.positions, {});
            return BrokerEvent{std::move(pos)};
        }

        if (topic == "account") {
            AccountEvent acct{};
            acct.header = header;
            acct.account = data.get<AccountSummary>();
            return BrokerEvent{std::move(acct)};
        }

        if (topic == "pnl") {
            PnLEvent pnl{};
            pnl.header = header;
            std::string kind;
            read_or<std::string>(data, "type", kind, "account");
            if (kind == "position") {
                pnl.is_position = true;
                pnl.position_pnl = data.at("pnl").get<PositionPnL>();
            } else {
                pnl.is_position = false;
                pnl.account_pnl = data.at("pnl").get<AccountPnL>();
            }
            return BrokerEvent{std::move(pnl)};
        }

        if (topic == "order_status") {
            OrderStatusEvent ord{};
            ord.header = header;
            ord.order = data.get<OrderRecord>();
            return BrokerEvent{std::move(ord)};
        }

        if (topic == "execution") {
            ExecutionEvent exec{};
            exec.header = header;
            exec.execution = data.get<ExecutionRecord>();
            return BrokerEvent{std::move(exec)};
        }

        if (topic == "commission") {
            CommissionEvent comm{};
            comm.header = header;
            read_or<std::string>(data, "exec_id", comm.exec_id, "");
            read_or<std::string>(data, "currency", comm.currency, "");
            read_opt(data, "commission_and_fees", comm.commission_and_fees);
            read_opt(data, "realized_pnl", comm.realized_pnl);
            return BrokerEvent{std::move(comm)};
        }

        if (topic == "connection") {
            ConnectionEvent conn{};
            conn.header = header;
            conn.connected = data.at("connected").get<bool>();
            read_opt(data, "server_version", conn.server_version);
            read_opt(data, "next_order_id", conn.next_order_id);
            read_opt(data, "code", conn.code);
            if (data.contains("message") && data.at("message").is_string()) {
                conn.message = data.at("message").get<std::string>();
            } else {
                read_or<std::string>(data, "reason", conn.message, "");
            }
            return BrokerEvent{std::move(conn)};
        }

        if (topic == "risk") {
            RiskEvent risk{};
            risk.header = header;
            read_or<std::string>(data, "type", risk.raw_type, "");
            if (risk.raw_type == "kill_switch_tripped") {
                risk.type = RiskEventType::KillSwitchTripped;
            } else if (risk.raw_type == "order_rejected") {
                risk.type = RiskEventType::OrderRejected;
            } else if (risk.raw_type == "global_cancel_requested") {
                risk.type = RiskEventType::GlobalCancelRequested;
            } else if (risk.raw_type == "subscriber_lag") {
                risk.type = RiskEventType::SubscriberLag;
            } else {
                risk.type = RiskEventType::Unknown;
            }
            read_or<std::string>(data, "account", risk.account, "");
            read_or<std::string>(data, "symbol", risk.symbol, "");
            risk.symbol = to_upper_ascii(risk.symbol);
            read_or<std::string>(data, "client_order_id", risk.client_order_id, "");
            read_or<std::string>(data, "reason", risk.reason, "");
            read_opt(data, "daily_pnl", risk.daily_pnl);
            read_or<std::uint64_t>(data, "dropped_events", risk.dropped_events, 0);
            return BrokerEvent{std::move(risk)};
        }

        return std::unexpected("unknown broker event topic: " + topic);
    } catch (const std::exception& error) {
        return std::unexpected(std::string("failed to parse broker event: ") + error.what());
    }
}

Result<BrokerEvent> parse_broker_event(std::string_view json_line) {
    try {
        const nlohmann::json envelope = nlohmann::json::parse(json_line);
        return parse_broker_event_json(envelope);
    } catch (const std::exception& error) {
        return std::unexpected(std::string("invalid broker event JSON: ") + error.what());
    }
}

} // namespace strategy
