#pragma once

namespace fxq {

struct ProcessStats {
    double resident_bytes = 0;
    double cpu_seconds = 0;
    double threads = 0;
    double heap_in_use_bytes = 0;
};

ProcessStats process_stats();

}
