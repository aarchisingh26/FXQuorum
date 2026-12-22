#!/usr/bin/env bash
set -uo pipefail

cd "$(dirname "$0")/.."
ROOT=$(pwd)
FAST=${FAST:-0}
COMPOSE=${COMPOSE:-auto}
WORK=${WORK:-build/acceptance}
LOG="$WORK/acceptance.log"
rm -rf "$WORK"
mkdir -p "$WORK"
: > "$LOG"

declare -a RESULTS=()
FAILED=0

record() {
    RESULTS+=("$(printf '%-15s %-5s %s' "$1" "$2" "$3")")
    [ "$2" = "FAIL" ] && FAILED=1
    printf '%-15s %-5s %s\n' "$1" "$2" "$3"
}

check() {
    local id=$1 what=$2
    shift 2
    echo "== $id $what: $*" >> "$LOG"
    if "$@" >> "$LOG" 2>&1; then
        record "$id" PASS "$what"
    else
        record "$id" FAIL "$what (see $LOG)"
    fi
}

skip() {
    record "$1" SKIP "$2"
}

ctest_subset() {
    ctest --test-dir build/debug --output-on-failure -j 4 -R "$1"
}

PID=""
stop_service() {
    if [ -n "$PID" ]; then
        kill "$PID" 2>/dev/null
        wait "$PID" 2>/dev/null
        PID=""
    fi
}
trap stop_service EXIT

live_api() {
    local port=18181 base="http://127.0.0.1:18181"
    ./build/debug/fxquorum --config configs/default.json --listen "127.0.0.1:$port" \
        --duration-ms 30000 --quiet 2> "$WORK/service.log" &
    PID=$!
    for _ in $(seq 1 100); do
        curl -sf "$base/readyz" > /dev/null 2>&1 && break
        sleep 0.1
    done
    sleep 2
    for p in EUR/USD USD/JPY USD/CAD; do
        curl -sf "$base/v1/quotes/$p" > "$WORK/quote-${p/\//}.json" || return 1
    done
    curl -sf "$base/v1/forwards/EUR/USD?days=90" > "$WORK/forward.json" || return 1
    curl -s -o "$WORK/bad-maturity.json" -w '%{http_code}' "$base/v1/forwards/EUR/USD?days=0" > "$WORK/bad-maturity.code"
    curl -s -o /dev/null -w '%{http_code}' -X POST "$base/v1/quotes/EUR/USD" > "$WORK/post.code"
    curl -sf "$base/v1/providers" > "$WORK/providers.json" || return 1
    curl -sf "$base/metrics" > "$WORK/metrics.txt" || return 1
    stop_service
    python3 - "$WORK" <<'PY'
import json, sys
from decimal import Decimal
from pathlib import Path
w = Path(sys.argv[1])
for p in ("EURUSD", "USDJPY", "USDCAD"):
    q = json.loads((w / f"quote-{p}.json").read_text())
    assert q["available"] and q["status"] == "HEALTHY", (p, q["status"])
    assert Decimal(q["bid"]) < Decimal(q["ask"]), p
    assert q["pricing_type"] == "indicative_spot"
f = json.loads((w / "forward.json").read_text())
assert f["available"], f
assert (w / "bad-maturity.code").read_text() == "400"
assert (w / "post.code").read_text() == "405"
providers = json.loads((w / "providers.json").read_text())
assert providers, "no providers listed"
metrics = (w / "metrics.txt").read_text()
for family in ("fxq_pair_available", "fxq_quorum_size", "fxq_queue_depth", "fxq_event_processing_seconds_bucket",
               "fxq_forward_available", "fxq_provider_eligible"):
    assert family in metrics, family
print("live api ok")
PY
}

replay_scenario() {
    local name=$1
    ./build/debug/fxq_simulator --config configs/default.json --scenario "configs/scenarios/$name.json" \
        --seed 42 --out "$WORK/traces/$name" > /dev/null &&
    ./build/debug/fxq_replay --config configs/default.json --trace "$WORK/traces/$name" --timeline \
        --out "$WORK/traces/$name/samples.csv" > /dev/null
}

fault_behaviour() {
    for s in frozen-feed ambiguous-quorum dual-failure rate-expiry; do
        replay_scenario "$s" || return 1
    done
    python3 - "$WORK/traces" <<'PY'
import csv, sys
from pathlib import Path
root = Path(sys.argv[1])
def rows(name):
    with open(root / name / "samples.csv") as f:
        return [r for r in csv.DictReader(f) if r["policy"] == "strict_quorum_v1"]
def contributors(r):
    return sum(int(r[k]) for k in ("contrib_a", "contrib_b", "contrib_c"))
for name in ("frozen-feed", "ambiguous-quorum", "dual-failure", "rate-expiry"):
    for r in rows(name):
        if r["available"] == "1":
            assert contributors(r) >= 2, (name, r["offset_ns"])
            assert int(r["offset_ns"]) < int(r["valid_until_ns"]), (name, r["offset_ns"])
            assert r["expired_view"] == "0"
frozen = rows("frozen-feed")
assert any(r["status"] == "DEGRADED" and contributors(r) == 2 for r in frozen), "frozen feed never degraded"
amb = rows("ambiguous-quorum")
assert any(r["reason"] == "AMBIGUOUS_QUORUM" and r["available"] == "0" for r in amb), "no ambiguity withdrawal"
assert not any(r["reason"] == "AMBIGUOUS_QUORUM" and r["available"] == "1" for r in amb)
dual = rows("dual-failure")
assert any(r["status"] == "UNAVAILABLE" and r["available"] == "0" for r in dual), "dual failure never withdrew"
rates = rows("rate-expiry")
assert any(r["available"] == "1" and r["forward_available"] == "0" for r in rates), "forward never withdrawn alone"
print("fault behaviour ok")
PY
}

