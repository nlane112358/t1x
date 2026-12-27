#include "broker.hpp"

#include <bar.h>
#include <CommissionAndFeesReport.h>
#include <CommonDefs.h>
#include <Contract.h>
#include <Decimal.h>
#include <DefaultEWrapper.h>
#include <EClientSocket.h>
#include <EReader.h>
#include <EReaderOSSignal.h>
#include <Execution.h>
#include <Order.h>
#include <OrderCancel.h>
#include <OrderState.h>
#include <TagValue.h>

#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <ctime>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

using namespace std::chrono_literals;

namespace {

constexpr auto request_timeout = 15s;
constexpr auto quote_snapshot_timeout = 12s;
constexpr auto heartbeat_interval = 15s;
constexpr auto summary_tags =
    "NetLiquidation,BuyingPower,AvailableFunds,InitMarginReq,MaintMarginReq,"
    "ExcessLiquidity,GrossPositionValue,TotalCashValue";

std::optional<double> sane_double(double value) {
    if (!std::isfinite(value) || std::abs(value) >= 1e100) return std::nullopt;
    return value;
}

std::optional<double> sane_price(double value) {
    if (!std::isfinite(value) || value <= 0.0 || value >= 1e100) return std::nullopt;
    return value;
}

std::optional<double> parse_account_number(const std::string& raw) {
    if (raw.empty()) return std::nullopt;
    char* end = nullptr;
    const double parsed = std::strtod(raw.c_str(), &end);
    if (end != raw.c_str() + raw.size() || !std::isfinite(parsed) || std::abs(parsed) >= 1e100) {
        return std::nullopt;
    }
    return parsed;
}

double decimal_to_double_safe(Decimal value) {
    const double d = DecimalFunctions::decimalToDouble(value);
    if (!std::isfinite(d) || std::abs(d) >= 1e100) return 0.0;
    return d;
}

Contract to_tws_contract(const ContractSpec& spec) {
    Contract c;
    c.conId = spec.con_id;
    c.symbol = spec.symbol;
    c.secType = spec.sec_type.empty() ? "STK" : spec.sec_type;
    c.exchange = spec.exchange.empty() ? "SMART" : spec.exchange;
    c.primaryExchange = spec.primary_exchange;
    c.currency = spec.currency.empty() ? "USD" : spec.currency;
    c.lastTradeDateOrContractMonth = spec.last_trade_date_or_contract_month;
    c.strike = spec.strike;
    c.right = spec.right;
    c.multiplier = spec.multiplier;
    c.localSymbol = spec.local_symbol;
    c.tradingClass = spec.trading_class;
    return c;
}

ContractSpec from_tws_contract(const Contract& c) {
    return ContractSpec{
        .con_id = static_cast<int>(c.conId),
        .symbol = to_upper_ascii(c.symbol),
        .sec_type = to_upper_ascii(c.secType),
        .exchange = to_upper_ascii(c.exchange),
        .primary_exchange = to_upper_ascii(c.primaryExchange),
        .currency = to_upper_ascii(c.currency),
        .last_trade_date_or_contract_month = c.lastTradeDateOrContractMonth,
        .strike = sane_double(c.strike).value_or(0.0),
        .right = to_upper_ascii(c.right),
        .multiplier = c.multiplier,
        .local_symbol = c.localSymbol,
        .trading_class = c.tradingClass,
    };
}

::BarData from_tws_bar(const Bar& bar) {
    return ::BarData{
        .time = bar.time,
        .open = sane_double(bar.open).value_or(0.0),
        .high = sane_double(bar.high).value_or(0.0),
        .low = sane_double(bar.low).value_or(0.0),
        .close = sane_double(bar.close).value_or(0.0),
        .volume = decimal_to_double_safe(bar.volume),
        .count = bar.count,
        .wap = decimal_to_double_safe(bar.wap),
    };
}

template <typename Client>
void invoke_cancel_order(Client& client, int order_id) {
    if constexpr (requires { client.cancelOrder(order_id, OrderCancel{}); }) {
        client.cancelOrder(order_id, OrderCancel{});
    } else {
        client.cancelOrder(order_id, "");
    }
}

template <typename Client>
void invoke_global_cancel(Client& client) {
    if constexpr (requires { client.reqGlobalCancel(OrderCancel{}); }) {
        client.reqGlobalCancel(OrderCancel{});
    } else {
        client.reqGlobalCancel();
    }
}

std::string tick_type_name(int tick_type) {
    switch (tick_type) {
        case 0: return "BID_SIZE";
        case 1: return "BID";
        case 2: return "ASK";
        case 3: return "ASK_SIZE";
        case 4: return "LAST";
        case 5: return "LAST_SIZE";
        case 6: return "HIGH";
        case 7: return "LOW";
        case 8: return "VOLUME";
        case 9: return "CLOSE";
        case 14: return "OPEN";
        case 45: return "LAST_TIMESTAMP";
        case 66: return "DELAYED_BID";
        case 67: return "DELAYED_ASK";
        case 68: return "DELAYED_LAST";
        case 69: return "DELAYED_BID_SIZE";
        case 70: return "DELAYED_ASK_SIZE";
        case 71: return "DELAYED_LAST_SIZE";
        case 72: return "DELAYED_HIGH";
        case 73: return "DELAYED_LOW";
        case 74: return "DELAYED_VOLUME";
        case 75: return "DELAYED_CLOSE";
        case 76: return "DELAYED_OPEN";
        case 88: return "DELAYED_LAST_TIMESTAMP";
        default: return "TICK_" + std::to_string(tick_type);
    }
}

void apply_tick_price(QuoteSnapshot& q, int field, double price) {
    const auto p = sane_price(price);
    if (!p) return;
    switch (field) {
        case 1:
        case 66: q.bid = *p; break;
        case 2:
        case 67: q.ask = *p; break;
        case 4:
        case 68: q.last = *p; break;
        case 6:
        case 72: q.high = *p; break;
        case 7:
        case 73: q.low = *p; break;
        case 9:
        case 75: q.close = *p; break;
        case 14:
        case 76: q.open = *p; break;
        default: break;
    }
    q.updated_at_ms = now_epoch_ms();
}

void apply_tick_size(QuoteSnapshot& q, int field, double size) {
    if (!std::isfinite(size) || size < 0.0) return;
    switch (field) {
        case 0:
        case 69: q.bid_size = size; break;
        case 3:
        case 70: q.ask_size = size; break;
        case 5:
        case 71: q.last_size = size; break;
        case 8:
        case 74: q.volume = size; break;
        default: break;
    }
    q.updated_at_ms = now_epoch_ms();
}

std::vector<std::string> split_csv(const std::string& input) {
    std::vector<std::string> out;
    std::string_view remaining = input;
    while (!remaining.empty()) {
        const auto comma = remaining.find(',');
        auto token = comma == std::string_view::npos ? remaining : remaining.substr(0, comma);
        const auto first = token.find_first_not_of(" \t\r\n");
        if (first != std::string_view::npos) {
            const auto last = token.find_last_not_of(" \t\r\n");
            out.emplace_back(token.substr(first, last - first + 1));
        }
        if (comma == std::string_view::npos) break;
        remaining.remove_prefix(comma + 1);
    }
    return out;
}

std::string build_historical_request_key(const BarsRequest& req) {
    std::ostringstream out;
    out << req.contract.contract_key() << '|'
        << req.end_date_time << '|'
        << req.duration << '|'
        << req.bar_size << '|'
        << to_upper_ascii(req.what_to_show) << '|'
        << (req.use_rth ? '1' : '0') << '|'
        << req.format_date << '|'
        << (req.keep_up_to_date ? '1' : '0');
    return out.str();
}

bool is_order_rejection_code(int code) {
    return code == 103 || code == 104 || code == 105 || code == 110 ||
           code == 135 || code == 161 || code == 200 || code == 201 ||
           code == 203 || code == 321 || code == 322 || code == 388 ||
           code == 404 || code == 434;
}

class TwsSession final : public DefaultEWrapper {
public:
    TwsSession(
        const Config& config,
        CommandQueue& wake_target,
        WatchState& state,
        EventBus& events,
        RiskEngine& risk,
        PacingTracker& pacing)
        : config_(config),
          signal_(2000),
          client_(this, &signal_),
          wake_target_(wake_target),
          state_(state),
          events_(events),
          risk_(risk),
          pacing_(pacing) {}

    ~TwsSession() override { disconnect(); }

    std::expected<void, std::string> connect(const std::string& host, int port, int client_id) {
        if (!client_.eConnect(host.c_str(), port, client_id, false)) {
            return std::unexpected(
                "failed to connect to IB Gateway at " + host + ":" + std::to_string(port));
        }

        reader_ = std::make_unique<EReader>(&client_, &signal_);
        reader_->start();
        connected_.store(true);

        reader_thread_ = std::jthread([this](std::stop_token stop_token) {
            while (!stop_token.stop_requested() && connected_.load()) {
                signal_.waitForSignal();
                if (stop_token.stop_requested()) break;
                try {
                    reader_->processMsgs();
                } catch (const std::exception& error) {
                    spdlog::error("IBKR reader failed: {}", error.what());
                    break;
                } catch (...) {
                    spdlog::error("IBKR reader failed with an unknown exception");
                    break;
                }
            }

            connected_.store(false);
            request_condition_.notify_all();
            wake_target_.wake();
        });

        std::unique_lock lock(request_mutex_);
        const bool ready = request_condition_.wait_for(lock, request_timeout, [this] {
            return handshake_done_ || !connected_.load();
        });
        if (ready && connected_.load() && handshake_done_) return {};

        std::string error = last_api_error_.empty()
            ? "timed out waiting for IB Gateway handshake"
            : last_api_error_;
        lock.unlock();
        disconnect();
        return std::unexpected(std::move(error));
    }

    void disconnect() {
        connected_.store(false);
        if (reader_thread_.joinable()) {
            reader_thread_.request_stop();
            signal_.issueSignal();
        }
        if (client_.isConnected()) client_.eDisconnect();
        if (reader_thread_.joinable()) reader_thread_.join();
        reader_.reset();
        pacing_.reset_active_streams();
        request_condition_.notify_all();
    }

    [[nodiscard]] bool is_connected() const { return connected_.load(); }
    [[nodiscard]] int server_version() { return client_.EClient::serverVersion(); }
    [[nodiscard]] long next_order_id() const { return next_order_id_.load(); }
    [[nodiscard]] bool has_pending_kill_switch_cancel() const { return kill_switch_cancel_pending_.load(); }

