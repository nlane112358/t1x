#include "strategy/client.hpp"
#include "strategy/engine.hpp"
#include "strategy/registry.hpp"

#include <nlohmann/json.hpp>
#include <spdlog/cfg/env.h>
#include <spdlog/spdlog.h>

#include <csignal>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <stop_token>
#include <string>

namespace {

std::stop_source* g_stop_source = nullptr;

extern "C" void handle_signal(int) {
    if (g_stop_source != nullptr) {
        g_stop_source->request_stop();
    }
}

strategy::Result<nlohmann::json> load_strategy_config_json() {
    if (const char* path = std::getenv("STRATEGY_CONFIG_FILE"); path != nullptr && *path != '\0') {
        std::ifstream file(path);
        if (!file.is_open()) {
            return std::unexpected(std::string("could not open STRATEGY_CONFIG_FILE: ") + path);
        }
        std::ostringstream buf;
        buf << file.rdbuf();
        try {
            return nlohmann::json::parse(buf.str());
        } catch (const std::exception& error) {
            return std::unexpected(std::string("invalid JSON in STRATEGY_CONFIG_FILE: ") + error.what());
        }
    }

    if (const char* inline_json = std::getenv("STRATEGY_CONFIG");
        inline_json != nullptr && *inline_json != '\0') {
        try {
            return nlohmann::json::parse(inline_json);
        } catch (const std::exception& error) {
            return std::unexpected(std::string("invalid STRATEGY_CONFIG JSON: ") + error.what());
        }
    }

    return nlohmann::json::object();
}

} // namespace

int main() {
    spdlog::cfg::load_env_levels();
    std::signal(SIGPIPE, SIG_IGN);

    auto client_cfg = strategy::IpcClientConfig::from_env();
    if (!client_cfg) {
        spdlog::error("IPC configuration error: {}", client_cfg.error());
        return 1;
    }

    auto raw_config = load_strategy_config_json();
    if (!raw_config) {
        spdlog::error("strategy configuration error: {}", raw_config.error());
        return 1;
    }

    strategy::IpcBrokerClient client(*client_cfg);
    strategy::EngineConfig engine_cfg{};
    if (const char* cancel_exit = std::getenv("STRATEGY_CANCEL_ON_SHUTDOWN");
        cancel_exit != nullptr && std::string_view(cancel_exit) == "true") {
        engine_cfg.cancel_orders_on_shutdown = true;
    }
    strategy::StrategyEngine engine(client, std::move(engine_cfg));

    const auto& registry = strategy::StrategyRegistry::global();

    if (raw_config->is_object() && raw_config->contains("strategies") &&
        raw_config->at("strategies").is_array()) {
        for (const auto& item : raw_config->at("strategies")) {
            if (!item.is_object() || !item.contains("name")) {
                spdlog::error("each entry in 'strategies' array requires a 'name' string");
                return 1;
            }
            const std::string name = item.at("name").get<std::string>();
            const nlohmann::json sub_cfg =
                item.contains("config") ? item.at("config") : nlohmann::json::object();
            auto instance = registry.create(name, sub_cfg);
            if (!instance) {
                spdlog::error("failed to create strategy '{}': {}", name, instance.error());
                return 1;
            }
            if (auto added = engine.add_strategy(std::move(*instance)); !added) {
                spdlog::error("failed to register strategy '{}': {}", name, added.error());
                return 1;
            }
        }
    } else {
        const char* env_name = std::getenv("STRATEGY_NAME");
        const std::string name = (env_name != nullptr && *env_name != '\0') ? env_name : "monitor";
        auto instance = registry.create(name, *raw_config);
        if (!instance) {
            spdlog::error("failed to create strategy '{}': {}", name, instance.error());
            return 1;
        }
        if (auto added = engine.add_strategy(std::move(*instance)); !added) {
            spdlog::error("failed to register strategy '{}': {}", name, added.error());
            return 1;
        }
    }

    std::stop_source stop_source;
    g_stop_source = &stop_source;
    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    spdlog::info(
        "starting StrategyEngine socket={} strategies={}",
        client.config().socket_path.string(),
        engine.strategy_count());

    auto result = engine.run(stop_source.get_token());
    g_stop_source = nullptr;

    if (!result) {
        spdlog::error("StrategyEngine exited with error: {}", result.error());
        return 1;
    }

    spdlog::info("StrategyEngine stopped cleanly");
    return 0;
}
