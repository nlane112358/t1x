#include "ipc.hpp"

#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <chrono>
#include <cerrno>
#include <exception>
#include <string_view>
#include <sys/stat.h>
#include <system_error>
#include <utility>

using json = nlohmann::json;
using namespace std::chrono_literals;

namespace {

constexpr auto ipc_reply_timeout = 20s;

json ok_response(const json& data) {
    return json{{"ok", true}, {"data", data}};
}

json error_response(std::string_view message) {
    return json{{"ok", false}, {"error", message}};
}

std::string trim(std::string_view value) {
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) return {};
    const auto last = value.find_last_not_of(" \t\r\n");
    return std::string(value.substr(first, last - first + 1));
}

} // namespace

IpcServer::IpcServer(
    asio::io_context& io,
    std::filesystem::path socket_path,
    CommandQueue& commands,
    WatchState& state)
    : io_(io),
      socket_path_(std::move(socket_path)),
      commands_(commands),
      state_(state),
      acceptor_(io) {}

asio::awaitable<void> IpcServer::run() {
    if (const auto parent = socket_path_.parent_path(); !parent.empty()) {
        std::filesystem::create_directories(parent);
    }

    std::error_code filesystem_error;
    std::filesystem::remove(socket_path_, filesystem_error);

    const asio::local::stream_protocol::endpoint endpoint(socket_path_.string());
    acceptor_.open(endpoint.protocol());
    acceptor_.bind(endpoint);
    acceptor_.listen();
    if (::chmod(socket_path_.c_str(), 0660) != 0) {
        const auto error = std::error_code(errno, std::generic_category());
        acceptor_.close();
        std::filesystem::remove(socket_path_, filesystem_error);
        throw std::system_error(error, "chmod IPC socket");
    }

    spdlog::info("IPC Unix socket listening path={}", socket_path_.string());
    try {
        for (;;) {
            boost::system::error_code error;
            Socket socket(io_);
            co_await acceptor_.async_accept(socket, asio::redirect_error(asio::use_awaitable, error));
            if (error) {
                if (error == asio::error::operation_aborted || error == asio::error::bad_descriptor) break;
                spdlog::warn("IPC accept error: {}", error.message());
                continue;
            }

            auto client = std::make_shared<Socket>(std::move(socket));
            clients_.insert(client);
            asio::co_spawn(io_, handle_client(client), asio::detached);
        }
    } catch (...) {
        std::filesystem::remove(socket_path_, filesystem_error);
        throw;
    }

    std::filesystem::remove(socket_path_, filesystem_error);
    spdlog::info("IPC listener stopped cleanly");
}

void IpcServer::stop() {
    asio::dispatch(io_, [this] {
        boost::system::error_code ignored;
        acceptor_.close(ignored);
        for (const auto& socket : clients_) {
            socket->cancel(ignored);
            socket->close(ignored);
        }
        std::error_code filesystem_error;
        std::filesystem::remove(socket_path_, filesystem_error);
    });
}

asio::awaitable<void> IpcServer::handle_client(std::shared_ptr<Socket> socket) {
    try {
        std::string read_buffer;
        for (;;) {
            boost::system::error_code error;
            const auto bytes = co_await asio::async_read_until(
                *socket,
                asio::dynamic_buffer(read_buffer),
                '\n',
                asio::redirect_error(asio::use_awaitable, error));
            if (error) {
                if (error != asio::error::eof && error != asio::error::operation_aborted &&
                    error != asio::error::bad_descriptor) {
                    spdlog::warn("IPC client read error: {}", error.message());
                }
                break;
            }

            std::string line = read_buffer.substr(0, bytes);
            read_buffer.erase(0, bytes);
            line = trim(line);
            if (line.empty()) continue;

            std::string payload = co_await dispatch(line);
            payload.push_back('\n');
            co_await asio::async_write(
                *socket,
                asio::buffer(payload),
                asio::redirect_error(asio::use_awaitable, error));
            if (error) {
                if (error != asio::error::operation_aborted && error != asio::error::bad_descriptor) {
                    spdlog::warn("IPC client write error: {}", error.message());
                }
                break;
            }
        }
    } catch (const std::exception& error) {
        spdlog::warn("IPC client error: {}", error.what());
    }

    clients_.erase(socket);
}

asio::awaitable<std::string> IpcServer::dispatch(const std::string& line) {
    try {
        const json request = json::parse(line);
        const std::string command = request.at("cmd").get<std::string>();

        if (command == "health") {
            const auto snapshot = state_.snapshot();
            const json data = {
                {"connected", snapshot.connected},
                {"server_version", snapshot.server_version ? json(*snapshot.server_version) : json(nullptr)},
                {"position_count", snapshot.positions.size()},
                {"last_error", snapshot.last_error ? json(*snapshot.last_error) : json(nullptr)},
            };
            co_return ok_response(data).dump();
        }

        if (command == "positions") {
            co_return ok_response(state_.snapshot().positions).dump();
        }

        if (command == "refresh") {
            if (!state_.snapshot().connected) co_return error_response("not connected to IB Gateway").dump();
            co_return co_await send_command<std::vector<Position>>(
                [](ReplySender<std::vector<Position>> reply) -> Command {
                    return RefreshPositionsCmd{std::move(reply)};
                });
        }

        if (command == "server_time") {
            if (!state_.snapshot().connected) co_return error_response("not connected to IB Gateway").dump();
            co_return co_await send_command<std::string>(
                [](ReplySender<std::string> reply) -> Command {
                    return ServerTimeCmd{std::move(reply)};
                });
        }

        co_return error_response("invalid request: unknown cmd '" + command + "'").dump();
    } catch (const std::exception& error) {
        co_return error_response(std::string("invalid request: ") + error.what()).dump();
    }
}

template <typename T, typename BuildCommand>
asio::awaitable<std::string> IpcServer::send_command(BuildCommand&& build) {
    const auto executor = co_await asio::this_coro::executor;
    auto slot = std::make_shared<OneShotSlot<T>>(executor, ipc_reply_timeout);
    if (!commands_.try_push(std::forward<BuildCommand>(build)(ReplySender<T>(slot)))) {
        co_return error_response("broker channel closed or full").dump();
    }

    auto result = co_await slot->wait();
    if (result) co_return ok_response(*result).dump();
    co_return error_response(result.error()).dump();
}
