#include "ipc.hpp"
#include "state.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <variant>

using json = nlohmann::json;
using namespace std::chrono_literals;

namespace {

std::filesystem::path unique_socket_path() {
    static std::atomic<int> counter{0};
    const auto filename =
        "ibkrd-" + std::to_string(::getpid()) + "-" + std::to_string(counter.fetch_add(1)) + ".sock";
    return std::filesystem::temp_directory_path() / filename;
}

class IpcServerTest : public ::testing::Test {
protected:
    explicit IpcServerTest(std::size_t queue_capacity = 8) : commands_(queue_capacity) {}

    void SetUp() override {
        std::signal(SIGPIPE, SIG_IGN);
        socket_path_ = unique_socket_path();
        server_ = std::make_unique<IpcServer>(io_, socket_path_, commands_, state_);
        asio::co_spawn(io_, server_->run(), asio::detached);
        server_thread_ = std::jthread([this] { io_.run(); });

        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (std::chrono::steady_clock::now() < deadline) {
            std::error_code ec;
            if (std::filesystem::exists(socket_path_, ec)) return;
            std::this_thread::sleep_for(5ms);
        }
        FAIL() << "timed out waiting for IPC socket " << socket_path_;
    }

    void TearDown() override {
        stop_server();
        std::error_code ec;
        std::filesystem::remove(socket_path_, ec);
    }

    void stop_server() {
        if (!server_) return;
        commands_.close();
        server_->stop();
        if (server_thread_.joinable()) server_thread_.join();
        server_.reset();
    }

    json round_trip(const std::string& request_line) {
        asio::io_context client_io;
        asio::local::stream_protocol::socket socket(client_io);
        socket.connect(asio::local::stream_protocol::endpoint(socket_path_.string()));

        const std::string wire = request_line + "\n";
        asio::write(socket, asio::buffer(wire));

        std::string buffer;
        const auto bytes = asio::read_until(socket, asio::dynamic_buffer(buffer), '\n');
        return json::parse(buffer.substr(0, bytes));
    }

    std::filesystem::path socket_path_;
    CommandQueue commands_;
    WatchState state_;
    asio::io_context io_;
    std::unique_ptr<IpcServer> server_;
    std::jthread server_thread_;
};

class SmallQueueIpcServerTest : public IpcServerTest {
protected:
    SmallQueueIpcServerTest() : IpcServerTest(1) {}
};

} // namespace

TEST_F(IpcServerTest, HealthOfflineGuardsAndInvalidRequests) {
    const json health = round_trip(R"({"cmd":"health"})");
    EXPECT_EQ(health.at("ok"), true);
    EXPECT_EQ(health.at("data").at("connected"), false);
    EXPECT_TRUE(health.at("data").at("server_version").is_null());
    EXPECT_EQ(health.at("data").at("position_count"), 0);
    EXPECT_TRUE(health.at("data").at("last_error").is_null());

    const json offline_time = round_trip(R"({"cmd":"server_time"})");
    EXPECT_EQ(offline_time.at("ok"), false);

    const json offline_refresh = round_trip(R"({"cmd":"refresh"})");
    EXPECT_EQ(offline_refresh.at("ok"), false);

    for (const char* bad : {
             R"({"cmd":"nope"})",
             "{not-json",
             "[]",
             "{}",
         }) {
        SCOPED_TRACE(bad);
        const json reply = round_trip(bad);
        EXPECT_EQ(reply.at("ok"), false);
    }

    // Blank lines are ignored and subsequent commands succeed on the same socket.
    asio::io_context client_io;
    asio::local::stream_protocol::socket socket(client_io);
    socket.connect(asio::local::stream_protocol::endpoint(socket_path_.string()));
    const std::string wire = "\n  \r\n{\"cmd\":\"health\"}\n";
    asio::write(socket, asio::buffer(wire));
    std::string buffer;
    const auto bytes = asio::read_until(socket, asio::dynamic_buffer(buffer), '\n');
    const json after_blank = json::parse(buffer.substr(0, bytes));
    EXPECT_EQ(after_blank.at("ok"), true);
}

