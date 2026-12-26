#include "config.hpp"

#include <gtest/gtest.h>

#include <cstdlib>
#include <optional>
#include <string>

namespace {

class ScopedEnv {
public:
    ScopedEnv(const char* name, std::optional<const char*> value) : name_(name) {
        if (const char* existing = std::getenv(name_)) {
            previous_ = std::string(existing);
        }
        if (value) {
            setenv(name_, *value, 1);
        } else {
            unsetenv(name_);
        }
    }

    ~ScopedEnv() {
        if (previous_) {
            setenv(name_, previous_->c_str(), 1);
        } else {
            unsetenv(name_);
        }
    }

    ScopedEnv(const ScopedEnv&) = delete;
    ScopedEnv& operator=(const ScopedEnv&) = delete;

private:
    const char* name_;
    std::optional<std::string> previous_;
};

} // namespace

TEST(ConfigTest, UsesDefaultsWhenUnset) {
    ScopedEnv addr("IBKR_ADDR", std::nullopt);
    ScopedEnv client_id("IBKR_CLIENT_ID", std::nullopt);
    ScopedEnv socket("IBKRD_SOCKET", std::nullopt);

    const auto cfg = Config::from_env();
    ASSERT_TRUE(cfg.has_value()) << cfg.error();
    EXPECT_EQ(cfg->ibkr_host, "127.0.0.1");
    EXPECT_EQ(cfg->ibkr_port, 4002);
    EXPECT_EQ(cfg->client_id, 1);
    EXPECT_EQ(cfg->socket_path, "/tmp/ibkrd.sock");
}

TEST(ConfigTest, EmptyValuesFallBackToDefaults) {
    ScopedEnv addr("IBKR_ADDR", "");
    ScopedEnv client_id("IBKR_CLIENT_ID", "");
    ScopedEnv socket("IBKRD_SOCKET", "");

    const auto cfg = Config::from_env();
    ASSERT_TRUE(cfg.has_value()) << cfg.error();
    EXPECT_EQ(cfg->ibkr_host, "127.0.0.1");
    EXPECT_EQ(cfg->ibkr_port, 4002);
    EXPECT_EQ(cfg->client_id, 1);
    EXPECT_EQ(cfg->socket_path, "/tmp/ibkrd.sock");
}

TEST(ConfigTest, ParsesCustomValuesAndZeroClientId) {
    ScopedEnv addr("IBKR_ADDR", "ib-gateway:4004");
    ScopedEnv client_id("IBKR_CLIENT_ID", "0");
    ScopedEnv socket("IBKRD_SOCKET", "/run/ibkrd/ibkrd.sock");

    const auto cfg = Config::from_env();
    ASSERT_TRUE(cfg.has_value()) << cfg.error();
    EXPECT_EQ(cfg->ibkr_host, "ib-gateway");
    EXPECT_EQ(cfg->ibkr_port, 4004);
    EXPECT_EQ(cfg->client_id, 0);
    EXPECT_EQ(cfg->socket_path, "/run/ibkrd/ibkrd.sock");
}

TEST(ConfigTest, ParsesBracketedIpv6Address) {
    ScopedEnv addr("IBKR_ADDR", "[::1]:4001");
    ScopedEnv client_id("IBKR_CLIENT_ID", "7");

    const auto cfg = Config::from_env();
    ASSERT_TRUE(cfg.has_value()) << cfg.error();
    EXPECT_EQ(cfg->ibkr_host, "::1");
    EXPECT_EQ(cfg->ibkr_port, 4001);
    EXPECT_EQ(cfg->client_id, 7);
}

TEST(ConfigTest, RejectsMalformedAddresses) {
    for (const char* bad_addr : {
             "127.0.0.1",
             ":4002",
             "[]:4002",
             "[::1]",
             "[::1]4002",
             "[::1:4002",
         }) {
        SCOPED_TRACE(bad_addr);
        ScopedEnv addr("IBKR_ADDR", bad_addr);
        const auto cfg = Config::from_env();
        EXPECT_FALSE(cfg.has_value());
    }
}

