#include "risk.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <sstream>

namespace {

bool is_sane_finite(double value) {
    return std::isfinite(value) && std::abs(value) < 1e15;
}

bool is_valid_client_order_id(const std::string& id) {
    if (id.empty() || id.size() > 64) return false;
    return std::all_of(id.begin(), id.end(), [](unsigned char ch) {
        return ch > 0x20 && ch < 0x7f;
    });
}

bool is_valid_tif(const std::string& tif) {
    return tif == "DAY" || tif == "GTC" || tif == "IOC" || tif == "FOK";
}

std::expected<double, std::string> contract_multiplier(const ContractSpec& contract) {
    if (contract.multiplier.empty()) {
        const std::string sec = to_upper_ascii(contract.sec_type);
        if (sec == "OPT" || sec == "FOP") return 100.0;
        return 1.0;
    }
    char* end = nullptr;
    const double mult = std::strtod(contract.multiplier.c_str(), &end);
    if (end != contract.multiplier.c_str() + contract.multiplier.size() || !is_sane_finite(mult) || mult <= 0.0) {
        return std::unexpected("invalid contract multiplier: " + contract.multiplier);
    }
    return mult;
}

bool contracts_match(const ContractSpec& a, const ContractSpec& b) {
    if (a.con_id > 0 && b.con_id > 0) return a.con_id == b.con_id;
    return to_upper_ascii(a.symbol) == to_upper_ascii(b.symbol) &&
           to_upper_ascii(a.sec_type) == to_upper_ascii(b.sec_type) &&
           to_upper_ascii(a.currency) == to_upper_ascii(b.currency);
}

bool position_matches(const Position& p, const ContractSpec& c) {
    if (p.con_id > 0 && c.con_id > 0) return p.con_id == c.con_id;
    return to_upper_ascii(p.symbol) == to_upper_ascii(c.symbol) &&
           to_upper_ascii(p.sec_type) == to_upper_ascii(c.sec_type) &&
           to_upper_ascii(p.currency) == to_upper_ascii(c.currency);
}

bool is_exit_leg(const OrderRecord& order, const std::map<long, OrderRecord>& open_orders) {
    if (order.is_bracket_exit_leg) return true;
    if (order.parent_id <= 0) return false;
    const auto it = open_orders.find(order.parent_id);
    if (it == open_orders.end()) return false;
    return to_upper_ascii(it->second.action) != to_upper_ascii(order.action);
}

} // namespace

RiskEngine::RiskEngine(const Config& config)
    : allow_trading_(config.allow_trading),
      read_only_api_(config.read_only_api),
      config_(config.risk) {}

std::expected<void, std::string> RiskEngine::check_trading_enabled() const {
    if (!allow_trading_) {
        return std::unexpected("trading disabled: set ALLOW_TRADING=true to enable order execution");
    }
    if (read_only_api_) {
        return std::unexpected("trading disabled: READ_ONLY_API is enabled");
    }
    return {};
}