    void sync_pacing_snapshot() {
        const auto pstats = pacing_.stats();
        const auto rstatus = risk_.status();
        state_.modify([&](DaemonSnapshot& s) {
            s.pacing = pstats;
            s.risk = rstatus;
            s.next_order_id = next_order_id_.load();
        });
    }

    void handle_pending_kill_switch_cancel() {
        if (!kill_switch_cancel_pending_.exchange(false)) return;
        if (!connected_.load()) return;

        spdlog::critical("daily drawdown kill-switch triggered: issuing reqGlobalCancel");
        if (config_.trading_enabled()) {
            invoke_global_cancel(client_);
        } else {
            spdlog::warn("kill-switch tripped but trading is disabled; skipping reqGlobalCancel");
        }
        sync_pacing_snapshot();
    }

    // --- Positions ---

    std::expected<std::vector<Position>, std::string> fetch_positions() {
        if (!connected_.load()) return std::unexpected("gateway socket disconnected");
        if (auto p = pacing_.check_and_record_message(); !p) return std::unexpected(p.error());

        {
            std::lock_guard lock(request_mutex_);
            positions_buffer_.clear();
            positions_done_ = false;
            positions_error_.reset();
            positions_request_active_ = true;
        }
        client_.reqPositions();

        std::unique_lock lock(request_mutex_);
        const bool completed = request_condition_.wait_for(lock, request_timeout, [this] {
            return positions_done_ || positions_error_.has_value() || !connected_.load();
        });
        positions_request_active_ = false;

        if (!completed) {
            lock.unlock();
            client_.cancelPositions();
            return std::unexpected("timed out fetching positions");
        }
        if (positions_error_) return std::unexpected(*positions_error_);
        if (!connected_.load()) return std::unexpected("gateway socket disconnected");

        auto positions = std::move(positions_buffer_);
        // Enrich with any existing pnlSingle cache
        for (auto& pos : positions) {
            if (pos.con_id > 0) {
                symbol_by_conid_[pos.con_id] = pos.symbol;
                if (auto it = position_pnl_.find(pos.con_id); it != position_pnl_.end()) {
                    pos.daily_pnl = it->second.daily_pnl;
                    pos.unrealized_pnl = it->second.unrealized_pnl;
                    pos.realized_pnl = it->second.realized_pnl;
                    pos.market_value = it->second.value;
                }
            }
        }
        lock.unlock();

        state_.replace_positions(positions);
        events_.publish("position", nlohmann::json{{"positions", positions}});
        sync_pnl_subscriptions(positions);
        sync_pacing_snapshot();
        return positions;
    }

    // --- Server time ---

    std::expected<std::string, std::string> fetch_server_time() {
        if (!connected_.load()) return std::unexpected("gateway socket disconnected");
        if (auto p = pacing_.check_and_record_message(); !p) return std::unexpected(p.error());

        {
            std::lock_guard lock(request_mutex_);
            server_time_.reset();
            server_time_error_.reset();
            server_time_request_active_ = true;
        }
        client_.reqCurrentTime();

        std::unique_lock lock(request_mutex_);
        const bool completed = request_condition_.wait_for(lock, request_timeout, [this] {
            return server_time_.has_value() || server_time_error_.has_value() || !connected_.load();
        });
        server_time_request_active_ = false;

        if (!completed) return std::unexpected("timed out fetching server time");
        if (server_time_error_) return std::unexpected(*server_time_error_);
        if (!connected_.load()) return std::unexpected("gateway socket disconnected");
        return std::to_string(*server_time_);
    }

    // --- Account summary ---

    std::expected<std::map<std::string, AccountSummary>, std::string> ensure_account_summary(bool force_wait) {
        if (!connected_.load()) return std::unexpected("gateway socket disconnected");

        bool need_core = false;
        bool need_ledger = false;
        int core_id = 0;
        int ledger_id = 0;
        {
            std::lock_guard lock(request_mutex_);
            if (account_summary_req_id_ == 0) {
                account_summary_req_id_ = next_req_id();
                account_summary_done_ = false;
                account_summary_error_.reset();
                need_core = true;
            }
            if (ledger_summary_req_id_ == 0) {
                ledger_summary_req_id_ = next_req_id();
                ledger_summary_done_ = false;
                need_ledger = true;
            }
            core_id = account_summary_req_id_;
            ledger_id = ledger_summary_req_id_;
        }

        if (need_core) {
            if (auto p = pacing_.check_and_record_message(); !p) {
                std::lock_guard lock(request_mutex_);
                account_summary_req_id_ = 0;
                return std::unexpected(p.error());
            }
            client_.reqAccountSummary(core_id, "All", summary_tags);
        }
        if (need_ledger) {
            if (auto p = pacing_.check_and_record_message(); !p) {
                std::lock_guard lock(request_mutex_);
                ledger_summary_req_id_ = 0;
                spdlog::warn("skipping $LEDGER:ALL subscription: {}", p.error());
            } else {
                client_.reqAccountSummary(ledger_id, "All", "$LEDGER:ALL");
            }
        }

        if (force_wait || need_core || need_ledger) {
            std::unique_lock lock(request_mutex_);
            const bool completed = request_condition_.wait_for(lock, request_timeout, [this] {
                const bool core_ready = account_summary_done_ || account_summary_error_.has_value();
                const bool ledger_ready = (ledger_summary_req_id_ == 0) || ledger_summary_done_;
                return (core_ready && ledger_ready) || !connected_.load();
            });
            if (!completed && !account_summary_done_) {
                return std::unexpected("timed out waiting for account summary");
            }
            if (account_summary_error_ && accounts_.empty()) {
                return std::unexpected(*account_summary_error_);
            }
            if (!connected_.load()) return std::unexpected("gateway socket disconnected");
        }

        std::map<std::string, AccountSummary> copy;
        {
            std::lock_guard lock(request_mutex_);
            copy = accounts_;
        }
        sync_pacing_snapshot();
        return copy;
    }

    // --- PnL ---

    std::string resolve_account(const std::string& requested = "") {
        std::lock_guard lock(request_mutex_);
        if (!requested.empty()) return requested;
        if (!config_.default_account.empty()) return config_.default_account;
        if (!managed_accounts_.empty()) return managed_accounts_.front();
        if (!accounts_.empty()) return accounts_.begin()->first;
        return {};
    }

    void sync_pnl_subscriptions(const std::vector<Position>& positions) {
        if (!connected_.load()) return;

        const std::string account = resolve_account();
        if (account.empty()) return;

        int account_pnl_req = 0;
        std::vector<std::pair<int, int>> to_subscribe; // (req_id, con_id)
        std::vector<int> to_cancel;
        {
            std::lock_guard lock(request_mutex_);
            if (!pnl_req_by_account_.contains(account)) {
                account_pnl_req = next_req_id();
                pnl_req_by_account_[account] = account_pnl_req;
                pnl_account_by_req_[account_pnl_req] = account;
            }

            std::unordered_set<int> desired_conids;
            for (const auto& pos : positions) {
                if (pos.con_id <= 0) continue;
                if (!pos.account.empty() && pos.account != account) continue;
                desired_conids.insert(pos.con_id);
                if (!pnl_single_req_by_conid_.contains(pos.con_id)) {
                    const int req_id = next_req_id();
                    pnl_single_req_by_conid_[pos.con_id] = req_id;
                    pnl_single_target_by_req_[req_id] = {account, pos.con_id};
                    to_subscribe.emplace_back(req_id, pos.con_id);
                }
            }

            for (auto it = pnl_single_req_by_conid_.begin(); it != pnl_single_req_by_conid_.end();) {
                if (!desired_conids.contains(it->first)) {
                    to_cancel.push_back(it->second);
                    pnl_single_target_by_req_.erase(it->second);
                    position_pnl_.erase(it->first);
                    it = pnl_single_req_by_conid_.erase(it);
                } else {
                    ++it;
                }
            }
        }

        if (account_pnl_req > 0) {
            if (pacing_.check_and_record_message()) {
                client_.reqPnL(account_pnl_req, account, "");
            } else {
                std::lock_guard lock(request_mutex_);
                pnl_req_by_account_.erase(account);
                pnl_account_by_req_.erase(account_pnl_req);
            }
        }
        for (const int req_id : to_cancel) {
            client_.cancelPnLSingle(req_id);
        }
        for (const auto& [req_id, con_id] : to_subscribe) {
            if (pacing_.check_and_record_message()) {
                client_.reqPnLSingle(req_id, account, "", con_id);
            } else {
                std::lock_guard lock(request_mutex_);
                pnl_single_req_by_conid_.erase(con_id);
                pnl_single_target_by_req_.erase(req_id);
            }
        }
    }

    std::expected<nlohmann::json, std::string> fetch_pnl(const std::string& requested_account, bool force_wait) {
        if (!connected_.load()) return std::unexpected("gateway socket disconnected");

        const std::string account = resolve_account(requested_account);
        if (account.empty()) {
            return std::unexpected("no account discovered yet; set IBKR_ACCOUNT or wait for account sync");
        }

        const auto positions = state_.snapshot().position_list();
        int new_acct_req = 0;
        {
            std::lock_guard lock(request_mutex_);
            if (!pnl_req_by_account_.contains(account)) {
                new_acct_req = next_req_id();
                pnl_req_by_account_[account] = new_acct_req;
                pnl_account_by_req_[new_acct_req] = account;
            }
        }
        if (new_acct_req > 0) {
            if (auto p = pacing_.check_and_record_message(); !p) {
                std::lock_guard lock(request_mutex_);
                pnl_req_by_account_.erase(account);
                pnl_account_by_req_.erase(new_acct_req);
                return std::unexpected(p.error());
            }
            client_.reqPnL(new_acct_req, account, "");
        }
        sync_pnl_subscriptions(positions);

        if (force_wait || new_acct_req > 0) {
            std::unique_lock lock(request_mutex_);
            request_condition_.wait_for(lock, 5s, [this, &account] {
                return account_pnl_.contains(account) || !connected_.load();
            });
            if (!connected_.load()) return std::unexpected("gateway socket disconnected");
        }

        nlohmann::json data;
        {
            std::lock_guard lock(request_mutex_);
            std::vector<PositionPnL> pos_list;
            pos_list.reserve(position_pnl_.size());
            for (const auto& [_, entry] : position_pnl_) {
                if (requested_account.empty() || entry.account == account) {
                    pos_list.push_back(entry);
                }
            }
            data = nlohmann::json{
                {"account", account},
                {"account_pnl", account_pnl_.contains(account) ? nlohmann::json(account_pnl_.at(account)) : nlohmann::json(nullptr)},
                {"positions", pos_list},
                {"kill_switch_tripped", risk_.is_kill_switch_tripped()},
            };
        }
        sync_pacing_snapshot();
        return data;
    }

