#include "broker.hpp"

#include <Contract.h>
#include <Decimal.h>
#include <DefaultEWrapper.h>
#include <EClientSocket.h>
#include <EReader.h>
#include <EReaderOSSignal.h>

#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <type_traits>
#include <utility>

using namespace std::chrono_literals;

namespace {

constexpr auto request_timeout = 15s;
constexpr auto heartbeat_interval = 15s;

class TwsSession final : public DefaultEWrapper {
public:
    explicit TwsSession(CommandQueue& wake_target)
        : signal_(2000), client_(this, &signal_), wake_target_(wake_target) {}

    ~TwsSession() override { disconnect(); }

    std::expected<void, std::string> connect(const std::string& host, int port, int client_id) {
        if (!client_.eConnect(host.c_str(), port, client_id, false)) {
            return std::unexpected(
                "failed to connect to IB Gateway at " + host + ":" + std::to_string(port));
        }

        reader_ = std::make_unique<EReader>(&client_, &signal_);
        reader_->start();
        connected_.store(true);

        reader_thread_ = std::jthread([this](std::stop_token stop_token) {
            while (!stop_token.stop_requested() && connected_.load()) {
                signal_.waitForSignal();
                if (stop_token.stop_requested()) break;
                try {
                    reader_->processMsgs();
                } catch (const std::exception& error) {
                    spdlog::error("IBKR reader failed: {}", error.what());
                    break;
                } catch (...) {
                    spdlog::error("IBKR reader failed with an unknown exception");
                    break;
                }
            }

            connected_.store(false);
            request_condition_.notify_all();
            wake_target_.wake();
        });

        std::unique_lock lock(request_mutex_);
        const bool ready = request_condition_.wait_for(lock, request_timeout, [this] {
            return handshake_done_ || !connected_.load();
        });
        if (ready && connected_.load() && handshake_done_) return {};

        std::string error = last_api_error_.empty()
            ? "timed out waiting for IB Gateway handshake"
            : last_api_error_;
        lock.unlock();
        disconnect();
        return std::unexpected(std::move(error));
    }

    void disconnect() {
        connected_.store(false);
        if (reader_thread_.joinable()) {
            reader_thread_.request_stop();
            signal_.issueSignal();
        }
        if (client_.isConnected()) client_.eDisconnect();
        if (reader_thread_.joinable()) reader_thread_.join();
        reader_.reset();
    }

    [[nodiscard]] bool is_connected() const { return connected_.load(); }
    [[nodiscard]] int server_version() { return client_.EClient::serverVersion(); }

    std::expected<std::vector<Position>, std::string> fetch_positions() {
        if (!connected_.load()) return std::unexpected("gateway socket disconnected");

        {
            std::lock_guard lock(request_mutex_);
            positions_buffer_.clear();
            positions_done_ = false;
            positions_error_.reset();
            positions_request_active_ = true;
        }
        client_.reqPositions();

        std::unique_lock lock(request_mutex_);
        const bool completed = request_condition_.wait_for(lock, request_timeout, [this] {
            return positions_done_ || positions_error_.has_value() || !connected_.load();
        });
        positions_request_active_ = false;

        if (!completed) {
            lock.unlock();
            client_.cancelPositions();
            return std::unexpected("timed out fetching positions");
        }
        if (positions_error_) return std::unexpected(*positions_error_);
        if (!connected_.load()) return std::unexpected("gateway socket disconnected");
        return std::move(positions_buffer_);
    }

    std::expected<std::string, std::string> fetch_server_time() {
        if (!connected_.load()) return std::unexpected("gateway socket disconnected");

        {
            std::lock_guard lock(request_mutex_);
            server_time_.reset();
            server_time_error_.reset();
            server_time_request_active_ = true;
        }
        client_.reqCurrentTime();

        std::unique_lock lock(request_mutex_);
        const bool completed = request_condition_.wait_for(lock, request_timeout, [this] {
            return server_time_.has_value() || server_time_error_.has_value() || !connected_.load();
        });
        server_time_request_active_ = false;

        if (!completed) return std::unexpected("timed out fetching server time");
        if (server_time_error_) return std::unexpected(*server_time_error_);
        if (!connected_.load()) return std::unexpected("gateway socket disconnected");
        return std::to_string(*server_time_);
    }

    void nextValidId(int) override {
        {
            std::lock_guard lock(request_mutex_);
            handshake_done_ = true;
        }
        request_condition_.notify_all();
    }

    void position(
        const std::string& account,
        const Contract& contract,
        Decimal position,
        double average_cost) override {
        std::lock_guard lock(request_mutex_);
        positions_buffer_.push_back(Position{
            .account = account,
            .symbol = contract.symbol,
            .sec_type = contract.secType,
            .currency = contract.currency,
            .position = DecimalFunctions::decimalToDouble(position),
            .avg_cost = average_cost,
        });
    }

    void positionEnd() override {
        {
            std::lock_guard lock(request_mutex_);
            positions_done_ = true;
        }
        request_condition_.notify_all();
    }

