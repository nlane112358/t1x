#pragma once

#include "Decimal.h"

#include <string>

struct Execution {
    std::string execId;
    std::string time;
    std::string acctNumber;
    std::string exchange;
    std::string side;
    Decimal shares = 0;
    double price = 0.0;
    long long permId = 0;
    long clientId = 0;
    long orderId = 0;
    Decimal cumQty = 0;
    double avgPrice = 0.0;
    std::string orderRef;
};

struct ExecutionFilter {
    long m_clientId = 0;
    std::string m_acctCode;
    std::string m_time;
    std::string m_symbol;
    std::string m_secType;
    std::string m_exchange;
    std::string m_side;
};
