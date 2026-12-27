#include "broker.hpp"
#include "fake_gateway.hpp"

#include <boost/asio.hpp>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <cmath>
#include <limits>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

using json = nlohmann::json;
using namespace std::chrono_literals;

namespace {

int allocate_test_port() {
    static std::atomic<int> next_port{14000};
    return next_port.fetch_add(1, std::memory_order_relaxed);
}

Config make_config(int port, bool enable_trading = false) {
    Config cfg;
    cfg.ibkr_host = "127.0.0.1";
    cfg.ibkr_port = port;
    cfg.client_id = 7;
    cfg.socket_path = "/tmp/ibkrd-test-unused.sock";
    cfg.allow_trading = enable_trading;
    cfg.read_only_api = !enable_trading;
    cfg.risk.max_order_notional = 50000.0;
    cfg.risk.max_position_size = 500.0;
    cfg.risk.max_daily_drawdown = 1000.0;
    cfg.risk.max_daily_drawdown_pct = 0.05;
    return cfg;
}

class BrokerHarness {
public:
    BrokerHarness(Config cfg, PacingLimits pacing_limits = {})
        : config(std::move(cfg)),
          gateway(config.ibkr_host + ":" + std::to_string(config.ibkr_port)),
          commands(128),
          events(1024),
          risk(config),
          pacing(pacing_limits) {}

    ~BrokerHarness() {
        stop();
        events.close_all();
    }

    void start() {
        sub = events.subscribe({}, {}, nullptr);
        broker_thread = std::jthread([this](std::stop_token stop_token) {
            run_broker(config, commands, state, events, risk, pacing, stop_token);
        });
    }

    void stop() {
        if (broker_thread.joinable()) {
            broker_thread.request_stop();
            commands.close();
            broker_thread.join();
        }
    }

    bool wait_connected(std::chrono::steady_clock::duration timeout = 5s) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline) {
            if (state.snapshot().connected) return true;
            std::this_thread::sleep_for(5ms);
        }
        return state.snapshot().connected;
    }

    bool wait_ready(std::chrono::steady_clock::duration timeout = 5s) {
        if (!wait_connected(timeout)) return false;
        // Wait until initial sync finishes and session_loop is servicing commands.
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline) {
            if (gateway.executions_calls().size() >= 1) {
                auto t = send_cmd<std::string>([](auto reply) {
                    return ServerTimeCmd{std::move(reply)};
                }, 2s);
                if (t.has_value()) return true;
            }
            std::this_thread::sleep_for(5ms);
        }
        return false;
    }

    bool wait_until(
        const std::function<bool()>& pred,
        std::chrono::steady_clock::duration timeout = 5s) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline) {
            if (pred()) return true;
            std::this_thread::sleep_for(5ms);
        }
        return pred();
    }

    std::vector<json> drain_events() {
        if (!sub) return {};
        auto [lines, dropped] = sub->drain();
        EXPECT_EQ(dropped, 0U);
        std::vector<json> out;
        out.reserve(lines.size());
        for (const auto& line : lines) {
            out.push_back(json::parse(line));
        }
        return out;
    }

    template <typename T, typename MakeCmd>
    OneShotSlot<T>::Result send_cmd(MakeCmd&& make_cmd, std::chrono::steady_clock::duration timeout = 20s) {
        asio::io_context io;
        auto slot = std::make_shared<OneShotSlot<T>>(io.get_executor(), timeout);
        if (!commands.try_push(make_cmd(ReplySender<T>(slot)))) {
            return std::unexpected("command queue full or closed");
        }
        typename OneShotSlot<T>::Result result;
        asio::co_spawn(io, [&]() -> asio::awaitable<void> {
            result = co_await slot->wait();
        }, asio::detached);
        io.run();
        return result;
    }

    std::expected<std::vector<Position>, std::string> refresh_positions() {
        return send_cmd<std::vector<Position>>([](auto reply) {
            return RefreshPositionsCmd{std::move(reply)};
        });
    }

    std::expected<std::string, std::string> server_time() {
        return send_cmd<std::string>([](auto reply) {
            return ServerTimeCmd{std::move(reply)};
        });
    }

    std::expected<std::map<std::string, AccountSummary>, std::string> refresh_account(bool force_wait = true) {
        return send_cmd<std::map<std::string, AccountSummary>>([force_wait](auto reply) {
            return RefreshAccountCmd{force_wait, std::move(reply)};
        });
    }

    std::expected<json, std::string> refresh_pnl(std::string account = "", bool force_wait = true) {
        return send_cmd<json>([&](auto reply) {
            return RefreshPnLCmd{std::move(account), force_wait, std::move(reply)};
        });
    }

    std::expected<std::vector<ResolvedContract>, std::string> contract_details(ContractSpec spec) {
        return send_cmd<std::vector<ResolvedContract>>([&](auto reply) {
            return ContractDetailsCmd{std::move(spec), std::move(reply)};
        });
    }

    std::expected<json, std::string> quote(QuoteRequest req) {
        return send_cmd<json>([&](auto reply) {
            return QuoteCmd{std::move(req), std::move(reply)};
        });
    }

    std::expected<BarsResponse, std::string> bars(BarsRequest req) {
        return send_cmd<BarsResponse>([&](auto reply) {
            return BarsCmd{std::move(req), std::move(reply)};
        });
    }

    std::expected<PlaceOrderResult, std::string> place_order(OrderRequest req) {
        return send_cmd<PlaceOrderResult>([&](auto reply) {
            return PlaceOrderCmd{std::move(req), std::move(reply)};
        });
    }

    std::expected<CancelOrderResult, std::string> cancel_order(long order_id) {
        return send_cmd<CancelOrderResult>([order_id](auto reply) {
            return CancelOrderCmd{order_id, std::move(reply)};
        });
    }

    std::expected<json, std::string> global_cancel() {
        return send_cmd<json>([](auto reply) {
            return GlobalCancelCmd{std::move(reply)};
        });
    }

    std::expected<std::vector<OrderRecord>, std::string> open_orders(bool all = false) {
        return send_cmd<std::vector<OrderRecord>>([all](auto reply) {
            return OpenOrdersCmd{all, std::move(reply)};
        });
    }

    std::expected<std::vector<ExecutionRecord>, std::string> executions(ExecutionsFilter filter = {}) {
        return send_cmd<std::vector<ExecutionRecord>>([&](auto reply) {
            return ExecutionsCmd{std::move(filter), std::move(reply)};
        });
    }

    Config config;
    fake_tws::Gateway gateway;
    CommandQueue commands;
    WatchState state;
    EventBus events;
    RiskEngine risk;
    PacingTracker pacing;
    std::shared_ptr<EventSubscriber> sub;
    std::jthread broker_thread;
};

Contract make_tws_contract(int con_id, std::string symbol, std::string exchange = "NASDAQ") {
    Contract c;
    c.conId = con_id;
    c.symbol = std::move(symbol);
    c.secType = "STK";
    c.exchange = std::move(exchange);
    c.currency = "USD";
    return c;
}

bool has_event(const std::vector<json>& events, const std::string& name, const std::function<bool(const json&)>& pred = {}) {
    for (const auto& e : events) {
        if (e.value("event", "") == name) {
            if (!pred || pred(e.at("data"))) return true;
        }
    }
    return false;
}

} // namespace

TEST(BrokerTwsTest, HandshakeInitialSyncAndCleanShutdown) {
    Config cfg = make_config(allocate_test_port());
    BrokerHarness h(cfg);
    h.gateway.set_server_version(179);
    h.gateway.set_initial_next_order_id(42);
    h.gateway.set_managed_accounts(" DU111 , DU222 ");
    h.gateway.on_connect = [](fake_tws::Session& s, const fake_tws::ConnectCall&) {
        s.post([](DefaultEWrapper& w) {
            w.managedAccounts(" DU111 , DU222 ");
            w.nextValidId(42);
            // Lower nextValidId must not move the cursor backward.
            w.nextValidId(10);
            w.nextValidId(50);
        });
        return true;
    };

    h.start();
    ASSERT_TRUE(h.wait_ready());

    const auto connects = h.gateway.connect_calls();
    ASSERT_EQ(connects.size(), 1U);
    EXPECT_EQ(connects[0].host, "127.0.0.1");
    EXPECT_EQ(connects[0].port, cfg.ibkr_port);
    EXPECT_EQ(connects[0].client_id, 7);
    EXPECT_FALSE(connects[0].extra_auth);

    const auto snap = h.state.snapshot();
    EXPECT_TRUE(snap.connected);
    EXPECT_EQ(snap.server_version, 179);
    EXPECT_EQ(snap.next_order_id, 50);
    EXPECT_EQ(snap.default_account, "DU111");
    EXPECT_FALSE(snap.last_error.has_value());

    // Initial sync calls ran on startup.
    EXPECT_GE(h.gateway.req_positions_count(), 1);
    ASSERT_GE(h.gateway.account_summary_calls().size(), 2U);
    EXPECT_EQ(h.gateway.account_summary_calls()[0].group_name, "All");
    EXPECT_NE(h.gateway.account_summary_calls()[0].tags.find("NetLiquidation"), std::string::npos);
    EXPECT_EQ(h.gateway.account_summary_calls()[1].tags, "$LEDGER:ALL");
    ASSERT_GE(h.gateway.pnl_calls().size(), 1U);
    EXPECT_EQ(h.gateway.pnl_calls()[0].account, "DU111");
    ASSERT_GE(h.gateway.open_orders_calls().size(), 1U);
    EXPECT_FALSE(h.gateway.open_orders_calls()[0]);
    EXPECT_GE(h.gateway.executions_calls().size(), 1U);

    // Explicit IBKR_ACCOUNT takes precedence over managedAccounts().
    const auto evts_before_stop = h.drain_events();
    EXPECT_TRUE(has_event(evts_before_stop, "connection", [](const json& d) {
        return d.value("connected", false) && d.value("server_version", 0) == 179 && d.value("next_order_id", 0) == 50;
    }));

    h.stop();
    EXPECT_FALSE(h.state.snapshot().connected);
    EXPECT_TRUE(has_event(h.drain_events(), "connection", [](const json& d) {
        return !d.value("connected", true) && d.value("reason", "") == "shutdown";
    }));
}

