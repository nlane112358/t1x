#include "strategy/registry.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <memory>
#include <string>

using nlohmann::json;
using namespace strategy;

namespace {

class CustomThresholdStrategy final : public Strategy {
public:
    explicit CustomThresholdStrategy(std::string id, double threshold)
        : id_(std::move(id)),
          threshold_(threshold) {}

    static Result<std::unique_ptr<Strategy>> from_json_config(const json& cfg) {
        const double threshold = cfg.value("threshold", 0.0);
        if (threshold <= 0.0) {
            return std::unexpected("threshold must be positive");
        }
        return std::make_unique<CustomThresholdStrategy>(
            cfg.value("id", std::string("threshold-strat")),
            threshold);
    }

    std::string_view id() const noexcept override { return id_; }
    double threshold() const noexcept { return threshold_; }

private:
    std::string id_;
    double threshold_;
};

} // namespace

TEST(StrategyRegistryTest, BuiltinStrategiesAreAvailableGlobally) {
    const auto& global = StrategyRegistry::global();
    EXPECT_TRUE(global.contains("sma_crossover"));
    EXPECT_TRUE(global.contains("SMA_CROSSOVER"));
    EXPECT_TRUE(global.contains("monitor"));

    auto sma = global.create("sma_crossover", json{
        {"id", "sma-aapl"},
        {"symbol", "AAPL"},
        {"fast_period", 5},
        {"slow_period", 20},
        {"order_quantity", 15},
    });
    ASSERT_TRUE(sma.has_value()) << sma.error();
    EXPECT_EQ((*sma)->id(), "sma-aapl");
    EXPECT_EQ((*sma)->subscriptions().bars.size(), 1U);
}

TEST(StrategyRegistryTest, SupportsPolymorphicCustomTypeRegistrationAndValidation) {
    StrategyRegistry registry;
    ASSERT_TRUE(registry.register_type<CustomThresholdStrategy>("custom_threshold").has_value());

    // Duplicate registration is rejected.
    EXPECT_FALSE(registry.register_type<CustomThresholdStrategy>("CUSTOM_THRESHOLD").has_value());
    // Empty name or null factory rejected.
    EXPECT_FALSE(registry.register_factory("   ", [](const json&) -> Result<std::unique_ptr<Strategy>> {
        return std::unexpected("unused");
    }).has_value());
    EXPECT_FALSE(registry.register_factory("null_fn", StrategyFactory{}).has_value());

    // Invalid config propagates factory error.
    const auto bad = registry.create("custom_threshold", json{{"threshold", -1.0}});
    EXPECT_FALSE(bad.has_value());
    EXPECT_NE(bad.error().find("positive"), std::string::npos);

    // Valid config instantiates derived class behind polymorphic base pointer.
    auto good = registry.create("custom_threshold", json{{"id", "thresh-1"}, {"threshold", 2.5}});
    ASSERT_TRUE(good.has_value()) << good.error();
    EXPECT_EQ((*good)->id(), "thresh-1");
    auto* typed = dynamic_cast<CustomThresholdStrategy*>(good->get());
    ASSERT_NE(typed, nullptr);
    EXPECT_DOUBLE_EQ(typed->threshold(), 2.5);

    // Unknown name returns error.
    EXPECT_FALSE(registry.create("does_not_exist").has_value());
}
