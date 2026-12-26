#include "ipc.hpp"

#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <cerrno>
#include <chrono>
#include <exception>
#include <string_view>
#include <sys/stat.h>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <vector>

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

ContractSpec parse_contract_from_request(const json& request) {
    if (request.contains("contract") && request.at("contract").is_object()) {
        return request.at("contract").get<ContractSpec>();
    }
    return request.get<ContractSpec>();
}

std::unordered_set<std::string> parse_string_set(const json& request, const char* key, bool upper = false) {
    std::unordered_set<std::string> result;
    const auto it = request.find(key);
    if (it == request.end() || it->is_null()) return result;
    if (!it->is_array()) {
        throw std::invalid_argument(std::string(key) + " must be an array of strings");
    }
    for (const auto& item : *it) {
        std::string val = trim(item.get<std::string>());
        if (!val.empty()) {
            result.insert(upper ? to_upper_ascii(val) : to_lower_ascii(val));
        }
    }
    return result;
}

bool is_valid_topic(const std::string& topic) {
    return topic == "tick" || topic == "bar" || topic == "position" ||
           topic == "account" || topic == "pnl" || topic == "order_status" ||
           topic == "execution" || topic == "commission" ||
           topic == "connection" || topic == "risk";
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
      owned_events_(std::make_unique<EventBus>(1024)),
      events_(*owned_events_),
      acceptor_(io) {}

IpcServer::IpcServer(
    asio::io_context& io,
    std::filesystem::path socket_path,
    CommandQueue& commands,
    WatchState& state,
    EventBus& events)
    : io_(io),
      socket_path_(std::move(socket_path)),
      commands_(commands),
      state_(state),
      events_(events),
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
        events_.close_all();
        subscribers_.clear();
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
                asio::dynamic_buffer(read_buffer, max_line_bytes),
                '\n',
                asio::redirect_error(asio::use_awaitable, error));
            if (error == asio::error::not_found) {
                std::string payload = error_response("invalid request: line too long").dump();
                payload.push_back('\n');
                boost::system::error_code write_error;
                co_await asio::async_write(
                    *socket,
                    asio::buffer(payload),
                    asio::redirect_error(asio::use_awaitable, write_error));
                break;
            }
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

            std::string payload;
            try {
                const json request = json::parse(line);
                const std::string command = request.at("cmd").get<std::string>();
                if (command == "subscribe") {
                    co_await handle_subscribe(socket, request, std::move(read_buffer));
                    break;
                }
                payload = co_await dispatch(request);
            } catch (const std::exception& error) {
                payload = error_response(std::string("invalid request: ") + error.what()).dump();
            }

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

