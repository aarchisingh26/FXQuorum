import argparse
import csv
import json
import statistics
import sys
from collections import defaultdict
from pathlib import Path

SAMPLE_COLUMNS = [
    "policy", "offset_ns", "pair", "status", "reason", "available", "expired_view", "bid", "ask",
    "mid_ticks_x2", "valid_until_ns", "version", "contrib_a", "contrib_b", "contrib_c",
]
MANIFEST_KEYS = [
    "run_id", "config_hash", "policies", "seeds", "error_threshold_bps", "agreement_sweep_bps",
    "scenarios", "runs",
]
POLICY_LABELS = {
    "naive_single_feed_v1": "Naive single feed",
    "validated_single_feed_v1": "Validated single feed",
    "strict_quorum_v1": "Strict quorum",
    "optional_priority_failover_v1": "Priority failover",
}
POLICY_COLORS = {
    "naive_single_feed_v1": "#f47230",
    "validated_single_feed_v1": "#00b894",
    "strict_quorum_v1": "#257de0",
    "optional_priority_failover_v1": "#f2a600",
}
TEXT = "#191919"
TEXT_2 = "#666666"
GRID = "#e6e6e6"
GOOD = "#0aac23"
CRITICAL = "#dc3c3d"
WITHHELD = "#d9d9d9"
TIMELINE_SCENARIOS = ["frozen-feed", "outlier-feed", "dual-failure", "correlated-fault"]


class AnalysisError(Exception):
    pass


def read_json(path):
    if not path.is_file():
        raise AnalysisError(f"missing file: {path}")
    text = path.read_text()
    if not text.strip():
        raise AnalysisError(f"empty file: {path}")
    try:
        return json.loads(text)
    except json.JSONDecodeError as e:
        raise AnalysisError(f"invalid JSON in {path}: {e}") from None


def read_ndjson(path):
    if not path.is_file():
        raise AnalysisError(f"missing file: {path}")
    rows = []
    with path.open() as f:
        for number, line in enumerate(f, 1):
            if line.strip():
                try:
                    rows.append(json.loads(line))
                except json.JSONDecodeError as e:
                    raise AnalysisError(f"{path}:{number}: {e}") from None
    if not rows:
        raise AnalysisError(f"empty file: {path}")
    return rows


def read_csv(path, required):
    if not path.is_file():
        raise AnalysisError(f"missing file: {path}")
    with path.open(newline="") as f:
        reader = csv.DictReader(f)
        if reader.fieldnames is None:
            raise AnalysisError(f"empty file: {path}")
        missing = [c for c in required if c not in reader.fieldnames]
        if missing:
            raise AnalysisError(f"{path} is missing columns: {', '.join(missing)}")
        rows = list(reader)
    if not rows:
        raise AnalysisError(f"no data rows in {path}")
    return rows


def ratio(num, den):
    return None if den == 0 else num / den


def load_experiment(root):
    manifest = read_json(root / "manifest.json")
    missing = [k for k in MANIFEST_KEYS if k not in manifest]
    if missing:
        raise AnalysisError(f"manifest.json is missing keys: {', '.join(missing)}")
    if not manifest["runs"]:
        raise AnalysisError("manifest.json lists no runs")
    runs = []
    for entry in manifest["runs"]:
        run_dir = root / entry["path"]
        metrics = read_json(run_dir / "aggregate_metrics.json")
        for key in ("trace_id", "scenario", "seed", "rotation"):
            if metrics.get(key) != entry.get(key):
                raise AnalysisError(
                    f"{run_dir}: {key} is {metrics.get(key)!r} but manifest says {entry.get(key)!r}")
        if metrics.get("config_hash") != manifest["config_hash"]:
            raise AnalysisError(f"{run_dir}: config hash does not match the experiment manifest")
        policies = [p["policy"] for p in metrics["policies"]]
        if policies != manifest["policies"]:
            raise AnalysisError(f"{run_dir}: policies {policies} differ from manifest")
        runs.append({"entry": entry, "dir": run_dir, "metrics": metrics})
    return manifest, runs


def lineage_ok(policy, contributors):
    n = sum(contributors)
    if policy == "strict_quorum_v1":
        return n >= 2
    if policy in ("naive_single_feed_v1", "validated_single_feed_v1"):
        return n == 1 and contributors[0] == 1
    return n == 1