std::expected<void, std::string> RiskEngine::check_and_reserve(
    const OrderRequest& req,
    std::optional<double> market_ref_price,
    const std::vector<Position>& positions,
    const std::map<long, OrderRecord>& open_orders) {
    if (auto gate = check_trading_enabled(); !gate) return gate;

    if (!is_valid_client_order_id(req.client_order_id)) {
        return std::unexpected("invalid client_order_id (must be 1-64 printable non-whitespace ASCII chars)");
    }

    const std::string symbol = req.contract.normalized_symbol();
    if (symbol.empty()) {
        return std::unexpected("order contract symbol is required");
    }

    if (req.action != "BUY" && req.action != "SELL") {
        return std::unexpected("invalid action (expected BUY or SELL): " + req.action);
    }

    if (!is_sane_finite(req.quantity) || req.quantity <= 0.0) {
        return std::unexpected("invalid quantity (must be positive and finite)");
    }

    if (req.order_type != "MKT" && req.order_type != "LMT" &&
        req.order_type != "STP" && req.order_type != "STP LMT") {
        return std::unexpected("unsupported order_type (expected MKT, LMT, STP, or STP LMT): " + req.order_type);
    }

    if (!is_valid_tif(req.tif)) {
        return std::unexpected("unsupported tif (expected DAY, GTC, IOC, or FOK): " + req.tif);
    }

    if (req.is_bracket() && !is_valid_tif(req.child_tif)) {
        return std::unexpected("unsupported child_tif (expected DAY, GTC, IOC, or FOK): " + req.child_tif);
    }

    if (!config_.symbol_allowlist.empty() && !config_.symbol_allowlist.contains(symbol)) {
        return std::unexpected("risk rejected: symbol '" + symbol + "' is not in RISK_SYMBOL_ALLOWLIST");
    }

    const auto multiplier = contract_multiplier(req.contract);
    if (!multiplier) return std::unexpected(multiplier.error());

    double ref_price = 0.0;
    const std::optional<double> sane_mkt =
        (market_ref_price && is_sane_finite(*market_ref_price) && *market_ref_price > 0.0)
            ? market_ref_price
            : std::nullopt;

    if (req.order_type == "MKT") {
        if (!sane_mkt) {
            return std::unexpected(
                "risk rejected: cannot verify MKT order notional without a live/cached reference price for " + symbol);
        }
        ref_price = *sane_mkt;
    } else if (req.order_type == "LMT") {
        if (!req.limit_price || !is_sane_finite(*req.limit_price) || *req.limit_price <= 0.0) {
            return std::unexpected("LMT order requires positive finite limit_price");
        }
        ref_price = *req.limit_price;
    } else if (req.order_type == "STP") {
        if (!req.stop_price || !is_sane_finite(*req.stop_price) || *req.stop_price <= 0.0) {
            return std::unexpected("STP order requires positive finite stop_price");
        }
        ref_price = sane_mkt ? std::max(*req.stop_price, *sane_mkt) : *req.stop_price;
    } else { // STP LMT
        if (!req.stop_price || !is_sane_finite(*req.stop_price) || *req.stop_price <= 0.0 ||
            !req.limit_price || !is_sane_finite(*req.limit_price) || *req.limit_price <= 0.0) {
            return std::unexpected("STP LMT order requires positive finite stop_price and limit_price");
        }
        ref_price = std::max(*req.stop_price, *req.limit_price);
    }

    if (req.take_profit_price) {
        if (!is_sane_finite(*req.take_profit_price) || *req.take_profit_price <= 0.0) {
            return std::unexpected("take_profit_price must be positive and finite");
        }
        const double entry_check = (req.order_type == "LMT" || req.order_type == "STP LMT")
            ? *req.limit_price
            : (req.order_type == "STP" ? *req.stop_price : ref_price);
        if (req.action == "BUY" && *req.take_profit_price <= entry_check) {
            return std::unexpected("BUY bracket take_profit_price must be above entry price");
        }
        if (req.action == "SELL" && *req.take_profit_price >= entry_check) {
            return std::unexpected("SELL bracket take_profit_price must be below entry price");
        }
    }

    if (req.stop_loss_limit_price && !req.stop_loss_price) {
        return std::unexpected("stop_loss_limit_price requires stop_loss_price");
    }

    if (req.stop_loss_price) {
        if (!is_sane_finite(*req.stop_loss_price) || *req.stop_loss_price <= 0.0) {
            return std::unexpected("stop_loss_price must be positive and finite");
        }
        if (req.stop_loss_limit_price &&
            (!is_sane_finite(*req.stop_loss_limit_price) || *req.stop_loss_limit_price <= 0.0)) {
            return std::unexpected("stop_loss_limit_price must be positive and finite");
        }
        const double entry_check = (req.order_type == "LMT" || req.order_type == "STP LMT")
            ? *req.limit_price
            : (req.order_type == "STP" ? *req.stop_price : ref_price);
        if (req.action == "BUY" && *req.stop_loss_price >= entry_check) {
            return std::unexpected("BUY bracket stop_loss_price must be below entry price");
        }
        if (req.action == "SELL" && *req.stop_loss_price <= entry_check) {
            return std::unexpected("SELL bracket stop_loss_price must be above entry price");
        }
    }

    const double notional = req.quantity * ref_price * (*multiplier);
    if (!is_sane_finite(notional) || notional > config_.max_order_notional) {
        std::ostringstream out;
        out << "risk rejected: order notional " << notional
            << " exceeds max_order_notional " << config_.max_order_notional;
        return std::unexpected(out.str());
    }

    double current_position = 0.0;
    for (const auto& pos : positions) {
        if (position_matches(pos, req.contract)) {
            current_position += pos.position;
        }
    }

    double open_buy_qty = 0.0;
    double open_sell_qty = 0.0;
    for (const auto& [_, order] : open_orders) {
        if (order.is_terminal()) continue;
        if (!contracts_match(order.contract, req.contract)) continue;
        if (is_exit_leg(order, open_orders)) continue;
        const double working = order.remaining > 0.0
            ? order.remaining
            : std::max(0.0, order.total_quantity - order.filled);
        if (to_upper_ascii(order.action) == "BUY") {
            open_buy_qty += working;
        } else if (to_upper_ascii(order.action) == "SELL") {
            open_sell_qty += working;
        }
    }

    const bool is_buy = (req.action == "BUY");
    const double same_side_open = is_buy ? open_buy_qty : open_sell_qty;
    const double projected = is_buy
        ? (current_position + open_buy_qty + req.quantity)
        : (current_position - open_sell_qty - req.quantity);

    const bool strictly_reducing =
        same_side_open == 0.0 &&
        ((is_buy && current_position < 0.0) || (!is_buy && current_position > 0.0)) &&
        std::abs(projected) < std::abs(current_position);

    if (!strictly_reducing && std::abs(projected) > config_.max_position_size) {
        std::ostringstream out;
        out << "risk rejected: projected position " << projected
            << " for " << symbol << " exceeds max_position_size " << config_.max_position_size;
        return std::unexpected(out.str());
    }

    std::lock_guard lock(mutex_);
    if (kill_switch_tripped_) {
        return std::unexpected("risk rejected: daily drawdown kill-switch is tripped (" + kill_switch_reason_ + ")");
    }

    if (seen_client_order_ids_.contains(req.client_order_id)) {
        return std::unexpected("risk rejected: duplicate client_order_id '" + req.client_order_id + "'");
    }
    const std::string tp_id = req.client_order_id + ":tp";
    const std::string sl_id = req.client_order_id + ":sl";
    if (req.take_profit_price && seen_client_order_ids_.contains(tp_id)) {
        return std::unexpected("risk rejected: duplicate derived order id '" + tp_id + "'");
    }
    if (req.stop_loss_price && seen_client_order_ids_.contains(sl_id)) {
        return std::unexpected("risk rejected: duplicate derived order id '" + sl_id + "'");
    }

    seen_client_order_ids_.insert(req.client_order_id);
    if (req.take_profit_price) seen_client_order_ids_.insert(tp_id);
    if (req.stop_loss_price) seen_client_order_ids_.insert(sl_id);
    return {};
}

