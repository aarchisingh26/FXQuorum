import argparse
import csv
import json
import math
import statistics
import sys
from collections import defaultdict
from pathlib import Path

from analyze import (GRID, TEXT, TEXT_2, AnalysisError, ratio, read_csv, read_json, read_ndjson,
                     style_axes)

MANIFEST_KEYS = ["run_id", "config_hash", "seeds", "agreement_variants", "agreement_error_bps",
                 "scenarios", "runs"]
THRESHOLD_COLUMNS = ["variant", "offset_ns", "pair", "available", "status", "agreement_centi_bps",
                     "bid", "ask"]
WINDOW_SCENARIOS = ["vol-regime", "stress-correlated", "jitter-feed"]
VARIANT_STYLE = {
    "adaptive-mean": ("#00b894", "s", "adaptive, mean of sources", 150, "mean"),
    "adaptive-z8": ("#666666", "^", "adaptive, z=8", 90, "z=8"),
    "adaptive-z2": ("#f2a600", "D", "adaptive, z=2", 70, "z=2"),
    "adaptive": ("#f47230", "o", "adaptive (z=4, median)", 55, "z=4"),
}
GOOD = "#0aac23"
CRITICAL = "#dc3c3d"
WITHHELD = "#d9d9d9"
SHADE = "#f2f2f2"


def load(root):
    manifest = read_json(root / "manifest.json")
    missing = [k for k in MANIFEST_KEYS if k not in manifest]
    if missing:
        raise AnalysisError(f"manifest.json is missing keys: {', '.join(missing)}")
    variants = manifest["agreement_variants"]
    errors = [float(x) for x in manifest["agreement_error_bps"]]
    if not variants:
        raise AnalysisError("manifest.json lists no agreement variants; run fxq_experiment "
                            "with --agreement-variants")
    runs = []
    for entry in manifest["runs"]:
        run_dir = root / entry["path"]
        study = read_json(run_dir / "agreement.json")
        for key in ("trace_id", "scenario", "seed", "rotation"):
            if study.get(key) != entry.get(key):
                raise AnalysisError(f"{run_dir}: {key} is {study.get(key)!r} but manifest says "
                                    f"{entry.get(key)!r}")
        names = [v["variant"] for v in study["variants"]]
        if names != variants:
            raise AnalysisError(f"{run_dir}: variants {names} differ from manifest {variants}")
        for v in study["variants"]:
            got = [float(e["error_threshold_bps"]) for e in v["evaluations"]]
            if got != errors:
                raise AnalysisError(f"{run_dir}: {v['variant']} evaluated at {got}, "
                                    f"manifest says {errors}")
        runs.append({"entry": entry, "dir": run_dir, "study": study})
    if not runs:
        raise AnalysisError("manifest.json lists no runs")
    return manifest, runs


def load_showcase(run):
    rows = read_csv(run["dir"] / "agreement_thresholds.csv", THRESHOLD_COLUMNS)
    truth = {}
    for t in read_ndjson(run["dir"] / "truth.ndjson"):
        truth[(int(t["offset_ns"]), t["pair"])] = float(t["reference_mid_ticks"])
    samples = defaultdict(list)
    for r in rows:
        key = (int(r["offset_ns"]), r["pair"])
        if key not in truth:
            raise AnalysisError(f"{run['dir']}: no truth at {key}")
        available = r["available"] == "1"
        error = None
        if available:
            if not r["bid"] or not r["ask"]:
                raise AnalysisError(f"{run['dir']}: available sample without prices at {key}")
            mid = (int(r["bid"]) + int(r["ask"])) / 2.0
            error = 10_000.0 * abs(mid - truth[key]) / truth[key]
        samples[r["variant"]].append({
            "offset_ms": int(r["offset_ns"]) / 1e6, "pair": r["pair"], "available": available,
            "threshold_bps": int(r["agreement_centi_bps"]) / 100.0, "error_bps": error})
    return samples, truth


def cross_check(run, samples):
    for v in run["study"]["variants"]:
        rows = samples.get(v["variant"])
        if not rows:
            raise AnalysisError(f"{run['dir']}: no samples for {v['variant']}")
        for e in v["evaluations"]:
            w = e["whole_run"]
            bps = float(e["error_threshold_bps"])
            mine = (len(rows), sum(r["available"] for r in rows),
                    sum(1 for r in rows if r["available"] and r["error_bps"] > bps))
            theirs = (w["eligible_samples"], w["available_samples"],
                      w["violations"]["error_over_threshold"])
            if mine != theirs:
                raise AnalysisError(f"{run['dir']}: {v['variant']} at {bps} bps: samples give "
                                    f"{mine}, C++ evaluator gives {theirs}")


