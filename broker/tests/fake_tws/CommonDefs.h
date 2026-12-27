#pragma once

using TickType = int;

struct TickAttrib {
    bool canAutoExecute = false;
    bool pastLimit = false;
    bool preOpen = false;
};

struct TickAttribLast {
    bool pastLimit = false;
    bool unreported = false;
};

struct TickAttribBidAsk {
    bool bidPastLow = false;
    bool askPastHigh = false;
};
