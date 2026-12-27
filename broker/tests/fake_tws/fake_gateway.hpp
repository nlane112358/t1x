#pragma once

#include "Contract.h"
#include "DefaultEWrapper.h"
#include "EReaderOSSignal.h"
#include "Execution.h"
#include "Order.h"
#include "OrderCancel.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace fake_tws {

struct ConnectCall {
    std::string host;
    int port = 0;
    int client_id = 0;
    bool extra_auth = false;
};

struct AccountSummaryCall {
    int req_id = 0;
    std::string group_name;
    std::string tags;
};

struct PnLCall {
    int req_id = 0;
    std::string account;
    std::string model_code;
};

struct PnLSingleCall {
    int req_id = 0;
    std::string account;
    std::string model_code;
    int con_id = 0;
};

struct ContractDetailsCall {
    int req_id = 0;
    Contract contract;
};

struct MktDataCall {
    int req_id = 0;
    Contract contract;
    std::string generic_ticks;
    bool snapshot = false;
    bool regulatory_snapshot = false;
};

struct TickByTickCall {
    int req_id = 0;
    Contract contract;
    std::string tick_type;
    int number_of_ticks = 0;
    bool ignore_size = false;
};

struct HistoricalDataCall {
    int req_id = 0;
    Contract contract;
    std::string end_date_time;
    std::string duration;
    std::string bar_size;
    std::string what_to_show;
    int use_rth = 1;
    int format_date = 1;
    bool keep_up_to_date = false;
};

struct PlaceOrderCall {
    int order_id = 0;
    Contract contract;
    Order order;
};

struct ExecutionsCall {
    int req_id = 0;
    ExecutionFilter filter;
};

class Gateway;

class Session : public std::enable_shared_from_this<Session> {
public:
    Session(Gateway* gateway, EReaderOSSignal* signal, int server_version);

    void post(std::function<void(DefaultEWrapper&)> callback);
    void post_exception(std::string message);
    void post_unknown_exception();
    void force_disconnect();

    void disconnect_from_client();
    [[nodiscard]] bool is_connected() const;
    [[nodiscard]] int server_version() const { return server_version_; }

    // Called on the TWS reader thread by EReader::processMsgs().
    void drain(DefaultEWrapper& wrapper);

    Gateway* gateway() const { return gateway_; }

private:
    Gateway* gateway_;
    EReaderOSSignal* signal_;
    int server_version_;
    mutable std::mutex mutex_;
    bool connected_ = true;
    std::deque<std::function<void(DefaultEWrapper&)>> inbound_;
};

class Gateway {
public:
    explicit Gateway(std::string endpoint);
    ~Gateway();

    Gateway(const Gateway&) = delete;
    Gateway& operator=(const Gateway&) = delete;

    [[nodiscard]] const std::string& endpoint() const { return endpoint_; }

    // Configurable session behavior (protected by mutex_).
    std::function<bool(Session&, const ConnectCall&)> on_connect;
    std::function<void(Session&)> on_req_positions;
    std::function<void(Session&)> on_cancel_positions;
    std::function<void(Session&)> on_req_current_time;
    std::function<void(Session&, const AccountSummaryCall&)> on_req_account_summary;
    std::function<void(Session&, const PnLCall&)> on_req_pnl;
    std::function<void(Session&, const PnLSingleCall&)> on_req_pnl_single;
    std::function<void(Session&, int)> on_cancel_pnl_single;
    std::function<void(Session&, const ContractDetailsCall&)> on_req_contract_details;
    std::function<void(Session&, const MktDataCall&)> on_req_mkt_data;
    std::function<void(Session&, int)> on_cancel_mkt_data;
    std::function<void(Session&, const TickByTickCall&)> on_req_tick_by_tick;
    std::function<void(Session&, int)> on_cancel_tick_by_tick;
    std::function<void(Session&, const HistoricalDataCall&)> on_req_historical_data;
    std::function<void(Session&, int)> on_cancel_historical_data;
    std::function<void(Session&, const PlaceOrderCall&)> on_place_order;
    std::function<void(Session&, int, const OrderCancel&)> on_cancel_order;
    std::function<void(Session&, const OrderCancel&)> on_global_cancel;
    std::function<void(Session&, bool all)> on_req_open_orders;
    std::function<void(Session&, const ExecutionsCall&)> on_req_executions;

    void set_server_version(int version);
    void set_initial_next_order_id(int order_id);
    void set_managed_accounts(std::string accounts_csv);