asio::awaitable<void> IpcServer::handle_subscribe(
    std::shared_ptr<Socket> socket,
    const json& request,
    std::string read_buffer) {
    std::unordered_set<std::string> topics;
    std::unordered_set<std::string> symbols;
    std::string parse_error;
    try {
        topics = parse_string_set(request, "topics", false);
        for (const auto& t : topics) {
            if (!is_valid_topic(t)) {
                throw std::invalid_argument("unknown event topic '" + t + "'");
            }
        }
        symbols = parse_string_set(request, "symbols", true);
    } catch (const std::exception& error) {
        parse_error = std::string("invalid request: ") + error.what();
    }
    if (!parse_error.empty()) {
        std::string payload = error_response(parse_error).dump();
        payload.push_back('\n');
        boost::system::error_code ignored;
        co_await asio::async_write(*socket, asio::buffer(payload), asio::redirect_error(asio::use_awaitable, ignored));
        co_return;
    }

    const auto executor = co_await asio::this_coro::executor;
    auto wake_timer = std::make_shared<asio::steady_timer>(executor, asio::steady_timer::time_point::max());
    auto subscriber = events_.subscribe(
        std::move(topics),
        std::move(symbols),
        [executor, wake_timer] {
            asio::post(executor, [wake_timer] {
                wake_timer->cancel();
            });
        });
    subscribers_.insert(subscriber);

    // Send subscribe acknowledgment before streaming events
    std::string ack = ok_response(json{
        {"subscribed", true},
        {"topics", subscriber->topics()},
    }).dump();
    ack.push_back('\n');
    boost::system::error_code write_error;
    co_await asio::async_write(
        *socket,
        asio::buffer(ack),
        asio::redirect_error(asio::use_awaitable, write_error));
    if (write_error) {
        events_.unsubscribe(subscriber);
        subscribers_.erase(subscriber);
        co_return;
    }

    // Spawn reader coroutine to detect client EOF or explicit {"cmd":"unsubscribe"}
    auto read_buf = std::make_shared<std::string>(std::move(read_buffer));
    asio::co_spawn(
        executor,
        [socket, subscriber, read_buf]() -> asio::awaitable<void> {
            for (;;) {
                boost::system::error_code err;
                const auto bytes = co_await asio::async_read_until(
                    *socket,
                    asio::dynamic_buffer(*read_buf),
                    '\n',
                    asio::redirect_error(asio::use_awaitable, err));
                if (err) break;
                std::string line = read_buf->substr(0, bytes);
                read_buf->erase(0, bytes);
                line = trim(line);
                if (line.empty()) continue;
                try {
                    const json msg = json::parse(line);
                    if (msg.value("cmd", "") == "unsubscribe") break;
                } catch (...) {
                    // Ignore malformed control frames on a streaming subscription socket
                }
            }
            subscriber->close();
        },
        asio::detached);

    while (!subscriber->is_closed()) {
        auto [lines, dropped] = subscriber->drain();
        if (dropped > 0) {
            std::string lag = json{
                {"event", "risk"},
                {"seq", 0},
                {"ts", now_epoch_ms()},
                {"data", json{{"type", "subscriber_lag"}, {"dropped_events", dropped}}},
            }.dump();
            lag.push_back('\n');
            co_await asio::async_write(
                *socket,
                asio::buffer(lag),
                asio::redirect_error(asio::use_awaitable, write_error));
            if (write_error) break;
        }

        if (!lines.empty()) {
            std::string batch;
            size_t total = 0;
            for (const auto& l : lines) total += l.size() + 1;
            batch.reserve(total);
            for (const auto& l : lines) {
                batch.append(l);
                batch.push_back('\n');
            }
            co_await asio::async_write(
                *socket,
                asio::buffer(batch),
                asio::redirect_error(asio::use_awaitable, write_error));
            if (write_error) break;
            continue;
        }

        boost::system::error_code wait_error;
        wake_timer->expires_at(asio::steady_timer::time_point::max());
        co_await wake_timer->async_wait(asio::redirect_error(asio::use_awaitable, wait_error));
    }

    events_.unsubscribe(subscriber);
    subscribers_.erase(subscriber);
    boost::system::error_code ignored;
    socket->cancel(ignored);
}

