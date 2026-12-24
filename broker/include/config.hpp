#pragma once

#include <charconv>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>

struct Config {
    std::string ibkr_host;
    int ibkr_port = 0;
    int client_id = 1;
    std::filesystem::path socket_path;

    static std::expected<Config, std::string> from_env() {
        const auto getenv_or = [](const char* key, std::string_view fallback) {
            const char* value = std::getenv(key);
            return value != nullptr && *value != '\0' ? std::string(value) : std::string(fallback);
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

        return Config{
            .ibkr_host = std::move(host),
            .ibkr_port = *port,
            .client_id = *client_id,
            .socket_path = getenv_or("IBKRD_SOCKET", "/tmp/ibkrd.sock"),
        };
    }
};
