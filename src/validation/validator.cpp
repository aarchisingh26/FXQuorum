#include "fxquorum/validation/validator.hpp"

#include "fxquorum/pricing/decimal.hpp"
#include "fxquorum/pricing/spot.hpp"

#include <algorithm>

namespace fxq {

Reason check_structure(const Quote& q, const PairConfig& pair) {
    if (q.bid <= 0 || q.ask <= 0 || q.bid > kMaxPriceTicks || q.ask > kMaxPriceTicks) {
        return Reason::InvalidPrice;
    }
    if (q.bid > q.ask) {
        return Reason::CrossedMarket;
    }
    if (!spread_within_bps(q.bid, q.ask, pair.max_spread_bps)) {
        return Reason::ExcessiveSpread;
    }
    return Reason::None;
}

Timestamp quote_expiry(const Quote& q, const EngineConfig& engine) {
    return std::min(q.source_time + engine.max_source_age, q.received_at + engine.max_ingress_age);
}

Reason check_clocks(const Quote& q, Timestamp now, const EngineConfig& engine,
                    std::optional<Timestamp> source_highwater) {
    if (q.received_at > now) {
        return Reason::IngressTimestampInvalid;
    }
    if (q.source_time > q.received_at + engine.max_future_skew) {
        return Reason::SourceTimestampFuture;
    }
    if (now - q.received_at > engine.max_queue_age) {
        return Reason::IngressQueueStale;
    }
    if (now >= quote_expiry(q, engine)) {
        return Reason::SourceTimestampStale;
    }
    if (source_highwater && q.source_time < *source_highwater) {
        return Reason::SourceTimestampRegression;
    }
    return Reason::None;
}

}
