#pragma once

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>

struct RiskConfig {
    double max_order_notional = 25000.0;
    double max_position_size = 1000.0;
    double max_daily_drawdown = 2000.0;     // absolute loss threshold; 0 disables
    double max_daily_drawdown_pct = 0.05;   // fraction of NetLiquidation (e.g. 0.05 = 5%); 0 disables
    std::unordered_set<std::string> symbol_allowlist; // empty = unrestricted
};

struct Config {
    std::string ibkr_host;
    int ibkr_port = 0;
    int client_id = 1;
    std::filesystem::path socket_path;
    std::string default_account;
    bool allow_trading = false;
    bool read_only_api = true;
    RiskConfig risk;

    [[nodiscard]] bool trading_enabled() const noexcept {
        return allow_trading && !read_only_api;
    }

    static std::expected<Config, std::string> from_env() {
        const auto getenv_opt = [](const char* key) -> std::optional<std::string> {
            const char* value = std::getenv(key);
            if (value == nullptr || *value == '\0') return std::nullopt;
            return std::string(value);
        };

        const auto getenv_or = [&](const char* key, std::string_view fallback) -> std::string {
            return getenv_opt(key).value_or(std::string(fallback));
        };

        const auto trim = [](std::string_view value) -> std::string_view {
            const auto first = value.find_first_not_of(" \t\r\n");
            if (first == std::string_view::npos) return {};
            const auto last = value.find_last_not_of(" \t\r\n");
            return value.substr(first, last - first + 1);
        };

        const auto to_lower = [](std::string_view value) -> std::string {
            std::string out(value);
            std::transform(out.begin(), out.end(), out.begin(), [](unsigned char ch) {
                return static_cast<char>(std::tolower(ch));
            });
            return out;
        };

        const auto to_upper = [](std::string_view value) -> std::string {
            std::string out(value);
            std::transform(out.begin(), out.end(), out.begin(), [](unsigned char ch) {
                return static_cast<char>(std::toupper(ch));
            });
            return out;
        };

        const auto parse_int = [](std::string_view value, std::string_view name)
            -> std::expected<int, std::string> {
            int parsed = 0;
            const auto [ptr, ec] = std::from_chars(value.data(), value.data() + value.size(), parsed);
            if (ec != std::errc{} || ptr != value.data() + value.size()) {
                return std::unexpected("invalid " + std::string(name) + ": " + std::string(value));
            }
            return parsed;
        };

        const auto parse_double = [&](std::string_view value, std::string_view name)
            -> std::expected<double, std::string> {
            const std::string trimmed(trim(value));
            if (trimmed.empty()) {
                return std::unexpected("invalid " + std::string(name) + ": empty value");
            }
            char* end = nullptr;
            const double parsed = std::strtod(trimmed.c_str(), &end);
            if (end != trimmed.c_str() + trimmed.size() || !std::isfinite(parsed)) {
                return std::unexpected("invalid " + std::string(name) + ": " + trimmed);
            }
            return parsed;
        };

        const auto parse_bool = [&](std::string_view value, std::string_view name)
            -> std::expected<bool, std::string> {
            const std::string normalized = to_lower(trim(value));
            if (normalized == "1" || normalized == "true" || normalized == "yes" || normalized == "on") {
                return true;
            }
            if (normalized == "0" || normalized == "false" || normalized == "no" || normalized == "off") {
                return false;
            }
            return std::unexpected("invalid " + std::string(name) + " (expected boolean): " + std::string(value));
        };

        std::string address = getenv_or("IBKR_ADDR", "127.0.0.1:4002");
        std::string host;
        std::string_view port_text;

        if (!address.empty() && address.front() == '[') {
            const auto bracket = address.find(']');
            if (bracket == std::string::npos || bracket + 1 >= address.size() || address[bracket + 1] != ':') {
                return std::unexpected("invalid IBKR_ADDR (expected host:port): " + address);
            }
            host = address.substr(1, bracket - 1);
            port_text = std::string_view(address).substr(bracket + 2);
        } else {
            const auto colon = address.rfind(':');
            if (colon == std::string::npos) {
                return std::unexpected("invalid IBKR_ADDR (expected host:port): " + address);
            }
            host = address.substr(0, colon);
            port_text = std::string_view(address).substr(colon + 1);
        }

        if (host.empty()) {
            return std::unexpected("invalid IBKR_ADDR (host is empty): " + address);
        }

        auto port = parse_int(port_text, "IBKR_ADDR port");
        if (!port) return std::unexpected(port.error());
        if (*port < 1 || *port > 65535) {
            return std::unexpected("invalid IBKR_ADDR port (expected 1-65535): " + std::to_string(*port));
        }

        auto client_id = parse_int(getenv_or("IBKR_CLIENT_ID", "1"), "IBKR_CLIENT_ID");
        if (!client_id) return std::unexpected(client_id.error());
        if (*client_id < 0) {
            return std::unexpected("invalid IBKR_CLIENT_ID (must be non-negative)");
        }

        auto allow_trading = parse_bool(getenv_or("ALLOW_TRADING", "false"), "ALLOW_TRADING");
        if (!allow_trading) return std::unexpected(allow_trading.error());

        auto read_only_api = parse_bool(getenv_or("READ_ONLY_API", "yes"), "READ_ONLY_API");
        if (!read_only_api) return std::unexpected(read_only_api.error());

        RiskConfig risk;
        if (const auto raw = getenv_opt("RISK_MAX_ORDER_NOTIONAL")) {
            auto parsed = parse_double(*raw, "RISK_MAX_ORDER_NOTIONAL");
            if (!parsed) return std::unexpected(parsed.error());
            if (*parsed <= 0.0) {
                return std::unexpected("invalid RISK_MAX_ORDER_NOTIONAL (must be > 0)");
            }
            risk.max_order_notional = *parsed;
        }

        if (const auto raw = getenv_opt("RISK_MAX_POSITION_SIZE")) {
            auto parsed = parse_double(*raw, "RISK_MAX_POSITION_SIZE");
            if (!parsed) return std::unexpected(parsed.error());
            if (*parsed <= 0.0) {
                return std::unexpected("invalid RISK_MAX_POSITION_SIZE (must be > 0)");
            }
            risk.max_position_size = *parsed;
        }

        if (const auto raw = getenv_opt("RISK_MAX_DAILY_DRAWDOWN")) {
            auto parsed = parse_double(*raw, "RISK_MAX_DAILY_DRAWDOWN");
            if (!parsed) return std::unexpected(parsed.error());
            if (*parsed < 0.0) {
                return std::unexpected("invalid RISK_MAX_DAILY_DRAWDOWN (must be >= 0)");
            }
            risk.max_daily_drawdown = *parsed;
        }

        if (const auto raw = getenv_opt("RISK_MAX_DAILY_DRAWDOWN_PCT")) {
            auto parsed = parse_double(*raw, "RISK_MAX_DAILY_DRAWDOWN_PCT");
            if (!parsed) return std::unexpected(parsed.error());
            if (*parsed < 0.0 || *parsed > 1.0) {
                return std::unexpected("invalid RISK_MAX_DAILY_DRAWDOWN_PCT (expected 0.0-1.0)");
            }
            risk.max_daily_drawdown_pct = *parsed;
        }

        if (const auto raw = getenv_opt("RISK_SYMBOL_ALLOWLIST")) {
            std::string_view remaining = *raw;
            while (!remaining.empty()) {
                const auto comma = remaining.find(',');
                const std::string_view token = trim(
                    comma == std::string_view::npos ? remaining : remaining.substr(0, comma));
                if (!token.empty()) {
                    risk.symbol_allowlist.insert(to_upper(token));
                }
                if (comma == std::string_view::npos) break;
                remaining.remove_prefix(comma + 1);
            }
            if (risk.symbol_allowlist.empty()) {
                return std::unexpected("invalid RISK_SYMBOL_ALLOWLIST (set comma-separated symbols or leave unset)");
            }
        }

        return Config{
            .ibkr_host = std::move(host),
            .ibkr_port = *port,
            .client_id = *client_id,
            .socket_path = getenv_or("IBKRD_SOCKET", "/tmp/ibkrd.sock"),
            .default_account = getenv_or("IBKR_ACCOUNT", ""),
            .allow_trading = *allow_trading,
            .read_only_api = *read_only_api,
            .risk = std::move(risk),
        };
    }
};
