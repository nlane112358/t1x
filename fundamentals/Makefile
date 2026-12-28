.DEFAULT_GOAL := help

PYTHON ?= ../backtest/.venv/bin/python
DB     ?= data/fundamentals.db

.PHONY: help test status bulk poll watch

help:
	@awk 'BEGIN {FS = ":.*## "} \
	  /^[a-zA-Z_-]+:.*## / {printf "  \033[36m%-10s\033[0m %s\n", $$1, $$2}' $(MAKEFILE_LIST)

test: ## Run unit and integration tests (offline, mocked HTTP)
	PYTHONPATH=. $(PYTHON) -m unittest discover -s tests -v

status: ## Show database row counts and latest ingested filing date
	PYTHONPATH=. $(PYTHON) -m t1x_fundamentals --db $(DB) status

bulk: ## Download and stream-ingest SEC bulk companyfacts.zip
	PYTHONPATH=. $(PYTHON) -m t1x_fundamentals --db $(DB) ingest-bulk

poll: ## Poll latest SEC EDGAR 10-K/10-Q/8-K filings and refresh changed CIKs
	PYTHONPATH=. $(PYTHON) -m t1x_fundamentals --db $(DB) poll-latest

watch: ## Continuously poll SEC EDGAR for newly filed reports
	PYTHONPATH=. $(PYTHON) -m t1x_fundamentals --db $(DB) watch