    // --- Contract resolution ---

    std::expected<std::vector<ResolvedContract>, std::string> fetch_contract_details(const ContractSpec& spec) {
        if (!connected_.load()) return std::unexpected("gateway socket disconnected");
        if (spec.con_id <= 0 && spec.symbol.empty()) {
            return std::unexpected("contract requires either symbol or con_id");
        }
        if (auto p = pacing_.check_and_record_message(); !p) return std::unexpected(p.error());

        const int req_id = next_req_id();
        auto pending = std::make_shared<PendingContractDetails>();
        {
            std::lock_guard lock(request_mutex_);
            pending_contracts_[req_id] = pending;
        }
        client_.reqContractDetails(req_id, to_tws_contract(spec));

        std::unique_lock lock(request_mutex_);
        const bool completed = request_condition_.wait_for(lock, request_timeout, [&] {
            return pending->done || pending->error.has_value() || !connected_.load();
        });
        pending_contracts_.erase(req_id);

        if (!completed) return std::unexpected("timed out resolving contract details");
        if (pending->error) return std::unexpected(*pending->error);
        if (!connected_.load()) return std::unexpected("gateway socket disconnected");

        for (const auto& rc : pending->results) {
            if (rc.contract.con_id > 0) {
                symbol_by_conid_[rc.contract.con_id] = rc.contract.symbol;
            }
        }
        sync_pacing_snapshot();
        return std::move(pending->results);
    }

    // --- Market data & tick-by-tick ---

    std::expected<nlohmann::json, std::string> handle_quote(const QuoteRequest& req) {
        if (!connected_.load()) return std::unexpected("gateway socket disconnected");

        if (req.unsubscribe) {
            if (req.req_id <= 0) return std::unexpected("unsubscribe requires positive req_id");
            bool cancelled = false;
            bool was_tbt = false;
            {
                std::lock_guard lock(request_mutex_);
                if (active_mkt_data_.erase(req.req_id) > 0) {
                    cancelled = true;
                } else if (active_tbt_.erase(req.req_id) > 0) {
                    cancelled = true;
                    was_tbt = true;
                }
            }
            if (!cancelled) {
                return std::unexpected("unknown quote subscription req_id: " + std::to_string(req.req_id));
            }
            if (was_tbt) {
                client_.cancelTickByTickData(req.req_id);
                pacing_.release_tick_by_tick_line(req.req_id);
            } else {
                client_.cancelMktData(req.req_id);
                pacing_.release_mkt_data_line(req.req_id);
            }
            sync_pacing_snapshot();
            return nlohmann::json{{"req_id", req.req_id}, {"unsubscribed", true}};
        }

        if (req.contract.con_id <= 0 && req.contract.symbol.empty()) {
            return std::unexpected("quote requires either symbol or con_id");
        }

        // Tick-by-tick streaming mode
        if (!req.tick_by_tick.empty()) {
            if (req.tick_by_tick != "Last" && req.tick_by_tick != "AllLast" &&
                req.tick_by_tick != "BidAsk" && req.tick_by_tick != "MidPoint") {
                return std::unexpected(
                    "invalid tick_by_tick type (expected Last, AllLast, BidAsk, or MidPoint): " +
                    req.tick_by_tick);
            }
            if (req.number_of_ticks < 0 || req.number_of_ticks > 1000) {
                return std::unexpected("number_of_ticks must be in 0..1000");
            }
            const int req_id = next_req_id();
            if (auto p = pacing_.acquire_tick_by_tick_line(req_id); !p) {
                return std::unexpected(p.error());
            }
            {
                std::lock_guard lock(request_mutex_);
                QuoteSnapshot snap;
                snap.req_id = req_id;
                snap.symbol = req.contract.normalized_symbol();
                snap.con_id = req.contract.con_id;
                snap.sec_type = req.contract.sec_type;
                snap.currency = req.contract.currency;
                active_tbt_[req_id] = snap;
            }
            client_.reqTickByTickData(
                req_id,
                to_tws_contract(req.contract),
                req.tick_by_tick,
                req.number_of_ticks,
                req.ignore_size);
            sync_pacing_snapshot();
            return nlohmann::json{
                {"req_id", req_id},
                {"streaming", true},
                {"mode", "tick_by_tick"},
                {"tick_type", req.tick_by_tick},
                {"symbol", req.contract.normalized_symbol()},
            };
        }

        // Streaming L1 reqMktData
        if (req.stream) {
            const int req_id = next_req_id();
            if (auto p = pacing_.acquire_mkt_data_line(req_id); !p) {
                return std::unexpected(p.error());
            }
            {
                std::lock_guard lock(request_mutex_);
                QuoteSnapshot snap;
                snap.req_id = req_id;
                snap.symbol = req.contract.normalized_symbol();
                snap.con_id = req.contract.con_id;
                snap.sec_type = req.contract.sec_type;
                snap.currency = req.contract.currency;
                active_mkt_data_[req_id] = snap;
            }
            client_.reqMktData(
                req_id,
                to_tws_contract(req.contract),
                req.generic_ticks,
                false,
                false,
                TagValueListSPtr());
            sync_pacing_snapshot();
            return nlohmann::json{
                {"req_id", req_id},
                {"streaming", true},
                {"mode", "mkt_data"},
                {"symbol", req.contract.normalized_symbol()},
            };
        }

        // Snapshot L1 reqMktData (note: IBKR forbids genericTickList with snapshot=true)
        auto snapshot = fetch_quote_snapshot(req.contract, req.regulatory_snapshot);
        if (!snapshot) return std::unexpected(snapshot.error());
        return nlohmann::json(*snapshot);
    }

    std::expected<QuoteSnapshot, std::string> fetch_quote_snapshot(
        const ContractSpec& contract,
        bool regulatory_snapshot = false) {
        if (!connected_.load()) return std::unexpected("gateway socket disconnected");
        if (auto p = pacing_.check_and_record_message(); !p) return std::unexpected(p.error());

        const int req_id = next_req_id();
        auto pending = std::make_shared<PendingQuote>();
        pending->quote.req_id = req_id;
        pending->quote.symbol = contract.normalized_symbol();
        pending->quote.con_id = contract.con_id;
        pending->quote.sec_type = contract.sec_type;
        pending->quote.currency = contract.currency;
        {
            std::lock_guard lock(request_mutex_);
            pending_quotes_[req_id] = pending;
        }

        client_.reqMktData(
            req_id,
            to_tws_contract(contract),
            "",
            !regulatory_snapshot,
            regulatory_snapshot,
            TagValueListSPtr());

        std::unique_lock lock(request_mutex_);
        const bool completed = request_condition_.wait_for(lock, quote_snapshot_timeout, [&] {
            return pending->done || pending->error.has_value() || !connected_.load();
        });
        pending_quotes_.erase(req_id);

        if (!completed) {
            lock.unlock();
            client_.cancelMktData(req_id);
            return std::unexpected("timed out waiting for quote snapshot");
        }
        if (pending->error) return std::unexpected(*pending->error);
        if (!connected_.load()) return std::unexpected("gateway socket disconnected");

        const QuoteSnapshot result = pending->quote;
        latest_quotes_by_symbol_[result.symbol] = result;
        if (result.con_id > 0) latest_quotes_by_conid_[result.con_id] = result;
        lock.unlock();

        state_.modify([&](DaemonSnapshot& s) {
            s.quotes[result.req_id] = result;
        });
        sync_pacing_snapshot();
        return result;
    }

    // --- Historical OHLCV bars ---

    std::expected<BarsResponse, std::string> handle_bars(const BarsRequest& req) {
        if (!connected_.load()) return std::unexpected("gateway socket disconnected");

        if (req.unsubscribe) {
            if (req.req_id <= 0) return std::unexpected("unsubscribe requires positive req_id");
            bool found = false;
            {
                std::lock_guard lock(request_mutex_);
                found = active_bar_streams_.erase(req.req_id) > 0;
            }
            if (!found) {
                return std::unexpected("unknown bar stream req_id: " + std::to_string(req.req_id));
            }
            client_.cancelHistoricalData(req.req_id);
            pacing_.unregister_bar_stream(req.req_id);
            sync_pacing_snapshot();
            return BarsResponse{
                .req_id = req.req_id,
                .streaming = false,
                .contract = {},
                .start_date = {},
                .end_date = {},
                .bars = {},
            };
        }

        if (req.contract.con_id <= 0 && req.contract.symbol.empty()) {
            return std::unexpected("bars requires either symbol or con_id");
        }
        if (req.keep_up_to_date && !req.end_date_time.empty()) {
            return std::unexpected("keep_up_to_date requires empty end_date_time");
        }

        const std::string request_key = build_historical_request_key(req);
        const std::string contract_key = req.contract.contract_key();
        if (auto p = pacing_.check_and_record_historical(request_key, contract_key); !p) {
            return std::unexpected(p.error());
        }

        const int req_id = next_req_id();
        auto pending = std::make_shared<PendingBars>();
        pending->response.req_id = req_id;
        pending->response.streaming = req.keep_up_to_date;
        pending->response.contract = req.contract;
        {
            std::lock_guard lock(request_mutex_);
            pending_bars_[req_id] = pending;
            if (req.keep_up_to_date) {
                active_bar_streams_[req_id] = req.contract;
            }
        }

        client_.reqHistoricalData(
            req_id,
            to_tws_contract(req.contract),
            req.end_date_time,
            req.duration,
            req.bar_size,
            req.what_to_show,
            req.use_rth ? 1 : 0,
            req.format_date,
            req.keep_up_to_date,
            TagValueListSPtr());

        std::unique_lock lock(request_mutex_);
        const bool completed = request_condition_.wait_for(lock, request_timeout, [&] {
            return pending->done || pending->error.has_value() || !connected_.load();
        });
        pending_bars_.erase(req_id);

        if (!completed || pending->error || !connected_.load()) {
            if (req.keep_up_to_date) {
                active_bar_streams_.erase(req_id);
            }
            lock.unlock();
            client_.cancelHistoricalData(req_id);
            if (!completed) return std::unexpected("timed out waiting for historical bars");
            if (pending->error) return std::unexpected(*pending->error);
            return std::unexpected("gateway socket disconnected");
        }

        if (req.keep_up_to_date) {
            pacing_.register_bar_stream(req_id);
        }
        auto response = std::move(pending->response);
        lock.unlock();

        sync_pacing_snapshot();
        return response;
    }