    void currentTime(long long time) override {
        {
            std::lock_guard lock(request_mutex_);
            server_time_ = time;
        }
        request_condition_.notify_all();
    }

    void connectionClosed() override {
        connected_.store(false);
        request_condition_.notify_all();
        wake_target_.wake();
    }

    void error(int id, long long, int error_code, const std::string& error_string, const std::string&) override {
        if (error_code >= 2100 && error_code < 2170) {
            spdlog::debug("IBKR notice {}: {}", error_code, error_string);
            return;
        }

        spdlog::warn("IBKR error (id={}, code={}): {}", id, error_code, error_string);
        {
            std::lock_guard lock(request_mutex_);
            last_api_error_ = error_string;
            if (positions_request_active_) positions_error_ = error_string;
            if (server_time_request_active_) server_time_error_ = error_string;
        }
        request_condition_.notify_all();
    }

private:
    EReaderOSSignal signal_;
    EClientSocket client_;
    std::unique_ptr<EReader> reader_;
    std::jthread reader_thread_;
    CommandQueue& wake_target_;

    std::atomic<bool> connected_{false};
    std::mutex request_mutex_;
    std::condition_variable request_condition_;

    bool handshake_done_ = false;
    bool positions_request_active_ = false;
    bool positions_done_ = false;
    std::vector<Position> positions_buffer_;
    std::optional<std::string> positions_error_;
    bool server_time_request_active_ = false;
    std::optional<long long> server_time_;
    std::optional<std::string> server_time_error_;
    std::string last_api_error_;
};

std::expected<void, std::string> session_loop(
    TwsSession& session,
    CommandQueue& commands,
    WatchState& state,
    std::stop_token stop_token) {
    auto next_heartbeat = std::chrono::steady_clock::now() + heartbeat_interval;

    while (!stop_token.stop_requested()) {
        auto command = commands.pop_wait_until(next_heartbeat, [&] {
            return stop_token.stop_requested() || !session.is_connected();
        });

        if (stop_token.stop_requested()) return {};
        if (!session.is_connected()) return std::unexpected("gateway socket disconnected");

        if (command) {
            std::visit([&](auto& value) {
                using T = std::decay_t<decltype(value)>;
                if constexpr (std::is_same_v<T, RefreshPositionsCmd>) {
                    auto result = session.fetch_positions();
                    if (result) {
                        state.modify([&](DaemonSnapshot& snapshot) {
                            snapshot.positions = *result;
                        });
                    }
                    value.reply.send(std::move(result));
                } else if constexpr (std::is_same_v<T, ServerTimeCmd>) {
                    value.reply.send(session.fetch_server_time());
                }
            }, *command);
            continue;
        }

        if (commands.is_closed()) return {};
        if (std::chrono::steady_clock::now() >= next_heartbeat) {
            next_heartbeat = std::chrono::steady_clock::now() + heartbeat_interval;
            if (auto result = session.fetch_server_time(); !result) {
                return std::unexpected("heartbeat failed: " + result.error());
            }
        }
    }

    return {};
}

} // namespace

void run_broker(Config config, CommandQueue& commands, WatchState& state, std::stop_token stop_token) {
    std::stop_callback wake_on_stop(stop_token, [&commands] { commands.wake(); });
    std::chrono::seconds backoff = 1s;
    std::mutex sleep_mutex;
    std::condition_variable_any sleep_condition;

    while (!stop_token.stop_requested()) {
        TwsSession session(commands);
        auto connection = session.connect(config.ibkr_host, config.ibkr_port, config.client_id);

        if (connection) {
            spdlog::info(
                "connected to IB Gateway addr={}:{} client_id={}",
                config.ibkr_host,
                config.ibkr_port,
                config.client_id);
            backoff = 1s;

            std::vector<Position> positions;
            if (auto result = session.fetch_positions(); result) {
                positions = std::move(*result);
            } else {
                spdlog::warn("initial position sync failed: {}", result.error());
            }

            state.modify([&](DaemonSnapshot& snapshot) {
                snapshot.connected = true;
                snapshot.server_version = session.server_version();
                snapshot.positions = std::move(positions);
                snapshot.last_error.reset();
            });

            auto result = session_loop(session, commands, state, stop_token);
            if (result) {
                state.modify([](DaemonSnapshot& snapshot) { snapshot.connected = false; });
                break;
            }

            spdlog::warn("IBKR session ended: {}", result.error());
            state.modify([&](DaemonSnapshot& snapshot) {
                snapshot.connected = false;
                snapshot.last_error = result.error();
            });
        } else {
            spdlog::error("IB Gateway connection failed (retry_in={}s): {}", backoff.count(), connection.error());
            state.modify([&](DaemonSnapshot& snapshot) {
                snapshot.connected = false;
                snapshot.last_error = connection.error();
            });
        }

        std::unique_lock lock(sleep_mutex);
        sleep_condition.wait_for(lock, stop_token, backoff, [] { return false; });
        backoff = std::min(backoff * 2, 60s);
    }

    spdlog::info("broker actor stopped cleanly");
}