def load_samples(run, threshold_bps):
    run_dir = run["dir"]
    trace_manifest = read_json(run_dir / "manifest.json")
    if trace_manifest.get("trace_id") != run["metrics"]["trace_id"]:
        raise AnalysisError(
            f"{run_dir}: trace manifest id {trace_manifest.get('trace_id')!r} does not match "
            f"metrics id {run['metrics']['trace_id']!r}")
    truth = {}
    for t in read_ndjson(run_dir / "truth.ndjson"):
        truth[(int(t["offset_ns"]), t["pair"])] = float(t["reference_mid_ticks"])
    warmup_ns = int(run["metrics"]["warmup_ms"]) * 1_000_000
    samples = []
    for r in read_csv(run_dir / "policy_samples.csv", SAMPLE_COLUMNS):
        offset = int(r["offset_ns"])
        key = (offset, r["pair"])
        if key not in truth:
            raise AnalysisError(f"{run_dir}: no truth for {r['pair']} at {offset}ns")
        s = {"policy": r["policy"], "offset_ns": offset, "pair": r["pair"],
             "available": r["available"] == "1", "eligible": offset >= warmup_ns,
             "error_bps": None, "bad": False}
        if s["available"]:
            mid = int(r["mid_ticks_x2"]) / 2.0
            ref = truth[key]
            error = 10_000.0 * abs(mid - ref) / ref
            contributors = [int(r["contrib_a"]), int(r["contrib_b"]), int(r["contrib_c"])]
            stale = offset >= int(r["valid_until_ns"])
            structural = not (r["bid"] and r["ask"]) or float(r["bid"]) <= 0 or float(r["ask"]) <= float(r["bid"])
            s["error_bps"] = error
            s["bad"] = (error > threshold_bps or stale or structural
                        or not lineage_ok(r["policy"], contributors))
        samples.append(s)
    return trace_manifest, samples


def cross_check(run, samples):
    for p in run["metrics"]["policies"]:
        rows = [s for s in samples if s["policy"] == p["policy"] and s["eligible"]]
        mine = {
            "eligible_samples": len(rows),
            "available_samples": sum(s["available"] for s in rows),
            "bad_available_samples": sum(s["bad"] for s in rows),
        }
        theirs = {k: p["whole_run"][k] for k in mine}
        if mine != theirs:
            raise AnalysisError(
                f"{run['dir']}: {p['policy']} recomputed {mine} but the engine reported {theirs}")


def spread(values):
    values = [v for v in values if v is not None]
    if not values:
        return {"median": None, "min": None, "max": None, "runs": 0}
    return {"median": statistics.median(values), "min": min(values), "max": max(values),
            "runs": len(values)}


def aggregate(manifest, runs):
    cells = defaultdict(list)
    for run in runs:
        for p in run["metrics"]["policies"]:
            cells[(run["metrics"]["scenario"], p["policy"])].append((run, p))
    out = []
    for scenario in sorted({s for s, _ in cells}):
        for policy in manifest["policies"]:
            items = cells.get((scenario, policy), [])
            whole = [p["whole_run"] for _, p in items]
            healthy = [p["healthy_windows"] for _, p in items]
            eligible = sum(w["eligible_samples"] for w in whole)
            available = sum(w["available_samples"] for w in whole)
            bad = sum(w["bad_available_samples"] for w in whole)
            h_eligible = sum(h["eligible_samples"] for h in healthy)
            h_unavailable = sum(h["unavailable_samples"] for h in healthy)
            violations = defaultdict(int)
            for w in whole:
                for k, v in w["violations"].items():
                    violations[k] += v
            windows = [w for _, p in items for w in p["fault_windows"]]
            disrupted = [w for w in windows if w["disrupted"]]
            recovered = [w["recovery_ms"] for w in disrupted if w["recovery_ms"] is not None]
            out.append({
                "scenario": scenario,
                "policy": policy,
                "runs": len(items),
                "rotations": sorted({r["metrics"]["rotation"] for r, _ in items}),
                "eligible_samples": eligible,
                "available_samples": available,
                "bad_available_samples": bad,
                "violations": dict(violations),
                "availability": ratio(available, eligible),
                "bad_quote_rate_given_available": ratio(bad, available),
                "unsafe_output_fraction": ratio(bad, eligible),
                "withheld_fraction": ratio(eligible - available, eligible),
                "healthy_eligible_samples": h_eligible,
                "healthy_unavailable_samples": h_unavailable,
                "false_withdrawal_rate": ratio(h_unavailable, h_eligible),
                "per_run_availability": spread([w["availability"] for w in whole]),
                "per_run_bad_quote_rate_given_available":
                    spread([w["bad_quote_rate_given_available"] for w in whole]),
                "per_run_error_p99_bps":
                    spread([w["error_bps"]["p99"] if w["error_bps"] else None for w in whole]),
                "runs_with_no_available_samples":
                    sum(1 for w in whole if w["available_samples"] == 0),
                "fault_windows": len(windows),
                "disrupted_windows": len(disrupted),
                "recovered_windows": len(recovered),
                "censored_windows": sum(1 for w in disrupted if w["recovery_censored"]),
                "recovery_ms": spread(recovered),
            })
    return out


