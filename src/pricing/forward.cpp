#include "fxquorum/pricing/forward.hpp"

#include "fxquorum/pricing/decimal.hpp"
#include "fxquorum/quorum/policy.hpp"

#include <algorithm>

namespace fxq {

namespace {

using BigInt = boost::multiprecision::cpp_int;

constexpr std::int64_t kYearUnits = 365 * kRateScale;

BigInt accrual_numerator(std::int64_t rate, int days) {
    return kYearUnits + BigInt(rate) * days;
}

BigInt floor_div(const BigInt& n, const BigInt& d) {
    BigInt q = n / d;
    if ((n % d != 0) && ((n < 0) != (d < 0))) {
        --q;
    }
    return q;
}

BigInt ceil_div(const BigInt& n, const BigInt& d) {
    return -floor_div(-n, d);
}

BigInt round_half_away(const BigInt& n, const BigInt& d) {
    BigInt magnitude = (2 * abs(n) + d) / (2 * d);
    return n < 0 ? BigInt(-magnitude) : magnitude;
}

}

Rational theoretical_forward(const Rational& spot, std::int64_t rate_base, std::int64_t rate_quote,
                             int days) {
    Rational base(accrual_numerator(rate_base, days), BigInt(kYearUnits));
    Rational quote(accrual_numerator(rate_quote, days), BigInt(kYearUnits));
    return spot * quote / base;
}

std::variant<ForwardPrice, Reason> price_forward(std::int64_t spot_bid, std::int64_t spot_ask,
                                                 std::int64_t rate_base, std::int64_t rate_quote,
                                                 int days, std::int64_t pip_ticks) {
    if (days < 1 || days > 365) {
        return Reason::InvalidMaturity;
    }
    if (spot_bid <= 0 || spot_bid > spot_ask || pip_ticks <= 0) {
        return Reason::SpotUnavailable;
    }
    BigInt nq = accrual_numerator(rate_quote, days);
    BigInt nb = accrual_numerator(rate_base, days);
    if (nq <= 0 || nb <= 0) {
        return Reason::InvalidAccrualFactor;
    }
    BigInt twice_mid = BigInt(spot_bid) + spot_ask;
    ForwardPrice f;
    f.bid = floor_div(BigInt(spot_bid) * nq, nb).convert_to<std::int64_t>();
    f.ask = ceil_div(BigInt(spot_ask) * nq, nb).convert_to<std::int64_t>();
    f.mid = round_half_away(twice_mid * nq, 2 * nb).convert_to<std::int64_t>();
    f.points_milli_pips = round_half_away(twice_mid * (nq - nb) * 1000, 2 * nb * pip_ticks)
                              .convert_to<std::int64_t>();
    return f;
}

bool RateBook::on_snapshot(const RateReceived& e) {
    const auto& snap = e.snapshot;
    if (snap.version <= state_.highest_version) {
        return false;
    }
    state_.highest_version = snap.version;
    if (snap.as_of > e.received_at + engine_.max_future_skew) {
        state_.current.reset();
        state_.reason = Reason::InvalidRateSnapshot;
        return true;
    }
    Timestamp expiry = std::min(snap.as_of, e.received_at) + engine_.max_rate_age;
    state_.current = RateView{snap, e.received_at, expiry};
    state_.reason = Reason::None;
    return true;
}

bool RateBook::on_rejected(const RateRejected& e) {
    if (!e.version || *e.version <= state_.highest_version) {
        return false;
    }
    state_.highest_version = *e.version;
    state_.current.reset();
    state_.reason = Reason::InvalidRateSnapshot;
    return true;
}

Reason rate_availability(const RateBookState& state, Timestamp now) {
    if (!state.current) {
        return state.reason == Reason::None ? Reason::RateMissing : state.reason;
    }
    if (now >= state.current->expiry) {
        return Reason::RateStale;
    }
    return Reason::None;
}

std::variant<ForwardPrice, Reason> ForwardMemo::price(std::int64_t spot_bid, std::int64_t spot_ask,
                                                      std::int64_t base_rate,
                                                      std::int64_t quote_rate, int days,
                                                      std::int64_t pip_ticks) {
    Key key{spot_bid, spot_ask, base_rate, quote_rate, days, pip_ticks};
    if (key_ == key) {
        ++hits_;
        return value_;
    }
    ++misses_;
    value_ = price_forward(spot_bid, spot_ask, base_rate, quote_rate, days, pip_ticks);
    key_ = key;
    return value_;
}

ForwardSnapshot build_forward(const PairConfig& pair, const SpotDecision& spot,
                              std::uint64_t spot_version, const RateBookState& book, int days,
                              Timestamp now, ForwardMemo* memo) {
    ForwardSnapshot f;
    f.days = days;
    f.spot_version = spot_version;
    if (book.current) {
        f.rate_version = book.current->snapshot.version;
    }
    if (days < 1 || days > 365) {
        f.reason = Reason::InvalidMaturity;
        return f;
    }
    if (!spot.available()) {
        f.reason = Reason::SpotUnavailable;
        return f;
    }
    const RateView* view = book.current ? &*book.current : nullptr;
    if (auto r = rate_availability(book, now); r != Reason::None || !view) {
        f.reason = r == Reason::None ? Reason::RateMissing : r;
        return f;
    }
    const auto& snap = view->snapshot;
    auto rb = snap.rate(pair.base);
    auto rq = snap.rate(pair.quote);
    if (!rb || !rq) {
        f.reason = Reason::RateMissing;
        return f;
    }
    auto priced = memo ? memo->price(spot.bid, spot.ask, *rb, *rq, days, pair.pip_ticks)
                       : price_forward(spot.bid, spot.ask, *rb, *rq, days, pair.pip_ticks);
    if (auto* reason = std::get_if<Reason>(&priced)) {
        f.reason = *reason;
        return f;
    }
    f.price = std::get<ForwardPrice>(priced);
    f.status = spot.status;
    f.reason = Reason::TheoreticalPriceAvailable;
    f.valid_until = std::min(spot.valid_until, view->expiry);
    return f;
}

}
