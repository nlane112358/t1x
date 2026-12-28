.DEFAULT_GOAL := help

LOCAL_IBKRD_SOCKET ?= /tmp/ibkrd.sock
LOCAL_DATABASE_URL ?= sqlite:///./t1x_local.db
EXPORTER_PORT      ?= 9108
EXPORTER_HOST      ?= 127.0.0.1
RECORDER_PORT      ?= 9109
RECORDER_HOST      ?= 127.0.0.1
POSTGRES_USER      ?= t1x
POSTGRES_DB        ?= t1x
PYTHON             ?= python3

.PHONY: help up down logs restart reload-prometheus exporter recorder metrics psql test

help:
	@awk 'BEGIN {FS = ":.*## "} \
	  /^##@/ {printf "\n\033[1m%s\033[0m\n", substr($$0, 5)} \
	  /^[a-zA-Z_-]+:.*## / {printf "  \033[36m%-18s\033[0m %s\n", $$1, $$2}' $(MAKEFILE_LIST)

##@ Stack
up: ## Build exporter and start Prometheus + Grafana
	docker compose up -d --build

down: ## Stop and remove monitoring containers
	docker compose down

logs: ## Follow container logs
	docker compose logs -f

restart: ## Restart monitoring containers
	docker compose restart

reload-prometheus: ## Reload Prometheus config and alert rules
	curl -fsS -X POST http://127.0.0.1:9090/-/reload

##@ Dev
exporter: ## Run the Prometheus exporter locally against LOCAL_IBKRD_SOCKET
	IBKRD_SOCKET=$(LOCAL_IBKRD_SOCKET) EXPORTER_HOST=$(EXPORTER_HOST) EXPORTER_PORT=$(EXPORTER_PORT) $(PYTHON) exporter/exporter.py

recorder: ## Run the database recorder locally (defaults to SQLite)
	IBKRD_SOCKET=$(LOCAL_IBKRD_SOCKET) DATABASE_URL=$(LOCAL_DATABASE_URL) RECORDER_HOST=$(RECORDER_HOST) RECORDER_PORT=$(RECORDER_PORT) $(PYTHON) recorder/recorder.py

psql: ## Open a psql shell in the PostgreSQL container
	docker compose exec postgres psql -U $(POSTGRES_USER) -d $(POSTGRES_DB)

metrics: ## Fetch current metrics from the exporter endpoint
	@curl -fsS http://127.0.0.1:$(EXPORTER_PORT)/metrics

test: ## Run exporter unit and integration tests
	$(PYTHON) -m unittest discover -s tests -v