TEST_F(IpcServerTest, PositionsReflectLiveWatchStateUpdates) {
    state_.upsert_position(Position{
        .account = "DU1",
        .con_id = 265598,
        .symbol = "AAPL",
        .sec_type = "STK",
        .exchange = "NASDAQ",
        .currency = "USD",
        .position = 100.0,
        .avg_cost = 185.0,
    });
    state_.upsert_position(Position{
        .account = "DU1",
        .con_id = 272093,
        .symbol = "MSFT",
        .sec_type = "STK",
        .exchange = "NASDAQ",
        .currency = "USD",
        .position = 50.0,
        .avg_cost = 410.0,
    });

    const json initial = round_trip(R"({"cmd":"positions"})");
    ASSERT_EQ(initial.at("ok"), true);
    ASSERT_EQ(initial.at("data").size(), 2U);
    EXPECT_EQ(initial.at("data")[0].at("con_id"), 265598);
    EXPECT_EQ(initial.at("data")[0].at("exchange"), "NASDAQ");
    EXPECT_EQ(round_trip(R"({"cmd":"health"})").at("data").at("position_count"), 2);

    // Zero quantity removes the position live without calling refresh.
    state_.upsert_position(Position{
        .account = "DU1",
        .con_id = 265598,
        .symbol = "AAPL",
        .sec_type = "STK",
        .exchange = "NASDAQ",
        .currency = "USD",
        .position = 0.0,
        .avg_cost = 0.0,
    });

    const json after_close = round_trip(R"({"cmd":"positions"})");
    ASSERT_EQ(after_close.at("ok"), true);
    ASSERT_EQ(after_close.at("data").size(), 1U);
    EXPECT_EQ(after_close.at("data")[0].at("symbol"), "MSFT");
    EXPECT_EQ(round_trip(R"({"cmd":"health"})").at("data").at("position_count"), 1);
}

TEST_F(IpcServerTest, RefreshAndServerTimeRoundTripThroughCommandQueue) {
    state_.modify([](DaemonSnapshot& snapshot) {
        snapshot.connected = true;
        snapshot.server_version = 176;
    });

    std::jthread broker([&](std::stop_token stop_token) {
        int handled = 0;
        while (!stop_token.stop_requested() && handled < 2) {
            auto cmd = commands_.pop_wait_until(
                std::chrono::steady_clock::now() + 2s,
                [&] { return stop_token.stop_requested(); });
            if (!cmd) continue;
            std::visit([&](auto& value) {
                using T = std::decay_t<decltype(value)>;
                if constexpr (std::is_same_v<T, RefreshPositionsCmd>) {
                    value.reply.send(std::vector<Position>{
                        Position{
                            .account = "DU1",
                            .con_id = 265598,
                            .symbol = "AAPL",
                            .sec_type = "STK",
                            .exchange = "NASDAQ",
                            .currency = "USD",
                            .position = 10.0,
                            .avg_cost = 190.0,
                        },
                    });
                } else if constexpr (std::is_same_v<T, ServerTimeCmd>) {
                    value.reply.send(std::string("1700000000"));
                }
            }, *cmd);
            ++handled;
        }
    });

    const json refresh = round_trip(R"({"cmd":"refresh"})");
    ASSERT_EQ(refresh.at("ok"), true);
    ASSERT_EQ(refresh.at("data").size(), 1U);
    EXPECT_EQ(refresh.at("data")[0].at("con_id"), 265598);

    const json time = round_trip(R"({"cmd":"server_time"})");
    ASSERT_EQ(time.at("ok"), true);
    EXPECT_EQ(time.at("data"), "1700000000");
}

TEST_F(SmallQueueIpcServerTest, FullCommandQueueReturnsError) {
    state_.modify([](DaemonSnapshot& snapshot) { snapshot.connected = true; });
    auto blocker = std::make_shared<OneShotSlot<std::string>>(io_.get_executor(), 1s);
    ASSERT_TRUE(commands_.try_push(ServerTimeCmd{ReplySender<std::string>(blocker)}));

    const json reply = round_trip(R"({"cmd":"server_time"})");
    EXPECT_EQ(reply.at("ok"), false);
    EXPECT_EQ(reply.at("error"), "broker channel closed or full");
}