    // --- Order lifecycle ---

    std::expected<PlaceOrderResult, std::string> place_order(const OrderRequest& raw_req) {
        if (!connected_.load()) return std::unexpected("gateway socket disconnected");
        if (auto gate = risk_.check_trading_enabled(); !gate) return std::unexpected(gate.error());

        OrderRequest req = raw_req;
        if (req.account.empty()) {
            req.account = resolve_account();
        }

        // Gather cached quote price (and fetch live snapshot for MKT/STP orders if missing)
        std::optional<double> ref_price = lookup_cached_reference_price(req.contract, req.action);
        if (!ref_price && (req.order_type == "MKT" || req.order_type == "STP") &&
            !req.contract.normalized_symbol().empty()) {
            if (auto snap = fetch_quote_snapshot(req.contract, false); snap) {
                ref_price = snap->reference_price(req.action);
            }
        }

        const auto snap = state_.snapshot();
        if (auto risk_ok = risk_.check_and_reserve(req, ref_price, snap.position_list(), snap.open_orders); !risk_ok) {
            events_.publish("risk", nlohmann::json{
                {"type", "order_rejected"},
                {"client_order_id", req.client_order_id},
                {"symbol", req.contract.normalized_symbol()},
                {"reason", risk_ok.error()},
            });
            sync_pacing_snapshot();
            return std::unexpected(risk_ok.error());
        }

        if (!handshake_done_ || next_order_id_.load() <= 0) {
            risk_.release_reservation(req);
            return std::unexpected("nextValidId not received yet from IB Gateway");
        }

        const int leg_count = 1 + (req.take_profit_price ? 1 : 0) + (req.stop_loss_price ? 1 : 0);
        // Check outbound message budget (one check per leg)
        for (int i = 0; i < leg_count; ++i) {
            if (auto p = pacing_.check_and_record_message(); !p) {
                risk_.release_reservation(req);
                return std::unexpected(p.error());
            }
        }

        const long parent_id = next_order_id_.fetch_add(leg_count);
        const Contract tws_contract = to_tws_contract(req.contract);
        const std::string exit_action = (req.action == "BUY") ? "SELL" : "BUY";

        std::vector<std::pair<Order, bool>> legs; // (Order, is_exit_leg)
        legs.reserve(leg_count);

        Order parent;
        parent.orderId = static_cast<int>(parent_id);
        parent.clientId = config_.client_id;
        parent.action = req.action;
        parent.orderType = req.order_type;
        parent.totalQuantity = DecimalFunctions::doubleToDecimal(req.quantity);
        if (req.limit_price) parent.lmtPrice = *req.limit_price;
        if (req.stop_price) parent.auxPrice = *req.stop_price;
        parent.tif = req.tif;
        parent.outsideRth = req.outside_rth;
        parent.account = req.account;
        parent.orderRef = req.client_order_id;
        parent.transmit = (leg_count == 1);
        legs.emplace_back(std::move(parent), false);

        long next_child_id = parent_id + 1;
        std::optional<long> tp_order_id;
        std::optional<long> sl_order_id;

        if (req.take_profit_price) {
            Order tp;
            tp.orderId = static_cast<int>(next_child_id);
            tp.clientId = config_.client_id;
            tp.parentId = static_cast<int>(parent_id);
            tp.action = exit_action;
            tp.orderType = "LMT";
            tp.totalQuantity = DecimalFunctions::doubleToDecimal(req.quantity);
            tp.lmtPrice = *req.take_profit_price;
            tp.tif = req.child_tif;
            tp.outsideRth = req.outside_rth;
            tp.account = req.account;
            tp.orderRef = req.client_order_id + ":tp";
            tp.transmit = !req.stop_loss_price.has_value();
            tp_order_id = next_child_id++;
            legs.emplace_back(std::move(tp), true);
        }

        if (req.stop_loss_price) {
            Order sl;
            sl.orderId = static_cast<int>(next_child_id);
            sl.clientId = config_.client_id;
            sl.parentId = static_cast<int>(parent_id);
            sl.action = exit_action;
            sl.orderType = req.stop_loss_limit_price ? "STP LMT" : "STP";
            sl.totalQuantity = DecimalFunctions::doubleToDecimal(req.quantity);
            sl.auxPrice = *req.stop_loss_price;
            if (req.stop_loss_limit_price) sl.lmtPrice = *req.stop_loss_limit_price;
            sl.tif = req.child_tif;
            sl.outsideRth = req.outside_rth;
            sl.account = req.account;
            sl.orderRef = req.client_order_id + ":sl";
            sl.transmit = true;
            sl_order_id = next_child_id++;
            legs.emplace_back(std::move(sl), true);
        }

        if (!connected_.load()) {
            risk_.release_reservation(req);
            return std::unexpected("gateway socket disconnected");
        }

        std::vector<OrderRecord> created_records;
        created_records.reserve(legs.size());
        const int64_t ts = now_epoch_ms();

        for (const auto& [order, is_exit] : legs) {
            OrderRecord rec{
                .order_id = static_cast<long>(order.orderId),
                .perm_id = 0,
                .parent_id = static_cast<long>(order.parentId),
                .client_id = config_.client_id,
                .client_order_id = order.orderRef,
                .account = order.account,
                .contract = req.contract,
                .action = order.action,
                .order_type = order.orderType,
                .total_quantity = req.quantity,
                .limit_price = (order.orderType == "LMT" || order.orderType == "STP LMT")
                    ? sane_price(order.lmtPrice) : std::nullopt,
                .stop_price = (order.orderType == "STP" || order.orderType == "STP LMT")
                    ? sane_price(order.auxPrice) : std::nullopt,
                .tif = order.tif,
                .status = "PendingSubmit",
                .filled = 0.0,
                .remaining = req.quantity,
                .why_held = {},
                .warning_text = {},
                .is_bracket_exit_leg = is_exit,
                .updated_at_ms = ts,
            };
            {
                std::lock_guard lock(request_mutex_);
                orders_[rec.order_id] = rec;
            }
            created_records.push_back(rec);
        }

        state_.modify([&](DaemonSnapshot& s) {
            for (const auto& rec : created_records) {
                s.open_orders[rec.order_id] = rec;
            }
            s.next_order_id = next_order_id_.load();
        });

        for (const auto& [order, _] : legs) {
            client_.placeOrder(order.orderId, tws_contract, order);
        }
        for (const auto& rec : created_records) {
            events_.publish("order_status", nlohmann::json(rec), rec.contract.normalized_symbol());
        }
        sync_pacing_snapshot();

        return PlaceOrderResult{
            .order_id = parent_id,
            .take_profit_order_id = tp_order_id,
            .stop_loss_order_id = sl_order_id,
            .client_order_id = req.client_order_id,
            .status = "PendingSubmit",
            .orders = std::move(created_records),
        };
    }

    std::expected<CancelOrderResult, std::string> cancel_order(long order_id) {
        if (!connected_.load()) return std::unexpected("gateway socket disconnected");
        if (auto gate = risk_.check_trading_enabled(); !gate) return std::unexpected(gate.error());
        if (order_id <= 0) return std::unexpected("order_id must be positive");
        if (auto p = pacing_.check_and_record_message(); !p) return std::unexpected(p.error());

        invoke_cancel_order(client_, static_cast<int>(order_id));
        sync_pacing_snapshot();
        return CancelOrderResult{.order_id = order_id, .status = "CancelRequested"};
    }

    std::expected<nlohmann::json, std::string> global_cancel() {
        if (!connected_.load()) return std::unexpected("gateway socket disconnected");
        if (auto gate = risk_.check_trading_enabled(); !gate) return std::unexpected(gate.error());
        if (auto p = pacing_.check_and_record_message(); !p) return std::unexpected(p.error());

        invoke_global_cancel(client_);
        events_.publish("risk", nlohmann::json{{"type", "global_cancel_requested"}});
        sync_pacing_snapshot();
        return nlohmann::json{{"status", "GlobalCancelRequested"}};
    }

    std::expected<std::vector<OrderRecord>, std::string> fetch_open_orders(bool all) {
        if (!connected_.load()) return std::unexpected("gateway socket disconnected");
        if (auto p = pacing_.check_and_record_message(); !p) return std::unexpected(p.error());

        {
            std::lock_guard lock(request_mutex_);
            open_orders_done_ = false;
            open_orders_active_ = true;
            open_orders_buffer_.clear();
        }
        if (all) {
            client_.reqAllOpenOrders();
        } else {
            client_.reqOpenOrders();
        }

        std::unique_lock lock(request_mutex_);
        const bool completed = request_condition_.wait_for(lock, request_timeout, [this] {
            return open_orders_done_ || !connected_.load();
        });
        open_orders_active_ = false;

        if (!completed) return std::unexpected("timed out fetching open orders");
        if (!connected_.load()) return std::unexpected("gateway socket disconnected");

        auto result = std::move(open_orders_buffer_);
        lock.unlock();

        state_.modify([&](DaemonSnapshot& s) {
            for (const auto& rec : result) {
                s.open_orders[rec.order_id] = rec;
            }
        });
        sync_pacing_snapshot();
        return result;
    }