def aggregate_sweep(manifest, runs, scenario=None):
    out = []
    for bps in manifest["agreement_sweep_bps"]:
        eligible = available = bad = h_eligible = h_unavailable = 0
        for run in runs:
            if scenario is not None and run["metrics"]["scenario"] != scenario:
                continue
            for s in run["metrics"]["agreement_sweep"]:
                if s["agreement_bps"] != bps:
                    continue
                eligible += s["whole_run"]["eligible_samples"]
                available += s["whole_run"]["available_samples"]
                bad += s["whole_run"]["bad_available_samples"]
                h_eligible += s["healthy_windows"]["eligible_samples"]
                h_unavailable += s["healthy_windows"]["unavailable_samples"]
        out.append({
            "agreement_bps": bps,
            "eligible_samples": eligible,
            "available_samples": available,
            "bad_available_samples": bad,
            "availability": ratio(available, eligible),
            "bad_quote_rate_given_available": ratio(bad, available),
            "unsafe_output_fraction": ratio(bad, eligible),
            "false_withdrawal_rate": ratio(h_unavailable, h_eligible),
        })
    return out


def aggregate_outliers(manifest, runs):
    out = []
    predicting = {p["policy"] for r in runs for p in r["metrics"]["policies"]
                  if p["outlier_detection"]["true_positive"] + p["outlier_detection"]["false_positive"]}
    for policy in manifest["policies"]:
        if policy not in predicting:
            continue
        totals = defaultdict(lambda: defaultdict(int))
        for run in runs:
            for p in run["metrics"]["policies"]:
                if p["policy"] == policy:
                    for k in ("true_positive", "false_positive", "false_negative", "true_negative"):
                        totals[run["metrics"]["scenario"]][k] += p["outlier_detection"][k]
        for scenario, c in sorted(totals.items()):
            if c["true_positive"] + c["false_positive"] + c["false_negative"] == 0:
                continue
            out.append({"policy": policy, "scenario": scenario, **c,
                        "precision": ratio(c["true_positive"], c["true_positive"] + c["false_positive"]),
                        "recall": ratio(c["true_positive"], c["true_positive"] + c["false_negative"])})
    return out


def fmt(v, digits=4):
    if v is None:
        return "n/a"
    if isinstance(v, float):
        return f"{v:.{digits}f}"
    return str(v)


def write_comparison(path, rows):
    columns = [
        "scenario", "policy", "runs", "eligible_samples", "available_samples",
        "bad_available_samples", "availability", "bad_quote_rate_given_available",
        "unsafe_output_fraction", "withheld_fraction", "healthy_eligible_samples",
        "false_withdrawal_rate", "availability_run_median", "availability_run_min",
        "availability_run_max", "error_p99_bps_run_median", "disrupted_windows",
        "recovered_windows", "censored_windows", "recovery_ms_median", "recovery_ms_max",
    ]
    with path.open("w", newline="") as f:
        w = csv.writer(f)
        w.writerow(columns)
        for r in rows:
            values = {**r,
                      "availability_run_median": r["per_run_availability"]["median"],
                      "availability_run_min": r["per_run_availability"]["min"],
                      "availability_run_max": r["per_run_availability"]["max"],
                      "error_p99_bps_run_median": r["per_run_error_p99_bps"]["median"],
                      "recovery_ms_median": r["recovery_ms"]["median"],
                      "recovery_ms_max": r["recovery_ms"]["max"]}
            w.writerow(["" if values[c] is None else values[c] for c in columns])


