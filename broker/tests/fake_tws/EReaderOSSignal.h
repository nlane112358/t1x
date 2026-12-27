#pragma once

#include <chrono>
#include <condition_variable>
#include <mutex>

class EReaderOSSignal {
public:
    explicit EReaderOSSignal(unsigned long wait_timeout_ms = 2000)
        : wait_timeout_ms_(wait_timeout_ms) {}

    void issueSignal() {
        {
            std::lock_guard lock(mutex_);
            signaled_ = true;
        }
        cv_.notify_all();
    }

    void waitForSignal() {
        std::unique_lock lock(mutex_);
        cv_.wait_for(lock, std::chrono::milliseconds(wait_timeout_ms_), [this] {
            return signaled_;
        });
        signaled_ = false;
    }

private:
    unsigned long wait_timeout_ms_;
    std::mutex mutex_;
    std::condition_variable cv_;
    bool signaled_ = false;
};
