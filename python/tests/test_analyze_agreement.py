import csv
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

import analyze_agreement
from analyze import AnalysisError

ROOT = Path(__file__).resolve().parents[2]
BINARY = Path(os.environ.get("FXQ_EXPERIMENT_BIN", ROOT / "build/debug/fxq_experiment"))
VARIANTS = "static-3,static-10,adaptive,adaptive-mean"


@pytest.fixture(scope="session")
def pristine(tmp_path_factory):
    if not BINARY.exists():
        pytest.skip(f"{BINARY} not built")
    out = tmp_path_factory.mktemp("agreement") / "run"
    subprocess.run(
        [str(BINARY), "--config", str(ROOT / "configs/default.json"),
         "--scenario-dir", str(ROOT / "configs/scenarios"),
         "--scenarios", "vol-regime,jitter-feed", "--seeds", "2,3", "--rotations", "0",
         "--sweep", "3", "--agreement-variants", VARIANTS, "--run-id", "pytest-agreement",
         "--out", str(out), "--jobs", "2"],
        check=True, capture_output=True)
    return out


@pytest.fixture
def results(pristine, tmp_path):
    copy = tmp_path / "run"
    shutil.copytree(pristine, copy)
    return copy


def first_study(root):
    manifest = json.loads((root / "manifest.json").read_text())
    entry = next(r for r in manifest["runs"] if r["has_samples"])
    return root / entry["path"]


def test_analysis_cross_checks_every_showcase_run(results):
    summary = analyze_agreement.analyze(results, plots=False)
    assert summary["cross_checked_runs"] == 2
    rows = list(csv.DictReader((results / "agreement_comparison.csv").open()))
    cells = {(r["scenario"], r["variant"]): r for r in rows}
    assert len(rows) == 3 * 4
    for scope in ("vol-regime", "jitter-feed", "all"):
        for v in VARIANTS.split(","):
            assert (scope, v) in cells
    jitter_median = cells[("jitter-feed", "adaptive")]
    jitter_mean = cells[("jitter-feed", "adaptive-mean")]
    assert float(jitter_median["bad_rate_2bps"]) == 0.0
    assert float(jitter_mean["bad_rate_2bps"]) > 0.1
    assert float(cells[("vol-regime", "static-10")]["availability"]) > \
        float(cells[("vol-regime", "static-3")]["availability"])
    readme = (results / "README.md").read_text()
    assert "## vol-regime, by window" in readme
    assert "shock-40x" in readme
    windows = list(csv.DictReader((results / "agreement_windows.csv").open()))
    shock = {w["variant"]: w for w in windows
             if w["scenario"] == "vol-regime" and w["window"] == "shock-40x"}
    assert float(shock["static-3"]["threshold_bps_median"]) == 3.0
    assert float(shock["adaptive"]["threshold_bps_median"]) > 3.0


def test_tampered_counts_are_detected(results):
    path = first_study(results) / "agreement.json"
    study = json.loads(path.read_text())
    study["variants"][0]["evaluations"][0]["whole_run"]["available_samples"] += 1
    path.write_text(json.dumps(study))
    with pytest.raises(AnalysisError, match="C\\+\\+ evaluator"):
        analyze_agreement.analyze(results, plots=False)


def test_manifest_without_variants_is_rejected(results):
    path = results / "manifest.json"
    manifest = json.loads(path.read_text())
    manifest["agreement_variants"] = []
    path.write_text(json.dumps(manifest))
    with pytest.raises(AnalysisError, match="no agreement variants"):
        analyze_agreement.analyze(results, plots=False)


def test_variant_mismatch_is_rejected(results):
    path = first_study(results) / "agreement.json"
    study = json.loads(path.read_text())
    study["variants"] = study["variants"][:-1]
    path.write_text(json.dumps(study))
    with pytest.raises(AnalysisError, match="differ from manifest"):
        analyze_agreement.analyze(results, plots=False)


def test_missing_truth_is_rejected(results):
    (first_study(results) / "truth.ndjson").unlink()
    with pytest.raises(AnalysisError, match="missing file"):
        analyze_agreement.analyze(results, plots=False)


def test_plots_are_written(results):
    analyze_agreement.analyze(results, plots=True)
    for name in ("agreement_timeline.png", "agreement_frontier.png"):
        assert (results / name).stat().st_size > 10_000