def style_axes(ax):
    ax.set_facecolor("white")
    for side in ("top", "right"):
        ax.spines[side].set_visible(False)
    for side in ("left", "bottom"):
        ax.spines[side].set_color(GRID)
    ax.tick_params(colors=TEXT_2, labelsize=8)
    ax.grid(True, color=GRID, linewidth=0.8)
    ax.set_axisbelow(True)


def plot_timeline(path, showcase, threshold_bps):
    import matplotlib.pyplot as plt
    from matplotlib.patches import Patch

    panels = []
    for scenario in TIMELINE_SCENARIOS:
        options = sorted(k for k in showcase if k[0] == scenario)
        hits_a = [k for k in options
                  if any("feed-a" in w["sources"]
                         for w in showcase[k][0]["metrics"]["policies"][0]["fault_windows"])]
        if hits_a or options:
            panels.append((hits_a or options)[0])
    if not panels:
        raise AnalysisError("no showcase samples for the timeline scenarios")
    policies = list(POLICY_LABELS)
    fig, axes = plt.subplots(len(panels), 1, figsize=(11, 2.0 * len(panels) + 0.8), sharex=False)
    if len(panels) == 1:
        axes = [axes]
    for ax, key in zip(axes, panels):
        scenario, rotation = key
        run, samples = showcase[key]
        pair = sorted({s["pair"] for s in samples})[0]
        step = run["metrics"]["sample_interval_ms"]
        spans = defaultdict(list)
        for w in run["metrics"]["policies"][0]["fault_windows"]:
            if w["pair"] in (None, pair):
                spans[(w["start_ms"], w["end_ms"], w["label"])] += w["sources"]
        for (start, end, label), sources in spans.items():
            ax.axvspan(start / 1000, end / 1000, color="#eef3fb", zorder=0)
            ax.text((start + end) / 2000, len(policies) - 0.35,
                    f"{label} ({', '.join(sorted(set(sources)))})", ha="center", va="bottom",
                    fontsize=7.5, color=TEXT_2)
        for lane, policy in enumerate(reversed(policies)):
            rows = [s for s in samples if s["policy"] == policy and s["pair"] == pair]
            spans = {"good": [], "bad": [], "withheld": []}
            for s in rows:
                kind = "withheld" if not s["available"] else ("bad" if s["bad"] else "good")
                start = s["offset_ns"] / 1e9
                if spans[kind] and abs(spans[kind][-1][0] + spans[kind][-1][1] - start) < 1e-9:
                    spans[kind][-1] = (spans[kind][-1][0], spans[kind][-1][1] + step / 1000)
                else:
                    spans[kind].append((start, step / 1000))
            for kind, color in (("good", GOOD), ("bad", CRITICAL), ("withheld", WITHHELD)):
                ax.broken_barh(spans[kind], (lane - 0.32, 0.64), facecolors=color, linewidth=0)
        ax.set_yticks(range(len(policies)))
        ax.set_yticklabels([POLICY_LABELS[p] for p in reversed(policies)], fontsize=8, color=TEXT)
        ax.set_ylim(-0.6, len(policies) + 0.1)
        ax.set_title(f"{scenario}  ·  rotation {rotation}  ·  {pair}  ·  "
                     f"{run['metrics']['trace_id']}", loc="left", fontsize=9, color=TEXT)
        style_axes(ax)
        ax.grid(False, axis="y")
        ax.set_xlim(run["metrics"]["warmup_ms"] / 1000, run["metrics"]["duration_ms"] / 1000)
    axes[-1].set_xlabel("Virtual time (s)", fontsize=8, color=TEXT_2)
    handles = [Patch(color=GOOD, label=f"Published, within {threshold_bps:g} bps of truth and fresh"),
               Patch(color=CRITICAL, label="Published but bad (error, stale, structure or lineage)"),
               Patch(color=WITHHELD, label="Withheld"),
               Patch(color="#eef3fb", label="Injected fault window")]
    fig.legend(handles=handles, loc="lower center", ncol=4, frameon=False, fontsize=8)
    fig.suptitle("What each policy published, sample by sample (10 ms grid, seed "
                 f"{showcase[panels[0]][0]['metrics']['seed']}; the rotation shown faults feed-a, "
                 "the single-feed policies' source)", x=0.01, ha="left", fontsize=10, color=TEXT)
    fig.tight_layout(rect=(0, 0.05, 1, 0.97))
    fig.savefig(path, dpi=150)
    plt.close(fig)


