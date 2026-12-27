#include "fake_gateway.hpp"

#include "EClientSocket.h"
#include "EReader.h"

#include <stdexcept>
#include <unordered_map>

namespace fake_tws {

namespace {

std::mutex& registry_mutex() {
    static std::mutex mutex;
    return mutex;
}

std::unordered_map<std::string, Gateway*>& registry() {
    static std::unordered_map<std::string, Gateway*> map;
    return map;
}

} // namespace

Session::Session(Gateway* gateway, EReaderOSSignal* signal, int server_version)
    : gateway_(gateway), signal_(signal), server_version_(server_version) {}

void Session::post(std::function<void(DefaultEWrapper&)> callback) {
    {
        std::lock_guard lock(mutex_);
        inbound_.push_back(std::move(callback));
    }
    if (signal_) signal_->issueSignal();
}

void Session::post_exception(std::string message) {
    post([msg = std::move(message)](DefaultEWrapper&) {
        throw std::runtime_error(msg);
    });
}

void Session::post_unknown_exception() {
    post([](DefaultEWrapper&) {
        throw 42;
    });
}

void Session::force_disconnect() {
    {
        std::lock_guard lock(mutex_);
        connected_ = false;
        inbound_.push_back([](DefaultEWrapper& wrapper) {
            wrapper.connectionClosed();
        });
    }
    if (signal_) signal_->issueSignal();
}

void Session::disconnect_from_client() {
    std::lock_guard lock(mutex_);
    connected_ = false;
}

bool Session::is_connected() const {
    std::lock_guard lock(mutex_);
    return connected_;
}

void Session::drain(DefaultEWrapper& wrapper) {
    std::deque<std::function<void(DefaultEWrapper&)>> pending;
    {
        std::lock_guard lock(mutex_);
        pending.swap(inbound_);
    }
    while (!pending.empty()) {
        auto cb = std::move(pending.front());
        pending.pop_front();
        cb(wrapper);
    }
}

Gateway::Gateway(std::string endpoint) : endpoint_(std::move(endpoint)) {
    std::lock_guard lock(registry_mutex());
    registry()[endpoint_] = this;
}

Gateway::~Gateway() {
    std::lock_guard lock(registry_mutex());
    auto it = registry().find(endpoint_);
    if (it != registry().end() && it->second == this) {
        registry().erase(it);
    }
}

void Gateway::set_server_version(int version) {
    std::lock_guard lock(mutex_);
    server_version_ = version;
}

void Gateway::set_initial_next_order_id(int order_id) {
    std::lock_guard lock(mutex_);
    initial_next_order_id_ = order_id;
}

void Gateway::set_managed_accounts(std::string accounts_csv) {
    std::lock_guard lock(mutex_);
    managed_accounts_ = std::move(accounts_csv);
}

Gateway* Gateway::find(const std::string& endpoint) {
    std::lock_guard lock(registry_mutex());
    auto it = registry().find(endpoint);
    return it == registry().end() ? nullptr : it->second;
}

std::shared_ptr<Session> Gateway::handle_connect(EReaderOSSignal* signal, const ConnectCall& call) {
    std::shared_ptr<Session> session;
    std::function<bool(Session&, const ConnectCall&)> handler;
    int next_order_id = 100;
    std::string accounts_csv;
    {
        std::lock_guard lock(mutex_);
        connect_calls_.push_back(call);
        session = std::make_shared<Session>(this, signal, server_version_);
        handler = on_connect;
        next_order_id = initial_next_order_id_;
        accounts_csv = managed_accounts_;
    }

    bool accepted = true;
    if (handler) {
        accepted = handler(*session, call);
    } else {
        session->post([next_order_id, accounts_csv](DefaultEWrapper& w) {
            if (!accounts_csv.empty()) w.managedAccounts(accounts_csv);
            w.nextValidId(next_order_id);
        });
    }

    {
        std::lock_guard lock(mutex_);
        if (accepted) sessions_.push_back(session);
    }
    cv_.notify_all();
    return accepted ? session : nullptr;
}

std::shared_ptr<Session> Gateway::wait_for_connect(
    std::size_t expected_count,
    std::chrono::steady_clock::duration timeout) {
    std::unique_lock lock(mutex_);
    if (!cv_.wait_for(lock, timeout, [&] { return sessions_.size() >= expected_count; })) {
        return nullptr;
    }
    return sessions_[expected_count - 1];
}

bool Gateway::wait_until(
    const std::function<bool()>& predicate,
    std::chrono::steady_clock::duration timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    std::unique_lock lock(mutex_);
    while (!predicate()) {
        if (cv_.wait_until(lock, deadline) == std::cv_status::timeout) {
            return predicate();
        }
    }
    return true;
}

std::shared_ptr<Session> Gateway::latest_session() const {
    std::lock_guard lock(mutex_);
    return sessions_.empty() ? nullptr : sessions_.back();
}

void Gateway::notify() {
    cv_.notify_all();
}

std::vector<ConnectCall> Gateway::connect_calls() const {
    std::lock_guard lock(mutex_);
    return connect_calls_;
}

std::vector<AccountSummaryCall> Gateway::account_summary_calls() const {
    std::lock_guard lock(mutex_);
    return account_summary_calls_;
}

std::vector<PnLCall> Gateway::pnl_calls() const {
    std::lock_guard lock(mutex_);
    return pnl_calls_;
}

std::vector<PnLSingleCall> Gateway::pnl_single_calls() const {
    std::lock_guard lock(mutex_);
    return pnl_single_calls_;
}

std::vector<int> Gateway::cancel_pnl_single_calls() const {
    std::lock_guard lock(mutex_);
    return cancel_pnl_single_calls_;
}

std::vector<ContractDetailsCall> Gateway::contract_details_calls() const {
    std::lock_guard lock(mutex_);
    return contract_details_calls_;
}

std::vector<MktDataCall> Gateway::mkt_data_calls() const {
    std::lock_guard lock(mutex_);
    return mkt_data_calls_;
}

std::vector<int> Gateway::cancel_mkt_data_calls() const {
    std::lock_guard lock(mutex_);
    return cancel_mkt_data_calls_;
}

std::vector<TickByTickCall> Gateway::tick_by_tick_calls() const {
    std::lock_guard lock(mutex_);
    return tick_by_tick_calls_;
}

std::vector<int> Gateway::cancel_tick_by_tick_calls() const {
    std::lock_guard lock(mutex_);
    return cancel_tick_by_tick_calls_;
}

std::vector<HistoricalDataCall> Gateway::historical_data_calls() const {
    std::lock_guard lock(mutex_);
    return historical_data_calls_;
}

std::vector<int> Gateway::cancel_historical_data_calls() const {
    std::lock_guard lock(mutex_);
    return cancel_historical_data_calls_;
}

std::vector<PlaceOrderCall> Gateway::place_order_calls() const {
    std::lock_guard lock(mutex_);
    return place_order_calls_;
}

std::vector<int> Gateway::cancel_order_calls() const {
    std::lock_guard lock(mutex_);
    return cancel_order_calls_;
}

std::vector<bool> Gateway::open_orders_calls() const {
    std::lock_guard lock(mutex_);
    return open_orders_calls_;
}

std::vector<ExecutionsCall> Gateway::executions_calls() const {
    std::lock_guard lock(mutex_);
    return executions_calls_;
}

int Gateway::req_positions_count() const {
    std::lock_guard lock(mutex_);
    return req_positions_count_;
}

int Gateway::cancel_positions_count() const {
    std::lock_guard lock(mutex_);
    return cancel_positions_count_;
}

int Gateway::req_current_time_count() const {
    std::lock_guard lock(mutex_);
    return req_current_time_count_;
}

int Gateway::global_cancel_count() const {
    std::lock_guard lock(mutex_);
    return global_cancel_count_;
}

void Gateway::record_req_positions(Session& session) {
    std::function<void(Session&)> handler;
    {
        std::lock_guard lock(mutex_);
        ++req_positions_count_;
        handler = on_req_positions;
    }
    cv_.notify_all();
    if (handler) {
        handler(session);
    } else {
        session.post([](DefaultEWrapper& w) { w.positionEnd(); });
    }
}

void Gateway::record_cancel_positions(Session& session) {
    std::function<void(Session&)> handler;
    {
        std::lock_guard lock(mutex_);
        ++cancel_positions_count_;
        handler = on_cancel_positions;
    }
    cv_.notify_all();
    if (handler) handler(session);
}

void Gateway::record_req_current_time(Session& session) {
    std::function<void(Session&)> handler;
    {
        std::lock_guard lock(mutex_);
        ++req_current_time_count_;
        handler = on_req_current_time;
    }
    cv_.notify_all();
    if (handler) {
        handler(session);
    } else {
        session.post([](DefaultEWrapper& w) { w.currentTime(1700000000LL); });
    }
}

void Gateway::record_req_account_summary(Session& session, const AccountSummaryCall& call) {
    std::function<void(Session&, const AccountSummaryCall&)> handler;
    {
        std::lock_guard lock(mutex_);
        account_summary_calls_.push_back(call);
        handler = on_req_account_summary;
    }
    cv_.notify_all();
    if (handler) {
        handler(session, call);
    } else {
        session.post([req_id = call.req_id](DefaultEWrapper& w) {
            w.accountSummaryEnd(req_id);
        });
    }
}

void Gateway::record_req_pnl(Session& session, const PnLCall& call) {
    std::function<void(Session&, const PnLCall&)> handler;
    {
        std::lock_guard lock(mutex_);
        pnl_calls_.push_back(call);
        handler = on_req_pnl;
    }
    cv_.notify_all();
    if (handler) {
        handler(session, call);
    } else {
        session.post([req_id = call.req_id](DefaultEWrapper& w) {
            w.pnl(req_id, 0.0, 0.0, 0.0);
        });
    }
}

void Gateway::record_req_pnl_single(Session& session, const PnLSingleCall& call) {
    std::function<void(Session&, const PnLSingleCall&)> handler;
    {
        std::lock_guard lock(mutex_);
        pnl_single_calls_.push_back(call);
        handler = on_req_pnl_single;
    }
    cv_.notify_all();
    if (handler) handler(session, call);
}

void Gateway::record_cancel_pnl_single(Session& session, int req_id) {
    std::function<void(Session&, int)> handler;
    {
        std::lock_guard lock(mutex_);
        cancel_pnl_single_calls_.push_back(req_id);
        handler = on_cancel_pnl_single;
    }
    cv_.notify_all();
    if (handler) handler(session, req_id);
}

void Gateway::record_req_contract_details(Session& session, const ContractDetailsCall& call) {
    std::function<void(Session&, const ContractDetailsCall&)> handler;
    {
        std::lock_guard lock(mutex_);
        contract_details_calls_.push_back(call);
        handler = on_req_contract_details;
    }
    cv_.notify_all();
    if (handler) {
        handler(session, call);
    } else {
        session.post([req_id = call.req_id](DefaultEWrapper& w) {
            w.contractDetailsEnd(req_id);
        });
    }
}

void Gateway::record_req_mkt_data(Session& session, const MktDataCall& call) {
    std::function<void(Session&, const MktDataCall&)> handler;
    {
        std::lock_guard lock(mutex_);
        mkt_data_calls_.push_back(call);
        handler = on_req_mkt_data;
    }
    cv_.notify_all();
    if (handler) handler(session, call);
}

void Gateway::record_cancel_mkt_data(Session& session, int req_id) {
    std::function<void(Session&, int)> handler;
    {
        std::lock_guard lock(mutex_);
        cancel_mkt_data_calls_.push_back(req_id);
        handler = on_cancel_mkt_data;
    }
    cv_.notify_all();
    if (handler) handler(session, req_id);
}

void Gateway::record_req_tick_by_tick(Session& session, const TickByTickCall& call) {
    std::function<void(Session&, const TickByTickCall&)> handler;
    {
        std::lock_guard lock(mutex_);
        tick_by_tick_calls_.push_back(call);
        handler = on_req_tick_by_tick;
    }
    cv_.notify_all();
    if (handler) handler(session, call);
}

void Gateway::record_cancel_tick_by_tick(Session& session, int req_id) {
    std::function<void(Session&, int)> handler;
    {
        std::lock_guard lock(mutex_);
        cancel_tick_by_tick_calls_.push_back(req_id);
        handler = on_cancel_tick_by_tick;
    }
    cv_.notify_all();
    if (handler) handler(session, req_id);
}

void Gateway::record_req_historical_data(Session& session, const HistoricalDataCall& call) {
    std::function<void(Session&, const HistoricalDataCall&)> handler;
    {
        std::lock_guard lock(mutex_);
        historical_data_calls_.push_back(call);
        handler = on_req_historical_data;
    }
    cv_.notify_all();
    if (handler) handler(session, call);
}

void Gateway::record_cancel_historical_data(Session& session, int req_id) {
    std::function<void(Session&, int)> handler;
    {
        std::lock_guard lock(mutex_);
        cancel_historical_data_calls_.push_back(req_id);
        handler = on_cancel_historical_data;
    }
    cv_.notify_all();
    if (handler) handler(session, req_id);
}

void Gateway::record_place_order(Session& session, const PlaceOrderCall& call) {
    std::function<void(Session&, const PlaceOrderCall&)> handler;
    {
        std::lock_guard lock(mutex_);
        place_order_calls_.push_back(call);
        handler = on_place_order;
    }
    cv_.notify_all();
    if (handler) handler(session, call);
}

void Gateway::record_cancel_order(Session& session, int order_id, const OrderCancel& cancel) {
    std::function<void(Session&, int, const OrderCancel&)> handler;
    {
        std::lock_guard lock(mutex_);
        cancel_order_calls_.push_back(order_id);
        handler = on_cancel_order;
    }
    cv_.notify_all();
    if (handler) handler(session, order_id, cancel);
}

void Gateway::record_global_cancel(Session& session, const OrderCancel& cancel) {
    std::function<void(Session&, const OrderCancel&)> handler;
    {
        std::lock_guard lock(mutex_);
        ++global_cancel_count_;
        handler = on_global_cancel;
    }
    cv_.notify_all();
    if (handler) handler(session, cancel);
}

void Gateway::record_req_open_orders(Session& session, bool all) {
    std::function<void(Session&, bool)> handler;
    {
        std::lock_guard lock(mutex_);
        open_orders_calls_.push_back(all);
        handler = on_req_open_orders;
    }
    cv_.notify_all();
    if (handler) {
        handler(session, all);
    } else {
        session.post([](DefaultEWrapper& w) { w.openOrderEnd(); });
    }
}

void Gateway::record_req_executions(Session& session, const ExecutionsCall& call) {
    std::function<void(Session&, const ExecutionsCall&)> handler;
    {
        std::lock_guard lock(mutex_);
        executions_calls_.push_back(call);
        handler = on_req_executions;
    }
    cv_.notify_all();
    if (handler) {
        handler(session, call);
    } else {
        session.post([req_id = call.req_id](DefaultEWrapper& w) {
            w.execDetailsEnd(req_id);
        });
    }
}

} // namespace fake_tws

