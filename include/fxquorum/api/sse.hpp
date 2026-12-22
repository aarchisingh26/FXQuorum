#pragma once

#include "fxquorum/engine/snapshot.hpp"

#include <string>
#include <vector>

namespace fxq {

struct SseCursor {
    std::vector<std::uint64_t> spot_versions;
    std::vector<std::uint64_t> forward_revisions;
};

std::string sse_full_snapshot(const Config& config, const SnapshotBundle& bundle, Timestamp now,
                              SseCursor& cursor);

std::string sse_delta(const Config& config, const SnapshotBundle& bundle, Timestamp now,
                      SseCursor& cursor);

}