def empty_cell():
    return {"eligible": 0, "available": 0, "healthy_eligible": 0, "healthy_available": 0,
            "bad": defaultdict(int), "runs": 0}


def aggregate(manifest, runs):
    cells = defaultdict(empty_cell)
    windows = defaultdict(lambda: {"eligible": 0, "available": 0, "bad": defaultdict(int),
                                   "threshold_medians": []})
    for run in runs:
        scenario = run["study"]["scenario"]
        for v in run["study"]["variants"]:
            for scope in (scenario, "all"):
                c = cells[(scope, v["variant"])]
                first = v["evaluations"][0]
                c["eligible"] += first["whole_run"]["eligible_samples"]
                c["available"] += first["whole_run"]["available_samples"]
                c["healthy_eligible"] += first["healthy_windows"]["eligible_samples"]
                c["healthy_available"] += first["healthy_windows"]["available_samples"]
                c["runs"] += 1
                for e in v["evaluations"]:
                    c["bad"][float(e["error_threshold_bps"])] += \
                        e["whole_run"]["bad_available_samples"]
            if scenario not in WINDOW_SCENARIOS:
                continue
            thresholds = {w["label"]: w["threshold_bps"] for w in v["window_thresholds"]}
            for e in v["evaluations"]:
                bps = float(e["error_threshold_bps"])
                for w in e["fault_windows"]:
                    cell = windows[(scenario, w["label"], v["variant"])]
                    if bps == float(manifest["agreement_error_bps"][0]):
                        cell["eligible"] += w["samples"]["eligible_samples"]
                        cell["available"] += w["samples"]["available_samples"]
                        t = thresholds.get(w["label"])
                        if t:
                            cell["threshold_medians"].append(t["median"])
                    cell["bad"][bps] += w["samples"]["bad_available_samples"]
    errors = [float(x) for x in manifest["agreement_error_bps"]]
    rows = []
    for (scope, variant), c in sorted(cells.items()):
        row = {"scenario": scope, "variant": variant, "runs": c["runs"],
               "eligible_samples": c["eligible"], "available_samples": c["available"],
               "availability": ratio(c["available"], c["eligible"]),
               "healthy_eligible_samples": c["healthy_eligible"],
               "false_withdrawal_rate": None if c["healthy_eligible"] == 0
               else 1 - c["healthy_available"] / c["healthy_eligible"]}
        for bps in errors:
            row[f"bad_samples_{bps:g}bps"] = c["bad"][bps]
            row[f"bad_rate_{bps:g}bps"] = ratio(c["bad"][bps], c["available"])
            row[f"unsafe_fraction_{bps:g}bps"] = ratio(c["bad"][bps], c["eligible"])
        rows.append(row)
    window_rows = []
    for (scenario, label, variant), c in sorted(windows.items()):
        row = {"scenario": scenario, "window": label, "variant": variant,
               "eligible_samples": c["eligible"], "availability": ratio(c["available"],
                                                                         c["eligible"]),
               "threshold_bps_median": statistics.median(c["threshold_medians"])
               if c["threshold_medians"] else None}
        for bps in errors:
            row[f"bad_rate_{bps:g}bps"] = ratio(c["bad"][bps], c["available"])
        window_rows.append(row)
    return rows, window_rows


def write_csv(path, rows):
    if not rows:
        return
    with path.open("w", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=list(rows[0].keys()), lineterminator="\n")
        writer.writeheader()
        for r in rows:
            writer.writerow({k: "" if v is None else (f"{v:.6f}" if isinstance(v, float) else v)
                             for k, v in r.items()})


def pct(v, digits=1):
    return "n/a" if v is None else f"{100 * v:.{digits}f}%"


def realized_vol(truth, pair, window_ms=500):
    points = sorted((ns / 1e6, mid) for (ns, p), mid in truth.items() if p == pair)
    returns = [(t1, math.log(m1 / m0)) for (_, m0), (t1, m1) in zip(points, points[1:])]
    out = []
    span = int(window_ms / 10)
    acc = 0.0
    for i, (t, r) in enumerate(returns):
        acc += r * r
        if i >= span:
            acc -= returns[i - span][1] ** 2
        if i >= span - 1:
            out.append((t, 10_000.0 * math.sqrt(max(acc, 0.0) / (span * 0.01))))
    return out


def regime_bands(manifest_faults):
    return [(f["start_ms"], f["end_ms"], f["label"], f["kind"]) for f in manifest_faults
            if f["kind"] in ("volatility_regime", "disconnect")]


