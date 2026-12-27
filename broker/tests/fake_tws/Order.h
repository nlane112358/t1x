#pragma once

#include "Decimal.h"

#include <limits>
#include <string>

struct Order {
    long orderId = 0;
    long clientId = 0;
    long long permId = 0;
    std::string action;
    Decimal totalQuantity = 0;
    std::string orderType;
    double lmtPrice = std::numeric_limits<double>::max();
    double auxPrice = std::numeric_limits<double>::max();
    std::string tif;
    std::string account;
    std::string orderRef;
    bool transmit = true;
    long parentId = 0;
    bool outsideRth = false;
};