    std::expected<std::vector<ExecutionRecord>, std::string> fetch_executions(const ExecutionsFilter& filter) {
        if (!connected_.load()) return std::unexpected("gateway socket disconnected");
        if (auto p = pacing_.check_and_record_message(); !p) return std::unexpected(p.error());

        ExecutionFilter tws_filter;
        tws_filter.m_clientId = filter.client_id;
        tws_filter.m_acctCode = filter.account;
        tws_filter.m_time = filter.time;
        tws_filter.m_symbol = to_upper_ascii(filter.symbol);
        tws_filter.m_secType = to_upper_ascii(filter.sec_type);
        tws_filter.m_exchange = to_upper_ascii(filter.exchange);
        tws_filter.m_side = to_upper_ascii(filter.side);

        const int req_id = next_req_id();
        auto pending = std::make_shared<PendingExecutions>();
        {
            std::lock_guard lock(request_mutex_);
            pending_executions_[req_id] = pending;
        }
        client_.reqExecutions(req_id, tws_filter);

        std::unique_lock lock(request_mutex_);
        const bool completed = request_condition_.wait_for(lock, request_timeout, [&] {
            return pending->done || pending->error.has_value() || !connected_.load();
        });
        pending_executions_.erase(req_id);

        if (!completed) return std::unexpected("timed out fetching executions");
        if (pending->error) return std::unexpected(*pending->error);
        if (!connected_.load()) return std::unexpected("gateway socket disconnected");

        // Enrich with latest commission data stored in executions_
        std::vector<ExecutionRecord> result;
        result.reserve(pending->results.size());
        for (auto& rec : pending->results) {
            if (auto it = executions_.find(rec.exec_id); it != executions_.end()) {
                result.push_back(it->second);
            } else {
                result.push_back(std::move(rec));
            }
        }
        lock.unlock();

        sync_pacing_snapshot();
        return result;
    }

    // --- EWrapper callbacks (run on reader thread) ---

    void nextValidId(int order_id) override {
        long incoming = static_cast<long>(order_id);
        long current = next_order_id_.load(std::memory_order_relaxed);
        while (incoming > current &&
               !next_order_id_.compare_exchange_weak(current, incoming, std::memory_order_relaxed)) {}

        {
            std::lock_guard lock(request_mutex_);
            handshake_done_ = true;
        }
        state_.modify([&](DaemonSnapshot& s) {
            s.next_order_id = next_order_id_.load();
        });
        request_condition_.notify_all();
    }

    void managedAccounts(const std::string& accounts_list) override {
        auto accounts = split_csv(accounts_list);
        std::string default_acct;
        {
            std::lock_guard lock(request_mutex_);
            managed_accounts_ = std::move(accounts);
            default_acct = !config_.default_account.empty()
                ? config_.default_account
                : (!managed_accounts_.empty() ? managed_accounts_.front() : "");
        }
        state_.modify([&](DaemonSnapshot& s) {
            if (!default_acct.empty()) s.default_account = default_acct;
        });
    }

    void position(
        const std::string& account,
        const Contract& contract,
        Decimal position,
        double average_cost) override {
        const int con_id = static_cast<int>(contract.conId);
        std::lock_guard lock(request_mutex_);
        if (con_id > 0) symbol_by_conid_[con_id] = to_upper_ascii(contract.symbol);
        const auto pos_rec = Position{
            .account = account,
            .con_id = con_id,
            .symbol = to_upper_ascii(contract.symbol),
            .sec_type = to_upper_ascii(contract.secType),
            .exchange = to_upper_ascii(contract.exchange.empty() ? contract.primaryExchange : contract.exchange),
            .currency = to_upper_ascii(contract.currency),
            .position = decimal_to_double_safe(position),
            .avg_cost = sane_double(average_cost).value_or(0.0),
            .market_value = std::nullopt,
            .daily_pnl = std::nullopt,
            .unrealized_pnl = std::nullopt,
            .realized_pnl = std::nullopt,
        };
        positions_buffer_.push_back(pos_rec);
        state_.upsert_position(pos_rec);
    }

    void positionEnd() override {
        {
            std::lock_guard lock(request_mutex_);
            positions_done_ = true;
        }
        request_condition_.notify_all();
    }

    void currentTime(long long time) override {
        {
            std::lock_guard lock(request_mutex_);
            server_time_ = time;
        }
        request_condition_.notify_all();
    }

    void accountSummary(
        int req_id,
        const std::string& account,
        const std::string& tag,
        const std::string& value,
        const std::string& currency) override {
        AccountSummary updated;
        std::optional<double> net_liq_update;
        {
            std::lock_guard lock(request_mutex_);
            if (req_id != account_summary_req_id_ && req_id != ledger_summary_req_id_) return;
            auto& acct = accounts_[account];
            acct.account = account;
            acct.updated_at_ms = now_epoch_ms();

            const auto num = parse_account_number(value);
            if (!currency.empty() && currency != "BASE" && acct.base_currency.empty() && tag == "NetLiquidation") {
                acct.base_currency = currency;
            }
            if (num) {
                if (tag == "NetLiquidation") {
                    acct.net_liquidation = *num;
                    net_liq_update = *num;
                } else if (tag == "BuyingPower") {
                    acct.buying_power = *num;
                } else if (tag == "AvailableFunds") {
                    acct.available_funds = *num;
                } else if (tag == "InitMarginReq") {
                    acct.init_margin_req = *num;
                } else if (tag == "MaintMarginReq") {
                    acct.maint_margin_req = *num;
                } else if (tag == "ExcessLiquidity") {
                    acct.excess_liquidity = *num;
                } else if (tag == "GrossPositionValue") {
                    acct.gross_position_value = *num;
                } else if (tag == "TotalCashValue") {
                    if (currency.empty() || currency == "BASE") {
                        acct.total_cash_value = *num;
                    } else {
                        acct.cash_by_currency[currency] = *num;
                        if (!acct.total_cash_value) acct.total_cash_value = *num;
                    }
                } else if (tag == "CashBalance" || tag == "TotalCashBalance") {
                    if (!currency.empty() && currency != "BASE") {
                        acct.cash_by_currency[currency] = *num;
                    } else if (!acct.total_cash_value) {
                        acct.total_cash_value = *num;
                    }
                }
            }
            updated = acct;
        }

        if (net_liq_update) {
            risk_.update_net_liquidation(*net_liq_update);
        }
        state_.modify([&](DaemonSnapshot& s) {
            s.accounts[account] = updated;
        });
        events_.publish("account", nlohmann::json(updated));
    }

    void accountSummaryEnd(int req_id) override {
        {
            std::lock_guard lock(request_mutex_);
            if (req_id == account_summary_req_id_) account_summary_done_ = true;
            if (req_id == ledger_summary_req_id_) ledger_summary_done_ = true;
        }
        request_condition_.notify_all();
    }

    void pnl(int req_id, double daily_pnl, double unrealized_pnl, double realized_pnl) override {
        AccountPnL entry;
        std::optional<double> net_liq;
        {
            std::lock_guard lock(request_mutex_);
            const auto it = pnl_account_by_req_.find(req_id);
            if (it == pnl_account_by_req_.end()) return;
            entry.account = it->second;
            entry.daily_pnl = sane_double(daily_pnl);
            entry.unrealized_pnl = sane_double(unrealized_pnl);
            entry.realized_pnl = sane_double(realized_pnl);
            entry.updated_at_ms = now_epoch_ms();
            account_pnl_[entry.account] = entry;
            if (auto ait = accounts_.find(entry.account); ait != accounts_.end()) {
                net_liq = ait->second.net_liquidation;
            }
        }

        bool tripped_now = false;
        if (entry.daily_pnl) {
            tripped_now = risk_.evaluate_pnl(*entry.daily_pnl, net_liq);
        }
        if (tripped_now) {
            kill_switch_cancel_pending_.store(true);
            wake_target_.wake();
            const auto rs = risk_.status();
            state_.modify([&](DaemonSnapshot& s) {
                s.account_pnl[entry.account] = entry;
                s.risk = rs;
            });
            events_.publish("risk", nlohmann::json{
                {"type", "kill_switch_tripped"},
                {"account", entry.account},
                {"daily_pnl", *entry.daily_pnl},
                {"reason", rs.kill_switch_reason},
            });
        } else {
            state_.modify([&](DaemonSnapshot& s) {
                s.account_pnl[entry.account] = entry;
            });
        }

        events_.publish("pnl", nlohmann::json{{"type", "account"}, {"pnl", entry}});
        request_condition_.notify_all();
    }

    void pnlSingle(
        int req_id,
        Decimal pos,
        double daily_pnl,
        double unrealized_pnl,
        double realized_pnl,
        double value) override {
        PositionPnL entry;
        std::string symbol;
        {
            std::lock_guard lock(request_mutex_);
            const auto it = pnl_single_target_by_req_.find(req_id);
            if (it == pnl_single_target_by_req_.end()) return;
            entry.account = it->second.first;
            entry.con_id = it->second.second;
            if (auto sit = symbol_by_conid_.find(entry.con_id); sit != symbol_by_conid_.end()) {
                entry.symbol = sit->second;
            }
            symbol = entry.symbol;
            entry.position = decimal_to_double_safe(pos);
            entry.daily_pnl = sane_double(daily_pnl);
            entry.unrealized_pnl = sane_double(unrealized_pnl);
            entry.realized_pnl = sane_double(realized_pnl);
            entry.value = sane_double(value);
            entry.updated_at_ms = now_epoch_ms();
            position_pnl_[entry.con_id] = entry;
        }

        state_.modify([&](DaemonSnapshot& s) {
            s.position_pnl[entry.con_id] = entry;
            for (auto& [_, p] : s.positions) {
                if (p.con_id == entry.con_id && (p.account.empty() || p.account == entry.account)) {
                    p.daily_pnl = entry.daily_pnl;
                    p.unrealized_pnl = entry.unrealized_pnl;
                    p.realized_pnl = entry.realized_pnl;
                    p.market_value = entry.value;
                }
            }
        });
        events_.publish("pnl", nlohmann::json{{"type", "position"}, {"pnl", entry}}, symbol);
    }

    void contractDetails(int req_id, const ContractDetails& details) override {
        std::lock_guard lock(request_mutex_);
        const auto it = pending_contracts_.find(req_id);
        if (it == pending_contracts_.end()) return;
        it->second->results.push_back(ResolvedContract{
            .contract = from_tws_contract(details.contract),
            .market_name = details.marketName,
            .long_name = details.longName,
            .min_tick = details.minTick,
            .order_types = details.orderTypes,
            .valid_exchanges = details.validExchanges,
            .industry = details.industry,
            .category = details.category,
            .subcategory = details.subcategory,
            .time_zone_id = details.timeZoneId,
            .trading_hours = details.tradingHours,
            .liquid_hours = details.liquidHours,
            .under_con_id = details.underConId,
            .price_magnifier = static_cast<int>(details.priceMagnifier),
        });
    }

    void contractDetailsEnd(int req_id) override {
        {
            std::lock_guard lock(request_mutex_);
            if (auto it = pending_contracts_.find(req_id); it != pending_contracts_.end()) {
                it->second->done = true;
            }
        }
        request_condition_.notify_all();
    }

