#include "fxquorum/engine/engine.hpp"

#include <chrono>

namespace fxq {

Engine::Engine(const Config& config, SpotPolicy policy, std::string instance_id,
               SnapshotStore& store, EngineObserver* observer)
    : config_(config), policy_(policy), instance_id_(std::move(instance_id)), store_(store),
      observer_(observer), tracker_(config), rates_(config.engine), agreement_(config),
      pairs_(config.pairs.size()), dirty_(config.pairs.size(), false) {
    for (PairIndex p = 0; p < pairs_.size(); ++p) {
        pairs_[p].spot =
            evaluate_spot(policy_, collect_candidates(tracker_, p, Timestamp{}), config_.pairs[p]);
        pairs_[p].memos.resize(config_.pricing.tenors_days.size());
    }
    fill_diagnostics(diags_);
    publish(Timestamp{});
}

void Engine::apply(const Event& event, Timestamp now) {
    auto started = std::chrono::steady_clock::now();
    dirty_.assign(pairs_.size(), false);
    accepted_quote_ = nullptr;
    bool all_pairs = handle(event, now, dirty_);

    bool changed = false;
    for (PairIndex p = 0; p < pairs_.size(); ++p) {
        bool expired = tracker_.expire(p, now);
        if (dirty_[p] || expired || all_pairs) {
            changed |= reevaluate(p, now);
        }
    }
    if (accepted_quote_) {
        agreement_.observe(*accepted_quote_, now);
    }
    fill_diagnostics(diags_);
    bool diag_change = diags_.size() != last_diags_.size();
    for (std::size_t i = 0; !diag_change && i < diags_.size(); ++i) {
        diag_change = !diags_[i].same_status(last_diags_[i]);
    }
    bool refresh = false;
    if (!changed && !diag_change && now - last_publish_at_ >= kDiagnosticsRefresh) {
        for (std::size_t i = 0; !refresh && i < diags_.size(); ++i) {
            refresh = diags_[i].last_received_at != last_diags_[i].last_received_at;
        }
    }
    if (changed || diag_change || refresh) {
        publish(now);
    }
    if (observer_) {
        observer_->on_event(event_kind(event), std::chrono::steady_clock::now() - started);
    }
}

bool Engine::handle(const Event& event, Timestamp now, std::vector<bool>& dirty) {
    return std::visit(Overloaded{
                          [&](const SourceConnected& e) {
                              bool changed = tracker_.connect(e.source, e.session_id);
                              if (changed) {
                                  agreement_.reset_source(e.source);
                              }
                              return changed;
                          },
                          [&](const SourceDisconnected& e) {
                              bool changed = tracker_.disconnect(e.source, e.session_id);
                              if (changed) {
                                  agreement_.reset_source(e.source);
                              }
                              return changed;
                          },
                          [&](const QuoteReceived& e) {
                              auto r = tracker_.on_quote(e.quote, now);
                              if (observer_) {
                                  observer_->on_quote(e.quote.source, e.quote.pair, r.outcome,
                                                      r.reason);
                              }
                              if (r.outcome == Outcome::Accepted) {
                                  accepted_quote_ = &e.quote;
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
                          [&](const RateReceived& e) { return rates_.on_snapshot(e); },
                          [&](const RateRejected& e) { return rates_.on_rejected(e); },
                          [&](const ExpiryTick&) {
                              dirty.assign(dirty.size(), true);
                              return false;
                          },
                      },
                      event);
}

bool Engine::reevaluate(PairIndex pair, Timestamp now) {
    auto& ps = pairs_[pair];
    auto decision = evaluate_spot(policy_, collect_candidates(tracker_, pair, now),
                                  config_.pairs[pair], agreement_.threshold(pair, now).centi_bps);
    if (observer_) {
        observer_->on_decision(pair, decision);
    }
    bool spot_changed = decision != ps.spot;
    if (spot_changed) {
        Status previous = ps.spot.status;
        ps.spot = std::move(decision);
        ps.evaluated_at = now;
        ++ps.version;
        if (observer_ && previous != ps.spot.status) {
            observer_->on_transition(pair, previous,
                                     PairSnapshot{pair, ps.version, now, ps.spot, 0, {}});
        }
    }

    std::vector<ForwardSnapshot> forwards;
    const auto& tenors = config_.pricing.tenors_days;
    forwards.reserve(tenors.size());
    for (std::size_t t = 0; t < tenors.size(); ++t) {
        forwards.push_back(build_forward(config_.pairs[pair], ps.spot, ps.version, rates_.state(),
                                         tenors[t], now, &ps.memos[t]));
    }
    bool forwards_changed = forwards != ps.forwards;
    if (forwards_changed) {
        ps.forwards = std::move(forwards);
        ++ps.forward_revision;
    }
    return spot_changed || forwards_changed;
}

void Engine::fill_diagnostics(std::vector<ProviderDiag>& out) const {
    out.resize(kSourceCount * pairs_.size());
    std::size_t i = 0;
    for (SourceIndex s = 0; s < kSourceCount; ++s) {
        const auto& session = tracker_.session(s);
        for (PairIndex p = 0; p < pairs_.size(); ++p) {
            const auto& st = tracker_.state(s, p);
            ProviderDiag& d = out[i++];
            d.source = s;
            d.pair = p;
            d.connected = session.connected;
            d.session_id = session.session_id;
            d.state = st.state;
            d.reason = st.last_reason;
            d.streak = st.streak;
            d.highest_sequence = st.highest_sequence;
            d.last_received_at = st.last_received_at;
            d.quote_expiry.reset();
            if (st.candidate) {
                d.quote_expiry = st.candidate->expiry;
            }
        }
    }
}

void Engine::publish(Timestamp now) {
    auto bundle = std::make_shared<SnapshotBundle>();
    bundle->revision = ++revision_;
    bundle->engine_instance_id = instance_id_;
    bundle->policy = std::string(to_string(policy_));
    bundle->published_at = now;
    last_publish_at_ = now;
    bundle->pairs.reserve(pairs_.size());
    for (PairIndex p = 0; p < pairs_.size(); ++p) {
        const auto& ps = pairs_[p];
        bundle->pairs.push_back(
            {p, ps.version, ps.evaluated_at, ps.spot, ps.forward_revision, ps.forwards});
    }
    bundle->rates = rates_.state();
    bundle->providers = diags_;
    std::swap(last_diags_, diags_);
    std::shared_ptr<const SnapshotBundle> frozen = std::move(bundle);
    store_.store(frozen);
    if (observer_) {
        observer_->on_publish(frozen);
    }
}

}