TEST(BrokerTwsTest, ReconnectsAfterConnectFailureDisconnectAndReaderExceptions) {
    Config cfg = make_config(allocate_test_port());
    BrokerHarness h(cfg);
    std::atomic<int> attempts{0};
    h.gateway.on_connect = [&](fake_tws::Session& s, const fake_tws::ConnectCall&) {
        const int n = attempts.fetch_add(1) + 1;
        if (n == 1) return false; // first attempt refused
        s.post([n](DefaultEWrapper& w) {
            w.managedAccounts("DU999");
            w.nextValidId(100 + n);
        });
        return true;
    };

    const auto t0 = std::chrono::steady_clock::now();
    h.start();
    ASSERT_TRUE(h.wait_until([&] { return h.state.snapshot().last_error.has_value(); }, 2s));
    EXPECT_NE(h.state.snapshot().last_error->find("failed to connect"), std::string::npos);

    // Retries after ~1s backoff and connects on attempt 2.
    ASSERT_TRUE(h.wait_connected(4s));
    EXPECT_GE(std::chrono::steady_clock::now() - t0, 800ms);
    EXPECT_EQ(attempts.load(), 2);
    EXPECT_FALSE(h.state.snapshot().last_error.has_value());

    // Force socket disconnect via connectionClosed().
    auto s2 = h.gateway.latest_session();
    ASSERT_NE(s2, nullptr);
    s2->force_disconnect();
    ASSERT_TRUE(h.wait_until([&] { return !h.state.snapshot().connected; }, 2s));
    ASSERT_TRUE(h.wait_connected(4s));
    EXPECT_EQ(attempts.load(), 3);

    // Reader thread std::exception is caught cleanly and triggers reconnect.
    auto s3 = h.gateway.latest_session();
    ASSERT_NE(s3, nullptr);
    s3->post_exception("boom in processMsgs");
    ASSERT_TRUE(h.wait_until([&] { return !h.state.snapshot().connected; }, 2s));
    ASSERT_TRUE(h.wait_connected(4s));
    EXPECT_EQ(attempts.load(), 4);

    // Reader thread unknown exception is caught cleanly and triggers reconnect.
    auto s4 = h.gateway.latest_session();
    ASSERT_NE(s4, nullptr);
    s4->post_unknown_exception();
    ASSERT_TRUE(h.wait_until([&] { return !h.state.snapshot().connected; }, 2s));
    ASSERT_TRUE(h.wait_connected(4s));
    EXPECT_EQ(attempts.load(), 5);
}

TEST(BrokerTwsTest, PositionsAndPnLLifecycleSyncAndUnsubscribe) {
    Config cfg = make_config(allocate_test_port());
    cfg.default_account = "DU100";
    BrokerHarness h(cfg);

    std::atomic<int> phase{0};
    h.gateway.on_req_positions = [&](fake_tws::Session& s) {
        s.post([p = phase.load()](DefaultEWrapper& w) {
            Contract aapl = make_tws_contract(265598, "aapl", "");
            aapl.primaryExchange = "nasdaq";
            w.position("DU100", aapl, DecimalFunctions::doubleToDecimal(100.0), 185.0);

            if (p == 0) {
                Contract msft = make_tws_contract(272093, "msft", "NASDAQ");
                w.position("DU100", msft, DecimalFunctions::doubleToDecimal(std::numeric_limits<double>::quiet_NaN()), 1e120);
                Contract other = make_tws_contract(999, "spy", "ARCA");
                w.position("DU_OTHER", other, DecimalFunctions::doubleToDecimal(5.0), 500.0);
            }
            w.positionEnd();
        });
    };

    h.gateway.on_req_pnl_single = [](fake_tws::Session& s, const fake_tws::PnLSingleCall& call) {
        s.post([req_id = call.req_id, con_id = call.con_id](DefaultEWrapper& w) {
            if (con_id == 265598) {
                w.pnlSingle(req_id, DecimalFunctions::doubleToDecimal(100.0), 125.0, 250.0, 10.0, 18750.0);
            }
        });
    };

    h.start();
    ASSERT_TRUE(h.wait_ready());

    ASSERT_TRUE(h.wait_until([&] {
        return h.state.snapshot().position_pnl.contains(265598);
    }));

    // Verify sanitization and primaryExchange fallback.
    auto snap = h.state.snapshot();
    EXPECT_EQ(snap.default_account, "DU100");
    // MSFT had NaN quantity -> sanitized to 0.0 -> removed from WatchState.
    EXPECT_FALSE(snap.positions.contains({"DU100", 272093}));
    ASSERT_TRUE(snap.positions.contains({"DU100", 265598}));
    const auto& aapl_pos = snap.positions.at({"DU100", 265598});
    EXPECT_EQ(aapl_pos.symbol, "AAPL");
    EXPECT_EQ(aapl_pos.exchange, "NASDAQ");
    EXPECT_DOUBLE_EQ(aapl_pos.daily_pnl.value(), 125.0);
    EXPECT_DOUBLE_EQ(aapl_pos.unrealized_pnl.value(), 250.0);
    EXPECT_DOUBLE_EQ(aapl_pos.realized_pnl.value(), 10.0);
    EXPECT_DOUBLE_EQ(aapl_pos.market_value.value(), 18750.0);
    EXPECT_EQ(snap.position_pnl.at(265598).symbol, "AAPL");

    // Verify DU_OTHER position did NOT get a pnlSingle subscription under DU100.
    for (const auto& call : h.gateway.pnl_single_calls()) {
        EXPECT_NE(call.con_id, 999);
    }

    // Refresh positions with MSFT removed -> cancelPnLSingle issued for 272093.
    phase.store(1);
    auto refreshed = h.refresh_positions();
    ASSERT_TRUE(refreshed.has_value()) << refreshed.error();
    ASSERT_EQ(refreshed->size(), 1U);
    EXPECT_DOUBLE_EQ((*refreshed)[0].daily_pnl.value(), 125.0);
    EXPECT_EQ(h.gateway.cancel_pnl_single_calls().size(), 1U);

    // Server time and explicit account PnL query.
    auto ts = h.server_time();
    ASSERT_TRUE(ts.has_value()) << ts.error();
    EXPECT_EQ(*ts, "1700000000");

    auto pnl_json = h.refresh_pnl("DU100", true);
    ASSERT_TRUE(pnl_json.has_value()) << pnl_json.error();
    EXPECT_EQ(pnl_json->at("account"), "DU100");
    EXPECT_EQ(pnl_json->at("positions").size(), 1U);

    // Request-level error id=0 fails fetch_positions and fetch_server_time cleanly.
    h.gateway.on_req_positions = [](fake_tws::Session& s) {
        s.post([](DefaultEWrapper& w) {
            w.error(0, 0, 504, "positions failed", "");
        });
    };
    auto pos_err = h.refresh_positions();
    ASSERT_FALSE(pos_err.has_value());
    EXPECT_EQ(pos_err.error(), "positions failed");

    h.gateway.on_req_current_time = [](fake_tws::Session& s) {
        s.post([](DefaultEWrapper& w) {
            w.error(0, 0, 504, "time failed", "");
        });
    };
    auto time_err = h.server_time();
    ASSERT_FALSE(time_err.has_value());
    EXPECT_EQ(time_err.error(), "time failed");
}