def plot_timeline(path, run, samples, truth, error_bps):
    import matplotlib.pyplot as plt

    pair = samples["adaptive"][0]["pair"]
    trace_manifest = read_json(run["dir"] / "manifest.json")
    bands = regime_bands(trace_manifest["expected_fault_windows"])
    duration = trace_manifest["duration_ms"]
    strips = ["static-3", "static-10", "adaptive"]

    fig = plt.figure(figsize=(10, 6.4), facecolor="white")
    grid = fig.add_gridspec(3, 1, height_ratios=[1.0, 1.5, 1.1], hspace=0.42)
    ax_vol = fig.add_subplot(grid[0])
    ax_thr = fig.add_subplot(grid[1], sharex=ax_vol)
    ax_av = fig.add_subplot(grid[2], sharex=ax_vol)

    for ax in (ax_vol, ax_thr):
        style_axes(ax)
        for start, end, label, kind in bands:
            if kind == "volatility_regime":
                ax.axvspan(start / 1000, end / 1000, color=SHADE, zorder=0, linewidth=0)
    vol = realized_vol(truth, pair)
    ax_vol.plot([t / 1000 for t, _ in vol], [v for _, v in vol], color=TEXT, linewidth=1.6)
    ax_vol.set_yscale("log")
    ax_vol.set_ylabel("bps / √s", color=TEXT_2, fontsize=8)
    ax_vol.set_title("Realized volatility of the true price (0.5 s window)", loc="left",
                     fontsize=9, color=TEXT)
    for start, end, label, kind in bands:
        if kind == "volatility_regime":
            ax_vol.text((start + end) / 2000, 0.06, label, transform=ax_vol.get_xaxis_transform(),
                        ha="center", va="bottom", fontsize=8, color=TEXT_2)

    adaptive = [r for r in samples["adaptive"]]
    ax_thr.plot([r["offset_ms"] / 1000 for r in adaptive], [r["threshold_bps"] for r in adaptive],
                color=VARIANT_STYLE["adaptive"][0], linewidth=2, drawstyle="steps-post")
    ax_thr.text(22.4, 8.3, "stays wide after the shock\n(2 s half-life)", fontsize=8,
                color=TEXT_2, va="top")
    for value, name in ((3, "static 3 bps"), (10, "static 10 bps")):
        ax_thr.axhline(value, color=TEXT_2, linewidth=1, linestyle=(0, (4, 3)))
        ax_thr.text(duration / 1000, value, f" {name}", va="center", ha="left", fontsize=8,
                    color=TEXT_2)
    ax_thr.text(0.6, 2.2, "adaptive threshold", color=TEXT, fontsize=8)
    ax_thr.set_ylim(0, 11)
    ax_thr.set_ylabel("agreement threshold, bps", color=TEXT_2, fontsize=8)
    ax_thr.set_title("Threshold used by each quorum decision (only past quotes feed it)",
                     loc="left", fontsize=9, color=TEXT)

    ax_av.set_facecolor("white")
    for side in ("top", "right", "left"):
        ax_av.spines[side].set_visible(False)
    ax_av.spines["bottom"].set_color(GRID)
    ax_av.tick_params(colors=TEXT_2, labelsize=8)
    for i, name in enumerate(strips):
        y = len(strips) - 1 - i
        for r in samples[name]:
            if not r["available"]:
                color = WITHHELD
            elif r["error_bps"] > error_bps:
                color = CRITICAL
            else:
                color = GOOD
            ax_av.broken_barh([(r["offset_ms"] / 1000, 0.0101)], (y - 0.36, 0.72),
                              facecolors=color, linewidth=0)
    for start, end, label, kind in bands:
        if kind == "disconnect":
            ax_av.plot([start / 1000, end / 1000], [-0.75, -0.75], color=TEXT_2, linewidth=2,
                       solid_capstyle="butt")
            ax_av.text((start + end) / 2000, -1.15, "feed-c down", ha="center", va="top",
                       fontsize=7, color=TEXT_2)
    ax_av.set_yticks(range(len(strips)))
    ax_av.set_yticklabels(list(reversed(strips)), fontsize=8, color=TEXT)
    ax_av.set_ylim(-1.6, len(strips) - 0.4)
    ax_av.set_xlim(0, duration / 1000)
    ax_av.set_xlabel("seconds", color=TEXT_2, fontsize=8)
    ax_av.set_title(f"Published and within {error_bps:g} bps of truth (green), published but "
                    f"further (red), withheld (grey)", loc="left", fontsize=9, color=TEXT)
    plt.setp(ax_vol.get_xticklabels(), visible=False)
    plt.setp(ax_thr.get_xticklabels(), visible=False)
    fig.suptitle(f"vol-regime, {pair}, seed {run['study']['seed']}", x=0.125, ha="left",
                 fontsize=11, color=TEXT)
    fig.savefig(path, dpi=150, bbox_inches="tight")
    plt.close(fig)


