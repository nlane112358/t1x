#pragma once

#include "state.hpp"

#include <boost/asio.hpp>

#include <filesystem>
#include <memory>
#include <string>
#include <unordered_set>

class IpcServer {
public:
    using Socket = asio::local::stream_protocol::socket;

    IpcServer(
        asio::io_context& io,
        std::filesystem::path socket_path,
        CommandQueue& commands,
        WatchState& state);

    asio::awaitable<void> run();
    void stop();

private:
    asio::awaitable<void> handle_client(std::shared_ptr<Socket> socket);
    asio::awaitable<std::string> dispatch(const std::string& line);

    template <typename T, typename BuildCommand>
    asio::awaitable<std::string> send_command(BuildCommand&& build);

    asio::io_context& io_;
    std::filesystem::path socket_path_;
    CommandQueue& commands_;
    WatchState& state_;
    asio::local::stream_protocol::acceptor acceptor_;
    std::unordered_set<std::shared_ptr<Socket>> clients_;
};
