#include "fxquorum/provider/tracker.hpp"

#include "fxquorum/validation/validator.hpp"

#include <algorithm>

namespace fxq {

ProviderTracker::ProviderTracker(const Config& config) : config_(config) {
    for (auto& per_source : states_) {
        per_source.resize(config.pairs.size());
    }
}

bool ProviderTracker::active_session(SourceIndex source, const std::string& session_id) const {
    const auto& s = sessions_[source];
    return s.connected && s.session_id == session_id;
}

bool ProviderTracker::connect(SourceIndex source, const std::string& session_id) {
    if (active_session(source, session_id)) {
        return false;
    }
    sessions_[source] = SourceSession{true, session_id};
    for (auto& st : states_[source]) {
        st = ProviderPairState{};
        st.state = ProviderState::Recovering;
        st.last_reason = Reason::NoQuote;
    }
    return true;
}

bool ProviderTracker::disconnect(SourceIndex source, const std::string& session_id) {
    if (!active_session(source, session_id)) {
        return false;
    }
    sessions_[source].connected = false;
    for (auto& st : states_[source]) {
        st.state = ProviderState::Disconnected;
        st.candidate.reset();
        st.streak = 0;
        st.last_reason = Reason::SourceDisconnected;
    }
    return true;
}

bool ProviderTracker::expire_one(ProviderPairState& st, Timestamp now) {
    if (!st.candidate || now < st.candidate->expiry) {
        return false;
    }
    st.candidate.reset();
    st.streak = 0;
    st.state = ProviderState::Recovering;
    st.last_reason = Reason::SourceStale;
    return true;
}

bool ProviderTracker::expire(PairIndex pair, Timestamp now) {
    bool changed = false;
    for (auto& per_source : states_) {
        changed |= expire_one(per_source[pair], now);
    }
    return changed;
}

QuoteResult ProviderTracker::invalidate(ProviderPairState& st, Reason reason) {
    st.candidate.reset();
    st.streak = 0;
    st.state = ProviderState::Recovering;
    st.last_reason = reason;
    return {Outcome::Rejected, reason};
}

std::optional<QuoteResult> ProviderTracker::apply_sequence(ProviderPairState& st,
                                                           std::uint64_t sequence) {
    if (!st.highest_sequence) {
        st.highest_sequence = sequence;
        if (sequence != 1) {
            return invalidate(st, Reason::InvalidInitialSequence);
        }
        return std::nullopt;
    }
    std::uint64_t highest = *st.highest_sequence;
    if (sequence <= highest) {
        return QuoteResult{Outcome::Ignored, Reason::DuplicateOrOldSequence};
    }
    st.highest_sequence = sequence;
    if (sequence - highest > 1) {
        return invalidate(st, Reason::SequenceGap);
    }
    return std::nullopt;
}

QuoteResult ProviderTracker::on_quote(const Quote& q, Timestamp now) {
    if (!active_session(q.source, q.session_id)) {
        return {Outcome::Rejected, Reason::InactiveSession};
    }
    auto& st = at(q.source, q.pair);
    st.last_received_at = now;
    expire_one(st, now);

    if (auto seq = apply_sequence(st, q.sequence)) {
        return *seq;
    }
    if (auto r = check_structure(q, config_.pairs[q.pair]); r != Reason::None) {
        return invalidate(st, r);
    }
    if (auto r = check_clocks(q, now, config_.engine, st.source_highwater); r != Reason::None) {
        return invalidate(st, r);
    }

    int required = config_.engine.recovery_consecutive_quotes;
    st.streak = std::min(st.streak + 1, required);
    st.candidate = Candidate{q, quote_expiry(q, config_.engine)};
    st.source_highwater = q.source_time;
    st.last_accepted_at = now;
    if (st.streak >= required) {
        st.state = ProviderState::Active;
        st.last_reason = Reason::Accepted;
    } else {
        st.state = ProviderState::Recovering;
        st.last_reason = Reason::SourceRecovering;
    }
    return {Outcome::Accepted, Reason::Accepted};
}

QuoteResult ProviderTracker::on_rejected(const QuoteRejected& r, Timestamp now) {
    if (!active_session(r.source, r.session_id)) {
        return {Outcome::Rejected, Reason::InactiveSession};
    }
    auto& st = at(r.source, r.pair);
    st.last_received_at = now;
    expire_one(st, now);
    if (r.sequence == 0) {
        return invalidate(st, r.reason);
    }
    if (auto seq = apply_sequence(st, r.sequence)) {
        return *seq;
    }
    return invalidate(st, r.reason);
}

const Candidate* ProviderTracker::eligible(SourceIndex source, PairIndex pair,
                                           Timestamp now) const {
    const auto& st = states_[source][pair];
    if (!sessions_[source].connected || st.state != ProviderState::Active || !st.candidate ||
        now >= st.candidate->expiry) {
        return nullptr;
    }
    return &*st.candidate;
}

Reason ProviderTracker::exclusion_reason(SourceIndex source, PairIndex pair, Timestamp now) const {
    const auto& st = states_[source][pair];
    if (!sessions_[source].connected) {
        return Reason::SourceDisconnected;
    }
    if (st.candidate && now >= st.candidate->expiry) {
        return Reason::SourceStale;
    }
    if (st.state == ProviderState::Recovering) {
        return st.last_reason == Reason::Accepted ? Reason::SourceRecovering : st.last_reason;
    }
    return st.candidate ? Reason::None : Reason::NoQuote;
}

}
