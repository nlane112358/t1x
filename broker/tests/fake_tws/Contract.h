#pragma once

#include <string>

struct Contract {
    long conId = 0;
    std::string symbol;
    std::string secType;
    std::string lastTradeDateOrContractMonth;
    double strike = 0.0;
    std::string right;
    std::string multiplier;
    std::string exchange;
    std::string primaryExchange;
    std::string currency;
    std::string localSymbol;
    std::string tradingClass;
};

struct ContractDetails {
    Contract contract;
    std::string marketName;
    double minTick = 0.0;
    std::string orderTypes;
    std::string validExchanges;
    long priceMagnifier = 0;
    int underConId = 0;
    std::string longName;
    std::string industry;
    std::string category;
    std::string subcategory;
    std::string timeZoneId;
    std::string tradingHours;
    std::string liquidHours;
};
