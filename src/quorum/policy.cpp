#include "fxquorum/quorum/policy.hpp"

#include "fxquorum/pricing/spot.hpp"
#include "fxquorum/quorum/agreement.hpp"

#include <algorithm>
#include <bit>

namespace fxq {

namespace {

using Mask = unsigned;

bool group_compatible(const CandidateSet& set, Mask mask, std::int64_t agreement_centi_bps) {
    for (SourceIndex i = 0; i < kSourceCount; ++i) {
        if (!(mask & (1u << i))) {
            continue;
        }
        for (SourceIndex j = i + 1; j < kSourceCount; ++j) {
            if (!(mask & (1u << j))) {
                continue;
            }
            if (!mids_within_centi_bps(set.fresh[i]->quote.twice_mid(),
                                       set.fresh[j]->quote.twice_mid(), agreement_centi_bps)) {
                return false;
            }
        }
    }
    return true;
}

std::int64_t median3(std::int64_t a, std::int64_t b, std::int64_t c) {
    return std::max(std::min(a, b), std::min(std::max(a, b), c));
}

SpotDecision unavailable(const CandidateSet& set, Reason reason, Reason fresh_reason) {
    SpotDecision d;
    d.status = Status::Unavailable;
    d.reason = reason;
    for (SourceIndex s = 0; s < kSourceCount; ++s) {
        if (set.fresh[s]) {
            ++d.fresh_count;
            d.excluded.push_back({s, fresh_reason});
        } else {
            d.excluded.push_back({s, set.stale_reason[s]});
        }
    }
    return d;
}

SpotDecision publish(const CandidateSet& set, Mask selected, std::int64_t bid, std::int64_t ask,
                     Status status, Reason reason, Reason unselected, const PairConfig& pair) {
    if (bid <= 0 || bid > ask || !spread_within_bps(bid, ask, pair.max_spread_bps)) {
        return unavailable(set, Reason::InternalError, Reason::FreshNotSelected);
    }
    SpotDecision d;
    d.status = status;
    d.reason = reason;
    d.bid = bid;
    d.ask = ask;
    d.valid_until = Timestamp::max();
    for (SourceIndex s = 0; s < kSourceCount; ++s) {
        const Candidate* c = set.fresh[s];
        if (c) {
            ++d.fresh_count;
        }
        if (selected & (1u << s)) {
            d.contributors.push_back({s, c->quote.session_id, c->quote.sequence});
            d.valid_until = std::min(d.valid_until, c->expiry);
        } else {
            d.excluded.push_back({s, c ? unselected : set.stale_reason[s]});
        }
    }
    return d;
}

}

std::string_view to_string(SpotPolicy p) {
    switch (p) {
    case SpotPolicy::StrictQuorum:
        return "strict_quorum_v1";
    case SpotPolicy::ValidatedSingleFeed:
        return "validated_single_feed_v1";
    case SpotPolicy::PriorityFailover:
        return "optional_priority_failover_v1";
    }
    return "strict_quorum_v1";
}

std::optional<SpotPolicy> spot_policy_from_string(std::string_view s) {
    for (auto p : {SpotPolicy::StrictQuorum, SpotPolicy::ValidatedSingleFeed,
                   SpotPolicy::PriorityFailover}) {
        if (to_string(p) == s) {
            return p;
        }
    }
    return std::nullopt;
}

CandidateSet collect_candidates(const ProviderTracker& tracker, PairIndex pair, Timestamp now) {
    CandidateSet set;
    for (SourceIndex s = 0; s < kSourceCount; ++s) {
        set.fresh[s] = tracker.eligible(s, pair, now);
        set.stale_reason[s] = set.fresh[s] ? Reason::None : tracker.exclusion_reason(s, pair, now);
    }
    return set;
}

SpotDecision evaluate_strict_quorum(const CandidateSet& set, const PairConfig& pair) {
    return evaluate_strict_quorum(set, pair, static_threshold_centi_bps(pair));
}

namespace {

SpotDecision strict_decision(const CandidateSet& set, const PairConfig& pair,
                             std::int64_t agreement_centi_bps) {
    Mask fresh_mask = 0;
    for (SourceIndex s = 0; s < kSourceCount; ++s) {
        if (set.fresh[s]) {
            fresh_mask |= 1u << s;
        }
    }
    if (std::popcount(fresh_mask) < 2) {
        return unavailable(set, Reason::InsufficientCandidates, Reason::FreshNotSelected);
    }

    int best_size = 0;
    int best_count = 0;
    Mask best = 0;
    for (Mask mask = 1; mask < (1u << kSourceCount); ++mask) {
        int size = std::popcount(mask);
        if (size < 2 || (mask & ~fresh_mask) || !group_compatible(set, mask, agreement_centi_bps)) {
            continue;
        }
        if (size > best_size) {
            best_size = size;
            best_count = 1;
            best = mask;
        } else if (size == best_size) {
            ++best_count;
        }
    }
    if (best_count == 0) {
        return unavailable(set, Reason::NoAgreeingQuorum, Reason::FreshNotSelected);
    }
    if (best_count > 1) {
        return unavailable(set, Reason::AmbiguousQuorum, Reason::FreshNotSelected);
    }

    std::int64_t bid = 0;
    std::int64_t ask = 0;
    if (best_size == 3) {
        const auto& a = set.fresh[0]->quote;
        const auto& b = set.fresh[1]->quote;
        const auto& c = set.fresh[2]->quote;
        bid = median3(a.bid, b.bid, c.bid);
        ask = median3(a.ask, b.ask, c.ask);
    } else {
        std::int64_t bid_sum = 0;
        std::int64_t ask_sum = 0;
        for (SourceIndex s = 0; s < kSourceCount; ++s) {
            if (best & (1u << s)) {
                bid_sum += set.fresh[s]->quote.bid;
                ask_sum += set.fresh[s]->quote.ask;
            }
        }
        bid = bid_sum / 2;
        ask = (ask_sum + 1) / 2;
    }
    bool healthy = best_size == static_cast<int>(kSourceCount);
    return publish(set, best, bid, ask, healthy ? Status::Healthy : Status::Degraded,
                   healthy ? Reason::QuorumHealthy : Reason::QuorumDegraded,
                   Reason::OutlierRelativeToQuorum, pair);
}

}

SpotDecision evaluate_strict_quorum(const CandidateSet& set, const PairConfig& pair,
                                    std::int64_t agreement_centi_bps) {
    auto d = strict_decision(set, pair, agreement_centi_bps);
    d.agreement_centi_bps = agreement_centi_bps;
    return d;
}

SpotDecision evaluate_single_source(const CandidateSet& set, const PairConfig& pair,
                                    bool allow_failover) {
    std::size_t limit = allow_failover ? kSourceCount : 1;
    for (SourceIndex s = 0; s < limit; ++s) {
        if (const Candidate* c = set.fresh[s]) {
            return publish(set, 1u << s, c->quote.bid, c->quote.ask, Status::Degraded,
                           Reason::SingleSourceSelected, Reason::FreshNotSelected, pair);
        }
    }
    return unavailable(set, Reason::InsufficientCandidates, Reason::FreshNotSelected);
}

SpotDecision evaluate_spot(SpotPolicy policy, const CandidateSet& set, const PairConfig& pair) {
    return evaluate_spot(policy, set, pair, static_threshold_centi_bps(pair));
}

SpotDecision evaluate_spot(SpotPolicy policy, const CandidateSet& set, const PairConfig& pair,
                           std::int64_t agreement_centi_bps) {
    switch (policy) {
    case SpotPolicy::StrictQuorum:
        return evaluate_strict_quorum(set, pair, agreement_centi_bps);
    case SpotPolicy::ValidatedSingleFeed:
        return evaluate_single_source(set, pair, false);
    case SpotPolicy::PriorityFailover:
        return evaluate_single_source(set, pair, true);
    }
    return evaluate_strict_quorum(set, pair);
}

}