TEST(BrokerTwsTest, AccountSummaryParsesTagsCurrenciesAndFeedsRisk) {
    Config cfg = make_config(allocate_test_port());
    BrokerHarness h(cfg);

    h.gateway.on_req_account_summary = [](fake_tws::Session& s, const fake_tws::AccountSummaryCall& call) {
        s.post([call](DefaultEWrapper& w) {
            if (call.tags == "$LEDGER:ALL") {
                w.accountSummary(call.req_id, "DU123456", "CashBalance", "5000.25", "EUR");
                w.accountSummary(call.req_id, "DU123456", "TotalCashBalance", "1000.00", "GBP");
                w.accountSummary(call.req_id, "DU123456", "TotalCashValue", "20000.00", "BASE");
            } else {
                w.accountSummary(call.req_id, "DU123456", "NetLiquidation", "10000.0", "USD");
                w.accountSummary(call.req_id, "DU123456", "BuyingPower", "not-a-number", "USD");
                w.accountSummary(call.req_id, "DU123456", "AvailableFunds", "8500.5", "USD");
                w.accountSummary(call.req_id, "DU123456", "InitMarginReq", "1500.0", "USD");
                w.accountSummary(call.req_id, "DU123456", "MaintMarginReq", "1200.0", "USD");
                w.accountSummary(call.req_id, "DU123456", "ExcessLiquidity", "7300.0", "USD");
                w.accountSummary(call.req_id, "DU123456", "GrossPositionValue", "4000.0", "USD");
                w.accountSummary(call.req_id, "DU123456", "TotalCashValue", "15000.0", "USD");
            }
            w.accountSummaryEnd(call.req_id);
        });
    };

    h.start();
    ASSERT_TRUE(h.wait_connected());

    auto accounts = h.refresh_account(true);
    ASSERT_TRUE(accounts.has_value()) << accounts.error();
    ASSERT_TRUE(accounts->contains("DU123456"));
    const auto& acct = accounts->at("DU123456");
    EXPECT_EQ(acct.base_currency, "USD");
    EXPECT_DOUBLE_EQ(acct.net_liquidation.value(), 10000.0);
    EXPECT_FALSE(acct.buying_power.has_value());
    EXPECT_DOUBLE_EQ(acct.available_funds.value(), 8500.5);
    EXPECT_DOUBLE_EQ(acct.init_margin_req.value(), 1500.0);
    EXPECT_DOUBLE_EQ(acct.maint_margin_req.value(), 1200.0);
    EXPECT_DOUBLE_EQ(acct.excess_liquidity.value(), 7300.0);
    EXPECT_DOUBLE_EQ(acct.gross_position_value.value(), 4000.0);
    EXPECT_DOUBLE_EQ(acct.total_cash_value.value(), 20000.0);
    EXPECT_DOUBLE_EQ(acct.cash_by_currency.at("USD"), 15000.0);
    EXPECT_DOUBLE_EQ(acct.cash_by_currency.at("EUR"), 5000.25);
    EXPECT_DOUBLE_EQ(acct.cash_by_currency.at("GBP"), 1000.00);

    // NetLiquidation ($10,000) fed into RiskEngine (5% pct limit = $500 < $1,000 abs limit).
    EXPECT_DOUBLE_EQ(h.risk.status().last_net_liquidation.value(), 10000.0);
    EXPECT_TRUE(h.risk.evaluate_pnl(-500.0, std::nullopt));
}

TEST(BrokerTwsTest, AccountSummaryErrorAndNoAccountPnlError) {
    Config cfg = make_config(allocate_test_port());
    BrokerHarness h(cfg);
    h.gateway.set_managed_accounts("");
    h.gateway.on_req_account_summary = [](fake_tws::Session& s, const fake_tws::AccountSummaryCall& call) {
        s.post([call](DefaultEWrapper& w) {
            if (call.tags != "$LEDGER:ALL") {
                w.error(call.req_id, 0, 321, "summary unavailable", "");
            } else {
                w.accountSummaryEnd(call.req_id);
            }
        });
    };

    h.start();
    ASSERT_TRUE(h.wait_connected());

    auto acct = h.refresh_account(true);
    ASSERT_FALSE(acct.has_value());
    EXPECT_EQ(acct.error(), "summary unavailable");

    auto pnl = h.refresh_pnl("", true);
    ASSERT_FALSE(pnl.has_value());
    EXPECT_NE(pnl.error().find("no account discovered"), std::string::npos);
}

TEST(BrokerTwsTest, ContractDetailsResolvesAndValidates) {
    Config cfg = make_config(allocate_test_port());
    BrokerHarness h(cfg);

    h.gateway.on_req_contract_details = [](fake_tws::Session& s, const fake_tws::ContractDetailsCall& call) {
        s.post([call](DefaultEWrapper& w) {
            if (call.contract.symbol == "BAD") {
                w.error(call.req_id, 0, 200, "No security definition", "");
                return;
            }
            ContractDetails d;
            d.contract = call.contract;
            d.contract.conId = 265598;
            d.contract.symbol = "aapl";
            d.contract.secType = "stk";
            d.contract.exchange = "smart";
            d.contract.primaryExchange = "nasdaq";
            d.contract.currency = "usd";
            d.contract.strike = 1e200; // sanitized to 0.0
            d.marketName = "NMS";
            d.longName = "APPLE INC";
            d.minTick = 0.01;
            d.orderTypes = "LMT,MKT";
            d.validExchanges = "SMART,NASDAQ";
            d.industry = "Technology";
            d.category = "Computers";
            d.subcategory = "Computers";
            d.timeZoneId = "US/Eastern";
            d.tradingHours = "0930-1600";
            d.liquidHours = "0930-1600";
            d.underConId = 123;
            d.priceMagnifier = 1;
            w.contractDetails(call.req_id, d);
            w.contractDetailsEnd(call.req_id);
        });
    };

    h.start();
    ASSERT_TRUE(h.wait_connected());

    auto missing = h.contract_details(ContractSpec{});
    ASSERT_FALSE(missing.has_value());
    EXPECT_NE(missing.error().find("symbol or con_id"), std::string::npos);

    ContractSpec req;
    req.symbol = "AAPL";
    req.sec_type = "";
    req.exchange = "";
    req.currency = "";
    auto resolved = h.contract_details(req);
    ASSERT_TRUE(resolved.has_value()) << resolved.error();
    ASSERT_EQ(resolved->size(), 1U);
    EXPECT_EQ((*resolved)[0].contract.con_id, 265598);
    EXPECT_EQ((*resolved)[0].contract.symbol, "AAPL");
    EXPECT_EQ((*resolved)[0].contract.sec_type, "STK");
    EXPECT_EQ((*resolved)[0].contract.exchange, "SMART");
    EXPECT_EQ((*resolved)[0].contract.primary_exchange, "NASDAQ");
    EXPECT_DOUBLE_EQ((*resolved)[0].contract.strike, 0.0);
    EXPECT_EQ((*resolved)[0].long_name, "APPLE INC");
    EXPECT_DOUBLE_EQ((*resolved)[0].min_tick, 0.01);

    // Outbound TWS defaults filled in when blank.
    ASSERT_EQ(h.gateway.contract_details_calls().size(), 1U);
    EXPECT_EQ(h.gateway.contract_details_calls()[0].contract.secType, "STK");
    EXPECT_EQ(h.gateway.contract_details_calls()[0].contract.exchange, "SMART");
    EXPECT_EQ(h.gateway.contract_details_calls()[0].contract.currency, "USD");

    ContractSpec bad;
    bad.symbol = "BAD";
    auto err = h.contract_details(bad);
    ASSERT_FALSE(err.has_value());
    EXPECT_EQ(err.error(), "No security definition");
}