EClientSocket::EClientSocket(DefaultEWrapper* wrapper, EReaderOSSignal* signal)
    : wrapper_(wrapper), signal_(signal) {}

EClientSocket::~EClientSocket() {
    eDisconnect();
}

bool EClientSocket::eConnect(const char* host, int port, int client_id, bool extra_auth) {
    const std::string endpoint = std::string(host ? host : "") + ":" + std::to_string(port);
    fake_tws::Gateway* gateway = fake_tws::Gateway::find(endpoint);
    if (!gateway) return false;

    auto session = gateway->handle_connect(
        signal_,
        fake_tws::ConnectCall{
            .host = host ? host : "",
            .port = port,
            .client_id = client_id,
            .extra_auth = extra_auth,
        });
    if (!session) return false;

    std::lock_guard lock(mutex_);
    m_serverVersion = session->server_version();
    session_ = std::move(session);
    return true;
}

void EClientSocket::eDisconnect() {
    std::shared_ptr<fake_tws::Session> session;
    {
        std::lock_guard lock(mutex_);
        m_serverVersion = 0;
        session = std::move(session_);
    }
    if (session) session->disconnect_from_client();
}

bool EClientSocket::isConnected() const {
    auto session = current_session();
    return session && session->is_connected();
}

std::shared_ptr<fake_tws::Session> EClientSocket::current_session() const {
    std::lock_guard lock(mutex_);
    return session_;
}

