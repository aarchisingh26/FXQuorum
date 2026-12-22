# FXQuorum

FXQuorum keeps indicative FX prices honest when the market-data feeds behind them go bad. It takes three simulated feeds and publishes a spot price only when at least two fresh, valid sources agree, then prices covered-interest-parity forwards from that spot. When there isn't enough agreement it withdraws the price instead of serving a stale one.

It is a learning and research project in C++20, not production trading software. Every quote and rate comes from a simulator in this repo. It connects to no broker, sends no orders, needs no credentials and uses no paid data. The wire format is a small JSON schema of its own, not FIX, and the quorum is a crash/staleness filter, not Byzantine fault tolerance.

## Architecture

```mermaid
flowchart LR
    subgraph feeds [Simulated feeds]
        A[feed-a] & B[feed-b] & C[feed-c]
        R[rate snapshots]
    end
    A & B & C & R --> D[decode + validate<br/>feed threads]
    D -->|bounded queue 4096<br/>refuse when full| E
    subgraph E [Engine thread, single writer]
        T[provider state<br/>session, sequence, freshness] --> Q[strict quorum<br/>largest agreeing group of 2+]
        Q --> F[CIP forwards<br/>exact rationals]
    end
    E -->|immutable snapshot| S[(snapshot store)]
    S --> H[HTTP API, read only<br/>expiry checked at read]
    S --> V[SSE stream]
    E --> M[Prometheus metrics<br/>JSON audit log]
```

- **One writer.** All state changes happen on one engine thread fed by a bounded queue. The engine publishes an immutable snapshot by swapping a `shared_ptr` under a brief lock. Readers copy that pointer and then read without locks, so slow readers never hold the engine up. A full queue refuses new events and counts them; it never blocks a feed.
- **Exact arithmetic.** Prices are int64 ticks. Forward points use `boost::multiprecision` rationals and round once, with an independent Python oracle checked against 234 golden cases.
- **Freshness is enforced twice.** The engine re-evaluates on a 25 ms expiry tick, and the API also compares `valid_until` with the clock on every read. A snapshot that has expired between ticks is served as unavailable (`SNAPSHOT_EXPIRED`), never as a price.

## Quorum policy

Each pair has three sources. A source is a candidate only if its session is active, its sequence numbers are contiguous since a recovery of 3 valid quotes, its quote is fresh (under 300 ms by source time and 250 ms since receipt) and the quote passes price and spread checks.

| Fresh candidates that agree within 3 bps | Status | Price |
|---|---|---|
| all 3 | `HEALTHY` | median |
| exactly 2 | `DEGRADED` | mean of the two |
| two different pairs tie, no group of 3 | `UNAVAILABLE` (`AMBIGUOUS_QUORUM`) | none, no arbitrary pick |
| fewer than 2 | `UNAVAILABLE` (`INSUFFICIENT_CANDIDATES`) | none |

A quote's `valid_until` is the earliest expiry among its contributors. Forwards are withdrawn on their own when rates go stale, without touching spot.

## Quickstart

Prerequisites: CMake 3.25+, Ninja, a C++20 compiler with `std::jthread` (tested with clang 18 on Ubuntu 24.04 and Homebrew clang 23 on macOS), Boost 1.83+, nlohmann-json, GoogleTest, prometheus-cpp (core), Python 3.11+. Google Benchmark is needed only for `make release`. On macOS, `brew install llvm cmake ninja boost nlohmann-json googletest google-benchmark prometheus-cpp`; the Makefile picks Homebrew clang, because Apple clang lacks `std::jthread`.

```sh
make test          # debug build + 176 tests
make demo          # starts the service for 20 s and queries it with curl
make run           # service on 127.0.0.1:8080 with live simulated feeds
```

Or with Docker only, the service with Prometheus and Grafana:

```sh
docker compose up -d --build --wait
open http://127.0.0.1:3000      # Grafana dashboard, anonymous read-only
docker compose down
```

Compose runs the service with `--chaos`, a 240 s loop that freezes feed-c at 30 s, disconnects b and c from 80 s to about 115 s, and freezes rates from 150 s, so the dashboard shows real degradations and withdrawals. All ports bind to 127.0.0.1, the service runs as a non-root user in a read-only container, and Grafana has no login (anonymous viewers, login form disabled).

## API

All endpoints are `GET` only; anything else returns 405.