    void tickPrice(int ticker_id, TickType field, double price, const TickAttrib&) override {
        QuoteSnapshot updated;
        bool is_stream = false;
        {
            std::lock_guard lock(request_mutex_);
            if (auto it = pending_quotes_.find(static_cast<int>(ticker_id)); it != pending_quotes_.end()) {
                apply_tick_price(it->second->quote, static_cast<int>(field), price);
            }
            if (auto it = active_mkt_data_.find(static_cast<int>(ticker_id)); it != active_mkt_data_.end()) {
                apply_tick_price(it->second, static_cast<int>(field), price);
                updated = it->second;
                latest_quotes_by_symbol_[updated.symbol] = updated;
                if (updated.con_id > 0) latest_quotes_by_conid_[updated.con_id] = updated;
                is_stream = true;
            }
        }
        if (is_stream) {
            state_.modify([&](DaemonSnapshot& s) { s.quotes[updated.req_id] = updated; });
            events_.publish("tick", nlohmann::json{
                {"source", "mkt_data"},
                {"req_id", updated.req_id},
                {"symbol", updated.symbol},
                {"con_id", updated.con_id},
                {"field", tick_type_name(static_cast<int>(field))},
                {"price", sane_price(price).has_value() ? nlohmann::json(*sane_price(price)) : nlohmann::json(nullptr)},
                {"quote", updated},
            }, updated.symbol);
        }
    }

    void tickSize(int ticker_id, TickType field, Decimal size) override {
        const double sz = decimal_to_double_safe(size);
        QuoteSnapshot updated;
        bool is_stream = false;
        {
            std::lock_guard lock(request_mutex_);
            if (auto it = pending_quotes_.find(static_cast<int>(ticker_id)); it != pending_quotes_.end()) {
                apply_tick_size(it->second->quote, static_cast<int>(field), sz);
            }
            if (auto it = active_mkt_data_.find(static_cast<int>(ticker_id)); it != active_mkt_data_.end()) {
                apply_tick_size(it->second, static_cast<int>(field), sz);
                updated = it->second;
                is_stream = true;
            }
        }
        if (is_stream) {
            state_.modify([&](DaemonSnapshot& s) { s.quotes[updated.req_id] = updated; });
            events_.publish("tick", nlohmann::json{
                {"source", "mkt_data"},
                {"req_id", updated.req_id},
                {"symbol", updated.symbol},
                {"con_id", updated.con_id},
                {"field", tick_type_name(static_cast<int>(field))},
                {"size", sz},
                {"quote", updated},
            }, updated.symbol);
        }
    }

    void tickString(int ticker_id, TickType tick_type, const std::string& value) override {
        QuoteSnapshot updated;
        bool is_stream = false;
        {
            std::lock_guard lock(request_mutex_);
            if (tick_type == 45 || tick_type == 88) {
                if (auto it = pending_quotes_.find(static_cast<int>(ticker_id)); it != pending_quotes_.end()) {
                    it->second->quote.last_timestamp = value;
                }
            }
            if (auto it = active_mkt_data_.find(static_cast<int>(ticker_id)); it != active_mkt_data_.end()) {
                if (tick_type == 45 || tick_type == 88) {
                    it->second.last_timestamp = value;
                }
                updated = it->second;
                is_stream = true;
            }
        }
        if (is_stream) {
            if (tick_type == 45 || tick_type == 88) {
                state_.modify([&](DaemonSnapshot& s) { s.quotes[updated.req_id] = updated; });
            }
            events_.publish("tick", nlohmann::json{
                {"source", "mkt_data"},
                {"req_id", updated.req_id},
                {"symbol", updated.symbol},
                {"con_id", updated.con_id},
                {"field", tick_type_name(static_cast<int>(tick_type))},
                {"value", value},
            }, updated.symbol);
        }
    }

    void tickSnapshotEnd(int req_id) override {
        {
            std::lock_guard lock(request_mutex_);
            if (auto it = pending_quotes_.find(req_id); it != pending_quotes_.end()) {
                it->second->done = true;
            }
        }
        request_condition_.notify_all();
    }

    void tickByTickAllLast(
        int req_id,
        int tick_type,
        long long time,
        double price,
        Decimal size,
        const TickAttribLast&,
        const std::string& exchange,
        const std::string& special_conditions) override {
        const double sz = decimal_to_double_safe(size);
        std::string symbol;
        int con_id = 0;
        QuoteSnapshot updated;
        bool found = false;
        {
            std::lock_guard lock(request_mutex_);
            if (auto it = active_tbt_.find(req_id); it != active_tbt_.end()) {
                if (auto p = sane_price(price)) it->second.last = *p;
                it->second.last_size = sz;
                it->second.updated_at_ms = now_epoch_ms();
                symbol = it->second.symbol;
                con_id = it->second.con_id;
                updated = it->second;
                latest_quotes_by_symbol_[symbol] = updated;
                if (con_id > 0) latest_quotes_by_conid_[con_id] = updated;
                found = true;
            }
        }
        if (!found) return;
        state_.modify([&](DaemonSnapshot& s) { s.quotes[req_id] = updated; });
        events_.publish("tick", nlohmann::json{
            {"source", tick_type == 1 ? "tick_by_tick_last" : "tick_by_tick_all_last"},
            {"req_id", req_id},
            {"symbol", symbol},
            {"con_id", con_id},
            {"time", static_cast<int64_t>(time)},
            {"price", price},
            {"size", sz},
            {"exchange", exchange},
            {"special_conditions", special_conditions},
        }, symbol);
    }

    void tickByTickBidAsk(
        int req_id,
        long long time,
        double bid_price,
        double ask_price,
        Decimal bid_size,
        Decimal ask_size,
        const TickAttribBidAsk&) override {
        const double bsz = decimal_to_double_safe(bid_size);
        const double asz = decimal_to_double_safe(ask_size);
        std::string symbol;
        int con_id = 0;
        QuoteSnapshot updated;
        bool found = false;
        {
            std::lock_guard lock(request_mutex_);
            if (auto it = active_tbt_.find(req_id); it != active_tbt_.end()) {
                if (auto b = sane_price(bid_price)) it->second.bid = *b;
                if (auto a = sane_price(ask_price)) it->second.ask = *a;
                it->second.bid_size = bsz;
                it->second.ask_size = asz;
                it->second.updated_at_ms = now_epoch_ms();
                symbol = it->second.symbol;
                con_id = it->second.con_id;
                updated = it->second;
                latest_quotes_by_symbol_[symbol] = updated;
                if (con_id > 0) latest_quotes_by_conid_[con_id] = updated;
                found = true;
            }
        }
        if (!found) return;
        state_.modify([&](DaemonSnapshot& s) { s.quotes[req_id] = updated; });
        events_.publish("tick", nlohmann::json{
            {"source", "tick_by_tick_bid_ask"},
            {"req_id", req_id},
            {"symbol", symbol},
            {"con_id", con_id},
            {"time", static_cast<int64_t>(time)},
            {"bid", bid_price},
            {"ask", ask_price},
            {"bid_size", bsz},
            {"ask_size", asz},
        }, symbol);
    }

    void tickByTickMidPoint(int req_id, long long time, double mid_point) override {
        std::string symbol;
        int con_id = 0;
        bool found = false;
        {
            std::lock_guard lock(request_mutex_);
            if (auto it = active_tbt_.find(req_id); it != active_tbt_.end()) {
                symbol = it->second.symbol;
                con_id = it->second.con_id;
                found = true;
            }
        }
        if (!found) return;
        events_.publish("tick", nlohmann::json{
            {"source", "tick_by_tick_midpoint"},
            {"req_id", req_id},
            {"symbol", symbol},
            {"con_id", con_id},
            {"time", static_cast<int64_t>(time)},
            {"mid_point", mid_point},
        }, symbol);
    }

    void historicalData(int req_id, const Bar& bar) override {
        std::lock_guard lock(request_mutex_);
        if (auto it = pending_bars_.find(static_cast<int>(req_id)); it != pending_bars_.end()) {
            it->second->response.bars.push_back(from_tws_bar(bar));
        }
    }

    void historicalDataEnd(int req_id, const std::string& start_date, const std::string& end_date) override {
        {
            std::lock_guard lock(request_mutex_);
            if (auto it = pending_bars_.find(req_id); it != pending_bars_.end()) {
                it->second->response.start_date = start_date;
                it->second->response.end_date = end_date;
                it->second->done = true;
            }
        }
        request_condition_.notify_all();
    }

    void historicalDataUpdate(int req_id, const Bar& bar) override {
        std::string symbol;
        {
            std::lock_guard lock(request_mutex_);
            const auto it = active_bar_streams_.find(static_cast<int>(req_id));
            if (it == active_bar_streams_.end()) return;
            symbol = it->second.normalized_symbol();
        }
        events_.publish("bar", nlohmann::json{
            {"req_id", static_cast<int>(req_id)},
            {"symbol", symbol},
            {"bar", from_tws_bar(bar)},
        }, symbol);
    }

    void openOrder(
        int order_id,
        const Contract& contract,
        const Order& order,
        const OrderState& order_state) override {
        const long oid = static_cast<long>(order_id);
        risk_.record_seen_client_order_id(order.orderRef);

        OrderRecord rec;
        {
            std::lock_guard lock(request_mutex_);
            auto& existing = orders_[oid];
            existing.order_id = oid;
            existing.perm_id = static_cast<long long>(order.permId);
            existing.parent_id = static_cast<long>(order.parentId);
            existing.client_id = static_cast<int>(order.clientId);
            if (!order.orderRef.empty()) existing.client_order_id = order.orderRef;
            existing.account = order.account;
            existing.contract = from_tws_contract(contract);
            existing.action = to_upper_ascii(order.action);
            existing.order_type = to_upper_ascii(order.orderType);
            existing.total_quantity = decimal_to_double_safe(order.totalQuantity);
            existing.limit_price = sane_price(order.lmtPrice);
            existing.stop_price = sane_price(order.auxPrice);
            existing.tif = order.tif;
            if (!order_state.status.empty()) existing.status = order_state.status;
            existing.warning_text = order_state.warningText;
            existing.updated_at_ms = now_epoch_ms();
            rec = existing;

            if (open_orders_active_) {
                auto it = std::find_if(open_orders_buffer_.begin(), open_orders_buffer_.end(),
                    [oid](const OrderRecord& r) { return r.order_id == oid; });
                if (it != open_orders_buffer_.end()) {
                    *it = rec;
                } else {
                    open_orders_buffer_.push_back(rec);
                }
            }
        }

        state_.modify([&](DaemonSnapshot& s) {
            s.open_orders[oid] = rec;
        });
        events_.publish("order_status", nlohmann::json(rec), rec.contract.normalized_symbol());
    }

