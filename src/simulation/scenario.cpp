#include "fxquorum/simulation/scenario.hpp"

#include "fxquorum/feed/live_feed.hpp"
#include "fxquorum/pricing/decimal.hpp"

#include <algorithm>
#include <array>
#include <fstream>
#include <nlohmann/json.hpp>
#include <set>
#include <sstream>

namespace fxq {

namespace {

using nlohmann::json;

constexpr std::array<std::pair<FaultKind, std::string_view>, 15> kFaultNames{{
    {FaultKind::Freeze, "freeze"},
    {FaultKind::Disconnect, "disconnect"},
    {FaultKind::StaleTimestamp, "stale_timestamp"},
    {FaultKind::FutureTimestamp, "future_timestamp"},
    {FaultKind::Duplicate, "duplicate"},
    {FaultKind::OutOfOrder, "out_of_order"},
    {FaultKind::SequenceGap, "sequence_gap"},
    {FaultKind::InvalidPrice, "invalid_price"},
    {FaultKind::WideSpread, "wide_spread"},
    {FaultKind::PriceOffset, "price_offset"},
    {FaultKind::RateFreeze, "rate_freeze"},
    {FaultKind::Stall, "stall"},
    {FaultKind::Jump, "jump"},
    {FaultKind::VolatilityRegime, "volatility_regime"},
    {FaultKind::Jitter, "jitter"},
}};

[[noreturn]] void fail(const std::string& where, const std::string& msg) {
    throw ConfigError("scenario " + where + ": " + msg);
}

void only_keys(const json& j, const std::string& where,
               std::initializer_list<std::string_view> keys) {
    if (!j.is_object()) {
        fail(where, "expected an object");
    }
    for (const auto& item : j.items()) {
        if (std::find(keys.begin(), keys.end(), item.key()) == keys.end()) {
            fail(where + "." + item.key(), "unknown key");
        }
    }
}

std::int64_t int_field(const json& j, const char* key, std::int64_t fallback, std::int64_t lo,
                       std::int64_t hi, const std::string& where) {
    auto it = j.find(key);
    if (it == j.end()) {
        return fallback;
    }
    if (!it->is_number_integer() || it->get<std::int64_t>() < lo || it->get<std::int64_t>() > hi) {
        fail(where + "." + key,
             "must be an integer in [" + std::to_string(lo) + ", " + std::to_string(hi) + "]");
    }
    return it->get<std::int64_t>();
}

SourceIndex source_of(const Config& config, const json& v, const std::string& where) {
    if (!v.is_string()) {
        fail(where, "source must be a string");
    }
    auto idx = config.source_index(v.get<std::string>());
    if (!idx) {
        fail(where, "unknown source " + v.get<std::string>());
    }
    return *idx;
}

FaultSpec read_fault(const json& j, const Config& config, const Scenario& sc,
                     const std::string& where) {
    only_keys(j, where,
              {"kind", "label", "source", "sources", "pair", "start_ms", "end_ms", "offsets_bps",
               "jump_bps", "multiplier", "shift_ms", "spread_ticks", "variant"});
    FaultSpec f;
    auto kind = j.find("kind");
    if (kind == j.end() || !kind->is_string()) {
        fail(where + ".kind", "is required");
    }
    auto named = std::find_if(kFaultNames.begin(), kFaultNames.end(),
                              [&](const auto& p) { return p.second == kind->get<std::string>(); });
    if (named == kFaultNames.end()) {
        fail(where + ".kind", "unknown fault kind " + kind->get<std::string>());
    }
    f.kind = named->first;
    f.label = j.value("label", std::string(named->second));
    if (auto s = j.find("source"); s != j.end()) {
        f.sources.push_back(source_of(config, *s, where + ".source"));
    }
    if (auto s = j.find("sources"); s != j.end()) {
        if (!s->is_array()) {
            fail(where + ".sources", "must be an array");
        }
        for (const auto& v : *s) {
            f.sources.push_back(source_of(config, v, where + ".sources"));
        }
    }
    if (auto p = j.find("pair"); p != j.end()) {
        auto idx = p->is_string() ? config.pair_index(p->get<std::string>()) : std::nullopt;
        if (!idx) {
            fail(where + ".pair", "unknown pair");
        }
        f.pair = idx;
    }
    f.start_ms = int_field(j, "start_ms", 0, 0, sc.duration_ms, where);
    f.end_ms = int_field(j, "end_ms", f.start_ms + 1, f.start_ms + 1, sc.duration_ms + 1, where);
    f.shift_ms = int_field(j, "shift_ms", 0, 0, 3'600'000, where);
    f.spread_ticks = int_field(j, "spread_ticks", 0, 0, 1'000'000, where);
    f.variant = j.value("variant", std::string{});
    if (auto jb = j.find("jump_bps"); jb != j.end()) {
        if (!jb->is_number()) {
            fail(where + ".jump_bps", "must be a number");
        }
        f.jump_bps = jb->get<double>();
    }
    if (auto m = j.find("multiplier"); m != j.end()) {
        if (!m->is_number() || m->get<double>() <= 0.0 || m->get<double>() > 1'000.0) {
            fail(where + ".multiplier", "must be a number in (0, 1000]");
        }
        f.multiplier = m->get<double>();
    }
    if (auto o = j.find("offsets_bps"); o != j.end()) {
        if (!o->is_object()) {
            fail(where + ".offsets_bps", "must map source ids to numbers");
        }
        for (const auto& item : o->items()) {
            if (!item.value().is_number()) {
                fail(where + ".offsets_bps", "offsets must be numbers");
            }
            f.offsets_bps[source_of(config, json(item.key()), where + ".offsets_bps")] =
                item.value().get<double>();
        }
    }

    bool needs_source = f.kind != FaultKind::RateFreeze && f.kind != FaultKind::Stall &&
                        f.kind != FaultKind::Jump && f.kind != FaultKind::PriceOffset &&
                        f.kind != FaultKind::Jitter && f.kind != FaultKind::VolatilityRegime;
    if (needs_source && f.sources.empty()) {
        fail(where, "fault needs a source");
    }
    bool offsets_kind = f.kind == FaultKind::PriceOffset || f.kind == FaultKind::Jitter;
    if (offsets_kind && f.offsets_bps.empty()) {
        fail(where, std::string(named->second) + " needs offsets_bps");
    }
    if (f.kind == FaultKind::VolatilityRegime && j.find("multiplier") == j.end()) {
        fail(where, "volatility_regime needs multiplier");
    }
    if (offsets_kind && f.sources.empty()) {
        for (const auto& [s, _] : f.offsets_bps) {
            f.sources.push_back(s);
        }
    }
    if (f.kind == FaultKind::InvalidPrice &&
        !(f.variant == "crossed" || f.variant == "zero" || f.variant == "precision" ||
          f.variant == "negative")) {
        fail(where + ".variant", "must be crossed, zero, precision or negative");
    }
    std::sort(f.sources.begin(), f.sources.end());
    return f;
}

}

std::string_view to_string(FaultKind k) {
    for (const auto& [kind, name] : kFaultNames) {
        if (kind == k) {
            return name;
        }
    }
    return "unknown";
}

bool FaultSpec::applies_to(SourceIndex s) const {
    return std::find(sources.begin(), sources.end(), s) != sources.end();
}

Scenario parse_scenario(std::string_view text, const Config& config) {
    json j = json::parse(text, nullptr, false);
    if (j.is_discarded()) {
        throw ConfigError("scenario is not valid JSON");
    }
    only_keys(j, "root",
              {"name", "description", "duration_ms", "pairs", "start_prices",
               "volatility_bps_per_sqrt_s", "noise_ticks", "quote_interval_ms", "rate_refresh_ms",
               "sample_interval_ms", "warmup_ms", "faults"});
    Scenario sc;
    if (!j.contains("name") || !j["name"].is_string() || j["name"].get<std::string>().empty()) {
        fail("name", "is required");
    }
    sc.name = j["name"];
    sc.description = j.value("description", std::string{});
    sc.duration_ms = int_field(j, "duration_ms", 10'000, 100, 3'600'000, "root");
    sc.noise_ticks = int_field(j, "noise_ticks", 1, 0, 1000, "root");
    sc.quote_interval_ms = int_field(j, "quote_interval_ms",
                                     config.simulation.quote_interval.count(), 1, 60'000, "root");
    sc.rate_refresh_ms = int_field(j, "rate_refresh_ms", config.simulation.rate_refresh.count(), 1,
                                   3'600'000, "root");
    sc.sample_interval_ms = int_field(j, "sample_interval_ms", 10, 1, 1000, "root");
    sc.warmup_ms = int_field(j, "warmup_ms", 500, 0, sc.duration_ms, "root");
    if (auto v = j.find("volatility_bps_per_sqrt_s"); v != j.end()) {
        if (!v->is_number() || v->get<double>() < 0.0 || v->get<double>() > 100.0) {
            fail("volatility_bps_per_sqrt_s", "must be a number in [0, 100]");
        }
        sc.volatility_bps_per_sqrt_s = v->get<double>();
    }

    if (auto p = j.find("pairs"); p != j.end()) {
        if (!p->is_array() || p->empty()) {
            fail("pairs", "must be a non-empty array");
        }
        for (const auto& v : *p) {
            auto idx = v.is_string() ? config.pair_index(v.get<std::string>()) : std::nullopt;
            if (!idx) {
                fail("pairs", "unknown pair");
            }
            sc.pairs.push_back(*idx);
        }
    } else {
        sc.pairs.push_back(0);
    }
    std::sort(sc.pairs.begin(), sc.pairs.end());
    sc.pairs.erase(std::unique(sc.pairs.begin(), sc.pairs.end()), sc.pairs.end());

    for (PairIndex p : sc.pairs) {
        sc.start_ticks[p] = default_start_ticks(config.pairs[p]);
    }
    if (auto sp = j.find("start_prices"); sp != j.end()) {
        if (!sp->is_object()) {
            fail("start_prices", "must map pairs to decimal strings");
        }
        for (const auto& item : sp->items()) {
            auto idx = config.pair_index(item.key());
            if (!idx || !item.value().is_string()) {
                fail("start_prices", "bad entry " + item.key());
            }
            auto ticks =
                parse_price_ticks(item.value().get<std::string>(), config.pairs[*idx].decimals);
            if (!ticks || *ticks <= 0) {
                fail("start_prices", "bad price for " + item.key());
            }
            sc.start_ticks[*idx] = *ticks;
        }
    }

    if (auto faults = j.find("faults"); faults != j.end()) {
        if (!faults->is_array()) {
            fail("faults", "must be an array");
        }
        for (std::size_t i = 0; i < faults->size(); ++i) {
            sc.faults.push_back(
                read_fault((*faults)[i], config, sc, "faults[" + std::to_string(i) + "]"));
        }
    }
    return sc;
}

Scenario load_scenario(const std::filesystem::path& path, const Config& config) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        throw ConfigError("cannot open scenario " + path.string());
    }
    std::ostringstream buf;
    buf << in.rdbuf();
    return parse_scenario(buf.str(), config);
}

Scenario rotate_sources(const Scenario& scenario, unsigned shift) {
    Scenario out = scenario;
    shift %= kSourceCount;
    if (shift == 0) {
        return out;
    }
    auto map = [&](SourceIndex s) {
        return static_cast<SourceIndex>((s + shift) % kSourceCount);
    };
    out.name += "-rot" + std::to_string(shift);
    for (auto& f : out.faults) {
        for (auto& s : f.sources) {
            s = map(s);
        }
        std::map<SourceIndex, double> offsets;
        for (const auto& [s, bps] : f.offsets_bps) {
            offsets[map(s)] = bps;
        }
        f.offsets_bps = std::move(offsets);
    }
    return out;
}

bool has_source_faults(const Scenario& scenario) {
    return std::any_of(scenario.faults.begin(), scenario.faults.end(), [](const FaultSpec& f) {
        return !f.sources.empty() || !f.offsets_bps.empty();
    });
}

}
