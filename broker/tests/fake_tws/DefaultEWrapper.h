#pragma once

#include "CommissionAndFeesReport.h"
#include "CommonDefs.h"
#include "Contract.h"
#include "Decimal.h"
#include "Execution.h"
#include "Order.h"
#include "OrderState.h"
#include "bar.h"

#include <string>

class DefaultEWrapper {
public:
    virtual ~DefaultEWrapper() = default;

    virtual void nextValidId(int) {}
    virtual void managedAccounts(const std::string&) {}
    virtual void position(const std::string&, const Contract&, Decimal, double) {}
    virtual void positionEnd() {}
    virtual void currentTime(long long) {}
    virtual void accountSummary(int, const std::string&, const std::string&, const std::string&, const std::string&) {}
    virtual void accountSummaryEnd(int) {}
    virtual void pnl(int, double, double, double) {}
    virtual void pnlSingle(int, Decimal, double, double, double, double) {}
    virtual void contractDetails(int, const ContractDetails&) {}
    virtual void contractDetailsEnd(int) {}
    virtual void tickPrice(int, TickType, double, const TickAttrib&) {}
    virtual void tickSize(int, TickType, Decimal) {}
    virtual void tickString(int, TickType, const std::string&) {}
    virtual void tickSnapshotEnd(int) {}
    virtual void tickByTickAllLast(int, int, long long, double, Decimal, const TickAttribLast&, const std::string&, const std::string&) {}
    virtual void tickByTickBidAsk(int, long long, double, double, Decimal, Decimal, const TickAttribBidAsk&) {}
    virtual void tickByTickMidPoint(int, long long, double) {}
    virtual void historicalData(int, const Bar&) {}
    virtual void historicalDataEnd(int, const std::string&, const std::string&) {}
    virtual void historicalDataUpdate(int, const Bar&) {}
    virtual void openOrder(int, const Contract&, const Order&, const OrderState&) {}
    virtual void openOrderEnd() {}
    virtual void orderStatus(int, const std::string&, Decimal, Decimal, double, long long, int, double, int, const std::string&, double) {}
    virtual void execDetails(int, const Contract&, const Execution&) {}
    virtual void execDetailsEnd(int) {}
    virtual void commissionAndFeesReport(const CommissionAndFeesReport&) {}
    virtual void connectionClosed() {}
    virtual void error(int, long long, int, const std::string&, const std::string&) {}
};
