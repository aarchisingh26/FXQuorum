#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")/.."
OUT=${OUT:-results/bench}
FILTER=${FILTER:-BM_EngineQuote/1/1}
SECONDS_TO_SAMPLE=${SECONDS_TO_SAMPLE:-6}
mkdir -p "$OUT"
make release >/dev/null
NAME=$(echo "$FILTER" | tr '/' '-')

if [ "$(uname)" = "Darwin" ]; then
    ./build/release/fxq_bench --benchmark_filter="$FILTER" --benchmark_min_time=$((SECONDS_TO_SAMPLE + 6))s >/dev/null &
    PID=$!
    sleep 2
    /usr/bin/sample "$PID" "$SECONDS_TO_SAMPLE" -mayDie -file "$OUT/profile-$NAME.txt" >/dev/null
    wait "$PID"
elif command -v perf >/dev/null; then
    perf record -g -o "$OUT/profile-$NAME.data" -- ./build/release/fxq_bench --benchmark_filter="$FILTER" --benchmark_min_time="${SECONDS_TO_SAMPLE}s"
    perf report -i "$OUT/profile-$NAME.data" --stdio > "$OUT/profile-$NAME.txt"
else
    echo "no profiler found (macOS sample or Linux perf)" >&2
    exit 1
fi

python3 - "$OUT/profile-$NAME.txt" <<'PY'
import re, sys
from collections import Counter
text = open(sys.argv[1]).read()
counts = Counter()
for line in text.splitlines():
    m = re.match(r"^[\s+!:|]*(\d+) (fxq::[A-Za-z_:]+)", line)
    if m:
        counts[m.group(2)] += int(m.group(1))
for name, n in counts.most_common(12):
    print(f"{n:8d}  {name}")
PY
echo "profile in $OUT/profile-$NAME.txt"
