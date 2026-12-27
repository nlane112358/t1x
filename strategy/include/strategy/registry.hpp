#pragma once

#include "strategy/strategy.hpp"
#include "strategy/types.hpp"

#include <nlohmann/json.hpp>

#include <concepts>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace strategy {

using StrategyFactory =
    std::function<Result<std::unique_ptr<Strategy>>(const nlohmann::json& config)>;

template <typename T>
concept ConfigurableStrategy =
    std::derived_from<T, Strategy> &&
    requires(const nlohmann::json& cfg) {
        { T::from_json_config(cfg) } -> std::same_as<Result<std::unique_ptr<Strategy>>>;
    };

class StrategyRegistry {
public:
    StrategyRegistry() = default;

    [[nodiscard]] static StrategyRegistry& global();

    Result<void> register_factory(std::string name, StrategyFactory factory);

    template <ConfigurableStrategy T>
    Result<void> register_type(std::string name) {
        return register_factory(std::move(name), [](const nlohmann::json& cfg) {
            return T::from_json_config(cfg);
        });
    }

    [[nodiscard]] bool contains(std::string_view name) const;
    [[nodiscard]] std::vector<std::string> registered_names() const;

    [[nodiscard]] Result<std::unique_ptr<Strategy>> create(
        std::string_view name,
        const nlohmann::json& config = nlohmann::json::object()) const;

private:
    mutable std::mutex mutex_{};
    std::unordered_map<std::string, StrategyFactory> factories_{};
};

template <ConfigurableStrategy T>
class StrategyRegistrar {
public:
    explicit StrategyRegistrar(std::string name) {
        (void)StrategyRegistry::global().register_type<T>(std::move(name));
    }
};

void register_builtin_strategies(StrategyRegistry& registry);

} // namespace strategy
