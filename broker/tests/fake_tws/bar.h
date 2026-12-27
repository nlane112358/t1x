#pragma once

#include "Decimal.h"

#include <string>

struct Bar {
    std::string time;
    double high = 0.0;
    double open = 0.0;
    Decimal volume = 0;
    double low = 0.0;
    double close = 0.0;
    Decimal wap = 0;
    int count = 0;
};
