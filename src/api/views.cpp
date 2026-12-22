#include "fxquorum/api/views.hpp"

#include "fxquorum/clock/time_format.hpp"
#include "fxquorum/pricing/decimal.hpp"
#include "fxquorum/pricing/spot.hpp"

#include <cmath>

namespace fxq {

namespace {

using json = nlohmann::ordered_json;

json nullable_time(std::optional<Timestamp> t) {
    return t ? json(format_utc(*t)) : json(nullptr);
}

double round4(double v) {
    return std::round(v * 10'000.0) / 10'000.0;
}

}

json spot_json(const Config& config, const SnapshotBundle& bundle, const PairSnapshot& ps,
               Timestamp now, bool* expired) {
    const auto& pc = config.pairs[ps.pair];
    const auto& d = ps.spot;
    bool is_expired = d.available() && now >= d.valid_until;
    if (expired) {
        *expired = is_expired;
    }
    bool available = d.available() && !is_expired;

    json contributors = json::array();
    json excluded = json::array();
    if (available) {
        for (const auto& c : d.contributors) {
            contributors.push_back({{"source_id", config.engine.sources[c.source]},
                                    {"session_id", c.session_id},
                                    {"sequence", c.sequence}});
        }
    } else if (is_expired) {
        for (const auto& c : d.contributors) {
            excluded.push_back({{"source_id", config.engine.sources[c.source]},
                                {"reason", to_string(Reason::SnapshotExpired)}});
        }
    }
    for (const auto& e : d.excluded) {
        excluded.push_back(
            {{"source_id", config.engine.sources[e.source]}, {"reason", to_string(e.reason)}});
    }
    std::sort(excluded.begin(), excluded.end(),
              [](const json& a, const json& b) { return a["source_id"] < b["source_id"]; });

    json out{
        {"schema_version", 1},
        {"instrument", pc.symbol},
        {"pricing_type", "indicative_spot"},
        {"status", to_string(available ? d.status : Status::Unavailable)},
        {"available", available},
        {"bid", available ? json(format_decimal(d.bid, pc.decimals)) : json(nullptr)},
        {"ask", available ? json(format_decimal(d.ask, pc.decimals)) : json(nullptr)},
        {"mid", available ? json(format_half_units(d.bid + d.ask, pc.decimals)) : json(nullptr)},
        {"spread_bps", available ? json(round4(spread_bps(d.bid, d.ask))) : json(nullptr)},
        {"version", ps.version},
        {"engine_instance_id", bundle.engine_instance_id},
        {"evaluated_at", format_utc(is_expired ? now : ps.evaluated_at)},
        {"valid_until", available ? json(format_utc(d.valid_until)) : json(nullptr)},
        {"configured_source_count", config.engine.sources.size()},
        {"fresh_candidate_count", is_expired ? 0 : d.fresh_count},
        {"quorum_size", available ? d.contributors.size() : 0},
        {"agreement_threshold_bps", d.agreement_centi_bps > 0
                                        ? json(static_cast<double>(d.agreement_centi_bps) / 100.0)
                                        : json(nullptr)},
        {"contributors", std::move(contributors)},
        {"excluded", std::move(excluded)},
        {"reason", to_string(is_expired ? Reason::SnapshotExpired : d.reason)},
        {"policy", bundle.policy},
    };
    if (is_expired) {
        out["expired_view"] = true;
    }
    return out;
}

json forward_json(const Config& config, const SnapshotBundle& bundle, const PairSnapshot& ps,
                  const ForwardSnapshot& f, Timestamp now, bool* expired) {
    const auto& pc = config.pairs[ps.pair];
    bool is_expired = f.available() && now >= f.valid_until;
    if (expired) {
        *expired = is_expired;
    }
    const ForwardPrice* fp = f.price && !is_expired ? &*f.price : nullptr;
    bool available = fp != nullptr;
    auto price = [&](auto member) -> json {
        return fp ? json(format_decimal(fp->*member, pc.decimals)) : json(nullptr);
    };
    json out{
        {"schema_version", 1},
        {"instrument", pc.symbol},
        {"pricing_type", "theoretical_fx_forward"},
        {"model", kForwardModel},
        {"status", to_string(available ? f.status : Status::Unavailable)},
        {"available", available},
        {"maturity_days", f.days},
        {"bid", price(&ForwardPrice::bid)},
        {"ask", price(&ForwardPrice::ask)},
        {"mid", price(&ForwardPrice::mid)},
        {"forward_points_pips",
         fp ? json(format_decimal(fp->points_milli_pips, kPointsDecimals)) : json(nullptr)},
        {"spot_version", f.spot_version},
        {"rate_version", f.rate_version ? json(*f.rate_version) : json(nullptr)},
        {"engine_instance_id", bundle.engine_instance_id},
        {"evaluated_at", format_utc(is_expired ? now : ps.evaluated_at)},
        {"valid_until", available ? json(format_utc(f.valid_until)) : json(nullptr)},
        {"reason", to_string(is_expired ? Reason::SnapshotExpired : f.reason)},
    };
    if (is_expired) {
        out["expired_view"] = true;
    }
    return out;
}

json providers_json(const Config& config, const SnapshotBundle& bundle, Timestamp now) {
    json list = json::array();
    for (const auto& d : bundle.providers) {
        json age = nullptr;
        if (d.last_received_at) {
            age = std::chrono::duration<double>(now - *d.last_received_at).count();
        }
        list.push_back({
            {"source_id", config.engine.sources[d.source]},
            {"pair", config.pairs[d.pair].symbol},
            {"connected", d.connected},
            {"session_id", d.session_id.empty() ? json(nullptr) : json(d.session_id)},
            {"state", to_string(d.state)},
            {"reason", to_string(d.reason)},
            {"recovery_streak", d.streak},
            {"highest_sequence", d.highest_sequence ? json(*d.highest_sequence) : json(nullptr)},
            {"last_received_at", nullable_time(d.last_received_at)},
            {"seconds_since_receive", age},
            {"quote_valid_until", nullable_time(d.quote_expiry)},
        });
    }
    return {{"schema_version", 1},
            {"engine_instance_id", bundle.engine_instance_id},
            {"revision", bundle.revision},
            {"providers", std::move(list)}};
}

json pairs_json(const Config& config, const SnapshotBundle& bundle, Timestamp now) {
    json list = json::array();
    for (const auto& ps : bundle.pairs) {
        const auto& pc = config.pairs[ps.pair];
        bool expired = ps.spot.available() && now >= ps.spot.valid_until;
        Status status = expired ? Status::Unavailable : ps.spot.status;
        list.push_back({{"symbol", pc.symbol},
                        {"base", pc.base},
                        {"quote", pc.quote},
                        {"decimals", pc.decimals},
                        {"pip_ticks", pc.pip_ticks},
                        {"max_spread_bps", pc.max_spread_bps},
                        {"agreement_bps", pc.agreement_bps},
                        {"tenors_days", config.pricing.tenors_days},
                        {"status", to_string(status)},
                        {"version", ps.version}});
    }
    return {{"schema_version", 1}, {"pairs", std::move(list)}};
}

json error_json(std::string_view code, std::string_view message) {
    return {{"error", {{"code", code}, {"message", message}}}};
}

}
