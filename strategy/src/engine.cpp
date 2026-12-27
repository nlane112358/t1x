#include "strategy/engine.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <exception>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace strategy {

namespace {

std::string sanitize_id_token(std::string_view raw, std::size_t max_len) {
    std::string out;
    out.reserve(std::min(raw.size(), max_len));
    for (const unsigned char ch : raw) {
        if (out.size() >= max_len) break;
        if (std::isalnum(ch) || ch == '-' || ch == '_' || ch == '.') {
            out.push_back(static_cast<char>(ch));
        } else if (ch > 0x20 && ch < 0x7f && ch != ':') {
            out.push_back('_');
        } else if (std::isspace(ch)) {
            out.push_back('-');
        }
    }
    if (out.empty()) out = "strat";
    return out;
}

using PositionKey = std::pair<std::string, std::int64_t>;

PositionKey make_position_key(const Position& p) {
    if (p.con_id > 0) {
        return {p.account, p.con_id};
    }
    // Fallback negative synthetic key when con_id is absent
    const std::int64_t sym_hash =
        -static_cast<std::int64_t>((std::hash<std::string>{}(to_upper_ascii(p.symbol)) & 0x7fffffffULL) + 1ULL);
    return {p.account, sym_hash};
}

bool is_exit_leg_order(const OrderRecord& order, const std::map<long, OrderRecord>& all_orders) {
    if (order.is_bracket_exit_leg) return true;
    if (order.parent_id <= 0) return false;
    const auto it = all_orders.find(order.parent_id);
    if (it == all_orders.end()) return false;
    return to_upper_ascii(it->second.action) != to_upper_ascii(order.action);
}

} // namespace

struct StrategyEngine::Impl {
    struct StrategyEntry {
        std::unique_ptr<Strategy> instance{};
        std::string id{};
        std::string id_prefix{}; // "<sanitized_id>:"
        StrategyState state = StrategyState::Registered;
        SubscriptionPlan plan{};
        std::unordered_set<std::string> quote_symbols{};
        std::unordered_set<std::string> bar_symbols{};
        std::unordered_set<int> quote_req_ids{};
        std::unordered_set<int> bar_req_ids{};
        std::unordered_set<std::string> owned_client_order_ids{};
        std::unordered_set<long> owned_order_ids{};
        std::uint64_t next_order_seq = 1;
        std::string stop_reason{};
    };

    struct QuoteStreamState {
        int req_id = 0;
        std::size_t owner_index = 0;
        QuoteSubscription spec{};
        ContractSpec resolved_contract{};
    };

    struct BarStreamState {
        int req_id = 0;
        std::size_t owner_index = 0;
        BarSubscription spec{};
        ContractSpec resolved_contract{};
        std::vector<BarData> closed_bars{};
        std::optional<BarData> forming_bar{};
        std::string last_closed_time{};
    };

    class ContextView final : public StrategyContext {
    public:
        ContextView(Impl& engine, std::size_t strategy_index)
            : engine_(engine),
              index_(strategy_index) {}

        [[nodiscard]] std::string_view strategy_id() const noexcept override {
            return entry().id;
        }

        [[nodiscard]] std::int64_t now_ms() const noexcept override {
            return engine_.now_ms();
        }

        [[nodiscard]] bool is_connected() const noexcept override {
            return engine_.gateway_connected_;
        }

        [[nodiscard]] bool is_trading_ready() const noexcept override {
            return engine_.gateway_connected_ &&
                   engine_.risk_status_.trading_enabled &&
                   !engine_.risk_status_.kill_switch_tripped;
        }

        [[nodiscard]] std::string_view default_account() const noexcept override {
            return engine_.default_account_;
        }

        [[nodiscard]] const RiskStatus& risk_status() const noexcept override {
            return engine_.risk_status_;
        }

        [[nodiscard]] const PacingStats& pacing_stats() const noexcept override {
            return engine_.pacing_stats_;
        }

        [[nodiscard]] std::optional<ResolvedContract> resolved_contract(
            std::string_view symbol) const override {
            const auto it = engine_.resolved_by_symbol_.find(to_upper_ascii(symbol));
            if (it == engine_.resolved_by_symbol_.end()) return std::nullopt;
            return it->second;
        }

        [[nodiscard]] std::optional<ResolvedContract> resolved_contract(
            std::int64_t con_id) const override {
            const auto it = engine_.resolved_by_conid_.find(con_id);
            if (it == engine_.resolved_by_conid_.end()) return std::nullopt;
            return it->second;
        }

        [[nodiscard]] double round_to_min_tick(
            double price,
            const ContractSpec& contract) const override {
            if (contract.con_id > 0) {
                if (auto rc = resolved_contract(contract.con_id)) {
                    return rc->round_price(price);
                }
            }
            if (!contract.symbol.empty()) {
                if (auto rc = resolved_contract(contract.symbol)) {
                    return rc->round_price(price);
                }
            }
            return price;
        }

        [[nodiscard]] std::optional<QuoteSnapshot> latest_quote(
            std::string_view symbol) const override {
            const auto it = engine_.quotes_by_symbol_.find(to_upper_ascii(symbol));
            if (it == engine_.quotes_by_symbol_.end()) return std::nullopt;
            return it->second;
        }

        [[nodiscard]] std::optional<QuoteSnapshot> latest_quote(
            std::int64_t con_id) const override {
            const auto it = engine_.quotes_by_conid_.find(con_id);
            if (it == engine_.quotes_by_conid_.end()) return std::nullopt;
            return it->second;
        }

        [[nodiscard]] std::span<const BarData> closed_bars(
            std::string_view symbol) const override {
            const std::string sym = to_upper_ascii(symbol);
            for (const int req_id : entry().bar_req_ids) {
                const auto it = engine_.bar_streams_.find(req_id);
                if (it != engine_.bar_streams_.end() &&
                    it->second.resolved_contract.normalized_symbol() == sym) {
                    return std::span<const BarData>(it->second.closed_bars);
                }
            }
            for (const auto& [_, stream] : engine_.bar_streams_) {
                if (stream.resolved_contract.normalized_symbol() == sym) {
                    return std::span<const BarData>(stream.closed_bars);
                }
            }
            return {};
        }

        [[nodiscard]] std::span<const BarData> closed_bars(int req_id) const override {
            const auto it = engine_.bar_streams_.find(req_id);
            if (it == engine_.bar_streams_.end()) return {};
            return std::span<const BarData>(it->second.closed_bars);
        }

        [[nodiscard]] std::optional<BarData> forming_bar(
            std::string_view symbol) const override {
            const std::string sym = to_upper_ascii(symbol);
            for (const int req_id : entry().bar_req_ids) {
                const auto it = engine_.bar_streams_.find(req_id);
                if (it != engine_.bar_streams_.end() &&
                    it->second.resolved_contract.normalized_symbol() == sym) {
                    return it->second.forming_bar;
                }
            }
            for (const auto& [_, stream] : engine_.bar_streams_) {
                if (stream.resolved_contract.normalized_symbol() == sym) {
                    return stream.forming_bar;
                }
            }
            return std::nullopt;
        }

