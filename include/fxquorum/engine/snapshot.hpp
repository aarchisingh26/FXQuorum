#pragma once

#include "fxquorum/pricing/forward.hpp"
#include "fxquorum/quorum/policy.hpp"

#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace fxq {

struct PairSnapshot {
    PairIndex pair = 0;
    std::uint64_t version = 0;
    Timestamp evaluated_at{};
    SpotDecision spot;
    std::uint64_t forward_revision = 0;
    std::vector<ForwardSnapshot> forwards;

    const ForwardSnapshot* forward(int days) const {
        for (const auto& f : forwards) {
            if (f.days == days) {
                return &f;
            }
        }
        return nullptr;
    }
};

struct ProviderDiag {
    SourceIndex source = 0;
    PairIndex pair = 0;
    bool connected = false;
    std::string session_id;
    ProviderState state = ProviderState::Disconnected;
    Reason reason = Reason::SourceDisconnected;
    int streak = 0;
    std::optional<std::uint64_t> highest_sequence;
    std::optional<Timestamp> last_received_at;
    std::optional<Timestamp> quote_expiry;

    bool same_status(const ProviderDiag& o) const {
        return connected == o.connected && session_id == o.session_id && state == o.state &&
               reason == o.reason;
    }
};

struct SnapshotBundle {
    std::uint64_t revision = 0;
    std::string engine_instance_id;
    std::string policy;
    Timestamp published_at{};
    std::vector<PairSnapshot> pairs;
    std::vector<ProviderDiag> providers;
    RateBookState rates;
};

class SnapshotStore {
public:
    std::shared_ptr<const SnapshotBundle> load() const {
        std::lock_guard lock(mutex_);
        return current_;
    }

    void store(std::shared_ptr<const SnapshotBundle> next) {
        std::lock_guard lock(mutex_);
        current_.swap(next);
    }

private:
    mutable std::mutex mutex_;
    std::shared_ptr<const SnapshotBundle> current_;
};

}