void EClientSocket::reqPositions() {
    if (auto s = current_session()) s->gateway()->record_req_positions(*s);
}

void EClientSocket::cancelPositions() {
    if (auto s = current_session()) s->gateway()->record_cancel_positions(*s);
}

void EClientSocket::reqCurrentTime() {
    if (auto s = current_session()) s->gateway()->record_req_current_time(*s);
}

void EClientSocket::reqAccountSummary(int req_id, const std::string& group_name, const std::string& tags) {
    if (auto s = current_session()) {
        s->gateway()->record_req_account_summary(*s, {req_id, group_name, tags});
    }
}

void EClientSocket::reqPnL(int req_id, const std::string& account, const std::string& model_code) {
    if (auto s = current_session()) {
        s->gateway()->record_req_pnl(*s, {req_id, account, model_code});
    }
}

void EClientSocket::reqPnLSingle(int req_id, const std::string& account, const std::string& model_code, int con_id) {
    if (auto s = current_session()) {
        s->gateway()->record_req_pnl_single(*s, {req_id, account, model_code, con_id});
    }
}

void EClientSocket::cancelPnLSingle(int req_id) {
    if (auto s = current_session()) {
        s->gateway()->record_cancel_pnl_single(*s, req_id);
    }
}

void EClientSocket::reqContractDetails(int req_id, const Contract& contract) {
    if (auto s = current_session()) {
        s->gateway()->record_req_contract_details(*s, {req_id, contract});
    }
}