TEST(BrokerTwsTest, QuotesSnapshotsStreamingL1AndTickByTick) {
    Config cfg = make_config(allocate_test_port());
    BrokerHarness h(cfg);

    h.gateway.on_req_mkt_data = [](fake_tws::Session& s, const fake_tws::MktDataCall& call) {
        if (call.snapshot || call.regulatory_snapshot) {
            s.post([call](DefaultEWrapper& w) {
                if (call.contract.symbol == "FAIL") {
                    w.error(call.req_id, 0, 354, "market data denied", "");
                    return;
                }
                TickAttrib attr;
                w.tickPrice(call.req_id, 66, 189.10, attr); // DELAYED_BID
                w.tickPrice(call.req_id, 67, -1.0, attr);   // invalid negative price ignored
                w.tickPrice(call.req_id, 67, 189.50, attr); // DELAYED_ASK
                w.tickPrice(call.req_id, 68, 189.25, attr); // DELAYED_LAST
                w.tickPrice(call.req_id, 72, 191.00, attr); // DELAYED_HIGH
                w.tickPrice(call.req_id, 73, 188.00, attr); // DELAYED_LOW
                w.tickPrice(call.req_id, 75, 188.50, attr); // DELAYED_CLOSE
                w.tickPrice(call.req_id, 76, 188.75, attr); // DELAYED_OPEN
                w.tickSize(call.req_id, 69, DecimalFunctions::doubleToDecimal(200.0));
                w.tickSize(call.req_id, 70, DecimalFunctions::doubleToDecimal(-5.0)); // ignored
                w.tickSize(call.req_id, 70, DecimalFunctions::doubleToDecimal(300.0));
                w.tickSize(call.req_id, 71, DecimalFunctions::doubleToDecimal(50.0));
                w.tickSize(call.req_id, 74, DecimalFunctions::doubleToDecimal(12345.0));
                w.tickString(call.req_id, 88, "1700000123");
                w.tickString(call.req_id, 99, "ignored");
                w.tickSnapshotEnd(call.req_id);
            });
        }
    };

    h.start();
    ASSERT_TRUE(h.wait_connected());

    // Validation guards.
    EXPECT_FALSE(h.quote(QuoteRequest{}).has_value());
    EXPECT_FALSE(h.quote(QuoteRequest{.unsubscribe = true, .req_id = 0}).has_value());
    EXPECT_FALSE(h.quote(QuoteRequest{.unsubscribe = true, .req_id = 99999}).has_value());

    QuoteRequest bad_tbt;
    bad_tbt.contract.symbol = "AAPL";
    bad_tbt.tick_by_tick = "Invalid";
    EXPECT_FALSE(h.quote(bad_tbt).has_value());

    QuoteRequest bad_cnt;
    bad_cnt.contract.symbol = "AAPL";
    bad_cnt.tick_by_tick = "Last";
    bad_cnt.number_of_ticks = 1001;
    EXPECT_FALSE(h.quote(bad_cnt).has_value());

    // Snapshot L1 (generic_ticks must be stripped when snapshot=true).
    QuoteRequest snap_req;
    snap_req.contract.symbol = "AAPL";
    snap_req.generic_ticks = "233";
    auto snap = h.quote(snap_req);
    ASSERT_TRUE(snap.has_value()) << snap.error();
    EXPECT_DOUBLE_EQ(snap->at("bid"), 189.10);
    EXPECT_DOUBLE_EQ(snap->at("ask"), 189.50);
    EXPECT_DOUBLE_EQ(snap->at("last"), 189.25);
    EXPECT_DOUBLE_EQ(snap->at("bid_size"), 200.0);
    EXPECT_DOUBLE_EQ(snap->at("ask_size"), 300.0);
    EXPECT_DOUBLE_EQ(snap->at("volume"), 12345.0);
    EXPECT_EQ(snap->at("last_timestamp"), "1700000123");
    EXPECT_TRUE(h.gateway.mkt_data_calls().back().snapshot);
    EXPECT_EQ(h.gateway.mkt_data_calls().back().generic_ticks, "");

    // Regulatory snapshot sends snapshot=false, regulatory_snapshot=true.
    QuoteRequest reg_req;
    reg_req.contract.symbol = "AAPL";
    reg_req.regulatory_snapshot = true;
    ASSERT_TRUE(h.quote(reg_req).has_value());
    EXPECT_FALSE(h.gateway.mkt_data_calls().back().snapshot);
    EXPECT_TRUE(h.gateway.mkt_data_calls().back().regulatory_snapshot);

    // Snapshot error path.
    QuoteRequest fail_req;
    fail_req.contract.symbol = "FAIL";
    auto fail_res = h.quote(fail_req);
    ASSERT_FALSE(fail_res.has_value());
    EXPECT_EQ(fail_res.error(), "market data denied");

    // Streaming L1 quote + unsubscribe.
    h.drain_events();
    QuoteRequest stream_req;
    stream_req.contract.symbol = "MSFT";
    stream_req.stream = true;
    stream_req.generic_ticks = "233";
    auto stream = h.quote(stream_req);
    ASSERT_TRUE(stream.has_value()) << stream.error();
    const int l1_id = stream->at("req_id").get<int>();
    EXPECT_EQ(stream->at("mode"), "mkt_data");
    EXPECT_EQ(h.pacing.stats().active_mkt_data_lines, 1U);

    auto session = h.gateway.latest_session();
    session->post([l1_id](DefaultEWrapper& w) {
        w.tickPrice(l1_id, 1, 410.0, TickAttrib{});
        w.tickPrice(l1_id, 999, 411.0, TickAttrib{});
        w.tickSize(l1_id, 0, DecimalFunctions::doubleToDecimal(100.0));
        w.tickString(l1_id, 45, "1700000999");
    });
    ASSERT_TRUE(h.wait_until([&] {
        const auto s = h.state.snapshot();
        return s.quotes.contains(l1_id) && s.quotes.at(l1_id).last_timestamp == "1700000999";
    }));
    const auto l1_evts = h.drain_events();
    EXPECT_TRUE(has_event(l1_evts, "tick", [](const json& d) {
        return d.value("field", "") == "BID" && d.value("price", 0.0) == 410.0;
    }));
    EXPECT_TRUE(has_event(l1_evts, "tick", [](const json& d) {
        return d.value("field", "") == "TICK_999";
    }));

    auto unsub_l1 = h.quote(QuoteRequest{.unsubscribe = true, .req_id = l1_id});
    ASSERT_TRUE(unsub_l1.has_value());
    EXPECT_EQ(h.pacing.stats().active_mkt_data_lines, 0U);
    EXPECT_EQ(h.gateway.cancel_mkt_data_calls().back(), l1_id);

    // Tick-by-tick stream + callbacks + unsubscribe.
    QuoteRequest tbt_req;
    tbt_req.contract.symbol = "NVDA";
    tbt_req.contract.con_id = 4815747;
    tbt_req.tick_by_tick = "AllLast";
    tbt_req.number_of_ticks = 10;
    tbt_req.ignore_size = true;
    auto tbt = h.quote(tbt_req);
    ASSERT_TRUE(tbt.has_value()) << tbt.error();
    const int tbt_id = tbt->at("req_id").get<int>();
    EXPECT_EQ(tbt->at("mode"), "tick_by_tick");
    EXPECT_EQ(h.pacing.stats().active_tick_by_tick_lines, 1U);

    session->post([tbt_id](DefaultEWrapper& w) {
        w.tickByTickAllLast(tbt_id, 1, 1700001000LL, 120.5, DecimalFunctions::doubleToDecimal(25.0), TickAttribLast{}, "NASDAQ", "");
        w.tickByTickAllLast(tbt_id, 2, 1700001001LL, 120.6, DecimalFunctions::doubleToDecimal(10.0), TickAttribLast{}, "ARCA", "T");
        w.tickByTickBidAsk(tbt_id, 1700001002LL, 120.4, 120.7, DecimalFunctions::doubleToDecimal(100.0), DecimalFunctions::doubleToDecimal(200.0), TickAttribBidAsk{});
        w.tickByTickMidPoint(tbt_id, 1700001003LL, 120.55);
    });
    ASSERT_TRUE(h.wait_until([&] {
        const auto s = h.state.snapshot();
        return s.quotes.contains(tbt_id) && s.quotes.at(tbt_id).bid == 120.4;
    }));
    const auto tbt_evts = h.drain_events();
    EXPECT_TRUE(has_event(tbt_evts, "tick", [](const json& d) {
        return d.value("source", "") == "tick_by_tick_last" && d.value("price", 0.0) == 120.5;
    }));
    EXPECT_TRUE(has_event(tbt_evts, "tick", [](const json& d) {
        return d.value("source", "") == "tick_by_tick_all_last" && d.value("special_conditions", "") == "T";
    }));
    EXPECT_TRUE(has_event(tbt_evts, "tick", [](const json& d) {
        return d.value("source", "") == "tick_by_tick_bid_ask" && d.value("ask", 0.0) == 120.7;
    }));
    EXPECT_TRUE(has_event(tbt_evts, "tick", [](const json& d) {
        return d.value("source", "") == "tick_by_tick_midpoint" && d.value("mid_point", 0.0) == 120.55;
    }));

    auto unsub_tbt = h.quote(QuoteRequest{.unsubscribe = true, .req_id = tbt_id});
    ASSERT_TRUE(unsub_tbt.has_value());
    EXPECT_EQ(h.pacing.stats().active_tick_by_tick_lines, 0U);
    EXPECT_EQ(h.gateway.cancel_tick_by_tick_calls().back(), tbt_id);
}

