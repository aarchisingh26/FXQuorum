#include "fxquorum/engine/engine.hpp"

#include <chrono>

namespace fxq {

Engine::Engine(const Config& config, SpotPolicy policy, std::string instance_id,
               SnapshotStore& store, EngineObserver* observer)
    : config_(config), policy_(policy), instance_id_(std::move(instance_id)), store_(store),
      observer_(observer), tracker_(config), pairs_(config.pairs.size()) {
    for (PairIndex p = 0; p < pairs_.size(); ++p) {
        pairs_[p].spot =
            evaluate_spot(policy_, collect_candidates(tracker_, p, Timestamp{}), config_.pairs[p]);
    }
    auto diags = diagnostics();
    publish(Timestamp{}, std::move(diags));
}

void Engine::apply(const Event& event, Timestamp now) {
    auto started = std::chrono::steady_clock::now();
    std::vector<bool> dirty(pairs_.size(), false);
    bool all_pairs = handle(event, now, dirty);

    bool changed = false;
    for (PairIndex p = 0; p < pairs_.size(); ++p) {
        bool expired = tracker_.expire(p, now);
        if (dirty[p] || expired || all_pairs) {
            changed |= reevaluate(p, now);
        }
    }
    auto diags = diagnostics();
    bool diag_change = diags.size() != last_diags_.size();
    for (std::size_t i = 0; !diag_change && i < diags.size(); ++i) {
        diag_change = !diags[i].same_status(last_diags_[i]);
    }
    if (changed || diag_change) {
        publish(now, std::move(diags));
    }
    if (observer_) {
        observer_->on_event(event_kind(event), std::chrono::steady_clock::now() - started);
    }
}

bool Engine::handle(const Event& event, Timestamp now, std::vector<bool>& dirty) {
    return std::visit(
        Overloaded{
            [&](const SourceConnected& e) { return tracker_.connect(e.source, e.session_id); },
            [&](const SourceDisconnected& e) {
                return tracker_.disconnect(e.source, e.session_id);
            },
            [&](const QuoteReceived& e) {
                auto r = tracker_.on_quote(e.quote, now);
                if (observer_) {
                    observer_->on_quote(e.quote.source, e.quote.pair, r.outcome, r.reason);
                }
                dirty[e.quote.pair] = r.outcome != Outcome::Ignored;
                return false;
            },
            [&](const QuoteRejected& e) {
                auto r = tracker_.on_rejected(e, now);
                if (observer_) {
                    observer_->on_quote(e.source, e.pair, r.outcome, r.reason);
                }
                dirty[e.pair] = r.outcome != Outcome::Ignored;
                return false;
            },
            [&](const RateReceived&) { return false; },
            [&](const RateRejected&) { return false; },
            [&](const ExpiryTick&) {
                dirty.assign(dirty.size(), true);
                return false;
            },
        },
        event);
}

bool Engine::reevaluate(PairIndex pair, Timestamp now) {
    auto& ps = pairs_[pair];
    auto decision =
        evaluate_spot(policy_, collect_candidates(tracker_, pair, now), config_.pairs[pair]);
    if (observer_) {
        observer_->on_decision(pair, decision);
    }
    if (decision == ps.spot) {
        return false;
    }
    Status previous = ps.spot.status;
    ps.spot = std::move(decision);
    ps.evaluated_at = now;
    ++ps.version;
    if (observer_ && previous != ps.spot.status) {
        observer_->on_transition(pair, previous, PairSnapshot{pair, ps.version, now, ps.spot});
    }
    return true;
}

std::vector<ProviderDiag> Engine::diagnostics() const {
    std::vector<ProviderDiag> out;
    out.reserve(kSourceCount * pairs_.size());
    for (SourceIndex s = 0; s < kSourceCount; ++s) {
        const auto& session = tracker_.session(s);
        for (PairIndex p = 0; p < pairs_.size(); ++p) {
            const auto& st = tracker_.state(s, p);
            ProviderDiag d;
            d.source = s;
            d.pair = p;
            d.connected = session.connected;
            d.session_id = session.session_id;
            d.state = st.state;
            d.reason = st.last_reason;
            d.streak = st.streak;
            d.highest_sequence = st.highest_sequence;
            d.last_received_at = st.last_received_at;
            if (st.candidate) {
                d.quote_expiry = st.candidate->expiry;
            }
            out.push_back(std::move(d));
        }
    }
    return out;
}

void Engine::publish(Timestamp now, std::vector<ProviderDiag> diags) {
    auto bundle = std::make_shared<SnapshotBundle>();
    bundle->revision = ++revision_;
    bundle->engine_instance_id = instance_id_;
    bundle->policy = std::string(to_string(policy_));
    bundle->published_at = now;
    bundle->pairs.reserve(pairs_.size());
    for (PairIndex p = 0; p < pairs_.size(); ++p) {
        bundle->pairs.push_back({p, pairs_[p].version, pairs_[p].evaluated_at, pairs_[p].spot});
    }
    last_diags_ = diags;
    bundle->providers = std::move(diags);
    std::shared_ptr<const SnapshotBundle> frozen = std::move(bundle);
    store_.store(frozen);
    if (observer_) {
        observer_->on_publish(frozen);
    }
}

}