        [[nodiscard]] std::vector<Position> positions() const override {
            std::vector<Position> out;
            out.reserve(engine_.positions_.size());
            for (const auto& [_, pos] : engine_.positions_) {
                out.push_back(pos);
            }
            return out;
        }

        [[nodiscard]] std::optional<Position> position(
            const ContractSpec& contract) const override {
            const ContractSpec enriched = engine_.enrich_contract(contract);
            for (const auto& [_, pos] : engine_.positions_) {
                if (pos.matches(enriched)) return pos;
            }
            return std::nullopt;
        }

        [[nodiscard]] double net_position(const ContractSpec& contract) const override {
            const ContractSpec enriched = engine_.enrich_contract(contract);
            double total = 0.0;
            for (const auto& [_, pos] : engine_.positions_) {
                if (pos.matches(enriched)) total += pos.position;
            }
            return total;
        }

        [[nodiscard]] double net_position(std::string_view symbol) const override {
            return net_position(ContractSpec::stock(std::string(symbol)));
        }

        [[nodiscard]] std::optional<AccountSummary> account_summary(
            std::string_view account) const override {
            if (!account.empty()) {
                const auto it = engine_.accounts_.find(std::string(account));
                if (it != engine_.accounts_.end()) return it->second;
                return std::nullopt;
            }
            if (!engine_.default_account_.empty()) {
                const auto it = engine_.accounts_.find(engine_.default_account_);
                if (it != engine_.accounts_.end()) return it->second;
            }
            if (!engine_.accounts_.empty()) {
                return engine_.accounts_.begin()->second;
            }
            return std::nullopt;
        }

        [[nodiscard]] std::optional<AccountPnL> account_pnl(
            std::string_view account) const override {
            if (!account.empty()) {
                const auto it = engine_.account_pnl_.find(std::string(account));
                if (it != engine_.account_pnl_.end()) return it->second;
                return std::nullopt;
            }
            if (!engine_.default_account_.empty()) {
                const auto it = engine_.account_pnl_.find(engine_.default_account_);
                if (it != engine_.account_pnl_.end()) return it->second;
            }
            if (!engine_.account_pnl_.empty()) {
                return engine_.account_pnl_.begin()->second;
            }
            return std::nullopt;
        }

        [[nodiscard]] std::optional<PositionPnL> position_pnl(
            std::int64_t con_id) const override {
            const auto it = engine_.position_pnl_.find(con_id);
            if (it == engine_.position_pnl_.end()) return std::nullopt;
            return it->second;
        }

        [[nodiscard]] std::vector<OrderRecord> working_orders(
            bool only_this_strategy,
            bool include_exit_legs) const override {
            std::vector<OrderRecord> out;
            for (const auto& [_, ord] : engine_.orders_) {
                if (ord.is_terminal()) continue;
                if (!include_exit_legs && is_exit_leg_order(ord, engine_.orders_)) continue;
                if (only_this_strategy && !engine_.strategy_owns_order(entry(), ord.order_id, ord.client_order_id)) {
                    continue;
                }
                out.push_back(ord);
            }
            return out;
        }

        [[nodiscard]] bool has_working_orders(
            const ContractSpec& contract,
            bool only_this_strategy,
            bool include_exit_legs) const override {
            const ContractSpec enriched = engine_.enrich_contract(contract);
            for (const auto& [_, ord] : engine_.orders_) {
                if (ord.is_terminal()) continue;
                if (!ord.contract.matches(enriched)) continue;
                if (!include_exit_legs && is_exit_leg_order(ord, engine_.orders_)) continue;
                if (only_this_strategy && !engine_.strategy_owns_order(entry(), ord.order_id, ord.client_order_id)) {
                    continue;
                }
                return true;
            }
            return false;
        }

        [[nodiscard]] std::optional<OrderRecord> order(long order_id) const override {
            const auto it = engine_.orders_.find(order_id);
            if (it == engine_.orders_.end()) return std::nullopt;
            return it->second;
        }

        [[nodiscard]] std::optional<OrderRecord> order_by_client_id(
            std::string_view client_order_id) const override {
            for (const auto& [_, ord] : engine_.orders_) {
                if (ord.client_order_id == client_order_id) return ord;
            }
            return std::nullopt;
        }

        [[nodiscard]] std::string next_client_order_id(std::string_view tag) override {
            auto& e = entry();
            const std::uint64_t seq = e.next_order_seq++;
            const std::int64_t ts_sec = engine_.now_ms() / 1000;
            std::ostringstream out;
            out << e.id_prefix;
            if (!tag.empty()) {
                out << sanitize_id_token(tag, 12) << '-';
            }
            out << ts_sec << '-' << seq;
            std::string id = out.str();
            if (id.size() > 60) {
                id.resize(60);
            }
            return id;
        }

        [[nodiscard]] Result<PlaceOrderResult> submit_order(OrderRequest request) override {
            auto& e = entry();
            request.contract = engine_.enrich_contract(request.contract);
            if (request.client_order_id.empty()) {
                request.client_order_id = next_client_order_id(request.contract.normalized_symbol());
            }
            if (request.account.empty() && !engine_.default_account_.empty()) {
                request.account = engine_.default_account_;
            }

            const bool inserted_parent = e.owned_client_order_ids.insert(request.client_order_id).second;
            const std::string tp_id = request.client_order_id + ":tp";
            const std::string sl_id = request.client_order_id + ":sl";
            const bool inserted_tp =
                request.take_profit_price.has_value() && e.owned_client_order_ids.insert(tp_id).second;
            const bool inserted_sl =
                request.stop_loss_price.has_value() && e.owned_client_order_ids.insert(sl_id).second;

            auto result = engine_.client_.place_order(request);
            if (!result) {
                if (inserted_parent) e.owned_client_order_ids.erase(request.client_order_id);
                if (inserted_tp) e.owned_client_order_ids.erase(tp_id);
                if (inserted_sl) e.owned_client_order_ids.erase(sl_id);
                return std::unexpected(result.error());
            }

            if (result->order_id > 0) e.owned_order_ids.insert(result->order_id);
            if (result->take_profit_order_id) e.owned_order_ids.insert(*result->take_profit_order_id);
            if (result->stop_loss_order_id) e.owned_order_ids.insert(*result->stop_loss_order_id);
            for (const auto& rec : result->orders) {
                if (rec.order_id > 0) {
                    e.owned_order_ids.insert(rec.order_id);
                    engine_.orders_[rec.order_id] = rec;
                }
                if (!rec.client_order_id.empty()) {
                    e.owned_client_order_ids.insert(rec.client_order_id);
                }
            }
            if (result->orders.empty() && result->order_id > 0) {
                OrderRecord synthetic{};
                synthetic.order_id = result->order_id;
                synthetic.client_order_id = request.client_order_id;
                synthetic.account = request.account;
                synthetic.contract = request.contract;
                synthetic.action = to_upper_ascii(request.action);
                synthetic.order_type = to_upper_ascii(request.order_type);
                synthetic.total_quantity = request.quantity;
                synthetic.remaining = request.quantity;
                synthetic.limit_price = request.limit_price;
                synthetic.stop_price = request.stop_price;
                synthetic.tif = to_upper_ascii(request.tif);
                synthetic.status = result->status.empty() ? "PendingSubmit" : result->status;
                synthetic.updated_at_ms = engine_.now_ms();
                engine_.orders_[synthetic.order_id] = std::move(synthetic);
            }
            return result;
        }