replay_reproducible() {
    local t="$WORK/traces/frozen-feed"
    ./build/debug/fxq_replay --config configs/default.json --trace "$t" --timeline --out "$t/again.csv" > /dev/null &&
        cmp "$t/samples.csv" "$t/again.csv" &&
        ./build/debug/fxq_simulator --config configs/default.json --scenario configs/scenarios/frozen-feed.json \
            --seed 42 --out "$WORK/traces/frozen-feed-again" > /dev/null &&
        diff -r -x samples.csv -x again.csv "$t" "$WORK/traces/frozen-feed-again" &&
        ./build/debug/fxq_experiment --scenarios healthy,correlated-fault,frozen-feed --seeds 1-2 --jobs 1 \
            --out "$WORK/exp-a" > /dev/null &&
        ./build/debug/fxq_experiment --scenarios healthy,correlated-fault,frozen-feed --seeds 1-2 --jobs 4 \
            --out "$WORK/exp-b" > /dev/null &&
        diff -r "$WORK/exp-a" "$WORK/exp-b"
}

research_honesty() {
    "$ROOT/.venv/bin/python" python/analyze.py "$WORK/exp-a" > /dev/null &&
    python3 - "$WORK/exp-a/aggregate_metrics.json" <<'PY'
import json, sys
d = json.load(open(sys.argv[1]))
row = next(r for r in d["comparison"] if r["scenario"] == "correlated-fault" and r["policy"] == "strict_quorum_v1")
assert row["bad_available_samples"] > 0, "correlated fault should expose quorum serving a wrong price"
print("strict quorum bad samples under correlated fault:", row["bad_available_samples"])
PY
}

performance() {
    ./build/release/fxq_loadtest --rates 20000 --duration-s 2 --warmup-s 0.5 --out "$WORK/loadtest.json" &&
    python3 - "$WORK/loadtest.json" <<'PY'
import json, sys
s = json.load(open(sys.argv[1]))["steps"][0]
assert s["refused_overload"] == 0, s["refused_overload"]
p99 = s["processing_exact"]["p99_us"]
assert p99 < 1000, p99
print("20k/s: refused 0, exact processing p99", p99, "us")
PY
}

compose_demo() {
    docker compose up -d --build --wait &&
    curl -sf http://127.0.0.1:8080/readyz > /dev/null &&
    sleep 6 &&
    curl -sf http://127.0.0.1:8080/v1/quotes/EUR/USD | grep -q '"available":true' &&
    curl -sf 'http://127.0.0.1:9090/api/v1/query?query=fxq_pair_available' | grep -q '"value"' &&
    curl -sf 'http://127.0.0.1:3000/api/search?query=FXQuorum' | grep -q FXQuorum &&
    docker compose stop -t 10 fxquorum &&
    docker compose logs fxquorum | grep -q engine_stopped &&
    docker compose down &&
    [ -z "$(docker compose ps -q)" ]
}

docs() {
    grep -qi "simulat" README.md &&
    grep -qi "not production" README.md &&
    grep -qi "limitation" README.md &&
    grep -qi "make acceptance" README.md
}

check AC-01 "debug build" make build
check AC-01 "unit and integration tests" ctest --test-dir build/debug --output-on-failure -j 8
check AC-02 "exact tick parsing, noncrossed output" ctest_subset '^(Decimal|Spot|Decoder)\.'
check AC-03 "stale, invalid, inactive and gapped sources excluded" ctest_subset '^(Validator|TrackerTest)\.'
check AC-04,05,06 "quorum policy: degraded, ambiguous, insufficient" ctest_subset '^QuorumTest\.'
check AC-07 "expired snapshots never served as available" ctest_subset 'Expir'
check AC-02 "live service: quotes, forwards, read-only API, metrics" live_api
check AC-04,05,06,09 "replayed faults: degrade, ambiguity, dual failure, rate expiry" fault_behaviour
check AC-08 "C++ forwards match Python oracle" make verify-python
check EXT-12 "adaptive agreement: no look-ahead, same safety invariants" ctest_subset '^(Agreement|AgreementConfig|AgreementScenario)\.|Adaptive|S1[24]'
check AC-10 "byte-identical traces, replays and experiments" replay_reproducible
check AC-11 "correlated fault limitation visible in results" research_honesty
if [ "$FAST" = "1" ]; then
    skip AC-12 "ASan/UBSan and TSan suites (FAST=1)"
else
    check AC-12 "ASan + UBSan suite" make sanitize
    check AC-12 "TSan suite" make race
fi
check AC-13 "dashboard matches generator" bash -c 'python3 scripts/make_dashboard.py build/dashboard-check.json && diff -q build/dashboard-check.json monitoring/grafana/dashboards/fxquorum.json'
check AC-14 "release build and load check" make release
check AC-14 "20k quotes/s, no refusals, p99 under 1 ms" performance

if [ "$COMPOSE" = "0" ]; then
    skip AC-15 "compose demo (COMPOSE=0)"
elif docker info > /dev/null 2>&1; then
    check AC-13 "alert rules pass promtool" make monitoring-check
    check AC-15 "compose up, query, clean shutdown" compose_demo
elif [ "$COMPOSE" = "1" ]; then
    record AC-15 FAIL "docker not available but COMPOSE=1"
else
    skip AC-15 "compose demo (docker not running)"
fi
check AC-16 "README states scope and limitations" docs

echo
echo "summary"
printf '%s\n' "${RESULTS[@]}"
if [ "$FAILED" -ne 0 ]; then
    echo "acceptance FAILED"
    exit 1
fi
echo "acceptance passed"
