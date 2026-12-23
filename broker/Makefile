.DEFAULT_GOAL := help

SERVICE        ?= broker
IBKR_ADDR      ?= 127.0.0.1:4002
IBKR_CLIENT_ID ?= 1
IBKRD_SOCKET   ?= /tmp/ibkrd.sock
RUST_LOG       ?= info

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

.PHONY: help up down logs sha health positions refresh time run test lint fmt clean

help:
	@awk 'BEGIN {FS = ":.*## "} \
	  /^##@/ {printf "\n\033[1m%s\033[0m\n", substr($$0, 5)} \
	  /^[a-zA-Z_-]+:.*## / {printf "  \033[36m%-10s\033[0m %s\n", $$1, $$2}' $(MAKEFILE_LIST)

##@ Stack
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
run: ## Run broker locally outside Docker
	IBKR_ADDR=$(IBKR_ADDR) IBKR_CLIENT_ID=$(IBKR_CLIENT_ID) IBKRD_SOCKET=$(IBKRD_SOCKET) RUST_LOG=$(RUST_LOG) cargo run

test: ## Run unit and IPC tests
	cargo test

lint: ## Check formatting and clippy lints
	cargo fmt --check
	cargo clippy --all-targets -- -D warnings

fmt: ## Format Rust source files
	cargo fmt

clean: ## Remove build artifacts and local socket
	cargo clean
	rm -f $(IBKRD_SOCKET)