void EClientSocket::reqMktData(
    int ticker_id,
    const Contract& contract,
    const std::string& generic_ticks,
    bool snapshot,
    bool regulatory_snapshot,
    const TagValueListSPtr&) {
    if (auto s = current_session()) {
        s->gateway()->record_req_mkt_data(*s, {ticker_id, contract, generic_ticks, snapshot, regulatory_snapshot});
    }
}

void EClientSocket::cancelMktData(int ticker_id) {
    if (auto s = current_session()) {
        s->gateway()->record_cancel_mkt_data(*s, ticker_id);
    }
}

void EClientSocket::reqTickByTickData(
    int req_id,
    const Contract& contract,
    const std::string& tick_type,
    int number_of_ticks,
    bool ignore_size) {
    if (auto s = current_session()) {
        s->gateway()->record_req_tick_by_tick(*s, {req_id, contract, tick_type, number_of_ticks, ignore_size});
    }
}

void EClientSocket::cancelTickByTickData(int req_id) {
    if (auto s = current_session()) {
        s->gateway()->record_cancel_tick_by_tick(*s, req_id);
    }
}

void EClientSocket::reqHistoricalData(
    int ticker_id,
    const Contract& contract,
    const std::string& end_date_time,
    const std::string& duration_str,
    const std::string& bar_size_setting,
    const std::string& what_to_show,
    int use_rth,
    int format_date,
    bool keep_up_to_date,
    const TagValueListSPtr&) {
    if (auto s = current_session()) {
        s->gateway()->record_req_historical_data(
            *s,
            {ticker_id, contract, end_date_time, duration_str, bar_size_setting,
             what_to_show, use_rth, format_date, keep_up_to_date});
    }
}

