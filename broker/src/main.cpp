#include "broker.hpp"
#include "config.hpp"
#include "events.hpp"
#include "ipc.hpp"
#include "pacing.hpp"
#include "risk.hpp"
#include "state.hpp"

#include <boost/asio.hpp>
#include <spdlog/cfg/env.h>
#include <spdlog/spdlog.h>

#include <csignal>
#include <exception>
#include <thread>

int main() {
    spdlog::cfg::load_env_levels();

    auto config = Config::from_env();
    if (!config) {
        spdlog::error("configuration error: {}", config.error());
        return 1;
    }

    CommandQueue commands(128);
    WatchState state;
    EventBus events(1024);
    RiskEngine risk(*config);
    PacingTracker pacing;

    std::jthread broker_thread([&](std::stop_token stop_token) {
        run_broker(*config, commands, state, events, risk, pacing, stop_token);
    });

    asio::io_context io;
    IpcServer ipc(io, config->socket_path, commands, state, events);
    asio::signal_set signals(io, SIGINT, SIGTERM);
    signals.async_wait([&](const boost::system::error_code& error, int signal_number) {
        if (error) return;
        spdlog::info("shutdown signal received ({})", signal_number);
        broker_thread.request_stop();
        commands.close();
        ipc.stop();
    });

    asio::co_spawn(io, [&]() -> asio::awaitable<void> {
        try {
            co_await ipc.run();
        } catch (const std::exception& error) {
            spdlog::error("IPC server exited with error: {}", error.what());
            broker_thread.request_stop();
            commands.close();
            ipc.stop();
        }
        signals.cancel();
    }, asio::detached);

    io.run();
    broker_thread.request_stop();
    commands.close();
    events.close_all();
    if (broker_thread.joinable()) broker_thread.join();
    return 0;
}
