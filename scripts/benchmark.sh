#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")/.."
OUT=${OUT:-results/bench}
QUICK=${QUICK:-0}
CXX_BIN=${CXX:-/opt/homebrew/opt/llvm/bin/clang++}
mkdir -p "$OUT"

if [ "$QUICK" = "1" ]; then
    REPS=2; TRIALS=1; DURATION=2; SUSTAIN=20
    RATES=10000,100000,400000,800000,1600000
else
    REPS=5; TRIALS=3; DURATION=5; SUSTAIN=120
    RATES=1000,10000,50000,100000,200000,400000,600000,800000,1200000,2000000
fi

python3 - "$OUT/environment.json" "$CXX_BIN" "$REPS" "$TRIALS" "$DURATION" "$SUSTAIN" "$RATES" <<'PY'
import hashlib, json, os, platform, subprocess, sys
from pathlib import Path

def run(*cmd):
    try:
        return subprocess.run(cmd, capture_output=True, text=True, check=True).stdout.strip()
    except (OSError, subprocess.CalledProcessError):
        return None

out, cxx, reps, trials, duration, sustain, rates = sys.argv[1:]
digest = hashlib.sha256()
for root in ("src", "include", "apps", "benchmarks", "configs", "CMakeLists.txt"):
    paths = [Path(root)] if Path(root).is_file() else sorted(Path(root).rglob("*"))
    for p in paths:
        if p.is_file():
            digest.update(str(p).encode())
            digest.update(p.read_bytes())
cache = Path("build/release/CMakeCache.txt").read_text().splitlines()
flags = next((l.split("=", 1)[1] for l in cache if l.startswith("CMAKE_CXX_FLAGS_RELEASE:")), None)
system = platform.system()
env = {
    "os": f"{system} {platform.mac_ver()[0] or platform.release()}",
    "machine": platform.machine(),
    "cpu": run("sysctl", "-n", "machdep.cpu.brand_string") if system == "Darwin" else run("sh", "-c", "grep -m1 'model name' /proc/cpuinfo | cut -d: -f2"),
    "logical_cpus": os.cpu_count(),
    "memory_bytes": int(run("sysctl", "-n", "hw.memsize")) if system == "Darwin" else os.sysconf("SC_PAGE_SIZE") * os.sysconf("SC_PHYS_PAGES"),
    "compiler": (run(cxx, "--version") or "").splitlines()[0] if run(cxx, "--version") else None,
    "cmake": (run("cmake", "--version") or "").splitlines()[0],
    "cxx_standard": "C++20",
    "build_type": "Release",
    "release_flags": flags,
    "dependencies": run("sh", "-c", "brew list --versions boost google-benchmark prometheus-cpp nlohmann-json 2>/dev/null"),
    "git_revision": run("git", "rev-parse", "--short", "HEAD") or "no commit",
    "source_sha256": digest.hexdigest(),
    "instrumentation": "metrics observer attached in fxq_loadtest; benchmark allocation counts from a replaced global operator new",
    "microbench_repetitions": int(reps),
    "loadtest": {"trials": int(trials), "duration_s": float(duration), "warmup_s": 1, "rates": rates,
                 "sustained_s": float(sustain), "sustained_rate": 200000},
}
Path(out).write_text(json.dumps(env, indent=2) + "\n")
PY

make release >/dev/null
./build/release/fxq_bench --benchmark_repetitions="$REPS" --benchmark_report_aggregates_only=true \
    --benchmark_min_time=0.3s --benchmark_out="$OUT/microbench.json" --benchmark_out_format=json
./build/release/fxq_loadtest --rates "$RATES" --trials "$TRIALS" --duration-s "$DURATION" \
    --out "$OUT/loadtest.json"
./build/release/fxq_loadtest --rates 200000 --duration-s "$SUSTAIN" --warmup-s 5 --record-latency 0 \
    --out "$OUT/loadtest-sustained.json"
echo "results in $OUT"