| Path | |
|---|---|
| `/v1/pairs` | pairs and current status |
| `/v1/quotes/{BASE}/{QUOTE}` | spot snapshot, including the agreement threshold used |
| `/v1/forwards/{BASE}/{QUOTE}?days=N` | theoretical forward, N in 1..365 |
| `/v1/providers` | per source and pair: state, reason, sequence, age |
| `/v1/events` | server-sent events: full snapshot on connect, then changes |
| `/healthz`, `/readyz` | engine heartbeat, readiness |
| `/metrics` | Prometheus |

```sh
$ curl -s 127.0.0.1:8080/v1/quotes/EUR/USD
{"schema_version":1,"instrument":"EUR/USD","pricing_type":"indicative_spot","status":"HEALTHY",
 "available":true,"bid":"1.08488","ask":"1.08494","mid":"1.08491","spread_bps":0.553,
 "version":1503,"valid_until":"...","quorum_size":3,"contributors":[...],"excluded":[...]}
```

A pair that is `UNAVAILABLE` still returns 200 with `"available":false`, null prices and a reason code. Clients should stop trusting a price at its `valid_until`, even if no newer event has arrived.

## Fault scenarios

`configs/scenarios/` holds 15 deterministic scenarios. Any of them can be generated and replayed:

```sh
make replay SCENARIO=frozen-feed SEED=42
```

| Scenario | Injected fault | Strict quorum |
|---|---|---|
| healthy | none | HEALTHY |
| frozen-feed | one feed stops updating | that feed ages out, DEGRADED on the other two |
| outlier-feed | one feed 20 bps off | outlier excluded, DEGRADED |
| dual-failure | two feeds disconnect | UNAVAILABLE until 3 valid quotes after reconnect |
| ambiguous-quorum | two feeds off in opposite directions | UNAVAILABLE, ambiguous |
| sequence-faults | gaps and duplicates | source dropped, then recovers |
| correlated-fault | two feeds wrong by the same 30 bps | **publishes the wrong price** (known limitation) |
| rate-expiry | rate snapshots stop | forwards withdrawn, spot unaffected |
| volatile-move | real 8 bps jump | brief disruption while feeds catch up |
| load-stall | ingestion stalls | withdraws, never serves expired prices |
| mixed-faults | all of the above on 3 pairs, 60 s | |
| graded-disagreement | widening disagreement with one feed down | threshold sweep |
| vol-regime | 10× and 40× volatility windows, feed-c drops out, 8 bps outlier | threshold study |
| stress-correlated | two feeds share a 12 bps error, in a shock and in calm | publishes the wrong price |
| jitter-feed | one feed alternates ±6 bps every quote | jittering feed excluded |

## Experiments

`make experiment` replays the same traces under four policies:
- a deliberately naive single feed
- a validated single feed
- strict quorum
- priority failover

It covers the 12 original scenarios × 10 seeds (the three extension scenarios are used by the agreement study below), with each source-specific fault rotated across all three feeds so the single-feed baselines aren't favoured: 280 runs and about 1.4 million samples per policy. A published sample counts as bad if it is more than 5 bps from the simulator's latent price, past its contributor expiry, crossed, or breaks the policy's own lineage rule. Python recomputes the counts from raw samples and must match the C++ evaluator exactly.

![availability and integrity by scenario and policy](docs/figures/integrity_vs_availability.png)

What the runs show:
- **Isolated outlier.** Strict quorum published 0 bad samples, against 3,000 (10.5%) for each single-source policy.
- **Two sources down.** Quorum dropped to 67% availability while failover stayed at 100% with nothing bad, because the remaining feed was honest. Requiring agreement cost a third of the run and protected against nothing.
- **Ambiguous disagreement.** Quorum withheld 31.5% of samples that the other policies served correctly.
- **Correlated fault.** Quorum's worst case: 31.5% of what it published was wrong, against 21% for single-feed policies. Agreement cannot detect a majority that is wrong together. That needs an independent reference.
- **Threshold.** The 3 bps agreement threshold is conservative on this generator: up to 10 bps buys availability at no integrity cost, and bad prices start at 15 bps.

![availability timeline when feed-a is faulted](docs/figures/availability_timeline.png)
![price error exceedance](docs/figures/price_error_distribution.png)

These are results on a toy GBM generator with chosen fault sizes. They show how the policies behave on these faults and say nothing about real market rates.

## Replay page

`site/` is a static page that plays back recorded engine output. You see the four policies side by side, each feed's price and why it was included or excluded, quote expiry, the 90-day forward and a running score against the true price. `fxq_webexport` produces its data by replaying seeded traces through the same engine; the browser only plays the result back. It is not live and not real market data.

```sh
make web-serve    # regenerate site/data and serve on 127.0.0.1:8000
```

