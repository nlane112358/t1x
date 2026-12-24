.DEFAULT_GOAL := help

SERVICE         ?= broker
IBKR_ADDR       ?= 127.0.0.1:4002
IBKR_CLIENT_ID  ?= 1
IBKRD_SOCKET    ?= /tmp/ibkrd.sock
SPDLOG_LEVEL    ?= info
TWS_API_VERSION ?= 1050.02
TWS_API_ROOT    ?= $(HOME)/IBJts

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

.PHONY: help up down logs sha build health positions refresh time run clean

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

##@ Dev
run: ## Run the broker locally with an unpacked IBKR API SDK
	cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DTWSAPI_ROOT=$(TWS_API_ROOT)
	cmake --build build --parallel
	IBKR_ADDR=$(IBKR_ADDR) IBKR_CLIENT_ID=$(IBKR_CLIENT_ID) IBKRD_SOCKET=$(IBKRD_SOCKET) SPDLOG_LEVEL=$(SPDLOG_LEVEL) ./build/broker

clean: ## Remove build artifacts and local socket
	rm -rf build
	rm -f $(IBKRD_SOCKET)
