#include "strategy/client.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <vector>

using nlohmann::json;
using namespace std::chrono_literals;
using namespace strategy;

namespace {

class ScopedEnvVar {
public:
    ScopedEnvVar(const char* key, std::optional<const char*> val) : key_(key) {
        if (const char* old = std::getenv(key_)) prev_ = old;
        if (val) {
            ::setenv(key_, *val, 1);
        } else {
            ::unsetenv(key_);
        }
    }

    ~ScopedEnvVar() {
        if (prev_) {
            ::setenv(key_, prev_->c_str(), 1);
        } else {
            ::unsetenv(key_);
        }
    }

private:
    const char* key_;
    std::optional<std::string> prev_{};
};

} // namespace

TEST(IpcBrokerClientTest, ParsesEnvironmentConfiguration) {
    {
        ScopedEnvVar sock("IBKRD_SOCKET", "/run/ibkrd/ibkrd.sock");
        ScopedEnvVar timeout("IBKRD_RPC_TIMEOUT_MS", "5000");
        const auto cfg = IpcClientConfig::from_env();
        ASSERT_TRUE(cfg.has_value()) << cfg.error();
        EXPECT_EQ(cfg->socket_path, "/run/ibkrd/ibkrd.sock");
        EXPECT_EQ(cfg->rpc_timeout, 5000ms);
    }
    {
        ScopedEnvVar bad_timeout("IBKRD_RPC_TIMEOUT_MS", "-10");
        EXPECT_FALSE(IpcClientConfig::from_env().has_value());
    }
}

