#pragma once

#include "config.hpp"
#include "events.hpp"
#include "pacing.hpp"
#include "risk.hpp"
#include "state.hpp"

#include <stop_token>

void run_broker(
    Config config,
    CommandQueue& commands,
    WatchState& state,
    EventBus& events,
    RiskEngine& risk,
    PacingTracker& pacing,
    std::stop_token stop_token);
