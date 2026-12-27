#pragma once

#include <string>

struct CommissionAndFeesReport {
    std::string execId;
    double commissionAndFees = 0.0;
    std::string currency;
    double realizedPNL = 0.0;
    double yield = 0.0;
    int yieldRedemptionDate = 0;
};
