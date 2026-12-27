#pragma once

#include "EClientSocket.h"
#include "EReaderOSSignal.h"

class EReader {
public:
    EReader(EClientSocket* client, EReaderOSSignal* signal);

    void start();
    void processMsgs();

private:
    EClientSocket* client_;
};