def plot_error_distribution(path, showcase, threshold_bps):
    import matplotlib.pyplot as plt
    import numpy as np

    fig, ax = plt.subplots(figsize=(9, 4.8))
    floor = 1e-3
    ends = []
    for policy in POLICY_LABELS:
        errors = np.sort([max(s["error_bps"], floor) for _, samples in showcase.values()
                          for s in samples
                          if s["policy"] == policy and s["eligible"] and s["available"]])
        if errors.size == 0:
            continue
        exceed = 1.0 - np.arange(1, errors.size + 1) / errors.size
        ax.step(errors, exceed, where="post", color=POLICY_COLORS[policy], linewidth=2)
        over = float(np.mean(errors > threshold_bps))
        ends.append((policy, over, errors.size))
    ax.set_xscale("log")
    ax.set_yscale("symlog", linthresh=1e-3)
    ax.axvline(threshold_bps, color=TEXT_2, linestyle="--", linewidth=1)
    ax.text(threshold_bps * 1.08, 0.6, f"{threshold_bps:g} bps integrity threshold", fontsize=8,
            color=TEXT_2)
    ax.set_xlabel("Absolute error vs simulator truth (bps, log scale)", fontsize=8, color=TEXT_2)
    ax.set_ylabel("Fraction of published samples with larger error", fontsize=8, color=TEXT_2)
    ax.set_ylim(0, 1.05)
    style_axes(ax)
    labels = [f"{POLICY_LABELS[p]}: {over:.2%} over threshold (n={n:,})" for p, over, n in ends]
    ax.legend([plt.Line2D([], [], color=POLICY_COLORS[p], linewidth=2) for p, _, _ in ends],
              labels, frameon=False, fontsize=8, loc="lower left")
    ax.set_title("Price error of published samples, all scenarios and fault rotations (seed 1)",
                 loc="left", fontsize=10, color=TEXT)
    fig.tight_layout()
    fig.savefig(path, dpi=150)
    plt.close(fig)


def place_labels(ax, points, top):
    gap = top * 0.05
    wanted = []
    for name, x, y in points:
        wanted.append((y + top * 0.09 if y < 0.02 else y, -x, name, x, y))
    placed = []
    for ty, _, name, x, y in sorted(wanted):
        while any(abs(x - px) < 0.4 and abs(ty - pty) < gap for px, pty in placed):
            ty += gap
        placed.append((x, ty))
        moved = abs(ty - y) > 1e-12
        ax.annotate(name, (x, y), xytext=(x - 0.015, ty), textcoords="data", fontsize=7,
                    color=TEXT_2, ha="right", va="center",
                    arrowprops={"arrowstyle": "-", "color": "#bbbbbb", "lw": 0.8, "shrinkA": 0,
                                "shrinkB": 3} if moved else None)


SWEEP_SERIES = [("all", "All scenarios pooled", "#257de0"),
                ("graded-disagreement", "graded-disagreement only", "#f47230")]


