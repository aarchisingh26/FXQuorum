#pragma once

#include "fxquorum/engine/snapshot.hpp"

#include <nlohmann/json.hpp>

namespace fxq {

nlohmann::ordered_json spot_json(const Config& config, const SnapshotBundle& bundle,
                                 const PairSnapshot& pair, Timestamp now, bool* expired = nullptr);

nlohmann::ordered_json forward_json(const Config& config, const SnapshotBundle& bundle,
                                    const PairSnapshot& pair, const ForwardSnapshot& fwd,
                                    Timestamp now, bool* expired = nullptr);

nlohmann::ordered_json providers_json(const Config& config, const SnapshotBundle& bundle,
                                      Timestamp now);

nlohmann::ordered_json pairs_json(const Config& config, const SnapshotBundle& bundle,
                                  Timestamp now);

nlohmann::ordered_json error_json(std::string_view code, std::string_view message);

}
