#pragma once

#include <cstddef>
#include <cstdint>

namespace fxq::bench {

struct AllocCounts {
    std::uint64_t allocations = 0;
    std::uint64_t bytes = 0;
};

AllocCounts alloc_counts();

}
