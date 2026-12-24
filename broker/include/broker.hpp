#pragma once

#include "config.hpp"
#include "state.hpp"

#include <stop_token>

void run_broker(Config config, CommandQueue& commands, WatchState& state, std::stop_token stop_token);
