SHELL := /bin/bash
UNAME := $(shell uname -s)

ifeq ($(UNAME),Darwin)
LLVM_PREFIX ?= $(shell brew --prefix llvm 2>/dev/null)
ifeq ($(origin CXX),default)
CXX := $(LLVM_PREFIX)/bin/clang++
endif
export CXX
CLANG_FORMAT ?= $(LLVM_PREFIX)/bin/clang-format
CLANG_TIDY ?= $(LLVM_PREFIX)/bin/clang-tidy
else
CLANG_FORMAT ?= clang-format
CLANG_TIDY ?= clang-tidy
endif

PYTHON ?= python3
VENV ?= .venv
SCENARIO ?= healthy
SEED ?= 42
CONFIG ?= configs/default.json
JOBS ?= $(shell getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)

SOURCES := $(shell find apps include src tests benchmarks -name '*.cpp' -o -name '*.hpp' 2>/dev/null)
TIDY_SOURCES := $(shell find apps src -name '*.cpp' 2>/dev/null)

.PHONY: web web-serve golden help configure build release test fmt fmt-check lint sanitize race run demo integration \
        replay monitoring-check experiment agreement bench profile verify-python acceptance clean

help:
	@echo "targets:"
	@echo "  build          debug build"
	@echo "  release        optimized build with benchmarks"
	@echo "  test           unit tests (debug)"
	@echo "  fmt            format sources in place"
	@echo "  fmt-check      fail if sources are not formatted"
	@echo "  lint           clang-tidy over owned sources"
	@echo "  run            start the service with live simulated feeds"
	@echo "  demo           start the service and query it with curl"
	@echo "  monitoring-check  validate alert rules and dashboard provisioning"
	@echo "  integration    server, scenario and trace tests"
	@echo "  replay         SCENARIO=frozen-feed SEED=42: generate a trace and replay it"
	@echo "  sanitize       build and test with ASan + UBSan"
	@echo "  race           build and test with TSan"
	@echo "  experiment     all scenarios x seeds x policies, then reports in results/RUN_ID"
	@echo "  agreement      static vs adaptive agreement thresholds on every scenario, report in results/agreement-study"
	@echo "  bench          microbenchmarks, load sweep and sustained run into results/bench (QUICK=1 for short)"
	@echo "  profile        sample-profile the engine quote path into results/bench"
	@echo "  verify-python  oracle unit tests and golden fixture check"
	@echo "  golden         regenerate tests/golden/forwards.json from the oracle"
	@echo "  acceptance     full acceptance matrix, nonzero on failure (FAST=1 skips sanitizers, COMPOSE=0 skips docker)"
	@echo "  clean          remove build directories"

build/debug/build.ninja:
	cmake --preset debug

configure: build/debug/build.ninja

build: configure
	cmake --build --preset debug -j $(JOBS)

release:
	cmake --preset release
	cmake --build --preset release -j $(JOBS)

test: build
	ctest --preset debug -j $(JOBS)

fmt:
	$(CLANG_FORMAT) -i $(SOURCES)

fmt-check:
	$(CLANG_FORMAT) --dry-run --Werror $(SOURCES)

lint: build
	$(CLANG_TIDY) -p build/debug --quiet $(TIDY_SOURCES)

sanitize:
	cmake --preset asan-ubsan
	cmake --build --preset asan-ubsan -j $(JOBS)
	ctest --preset asan-ubsan -j $(JOBS)

race:
	cmake --preset tsan
	cmake --build --preset tsan -j $(JOBS)
	ctest --preset tsan -j $(JOBS)

run: build
	./build/debug/fxquorum --config $(CONFIG)

demo: build
	./scripts/demo.sh

monitoring-check:
	docker run --rm --entrypoint promtool -v "$(CURDIR)/monitoring:/m:ro" prom/prometheus:v3.5.0 check rules /m/alerts.yml
	python3 scripts/make_dashboard.py build/dashboard-check.json
	diff -q build/dashboard-check.json monitoring/grafana/dashboards/fxquorum.json

integration: build
	ctest --preset debug -R 'Server|Scenario|Trace' -j $(JOBS)

replay: build
	./build/debug/fxq_simulator --config $(CONFIG) --scenario configs/scenarios/$(SCENARIO).json \
		--seed $(SEED) --out build/traces/$(SCENARIO)-$(SEED)
	./build/debug/fxq_replay --config $(CONFIG) --trace build/traces/$(SCENARIO)-$(SEED) --timeline \
		--out build/traces/$(SCENARIO)-$(SEED)/policy_samples.csv

$(VENV)/bin/python: python/requirements.txt
	$(PYTHON) -m venv $(VENV)
	$(VENV)/bin/pip install -q -r python/requirements.txt
	touch $(VENV)/bin/python

RUN_ID ?= policy-comparison
SEEDS ?= 1-10

POLICY_SCENARIOS ?= ambiguous-quorum,correlated-fault,dual-failure,frozen-feed,graded-disagreement,healthy,load-stall,mixed-faults,outlier-feed,rate-expiry,sequence-faults,volatile-move

experiment: release $(VENV)/bin/python
	./build/release/fxq_experiment --config configs/default.json --run-id $(RUN_ID) --seeds $(SEEDS) \
		--scenarios $(POLICY_SCENARIOS)
	$(VENV)/bin/python python/analyze.py results/$(RUN_ID)

AGREEMENT_VARIANTS ?= static-1,static-2,static-3,static-5,static-7,static-10,adaptive,adaptive-mean,adaptive-z2,adaptive-z8

agreement: release $(VENV)/bin/python
	./build/release/fxq_experiment --config configs/default.json --run-id agreement-study --seeds $(SEEDS) \
		--agreement-variants $(AGREEMENT_VARIANTS)
	$(VENV)/bin/python python/analyze_agreement.py results/agreement-study

bench:
	./scripts/benchmark.sh

profile:
	./scripts/profile.sh

verify-python: $(VENV)/bin/python build
	FXQ_EXPERIMENT_BIN=build/debug/fxq_experiment $(VENV)/bin/python -m pytest -q python/tests
	$(VENV)/bin/python python/fx_oracle.py --check tests/golden/forwards.json

golden: $(VENV)/bin/python
	$(VENV)/bin/python python/fx_oracle.py --write tests/golden/forwards.json

acceptance:
	./scripts/acceptance.sh

clean:
	rm -rf build

WEB_SCENARIOS ?= healthy,frozen-feed@1,outlier-feed@2,dual-failure@1,ambiguous-quorum,correlated-fault,rate-expiry,vol-regime,jitter-feed

web: release
	rm -rf site/data
	./build/release/fxq_webexport --scenarios $(WEB_SCENARIOS) --out site/data

web-serve: web
	$(PYTHON) -m http.server 8000 --bind 127.0.0.1 --directory site

