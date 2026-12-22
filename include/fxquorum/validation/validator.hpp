#pragma once

#include "fxquorum/config/config.hpp"
#include "fxquorum/domain/events.hpp"

#include <optional>

namespace fxq {

Reason check_structure(const Quote& q, const PairConfig& pair);

Reason check_clocks(const Quote& q, Timestamp now, const EngineConfig& engine,
                    std::optional<Timestamp> source_highwater);

Timestamp quote_expiry(const Quote& q, const EngineConfig& engine);

}