        [[nodiscard]] Result<CancelOrderResult> cancel_order(long order_id) override {
            return engine_.client_.cancel_order(order_id);
        }

        [[nodiscard]] Result<std::size_t> cancel_strategy_orders() override {
            const auto open = working_orders(/*only_this_strategy=*/true, /*include_exit_legs=*/true);
            std::unordered_set<long> parents_cancelled;
            std::size_t count = 0;
            for (const auto& ord : open) {
                // Note: cancelling a working parent order in TWS cancels its unsubmitted children,
                // while for an already-filled parent only the active OCA exit legs are working.
                if (ord.parent_id > 0 && parents_cancelled.contains(ord.parent_id)) {
                    continue;
                }
                auto res = engine_.client_.cancel_order(ord.order_id);
                if (!res) {
                    return std::unexpected(res.error());
                }
                if (ord.parent_id == 0) {
                    parents_cancelled.insert(ord.order_id);
                }
                ++count;
            }
            return count;
        }

        [[nodiscard]] Result<void> global_cancel() override {
            return engine_.client_.global_cancel();
        }

        [[nodiscard]] Result<QuoteSnapshot> request_quote_snapshot(
            const ContractSpec& contract,
            bool regulatory_snapshot) override {
            const ContractSpec enriched = engine_.enrich_contract(contract);
            auto snap = engine_.client_.quote_snapshot(enriched, regulatory_snapshot);
            if (snap) {
                engine_.cache_quote(*snap);
            }
            return snap;
        }

        [[nodiscard]] Result<BarsResponse> request_historical_bars(
            const BarsRequest& request) override {
            BarsRequest enriched = request;
            enriched.contract = engine_.enrich_contract(request.contract);
            return engine_.client_.fetch_bars(enriched);
        }

        [[nodiscard]] Result<QuoteStreamHandle> start_quote_stream(
            const QuoteSubscription& sub) override {
            return engine_.start_quote_subscription(index_, sub);
        }

        [[nodiscard]] Result<int> start_bar_stream(const BarSubscription& sub) override {
            return engine_.start_bar_subscription(index_, sub, /*is_reconnect=*/false);
        }

        [[nodiscard]] Result<void> stop_quote_stream(int req_id) override {
            auto res = engine_.client_.unsubscribe_quote(req_id);
            engine_.quote_streams_.erase(req_id);
            entry().quote_req_ids.erase(req_id);
            return res;
        }

        [[nodiscard]] Result<void> stop_bar_stream(int req_id) override {
            auto res = engine_.client_.unsubscribe_bars(req_id);
            engine_.bar_streams_.erase(req_id);
            entry().bar_req_ids.erase(req_id);
            return res;
        }

        void request_stop(std::string reason) override {
            auto& e = entry();
            e.stop_reason = std::move(reason);
            if (e.state == StrategyState::Running) {
                e.state = StrategyState::Stopped;
                spdlog::info("[{}] strategy requested stop: {}", e.id, e.stop_reason);
            }
        }

    private:
        [[nodiscard]] StrategyEntry& entry() { return engine_.strategies_.at(index_); }
        [[nodiscard]] const StrategyEntry& entry() const { return engine_.strategies_.at(index_); }

        Impl& engine_;
        std::size_t index_;
    };

    Impl(BrokerClient& client, EngineConfig config)
        : client_(client),
          config_(std::move(config)) {
        if (!config_.clock) {
            config_.clock = now_epoch_ms;
        }
    }

    [[nodiscard]] std::int64_t now_ms() const noexcept {
        return config_.clock();
    }

    [[nodiscard]] ContractSpec enrich_contract(const ContractSpec& raw) const {
        if (raw.con_id > 0) {
            if (const auto it = resolved_by_conid_.find(raw.con_id); it != resolved_by_conid_.end()) {
                ContractSpec merged = it->second.contract;
                if (!raw.exchange.empty() && raw.exchange != "SMART") {
                    merged.exchange = raw.exchange;
                }
                return merged;
            }
        }
        const std::string sym = raw.normalized_symbol();
        if (!sym.empty()) {
            if (const auto it = resolved_by_symbol_.find(sym); it != resolved_by_symbol_.end()) {
                if (raw.sec_type.empty() || to_upper_ascii(raw.sec_type) == it->second.contract.sec_type) {
                    return it->second.contract;
                }
            }
        }
        return raw;
    }

    void cache_quote(const QuoteSnapshot& quote) {
        if (!quote.symbol.empty()) {
            quotes_by_symbol_[to_upper_ascii(quote.symbol)] = quote;
        }
        if (quote.con_id > 0) {
            quotes_by_conid_[quote.con_id] = quote;
        }
    }

    [[nodiscard]] bool strategy_owns_order(
        const StrategyEntry& entry,
        long order_id,
        std::string_view client_order_id) const {
        if (order_id > 0 && entry.owned_order_ids.contains(order_id)) return true;
        if (!client_order_id.empty()) {
            if (entry.owned_client_order_ids.contains(std::string(client_order_id))) return true;
            if (client_order_id.starts_with(entry.id_prefix)) return true;
        }
        return false;
    }

    void claim_reconciled_orders(const OrderRecord& ord) {
        for (auto& entry : strategies_) {
            if (!ord.client_order_id.empty() && ord.client_order_id.starts_with(entry.id_prefix)) {
                if (ord.order_id > 0) entry.owned_order_ids.insert(ord.order_id);
                entry.owned_client_order_ids.insert(ord.client_order_id);
            }
        }
    }

    template <typename Fn>
    void invoke_callback(std::size_t idx, std::string_view hook_name, Fn&& fn) {
        if (abort_engine_) return;
        auto& entry = strategies_.at(idx);
        if (entry.state != StrategyState::Running) return;

        ContextView ctx(*this, idx);
        try {
            std::forward<Fn>(fn)(*entry.instance, ctx);
        } catch (const std::exception& error) {
            handle_strategy_exception(idx, hook_name, error.what());
        } catch (...) {
            handle_strategy_exception(idx, hook_name, "unknown exception");
        }
    }

    void handle_strategy_exception(
        std::size_t idx,
        std::string_view hook_name,
        std::string_view message) {
        auto& entry = strategies_.at(idx);
        spdlog::error("[{}] exception in {}: {}", entry.id, hook_name, message);
        entry.state = StrategyState::Faulted;
        entry.stop_reason = std::string(hook_name) + " threw: " + std::string(message);

        if (config_.cancel_orders_on_strategy_fault) {
            ContextView ctx(*this, idx);
            if (auto cancelled = ctx.cancel_strategy_orders(); !cancelled) {
                spdlog::warn(
                    "[{}] failed to cancel orders after strategy fault: {}",
                    entry.id,
                    cancelled.error());
            }
        }

        if (config_.error_policy == StrategyErrorPolicy::AbortEngine) {
            abort_engine_ = true;
            abort_error_ = "strategy '" + entry.id + "' faulted in " +
                           std::string(hook_name) + ": " + std::string(message);
        }
    }

