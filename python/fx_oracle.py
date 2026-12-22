import argparse
import json
import random
import sys
from decimal import ROUND_CEILING, ROUND_FLOOR, ROUND_HALF_UP, Decimal, localcontext
from pathlib import Path

MODEL = "simple_cip_act365f_v1"
DAY_COUNT = Decimal(365)

PAIRS = {
    "EUR/USD": {"base": "EUR", "quote": "USD", "decimals": 5, "pip": Decimal("0.0001")},
    "USD/CAD": {"base": "USD", "quote": "CAD", "decimals": 5, "pip": Decimal("0.0001")},
    "USD/JPY": {"base": "USD", "quote": "JPY", "decimals": 3, "pip": Decimal("0.01")},
}


def accrual(rate, days):
    return Decimal(1) + Decimal(rate) * Decimal(days) / DAY_COUNT


def forward(spot, rate_base, rate_quote, days):
    with localcontext() as ctx:
        ctx.prec = 60
        a_base = accrual(rate_base, days)
        a_quote = accrual(rate_quote, days)
        if a_base <= 0 or a_quote <= 0:
            raise ValueError("accrual factor must be positive")
        return Decimal(spot) * a_quote / a_base


def price(pair, bid, ask, rate_base, rate_quote, days):
    meta = PAIRS[pair]
    tick = Decimal(1).scaleb(-meta["decimals"])
    with localcontext() as ctx:
        ctx.prec = 60
        bid, ask = Decimal(bid), Decimal(ask)
        spot_mid = (bid + ask) / 2
        fwd_bid = forward(bid, rate_base, rate_quote, days)
        fwd_ask = forward(ask, rate_base, rate_quote, days)
        fwd_mid = forward(spot_mid, rate_base, rate_quote, days)
        points = (fwd_mid - spot_mid) / meta["pip"]
        return {
            "bid": str(fwd_bid.quantize(tick, rounding=ROUND_FLOOR)),
            "ask": str(fwd_ask.quantize(tick, rounding=ROUND_CEILING)),
            "mid": str(fwd_mid.quantize(tick, rounding=ROUND_HALF_UP)),
            "forward_points_pips": str(points.quantize(Decimal("0.001"), rounding=ROUND_HALF_UP)),
        }


def fixed_cases():
    rates = {"EUR": "0.0250", "USD": "0.0400", "CAD": "0.0300", "JPY": "0.0050"}
    spots = {
        "EUR/USD": [("1.08498", "1.08502"), ("1.08498", "1.08501"), ("0.99999", "1.00001")],
        "USD/CAD": [("1.34998", "1.35002"), ("1.36110", "1.36117")],
        "USD/JPY": [("149.998", "150.002"), ("150.001", "150.004")],
    }
    cases = []
    for pair, quotes in spots.items():
        meta = PAIRS[pair]
        for bid, ask in quotes:
            for days in (7, 30, 90, 365):
                cases.append((pair, bid, ask, rates[meta["base"]], rates[meta["quote"]], days))
    cases += [
        ("EUR/USD", "1.08498", "1.08502", "0.0300", "0.0300", 90),
        ("EUR/USD", "1.08498", "1.08502", "-0.0050", "0.0400", 90),
        ("USD/JPY", "149.998", "150.002", "0.0525", "-0.0010", 365),
        ("USD/CAD", "1.34998", "1.35002", "-0.50", "1.00", 365),
        ("EUR/USD", "1.08498", "1.08502", "0.0400", "0.0250", 1),
        ("EUR/USD", "1.08498", "1.08502", "0.00000001", "0.00000002", 1),
    ]
    return cases


def random_cases(count, seed):
    rng = random.Random(seed)
    cases = []
    for _ in range(count):
        pair = rng.choice(sorted(PAIRS))
        decimals = PAIRS[pair]["decimals"]
        center = {"EUR/USD": 108500, "USD/CAD": 135000, "USD/JPY": 150000}[pair]
        mid = center + rng.randint(-5000, 5000)
        half = rng.randint(0, 20)
        bid = Decimal(mid - half).scaleb(-decimals)
        ask = Decimal(mid + half + rng.randint(0, 1)).scaleb(-decimals)
        rb = Decimal(rng.randint(-1_000_000, 8_000_000)).scaleb(-8)
        rq = Decimal(rng.randint(-1_000_000, 8_000_000)).scaleb(-8)
        days = rng.randint(1, 365)
        cases.append((pair, str(bid), str(ask), str(rb), str(rq), days))
    return cases


def build_fixture():
    out = []
    for i, (pair, bid, ask, rb, rq, days) in enumerate(fixed_cases() + random_cases(200, 20260101)):
        out.append({
            "id": i,
            "pair": pair,
            "spot_bid": bid,
            "spot_ask": ask,
            "rate_base": rb,
            "rate_quote": rq,
            "days": days,
            "expected": price(pair, bid, ask, rb, rq, days),
        })
    return {"model": MODEL, "rounding": {"bid": "floor", "ask": "ceiling", "mid": "half_away_from_zero",
                                         "points": "half_away_from_zero_3dp"}, "cases": out}


def main(argv=None):
    parser = argparse.ArgumentParser(description="Independent Decimal oracle for FXQuorum forwards")
    parser.add_argument("--write", type=Path, help="write the golden fixture to this path")
    parser.add_argument("--check", type=Path, help="fail if the golden fixture differs from the oracle")
    parser.add_argument("--price", nargs=6, metavar=("PAIR", "BID", "ASK", "RATE_BASE", "RATE_QUOTE", "DAYS"))
    args = parser.parse_args(argv)

    if args.price:
        pair, bid, ask, rb, rq, days = args.price
        print(json.dumps(price(pair, bid, ask, rb, rq, int(days)), indent=2))
        return 0
    fixture = build_fixture()
    text = json.dumps(fixture, indent=1) + "\n"
    if args.write:
        args.write.write_text(text)
        print(f"wrote {len(fixture['cases'])} cases to {args.write}")
        return 0
    if args.check:
        if args.check.read_text() != text:
            print(f"{args.check} is out of date; rerun with --write", file=sys.stderr)
            return 1
        print(f"{args.check} matches the oracle ({len(fixture['cases'])} cases)")
        return 0
    parser.print_help()
    return 2


if __name__ == "__main__":
    sys.exit(main())
