import sys
from decimal import Decimal
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

import fx_oracle

ROOT = Path(__file__).resolve().parents[2]


def test_worked_example():
    f = fx_oracle.forward("1.08500", "0.0250", "0.0400", 90)
    assert f.quantize(Decimal("0.0000000001")) == Decimal("1.0889884275")
    out = fx_oracle.price("EUR/USD", "1.08498", "1.08502", "0.0250", "0.0400", 90)
    assert out["mid"] == "1.08899"
    assert out["forward_points_pips"] == "39.884"
    assert out["bid"] <= out["mid"] <= out["ask"]


def test_equal_rates_leave_spot_unchanged():
    assert fx_oracle.forward("1.2345", "0.03", "0.03", 180) == Decimal("1.2345")


def test_higher_quote_rate_lifts_forward():
    assert fx_oracle.forward("1.2", "0.01", "0.05", 30) > Decimal("1.2")
    assert fx_oracle.forward("1.2", "0.05", "0.01", 30) < Decimal("1.2")


def test_reciprocal_relation():
    spot = Decimal("1.0850")
    f = fx_oracle.forward(spot, "0.025", "0.04", 90)
    g = fx_oracle.forward(1 / spot, "0.04", "0.025", 90)
    assert abs(f * g - 1) < Decimal("1e-40")


def test_negative_rates_are_allowed():
    out = fx_oracle.price("USD/JPY", "149.998", "150.002", "0.05", "-0.001", 365)
    assert Decimal(out["mid"]) < Decimal("150")


def test_nonpositive_accrual_is_rejected():
    with pytest.raises(ValueError):
        fx_oracle.forward("1.0", "-1.0", "0.01", 365)


def test_rounding_preserves_order():
    for case in fx_oracle.build_fixture()["cases"]:
        e = case["expected"]
        assert Decimal(e["bid"]) <= Decimal(e["mid"]) <= Decimal(e["ask"])


def test_committed_fixture_matches_oracle():
    assert fx_oracle.main(["--check", str(ROOT / "tests/golden/forwards.json")]) == 0