    void openOrderEnd() override {
        {
            std::lock_guard lock(request_mutex_);
            open_orders_done_ = true;
        }
        request_condition_.notify_all();
    }

    void orderStatus(
        int order_id,
        const std::string& status,
        Decimal filled,
        Decimal remaining,
        double avg_fill_price,
        long long perm_id,
        int parent_id,
        double last_fill_price,
        int client_id,
        const std::string& why_held,
        double) override {
        const long oid = static_cast<long>(order_id);
        OrderRecord rec;
        {
            std::lock_guard lock(request_mutex_);
            auto& existing = orders_[oid];
            existing.order_id = oid;
            if (perm_id != 0) existing.perm_id = perm_id;
            if (parent_id != 0) existing.parent_id = parent_id;
            existing.client_id = client_id;
            existing.status = status;
            existing.filled = decimal_to_double_safe(filled);
            existing.remaining = decimal_to_double_safe(remaining);
            existing.avg_fill_price = sane_double(avg_fill_price).value_or(0.0);
            existing.last_fill_price = sane_double(last_fill_price).value_or(0.0);
            existing.why_held = why_held;
            existing.updated_at_ms = now_epoch_ms();
            rec = existing;
        }

        state_.modify([&](DaemonSnapshot& s) {
            s.open_orders[oid] = rec;
        });
        events_.publish("order_status", nlohmann::json(rec), rec.contract.normalized_symbol());
    }

    void execDetails(int req_id, const Contract& contract, const Execution& execution) override {
        risk_.record_seen_client_order_id(execution.orderRef);

        ExecutionRecord rec{
            .exec_id = execution.execId,
            .order_id = static_cast<long>(execution.orderId),
            .perm_id = static_cast<long long>(execution.permId),
            .client_id = static_cast<int>(execution.clientId),
            .client_order_id = execution.orderRef,
            .account = execution.acctNumber,
            .contract = from_tws_contract(contract),
            .side = execution.side,
            .shares = decimal_to_double_safe(execution.shares),
            .price = sane_double(execution.price).value_or(0.0),
            .cum_qty = decimal_to_double_safe(execution.cumQty),
            .avg_price = sane_double(execution.avgPrice).value_or(0.0),
            .exchange = execution.exchange,
            .time = execution.time,
            .commission = std::nullopt,
            .commission_currency = std::nullopt,
            .realized_pnl = std::nullopt,
        };

        {
            std::lock_guard lock(request_mutex_);
            if (auto cit = pending_commissions_.find(rec.exec_id); cit != pending_commissions_.end()) {
                rec.commission = sane_double(cit->second.commissionAndFees);
                rec.commission_currency = cit->second.currency;
                rec.realized_pnl = sane_double(cit->second.realizedPNL);
                pending_commissions_.erase(cit);
            }
            executions_[rec.exec_id] = rec;
            if (auto pit = pending_executions_.find(req_id); pit != pending_executions_.end()) {
                pit->second->results.push_back(rec);
            }
        }

        state_.modify([&](DaemonSnapshot& s) {
            s.executions[rec.exec_id] = rec;
        });
        events_.publish("execution", nlohmann::json(rec), rec.contract.normalized_symbol());
    }

    void execDetailsEnd(int req_id) override {
        {
            std::lock_guard lock(request_mutex_);
            if (auto it = pending_executions_.find(req_id); it != pending_executions_.end()) {
                it->second->done = true;
            }
        }
        request_condition_.notify_all();
    }

    void commissionAndFeesReport(const CommissionAndFeesReport& report) override {
        std::optional<ExecutionRecord> updated_exec;
        {
            std::lock_guard lock(request_mutex_);
            if (auto it = executions_.find(report.execId); it != executions_.end()) {
                it->second.commission = sane_double(report.commissionAndFees);
                it->second.commission_currency = report.currency;
                it->second.realized_pnl = sane_double(report.realizedPNL);
                updated_exec = it->second;
            } else {
                pending_commissions_[report.execId] = report;
            }
        }

        if (updated_exec) {
            state_.modify([&](DaemonSnapshot& s) {
                s.executions[updated_exec->exec_id] = *updated_exec;
            });
        }

        nlohmann::json payload = {
            {"exec_id", report.execId},
            {"currency", report.currency},
        };
        json_util::write_opt(payload, "commission_and_fees", sane_double(report.commissionAndFees));
        json_util::write_opt(payload, "realized_pnl", sane_double(report.realizedPNL));
        events_.publish(
            "commission",
            payload,
            updated_exec ? updated_exec->contract.normalized_symbol() : "");
    }

    void connectionClosed() override {
        connected_.store(false);
        request_condition_.notify_all();
        wake_target_.wake();
    }

    void error(
        int id,
        long long,
        int error_code,
        const std::string& error_string,
        const std::string& advanced_order_reject_json) override {
        if (error_code >= 2100 && error_code < 2200) {
            spdlog::debug("IBKR notice {}: {}", error_code, error_string);
            return;
        }

        if (error_code == 1100) {
            spdlog::warn("IBKR connectivity lost (code=1100): {}", error_string);
            events_.publish("connection", nlohmann::json{
                {"connected", false},
                {"code", error_code},
                {"message", error_string},
            });
            return;
        }
        if (error_code == 1101 || error_code == 1102) {
            spdlog::info("IBKR connectivity restored (code={}): {}", error_code, error_string);
            events_.publish("connection", nlohmann::json{
                {"connected", true},
                {"code", error_code},
                {"message", error_string},
            });
            return;
        }

        if (error_code == 162) {
            pacing_.record_pacing_violation();
            spdlog::warn("IBKR historical pacing violation (id={}): {}", id, error_string);
        } else if (error_code == 202) {
            spdlog::info("IBKR order cancelled (id={}): {}", id, error_string);
        } else {
            spdlog::warn("IBKR error (id={}, code={}): {}", id, error_code, error_string);
        }

        // Order warning code 399 is non-fatal
        if (error_code == 399) {
            std::lock_guard lock(request_mutex_);
            if (auto it = orders_.find(static_cast<long>(id)); it != orders_.end()) {
                it->second.warning_text = error_string;
                it->second.updated_at_ms = now_epoch_ms();
            }
            return;
        }

        std::optional<OrderRecord> order_update;
        std::optional<std::pair<std::string, nlohmann::json>> stream_error_event;
        {
            std::lock_guard lock(request_mutex_);
            last_api_error_ = error_string;

            if (id > 0) {
                if (auto it = pending_contracts_.find(id); it != pending_contracts_.end()) {
                    it->second->error = error_string;
                }
                if (auto it = pending_quotes_.find(id); it != pending_quotes_.end()) {
                    it->second->error = error_string;
                }
                if (auto it = pending_bars_.find(id); it != pending_bars_.end()) {
                    it->second->error = error_string;
                }
                if (auto it = pending_executions_.find(id); it != pending_executions_.end()) {
                    it->second->error = error_string;
                }
                if (id == account_summary_req_id_) {
                    account_summary_error_ = error_string;
                }
                const bool fatal_stream_error =
                    error_code == 200 || error_code == 354 || error_code == 420 ||
                    error_code == 10089 || error_code == 10090 || error_code == 10091;
                if (fatal_stream_error) {
                    if (auto it = active_mkt_data_.find(id); it != active_mkt_data_.end()) {
                        stream_error_event = std::make_pair(
                            it->second.symbol,
                            nlohmann::json{{"source", "mkt_data"}, {"req_id", id}, {"code", error_code}, {"error", error_string}});
                        active_mkt_data_.erase(it);
                        pacing_.release_mkt_data_line(id);
                    } else if (auto it = active_tbt_.find(id); it != active_tbt_.end()) {
                        stream_error_event = std::make_pair(
                            it->second.symbol,
                            nlohmann::json{{"source", "tick_by_tick"}, {"req_id", id}, {"code", error_code}, {"error", error_string}});
                        active_tbt_.erase(it);
                        pacing_.release_tick_by_tick_line(id);
                    } else if (auto it = active_bar_streams_.find(id); it != active_bar_streams_.end()) {
                        stream_error_event = std::make_pair(
                            it->second.normalized_symbol(),
                            nlohmann::json{{"source", "bar"}, {"req_id", id}, {"code", error_code}, {"error", error_string}});
                        active_bar_streams_.erase(it);
                        pacing_.unregister_bar_stream(id);
                    }
                }
                if (auto it = orders_.find(static_cast<long>(id)); it != orders_.end()) {
                    it->second.warning_text = error_string +
                        (advanced_order_reject_json.empty() ? "" : " " + advanced_order_reject_json);
                    if (error_code == 202) {
                        it->second.status = "Cancelled";
                    } else if (is_order_rejection_code(error_code)) {
                        it->second.status = "Inactive";
                    }
                    it->second.updated_at_ms = now_epoch_ms();
                    order_update = it->second;
                }
            } else {
                if (positions_request_active_) positions_error_ = error_string;
                if (server_time_request_active_) server_time_error_ = error_string;
            }
        }

        if (stream_error_event) {
            const auto& [sym, payload] = *stream_error_event;
            const std::string topic = (payload.value("source", "") == "bar") ? "bar" : "tick";
            events_.publish(topic, payload, sym);
        }
        if (order_update) {
            state_.modify([&](DaemonSnapshot& s) {
                s.open_orders[order_update->order_id] = *order_update;
            });
            events_.publish("order_status", nlohmann::json(*order_update), order_update->contract.normalized_symbol());
        }
        request_condition_.notify_all();
    }

private:
    struct PendingContractDetails {
        std::vector<ResolvedContract> results;
        bool done = false;
        std::optional<std::string> error;
    };

    struct PendingQuote {
        QuoteSnapshot quote;
        bool done = false;
        std::optional<std::string> error;
    };

    struct PendingBars {
        BarsResponse response;
        bool done = false;
        std::optional<std::string> error;
    };

    struct PendingExecutions {
        std::vector<ExecutionRecord> results;
        bool done = false;
        std::optional<std::string> error;
    };

    int next_req_id() { return next_req_id_.fetch_add(1, std::memory_order_relaxed); }

