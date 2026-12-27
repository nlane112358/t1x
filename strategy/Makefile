.DEFAULT_GOAL := help

IBKRD_SOCKET    ?= /tmp/ibkrd.sock
STRATEGY_NAME   ?= sma_crossover
STRATEGY_CONFIG ?= {}
SPDLOG_LEVEL    ?= info

.PHONY: help build run test clean

help:
	@awk 'BEGIN {FS = ":.*## "} \
	  /^##@/ {printf "\n\033[1m%s\033[0m\n", substr($$0, 5)} \
	  /^[a-zA-Z_-]+:.*## / {printf "  \033[36m%-10s\033[0m %s\n", $$1, $$2}' $(MAKEFILE_LIST)

##@ Dev
build: ## Build strategy library and runner binary
	cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF
	cmake --build build --parallel

run: build ## Run strategy_runner locally against IBKRD_SOCKET
	IBKRD_SOCKET=$(IBKRD_SOCKET) STRATEGY_NAME=$(STRATEGY_NAME) STRATEGY_CONFIG='$(STRATEGY_CONFIG)' SPDLOG_LEVEL=$(SPDLOG_LEVEL) ./build/strategy_runner

test: ## Build and run C++ unit and integration tests
	cmake -S . -B build-test -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON
	cmake --build build-test --parallel
	ctest --test-dir build-test --output-on-failure

clean: ## Remove build artifacts
	rm -rf build build-test
