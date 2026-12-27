#pragma once

#include "Contract.h"
#include "DefaultEWrapper.h"
#include "EReaderOSSignal.h"
#include "Execution.h"
#include "Order.h"
#include "OrderCancel.h"
#include "TagValue.h"

#include <memory>
#include <mutex>
#include <string>

namespace fake_tws {
class Session;
} // namespace fake_tws

class EClient {
public:
    virtual ~EClient() = default;
    int serverVersion() const { return m_serverVersion; }

protected:
    int m_serverVersion = 0;
};

class EClientSocket : public EClient {
public:
    EClientSocket(DefaultEWrapper* wrapper, EReaderOSSignal* signal);
    ~EClientSocket() override;

    bool eConnect(const char* host, int port, int client_id, bool extra_auth = false);
    void eDisconnect();
    bool isConnected() const;

    void reqPositions();
    void cancelPositions();
    void reqCurrentTime();
    void reqAccountSummary(int req_id, const std::string& group_name, const std::string& tags);
    void reqPnL(int req_id, const std::string& account, const std::string& model_code);
    void reqPnLSingle(int req_id, const std::string& account, const std::string& model_code, int con_id);
    void cancelPnLSingle(int req_id);
    void reqContractDetails(int req_id, const Contract& contract);
    void reqMktData(
        int ticker_id,
        const Contract& contract,
        const std::string& generic_ticks,
        bool snapshot,
        bool regulatory_snapshot,
        const TagValueListSPtr& mkt_data_options);
    void cancelMktData(int ticker_id);
    void reqTickByTickData(
        int req_id,
        const Contract& contract,
        const std::string& tick_type,
        int number_of_ticks,
        bool ignore_size);
    void cancelTickByTickData(int req_id);
    void reqHistoricalData(
        int ticker_id,
        const Contract& contract,
        const std::string& end_date_time,
        const std::string& duration_str,
        const std::string& bar_size_setting,
        const std::string& what_to_show,
        int use_rth,
        int format_date,
        bool keep_up_to_date,
        const TagValueListSPtr& chart_options);
    void cancelHistoricalData(int ticker_id);
    void placeOrder(int id, const Contract& contract, const Order& order);
    void cancelOrder(int id, const OrderCancel& order_cancel);
    void reqGlobalCancel(const OrderCancel& order_cancel);
    void reqAllOpenOrders();
    void reqOpenOrders();
    void reqExecutions(int req_id, const ExecutionFilter& filter);

    std::shared_ptr<fake_tws::Session> current_session() const;
    DefaultEWrapper* wrapper() const { return wrapper_; }

private:
    DefaultEWrapper* wrapper_;
    EReaderOSSignal* signal_;
    mutable std::mutex mutex_;
    std::shared_ptr<fake_tws::Session> session_;
};
