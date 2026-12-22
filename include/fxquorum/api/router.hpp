#pragma once

#include "fxquorum/engine/snapshot.hpp"

#include <atomic>
#include <functional>
#include <string>
#include <string_view>

namespace fxq {

struct HttpResult {
    unsigned status = 200;
    std::string body;
    std::string content_type = "application/json";
    bool no_store = true;
};

struct ApiCounters {
    std::atomic<std::uint64_t> expired_spot_reads{0};
    std::atomic<std::uint64_t> expired_forward_reads{0};
};

struct ApiContext {
    const Config& config;
    const SnapshotStore& store;
    const Clock& clock;
    std::function<bool()> ready = nullptr;
    std::function<Timestamp()> heartbeat = nullptr;
    Nanos heartbeat_limit{std::chrono::seconds(2)};
    std::function<std::string()> metrics = nullptr;
    ApiCounters* counters = nullptr;
};

HttpResult route_request(const ApiContext& ctx, std::string_view method, std::string_view target);

std::string_view route_label(std::string_view target);

}