TEST(BrokerTwsTest, HistoricalBarsStreamingPacingAndCode162Violation) {
    Config cfg = make_config(allocate_test_port());
    BrokerHarness h(cfg);

    h.gateway.on_req_historical_data = [](fake_tws::Session& s, const fake_tws::HistoricalDataCall& call) {
        s.post([call](DefaultEWrapper& w) {
            if (call.contract.symbol == "PACED") {
                w.error(call.req_id, 0, 162, "Historical Market Data Service error message: pacing violation", "");
                return;
            }
            Bar b;
            b.time = "20261226 10:00:00";
            b.open = 100.0;
            b.high = 105.0;
            b.low = 99.0;
            b.close = 1e150; // sanitized to 0.0
            b.volume = DecimalFunctions::doubleToDecimal(1500.0);
            b.wap = DecimalFunctions::doubleToDecimal(102.5);
            b.count = 42;
            w.historicalData(call.req_id, b);
            w.historicalDataEnd(call.req_id, "20261225 10:00:00", "20261226 10:00:00");
        });
    };

    h.start();
    ASSERT_TRUE(h.wait_connected());

    // Validation guards.
    EXPECT_FALSE(h.bars(BarsRequest{}).has_value());
    EXPECT_FALSE(h.bars(BarsRequest{.unsubscribe = true, .req_id = 0}).has_value());
    EXPECT_FALSE(h.bars(BarsRequest{.unsubscribe = true, .req_id = 77777}).has_value());

    BarsRequest bad_stream;
    bad_stream.contract.symbol = "AAPL";
    bad_stream.keep_up_to_date = true;
    bad_stream.end_date_time = "20261226 10:00:00";
    EXPECT_FALSE(h.bars(bad_stream).has_value());

    // Streaming bars request.
    BarsRequest req;
    req.contract.symbol = "AAPL";
    req.keep_up_to_date = true;
    auto resp = h.bars(req);
    ASSERT_TRUE(resp.has_value()) << resp.error();
    ASSERT_EQ(resp->bars.size(), 1U);
    EXPECT_TRUE(resp->streaming);
    EXPECT_DOUBLE_EQ(resp->bars[0].open, 100.0);
    EXPECT_DOUBLE_EQ(resp->bars[0].close, 0.0);
    EXPECT_DOUBLE_EQ(resp->bars[0].volume, 1500.0);
    EXPECT_DOUBLE_EQ(resp->bars[0].wap, 102.5);
    EXPECT_EQ(resp->start_date, "20261225 10:00:00");
    EXPECT_EQ(h.pacing.stats().active_bar_streams, 1U);

    // Identical request rejected by pacing.
    auto dup = h.bars(req);
    ASSERT_FALSE(dup.has_value());
    EXPECT_NE(dup.error().find("identical"), std::string::npos);

    // Live historicalDataUpdate event.
    h.drain_events();
    auto session = h.gateway.latest_session();
    session->post([req_id = resp->req_id](DefaultEWrapper& w) {
        Bar live;
        live.time = "20261226 10:05:00";
        live.open = 104.0;
        live.high = 106.0;
        live.low = 103.0;
        live.close = 105.5;
        live.volume = DecimalFunctions::doubleToDecimal(300.0);
        w.historicalDataUpdate(req_id, live);
    });
    ASSERT_TRUE(h.wait_until([&] {
        return has_event(h.drain_events(), "bar", [](const json& d) {
            return d.value("symbol", "") == "AAPL" && d.at("bar").value("close", 0.0) == 105.5;
        });
    }));

    // Unsubscribe cleans up bar stream.
    auto unsub = h.bars(BarsRequest{.unsubscribe = true, .req_id = resp->req_id});
    ASSERT_TRUE(unsub.has_value());
    EXPECT_EQ(h.pacing.stats().active_bar_streams, 0U);
    EXPECT_EQ(h.gateway.cancel_historical_data_calls().back(), resp->req_id);

    // Error 162 cancels request, does NOT register bar stream, and trips pacing cooldown.
    BarsRequest paced;
    paced.contract.symbol = "PACED";
    paced.keep_up_to_date = true;
    auto paced_res = h.bars(paced);
    ASSERT_FALSE(paced_res.has_value());
    EXPECT_NE(paced_res.error().find("pacing violation"), std::string::npos);
    EXPECT_EQ(h.pacing.stats().active_bar_streams, 0U);
    EXPECT_EQ(h.pacing.stats().violations, 1U);
    EXPECT_GT(h.pacing.stats().cooldown_remaining_ms, 0);

    BarsRequest next_req;
    next_req.contract.symbol = "MSFT";
    auto cooled = h.bars(next_req);
    ASSERT_FALSE(cooled.has_value());
    EXPECT_NE(cooled.error().find("cooldown"), std::string::npos);
}

TEST(BrokerTwsTest, OrderLifecycleBracketsMarketRefFallbackAndReadOnlyGate) {
    // Trading disabled rejects place_order / cancel_order / global_cancel.
    {
        Config ro_cfg = make_config(allocate_test_port(), /*enable_trading=*/false);
        BrokerHarness h(ro_cfg);
        h.start();
        ASSERT_TRUE(h.wait_connected());

        OrderRequest ord;
        ord.client_order_id = "ro-1";
        ord.contract.symbol = "AAPL";
        ord.action = "BUY";
        ord.quantity = 1;
        ord.order_type = "LMT";
        ord.limit_price = 100.0;
        EXPECT_FALSE(h.place_order(ord).has_value());
        EXPECT_FALSE(h.cancel_order(1).has_value());
        EXPECT_FALSE(h.global_cancel().has_value());
        EXPECT_TRUE(h.gateway.place_order_calls().empty());
        EXPECT_TRUE(h.gateway.cancel_order_calls().empty());
        EXPECT_EQ(h.gateway.global_cancel_count(), 0);
    }

    // Trading enabled: bracket order, MKT quote fallback, risk reject, cancel, global cancel.
    Config cfg = make_config(allocate_test_port(), /*enable_trading=*/true);
    cfg.risk.symbol_allowlist = {"AAPL", "MSFT"};
    BrokerHarness h(cfg);
    h.gateway.set_initial_next_order_id(200);

    h.gateway.on_req_mkt_data = [](fake_tws::Session& s, const fake_tws::MktDataCall& call) {
        s.post([call](DefaultEWrapper& w) {
            if (call.contract.symbol == "MSFT") {
                w.error(call.req_id, 0, 354, "no quote", "");
                return;
            }
            w.tickPrice(call.req_id, 2, 150.0, TickAttrib{}); // ASK
            w.tickSnapshotEnd(call.req_id);
        });
    };

    h.start();
    ASSERT_TRUE(h.wait_connected());
    h.drain_events();

    // Risk rejection publishes "risk" event and does not call placeOrder.
    OrderRequest blocked;
    blocked.client_order_id = "blk-1";
    blocked.contract.symbol = "TSLA";
    blocked.action = "BUY";
    blocked.quantity = 10;
    blocked.order_type = "LMT";
    blocked.limit_price = 100.0;
    ASSERT_FALSE(h.place_order(blocked).has_value());
    EXPECT_TRUE(h.gateway.place_order_calls().empty());
    EXPECT_TRUE(has_event(h.drain_events(), "risk", [](const json& d) {
        return d.value("type", "") == "order_rejected" && d.value("client_order_id", "") == "blk-1";
    }));

    // Bracket BUY with TP + STP LMT SL: transmit flags false, false, true.
    OrderRequest brk;
    brk.client_order_id = "brk-1";
    brk.contract.symbol = "AAPL";
    brk.action = "BUY";
    brk.quantity = 10;
    brk.order_type = "LMT";
    brk.limit_price = 150.0;
    brk.tif = "DAY";
    brk.child_tif = "GTC";
    brk.outside_rth = true;
    brk.take_profit_price = 165.0;
    brk.stop_loss_price = 140.0;
    brk.stop_loss_limit_price = 139.5;
    auto brk_res = h.place_order(brk);
    ASSERT_TRUE(brk_res.has_value()) << brk_res.error();
    EXPECT_EQ(brk_res->order_id, 200);
    EXPECT_EQ(brk_res->take_profit_order_id, 201);
    EXPECT_EQ(brk_res->stop_loss_order_id, 202);
    ASSERT_EQ(brk_res->orders.size(), 3U);

    const auto placed = h.gateway.place_order_calls();
    ASSERT_EQ(placed.size(), 3U);
    EXPECT_EQ(placed[0].order_id, 200);
    EXPECT_EQ(placed[0].order.parentId, 0);
    EXPECT_EQ(placed[0].order.orderRef, "brk-1");
    EXPECT_EQ(placed[0].order.action, "BUY");
    EXPECT_EQ(placed[0].order.account, "DU123456");
    EXPECT_FALSE(placed[0].order.transmit);
    EXPECT_TRUE(placed[0].order.outsideRth);

    EXPECT_EQ(placed[1].order_id, 201);
    EXPECT_EQ(placed[1].order.parentId, 200);
    EXPECT_EQ(placed[1].order.orderRef, "brk-1:tp");
    EXPECT_EQ(placed[1].order.action, "SELL");
    EXPECT_EQ(placed[1].order.orderType, "LMT");
    EXPECT_DOUBLE_EQ(placed[1].order.lmtPrice, 165.0);
    EXPECT_EQ(placed[1].order.tif, "GTC");
    EXPECT_FALSE(placed[1].order.transmit);

    EXPECT_EQ(placed[2].order_id, 202);
    EXPECT_EQ(placed[2].order.parentId, 200);
    EXPECT_EQ(placed[2].order.orderRef, "brk-1:sl");
    EXPECT_EQ(placed[2].order.action, "SELL");
    EXPECT_EQ(placed[2].order.orderType, "STP LMT");
    EXPECT_DOUBLE_EQ(placed[2].order.auxPrice, 140.0);
    EXPECT_DOUBLE_EQ(placed[2].order.lmtPrice, 139.5);
    EXPECT_TRUE(placed[2].order.transmit);

    // Bracket SELL with STP-only SL flips child action to BUY and transmits on SL.
    OrderRequest sell_brk;
    sell_brk.client_order_id = "brk-2";
    sell_brk.contract.symbol = "AAPL";
    sell_brk.action = "SELL";
    sell_brk.quantity = 5;
    sell_brk.order_type = "LMT";
    sell_brk.limit_price = 155.0;
    sell_brk.stop_loss_price = 160.0;
    auto sell_res = h.place_order(sell_brk);
    ASSERT_TRUE(sell_res.has_value()) << sell_res.error();
    ASSERT_EQ(h.gateway.place_order_calls().size(), 5U);
    EXPECT_EQ(h.gateway.place_order_calls()[4].order.action, "BUY");
    EXPECT_EQ(h.gateway.place_order_calls()[4].order.orderType, "STP");
    EXPECT_TRUE(h.gateway.place_order_calls()[4].order.transmit);

    // MKT order without cached quote triggers snapshot fallback and succeeds.
    const auto mkt_calls_before = h.gateway.mkt_data_calls().size();
    OrderRequest mkt;
    mkt.client_order_id = "mkt-1";
    mkt.contract.symbol = "AAPL";
    mkt.action = "BUY";
    mkt.quantity = 2;
    mkt.order_type = "MKT";
    auto mkt_res = h.place_order(mkt);
    ASSERT_TRUE(mkt_res.has_value()) << mkt_res.error();
    EXPECT_EQ(h.gateway.mkt_data_calls().size(), mkt_calls_before + 1);
    EXPECT_EQ(h.gateway.place_order_calls().back().order.transmit, true);

    // Second MKT order reuses cached quote without calling reqMktData.
    OrderRequest mkt2 = mkt;
    mkt2.client_order_id = "mkt-2";
    ASSERT_TRUE(h.place_order(mkt2).has_value());
    EXPECT_EQ(h.gateway.mkt_data_calls().size(), mkt_calls_before + 1);

    // MKT order whose quote snapshot fails -> fails closed without placing order.
    const auto placed_before_fail = h.gateway.place_order_calls().size();
    OrderRequest mkt_fail;
    mkt_fail.client_order_id = "mkt-fail";
    mkt_fail.contract.symbol = "MSFT";
    mkt_fail.action = "BUY";
    mkt_fail.quantity = 1;
    mkt_fail.order_type = "MKT";
    ASSERT_FALSE(h.place_order(mkt_fail).has_value());
    EXPECT_EQ(h.gateway.place_order_calls().size(), placed_before_fail);

    // Cancel validates order_id > 0 and calls cancelOrder.
    EXPECT_FALSE(h.cancel_order(0).has_value());
    auto cancelled = h.cancel_order(200);
    ASSERT_TRUE(cancelled.has_value());
    EXPECT_EQ(cancelled->status, "CancelRequested");
    ASSERT_EQ(h.gateway.cancel_order_calls().size(), 1U);
    EXPECT_EQ(h.gateway.cancel_order_calls()[0], 200);

    // Global cancel.
    h.drain_events();
    auto gc = h.global_cancel();
    ASSERT_TRUE(gc.has_value());
    EXPECT_EQ(h.gateway.global_cancel_count(), 1);
    EXPECT_TRUE(has_event(h.drain_events(), "risk", [](const json& d) {
        return d.value("type", "") == "global_cancel_requested";
    }));
}

