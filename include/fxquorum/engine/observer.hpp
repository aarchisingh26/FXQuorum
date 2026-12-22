#pragma once

#include "fxquorum/engine/snapshot.hpp"

#include <string_view>

namespace fxq {

class EngineObserver {
public:
    virtual ~EngineObserver() = default;
    virtual void on_event(std::string_view, Nanos) {}
    virtual void on_quote(SourceIndex, PairIndex, Outcome, Reason) {}
    virtual void on_decision(PairIndex, const SpotDecision&) {}
    virtual void on_transition(PairIndex, Status, const PairSnapshot&) {}
    virtual void on_publish(const std::shared_ptr<const SnapshotBundle>&) {}
};

}