TEST(ConfigTest, RejectsInvalidPorts) {
    for (const char* bad_addr : {
             "127.0.0.1:0",
             "127.0.0.1:65536",
             "127.0.0.1:-1",
             "127.0.0.1:abc",
             "127.0.0.1:4002x",
             "127.0.0.1:",
         }) {
        SCOPED_TRACE(bad_addr);
        ScopedEnv addr("IBKR_ADDR", bad_addr);
        const auto cfg = Config::from_env();
        EXPECT_FALSE(cfg.has_value());
    }
}

TEST(ConfigTest, RejectsInvalidClientId) {
    ScopedEnv addr("IBKR_ADDR", "127.0.0.1:4002");
    for (const char* bad_id : {"-1", "abc", "12x"}) {
        SCOPED_TRACE(bad_id);
        ScopedEnv client_id("IBKR_CLIENT_ID", bad_id);
        const auto cfg = Config::from_env();
        EXPECT_FALSE(cfg.has_value());
    }
}

TEST(ConfigTest, ParsesTradingGateAndRiskGuardrails) {
    ScopedEnv addr("IBKR_ADDR", "127.0.0.1:4002");
    ScopedEnv allow("ALLOW_TRADING", "true");
    ScopedEnv ro("READ_ONLY_API", "no");
    ScopedEnv acct("IBKR_ACCOUNT", "DU12345");
    ScopedEnv notional("RISK_MAX_ORDER_NOTIONAL", "50000");
    ScopedEnv pos("RISK_MAX_POSITION_SIZE", "250");
    ScopedEnv dd("RISK_MAX_DAILY_DRAWDOWN", "1500");
    ScopedEnv ddpct("RISK_MAX_DAILY_DRAWDOWN_PCT", "0.03");
    ScopedEnv allowlist("RISK_SYMBOL_ALLOWLIST", "aapl, msft, spy");

    const auto cfg = Config::from_env();
    ASSERT_TRUE(cfg.has_value()) << cfg.error();
    EXPECT_TRUE(cfg->allow_trading);
    EXPECT_FALSE(cfg->read_only_api);
    EXPECT_TRUE(cfg->trading_enabled());
    EXPECT_EQ(cfg->default_account, "DU12345");
    EXPECT_DOUBLE_EQ(cfg->risk.max_order_notional, 50000.0);
    EXPECT_DOUBLE_EQ(cfg->risk.max_position_size, 250.0);
    EXPECT_DOUBLE_EQ(cfg->risk.max_daily_drawdown, 1500.0);
    EXPECT_DOUBLE_EQ(cfg->risk.max_daily_drawdown_pct, 0.03);
    EXPECT_EQ(cfg->risk.symbol_allowlist.size(), 3U);
    EXPECT_TRUE(cfg->risk.symbol_allowlist.contains("AAPL"));
    EXPECT_TRUE(cfg->risk.symbol_allowlist.contains("MSFT"));
    EXPECT_TRUE(cfg->risk.symbol_allowlist.contains("SPY"));
}

TEST(ConfigTest, RejectsInvalidRiskAndTradingEnvValues) {
    ScopedEnv addr("IBKR_ADDR", "127.0.0.1:4002");
    {
        ScopedEnv allow("ALLOW_TRADING", "maybe");
        EXPECT_FALSE(Config::from_env().has_value());
    }
    {
        ScopedEnv ro("READ_ONLY_API", "nope");
        EXPECT_FALSE(Config::from_env().has_value());
    }
    {
        ScopedEnv notional("RISK_MAX_ORDER_NOTIONAL", "0");
        EXPECT_FALSE(Config::from_env().has_value());
    }
    {
        ScopedEnv pos("RISK_MAX_POSITION_SIZE", "-10");
        EXPECT_FALSE(Config::from_env().has_value());
    }
    {
        ScopedEnv dd("RISK_MAX_DAILY_DRAWDOWN", "-1");
        EXPECT_FALSE(Config::from_env().has_value());
    }
    {
        ScopedEnv ddpct("RISK_MAX_DAILY_DRAWDOWN_PCT", "1.5");
        EXPECT_FALSE(Config::from_env().has_value());
    }
    {
        ScopedEnv allowlist("RISK_SYMBOL_ALLOWLIST", " , , ");
        EXPECT_FALSE(Config::from_env().has_value());
    }
}