TEST(BrokerTwsTest, OpenOrdersExecutionsAndOutOfOrderCommissions) {
    Config cfg = make_config(allocate_test_port(), /*enable_trading=*/true);
    BrokerHarness h(cfg);

    h.gateway.on_req_open_orders = [](fake_tws::Session& s, bool all) {
        s.post([all](DefaultEWrapper& w) {
            if (!all) {
                w.openOrderEnd();
                return;
            }
            Contract c = make_tws_contract(265598, "AAPL");
            Order o;
            o.orderId = 301;
            o.permId = 9001;
            o.clientId = 7;
            o.orderRef = "hydrated-cid";
            o.account = "DU123456";
            o.action = "buy";
            o.orderType = "lmt";
            o.totalQuantity = DecimalFunctions::doubleToDecimal(10.0);
            o.lmtPrice = 180.0; // auxPrice stays DBL_MAX -> sanitized to nullopt
            o.tif = "DAY";
            OrderState st;
            st.status = "Submitted";
            w.openOrder(301, c, o, st);

            // Duplicate callback with empty orderRef/status must preserve existing fields.
            o.orderRef.clear();
            st.status.clear();
            w.openOrder(301, c, o, st);
            w.openOrderEnd();
        });
    };

    h.gateway.on_req_executions = [](fake_tws::Session& s, const fake_tws::ExecutionsCall& call) {
        s.post([call](DefaultEWrapper& w) {
            if (call.filter.m_symbol.empty()) {
                w.execDetailsEnd(call.req_id);
                return;
            }
            // Commission report arrives BEFORE execDetails.
            CommissionAndFeesReport r1;
            r1.execId = "exec-before";
            r1.commissionAndFees = 1.25;
            r1.currency = "USD";
            r1.realizedPNL = 50.0;
            w.commissionAndFeesReport(r1);

            Execution e1;
            e1.execId = "exec-before";
            e1.orderId = 301;
            e1.permId = 9001;
            e1.clientId = 7;
            e1.orderRef = "exec-cid-1";
            e1.acctNumber = "DU123456";
            e1.side = "BOT";
            e1.shares = DecimalFunctions::doubleToDecimal(10.0);
            e1.price = 180.0;
            e1.cumQty = DecimalFunctions::doubleToDecimal(10.0);
            e1.avgPrice = 180.0;
            e1.exchange = "NASDAQ";
            e1.time = "20261226 10:00:00";
            w.execDetails(call.req_id, make_tws_contract(265598, "AAPL"), e1);

            // Second execution receives commission report AFTER execDetailsEnd.
            Execution e2 = e1;
            e2.execId = "exec-after";
            e2.orderRef = "exec-cid-2";
            w.execDetails(call.req_id, make_tws_contract(265598, "AAPL"), e2);
            w.execDetailsEnd(call.req_id);
        });
    };

    h.start();
    ASSERT_TRUE(h.wait_connected());

    auto open = h.open_orders(true);
    ASSERT_TRUE(open.has_value()) << open.error();
    ASSERT_EQ(open->size(), 1U);
    EXPECT_TRUE(h.gateway.open_orders_calls().back());
    EXPECT_EQ((*open)[0].client_order_id, "hydrated-cid");
    EXPECT_EQ((*open)[0].status, "Submitted");
    EXPECT_EQ((*open)[0].action, "BUY");
    EXPECT_EQ((*open)[0].order_type, "LMT");
    EXPECT_DOUBLE_EQ((*open)[0].limit_price.value(), 180.0);
    EXPECT_FALSE((*open)[0].stop_price.has_value());

    // orderStatus updates fills and preserves perm_id when incoming is 0.
    auto session = h.gateway.latest_session();
    session->post([](DefaultEWrapper& w) {
        w.orderStatus(
            301, "Filled",
            DecimalFunctions::doubleToDecimal(10.0),
            DecimalFunctions::doubleToDecimal(0.0),
            180.5, 0, 0, 180.5, 7, "located", 0.0);
    });
    ASSERT_TRUE(h.wait_until([&] {
        const auto s = h.state.snapshot();
        return s.open_orders.contains(301) && s.open_orders.at(301).status == "Filled";
    }));
    const auto updated_ord = h.state.snapshot().open_orders.at(301);
    EXPECT_EQ(updated_ord.perm_id, 9001);
    EXPECT_DOUBLE_EQ(updated_ord.filled, 10.0);
    EXPECT_DOUBLE_EQ(updated_ord.avg_fill_price, 180.5);
    EXPECT_EQ(updated_ord.why_held, "located");

    // Duplicate client_order_id hydrated from openOrder is rejected by RiskEngine.
    OrderRequest dup;
    dup.client_order_id = "hydrated-cid";
    dup.contract.symbol = "AAPL";
    dup.action = "BUY";
    dup.quantity = 1;
    dup.order_type = "LMT";
    dup.limit_price = 100.0;
    EXPECT_FALSE(h.place_order(dup).has_value());

    // Executions filter uppercased and pre-arriving commission merged.
    ExecutionsFilter filter;
    filter.symbol = "aapl";
    filter.sec_type = "stk";
    filter.exchange = "nasdaq";
    filter.side = "bot";
    auto execs = h.executions(filter);
    ASSERT_TRUE(execs.has_value()) << execs.error();
    const auto last_filter = h.gateway.executions_calls().back().filter;
    EXPECT_EQ(last_filter.m_symbol, "AAPL");
    EXPECT_EQ(last_filter.m_secType, "STK");
    EXPECT_EQ(last_filter.m_exchange, "NASDAQ");
    EXPECT_EQ(last_filter.m_side, "BOT");
    ASSERT_EQ(execs->size(), 2U);
    EXPECT_DOUBLE_EQ((*execs)[0].commission.value(), 1.25);
    EXPECT_EQ((*execs)[0].commission_currency.value(), "USD");
    EXPECT_DOUBLE_EQ((*execs)[0].realized_pnl.value(), 50.0);
    EXPECT_FALSE((*execs)[1].commission.has_value());

    // Late commission report updates WatchState and publishes "commission" event.
    h.drain_events();
    session->post([](DefaultEWrapper& w) {
        CommissionAndFeesReport r2;
        r2.execId = "exec-after";
        r2.commissionAndFees = 2.50;
        r2.currency = "USD";
        r2.realizedPNL = std::numeric_limits<double>::quiet_NaN();
        w.commissionAndFeesReport(r2);
    });
    ASSERT_TRUE(h.wait_until([&] {
        const auto s = h.state.snapshot();
        return s.executions.contains("exec-after") && s.executions.at("exec-after").commission.has_value();
    }));
    EXPECT_DOUBLE_EQ(h.state.snapshot().executions.at("exec-after").commission.value(), 2.50);
    EXPECT_FALSE(h.state.snapshot().executions.at("exec-after").realized_pnl.has_value());
    EXPECT_TRUE(has_event(h.drain_events(), "commission", [](const json& d) {
        return d.value("exec_id", "") == "exec-after" && d.at("realized_pnl").is_null();
    }));
}

