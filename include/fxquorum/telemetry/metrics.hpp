#pragma once

#include "fxquorum/api/server.hpp"
#include "fxquorum/engine/observer.hpp"
#include "fxquorum/feed/ingress.hpp"

#include <array>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace prometheus {
class Registry;
class Counter;
class Gauge;
class Histogram;
template <typename T>
class Family;
}

namespace fxq {

struct ScrapeInputs {
    std::shared_ptr<const SnapshotBundle> bundle;
    Timestamp now{};
    std::size_t queue_depth = 0;
    std::uint64_t overloads = 0;
    std::uint64_t expired_spot_reads = 0;
    std::uint64_t expired_forward_reads = 0;
    std::optional<ServerStats> server;
};

class Metrics final : public EngineObserver, public RequestObserver, public IngressObserver {
public:
    explicit Metrics(const Config& config);
    ~Metrics() override;

    void on_event(std::string_view kind, Nanos elapsed) override;
    void on_queue_wait(std::string_view kind, Nanos wait) override;
    void on_quote(SourceIndex source, PairIndex pair, Outcome outcome, Reason reason) override;
    void on_decision(PairIndex pair, const SpotDecision& decision) override;
    void on_publish(const std::shared_ptr<const SnapshotBundle>& bundle) override;
    void on_request(std::string_view route, unsigned status, Nanos elapsed) override;
    void on_ingress(SourceIndex source, std::string_view kind) override;

    std::string scrape(const ScrapeInputs& inputs);
    std::size_t series_count() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}
