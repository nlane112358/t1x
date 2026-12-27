.DEFAULT_GOAL := help

PYTHON ?= $(CURDIR)/.venv/bin/python

.PHONY: help venv build test notebook clean

help:
	@awk 'BEGIN {FS = ":.*## "} \
	  /^[a-zA-Z_-]+:.*## / {printf "  \033[36m%-10s\033[0m %s\n", $$1, $$2}' $(MAKEFILE_LIST)

venv: ## Create local Python virtual environment and install dependencies
	python3 -m venv --system-site-packages .venv
	.venv/bin/pip install --upgrade pybind11 yfinance pandas jupyter nbconvert ipykernel

build: ## Build C++23 pybind11 extension into t1x_backtest/
	cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
	  -DPython_EXECUTABLE="$(PYTHON)" \
	  -Dpybind11_DIR="$$($(PYTHON) -m pybind11 --cmakedir)"
	cmake --build build --parallel

test: build ## Run Python binding and backtest test suite
	PYTHONPATH="$(CURDIR)" "$(PYTHON)" -m unittest discover -s tests -v

notebook: build ## Execute kalman_spy_backtest.ipynb in place
	PYTHONPATH="$(CURDIR)" $(CURDIR)/.venv/bin/jupyter nbconvert --to notebook --execute --inplace kalman_spy_backtest.ipynb

clean: ## Remove build artifacts and compiled extension
	rm -rf build t1x_backtest/_core*.so