TEST(IpcBrokerClientTest, WireProtocolOverSocketPairHandlesDualStreamsBatchesAndErrors) {
    std::mutex workers_mutex;
    std::vector<std::jthread> workers;

    auto connector = [&]() -> Result<int> {
        int pair[2]{-1, -1};
        if (::socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0) {
            return std::unexpected(std::string("socketpair failed: ") + std::strerror(errno));
        }
        const int client_fd = pair[0];
        const int server_fd = pair[1];

        std::lock_guard lock(workers_mutex);
        workers.emplace_back([server_fd] {
            std::string buf;
            char chunk[2048];
            for (;;) {
                const ssize_t n = ::recv(server_fd, chunk, sizeof(chunk), 0);
                if (n <= 0) break;
                buf.append(chunk, static_cast<std::size_t>(n));
                while (const auto nl = buf.find('\n') != std::string::npos ? std::optional<std::size_t>(buf.find('\n')) : std::nullopt) {
                    const std::string line = buf.substr(0, *nl);
                    buf.erase(0, *nl + 1);
                    if (line.empty()) continue;
                    const json req = json::parse(line);
                    const std::string cmd = req.at("cmd").get<std::string>();

                    if (cmd == "subscribe") {
                        const std::string batch =
                            R"({"ok":true,"data":{"subscribed":true,"topics":["tick","bar"]}})" "\n"
                            R"({"event":"tick","seq":1,"ts":100,"data":{"source":"mkt_data","req_id":7,"symbol":"SPY","con_id":756733,"field":"LAST","price":591.25}})" "\n"
                            R"({"event":"bar","seq":2,"ts":101,"data":{"req_id":8,"symbol":"SPY","bar":{"time":"20261227 10:00:00","open":590,"high":592,"low":589,"close":591.25,"volume":1000,"count":10,"wap":591.0}}})" "\n";
                        (void)::send(server_fd, batch.data(), batch.size(), 0);
                    } else if (cmd == "unsubscribe") {
                        ::close(server_fd);
                        return;
                    } else if (cmd == "health") {
                        const std::string reply =
                            R"({"ok":true,"data":{"connected":true,"server_version":176,"next_order_id":77,"default_account":"DU1"}})" "\n";
                        (void)::send(server_fd, reply.data(), reply.size(), 0);
                    } else if (cmd == "contract") {
                        const std::string reply =
                            R"({"ok":true,"data":[{"contract":{"con_id":756733,"symbol":"SPY","sec_type":"STK","exchange":"SMART","currency":"USD"},"min_tick":0.01}]})" "\n";
                        (void)::send(server_fd, reply.data(), reply.size(), 0);
                    } else if (cmd == "place_order") {
                        const std::string reply = json{
                            {"ok", true},
                            {"data", {
                                {"order_id", 77},
                                {"client_order_id", req.at("client_order_id")},
                                {"status", "PendingSubmit"},
                                {"orders", json::array()},
                            }},
                        }.dump() + "\n";
                        (void)::send(server_fd, reply.data(), reply.size(), 0);
                    } else if (cmd == "cancel_order") {
                        const std::string reply =
                            R"({"ok":false,"error":"order already filled"})" "\n";
                        (void)::send(server_fd, reply.data(), reply.size(), 0);
                    }
                }
            }
            ::close(server_fd);
        });
        return client_fd;
    };

    {
        IpcBrokerClient client(IpcClientConfig{.rpc_timeout = 2000ms}, connector);

        auto stream_res = client.subscribe_events({"tick", "bar"}, {"SPY"});
        ASSERT_TRUE(stream_res.has_value()) << stream_res.error();
        auto& stream = *stream_res;

        const auto health = client.health();
        ASSERT_TRUE(health.has_value()) << health.error();
        EXPECT_TRUE(health->connected);
        EXPECT_EQ(health->next_order_id, 77);

        const auto contracts = client.resolve_contract(ContractSpec::stock("SPY"));
        ASSERT_TRUE(contracts.has_value()) << contracts.error();
        ASSERT_EQ(contracts->size(), 1U);
        EXPECT_EQ(contracts->front().contract.con_id, 756733);

        const auto placed = client.place_order(
            OrderBuilder::buy(ContractSpec::stock("SPY"), 10.0).client_id("s:77").limit(591.0).build());
        ASSERT_TRUE(placed.has_value()) << placed.error();
        EXPECT_EQ(placed->order_id, 77);

        const auto cancel_err = client.cancel_order(77);
        EXPECT_FALSE(cancel_err.has_value());
        EXPECT_EQ(cancel_err.error(), "order already filled");

        // Both batched events queued behind the subscribe ack are drained cleanly.
        const auto ev1 = stream->next_event(1000ms);
        ASSERT_TRUE(ev1.has_value() && ev1->has_value());
        EXPECT_DOUBLE_EQ(*std::get<TickEvent>(**ev1).price, 591.25);

        const auto ev2 = stream->next_event(1000ms);
        ASSERT_TRUE(ev2.has_value() && ev2->has_value());
        EXPECT_DOUBLE_EQ(std::get<BarEvent>(**ev2).bar.close, 591.25);

        // Timeout returns std::nullopt without error while stream remains open.
        const auto idle = stream->next_event(20ms);
        ASSERT_TRUE(idle.has_value());
        EXPECT_FALSE(idle->has_value());

        stream->close();
    }

    for (auto& w : workers) {
        if (w.joinable()) w.join();
    }
}