TEST_F(IpcServerTest, RejectsOversizedLineAndKeepsAcceptingClients) {
    {
        asio::io_context client_io;
        asio::local::stream_protocol::socket socket(client_io);
        socket.connect(asio::local::stream_protocol::endpoint(socket_path_.string()));

        const std::string oversized(IpcServer::max_line_bytes + 1024, 'a');
        boost::system::error_code write_error;
        asio::write(socket, asio::buffer(oversized), write_error);

        std::string buffer;
        boost::system::error_code read_error;
        const auto bytes =
            asio::read_until(socket, asio::dynamic_buffer(buffer), '\n', read_error);
        ASSERT_FALSE(read_error) << read_error.message();
        const json reply = json::parse(buffer.substr(0, bytes));
        EXPECT_EQ(reply.at("ok"), false);
        EXPECT_NE(reply.at("error").get<std::string>().find("too long"), std::string::npos);
    }

    const json health = round_trip(R"({"cmd":"health"})");
    EXPECT_EQ(health.at("ok"), true);
}

TEST_F(IpcServerTest, AcceptsLineAtMaximumLength) {
    std::string request = R"({"cmd":"health"})";
    ASSERT_LT(request.size() + 1, IpcServer::max_line_bytes);
    request.append(IpcServer::max_line_bytes - 1 - request.size(), ' ');

    const json reply = round_trip(request);
    EXPECT_EQ(reply.at("ok"), true);
}