asio::awaitable<std::string> IpcServer::dispatch(const json& request) {
    try {
        const std::string command = request.at("cmd").get<std::string>();

        if (command == "health") {
            const auto snapshot = state_.snapshot();
            const json data = {
                {"connected", snapshot.connected},
                {"server_version", snapshot.server_version ? json(*snapshot.server_version) : json(nullptr)},
                {"next_order_id", snapshot.next_order_id ? json(*snapshot.next_order_id) : json(nullptr)},
                {"default_account", snapshot.default_account},
                {"position_count", snapshot.positions.size()},
                {"account_count", snapshot.accounts.size()},
                {"open_order_count", snapshot.open_orders.size()},
                {"execution_count", snapshot.executions.size()},
                {"subscriber_count", events_.subscriber_count()},
                {"risk", snapshot.risk},
                {"pacing", snapshot.pacing},
                {"last_error", snapshot.last_error ? json(*snapshot.last_error) : json(nullptr)},
            };
            co_return ok_response(data).dump();
        }

        if (command == "positions") {
            co_return ok_response(state_.snapshot().position_list()).dump();
        }

        if (command == "risk") {
            const auto snapshot = state_.snapshot();
            co_return ok_response(json{
                {"risk", snapshot.risk},
                {"pacing", snapshot.pacing},
            }).dump();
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

        if (command == "account") {
            const bool refresh = request.value("refresh", false);
            const auto snap = state_.snapshot();
            if (!refresh && !snap.accounts.empty()) {
                co_return ok_response(snap.accounts).dump();
            }
            if (!snap.connected) co_return error_response("not connected to IB Gateway").dump();
            co_return co_await send_command<std::map<std::string, AccountSummary>>(
                [refresh](ReplySender<std::map<std::string, AccountSummary>> reply) -> Command {
                    return RefreshAccountCmd{.force_wait = refresh, .reply = std::move(reply)};
                });
        }

        if (command == "pnl") {
            const std::string account = request.value("account", std::string{});
            const bool refresh = request.value("refresh", false);
            const auto snap = state_.snapshot();
            if (!refresh && (!snap.account_pnl.empty() || !snap.position_pnl.empty())) {
                const std::string resolved = !account.empty() ? account : snap.default_account;
                std::vector<PositionPnL> pos_list;
                pos_list.reserve(snap.position_pnl.size());
                for (const auto& [_, entry] : snap.position_pnl) {
                    if (resolved.empty() || entry.account == resolved) pos_list.push_back(entry);
                }
                const json acct_pnl = (!resolved.empty() && snap.account_pnl.contains(resolved))
                    ? json(snap.account_pnl.at(resolved))
                    : json(nullptr);
                co_return ok_response(json{
                    {"account", resolved},
                    {"account_pnl", acct_pnl},
                    {"positions", pos_list},
                    {"kill_switch_tripped", snap.risk.kill_switch_tripped},
                }).dump();
            }
            if (!snap.connected) co_return error_response("not connected to IB Gateway").dump();
            co_return co_await send_command<json>(
                [account, refresh](ReplySender<json> reply) -> Command {
                    return RefreshPnLCmd{.account = account, .force_wait = refresh, .reply = std::move(reply)};
                });
        }

        if (command == "contract") {
            if (!state_.snapshot().connected) co_return error_response("not connected to IB Gateway").dump();
            ContractSpec spec = parse_contract_from_request(request);
            co_return co_await send_command<std::vector<ResolvedContract>>(
                [spec = std::move(spec)](ReplySender<std::vector<ResolvedContract>> reply) mutable -> Command {
                    return ContractDetailsCmd{.contract = std::move(spec), .reply = std::move(reply)};
                });
        }

        if (command == "quote") {
            if (!state_.snapshot().connected) co_return error_response("not connected to IB Gateway").dump();
            QuoteRequest qreq;
            qreq.unsubscribe = request.value("unsubscribe", false);
            qreq.req_id = request.value("req_id", 0);
            if (!qreq.unsubscribe) {
                qreq.contract = parse_contract_from_request(request);
                qreq.stream = request.value("stream", false);
                qreq.regulatory_snapshot = request.value("regulatory_snapshot", false);
                qreq.tick_by_tick = request.value("tick_by_tick", std::string{});
                qreq.number_of_ticks = request.value("number_of_ticks", 0);
                qreq.ignore_size = request.value("ignore_size", false);
                qreq.generic_ticks = request.value("generic_ticks", std::string{});
            }
            co_return co_await send_command<json>(
                [qreq = std::move(qreq)](ReplySender<json> reply) mutable -> Command {
                    return QuoteCmd{.request = std::move(qreq), .reply = std::move(reply)};
                });
        }

        if (command == "bars") {
            if (!state_.snapshot().connected) co_return error_response("not connected to IB Gateway").dump();
            BarsRequest breq;
            breq.unsubscribe = request.value("unsubscribe", false);
            breq.req_id = request.value("req_id", 0);
            if (!breq.unsubscribe) {
                breq.contract = parse_contract_from_request(request);
                breq.end_date_time = request.value("end_date_time", std::string{});
                breq.duration = request.value("duration", std::string("1 D"));
                breq.bar_size = request.value("bar_size", std::string("5 mins"));
                breq.what_to_show = to_upper_ascii(request.value("what_to_show", std::string("TRADES")));
                breq.use_rth = request.value("use_rth", true);
                breq.format_date = request.value("format_date", 1);
                breq.keep_up_to_date = request.value("keep_up_to_date", false);
            }
            co_return co_await send_command<BarsResponse>(
                [breq = std::move(breq)](ReplySender<BarsResponse> reply) mutable -> Command {
                    return BarsCmd{.request = std::move(breq), .reply = std::move(reply)};
                });
        }

        if (command == "place_order") {
            if (!state_.snapshot().connected) co_return error_response("not connected to IB Gateway").dump();
            OrderRequest oreq = request.get<OrderRequest>();
            co_return co_await send_command<PlaceOrderResult>(
                [oreq = std::move(oreq)](ReplySender<PlaceOrderResult> reply) mutable -> Command {
                    return PlaceOrderCmd{.request = std::move(oreq), .reply = std::move(reply)};
                });
        }

        if (command == "cancel_order") {
            if (!state_.snapshot().connected) co_return error_response("not connected to IB Gateway").dump();
            const long order_id = request.at("order_id").get<long>();
            co_return co_await send_command<CancelOrderResult>(
                [order_id](ReplySender<CancelOrderResult> reply) -> Command {
                    return CancelOrderCmd{.order_id = order_id, .reply = std::move(reply)};
                });
        }

        if (command == "global_cancel") {
            if (!state_.snapshot().connected) co_return error_response("not connected to IB Gateway").dump();
            co_return co_await send_command<json>(
                [](ReplySender<json> reply) -> Command {
                    return GlobalCancelCmd{.reply = std::move(reply)};
                });
        }

        if (command == "open_orders") {
            const bool refresh = request.value("refresh", true);
            const bool all = request.value("all", false);
            const auto snap = state_.snapshot();
            if (!refresh) {
                std::vector<OrderRecord> out;
                out.reserve(snap.open_orders.size());
                for (const auto& [_, rec] : snap.open_orders) out.push_back(rec);
                co_return ok_response(out).dump();
            }
            if (!snap.connected) co_return error_response("not connected to IB Gateway").dump();
            co_return co_await send_command<std::vector<OrderRecord>>(
                [all](ReplySender<std::vector<OrderRecord>> reply) -> Command {
                    return OpenOrdersCmd{.all = all, .reply = std::move(reply)};
                });
        }

        if (command == "executions") {
            const bool refresh = request.value("refresh", true);
            const auto snap = state_.snapshot();
            if (!refresh) {
                std::vector<ExecutionRecord> out;
                out.reserve(snap.executions.size());
                for (const auto& [_, rec] : snap.executions) out.push_back(rec);
                co_return ok_response(out).dump();
            }
            if (!snap.connected) co_return error_response("not connected to IB Gateway").dump();
            ExecutionsFilter filter;
            filter.client_id = request.value("client_id", 0);
            filter.account = request.value("account", std::string{});
            filter.time = request.value("time", std::string{});
            filter.symbol = request.value("symbol", std::string{});
            filter.sec_type = request.value("sec_type", std::string{});
            filter.exchange = request.value("exchange", std::string{});
            filter.side = request.value("side", std::string{});
            co_return co_await send_command<std::vector<ExecutionRecord>>(
                [filter = std::move(filter)](ReplySender<std::vector<ExecutionRecord>> reply) mutable -> Command {
                    return ExecutionsCmd{.filter = std::move(filter), .reply = std::move(reply)};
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
