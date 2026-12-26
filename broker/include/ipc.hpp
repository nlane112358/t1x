#pragma once

#include "events.hpp"
#include "state.hpp"

#include <boost/asio.hpp>
#include <nlohmann/json.hpp>

#include <cstddef>
#include <filesystem>
#include <memory>
#include <string>
#include <unordered_set>

class IpcServer {
public:
    using Socket = asio::local::stream_protocol::socket;
    static constexpr std::size_t max_line_bytes = 64 * 1024;

    IpcServer(
        asio::io_context& io,
        std::filesystem::path socket_path,
        CommandQueue& commands,
        WatchState& state);

    IpcServer(
        asio::io_context& io,
        std::filesystem::path socket_path,
        CommandQueue& commands,
        WatchState& state,
        EventBus& events);

    asio::awaitable<void> run();
    void stop();

private:
    asio::awaitable<void> handle_client(std::shared_ptr<Socket> socket);
    asio::awaitable<void> handle_subscribe(
        std::shared_ptr<Socket> socket,
        const nlohmann::json& request,
        std::string read_buffer);
    asio::awaitable<std::string> dispatch(const nlohmann::json& request);

    template <typename T, typename BuildCommand>
    asio::awaitable<std::string> send_command(BuildCommand&& build);

    asio::io_context& io_;
    std::filesystem::path socket_path_;
    CommandQueue& commands_;
    WatchState& state_;
    std::unique_ptr<EventBus> owned_events_;
    EventBus& events_;
    asio::local::stream_protocol::acceptor acceptor_;
    std::unordered_set<std::shared_ptr<Socket>> clients_;
    std::unordered_set<std::shared_ptr<EventSubscriber>> subscribers_;
};