void EClientSocket::cancelHistoricalData(int ticker_id) {
    if (auto s = current_session()) {
        s->gateway()->record_cancel_historical_data(*s, ticker_id);
    }
}

void EClientSocket::placeOrder(int id, const Contract& contract, const Order& order) {
    if (auto s = current_session()) {
        s->gateway()->record_place_order(*s, {id, contract, order});
    }
}

void EClientSocket::cancelOrder(int id, const OrderCancel& order_cancel) {
    if (auto s = current_session()) {
        s->gateway()->record_cancel_order(*s, id, order_cancel);
    }
}

void EClientSocket::reqGlobalCancel(const OrderCancel& order_cancel) {
    if (auto s = current_session()) {
        s->gateway()->record_global_cancel(*s, order_cancel);
    }
}

void EClientSocket::reqAllOpenOrders() {
    if (auto s = current_session()) {
        s->gateway()->record_req_open_orders(*s, true);
    }
}

void EClientSocket::reqOpenOrders() {
    if (auto s = current_session()) {
        s->gateway()->record_req_open_orders(*s, false);
    }
}

void EClientSocket::reqExecutions(int req_id, const ExecutionFilter& filter) {
    if (auto s = current_session()) {
        s->gateway()->record_req_executions(*s, {req_id, filter});
    }
}

EReader::EReader(EClientSocket* client, EReaderOSSignal*)
    : client_(client) {}

void EReader::start() {}

void EReader::processMsgs() {
    if (!client_) return;
    auto session = client_->current_session();
    auto* wrapper = client_->wrapper();
    if (!session || !wrapper) return;
    session->drain(*wrapper);
}