    Result<void> resolve_declared_contracts() {
        std::vector<ContractSpec> to_resolve;
        std::unordered_set<std::string> seen_keys;
        const auto enqueue = [&](const ContractSpec& spec) {
            if (spec.con_id <= 0 && spec.symbol.empty()) return;
            const std::string key = spec.contract_key();
            if (seen_keys.insert(key).second) {
                to_resolve.push_back(spec);
            }
        };

        for (auto& entry : strategies_) {
            entry.plan = entry.instance->subscriptions();
            entry.quote_symbols.clear();
            entry.bar_symbols.clear();
            for (const auto& c : entry.plan.contracts) enqueue(c);
            for (const auto& q : entry.plan.quotes) {
                enqueue(q.contract);
                if (!q.contract.symbol.empty()) {
                    entry.quote_symbols.insert(q.contract.normalized_symbol());
                }
            }
            for (const auto& b : entry.plan.bars) {
                enqueue(b.contract);
                if (!b.contract.symbol.empty()) {
                    entry.bar_symbols.insert(b.contract.normalized_symbol());
                }
            }
        }

        for (const auto& spec : to_resolve) {
            auto resolved = client_.resolve_contract(spec);
            if (!resolved) {
                return std::unexpected(
                    "failed to resolve contract '" + spec.contract_key() + "': " + resolved.error());
            }
            if (resolved->empty()) {
                return std::unexpected("no contract details returned for '" + spec.contract_key() + "'");
            }
            const ResolvedContract& primary = resolved->front();
            if (!primary.contract.symbol.empty()) {
                resolved_by_symbol_[primary.contract.normalized_symbol()] = primary;
            }
            if (primary.contract.con_id > 0) {
                resolved_by_conid_[primary.contract.con_id] = primary;
            }
        }
        return {};
    }

    Result<void> reconcile_state(bool force_refresh) {
        auto health = client_.health();
        if (!health) return std::unexpected("health check failed: " + health.error());
        if (!health->connected || !health->next_order_id.has_value()) {
            gateway_connected_ = false;
            return std::unexpected("broker is not connected to IB Gateway yet");
        }
        if (config_.require_trading_enabled && !health->risk.trading_enabled) {
            return std::unexpected("broker trading is disabled (require_trading_enabled=true)");
        }
        if (config_.require_trading_enabled && health->risk.kill_switch_tripped) {
            return std::unexpected(
                "broker kill-switch is tripped: " + health->risk.kill_switch_reason);
        }

        gateway_connected_ = true;
        default_account_ = health->default_account;
        risk_status_ = health->risk;
        pacing_stats_ = health->pacing;

        if (auto pos = client_.positions(force_refresh)) {
            positions_.clear();
            for (const auto& p : *pos) {
                if (p.position == 0.0) continue;
                positions_[make_position_key(p)] = p;
            }
        } else {
            return std::unexpected("failed to sync positions: " + pos.error());
        }

        if (auto accts = client_.accounts(false)) {
            accounts_ = std::move(*accts);
            if (default_account_.empty() && !accounts_.empty()) {
                default_account_ = accounts_.begin()->first;
            }
        }

        if (auto pnl_snap = client_.pnl(default_account_, false)) {
            if (pnl_snap->account_pnl) {
                account_pnl_[pnl_snap->account] = *pnl_snap->account_pnl;
            }
            for (const auto& pp : pnl_snap->positions) {
                if (pp.con_id > 0) position_pnl_[pp.con_id] = pp;
            }
        }

        if (auto open = client_.open_orders(force_refresh, false)) {
            for (const auto& ord : *open) {
                if (ord.order_id > 0) {
                    orders_[ord.order_id] = ord;
                }
                claim_reconciled_orders(ord);
            }
        } else {
            return std::unexpected("failed to sync open orders: " + open.error());
        }

        return {};
    }

    Result<QuoteStreamHandle> start_quote_subscription(
        std::size_t strategy_idx,
        const QuoteSubscription& raw_sub) {
        QuoteSubscription sub = raw_sub;
        sub.contract = enrich_contract(raw_sub.contract);
        auto handle = client_.subscribe_quote(sub);
        if (!handle) return std::unexpected(handle.error());

        QuoteStreamState state{};
        state.req_id = handle->req_id;
        state.owner_index = strategy_idx;
        state.spec = sub;
        state.resolved_contract = sub.contract;
        quote_streams_[handle->req_id] = std::move(state);

        auto& entry = strategies_.at(strategy_idx);
        entry.quote_req_ids.insert(handle->req_id);
        if (!sub.contract.symbol.empty()) {
            entry.quote_symbols.insert(sub.contract.normalized_symbol());
        }
        return handle;
    }

    Result<int> start_bar_subscription(
        std::size_t strategy_idx,
        const BarSubscription& raw_sub,
        bool is_reconnect,
        std::vector<BarData>* previous_closed = nullptr,
        std::string previous_last_closed_time = {}) {
        BarSubscription sub = raw_sub;
        sub.contract = enrich_contract(raw_sub.contract);

        BarsRequest req{};
        req.contract = sub.contract;
        req.end_date_time = "";
        req.duration = sub.duration;
        req.bar_size = sub.bar_size;
        req.what_to_show = sub.what_to_show;
        req.use_rth = sub.use_rth;
        req.format_date = 1;
        req.keep_up_to_date = sub.keep_up_to_date;

        auto resp = client_.fetch_bars(req);
        if (!resp) return std::unexpected(resp.error());

        BarStreamState stream{};
        stream.req_id = resp->req_id;
        stream.owner_index = strategy_idx;
        stream.spec = sub;
        stream.resolved_contract = sub.contract;
        if (previous_closed != nullptr) {
            stream.closed_bars = std::move(*previous_closed);
            stream.last_closed_time = std::move(previous_last_closed_time);
        }

        const std::size_t max_hist = std::max<std::size_t>(1, sub.max_history);
        const bool hold_last_as_forming =
            !config_.stream_bars_are_final &&
            sub.keep_up_to_date && sub.emit_on_bar_close && !resp->bars.empty();
        const std::size_t completed_end =
            hold_last_as_forming ? (resp->bars.size() - 1) : resp->bars.size();

        for (std::size_t i = 0; i < completed_end; ++i) {
            const BarData& bar = resp->bars[i];
            if (!stream.last_closed_time.empty() && bar.time <= stream.last_closed_time) {
                continue;
            }
            stream.closed_bars.push_back(bar);
            stream.last_closed_time = bar.time;
        }
        if (stream.closed_bars.size() > max_hist) {
            const auto excess = stream.closed_bars.size() - max_hist;
            stream.closed_bars.erase(
                stream.closed_bars.begin(),
                stream.closed_bars.begin() + static_cast<std::ptrdiff_t>(excess));
        }
        if (hold_last_as_forming) {
            const BarData& tail = resp->bars.back();
            if (stream.last_closed_time.empty() || tail.time > stream.last_closed_time) {
                stream.forming_bar = tail;
            }
        }

        const int req_id = resp->req_id;
        bar_streams_[req_id] = std::move(stream);

        auto& entry = strategies_.at(strategy_idx);
        entry.bar_req_ids.insert(req_id);
        if (!sub.contract.symbol.empty()) {
            entry.bar_symbols.insert(sub.contract.normalized_symbol());
        }

        if (!is_reconnect) {
            const auto& stored = bar_streams_.at(req_id);
            invoke_callback(
                strategy_idx,
                "on_warmup_bars",
                [&](Strategy& s, StrategyContext& ctx) {
                    s.on_warmup_bars(
                        ctx,
                        stored.resolved_contract,
                        std::span<const BarData>(stored.closed_bars));
                });
        }

        return req_id;
    }

