import csv
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

import analyze

ROOT = Path(__file__).resolve().parents[2]
BINARY = Path(os.environ.get("FXQ_EXPERIMENT_BIN", ROOT / "build/debug/fxq_experiment"))


@pytest.fixture(scope="session")
def pristine(tmp_path_factory):
    if not BINARY.exists():
        pytest.skip(f"{BINARY} not built")
    out = tmp_path_factory.mktemp("exp") / "run"
    subprocess.run(
        [str(BINARY), "--config", str(ROOT / "configs/default.json"),
         "--scenario-dir", str(ROOT / "configs/scenarios"),
         "--scenarios", "outlier-feed,dual-failure", "--seeds", "3,4", "--rotations", "0,2",
         "--sweep", "3,10", "--run-id", "pytest", "--out", str(out), "--jobs", "2"],
        check=True, capture_output=True)
    return out


@pytest.fixture
def results(pristine, tmp_path):
    copy = tmp_path / "run"
    shutil.copytree(pristine, copy)
    return copy


def showcase_dir(root):
    manifest = json.loads((root / "manifest.json").read_text())
    entry = next(r for r in manifest["runs"] if r["has_samples"])
    return root / entry["path"]


def test_full_analysis_cross_checks_and_writes_reports(results):
    summary = analyze.analyze(results, plots=False)
    assert summary["cross_checked_runs"] == 4
    rows = list(csv.DictReader((results / "comparison.csv").open()))
    assert len(rows) == 2 * 4
    strict = {r["scenario"]: r for r in rows if r["policy"] == "strict_quorum_v1"}
    assert float(strict["outlier-feed"]["bad_quote_rate_given_available"]) == 0.0
    assert int(strict["dual-failure"]["eligible_samples"]) > int(strict["dual-failure"]["available_samples"])
    naive = next(r for r in rows if r["policy"] == "naive_single_feed_v1" and r["scenario"] == "outlier-feed")
    assert int(naive["bad_available_samples"]) > 0
    for r in rows:
        assert int(r["runs"]) == 4
        assert int(r["eligible_samples"]) == int(r["available_samples"]) + round(
            float(r["withheld_fraction"]) * int(r["eligible_samples"]))
    readme = (results / "README.md").read_text()
    assert readme.startswith("# Experiment `pytest`")
    assert "`n/a` means the denominator was zero" in readme


def test_plots_are_written(results):
    analyze.analyze(results, plots=True)
    for name in ("availability_timeline.png", "price_error_distribution.png",
                 "integrity_vs_availability.png"):
        assert (results / name).stat().st_size > 10_000


def test_missing_column_fails_clearly(results):
    path = showcase_dir(results) / "policy_samples.csv"
    lines = path.read_text().splitlines()
    header = lines[0].split(",")
    keep = [i for i, c in enumerate(header) if c != "valid_until_ns"]
    path.write_text("\n".join(",".join(l.split(",")[i] for i in keep) for l in lines) + "\n")
    with pytest.raises(analyze.AnalysisError, match="missing columns: valid_until_ns"):
        analyze.analyze(results, plots=False)


def test_empty_samples_fail_clearly(results):
    path = showcase_dir(results) / "policy_samples.csv"
    path.write_text(path.read_text().splitlines()[0] + "\n")
    with pytest.raises(analyze.AnalysisError, match="no data rows"):
        analyze.analyze(results, plots=False)


def test_missing_file_fails_clearly(results):
    (showcase_dir(results) / "truth.ndjson").unlink()
    with pytest.raises(analyze.AnalysisError, match="missing file: .*truth.ndjson"):
        analyze.analyze(results, plots=False)


def test_mismatched_trace_id_fails(results):
    manifest = json.loads((results / "manifest.json").read_text())
    manifest["runs"][0]["trace_id"] = "someone-else"
    (results / "manifest.json").write_text(json.dumps(manifest))
    with pytest.raises(analyze.AnalysisError, match="trace_id"):
        analyze.analyze(results, plots=False)


def test_trace_manifest_mismatch_fails(results):
    path = showcase_dir(results) / "manifest.json"
    trace = json.loads(path.read_text())
    trace["trace_id"] = "other-trace"
    path.write_text(json.dumps(trace))
    with pytest.raises(analyze.AnalysisError, match="does not match metrics id"):
        analyze.analyze(results, plots=False)


def test_tampered_engine_counts_fail_cross_check(results):
    path = showcase_dir(results) / "aggregate_metrics.json"
    metrics = json.loads(path.read_text())
    metrics["policies"][2]["whole_run"]["bad_available_samples"] += 1
    path.write_text(json.dumps(metrics))
    with pytest.raises(analyze.AnalysisError, match="recomputed"):
        analyze.analyze(results, plots=False)


def test_zero_denominators_are_none_not_zero():
    assert analyze.ratio(0, 0) is None
    assert analyze.ratio(0, 5) == 0.0
    assert analyze.spread([None, None]) == {"median": None, "min": None, "max": None, "runs": 0}


def test_cli_reports_errors_with_exit_code(tmp_path, capsys):
    assert analyze.main([str(tmp_path)]) == 1
    assert "missing file" in capsys.readouterr().err