    std::optional<double> lookup_cached_reference_price(const ContractSpec& contract, const std::string& action) {
        std::lock_guard lock(request_mutex_);
        if (contract.con_id > 0) {
            if (auto it = latest_quotes_by_conid_.find(contract.con_id); it != latest_quotes_by_conid_.end()) {
                if (auto p = it->second.reference_price(action)) return p;
            }
        }
        const std::string sym = contract.normalized_symbol();
        if (!sym.empty()) {
            if (auto it = latest_quotes_by_symbol_.find(sym); it != latest_quotes_by_symbol_.end()) {
                if (auto p = it->second.reference_price(action)) return p;
            }
        }
        return std::nullopt;
    }

    const Config& config_;
    EReaderOSSignal signal_;
    EClientSocket client_;
    std::unique_ptr<EReader> reader_;
    std::jthread reader_thread_;
    CommandQueue& wake_target_;
    WatchState& state_;
    EventBus& events_;
    RiskEngine& risk_;
    PacingTracker& pacing_;

    std::atomic<bool> connected_{false};
    std::atomic<long> next_order_id_{0};
    std::atomic<int> next_req_id_{10000};
    std::atomic<bool> kill_switch_cancel_pending_{false};

    std::mutex request_mutex_;
    std::condition_variable request_condition_;

    bool handshake_done_ = false;
    bool positions_request_active_ = false;
    bool positions_done_ = false;
    std::vector<Position> positions_buffer_;
    std::optional<std::string> positions_error_;
    bool server_time_request_active_ = false;
    std::optional<long long> server_time_;
    std::optional<std::string> server_time_error_;
    std::string last_api_error_;

    std::vector<std::string> managed_accounts_;
    int account_summary_req_id_ = 0;
    int ledger_summary_req_id_ = 0;
    bool account_summary_done_ = false;
    bool ledger_summary_done_ = false;
    std::optional<std::string> account_summary_error_;
    std::map<std::string, AccountSummary> accounts_;

    std::unordered_map<std::string, int> pnl_req_by_account_;
    std::unordered_map<int, std::string> pnl_account_by_req_;
    std::map<std::string, AccountPnL> account_pnl_;
    std::unordered_map<int, int> pnl_single_req_by_conid_;
    std::unordered_map<int, std::pair<std::string, int>> pnl_single_target_by_req_;
    std::map<int, PositionPnL> position_pnl_;
    std::unordered_map<int, std::string> symbol_by_conid_;

    std::unordered_map<int, std::shared_ptr<PendingContractDetails>> pending_contracts_;
    std::unordered_map<int, std::shared_ptr<PendingQuote>> pending_quotes_;
    std::unordered_map<int, std::shared_ptr<PendingBars>> pending_bars_;
    std::unordered_map<int, std::shared_ptr<PendingExecutions>> pending_executions_;

    std::unordered_map<int, QuoteSnapshot> active_mkt_data_;
    std::unordered_map<int, QuoteSnapshot> active_tbt_;
    std::unordered_map<int, ContractSpec> active_bar_streams_;
    std::unordered_map<std::string, QuoteSnapshot> latest_quotes_by_symbol_;
    std::unordered_map<int, QuoteSnapshot> latest_quotes_by_conid_;

    bool open_orders_active_ = false;
    bool open_orders_done_ = false;
    std::vector<OrderRecord> open_orders_buffer_;
    std::map<long, OrderRecord> orders_;
    std::map<std::string, ExecutionRecord> executions_;
    std::unordered_map<std::string, CommissionAndFeesReport> pending_commissions_;
};

std::expected<void, std::string> session_loop(
    TwsSession& session,
    CommandQueue& commands,
    std::stop_token stop_token) {
    auto next_heartbeat = std::chrono::steady_clock::now() + heartbeat_interval;

    while (!stop_token.stop_requested()) {
        session.handle_pending_kill_switch_cancel();

        auto command = commands.pop_wait_until(next_heartbeat, [&] {
            return stop_token.stop_requested() || !session.is_connected() ||
                   session.has_pending_kill_switch_cancel();
        });

        session.handle_pending_kill_switch_cancel();

        if (stop_token.stop_requested()) return {};
        if (!session.is_connected()) return std::unexpected("gateway socket disconnected");

        if (command) {
            std::visit([&](auto& value) {
                using T = std::decay_t<decltype(value)>;
                if constexpr (std::is_same_v<T, RefreshPositionsCmd>) {
                    value.reply.send(session.fetch_positions());
                } else if constexpr (std::is_same_v<T, ServerTimeCmd>) {
                    value.reply.send(session.fetch_server_time());
                } else if constexpr (std::is_same_v<T, RefreshAccountCmd>) {
                    value.reply.send(session.ensure_account_summary(value.force_wait));
                } else if constexpr (std::is_same_v<T, RefreshPnLCmd>) {
                    value.reply.send(session.fetch_pnl(value.account, value.force_wait));
                } else if constexpr (std::is_same_v<T, ContractDetailsCmd>) {
                    value.reply.send(session.fetch_contract_details(value.contract));
                } else if constexpr (std::is_same_v<T, QuoteCmd>) {
                    value.reply.send(session.handle_quote(value.request));
                } else if constexpr (std::is_same_v<T, BarsCmd>) {
                    value.reply.send(session.handle_bars(value.request));
                } else if constexpr (std::is_same_v<T, PlaceOrderCmd>) {
                    value.reply.send(session.place_order(value.request));
                } else if constexpr (std::is_same_v<T, CancelOrderCmd>) {
                    value.reply.send(session.cancel_order(value.order_id));
                } else if constexpr (std::is_same_v<T, GlobalCancelCmd>) {
                    value.reply.send(session.global_cancel());
                } else if constexpr (std::is_same_v<T, OpenOrdersCmd>) {
                    value.reply.send(session.fetch_open_orders(value.all));
                } else if constexpr (std::is_same_v<T, ExecutionsCmd>) {
                    value.reply.send(session.fetch_executions(value.filter));
                }
            }, *command);
            continue;
        }

        if (commands.is_closed()) return {};
        if (std::chrono::steady_clock::now() >= next_heartbeat) {
            next_heartbeat = std::chrono::steady_clock::now() + heartbeat_interval;
            if (auto result = session.fetch_server_time(); !result) {
                return std::unexpected("heartbeat failed: " + result.error());
            }
            session.sync_pacing_snapshot();
        }
    }

    return {};
}

} // namespace

void run_broker(
    Config config,
    CommandQueue& commands,
    WatchState& state,
    EventBus& events,
    RiskEngine& risk,
    PacingTracker& pacing,
    std::stop_token stop_token) {
    std::stop_callback wake_on_stop(stop_token, [&commands] { commands.wake(); });
    std::chrono::seconds backoff = 1s;
    std::mutex sleep_mutex;
    std::condition_variable_any sleep_condition;

    if (config.trading_enabled()) {
        spdlog::warn(
            "TRADING ENABLED (ALLOW_TRADING=true, READ_ONLY_API=false): "
            "max_order_notional={} max_position_size={} max_daily_drawdown={} allowlist_size={}",
            config.risk.max_order_notional,
            config.risk.max_position_size,
            config.risk.max_daily_drawdown,
            config.risk.symbol_allowlist.size());
        if (config.risk.symbol_allowlist.empty()) {
            spdlog::warn("RISK_SYMBOL_ALLOWLIST is empty; all symbols are permitted");
        }
    } else {
        spdlog::info(
            "trading disabled (ALLOW_TRADING={}, READ_ONLY_API={})",
            config.allow_trading,
            config.read_only_api);
    }

    state.modify([&](DaemonSnapshot& s) {
        s.risk = risk.status();
        s.pacing = pacing.stats();
    });

    while (!stop_token.stop_requested()) {
        TwsSession session(config, commands, state, events, risk, pacing);
        auto connection = session.connect(config.ibkr_host, config.ibkr_port, config.client_id);

        if (connection) {
            spdlog::info(
                "connected to IB Gateway addr={}:{} client_id={} next_order_id={}",
                config.ibkr_host,
                config.ibkr_port,
                config.client_id,
                session.next_order_id());
            backoff = 1s;

            state.modify([&](DaemonSnapshot& snapshot) {
                snapshot.connected = true;
                snapshot.server_version = session.server_version();
                snapshot.next_order_id = session.next_order_id();
                snapshot.last_error.reset();
            });
            events.publish("connection", nlohmann::json{
                {"connected", true},
                {"server_version", session.server_version()},
                {"next_order_id", session.next_order_id()},
            });

            if (auto result = session.fetch_positions(); !result) {
                spdlog::warn("initial position sync failed: {}", result.error());
            }
            if (auto result = session.ensure_account_summary(false); !result) {
                spdlog::warn("initial account summary sync failed: {}", result.error());
            }
            if (auto result = session.fetch_pnl("", false); !result) {
                spdlog::warn("initial PnL subscription failed: {}", result.error());
            }
            if (auto result = session.fetch_open_orders(false); !result) {
                spdlog::warn("initial open orders sync failed: {}", result.error());
            }
            if (auto result = session.fetch_executions(ExecutionsFilter{}); !result) {
                spdlog::warn("initial executions sync failed: {}", result.error());
            }

            session.sync_pacing_snapshot();

            auto result = session_loop(session, commands, stop_token);
            if (result) {
                state.modify([](DaemonSnapshot& snapshot) { snapshot.connected = false; });
                events.publish("connection", nlohmann::json{{"connected", false}, {"reason", "shutdown"}});
                break;
            }

            spdlog::warn("IBKR session ended: {}", result.error());
            state.modify([&](DaemonSnapshot& snapshot) {
                snapshot.connected = false;
                snapshot.last_error = result.error();
            });
            events.publish("connection", nlohmann::json{{"connected", false}, {"reason", result.error()}});
        } else {
            spdlog::error("IB Gateway connection failed (retry_in={}s): {}", backoff.count(), connection.error());
            state.modify([&](DaemonSnapshot& snapshot) {
                snapshot.connected = false;
                snapshot.last_error = connection.error();
            });
            events.publish("connection", nlohmann::json{{"connected", false}, {"reason", connection.error()}});
        }

        std::unique_lock lock(sleep_mutex);
        sleep_condition.wait_for(lock, stop_token, backoff, [] { return false; });
        backoff = std::min(backoff * 2, 60s);
    }

    spdlog::info("broker actor stopped cleanly");
}