    Result<void> establish_subscriptions(bool is_reconnect) {
        // Preserve closed bar history across reconnects so indicators have no gaps.
        std::map<std::pair<std::size_t, std::string>, std::pair<std::vector<BarData>, std::string>> saved_bars;
        if (is_reconnect) {
            for (auto& [_, stream] : bar_streams_) {
                saved_bars[{stream.owner_index, stream.resolved_contract.contract_key() + "|" + stream.spec.bar_size}] =
                    {std::move(stream.closed_bars), std::move(stream.last_closed_time)};
            }
        }

        quote_streams_.clear();
        bar_streams_.clear();
        for (auto& entry : strategies_) {
            entry.quote_req_ids.clear();
            entry.bar_req_ids.clear();
        }

        for (std::size_t i = 0; i < strategies_.size(); ++i) {
            auto& entry = strategies_[i];
            if (entry.state == StrategyState::Faulted || entry.state == StrategyState::Stopped) {
                continue;
            }
            for (const auto& q : entry.plan.quotes) {
                if (auto res = start_quote_subscription(i, q); !res) {
                    return std::unexpected(
                        "failed to subscribe quote for strategy '" + entry.id + "': " + res.error());
                }
            }
            for (const auto& b : entry.plan.bars) {
                const ContractSpec enriched = enrich_contract(b.contract);
                const auto key = std::make_pair(i, enriched.contract_key() + "|" + b.bar_size);
                std::vector<BarData>* prev_vec = nullptr;
                std::string prev_last_time;
                if (auto it = saved_bars.find(key); it != saved_bars.end()) {
                    prev_vec = &it->second.first;
                    prev_last_time = it->second.second;
                }
                if (auto res = start_bar_subscription(i, b, is_reconnect, prev_vec, std::move(prev_last_time)); !res) {
                    return std::unexpected(
                        "failed to subscribe bars for strategy '" + entry.id + "': " + res.error());
                }
            }
        }
        return {};
    }

    [[nodiscard]] std::vector<std::string> collect_subscribe_symbols() const {
        // Empty symbol filter subscribes to all symbols so dynamic mid-session streams
        // and non-symbol account/risk/order topics are never dropped by broker EventBus.
        return {};
    }

    void append_closed_bar(BarStreamState& stream, const BarData& completed) {
        if (!stream.last_closed_time.empty() && completed.time <= stream.last_closed_time) {
            return;
        }
        stream.closed_bars.push_back(completed);
        stream.last_closed_time = completed.time;
        const std::size_t max_hist = std::max<std::size_t>(1, stream.spec.max_history);
        if (stream.closed_bars.size() > max_hist) {
            stream.closed_bars.erase(stream.closed_bars.begin());
        }
    }

    void handle_tick_event(const TickEvent& tick) {
        if (tick.quote.has_value()) {
            cache_quote(*tick.quote);
        } else if (!tick.symbol.empty() || tick.con_id > 0) {
            QuoteSnapshot merged{};
            if (tick.con_id > 0 && quotes_by_conid_.contains(tick.con_id)) {
                merged = quotes_by_conid_.at(tick.con_id);
            } else if (!tick.symbol.empty() && quotes_by_symbol_.contains(tick.symbol)) {
                merged = quotes_by_symbol_.at(tick.symbol);
            }
            merged.req_id = tick.req_id;
            if (!tick.symbol.empty()) merged.symbol = tick.symbol;
            if (tick.con_id > 0) merged.con_id = tick.con_id;
            if (tick.bid) merged.bid = tick.bid;
            if (tick.ask) merged.ask = tick.ask;
            if (tick.bid_size) merged.bid_size = tick.bid_size;
            if (tick.ask_size) merged.ask_size = tick.ask_size;
            if (tick.price) merged.last = tick.price;
            if (tick.size) merged.last_size = tick.size;
            if (tick.timestamp_value) merged.last_timestamp = tick.timestamp_value;
            merged.updated_at_ms = tick.header.ts_ms > 0 ? tick.header.ts_ms : now_ms();
            cache_quote(merged);
        }

        if (tick.req_id > 0) {
            if (const auto it = quote_streams_.find(tick.req_id); it != quote_streams_.end()) {
                invoke_callback(it->second.owner_index, "on_tick", [&](Strategy& s, StrategyContext& ctx) {
                    s.on_tick(ctx, tick);
                });
                return;
            }
        }

        for (std::size_t i = 0; i < strategies_.size(); ++i) {
            const auto& entry = strategies_[i];
            if (entry.state != StrategyState::Running) continue;
            if (entry.quote_symbols.contains(tick.symbol)) {
                invoke_callback(i, "on_tick", [&](Strategy& s, StrategyContext& ctx) {
                    s.on_tick(ctx, tick);
                });
            }
        }
    }

    void dispatch_bar_to_stream(BarStreamState& stream, const BarEvent& raw_event) {
        const std::size_t idx = stream.owner_index;
        BarEvent base = raw_event;
        base.contract = stream.resolved_contract;
        if (base.symbol.empty()) {
            base.symbol = stream.resolved_contract.normalized_symbol();
        }

        if (config_.stream_bars_are_final || !stream.spec.emit_on_bar_close) {
            append_closed_bar(stream, raw_event.bar);
            base.closed = true;
            invoke_callback(idx, "on_bar", [&](Strategy& s, StrategyContext& ctx) {
                s.on_bar(ctx, base);
            });
            return;
        }

        if (!stream.forming_bar.has_value()) {
            stream.forming_bar = raw_event.bar;
            base.closed = false;
            invoke_callback(idx, "on_bar_update", [&](Strategy& s, StrategyContext& ctx) {
                s.on_bar_update(ctx, base);
            });
            return;
        }

        if (raw_event.bar.time == stream.forming_bar->time) {
            stream.forming_bar = raw_event.bar;
            base.closed = false;
            invoke_callback(idx, "on_bar_update", [&](Strategy& s, StrategyContext& ctx) {
                s.on_bar_update(ctx, base);
            });
            return;
        }

        if (raw_event.bar.time > stream.forming_bar->time) {
            const BarData completed = *stream.forming_bar;
            append_closed_bar(stream, completed);
            stream.forming_bar = raw_event.bar;

            BarEvent closed_evt = base;
            closed_evt.bar = completed;
            closed_evt.closed = true;
            invoke_callback(idx, "on_bar", [&](Strategy& s, StrategyContext& ctx) {
                s.on_bar(ctx, closed_evt);
            });

            BarEvent forming_evt = base;
            forming_evt.bar = raw_event.bar;
            forming_evt.closed = false;
            invoke_callback(idx, "on_bar_update", [&](Strategy& s, StrategyContext& ctx) {
                s.on_bar_update(ctx, forming_evt);
            });
        }
    }

