#pragma once

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace strategy {

template <typename T>
using Result = std::expected<T, std::string>;

[[nodiscard]] std::int64_t now_epoch_ms() noexcept;
[[nodiscard]] std::string to_upper_ascii(std::string_view value);
[[nodiscard]] std::string to_lower_ascii(std::string_view value);

enum class Side {
    Buy,
    Sell,
};

[[nodiscard]] std::string_view to_string(Side side) noexcept;
[[nodiscard]] Result<Side> parse_side(std::string_view raw);
[[nodiscard]] constexpr Side opposite_side(Side side) noexcept {
    return side == Side::Buy ? Side::Sell : Side::Buy;
}

enum class OrderType {
    Market,
    Limit,
    Stop,
    StopLimit,
};

[[nodiscard]] std::string_view to_string(OrderType type) noexcept;
[[nodiscard]] Result<OrderType> parse_order_type(std::string_view raw);

enum class TimeInForce {
    Day,
    Gtc,
    Ioc,
    Fok,
};

[[nodiscard]] std::string_view to_string(TimeInForce tif) noexcept;
[[nodiscard]] Result<TimeInForce> parse_tif(std::string_view raw);

struct ContractSpec {
    std::int64_t con_id = 0;
    std::string symbol{};
    std::string sec_type = "STK";
    std::string exchange = "SMART";
    std::string primary_exchange{};
    std::string currency = "USD";
    std::string last_trade_date_or_contract_month{};
    double strike = 0.0;
    std::string right{};
    std::string multiplier{};
    std::string local_symbol{};
    std::string trading_class{};

    [[nodiscard]] static ContractSpec stock(
        std::string symbol,
        std::string exchange = "SMART",
        std::string currency = "USD");

    [[nodiscard]] static ContractSpec future(
        std::string symbol,
        std::string contract_month,
        std::string exchange,
        std::string currency = "USD",
        std::string multiplier = "");

    [[nodiscard]] std::string normalized_symbol() const;
    [[nodiscard]] std::string contract_key() const;
    [[nodiscard]] bool matches(const ContractSpec& other) const;
};

void to_json(nlohmann::json& j, const ContractSpec& c);
void from_json(const nlohmann::json& j, ContractSpec& c);

struct Position {
    std::string account{};
    std::int64_t con_id = 0;
    std::string symbol{};
    std::string sec_type{};
    std::string exchange{};
    std::string currency{};
    double position = 0.0;
    double avg_cost = 0.0;
    std::optional<double> market_value{};
    std::optional<double> daily_pnl{};
    std::optional<double> unrealized_pnl{};
    std::optional<double> realized_pnl{};

    [[nodiscard]] bool matches(const ContractSpec& contract) const;
};

void to_json(nlohmann::json& j, const Position& p);
void from_json(const nlohmann::json& j, Position& p);

struct AccountSummary {
    std::string account{};
    std::string base_currency{};
    std::optional<double> net_liquidation{};
    std::optional<double> buying_power{};
    std::optional<double> available_funds{};
    std::optional<double> init_margin_req{};
    std::optional<double> maint_margin_req{};
    std::optional<double> excess_liquidity{};
    std::optional<double> gross_position_value{};
    std::optional<double> total_cash_value{};
    std::map<std::string, double> cash_by_currency{};
    std::int64_t updated_at_ms = 0;
};

void to_json(nlohmann::json& j, const AccountSummary& a);
void from_json(const nlohmann::json& j, AccountSummary& a);

struct AccountPnL {
    std::string account{};
    std::optional<double> daily_pnl{};
    std::optional<double> unrealized_pnl{};
    std::optional<double> realized_pnl{};
    std::int64_t updated_at_ms = 0;
};

void to_json(nlohmann::json& j, const AccountPnL& p);
void from_json(const nlohmann::json& j, AccountPnL& p);

struct PositionPnL {
    std::string account{};
    std::int64_t con_id = 0;
    std::string symbol{};
    double position = 0.0;
    std::optional<double> daily_pnl{};
    std::optional<double> unrealized_pnl{};
    std::optional<double> realized_pnl{};
    std::optional<double> value{};
    std::int64_t updated_at_ms = 0;
};

void to_json(nlohmann::json& j, const PositionPnL& p);
void from_json(const nlohmann::json& j, PositionPnL& p);

struct PnLSnapshot {
    std::string account{};
    std::optional<AccountPnL> account_pnl{};
    std::vector<PositionPnL> positions{};
    bool kill_switch_tripped = false;
};

void from_json(const nlohmann::json& j, PnLSnapshot& s);

struct ResolvedContract {
    ContractSpec contract{};
    std::string market_name{};
    std::string long_name{};
    double min_tick = 0.0;
    std::string order_types{};
    std::string valid_exchanges{};
    std::string industry{};
    std::string category{};
    std::string subcategory{};
    std::string time_zone_id{};
    std::string trading_hours{};
    std::string liquid_hours{};
    int under_con_id = 0;
    int price_magnifier = 0;

    [[nodiscard]] double round_price(double price) const noexcept;
};

void to_json(nlohmann::json& j, const ResolvedContract& r);
void from_json(const nlohmann::json& j, ResolvedContract& r);

struct QuoteSnapshot {
    int req_id = 0;
    std::string symbol{};
    std::int64_t con_id = 0;
    std::string sec_type{};
    std::string currency{};
    std::optional<double> bid{};
    std::optional<double> bid_size{};
    std::optional<double> ask{};
    std::optional<double> ask_size{};
    std::optional<double> last{};
    std::optional<double> last_size{};
    std::optional<double> open{};
    std::optional<double> high{};
    std::optional<double> low{};
    std::optional<double> close{};
    std::optional<double> volume{};
    std::optional<std::string> last_timestamp{};
    std::int64_t updated_at_ms = 0;

    [[nodiscard]] std::optional<double> mid_price() const noexcept;
    [[nodiscard]] std::optional<double> reference_price(std::string_view action = "") const;
    [[nodiscard]] std::optional<double> reference_price(Side side) const;
};

void to_json(nlohmann::json& j, const QuoteSnapshot& q);
void from_json(const nlohmann::json& j, QuoteSnapshot& q);

struct QuoteStreamHandle {
    int req_id = 0;
    bool streaming = false;
    std::string mode{};
    std::string tick_type{};
    std::string symbol{};
};

void from_json(const nlohmann::json& j, QuoteStreamHandle& h);

struct BarData {
    std::string time{};
    double open = 0.0;
    double high = 0.0;
    double low = 0.0;
    double close = 0.0;
    double volume = 0.0;
    int count = 0;
    double wap = 0.0;
};

void to_json(nlohmann::json& j, const BarData& b);
void from_json(const nlohmann::json& j, BarData& b);

struct BarsRequest {
    ContractSpec contract{};
    std::string end_date_time{};
    std::string duration = "1 D";
    std::string bar_size = "5 mins";
    std::string what_to_show = "TRADES";
    bool use_rth = true;
    int format_date = 1;
    bool keep_up_to_date = false;
};

struct BarsResponse {
    int req_id = 0;
    bool streaming = false;
    ContractSpec contract{};
    std::string start_date{};
    std::string end_date{};
    std::vector<BarData> bars{};
};

void to_json(nlohmann::json& j, const BarsResponse& r);
void from_json(const nlohmann::json& j, BarsResponse& r);

struct OrderRequest {
    std::string client_order_id{};
    ContractSpec contract{};
    std::string action = "BUY";
    double quantity = 0.0;
    std::string order_type = "LMT";
    std::optional<double> limit_price{};
    std::optional<double> stop_price{};
    std::string tif = "DAY";
    bool outside_rth = false;
    std::string account{};
    std::optional<double> take_profit_price{};
    std::optional<double> stop_loss_price{};
    std::optional<double> stop_loss_limit_price{};
    std::string child_tif = "GTC";

    [[nodiscard]] bool is_bracket() const noexcept {
        return take_profit_price.has_value() || stop_loss_price.has_value();
    }
};

void to_json(nlohmann::json& j, const OrderRequest& r);
void from_json(const nlohmann::json& j, OrderRequest& r);

class OrderBuilder {
public:
    OrderBuilder(Side side, ContractSpec contract, double quantity);

    [[nodiscard]] static OrderBuilder buy(ContractSpec contract, double quantity);
    [[nodiscard]] static OrderBuilder sell(ContractSpec contract, double quantity);

    OrderBuilder& client_id(std::string id);
    OrderBuilder& market();
    OrderBuilder& limit(double price);
    OrderBuilder& stop(double stop_price);
    OrderBuilder& stop_limit(double stop_price, double limit_price);
    OrderBuilder& tif(TimeInForce value);
    OrderBuilder& outside_rth(bool allow = true);
    OrderBuilder& account(std::string acct);
    OrderBuilder& take_profit(double price);
    OrderBuilder& stop_loss(double stop_price, std::optional<double> limit_price = std::nullopt);
    OrderBuilder& bracket(
        double take_profit_price,
        double stop_loss_price,
        TimeInForce child_tif = TimeInForce::Gtc);

    [[nodiscard]] OrderRequest build() const;

private:
    OrderRequest req_{};
};

struct OrderRecord {
    long order_id = 0;
    long long perm_id = 0;
    long parent_id = 0;
    int client_id = 0;
    std::string client_order_id{};
    std::string account{};
    ContractSpec contract{};
    std::string action{};
    std::string order_type{};
    double total_quantity = 0.0;
    std::optional<double> limit_price{};
    std::optional<double> stop_price{};
    std::string tif{};
    std::string status{};
    double filled = 0.0;
    double remaining = 0.0;
    double avg_fill_price = 0.0;
    double last_fill_price = 0.0;
    std::string why_held{};
    std::string warning_text{};
    bool is_bracket_exit_leg = false;
    std::int64_t updated_at_ms = 0;

    [[nodiscard]] bool is_terminal() const noexcept {
        return status == "Filled" || status == "Cancelled" ||
               status == "ApiCancelled" || status == "Inactive";
    }

    [[nodiscard]] bool is_working() const noexcept {
        return !is_terminal();
    }

    [[nodiscard]] double working_quantity() const noexcept;
};

void to_json(nlohmann::json& j, const OrderRecord& o);
void from_json(const nlohmann::json& j, OrderRecord& o);

struct PlaceOrderResult {
    long order_id = 0;
    std::optional<long> take_profit_order_id{};
    std::optional<long> stop_loss_order_id{};
    std::string client_order_id{};
    std::string status{};
    std::vector<OrderRecord> orders{};
};

void to_json(nlohmann::json& j, const PlaceOrderResult& r);
void from_json(const nlohmann::json& j, PlaceOrderResult& r);

struct CancelOrderResult {
    long order_id = 0;
    std::string status{};
};

void to_json(nlohmann::json& j, const CancelOrderResult& r);
void from_json(const nlohmann::json& j, CancelOrderResult& r);

struct ExecutionRecord {
    std::string exec_id{};
    long order_id = 0;
    long long perm_id = 0;
    int client_id = 0;
    std::string client_order_id{};
    std::string account{};
    ContractSpec contract{};
    std::string side{};
    double shares = 0.0;
    double price = 0.0;
    double cum_qty = 0.0;
    double avg_price = 0.0;
    std::string exchange{};
    std::string time{};
    std::optional<double> commission{};
    std::optional<std::string> commission_currency{};
    std::optional<double> realized_pnl{};
};

void to_json(nlohmann::json& j, const ExecutionRecord& e);
void from_json(const nlohmann::json& j, ExecutionRecord& e);

struct ExecutionsFilter {
    int client_id = 0;
    std::string account{};
    std::string time{};
    std::string symbol{};
    std::string sec_type{};
    std::string exchange{};
    std::string side{};
};

struct PacingStats {
    std::size_t messages_last_1s = 0;
    std::size_t max_messages_per_1s = 0;
    std::size_t historical_last_10m = 0;
    std::size_t max_historical_per_10m = 0;
    std::size_t active_mkt_data_lines = 0;
    std::size_t max_mkt_data_lines = 0;
    std::size_t active_tick_by_tick_lines = 0;
    std::size_t max_tick_by_tick_lines = 0;
    std::size_t active_bar_streams = 0;
    std::uint64_t violations = 0;
    std::int64_t cooldown_remaining_ms = 0;
};

void to_json(nlohmann::json& j, const PacingStats& s);
void from_json(const nlohmann::json& j, PacingStats& s);

struct RiskStatus {
    bool trading_enabled = false;
    bool allow_trading = false;
    bool read_only_api = true;
    bool kill_switch_tripped = false;
    std::string kill_switch_reason{};
    std::optional<double> last_daily_pnl{};
    std::optional<double> last_net_liquidation{};
    double max_order_notional = 0.0;
    double max_position_size = 0.0;
    double max_daily_drawdown = 0.0;
    double max_daily_drawdown_pct = 0.0;
    std::vector<std::string> symbol_allowlist{};
    std::size_t tracked_client_order_ids = 0;
};

void to_json(nlohmann::json& j, const RiskStatus& r);
void from_json(const nlohmann::json& j, RiskStatus& r);

struct RiskSnapshot {
    RiskStatus risk{};
    PacingStats pacing{};
};

void from_json(const nlohmann::json& j, RiskSnapshot& s);

struct HealthSnapshot {
    bool connected = false;
    std::optional<int> server_version{};
    std::optional<long> next_order_id{};
    std::string default_account{};
    std::size_t position_count = 0;
    std::size_t account_count = 0;
    std::size_t open_order_count = 0;
    std::size_t execution_count = 0;
    std::size_t subscriber_count = 0;
    RiskStatus risk{};
    PacingStats pacing{};
    std::optional<std::string> last_error{};
};

void from_json(const nlohmann::json& j, HealthSnapshot& h);

// --- Declarative Strategy Subscriptions ---

struct QuoteSubscription {
    ContractSpec contract{};
    std::string tick_by_tick{}; // "" = L1 mkt_data; or "Last", "AllLast", "BidAsk", "MidPoint"
    int number_of_ticks = 0;
    bool ignore_size = false;
    std::string generic_ticks{};
};

struct BarSubscription {
    ContractSpec contract{};
    std::string duration = "1 D";
    std::string bar_size = "5 mins";
    std::string what_to_show = "TRADES";
    bool use_rth = true;
    bool keep_up_to_date = true;
    bool emit_on_bar_close = true;
    std::size_t max_history = 512;
};

struct SubscriptionPlan {
    std::vector<ContractSpec> contracts{};
    std::vector<QuoteSubscription> quotes{};
    std::vector<BarSubscription> bars{};
};

// --- Push Event Stream Domain Events ---

struct EventHeader {
    std::uint64_t seq = 0;
    std::int64_t ts_ms = 0;
};

struct TickEvent {
    EventHeader header{};
    std::string source{};
    int req_id = 0;
    std::string symbol{};
    std::int64_t con_id = 0;
    std::string field{};
    std::optional<double> price{};
    std::optional<double> size{};
    std::optional<double> bid{};
    std::optional<double> ask{};
    std::optional<double> bid_size{};
    std::optional<double> ask_size{};
    std::optional<double> mid_point{};
    std::string exchange{};
    std::string special_conditions{};
    std::optional<std::string> timestamp_value{};
    std::optional<std::int64_t> exchange_time{};
    std::optional<QuoteSnapshot> quote{};
};

struct BarEvent {
    EventHeader header{};
    int req_id = 0;
    ContractSpec contract{};
    std::string symbol{};
    BarData bar{};
    bool closed = true;
};

struct PositionEvent {
    EventHeader header{};
    std::vector<Position> positions{};
};

struct AccountEvent {
    EventHeader header{};
    AccountSummary account{};
};

struct PnLEvent {
    EventHeader header{};
    bool is_position = false;
    std::optional<AccountPnL> account_pnl{};
    std::optional<PositionPnL> position_pnl{};
};

struct OrderStatusEvent {
    EventHeader header{};
    OrderRecord order{};
};

struct ExecutionEvent {
    EventHeader header{};
    ExecutionRecord execution{};
};

struct CommissionEvent {
    EventHeader header{};
    std::string exec_id{};
    std::string currency{};
    std::optional<double> commission_and_fees{};
    std::optional<double> realized_pnl{};
    std::optional<ExecutionRecord> execution{};
};

struct ConnectionEvent {
    EventHeader header{};
    bool connected = false;
    std::optional<int> server_version{};
    std::optional<long> next_order_id{};
    std::optional<int> code{};
    std::string message{};
};

enum class RiskEventType {
    KillSwitchTripped,
    OrderRejected,
    GlobalCancelRequested,
    SubscriberLag,
    StreamError,
    Unknown,
};

struct RiskEvent {
    EventHeader header{};
    RiskEventType type = RiskEventType::Unknown;
    std::string raw_type{};
    std::string account{};
    std::string symbol{};
    std::string client_order_id{};
    std::string reason{};
    std::optional<double> daily_pnl{};
    std::uint64_t dropped_events = 0;
    std::optional<int> stream_req_id{};
    std::optional<int> error_code{};
};

using BrokerEvent = std::variant<
    TickEvent,
    BarEvent,
    PositionEvent,
    AccountEvent,
    PnLEvent,
    OrderStatusEvent,
    ExecutionEvent,
    CommissionEvent,
    ConnectionEvent,
    RiskEvent>;

[[nodiscard]] Result<BrokerEvent> parse_broker_event_json(const nlohmann::json& envelope);
[[nodiscard]] Result<BrokerEvent> parse_broker_event(std::string_view json_line);

} // namespace strategy