    // Synchronization helpers.
    std::shared_ptr<Session> wait_for_connect(
        std::size_t expected_count = 1,
        std::chrono::steady_clock::duration timeout = std::chrono::seconds(5));
    bool wait_until(
        const std::function<bool()>& predicate,
        std::chrono::steady_clock::duration timeout = std::chrono::seconds(5));

    std::shared_ptr<Session> latest_session() const;
    void notify();

    // Recorded outbound calls (copy accessors for thread safety).
    std::vector<ConnectCall> connect_calls() const;
    std::vector<AccountSummaryCall> account_summary_calls() const;
    std::vector<PnLCall> pnl_calls() const;
    std::vector<PnLSingleCall> pnl_single_calls() const;
    std::vector<int> cancel_pnl_single_calls() const;
    std::vector<ContractDetailsCall> contract_details_calls() const;
    std::vector<MktDataCall> mkt_data_calls() const;
    std::vector<int> cancel_mkt_data_calls() const;
    std::vector<TickByTickCall> tick_by_tick_calls() const;
    std::vector<int> cancel_tick_by_tick_calls() const;
    std::vector<HistoricalDataCall> historical_data_calls() const;
    std::vector<int> cancel_historical_data_calls() const;
    std::vector<PlaceOrderCall> place_order_calls() const;
    std::vector<int> cancel_order_calls() const;
    std::vector<bool> open_orders_calls() const;
    std::vector<ExecutionsCall> executions_calls() const;
    int req_positions_count() const;
    int cancel_positions_count() const;
    int req_current_time_count() const;
    int global_cancel_count() const;

    // Registry hooks used by EClientSocket.
    static Gateway* find(const std::string& endpoint);
    std::shared_ptr<Session> handle_connect(EReaderOSSignal* signal, const ConnectCall& call);

    void record_req_positions(Session& session);
    void record_cancel_positions(Session& session);
    void record_req_current_time(Session& session);
    void record_req_account_summary(Session& session, const AccountSummaryCall& call);
    void record_req_pnl(Session& session, const PnLCall& call);
    void record_req_pnl_single(Session& session, const PnLSingleCall& call);
    void record_cancel_pnl_single(Session& session, int req_id);
    void record_req_contract_details(Session& session, const ContractDetailsCall& call);
    void record_req_mkt_data(Session& session, const MktDataCall& call);
    void record_cancel_mkt_data(Session& session, int req_id);
    void record_req_tick_by_tick(Session& session, const TickByTickCall& call);
    void record_cancel_tick_by_tick(Session& session, int req_id);
    void record_req_historical_data(Session& session, const HistoricalDataCall& call);
    void record_cancel_historical_data(Session& session, int req_id);
    void record_place_order(Session& session, const PlaceOrderCall& call);
    void record_cancel_order(Session& session, int order_id, const OrderCancel& cancel);
    void record_global_cancel(Session& session, const OrderCancel& cancel);
    void record_req_open_orders(Session& session, bool all);
    void record_req_executions(Session& session, const ExecutionsCall& call);

private:
    std::string endpoint_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;

    int server_version_ = 176;
    int initial_next_order_id_ = 100;
    std::string managed_accounts_ = "DU123456";

    std::vector<std::shared_ptr<Session>> sessions_;
    std::vector<ConnectCall> connect_calls_;
    std::vector<AccountSummaryCall> account_summary_calls_;
    std::vector<PnLCall> pnl_calls_;
    std::vector<PnLSingleCall> pnl_single_calls_;
    std::vector<int> cancel_pnl_single_calls_;
    std::vector<ContractDetailsCall> contract_details_calls_;
    std::vector<MktDataCall> mkt_data_calls_;
    std::vector<int> cancel_mkt_data_calls_;
    std::vector<TickByTickCall> tick_by_tick_calls_;
    std::vector<int> cancel_tick_by_tick_calls_;
    std::vector<HistoricalDataCall> historical_data_calls_;
    std::vector<int> cancel_historical_data_calls_;
    std::vector<PlaceOrderCall> place_order_calls_;
    std::vector<int> cancel_order_calls_;
    std::vector<bool> open_orders_calls_;
    std::vector<ExecutionsCall> executions_calls_;
    int req_positions_count_ = 0;
    int cancel_positions_count_ = 0;
    int req_current_time_count_ = 0;
    int global_cancel_count_ = 0;
};

} // namespace fake_tws
