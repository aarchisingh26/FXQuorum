#include "fxquorum/api/sse.hpp"

#include "fxquorum/api/views.hpp"

namespace fxq {

namespace {

void append_event(std::string& out, const std::string& id, std::string_view type,
                  const nlohmann::ordered_json& data) {
    out += "id: ";
    out += id;
    out += "\nevent: ";
    out += type;
    out += "\ndata: ";
    out += data.dump();
    out += "\n\n";
}

std::string build(const Config& config, const SnapshotBundle& bundle, Timestamp now,
                  SseCursor& cursor, bool full) {
    std::string out;
    cursor.spot_versions.resize(bundle.pairs.size(), 0);
    cursor.forward_revisions.resize(bundle.pairs.size(), 0);
    std::string prefix = bundle.engine_instance_id + "-" + std::to_string(bundle.revision) + "-";
    for (const auto& ps : bundle.pairs) {
        const auto& symbol = config.pairs[ps.pair].symbol;
        if (full || ps.version != cursor.spot_versions[ps.pair]) {
            append_event(out, prefix + symbol, "quote", spot_json(config, bundle, ps, now));
            cursor.spot_versions[ps.pair] = ps.version;
        }
        if (full || ps.forward_revision != cursor.forward_revisions[ps.pair]) {
            for (const auto& f : ps.forwards) {
                append_event(out, prefix + symbol + "-" + std::to_string(f.days), "forward",
                             forward_json(config, bundle, ps, f, now));
            }
            cursor.forward_revisions[ps.pair] = ps.forward_revision;
        }
    }
    return out;
}

}

std::string sse_full_snapshot(const Config& config, const SnapshotBundle& bundle, Timestamp now,
                              SseCursor& cursor) {
    return build(config, bundle, now, cursor, true);
}

std::string sse_delta(const Config& config, const SnapshotBundle& bundle, Timestamp now,
                      SseCursor& cursor) {
    return build(config, bundle, now, cursor, false);
}

}