TEST_F(IpcServerTest, SetsSocketModeAndRemovesSocketOnStop) {
    struct stat st {};
    ASSERT_EQ(::stat(socket_path_.c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 0777, 0660);

    stop_server();
    std::error_code ec;
    EXPECT_FALSE(std::filesystem::exists(socket_path_, ec));
}

TEST_F(IpcServerTest, SubscribeStreamsFilteredPushEventsAndUnsubscribes) {
    EventBus events(16);
    const auto sub_socket_path = unique_socket_path();
    CommandQueue sub_commands(8);
    WatchState sub_state;
    asio::io_context sub_io;
    auto sub_server = std::make_unique<IpcServer>(sub_io, sub_socket_path, sub_commands, sub_state, events);
    asio::co_spawn(sub_io, sub_server->run(), asio::detached);
    std::jthread sub_thread([&] { sub_io.run(); });
    struct StopGuard {
        CommandQueue& cmds;
        IpcServer& srv;
        std::jthread& thr;
        ~StopGuard() {
            cmds.close();
            srv.stop();
            if (thr.joinable()) thr.join();
        }
    } guard{sub_commands, *sub_server, sub_thread};

    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (std::chrono::steady_clock::now() < deadline) {
        std::error_code ec;
        if (std::filesystem::exists(sub_socket_path, ec)) break;
        std::this_thread::sleep_for(5ms);
    }

    asio::io_context client_io;
    asio::local::stream_protocol::socket socket(client_io);
    socket.connect(asio::local::stream_protocol::endpoint(sub_socket_path.string()));
    const std::string sub_cmd = R"({"cmd":"subscribe","topics":["tick","connection"],"symbols":["AAPL"]})" "\n";
    asio::write(socket, asio::buffer(sub_cmd));

    std::string buffer;
    auto read_json = [&]() -> json {
        const auto bytes = asio::read_until(socket, asio::dynamic_buffer(buffer), '\n');
        const std::string line = buffer.substr(0, bytes);
        buffer.erase(0, bytes);
        return json::parse(line);
    };

    const json ack = read_json();
    EXPECT_EQ(ack.at("ok"), true);
    EXPECT_EQ(ack.at("data").at("subscribed"), true);

    events.publish("tick", json{{"price", 400.0}}, "MSFT"); // filtered by symbol
    events.publish("order_status", json{{"status", "Submitted"}}, "AAPL"); // filtered by topic
    events.publish("tick", json{{"price", 190.5}}, "AAPL");
    events.publish("connection", json{{"connected", false}});

    const json e1 = read_json();
    EXPECT_EQ(e1.at("event"), "tick");
    EXPECT_EQ(e1.at("data").at("price"), 190.5);

    const json e2 = read_json();
    EXPECT_EQ(e2.at("event"), "connection");
    EXPECT_EQ(e2.at("data").at("connected"), false);

    const std::string unsub = R"({"cmd":"unsubscribe"})" "\n";
    asio::write(socket, asio::buffer(unsub));

    const auto wait_end = std::chrono::steady_clock::now() + 2s;
    while (std::chrono::steady_clock::now() < wait_end && events.subscriber_count() > 0) {
        std::this_thread::sleep_for(5ms);
    }
    EXPECT_EQ(events.subscriber_count(), 0U);

    std::error_code ec;
    std::filesystem::remove(sub_socket_path, ec);
}

TEST_F(IpcServerTest, DispatchesAccountPnlMarketDataAndOrderCommands) {
    state_.modify([](DaemonSnapshot& snapshot) {
        snapshot.connected = true;
        snapshot.server_version = 176;
        snapshot.next_order_id = 100;
    });

    std::jthread broker([&](std::stop_token stop_token) {
        int handled = 0;
        while (!stop_token.stop_requested() && handled < 8) {
            auto cmd = commands_.pop_wait_until(
                std::chrono::steady_clock::now() + 2s,
                [&] { return stop_token.stop_requested(); });
            if (!cmd) continue;
            std::visit([&](auto& value) {
                using T = std::decay_t<decltype(value)>;
                if constexpr (std::is_same_v<T, RefreshAccountCmd>) {
                    value.reply.send(std::map<std::string, AccountSummary>{
                        {"DU1", AccountSummary{.account = "DU1", .net_liquidation = 100000.0, .buying_power = 200000.0}},
                    });
                } else if constexpr (std::is_same_v<T, RefreshPnLCmd>) {
                    value.reply.send(json{{"account", "DU1"}, {"daily_pnl", 125.5}});
                } else if constexpr (std::is_same_v<T, ContractDetailsCmd>) {
                    ResolvedContract rc;
                    rc.contract = value.contract;
                    rc.contract.con_id = 265598;
                    rc.min_tick = 0.01;
                    value.reply.send(std::vector<ResolvedContract>{rc});
                } else if constexpr (std::is_same_v<T, QuoteCmd>) {
                    value.reply.send(json{{"symbol", value.request.contract.symbol}, {"bid", 189.0}, {"ask", 189.5}});
                } else if constexpr (std::is_same_v<T, BarsCmd>) {
                    BarsResponse resp;
                    resp.contract = value.request.contract;
                    resp.bars.push_back(BarData{.time = "20261226 10:00:00", .open = 188, .high = 190, .low = 187, .close = 189, .volume = 1000});
                    value.reply.send(std::move(resp));
                } else if constexpr (std::is_same_v<T, PlaceOrderCmd>) {
                    value.reply.send(PlaceOrderResult{.order_id = 100, .client_order_id = value.request.client_order_id, .status = "PendingSubmit"});
                } else if constexpr (std::is_same_v<T, CancelOrderCmd>) {
                    value.reply.send(CancelOrderResult{.order_id = value.order_id, .status = "CancelRequested"});
                } else if constexpr (std::is_same_v<T, ExecutionsCmd>) {
                    value.reply.send(std::vector<ExecutionRecord>{
                        ExecutionRecord{.exec_id = "e1", .order_id = 100, .side = "BOT", .shares = 10.0, .price = 189.0, .commission = 1.0},
                    });
                }
            }, *cmd);
            ++handled;
        }
    });

    EXPECT_EQ(round_trip(R"({"cmd":"account","refresh":true})").at("data").at("DU1").at("net_liquidation"), 100000.0);
    EXPECT_EQ(round_trip(R"({"cmd":"pnl","refresh":true})").at("data").at("daily_pnl"), 125.5);
    EXPECT_EQ(round_trip(R"({"cmd":"contract","symbol":"AAPL"})").at("data")[0].at("contract").at("con_id"), 265598);
    EXPECT_EQ(round_trip(R"({"cmd":"quote","symbol":"AAPL"})").at("data").at("ask"), 189.5);
    EXPECT_EQ(round_trip(R"({"cmd":"bars","symbol":"AAPL","duration":"1 D","bar_size":"5 mins"})").at("data").at("bars").size(), 1U);
    EXPECT_EQ(round_trip(R"({"cmd":"place_order","client_order_id":"c1","symbol":"AAPL","action":"BUY","quantity":10,"order_type":"LMT","limit_price":189.0})").at("data").at("order_id"), 100);
    EXPECT_EQ(round_trip(R"({"cmd":"cancel_order","order_id":100})").at("data").at("status"), "CancelRequested");
    EXPECT_EQ(round_trip(R"({"cmd":"executions"})").at("data")[0].at("commission"), 1.0);
}
