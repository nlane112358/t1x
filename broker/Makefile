.DEFAULT_GOAL := help

SERVICE          ?= broker
IBKR_ADDR        ?= 127.0.0.1:4002
IBKR_CLIENT_ID   ?= 1
CONTAINER_SOCKET ?= /run/ibkrd/ibkrd.sock
LOCAL_SOCKET     ?= /tmp/ibkrd.sock
IBKRD_SOCKET     ?= $(if $(LOCAL),$(LOCAL_SOCKET),$(CONTAINER_SOCKET))
SPDLOG_LEVEL     ?= info
TWS_API_VERSION  ?= 1050.02
TWS_API_ROOT     ?= $(HOME)/IBJts

IBG_URL := https://download2.interactivebrokers.com/installers/ibgateway/stable-standalone/ibgateway-stable-standalone-linux-x64.sh
SHA256  := $(if $(shell command -v sha256sum 2>/dev/null),sha256sum,shasum -a 256)

ifdef LOCAL
  IPC = socat -t 20 - UNIX-CONNECT:$(IBKRD_SOCKET)
else
  IPC = docker compose exec -T $(SERVICE) socat -t 20 - UNIX-CONNECT:$(IBKRD_SOCKET)
endif

define query
	@printf '{"cmd":"%s"}\n' '$(1)' | $(IPC)
endef

.PHONY: help up down logs sha build health positions refresh time account pnl open_orders executions risk subscribe run test clean

help:
	@awk 'BEGIN {FS = ":.*## "} \
	  /^##@/ {printf "\n\033[1m%s\033[0m\n", substr($$0, 5)} \
	  /^[a-zA-Z_-]+:.*## / {printf "  \033[36m%-10s\033[0m %s\n", $$1, $$2}' $(MAKEFILE_LIST)

##@ Stack
build: ## Build the C++ broker image
	docker compose build broker

up: ## Build and start IB Gateway + broker
	docker compose up -d --build

down: ## Stop and remove containers
	docker compose down

logs: ## Follow container logs
	docker compose logs -f

sha: ## Print current IB Gateway installer SHA-256
	@curl -fsSL $(IBG_URL) | $(SHA256)

##@ Query
health: ## Connection health and server version
	$(call query,health)

positions: ## Cached portfolio positions
	$(call query,positions)

refresh: ## Force live position sync from IB Gateway
	$(call query,refresh)

time: ## IB Gateway server time
	$(call query,server_time)

account: ## Account summary (equity, margin, cash by currency)
	$(call query,account)

pnl: ## Account and per-position PnL
	$(call query,pnl)

open_orders: ## Active open orders
	$(call query,open_orders)

executions: ## Executions and commissions
	$(call query,executions)

risk: ## Risk limits, kill-switch, and pacing stats
	$(call query,risk)

subscribe: ## Stream push NDJSON events from the broker
	@(printf '{"cmd":"subscribe"}\n'; cat) | $(IPC)

##@ Dev
run: ## Run the broker locally with an unpacked IBKR API SDK
	cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF -DTWSAPI_ROOT=$(TWS_API_ROOT)
	cmake --build build --parallel
	IBKR_ADDR=$(IBKR_ADDR) IBKR_CLIENT_ID=$(IBKR_CLIENT_ID) IBKRD_SOCKET=$(if $(filter command line environment,$(origin IBKRD_SOCKET)),$(IBKRD_SOCKET),$(LOCAL_SOCKET)) SPDLOG_LEVEL=$(SPDLOG_LEVEL) ./build/broker

test: ## Build and run C++ unit and integration tests
	cmake -S . -B build-test -DCMAKE_BUILD_TYPE=Debug -DBROKER_BUILD_DAEMON=OFF -DBUILD_TESTING=ON
	cmake --build build-test --parallel
	ctest --test-dir build-test --output-on-failure

clean: ## Remove build artifacts and local socket
	rm -rf build build-test
	rm -f $(LOCAL_SOCKET)
