#pragma once

#include "fxquorum/clock/time_format.hpp"
#include "fxquorum/config/config.hpp"
#include "fxquorum/domain/events.hpp"

#include <chrono>
#include <string>

namespace fxq::test {

inline const Config& default_config() {
    static Config c = load_config(std::string(FXQ_SOURCE_DIR) + "/configs/default.json");
    return c;
}

inline Timestamp origin() {
    static Timestamp t = *parse_utc("2026-01-01T12:00:00Z");
    return t;
}

inline Timestamp at_ms(std::int64_t ms) {
    return origin() + std::chrono::milliseconds{ms};
}

inline std::string session_for(SourceIndex s, int generation = 1) {
    std::string id(1, static_cast<char>('a' + s));
    return id + "-000" + std::to_string(generation);
}

inline Quote quote(SourceIndex source, std::uint64_t seq, std::int64_t ms, std::int64_t bid,
                   std::int64_t ask, PairIndex pair = 0, int generation = 1) {
    Quote q;
    q.source = source;
    q.pair = pair;
    q.session_id = session_for(source, generation);
    q.sequence = seq;
    q.source_time = at_ms(ms);
    q.received_at = at_ms(ms);
    q.bid = bid;
    q.ask = ask;
    return q;
}

}
