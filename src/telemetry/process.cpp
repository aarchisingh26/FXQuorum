#include "fxquorum/telemetry/process.hpp"

#include <fstream>
#include <limits>
#include <string>
#include <sys/resource.h>

#if defined(__APPLE__)
#include <mach/mach.h>
#include <malloc/malloc.h>
#elif defined(__GLIBC__)
#include <malloc.h>
#endif

namespace fxq {

ProcessStats process_stats() {
    ProcessStats s;
    rusage ru{};
    if (getrusage(RUSAGE_SELF, &ru) == 0) {
        s.cpu_seconds = static_cast<double>(ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) +
                        static_cast<double>(ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) / 1e6;
    }
#if defined(__APPLE__)
    malloc_statistics_t heap{};
    malloc_zone_statistics(nullptr, &heap);
    s.heap_in_use_bytes = static_cast<double>(heap.size_in_use);
    mach_task_basic_info info{};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info),
                  &count) == KERN_SUCCESS) {
        s.resident_bytes = static_cast<double>(info.resident_size);
    }
    thread_act_array_t threads = nullptr;
    mach_msg_type_number_t thread_count = 0;
    if (task_threads(mach_task_self(), &threads, &thread_count) == KERN_SUCCESS) {
        s.threads = thread_count;
        for (mach_msg_type_number_t i = 0; i < thread_count; ++i) {
            mach_port_deallocate(mach_task_self(), threads[i]);
        }
        vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(threads),
                      thread_count * sizeof(thread_act_t));
    }
#else
#if defined(__GLIBC__)
    s.heap_in_use_bytes = static_cast<double>(mallinfo2().uordblks);
#endif
    std::ifstream status("/proc/self/status");
    std::string key;
    while (status >> key) {
        if (key == "VmRSS:") {
            double kb = 0;
            status >> kb;
            s.resident_bytes = kb * 1024.0;
        } else if (key == "Threads:") {
            status >> s.threads;
        }
    }
#endif
    return s;
}

}
