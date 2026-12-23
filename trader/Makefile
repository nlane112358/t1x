.DEFAULT_GOAL := help

IBKR_ADDR      ?= 127.0.0.1:4002
IBKR_CLIENT_ID ?= 1
IBKRD_SOCKET   ?= /tmp/ibkrd.sock
RUST_LOG       ?= info

ENV := IBKR_ADDR=$(IBKR_ADDR) IBKR_CLIENT_ID=$(IBKR_CLIENT_ID) IBKRD_SOCKET=$(IBKRD_SOCKET) RUST_LOG=$(RUST_LOG)

.PHONY: help check build release run test fmt lint clean health positions refresh time

help: ## Show available targets
	@awk 'BEGIN {FS = ":.*## "} /^[a-zA-Z_-]+:.*## / {printf "  \033[36m%-12s\033[0m %s\n", $$1, $$2}' $(MAKEFILE_LIST)

check: ## Type-check without producing a binary
	cargo check --all-targets

build: ## Compile debug binary
	cargo build

release: ## Compile optimized release binary
	cargo build --release

run: ## Run the daemon locally (override IBKR_ADDR/IBKRD_SOCKET as needed)
	$(ENV) cargo run

test: ## Run unit and IPC socket tests
	cargo test

fmt: ## Format code with rustfmt
	cargo fmt

lint: ## Run clippy with warnings denied
	cargo clippy --all-targets -- -D warnings

clean: ## Remove build artifacts and local socket
	cargo clean
	rm -f $(IBKRD_SOCKET)

define ipc_call
	@command -v socat >/dev/null 2>&1 || { echo "socat is required for socket queries"; exit 1; }
	@printf '%s\n' '$(1)' | socat - UNIX-CONNECT:$(IBKRD_SOCKET)
endef

health: ## Query daemon connection health
	$(call ipc_call,{"cmd":"health"})

positions: ## Query cached positions
	$(call ipc_call,{"cmd":"positions"})

refresh: ## Force a live position refresh from IB Gateway
	$(call ipc_call,{"cmd":"refresh"})

time: ## Query IB Gateway NTP server time
	$(call ipc_call,{"cmd":"server_time"})

.PHONY: ibg-sha up down logs d-health d-positions d-refresh d-time

ibg-sha: ## Print current IB Gateway stable installer SHA-256 for .env
	@curl -fsSL https://download2.interactivebrokers.com/installers/ibgateway/stable-standalone/ibgateway-stable-standalone-linux-x64.sh | shasum -a 256

up: ## Build and start self-hosted IB Gateway + trader
	docker compose up -d --build

down: ## Stop and remove the Docker stack
	docker compose down

logs: ## Follow container logs
	docker compose logs -f

define docker_ipc
	@printf '%s\n' '$(1)' | docker compose exec -T trader socat -t 20 - UNIX-CONNECT:/tmp/ibkrd.sock
endef

d-health: ## Query containerized daemon health
	$(call docker_ipc,{"cmd":"health"})

d-positions: ## Query containerized daemon positions
	$(call docker_ipc,{"cmd":"positions"})

d-refresh: ## Refresh positions from IB Gateway in Docker
	$(call docker_ipc,{"cmd":"refresh"})

d-time: ## Query IB Gateway server time via Docker
	$(call docker_ipc,{"cmd":"server_time"})