void RiskEngine::release_reservation(const OrderRequest& req) {
    std::lock_guard lock(mutex_);
    seen_client_order_ids_.erase(req.client_order_id);
    if (req.take_profit_price) seen_client_order_ids_.erase(req.client_order_id + ":tp");
    if (req.stop_loss_price) seen_client_order_ids_.erase(req.client_order_id + ":sl");
}

void RiskEngine::record_seen_client_order_id(const std::string& client_order_id) {
    if (client_order_id.empty()) return;
    std::lock_guard lock(mutex_);
    seen_client_order_ids_.insert(client_order_id);
}

void RiskEngine::update_net_liquidation(double net_liquidation) {
    if (!is_sane_finite(net_liquidation) || net_liquidation <= 0.0) return;
    std::lock_guard lock(mutex_);
    last_net_liquidation_ = net_liquidation;
}

bool RiskEngine::evaluate_pnl(double daily_pnl, std::optional<double> net_liquidation) {
    if (!is_sane_finite(daily_pnl)) return false;

    std::lock_guard lock(mutex_);
    last_daily_pnl_ = daily_pnl;
    if (net_liquidation && is_sane_finite(*net_liquidation) && *net_liquidation > 0.0) {
        last_net_liquidation_ = *net_liquidation;
    }

    if (kill_switch_tripped_) return false;

    if (config_.max_daily_drawdown > 0.0 && daily_pnl <= -config_.max_daily_drawdown) {
        std::ostringstream out;
        out << "daily PnL " << daily_pnl << " breached max_daily_drawdown -" << config_.max_daily_drawdown;
        kill_switch_tripped_ = true;
        kill_switch_reason_ = out.str();
        return true;
    }

    if (config_.max_daily_drawdown_pct > 0.0 && last_net_liquidation_ && *last_net_liquidation_ > 0.0) {
        const double limit = (*last_net_liquidation_) * config_.max_daily_drawdown_pct;
        if (daily_pnl <= -limit) {
            std::ostringstream out;
            out << "daily PnL " << daily_pnl << " breached "
                << (config_.max_daily_drawdown_pct * 100.0) << "% of NetLiquidation (" << -limit << ")";
            kill_switch_tripped_ = true;
            kill_switch_reason_ = out.str();
            return true;
        }
    }

    return false;
}

bool RiskEngine::is_kill_switch_tripped() const {
    std::lock_guard lock(mutex_);
    return kill_switch_tripped_;
}

RiskStatus RiskEngine::status() const {
    std::lock_guard lock(mutex_);
    std::vector<std::string> allowlist(config_.symbol_allowlist.begin(), config_.symbol_allowlist.end());
    std::sort(allowlist.begin(), allowlist.end());
    return RiskStatus{
        .trading_enabled = allow_trading_ && !read_only_api_,
        .allow_trading = allow_trading_,
        .read_only_api = read_only_api_,
        .kill_switch_tripped = kill_switch_tripped_,
        .kill_switch_reason = kill_switch_reason_,
        .last_daily_pnl = last_daily_pnl_,
        .last_net_liquidation = last_net_liquidation_,
        .max_order_notional = config_.max_order_notional,
        .max_position_size = config_.max_position_size,
        .max_daily_drawdown = config_.max_daily_drawdown,
        .max_daily_drawdown_pct = config_.max_daily_drawdown_pct,
        .symbol_allowlist = std::move(allowlist),
        .tracked_client_order_ids = seen_client_order_ids_.size(),
    };
}