def plot_frontier(path, rows, panels):
    import matplotlib.pyplot as plt
    from matplotlib.lines import Line2D

    by = {(r["scenario"], r["variant"]): r for r in rows}
    fig, axes = plt.subplots(1, len(panels), figsize=(4.0 * len(panels), 3.9), facecolor="white")
    for ax, (scenario, bps, title) in zip(axes, panels):
        style_axes(ax)
        statics = sorted((int(v.split("-")[1]), r) for (s, v), r in by.items()
                         if s == scenario and v.startswith("static-"))
        xs = [100 * r["availability"] for _, r in statics]
        ys = [100 * r[f"bad_rate_{bps:g}bps"] for _, r in statics]
        ax.plot(xs, ys, color="#257de0", linewidth=2, zorder=2)
        static_groups = defaultdict(list)
        for (value, _), x, y in zip(statics, xs, ys):
            static_groups[(round(x, 1), round(y, 1))].append(value)
        for (x, y), values in static_groups.items():
            ax.scatter([x], [y], s=64, color="#257de0", edgecolor="white", linewidth=2, zorder=3)
            ax.annotate(", ".join(str(v) for v in values), (x, y), textcoords="offset points",
                        xytext=(-6, 6), fontsize=8, color=TEXT, ha="right", va="bottom")
        adaptive_groups = defaultdict(list)
        for name, (color, marker, _, size, short) in VARIANT_STYLE.items():
            r = by.get((scenario, name))
            if r is None:
                continue
            x, y = 100 * r["availability"], 100 * r[f"bad_rate_{bps:g}bps"]
            ax.scatter([x], [y], s=size, color=color, marker=marker, edgecolor="white",
                       linewidth=1.5, zorder=4)
            adaptive_groups[(round(x, 1), round(y, 1))].append(short)
        for (x, y), names in adaptive_groups.items():
            ax.annotate(" / ".join(sorted(names)), (x, y), textcoords="offset points",
                        xytext=(9, 0), fontsize=7.5, color=TEXT_2, ha="left", va="center")
        ax.set_title(title, loc="left", fontsize=9, color=TEXT)
        ax.set_xlabel("availability, % of samples", color=TEXT_2, fontsize=8)
        ax.set_ylabel(f"published > {bps:g} bps from truth, %", color=TEXT_2, fontsize=8)
    handles = [Line2D([0], [0], color="#257de0", marker="o", markersize=7, linewidth=2,
                      markeredgecolor="white", label="static threshold (bps labelled)")]
    handles += [Line2D([0], [0], color=c, marker=m, linestyle="", markersize=8,
                       markeredgecolor="white", label=label)
                for c, m, label, _, _ in reversed(VARIANT_STYLE.values())]
    fig.legend(handles=handles, loc="lower center", ncol=5, frameon=False, fontsize=8,
               labelcolor=TEXT, bbox_to_anchor=(0.5, -0.06))
    fig.suptitle("Availability against integrity, pooled over seeds and fault rotations", x=0.07,
                 ha="left", fontsize=11, color=TEXT)
    fig.tight_layout(rect=(0, 0.04, 1, 1))
    fig.savefig(path, dpi=150, bbox_inches="tight")
    plt.close(fig)