    void handle_bar_event(const BarEvent& bar_evt) {
        if (bar_evt.req_id > 0) {
            if (const auto it = bar_streams_.find(bar_evt.req_id); it != bar_streams_.end()) {
                dispatch_bar_to_stream(it->second, bar_evt);
                return;
            }
        }

        bool matched_stream = false;
        for (auto& [_, stream] : bar_streams_) {
            if (stream.resolved_contract.normalized_symbol() == bar_evt.symbol) {
                dispatch_bar_to_stream(stream, bar_evt);
                matched_stream = true;
            }
        }
        if (matched_stream) return;

        for (std::size_t i = 0; i < strategies_.size(); ++i) {
            const auto& entry = strategies_[i];
            if (entry.state != StrategyState::Running) continue;
            if (entry.bar_symbols.contains(bar_evt.symbol)) {
                invoke_callback(i, "on_bar", [&](Strategy& s, StrategyContext& ctx) {
                    s.on_bar(ctx, bar_evt);
                });
            }
        }
    }

    BrokerClient& client_;
    EngineConfig config_;

    std::vector<StrategyEntry> strategies_{};
    bool initialized_ = false;
    bool shutdown_done_ = false;
    bool gateway_connected_ = false;
    bool abort_engine_ = false;
    std::string abort_error_{};

    std::string default_account_{};
    RiskStatus risk_status_{};
    PacingStats pacing_stats_{};
    std::unordered_map<std::string, ResolvedContract> resolved_by_symbol_{};
    std::unordered_map<std::int64_t, ResolvedContract> resolved_by_conid_{};
    std::unordered_map<std::string, QuoteSnapshot> quotes_by_symbol_{};
    std::unordered_map<std::int64_t, QuoteSnapshot> quotes_by_conid_{};
    std::map<PositionKey, Position> positions_{};
    std::map<std::string, AccountSummary> accounts_{};
    std::map<std::string, AccountPnL> account_pnl_{};
    std::map<std::int64_t, PositionPnL> position_pnl_{};
    std::map<long, OrderRecord> orders_{};
    std::map<std::string, ExecutionRecord> executions_{};
    std::map<int, QuoteStreamState> quote_streams_{};
    std::map<int, BarStreamState> bar_streams_{};
};

StrategyEngine::StrategyEngine(BrokerClient& client, EngineConfig config)
    : impl_(std::make_unique<Impl>(client, std::move(config))) {}

StrategyEngine::~StrategyEngine() {
    if (impl_ && impl_->initialized_ && !impl_->shutdown_done_) {
        shutdown();
    }
}

Result<void> StrategyEngine::add_strategy(std::unique_ptr<Strategy> strategy) {
    if (!strategy) {
        return std::unexpected("cannot add null Strategy instance");
    }
    if (impl_->initialized_) {
        return std::unexpected("cannot add strategies after StrategyEngine::initialize()");
    }
    const std::string id(strategy->id());
    if (id.empty()) {
        return std::unexpected("strategy id() must not be empty");
    }
    const std::string prefix = sanitize_id_token(id, 24) + ":";
    for (const auto& existing : impl_->strategies_) {
        if (existing.id == id) {
            return std::unexpected("duplicate strategy id '" + id + "'");
        }
        if (existing.id_prefix == prefix) {
            return std::unexpected(
                "strategy id '" + id + "' collides on order prefix '" + prefix + "' with '" + existing.id + "'");
        }
    }

    Impl::StrategyEntry entry{};
    entry.id = id;
    entry.id_prefix = prefix;
    entry.instance = std::move(strategy);
    entry.state = StrategyState::Registered;
    impl_->strategies_.push_back(std::move(entry));
    return {};
}

std::size_t StrategyEngine::strategy_count() const noexcept {
    return impl_->strategies_.size();
}

std::size_t StrategyEngine::active_strategy_count() const noexcept {
    std::size_t count = 0;
    for (const auto& entry : impl_->strategies_) {
        if (entry.state == StrategyState::Running) ++count;
    }
    return count;
}

std::optional<StrategyState> StrategyEngine::strategy_state(std::string_view strategy_id) const {
    for (const auto& entry : impl_->strategies_) {
        if (entry.id == strategy_id) return entry.state;
    }
    return std::nullopt;
}

Result<void> StrategyEngine::initialize() {
    if (impl_->strategies_.empty()) {
        return std::unexpected("StrategyEngine requires at least one registered Strategy");
    }
    if (impl_->initialized_) {
        return {};
    }

    impl_->shutdown_done_ = false;
    impl_->abort_engine_ = false;
    impl_->abort_error_.clear();

    if (auto rec = impl_->reconcile_state(/*force_refresh=*/false); !rec) {
        return rec;
    }
    if (auto res = impl_->resolve_declared_contracts(); !res) {
        return res;
    }
    // Re-claim any open orders now that strategy entries exist
    for (const auto& [_, ord] : impl_->orders_) {
        impl_->claim_reconciled_orders(ord);
    }

    for (auto& entry : impl_->strategies_) {
        if (entry.state == StrategyState::Registered) {
            entry.state = StrategyState::Running;
        }
    }

    if (auto subs = impl_->establish_subscriptions(/*is_reconnect=*/false); !subs) {
        return subs;
    }
    if (impl_->abort_engine_) {
        return std::unexpected(impl_->abort_error_);
    }

    impl_->initialized_ = true;
    for (std::size_t i = 0; i < impl_->strategies_.size(); ++i) {
        impl_->invoke_callback(i, "on_start", [](Strategy& s, StrategyContext& ctx) {
            s.on_start(ctx);
        });
        if (impl_->abort_engine_) {
            return std::unexpected(impl_->abort_error_);
        }
    }
    return {};
}