TEST(BrokerTwsTest, ErrorRoutingAndFatalStreamTeardown) {
    Config cfg = make_config(allocate_test_port(), /*enable_trading=*/true);
    BrokerHarness h(cfg);
    h.gateway.set_initial_next_order_id(500);
    h.gateway.on_req_historical_data = [](fake_tws::Session& s, const fake_tws::HistoricalDataCall& call) {
        s.post([req_id = call.req_id](DefaultEWrapper& w) {
            w.historicalDataEnd(req_id, "s", "e");
        });
    };

    h.start();
    ASSERT_TRUE(h.wait_ready());

    // Place two orders so we can test warning 399, cancel 202, and reject 201.
    OrderRequest o1{.client_order_id = "err-1", .contract = {.symbol = "AAPL"}, .action = "BUY", .quantity = 1, .order_type = "LMT", .limit_price = 100.0};
    OrderRequest o2{.client_order_id = "err-2", .contract = {.symbol = "AAPL"}, .action = "BUY", .quantity = 1, .order_type = "LMT", .limit_price = 100.0};
    auto r1 = h.place_order(o1);
    auto r2 = h.place_order(o2);
    ASSERT_TRUE(r1.has_value() && r2.has_value());

    // Start streaming L1, TBT, and bar subscriptions.
    auto l1 = h.quote(QuoteRequest{.contract = {.symbol = "AAPL"}, .stream = true});
    auto tbt = h.quote(QuoteRequest{.contract = {.symbol = "MSFT"}, .tick_by_tick = "Last"});
    auto bar = h.bars(BarsRequest{.contract = {.symbol = "SPY"}, .keep_up_to_date = true});
    ASSERT_TRUE(l1.has_value() && tbt.has_value() && bar.has_value());
    const int l1_id = l1->at("req_id").get<int>();
    const int tbt_id = tbt->at("req_id").get<int>();
    const int bar_id = bar->req_id;
    h.drain_events();

    auto session = h.gateway.latest_session();
    session->post([id1 = static_cast<int>(r1->order_id), id2 = static_cast<int>(r2->order_id), l1_id, tbt_id, bar_id](DefaultEWrapper& w) {
        w.error(-1, 0, 2104, "Market data farm connection is OK", "");
        w.error(-1, 0, 1100, "Connectivity lost", "");
        w.error(-1, 0, 1102, "Connectivity restored", "");
        w.error(id1, 0, 399, "Order message warning", "");
        w.error(id1, 0, 202, "Order cancelled", "");
        w.error(id2, 0, 201, "Order rejected", R"({"reason":"margin"})");
        w.error(l1_id, 0, 10089, "Requested market data requires additional subscription", "");
        w.error(tbt_id, 0, 354, "Not subscribed to tick-by-tick", "");
        w.error(bar_id, 0, 420, "Invalid real-time query", "");
    });

    ASSERT_TRUE(h.wait_until([&] {
        const auto p = h.pacing.stats();
        const auto s = h.state.snapshot();
        return p.active_mkt_data_lines == 0 && p.active_tick_by_tick_lines == 0 &&
               p.active_bar_streams == 0 && s.open_orders.at(r2->order_id).status == "Inactive";
    }));

    const auto s = h.state.snapshot();
    EXPECT_EQ(s.open_orders.at(r1->order_id).status, "Cancelled");
    EXPECT_EQ(s.open_orders.at(r2->order_id).status, "Inactive");
    EXPECT_NE(s.open_orders.at(r2->order_id).warning_text.find("margin"), std::string::npos);

    const auto evts = h.drain_events();
    EXPECT_TRUE(has_event(evts, "connection", [](const json& d) { return d.value("code", 0) == 1100 && !d.value("connected", true); }));
    EXPECT_TRUE(has_event(evts, "connection", [](const json& d) { return d.value("code", 0) == 1102 && d.value("connected", false); }));
    EXPECT_TRUE(has_event(evts, "tick", [l1_id](const json& d) { return d.value("req_id", 0) == l1_id && d.value("code", 0) == 10089; }));
    EXPECT_TRUE(has_event(evts, "tick", [tbt_id](const json& d) { return d.value("req_id", 0) == tbt_id && d.value("code", 0) == 354; }));
    EXPECT_TRUE(has_event(evts, "bar", [bar_id](const json& d) { return d.value("req_id", 0) == bar_id && d.value("code", 0) == 420; }));
}

TEST(BrokerTwsTest, KillSwitchCancelsGloballyOnlyWhenTradingEnabled) {
    // Trading enabled: kill-switch triggers reqGlobalCancel.
    {
        Config cfg = make_config(allocate_test_port(), /*enable_trading=*/true);
        cfg.risk.max_daily_drawdown = 500.0;
        cfg.risk.max_daily_drawdown_pct = 0.0;
        BrokerHarness h(cfg);
        h.start();
        ASSERT_TRUE(h.wait_ready());
        h.drain_events();

        const int pnl_req = h.gateway.pnl_calls().front().req_id;
        h.gateway.latest_session()->post([pnl_req](DefaultEWrapper& w) {
            w.pnl(pnl_req, -500.0, -500.0, 0.0);
        });
        ASSERT_TRUE(h.wait_until([&] { return h.gateway.global_cancel_count() == 1; }));
        EXPECT_TRUE(h.risk.is_kill_switch_tripped());
        EXPECT_TRUE(has_event(h.drain_events(), "risk", [](const json& d) {
            return d.value("type", "") == "kill_switch_tripped";
        }));
    }

    // Trading disabled: kill-switch latches but skips reqGlobalCancel.
    {
        Config cfg = make_config(allocate_test_port(), /*enable_trading=*/false);
        cfg.risk.max_daily_drawdown = 500.0;
        cfg.risk.max_daily_drawdown_pct = 0.0;
        BrokerHarness h(cfg);
        h.start();
        ASSERT_TRUE(h.wait_ready());
        h.drain_events();

        const int pnl_req = h.gateway.pnl_calls().front().req_id;
        h.gateway.latest_session()->post([pnl_req](DefaultEWrapper& w) {
            w.pnl(pnl_req, -600.0, -600.0, 0.0);
        });
        ASSERT_TRUE(h.wait_until([&] { return h.risk.is_kill_switch_tripped(); }));
        std::this_thread::sleep_for(50ms);
        EXPECT_EQ(h.gateway.global_cancel_count(), 0);
        EXPECT_TRUE(has_event(h.drain_events(), "risk", [](const json& d) {
            return d.value("type", "") == "kill_switch_tripped";
        }));
    }
}