def write_readme(path, manifest, rows, window_rows, checked):
    errors = [float(x) for x in manifest["agreement_error_bps"]]
    variants = manifest["agreement_variants"]
    by = {(r["scenario"], r["variant"]): r for r in rows}
    lines = [f"# Agreement threshold study: {manifest['run_id']}", "",
             "Generated by `python/analyze_agreement.py` from `fxq_experiment "
             "--agreement-variants`. Every variant is strict quorum on the same traces; only the "
             "agreement threshold differs.", "",
             f"- Seeds: {manifest['seeds'][0]}-{manifest['seeds'][-1]}; fault rotations as in the "
             "policy comparison; config hash of the base config "
             f"`{manifest['config_hash']}`.",
             f"- Integrity is reported at {', '.join(f'{e:g}' for e in errors)} bps from the "
             "simulator's latent price.",
             f"- Python recomputed eligible, published and over-threshold counts from raw samples "
             f"and truth for {checked} runs; all match the C++ evaluator exactly.", "",
             "## Whole run, by scenario", "",
             "Cells: availability / published beyond "
             f"{errors[-1]:g} bps / published beyond {errors[0]:g} bps.", "",
             "| scenario | " + " | ".join(variants) + " |",
             "|---|" + "---|" * len(variants)]
    for scenario in sorted({r["scenario"] for r in rows}, key=lambda s: (s != "all", s)):
        cells = []
        for v in variants:
            r = by[(scenario, v)]
            cells.append(f"{pct(r['availability'])} / {pct(r[f'bad_rate_{errors[-1]:g}bps'])} / "
                         f"{pct(r[f'bad_rate_{errors[0]:g}bps'])}")
        lines.append(f"| {scenario} | " + " | ".join(cells) + " |")
    lines += ["", "## False withdrawal in healthy windows (no source fault, all scenarios)", "",
              "| variant | withheld |", "|---|---|"]
    for v in variants:
        lines.append(f"| {v} | {pct(by[('all', v)]['false_withdrawal_rate'], 3)} |")
    for scenario in WINDOW_SCENARIOS:
        wrows = [w for w in window_rows if w["scenario"] == scenario]
        if not wrows:
            continue
        lines += ["", f"## {scenario}, by window", "",
                  "Cells: availability / beyond "
                  f"{errors[-1]:g} bps / beyond {errors[0]:g} bps / median threshold.", "",
                  "| window | " + " | ".join(variants) + " |", "|---|" + "---|" * len(variants)]
        labels = list(dict.fromkeys(w["window"] for w in wrows))
        wby = {(w["window"], w["variant"]): w for w in wrows}
        for label in labels:
            cells = []
            for v in variants:
                w = wby[(label, v)]
                t = w["threshold_bps_median"]
                cells.append(f"{pct(w['availability'])} / {pct(w[f'bad_rate_{errors[-1]:g}bps'])}"
                             f" / {pct(w[f'bad_rate_{errors[0]:g}bps'])} / "
                             f"{'n/a' if t is None else f'{t:.1f}'}")
            lines.append(f"| {label} | " + " | ".join(cells) + " |")
    lines += ["", "Figures: `agreement_timeline.png`, `agreement_frontier.png`.", ""]
    path.write_text("\n".join(lines))


def analyze(root, plots=True):
    manifest, runs = load(root)
    errors = [float(x) for x in manifest["agreement_error_bps"]]
    checked = 0
    timeline = None
    for run in runs:
        if not run["entry"].get("has_samples"):
            continue
        samples, truth = load_showcase(run)
        cross_check(run, samples)
        checked += 1
        s = run["study"]
        if s["scenario"] == "vol-regime" and s["rotation"] == 0 and "adaptive" in samples:
            timeline = (run, samples, truth)
    if checked == 0:
        raise AnalysisError("no run has agreement_thresholds.csv; cannot cross-check")
    rows, window_rows = aggregate(manifest, runs)
    write_csv(root / "agreement_comparison.csv", rows)
    write_csv(root / "agreement_windows.csv", window_rows)
    summary = {"run_id": manifest["run_id"], "variants": manifest["agreement_variants"],
               "error_threshold_bps": errors, "cross_checked_runs": checked,
               "comparison": rows, "windows": window_rows}
    (root / "agreement_summary.json").write_text(json.dumps(summary, indent=2) + "\n")
    if plots:
        import matplotlib
        matplotlib.use("Agg")
        if timeline:
            plot_timeline(root / "agreement_timeline.png", *timeline, errors[-1])
        scenarios = {r["scenario"] for r in rows}
        panels = [(s, b, t) for s, b, t in (
            ("vol-regime", errors[-1], f"vol-regime, beyond {errors[-1]:g} bps"),
            ("vol-regime", errors[0], f"vol-regime, beyond {errors[0]:g} bps"),
            ("jitter-feed", errors[0], f"jitter-feed, beyond {errors[0]:g} bps"))
            if s in scenarios]
        if panels:
            plot_frontier(root / "agreement_frontier.png", rows, panels)
    write_readme(root / "README.md", manifest, rows, window_rows, checked)
    return summary


def main(argv=None):
    parser = argparse.ArgumentParser(description="Summarize an agreement-threshold study")
    parser.add_argument("results", type=Path)
    parser.add_argument("--no-plots", action="store_true")
    args = parser.parse_args(argv)
    try:
        summary = analyze(args.results, plots=not args.no_plots)
    except AnalysisError as e:
        print(f"analyze_agreement: error: {e}", file=sys.stderr)
        return 1
    print(f"analyzed {len(summary['comparison'])} scenario/variant cells, cross-checked "
          f"{summary['cross_checked_runs']} runs, wrote {args.results}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