void StrategyEngine::process_event(const BrokerEvent& event) {
    if (impl_->abort_engine_) return;

    std::visit([this](const auto& ev) {
        using T = std::decay_t<decltype(ev)>;

        if constexpr (std::is_same_v<T, TickEvent>) {
            impl_->handle_tick_event(ev);
        } else if constexpr (std::is_same_v<T, BarEvent>) {
            impl_->handle_bar_event(ev);
        } else if constexpr (std::is_same_v<T, PositionEvent>) {
            impl_->positions_.clear();
            for (const auto& p : ev.positions) {
                if (p.position == 0.0) continue;
                impl_->positions_[make_position_key(p)] = p;
            }
            for (std::size_t i = 0; i < impl_->strategies_.size(); ++i) {
                impl_->invoke_callback(i, "on_position", [&](Strategy& s, StrategyContext& ctx) {
                    s.on_position(ctx, std::span<const Position>(ev.positions));
                });
            }
        } else if constexpr (std::is_same_v<T, AccountEvent>) {
            if (!ev.account.account.empty()) {
                impl_->accounts_[ev.account.account] = ev.account;
                if (impl_->default_account_.empty()) {
                    impl_->default_account_ = ev.account.account;
                }
            }
            if (ev.account.net_liquidation) {
                impl_->risk_status_.last_net_liquidation = ev.account.net_liquidation;
            }
            for (std::size_t i = 0; i < impl_->strategies_.size(); ++i) {
                impl_->invoke_callback(i, "on_account", [&](Strategy& s, StrategyContext& ctx) {
                    s.on_account(ctx, ev.account);
                });
            }
        } else if constexpr (std::is_same_v<T, PnLEvent>) {
            if (ev.is_position && ev.position_pnl.has_value()) {
                const auto& pp = *ev.position_pnl;
                if (pp.con_id > 0) {
                    impl_->position_pnl_[pp.con_id] = pp;
                    for (auto& [_, pos] : impl_->positions_) {
                        if (pos.con_id == pp.con_id) {
                            pos.daily_pnl = pp.daily_pnl;
                            pos.unrealized_pnl = pp.unrealized_pnl;
                            pos.realized_pnl = pp.realized_pnl;
                            pos.market_value = pp.value;
                        }
                    }
                }
                for (std::size_t i = 0; i < impl_->strategies_.size(); ++i) {
                    impl_->invoke_callback(i, "on_position_pnl", [&](Strategy& s, StrategyContext& ctx) {
                        s.on_position_pnl(ctx, pp);
                    });
                }
            } else if (!ev.is_position && ev.account_pnl.has_value()) {
                const auto& ap = *ev.account_pnl;
                if (!ap.account.empty()) {
                    impl_->account_pnl_[ap.account] = ap;
                }
                if (ap.daily_pnl) {
                    impl_->risk_status_.last_daily_pnl = ap.daily_pnl;
                }
                for (std::size_t i = 0; i < impl_->strategies_.size(); ++i) {
                    impl_->invoke_callback(i, "on_account_pnl", [&](Strategy& s, StrategyContext& ctx) {
                        s.on_account_pnl(ctx, ap);
                    });
                }
            }
        } else if constexpr (std::is_same_v<T, OrderStatusEvent>) {
            if (ev.order.order_id > 0) {
                impl_->orders_[ev.order.order_id] = ev.order;
            }
            impl_->claim_reconciled_orders(ev.order);
            for (std::size_t i = 0; i < impl_->strategies_.size(); ++i) {
                const auto& entry = impl_->strategies_[i];
                if (entry.state != StrategyState::Running) continue;
                if (impl_->strategy_owns_order(entry, ev.order.order_id, ev.order.client_order_id) ||
                    entry.instance->receive_unowned_orders()) {
                    impl_->invoke_callback(i, "on_order_status", [&](Strategy& s, StrategyContext& ctx) {
                        s.on_order_status(ctx, ev.order);
                    });
                }
            }
        } else if constexpr (std::is_same_v<T, ExecutionEvent>) {
            if (!ev.execution.exec_id.empty()) {
                impl_->executions_[ev.execution.exec_id] = ev.execution;
            }
            for (auto& entry : impl_->strategies_) {
                if (!ev.execution.client_order_id.empty() &&
                    ev.execution.client_order_id.starts_with(entry.id_prefix)) {
                    if (ev.execution.order_id > 0) entry.owned_order_ids.insert(ev.execution.order_id);
                    entry.owned_client_order_ids.insert(ev.execution.client_order_id);
                }
            }
            for (std::size_t i = 0; i < impl_->strategies_.size(); ++i) {
                const auto& entry = impl_->strategies_[i];
                if (entry.state != StrategyState::Running) continue;
                if (impl_->strategy_owns_order(
                        entry,
                        ev.execution.order_id,
                        ev.execution.client_order_id) ||
                    entry.instance->receive_unowned_orders()) {
                    impl_->invoke_callback(i, "on_execution", [&](Strategy& s, StrategyContext& ctx) {
                        s.on_execution(ctx, ev.execution);
                    });
                }
            }
        } else if constexpr (std::is_same_v<T, CommissionEvent>) {
            CommissionEvent enriched = ev;
            long order_id = 0;
            std::string client_order_id;
            if (auto it = impl_->executions_.find(ev.exec_id); it != impl_->executions_.end()) {
                it->second.commission = ev.commission_and_fees;
                if (!ev.currency.empty()) it->second.commission_currency = ev.currency;
                if (ev.realized_pnl) it->second.realized_pnl = ev.realized_pnl;
                enriched.execution = it->second;
                order_id = it->second.order_id;
                client_order_id = it->second.client_order_id;
            }
            for (std::size_t i = 0; i < impl_->strategies_.size(); ++i) {
                const auto& entry = impl_->strategies_[i];
                if (entry.state != StrategyState::Running) continue;
                if (impl_->strategy_owns_order(entry, order_id, client_order_id) ||
                    entry.instance->receive_unowned_orders()) {
                    impl_->invoke_callback(i, "on_commission", [&](Strategy& s, StrategyContext& ctx) {
                        s.on_commission(ctx, enriched);
                    });
                }
            }
        } else if constexpr (std::is_same_v<T, ConnectionEvent>) {
            if (!ev.connected) {
                impl_->gateway_connected_ = false;
                for (std::size_t i = 0; i < impl_->strategies_.size(); ++i) {
                    impl_->invoke_callback(i, "on_connection", [&](Strategy& s, StrategyContext& ctx) {
                        s.on_connection(ctx, ev);
                    });
                }
            } else {
                const bool session_reset =
                    !impl_->gateway_connected_ ||
                    ev.server_version.has_value() ||
                    (ev.code.has_value() && *ev.code == 1101);
                impl_->gateway_connected_ = true;
                if (session_reset && impl_->initialized_) {
                    if (auto rec = impl_->reconcile_state(/*force_refresh=*/false); !rec) {
                        spdlog::warn("reconnect state reconciliation failed: {}", rec.error());
                    }
                    if (auto subs = impl_->establish_subscriptions(/*is_reconnect=*/true); !subs) {
                        spdlog::warn("reconnect stream resubscription failed: {}", subs.error());
                    }
                }
                for (std::size_t i = 0; i < impl_->strategies_.size(); ++i) {
                    impl_->invoke_callback(i, "on_connection", [&](Strategy& s, StrategyContext& ctx) {
                        s.on_connection(ctx, ev);
                    });
                }
            }
        } else if constexpr (std::is_same_v<T, RiskEvent>) {
            if (ev.type == RiskEventType::KillSwitchTripped) {
                impl_->risk_status_.kill_switch_tripped = true;
                impl_->risk_status_.kill_switch_reason = ev.reason;
                if (ev.daily_pnl) impl_->risk_status_.last_daily_pnl = ev.daily_pnl;
            } else if (ev.type == RiskEventType::SubscriberLag) {
                spdlog::warn("subscriber lag detected ({} dropped events); resyncing state", ev.dropped_events);
                if (auto rec = impl_->reconcile_state(/*force_refresh=*/false); !rec) {
                    spdlog::warn("post-lag state resync failed: {}", rec.error());
                }
            } else if (ev.type == RiskEventType::StreamError && ev.stream_req_id.has_value()) {
                const int dead_id = *ev.stream_req_id;
                impl_->quote_streams_.erase(dead_id);
                impl_->bar_streams_.erase(dead_id);
                for (auto& entry : impl_->strategies_) {
                    entry.quote_req_ids.erase(dead_id);
                    entry.bar_req_ids.erase(dead_id);
                }
            }

            for (std::size_t i = 0; i < impl_->strategies_.size(); ++i) {
                impl_->invoke_callback(i, "on_risk", [&](Strategy& s, StrategyContext& ctx) {
                    s.on_risk(ctx, ev);
                });
            }

            if (ev.type == RiskEventType::KillSwitchTripped && impl_->config_.stop_strategies_on_kill_switch) {
                for (std::size_t i = 0; i < impl_->strategies_.size(); ++i) {
                    auto& entry = impl_->strategies_[i];
                    if (entry.state == StrategyState::Running) {
                        impl_->invoke_callback(i, "on_stop", [](Strategy& s, StrategyContext& ctx) {
                            s.on_stop(ctx);
                        });
                        if (entry.state == StrategyState::Running) {
                            entry.state = StrategyState::Stopped;
                        }
                    }
                }
            }
        }
    }, event);
}