def plot_integrity_vs_availability(path, rows, sweeps):
    import matplotlib.pyplot as plt
    from matplotlib.ticker import PercentFormatter

    policies = list(POLICY_LABELS)
    fig = plt.figure(figsize=(16, 8.6))
    grid = fig.add_gridspec(2, 12, height_ratios=[1.25, 1], hspace=0.45, wspace=1.2)
    top = [fig.add_subplot(grid[0, 3 * i:3 * i + 3]) for i in range(len(policies))]
    for ax in top[1:]:
        ax.sharey(top[0])
    ceiling = max((r["bad_quote_rate_given_available"] or 0) for r in rows) * 1.12
    for ax, policy in zip(top, policies):
        mine = [r for r in rows if r["policy"] == policy and r["available_samples"] > 0]
        xs = [r["availability"] for r in mine]
        ys = [r["bad_quote_rate_given_available"] for r in mine]
        ax.scatter(xs, ys, s=42, color=POLICY_COLORS[policy], edgecolors="white", linewidths=1.5,
                   zorder=3)
        place_labels(ax, [(r["scenario"], x, y) for r, x, y in zip(mine, xs, ys)
                          if y > 0.005 or x < 0.97], ceiling)
        ax.set_title(POLICY_LABELS[policy], loc="left", fontsize=9, color=TEXT)
        ax.set_xlim(0.0, 1.03)
        ax.set_ylim(-0.01, ceiling)
        ax.xaxis.set_major_formatter(PercentFormatter(1.0))
        ax.yaxis.set_major_formatter(PercentFormatter(1.0))
        ax.set_xlabel("Availability", fontsize=8, color=TEXT_2)
        style_axes(ax)
    top[0].set_ylabel("Bad quotes / published quotes", fontsize=8, color=TEXT_2)

    measures = [("availability", "Availability"),
                ("bad_quote_rate_given_available", "Bad quotes / published quotes"),
                ("false_withdrawal_rate", "False withdrawal (healthy windows)")]
    bottom = [fig.add_subplot(grid[1, 4 * i:4 * i + 4]) for i in range(len(measures))]
    for ax, (key, title) in zip(bottom, measures):
        for name, label, color in SWEEP_SERIES:
            points = [(s["agreement_bps"], s[key]) for s in sweeps.get(name, []) if s[key] is not None]
            if not points:
                continue
            ax.plot([p[0] for p in points], [p[1] for p in points], color=color, linewidth=2,
                    marker="o", markersize=7, markeredgecolor="white", markeredgewidth=1.5,
                    label=label)
        ax.set_title(f"Strict quorum sweep: {title.lower()}", loc="left", fontsize=9, color=TEXT)
        ax.set_xlabel("Agreement threshold (bps)", fontsize=8, color=TEXT_2)
        ax.set_xticks([s["agreement_bps"] for s in sweeps["all"]])
        ax.yaxis.set_major_formatter(PercentFormatter(1.0, decimals=3 if key == "false_withdrawal_rate" else 0))
        style_axes(ax)
    bottom[0].legend(frameon=False, fontsize=8, loc="lower right")
    fig.suptitle("Integrity vs availability per scenario (pooled over seeds and fault rotations), "
                 "and the effect of the agreement threshold", x=0.01, ha="left", fontsize=10,
                 color=TEXT)
    fig.savefig(path, dpi=150, bbox_inches="tight")
    plt.close(fig)


def write_readme(path, manifest, rows, sweeps, outliers, checked):
    lines = [
        f"# Experiment `{manifest['run_id']}`",
        "",
        "Generated by `python/analyze.py` from the files in this directory. All data comes from "
        "simulated feeds; no real market data was used.",
        "",
        f"- Config hash: `{manifest['config_hash']}`, generator `{manifest.get('generator_version')}`",
        f"- Seeds: {manifest['seeds']}; fault rotations: {manifest.get('fault_rotations')} "
        "(rotation r moves every injected fault from source s to source (s+r) mod 3; scenarios "
        "without source faults run once)",
        f"- Policies: {', '.join(manifest['policies'])}",
        f"- Integrity threshold: {manifest['error_threshold_bps']} bps vs simulator truth; a "
        "published sample is bad if it exceeds it, is past its contributor expiry, is "
        "structurally invalid, or breaks the policy's lineage rule (counted once)",
        f"- Warm-up excluded for every policy; healthy windows exclude fault windows plus "
        f"{manifest.get('healthy_grace_ms')} ms after each",
        f"- Engine-computed counts were recomputed from raw samples for {checked} runs and matched",
        "",
        "Ratios are pooled: sum of numerators over sum of denominators across runs. `n/a` means "
        "the denominator was zero. Recovery is measured from the end of each fault window the "
        "policy was disrupted by, to the first of 3 consecutive samples back in its target state "
        "(published, and HEALTHY for strict quorum); `n/a` there means the policy was never "
        "disrupted. Back-to-back windows include the later faults in the earlier window's recovery.",
        "",
        "## Policy comparison",
        "",
        "| scenario | policy | runs | eligible | published | bad | availability | bad / published "
        "| false withdrawal | recovery ms (median, max) | censored |",
        "|---|---|---|---|---|---|---|---|---|---|---|",
    ]
    for r in rows:
        rec = r["recovery_ms"]
        lines.append(
            f"| {r['scenario']} | {r['policy']} | {r['runs']} | {r['eligible_samples']:,} | "
            f"{r['available_samples']:,} | {r['bad_available_samples']:,} | {fmt(r['availability'])} | "
            f"{fmt(r['bad_quote_rate_given_available'])} | {fmt(r['false_withdrawal_rate'])} | "
            f"{fmt(rec['median'], 0)}, {fmt(rec['max'], 0)} | {r['censored_windows']} |")
    lines += [
        "",
        "## Agreement threshold sweep (strict quorum)",
        "",
    ]
    for scope, label, _ in SWEEP_SERIES:
        if scope not in sweeps:
            continue
        lines += [
            f"{label}:",
            "",
            "| agreement bps | eligible | published | bad | availability | bad / published | false withdrawal |",
            "|---|---|---|---|---|---|---|",
        ]
        for s in sweeps[scope]:
            lines.append(
                f"| {s['agreement_bps']} | {s['eligible_samples']:,} | {s['available_samples']:,} | "
                f"{s['bad_available_samples']:,} | {fmt(s['availability'])} | "
                f"{fmt(s['bad_quote_rate_given_available'])} | {fmt(s['false_withdrawal_rate'])} |")
        lines.append("")
    lines += [
        "## Outlier detection (source-pair samples after warm-up vs injected price offsets)",
        "",
        "Only policies that ever flag a source as an outlier are listed; the single-feed and "
        "failover baselines have no agreement step, so every labelled offset is a miss for them.",
        "",
        "| policy | scenario | TP | FP | FN | TN | precision | recall |",
        "|---|---|---|---|---|---|---|---|",
    ]
    for o in outliers:
        lines.append(
            f"| {o['policy']} | {o['scenario']} | {o['true_positive']:,} | {o['false_positive']:,} | "
            f"{o['false_negative']:,} | {o['true_negative']:,} | {fmt(o['precision'])} | "
            f"{fmt(o['recall'])} |")
    lines += [
        "",
        "## Figures",
        "",
        "- `availability_timeline.png`: published/bad/withheld per policy for four scenarios",
        "- `price_error_distribution.png`: exceedance curve of error vs truth",
        "- `integrity_vs_availability.png`: per-scenario trade-off and the agreement sweep",
        "",
    ]
    path.write_text("\n".join(lines))


