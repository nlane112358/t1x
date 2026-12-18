COMPOSE := docker compose
.DEFAULT_GOAL := help

.PHONY: help check build up down restart ps logs clean

help: ## Show available commands
	@awk 'BEGIN {FS = ":.*## "} /^[a-zA-Z_-]+:.*## / {printf "  %-10s %s\n", $$1, $$2}' $(MAKEFILE_LIST)

check: ## Validate .env and Compose config
	@test -f .env || { echo "Missing .env"; exit 1; }
	@$(COMPOSE) config --quiet && echo "Config OK"

build: ## Build images
	$(COMPOSE) build

up: check ## Build and start stack
	$(COMPOSE) up --build -d

down: ## Stop and remove containers
	$(COMPOSE) down

restart: ## Restart services
	$(COMPOSE) restart

ps: ## Show container status
	$(COMPOSE) ps

logs: ## Follow logs (optional: svc=daemon or svc=ib-gateway)
	$(COMPOSE) logs -f $(svc)

clean: ## Stop stack and remove locally built images
	$(COMPOSE) down --rmi local