void StrategyEngine::poll_timers() {
    if (!impl_->initialized_ || impl_->abort_engine_) return;
    for (std::size_t i = 0; i < impl_->strategies_.size(); ++i) {
        impl_->invoke_callback(i, "on_timer", [](Strategy& s, StrategyContext& ctx) {
            s.on_timer(ctx);
        });
        if (impl_->abort_engine_) break;
    }
}

void StrategyEngine::shutdown() {
    if (impl_->shutdown_done_) return;
    impl_->shutdown_done_ = true;

    for (std::size_t i = 0; i < impl_->strategies_.size(); ++i) {
        auto& entry = impl_->strategies_[i];
        if (entry.state == StrategyState::Running) {
            Impl::ContextView ctx(*impl_, i);
            try {
                entry.instance->on_stop(ctx);
            } catch (const std::exception& error) {
                spdlog::error("[{}] exception in on_stop: {}", entry.id, error.what());
            } catch (...) {
                spdlog::error("[{}] unknown exception in on_stop", entry.id);
            }
            if (impl_->config_.cancel_orders_on_shutdown) {
                if (auto res = ctx.cancel_strategy_orders(); !res) {
                    spdlog::warn("[{}] cancel_orders_on_shutdown failed: {}", entry.id, res.error());
                }
            }
            entry.state = StrategyState::Stopped;
        }
    }

    for (const auto& [req_id, _] : impl_->quote_streams_) {
        (void)impl_->client_.unsubscribe_quote(req_id);
    }
    for (const auto& [req_id, _] : impl_->bar_streams_) {
        (void)impl_->client_.unsubscribe_bars(req_id);
    }
    impl_->quote_streams_.clear();
    impl_->bar_streams_.clear();
}

Result<void> StrategyEngine::run(std::stop_token stop_token) {
    if (impl_->strategies_.empty()) {
        return std::unexpected("StrategyEngine requires at least one registered Strategy");
    }

    std::mutex sleep_mutex;
    std::condition_variable_any sleep_cv;
    const auto wait_backoff = [&](std::chrono::milliseconds& backoff) {
        std::unique_lock lock(sleep_mutex);
        sleep_cv.wait_for(lock, stop_token, backoff, [] { return false; });
        backoff = std::min(backoff * 2, impl_->config_.reconnect_backoff_max);
    };

    std::unique_ptr<EventStream> stream;
    std::stop_callback close_stream_on_stop(stop_token, [&stream] {
        if (stream) stream->close();
    });

    std::chrono::milliseconds backoff = impl_->config_.reconnect_backoff_initial;

    // 1. Subscribe push stream and complete initial handshake/warmup with backoff.
    while (!stop_token.stop_requested()) {
        if (!stream) {
            auto sub = impl_->client_.subscribe_events({}, impl_->collect_subscribe_symbols());
            if (!sub) {
                spdlog::warn("waiting for broker event stream: {}", sub.error());
                wait_backoff(backoff);
                continue;
            }
            stream = std::move(*sub);
        }

        if (!impl_->initialized_) {
            auto init = initialize();
            if (!init) {
                if (impl_->abort_engine_) {
                    stream->close();
                    shutdown();
                    return std::unexpected(init.error());
                }
                spdlog::warn("waiting for broker readiness: {}", init.error());
                wait_backoff(backoff);
                continue;
            }
        }

        backoff = impl_->config_.reconnect_backoff_initial;
        break;
    }

    auto next_timer_at = std::chrono::steady_clock::now() + impl_->config_.timer_interval;

    // 2. Main event & timer dispatch loop.
    while (!stop_token.stop_requested() && !impl_->abort_engine_ && active_strategy_count() > 0) {
        if (!stream) {
            auto sub = impl_->client_.subscribe_events({}, impl_->collect_subscribe_symbols());
            if (!sub) {
                spdlog::warn("IPC event stream reconnect failed: {}", sub.error());
                wait_backoff(backoff);
                continue;
            }
            stream = std::move(*sub);
            backoff = impl_->config_.reconnect_backoff_initial;

            // Re-reconcile state and re-establish market data streams after IPC reconnect.
            if (auto rec = impl_->reconcile_state(/*force_refresh=*/false); rec) {
                (void)impl_->establish_subscriptions(/*is_reconnect=*/true);
            }
        }

        const auto now = std::chrono::steady_clock::now();
        auto wait_for = impl_->config_.timer_interval;
        if (now >= next_timer_at) {
            wait_for = std::chrono::milliseconds{0};
        } else {
            wait_for = std::chrono::duration_cast<std::chrono::milliseconds>(next_timer_at - now);
        }

        auto next = stream->next_event(wait_for);
        if (!next) {
            if (stop_token.stop_requested()) break;
            spdlog::warn("IPC event stream disconnected: {}", next.error());
            stream.reset();
            impl_->gateway_connected_ = false;
            continue;
        }

        if (next->has_value()) {
            process_event(**next);
        }

        if (std::chrono::steady_clock::now() >= next_timer_at) {
            poll_timers();
            next_timer_at = std::chrono::steady_clock::now() + impl_->config_.timer_interval;
        }
    }

    if (stream) {
        stream->close();
        stream.reset();
    }
    shutdown();

    if (impl_->abort_engine_) {
        return std::unexpected(impl_->abort_error_);
    }
    return {};
}

} // namespace strategy
