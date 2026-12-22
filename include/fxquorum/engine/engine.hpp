#pragma once

#include "fxquorum/engine/observer.hpp"
#include "fxquorum/engine/snapshot.hpp"
#include "fxquorum/provider/tracker.hpp"
#include "fxquorum/quorum/agreement.hpp"

#include <memory>
#include <vector>

namespace fxq {

inline constexpr Nanos kDiagnosticsRefresh = std::chrono::seconds(1);

class Engine {
public:
    Engine(const Config& config, SpotPolicy policy, std::string instance_id, SnapshotStore& store,
           EngineObserver* observer = nullptr);

    void apply(const Event& event, Timestamp now);

    const ProviderTracker& tracker() const { return tracker_; }
    const RateBook& rates() const { return rates_; }
    const AgreementEstimator& agreement() const { return agreement_; }
    const Config& config() const { return config_; }
    SpotPolicy policy() const { return policy_; }
    std::uint64_t revision() const { return revision_; }

private:
    struct PairState {
        std::uint64_t version = 0;
        Timestamp evaluated_at{};
        SpotDecision spot;
        std::uint64_t forward_revision = 0;
        std::vector<ForwardSnapshot> forwards;
        std::vector<ForwardMemo> memos;
    };

    bool handle(const Event& event, Timestamp now, std::vector<bool>& dirty);
    void fill_diagnostics(std::vector<ProviderDiag>& out) const;
    bool reevaluate(PairIndex pair, Timestamp now);
    void publish(Timestamp now);

    const Config& config_;
    SpotPolicy policy_;
    std::string instance_id_;
    SnapshotStore& store_;
    EngineObserver* observer_;
    ProviderTracker tracker_;
    RateBook rates_;
    AgreementEstimator agreement_;
    const Quote* accepted_quote_ = nullptr;
    std::vector<PairState> pairs_;
    std::vector<ProviderDiag> last_diags_;
    std::vector<ProviderDiag> diags_;
    std::vector<bool> dirty_;
    Timestamp last_publish_at_{};
    std::uint64_t revision_ = 0;
};

}