def analyze(root, plots=True):
    manifest, runs = load_experiment(root)
    threshold = float(manifest["error_threshold_bps"])
    showcase = {}
    checked = 0
    for run in runs:
        if not run["entry"].get("has_samples"):
            continue
        _, samples = load_samples(run, threshold)
        cross_check(run, samples)
        checked += 1
        showcase[(run["metrics"]["scenario"], run["metrics"]["rotation"])] = (run, samples)
    if checked == 0:
        raise AnalysisError("no run has policy_samples.csv; cannot cross-check or plot")
    rows = aggregate(manifest, runs)
    sweep = aggregate_sweep(manifest, runs)
    sweeps = {"all": sweep}
    if any(r["metrics"]["scenario"] == "graded-disagreement" for r in runs):
        sweeps["graded-disagreement"] = aggregate_sweep(manifest, runs, "graded-disagreement")
    outliers = aggregate_outliers(manifest, runs)
    write_comparison(root / "comparison.csv", rows)
    summary = {"run_id": manifest["run_id"], "config_hash": manifest["config_hash"],
               "seeds": manifest["seeds"], "error_threshold_bps": threshold,
               "cross_checked_runs": checked, "comparison": rows, "agreement_sweep": sweep,
               "agreement_sweep_by_scope": sweeps, "outlier_detection": outliers}
    (root / "aggregate_metrics.json").write_text(json.dumps(summary, indent=2) + "\n")
    if plots:
        import matplotlib
        matplotlib.use("Agg")
        plot_timeline(root / "availability_timeline.png", showcase, threshold)
        plot_error_distribution(root / "price_error_distribution.png", showcase, threshold)
        plot_integrity_vs_availability(root / "integrity_vs_availability.png", rows, sweeps)
    write_readme(root / "README.md", manifest, rows, sweeps, outliers, checked)
    return summary


def main(argv=None):
    parser = argparse.ArgumentParser(description="Summarize an fxq_experiment results directory")
    parser.add_argument("results", type=Path)
    parser.add_argument("--no-plots", action="store_true")
    args = parser.parse_args(argv)
    try:
        summary = analyze(args.results, plots=not args.no_plots)
    except AnalysisError as e:
        print(f"analyze: error: {e}", file=sys.stderr)
        return 1
    print(f"analyzed {len(summary['comparison'])} scenario/policy cells, "
          f"cross-checked {summary['cross_checked_runs']} runs, wrote {args.results}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