TEST(BrokerTwsTest, PacingExhaustionMidBracketReleasesReservationAndLineCaps) {
    Config cfg = make_config(allocate_test_port(), /*enable_trading=*/true);
    PacingLimits limits;
    limits.max_messages_per_1s = 2; // tight budget for bracket test after waiting for window reset
    limits.max_mkt_data_lines = 1;
    limits.max_tick_by_tick_lines = 1;
    BrokerHarness h(cfg, limits);
    h.start();
    ASSERT_TRUE(h.wait_connected());

    // Wait for the 1s window to clear after initial sync.
    std::this_thread::sleep_for(1100ms);

    // 3-leg bracket requires 3 messages; budget is 2 -> rejected and client_order_id released.
    OrderRequest brk;
    brk.client_order_id = "pace-brk";
    brk.contract.symbol = "AAPL";
    brk.action = "BUY";
    brk.quantity = 1;
    brk.order_type = "LMT";
    brk.limit_price = 100.0;
    brk.take_profit_price = 110.0;
    brk.stop_loss_price = 90.0;
    auto brk_err = h.place_order(brk);
    ASSERT_FALSE(brk_err.has_value());
    EXPECT_NE(brk_err.error().find("rate limit"), std::string::npos);
    EXPECT_TRUE(h.gateway.place_order_calls().empty());

    // Wait for window to clear; retrying single-leg order with the SAME client_order_id succeeds.
    std::this_thread::sleep_for(1100ms);
    OrderRequest single = brk;
    single.take_profit_price.reset();
    single.stop_loss_price.reset();
    auto single_ok = h.place_order(single);
    ASSERT_TRUE(single_ok.has_value()) << single_ok.error();
    EXPECT_EQ(h.gateway.place_order_calls().size(), 1U);

    // Wait for window to clear so streaming line caps are tested independently of msg/s pacing.
    std::this_thread::sleep_for(1100ms);
    ASSERT_TRUE(h.quote(QuoteRequest{.contract = {.symbol = "AAPL"}, .stream = true}).has_value());
    const auto l1_cap = h.quote(QuoteRequest{.contract = {.symbol = "MSFT"}, .stream = true});
    ASSERT_FALSE(l1_cap.has_value());
    EXPECT_NE(l1_cap.error().find("market data"), std::string::npos);

    ASSERT_TRUE(h.quote(QuoteRequest{.contract = {.symbol = "AAPL"}, .tick_by_tick = "Last"}).has_value());
    const auto tbt_cap = h.quote(QuoteRequest{.contract = {.symbol = "MSFT"}, .tick_by_tick = "Last"});
    ASSERT_FALSE(tbt_cap.has_value());
    EXPECT_NE(tbt_cap.error().find("tick-by-tick"), std::string::npos);
}

TEST(BrokerTwsTest, HandshakeApiErrorAndCachedAccountSummaryFallback) {
    // Error before nextValidId surfaces as last_error when session disconnects.
    {
        Config cfg = make_config(allocate_test_port());
        BrokerHarness h(cfg);
        h.gateway.on_connect = [](fake_tws::Session& s, const fake_tws::ConnectCall&) {
            s.post([](DefaultEWrapper& w) {
                w.error(-1, 0, 502, "Couldn't connect to TWS", "");
            });
            s.force_disconnect();
            return true;
        };
        h.start();
        ASSERT_TRUE(h.wait_until([&] {
            const auto err = h.state.snapshot().last_error;
            return err.has_value() && err->find("Couldn't connect to TWS") != std::string::npos;
        }));
    }

    // Account summary error after initial values arrived returns cached accounts.
    {
        Config cfg = make_config(allocate_test_port());
        BrokerHarness h(cfg);
        h.gateway.on_req_account_summary = [](fake_tws::Session& s, const fake_tws::AccountSummaryCall& call) {
            s.post([call](DefaultEWrapper& w) {
                if (call.tags != "$LEDGER:ALL") {
                    w.accountSummary(call.req_id, "DU123456", "NetLiquidation", "25000.0", "USD");
                    w.error(call.req_id, 0, 321, "partial summary error", "");
                } else {
                    w.accountSummaryEnd(call.req_id);
                }
            });
        };
        h.start();
        ASSERT_TRUE(h.wait_ready());
        auto accts = h.refresh_account(true);
        ASSERT_TRUE(accts.has_value()) << accts.error();
        ASSERT_TRUE(accts->contains("DU123456"));
        EXPECT_DOUBLE_EQ(accts->at("DU123456").net_liquidation.value(), 25000.0);
    }
}

TEST(BrokerTwsTest, RequestTimeoutsHandshakeTimeoutAndHeartbeatFailure) {
    // Run every real 12s/15s timeout concurrently so the suite stays fast.
    std::vector<std::jthread> workers;
    std::atomic<int> passed{0};

    auto run_case = [&](auto fn) {
        workers.emplace_back([&, f = std::move(fn)] {
            f();
            passed.fetch_add(1);
        });
    };

    run_case([] {
        BrokerHarness h(make_config(allocate_test_port()));
        h.gateway.on_connect = [](fake_tws::Session&, const fake_tws::ConnectCall&) {
            return true; // never sends nextValidId
        };
        h.start();
        ASSERT_TRUE(h.wait_until([&] { return h.state.snapshot().last_error.has_value(); }, 18s));
        EXPECT_EQ(*h.state.snapshot().last_error, "timed out waiting for IB Gateway handshake");
    });

    run_case([] {
        BrokerHarness h(make_config(allocate_test_port()));
        h.start();
        ASSERT_TRUE(h.wait_ready());
        h.gateway.on_req_positions = [](fake_tws::Session&) {};
        auto res = h.refresh_positions();
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error(), "timed out fetching positions");
        EXPECT_EQ(h.gateway.cancel_positions_count(), 1);
    });

    run_case([] {
        BrokerHarness h(make_config(allocate_test_port()));
        h.start();
        ASSERT_TRUE(h.wait_ready());
        h.gateway.on_req_current_time = [](fake_tws::Session&) {};
        auto res = h.server_time();
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error(), "timed out fetching server time");
    });

    run_case([] {
        BrokerHarness h(make_config(allocate_test_port()));
        h.gateway.on_req_account_summary = [](fake_tws::Session&, const fake_tws::AccountSummaryCall&) {};
        h.start();
        ASSERT_TRUE(h.wait_until([&] { return h.gateway.account_summary_calls().size() >= 2; }));
        // Queued behind initial ensure_account_summary(false) (15s) and times out on force_wait (15s).
        auto res = h.send_cmd<std::map<std::string, AccountSummary>>(
            [](auto reply) { return RefreshAccountCmd{true, std::move(reply)}; },
            35s);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error(), "timed out waiting for account summary");
    });

    run_case([] {
        BrokerHarness h(make_config(allocate_test_port()));
        h.start();
        ASSERT_TRUE(h.wait_ready());
        h.gateway.on_req_contract_details = [](fake_tws::Session&, const fake_tws::ContractDetailsCall&) {};
        auto res = h.contract_details(ContractSpec{.symbol = "AAPL"});
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error(), "timed out resolving contract details");
    });

    run_case([] {
        BrokerHarness h(make_config(allocate_test_port()));
        h.start();
        ASSERT_TRUE(h.wait_ready());
        h.gateway.on_req_mkt_data = [](fake_tws::Session&, const fake_tws::MktDataCall&) {};
        auto res = h.quote(QuoteRequest{.contract = {.symbol = "AAPL"}});
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error(), "timed out waiting for quote snapshot");
        ASSERT_EQ(h.gateway.cancel_mkt_data_calls().size(), 1U);
    });

    run_case([] {
        BrokerHarness h(make_config(allocate_test_port()));
        h.start();
        ASSERT_TRUE(h.wait_ready());
        h.gateway.on_req_historical_data = [](fake_tws::Session&, const fake_tws::HistoricalDataCall&) {};
        auto res = h.bars(BarsRequest{.contract = {.symbol = "AAPL"}, .keep_up_to_date = true});
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error(), "timed out waiting for historical bars");
        EXPECT_EQ(h.pacing.stats().active_bar_streams, 0U);
        ASSERT_EQ(h.gateway.cancel_historical_data_calls().size(), 1U);
    });

    run_case([] {
        BrokerHarness h(make_config(allocate_test_port()));
        h.start();
        ASSERT_TRUE(h.wait_ready());
        h.gateway.on_req_open_orders = [](fake_tws::Session&, bool) {};
        auto res = h.open_orders(false);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error(), "timed out fetching open orders");
    });

    run_case([] {
        BrokerHarness h(make_config(allocate_test_port()));
        h.start();
        ASSERT_TRUE(h.wait_ready());
        h.gateway.on_req_executions = [](fake_tws::Session&, const fake_tws::ExecutionsCall&) {};
        auto res = h.executions();
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error(), "timed out fetching executions");
    });

    run_case([] {
        BrokerHarness h(make_config(allocate_test_port()));
        h.start();
        ASSERT_TRUE(h.wait_ready());
        h.gateway.on_req_current_time = [](fake_tws::Session& s) {
            s.post([](DefaultEWrapper& w) {
                w.error(0, 0, 504, "hb disconnected", "");
            });
        };
        ASSERT_TRUE(h.wait_until([&] {
            const auto err = h.state.snapshot().last_error;
            return err.has_value() && err->find("heartbeat failed: hb disconnected") != std::string::npos;
        }, 19s));
    });

    workers.clear(); // joins all jthreads
    EXPECT_EQ(passed.load(), 10);
}
