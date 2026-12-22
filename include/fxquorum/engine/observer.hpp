#pragma once

#include "fxquorum/engine/snapshot.hpp"

#include <string_view>
#include <vector>

namespace fxq {

class EngineObserver {
public:
    virtual ~EngineObserver() = default;
    virtual void on_event(std::string_view, Nanos) {}
    virtual void on_queue_wait(std::string_view, Nanos) {}
    virtual void on_quote(SourceIndex, PairIndex, Outcome, Reason) {}
    virtual void on_decision(PairIndex, const SpotDecision&) {}
    virtual void on_transition(PairIndex, Status, const PairSnapshot&) {}
    virtual void on_publish(const std::shared_ptr<const SnapshotBundle>&) {}
};

class ObserverList final : public EngineObserver {
public:
    void add(EngineObserver* o) { observers_.push_back(o); }

    void on_event(std::string_view kind, Nanos d) override {
        for (auto* o : observers_) {
            o->on_event(kind, d);
        }
    }
    void on_queue_wait(std::string_view kind, Nanos d) override {
        for (auto* o : observers_) {
            o->on_queue_wait(kind, d);
        }
    }
    void on_quote(SourceIndex s, PairIndex p, Outcome out, Reason r) override {
        for (auto* o : observers_) {
            o->on_quote(s, p, out, r);
        }
    }
    void on_decision(PairIndex p, const SpotDecision& d) override {
        for (auto* o : observers_) {
            o->on_decision(p, d);
        }
    }
    void on_transition(PairIndex p, Status from, const PairSnapshot& ps) override {
        for (auto* o : observers_) {
            o->on_transition(p, from, ps);
        }
    }
    void on_publish(const std::shared_ptr<const SnapshotBundle>& b) override {
        for (auto* o : observers_) {
            o->on_publish(b);
        }
    }

private:
    std::vector<EngineObserver*> observers_;
};

}