It is plain HTML, CSS and JavaScript with no build step, so any static host works. On Vercel, import the repo and set the root directory to `site`.

## Extension: volatility-aware agreement threshold

An optional mode (`--agreement adaptive`, or `"agreement": {"mode": "adaptive"}` in the config) replaces the fixed 3 bps agreement threshold with one that follows observed volatility:
- Each source's EWMA return variance is estimated from its own past quotes.
- The pair uses the lower median across sources, so one noisy feed can't widen it.
- The threshold is clamp(4σ√100 ms, 1 bps, 10 bps).
- The engine updates the estimate only after each decision, so no decision sees later data. A prefix-replay test and a mutation test enforce this.

`make agreement` compares it with static 1-10 bps on all scenarios, plus three new ones: volatility regimes, a correlated fault during a shock, and a feed that jitters to inflate its own volatility. Everything (estimator constants, hypotheses, scenarios) was fixed before the first run.

![adaptive threshold through calm, busy and shock regimes](docs/figures/agreement_timeline.png)

What the study found:
- **Calm markets:** the threshold sits at 1 bps and rejects an 8 bps outlier that a static 10 bps threshold publishes.
- **Moderately volatile, healthy markets:** it withdraws 0.027% of samples, against 0.207% for static 3 bps.
- **Robustness:** a jittering feed cannot widen it. The mean-of-sources ablation is fooled and publishes 21% of prices more than 2 bps off.
- **News shock (40× volatility):** it widens to the cap and behaves exactly like static 10 bps. Availability rises from 54% to 95%, but every feed lags the true price, so unsafe output rises from 7.7% to 20.5% of samples. Feed disagreement during a shock is a real signal that the price is uncertain, and widening the threshold throws it away.
- **Overall:** at equal availability a fixed 7-10 bps threshold did as well or better, so adaptive stays opt-in and static 3 bps stays the default.

![availability against integrity for static and adaptive thresholds](docs/figures/agreement_frontier.png)

## Performance

Measured on an Apple M2 Pro (12 cores, 16 GB, macOS, Homebrew clang 23, `-O3`). Reproduce with `make bench`; each run records the machine, compiler and a hash of the source.

| | |
|---|---|
| Engine, one quote with metrics attached | 1.02 µs median, 14 allocations |
| Strict quorum evaluation | 83-93 ns |
| Exact forward price | 181 ns |
| Live pipeline saturation, 3 producer threads into one engine | about 1.04M quote events/s |
| Exact processing p99 | 1.3-1.9 µs at 200k-800k/s, 14 µs at 1k/s, when the thread wakes cold |
| Overload | queue fills, excess refused and counted, wait levels off near 4 ms, accepted quotes stay fresh |
| 2 minutes at 200k/s | 24M events, heap flat at 0.14 MB |

Two profile-guided changes (caching forward prices when their inputs don't change, and caching Prometheus counter handles) halved per-quote engine time. All 280 experiment runs were byte-identical before and after. The load test excludes JSON decoding (1.9 µs per frame, on feed threads) and HTTP; no separate-process HTTP load test was run.

## Development

```sh
make fmt-check lint        # clang-format, clang-tidy
make sanitize race         # full suite under ASan+UBSan, then TSan
make verify-python         # Python oracle tests, golden fixture check
make monitoring-check      # promtool on alert rules, dashboard generator diff (needs docker)
make acceptance            # everything above plus live, replay and compose checks
```

`make acceptance` (`scripts/acceptance.sh`) runs the full acceptance matrix and exits nonzero if any check fails. `FAST=1` skips the sanitizer suites, and `COMPOSE=0` skips Docker. CI (`.github/workflows/ci.yml`) runs format, lint, debug tests, ASan+UBSan, TSan, the Python oracle, deterministic replay checks and the container build on Ubuntu with clang 18.

Layout: `include/` and `src/` (engine, pricing, quorum, API, telemetry, simulation, experiments), `apps/` (service, simulator, replay, experiment, load test), `tests/`, `benchmarks/`, `python/` (oracle and analysis), `configs/`, `monitoring/`.

## Limitations

- All data is simulated, and the feed generator is far simpler than real liquidity providers.
- Agreement is not truth. A correlated majority is published as if it were correct, and the experiments show it.
- Forwards are theoretical CIP prices from flat simple rates on ACT/365F, ignoring spot value dates, holiday calendars, discount curves and cross-currency basis.
- One process, one engine thread, no persistence, no high availability, no authentication. The API is meant for loopback use only.
- Benchmarks come from one laptop; the latency figures are in-process, not over the network.
