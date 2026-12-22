#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")/.."
BIN=${BIN:-build/debug/fxquorum}
PORT=${PORT:-18080}
BASE="http://127.0.0.1:${PORT}"

if [[ ! -x "$BIN" ]]; then
    echo "missing $BIN, run 'make build' first" >&2
    exit 1
fi

"$BIN" --config configs/default.json --listen "127.0.0.1:${PORT}" --duration-ms 20000 --quiet &
PID=$!
trap 'kill $PID 2>/dev/null || true; wait $PID 2>/dev/null || true' EXIT

for _ in $(seq 1 50); do
    curl -sf "$BASE/readyz" >/dev/null 2>&1 && break
    sleep 0.1
done
sleep 1

show() {
    echo
    echo "\$ curl $1"
    curl -s "$BASE$1" | python3 -m json.tool
}

show /readyz
show /v1/pairs
show /v1/quotes/EUR/USD
show "/v1/forwards/EUR/USD?days=90"
show /v1/quotes/GBP/USD || true

echo
echo "\$ curl -N $BASE/v1/events   (first two events)"
curl -sN --max-time 2 "$BASE/v1/events" | awk '/^event:/{n++} n<=2' | head -n 8 || true