TEST(IpcBrokerClientTest, DualSocketRpcAndBatchedEventStreamingRoundTrip) {
    static std::atomic<int> seq{0};
    const std::string sock_path =
        "/tmp/t1x-strat-" + std::to_string(::getpid()) + "-" + std::to_string(seq.fetch_add(1)) + ".sock";
    std::filesystem::remove(sock_path);

    const int listen_fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (listen_fd < 0 && (errno == EPERM || errno == EACCES)) {
        GTEST_SKIP() << "AF_UNIX socket creation blocked by sandbox";
    }
    ASSERT_GE(listen_fd, 0);

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, sock_path.c_str(), sock_path.size() + 1);
    if (::bind(listen_fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) < 0) {
        const int err = errno;
        ::close(listen_fd);
        if (err == EPERM || err == EACCES) {
            GTEST_SKIP() << "AF_UNIX bind blocked by sandbox";
        }
        FAIL() << "bind failed: " << std::strerror(err);
    }
    ASSERT_EQ(::listen(listen_fd, 4), 0);

    // Probe client connect capability (macOS sandbox-exec may block AF_UNIX connect with EPERM).
    {
        const int probe_fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
        ASSERT_GE(probe_fd, 0);
        if (::connect(probe_fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) < 0) {
            const int err = errno;
            ::close(probe_fd);
            ::close(listen_fd);
            std::filesystem::remove(sock_path);
            if (err == EPERM || err == EACCES) {
                GTEST_SKIP() << "AF_UNIX connect blocked by sandbox";
            }
            FAIL() << "probe connect failed: " << std::strerror(err);
        }
        const int accepted = ::accept(listen_fd, nullptr, nullptr);
        if (accepted >= 0) ::close(accepted);
        ::close(probe_fd);
    }

    std::jthread fake_broker([&] {
        // Accept 2 connections: 1) subscribe stream, 2) RPC control socket.
        for (int c = 0; c < 2; ++c) {
            const int client_fd = ::accept(listen_fd, nullptr, nullptr);
            if (client_fd < 0) break;
            std::jthread([client_fd] {
                std::string buf;
                char chunk[1024];
                for (;;) {
                    const ssize_t n = ::recv(client_fd, chunk, sizeof(chunk), 0);
                    if (n <= 0) break;
                    buf.append(chunk, static_cast<std::size_t>(n));
                    const auto nl = buf.find('\n');
                    if (nl == std::string::npos) continue;
                    const json req = json::parse(buf.substr(0, nl));
                    buf.erase(0, nl + 1);
                    const std::string cmd = req.at("cmd").get<std::string>();

                    if (cmd == "subscribe") {
                        // Send ack AND two batched events in one single write() to test client framing!
                        const std::string batch =
                            R"({"ok":true,"data":{"subscribed":true,"topics":["tick","connection"]}})" "\n"
                            R"({"event":"tick","seq":1,"ts":100,"data":{"source":"mkt_data","req_id":7,"symbol":"SPY","con_id":756733,"field":"LAST","price":590.5}})" "\n"
                            R"({"event":"connection","seq":2,"ts":101,"data":{"connected":true,"server_version":176,"next_order_id":55}})" "\n";
                        (void)::send(client_fd, batch.data(), batch.size(), 0);
                    } else if (cmd == "unsubscribe") {
                        break;
                    } else if (cmd == "health") {
                        const std::string reply =
                            R"({"ok":true,"data":{"connected":true,"server_version":176,"next_order_id":55,"default_account":"DU1"}})" "\n";
                        (void)::send(client_fd, reply.data(), reply.size(), 0);
                    } else if (cmd == "place_order") {
                        const std::string reply = json{
                            {"ok", true},
                            {"data", {
                                {"order_id", 55},
                                {"client_order_id", req.at("client_order_id")},
                                {"status", "PendingSubmit"},
                                {"orders", json::array()},
                            }},
                        }.dump() + "\n";
                        (void)::send(client_fd, reply.data(), reply.size(), 0);
                    }
                }
                ::close(client_fd);
            }).detach();
        }
    });

    IpcBrokerClient client(IpcClientConfig{.socket_path = sock_path, .rpc_timeout = 2000ms});

    auto stream_res = client.subscribe_events({"tick", "connection"}, {"SPY"});
    ASSERT_TRUE(stream_res.has_value()) << stream_res.error();
    auto& stream = *stream_res;

    auto health = client.health();
    ASSERT_TRUE(health.has_value()) << health.error();
    EXPECT_TRUE(health->connected);
    EXPECT_EQ(health->next_order_id, 55);

    auto placed = client.place_order(
        OrderBuilder::buy(ContractSpec::stock("SPY"), 5.0).client_id("c-55").limit(590.0).build());
    ASSERT_TRUE(placed.has_value()) << placed.error();
    EXPECT_EQ(placed->order_id, 55);

    // Drain both batched events that arrived with the subscribe ack!
    auto ev1 = stream->next_event(1000ms);
    ASSERT_TRUE(ev1.has_value() && ev1->has_value());
    EXPECT_DOUBLE_EQ(*std::get<TickEvent>(**ev1).price, 590.5);

    auto ev2 = stream->next_event(1000ms);
    ASSERT_TRUE(ev2.has_value() && ev2->has_value());
    EXPECT_TRUE(std::get<ConnectionEvent>(**ev2).connected);

    stream->close();
    ::close(listen_fd);
    fake_broker.join();
    std::filesystem::remove(sock_path);
}
