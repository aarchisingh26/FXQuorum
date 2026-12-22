#include "fxquorum/config/config.hpp"

#include "fxquorum/pricing/decimal.hpp"

#include <algorithm>
#include <fstream>
#include <nlohmann/json.hpp>
#include <set>
#include <sstream>

namespace fxq {

namespace {

using nlohmann::json;

class Section {
public:
    Section(const json& node, std::string path) : node_(node), path_(std::move(path)) {
        if (!node_.is_object()) {
            fail("expected an object");
        }
    }

    const json& at(const std::string& key) {
        seen_.insert(key);
        auto it = node_.find(key);
        if (it == node_.end()) {
            fail_key(key, "is required");
        }
        return *it;
    }

    std::int64_t integer(const std::string& key, std::int64_t lo, std::int64_t hi) {
        const json& v = at(key);
        if (!v.is_number_integer()) {
            fail_key(key, "must be an integer");
        }
        auto x = v.get<std::int64_t>();
        if (x < lo || x > hi) {
            fail_key(key, "must be between " + std::to_string(lo) + " and " + std::to_string(hi));
        }
        return x;
    }

    std::uint64_t unsigned_integer(const std::string& key) {
        const json& v = at(key);
        if (!v.is_number_unsigned()) {
            fail_key(key, "must be a non-negative integer");
        }
        return v.get<std::uint64_t>();
    }

    Millis millis(const std::string& key, std::int64_t hi = 86'400'000) {
        return Millis{integer(key, 1, hi)};
    }

    std::string text(const std::string& key, std::size_t max_len = 64) {
        const json& v = at(key);
        if (!v.is_string()) {
            fail_key(key, "must be a string");
        }
        auto s = v.get<std::string>();
        if (s.empty() || s.size() > max_len) {
            fail_key(key, "must be 1-" + std::to_string(max_len) + " characters");
        }
        return s;
    }

    double number(const std::string& key, double lo, double hi) {
        const json& v = at(key);
        if (!v.is_number()) {
            fail_key(key, "must be a number");
        }
        auto x = v.get<double>();
        if (!(x >= lo && x <= hi)) {
            fail_key(key, "must be between " + std::to_string(lo) + " and " + std::to_string(hi));
        }
        return x;
    }

    bool has(const std::string& key) const { return node_.contains(key); }

    Section child(const std::string& key) { return Section(at(key), path_ + "." + key); }

    void finish() const {
        for (const auto& item : node_.items()) {
            if (!seen_.contains(item.key())) {
                throw ConfigError(path_ + "." + item.key() + ": unknown key");
            }
        }
    }

    [[noreturn]] void fail(const std::string& msg) const { throw ConfigError(path_ + ": " + msg); }
    [[noreturn]] void fail_key(const std::string& key, const std::string& msg) const {
        throw ConfigError(path_ + "." + key + ": " + msg);
    }

    const std::string& path() const { return path_; }

private:
    const json& node_;
    std::string path_;
    std::set<std::string> seen_;
};

bool is_currency(std::string_view s) {
    return s.size() == 3 &&
           std::all_of(s.begin(), s.end(), [](char c) { return c >= 'A' && c <= 'Z'; });
}

EngineConfig read_engine(Section s) {
    EngineConfig e;
    e.queue_capacity = static_cast<std::size_t>(s.integer("queue_capacity", 16, 1'000'000));
    e.expiry_tick = s.millis("expiry_tick_ms", 60'000);
    e.min_quorum = static_cast<int>(s.integer("min_quorum", 2, 2));
    e.recovery_consecutive_quotes =
        static_cast<int>(s.integer("recovery_consecutive_quotes", 1, 1000));
    e.max_queue_age = s.millis("max_queue_age_ms");
    e.max_future_skew = s.millis("max_future_skew_ms");
    e.max_source_age = s.millis("max_source_age_ms");
    e.max_ingress_age = s.millis("max_ingress_age_ms");
    e.max_rate_age = s.millis("max_rate_age_ms");
    e.max_sse_subscribers = static_cast<std::size_t>(s.integer("max_sse_subscribers", 0, 1024));
    e.max_frame_bytes = static_cast<std::size_t>(s.integer("max_frame_bytes", 256, 1'048'576));

    const json& sources = s.at("sources");
    if (!sources.is_array() || sources.size() != 3) {
        s.fail_key("sources", "must list exactly three source ids");
    }
    for (const auto& src : sources) {
        if (!src.is_string() || src.get<std::string>().empty() ||
            src.get<std::string>().size() > 64) {
            s.fail_key("sources", "ids must be non-empty strings of at most 64 bytes");
        }
        e.sources.push_back(src.get<std::string>());
    }
    std::set<std::string> unique(e.sources.begin(), e.sources.end());
    if (unique.size() != e.sources.size()) {
        s.fail_key("sources", "ids must be unique");
    }
    std::sort(e.sources.begin(), e.sources.end());

    auto shortest = std::min(e.max_ingress_age, e.max_source_age);
    if (e.expiry_tick * 4 > shortest) {
        s.fail_key("expiry_tick_ms", "must be at most a quarter of the smallest freshness window");
    }
    if (e.max_queue_age > e.max_ingress_age) {
        s.fail_key("max_queue_age_ms", "must not exceed max_ingress_age_ms");
    }
    s.finish();
    return e;
}

PairConfig read_pair(Section s) {
    PairConfig p;
    p.symbol = s.text("symbol", 7);
    if (p.symbol.size() != 7 || p.symbol[3] != '/' || !is_currency(p.symbol.substr(0, 3)) ||
        !is_currency(p.symbol.substr(4, 3)) || p.symbol.substr(0, 3) == p.symbol.substr(4, 3)) {
        s.fail_key("symbol", "must look like EUR/USD");
    }
    p.base = p.symbol.substr(0, 3);
    p.quote = p.symbol.substr(4, 3);
    p.scale = s.integer("scale", 10, 1'000'000'000);
    p.decimals = decimals_for_scale(p.scale);
    if (p.decimals < 1) {
        s.fail_key("scale", "must be a power of ten");
    }
    p.pip_ticks = s.integer("pip_ticks", 1, p.scale - 1);
    p.max_spread_bps = s.integer("max_spread_bps", 1, 10'000);
    p.agreement_bps = s.integer("agreement_bps", 1, 10'000);
    s.finish();
    return p;
}

PricingConfig read_pricing(Section s) {
    PricingConfig p;
    const json& tenors = s.at("tenors_days");
    if (!tenors.is_array() || tenors.empty() || tenors.size() > 16) {
        s.fail_key("tenors_days", "must be a non-empty array of at most 16 tenors");
    }
    for (const auto& t : tenors) {
        if (!t.is_number_integer() || t.get<int>() < 1 || t.get<int>() > 365) {
            s.fail_key("tenors_days", "each tenor must be an integer between 1 and 365");
        }
        p.tenors_days.push_back(t.get<int>());
    }
    std::sort(p.tenors_days.begin(), p.tenors_days.end());
    if (std::adjacent_find(p.tenors_days.begin(), p.tenors_days.end()) != p.tenors_days.end()) {
        s.fail_key("tenors_days", "tenors must be unique");
    }
    auto rate = [&](const std::string& key) {
        auto parsed = parse_rate(s.text(key, 16));
        if (!parsed) {
            s.fail_key(key, "must be a decimal string with at most 8 fractional digits");
        }
        return *parsed;
    };
    p.rate_min = rate("rate_min");
    p.rate_max = rate("rate_max");
    if (p.rate_min <= -kRateScale) {
        s.fail_key("rate_min", "must be greater than -1 so accrual factors stay positive");
    }
    if (p.rate_max > 10 * kRateScale || p.rate_max <= p.rate_min) {
        s.fail_key("rate_max", "must be above rate_min and at most 10");
    }
    s.finish();
    return p;
}

HttpConfig read_http(Section s) {
    HttpConfig h;
    std::string addr = s.text("listen_address", 64);
    auto colon = addr.rfind(':');
    if (colon == std::string::npos || colon == 0 || colon + 1 == addr.size()) {
        s.fail_key("listen_address", "must be host:port");
    }
    h.host = addr.substr(0, colon);
    std::string port = addr.substr(colon + 1);
    if (port.size() > 5 ||
        !std::all_of(port.begin(), port.end(), [](char c) { return c >= '0' && c <= '9'; })) {
        s.fail_key("listen_address", "port must be numeric");
    }
    int value = std::stoi(port);
    if (value < 1 || value > 65535) {
        s.fail_key("listen_address", "port must be between 1 and 65535");
    }
    h.port = static_cast<std::uint16_t>(value);
    h.read_header_timeout = s.millis("read_header_timeout_ms", 600'000);
    h.idle_timeout = s.millis("idle_timeout_ms", 3'600'000);
    s.finish();
    return h;
}

AgreementConfig read_agreement(Section s) {
    AgreementConfig a;
    auto mode = s.text("mode");
    if (mode == "adaptive") {
        a.mode = AgreementMode::Adaptive;
    } else if (mode != "static") {
        s.fail_key("mode", "must be static or adaptive");
    }
    if (s.has("z")) {
        a.z = s.number("z", 0.1, 100.0);
    }
    if (s.has("horizon_ms")) {
        a.horizon = s.millis("horizon_ms", 60'000);
    }
    if (s.has("floor_bps")) {
        a.floor_bps = s.number("floor_bps", 0.01, 1'000.0);
    }
    if (s.has("cap_bps")) {
        a.cap_bps = s.number("cap_bps", 0.01, 1'000.0);
    }
    if (s.has("half_life_ms")) {
        a.half_life = s.millis("half_life_ms", 3'600'000);
    }
    if (s.has("warmup_returns")) {
        a.warmup_returns = static_cast<int>(s.integer("warmup_returns", 1, 100'000));
    }
    if (s.has("max_quiet_ms")) {
        a.max_quiet = s.millis("max_quiet_ms", 3'600'000);
    }
    if (s.has("max_return_gap_ms")) {
        a.max_return_gap = s.millis("max_return_gap_ms", 3'600'000);
    }
    if (s.has("aggregate")) {
        auto agg = s.text("aggregate");
        if (agg == "mean") {
            a.aggregate = VolatilityAggregate::Mean;
        } else if (agg != "lower_median") {
            s.fail_key("aggregate", "must be lower_median or mean");
        }
    }
    if (a.floor_bps > a.cap_bps) {
        s.fail_key("floor_bps", "must not exceed cap_bps");
    }
    s.finish();
    return a;
}

SimulationConfig read_simulation(Section s) {
    SimulationConfig sim;
    sim.seed = s.unsigned_integer("seed");
    sim.quote_interval = s.millis("quote_interval_ms", 60'000);
    sim.rate_refresh = s.millis("rate_refresh_ms");
    sim.duration = s.millis("duration_ms");
    s.finish();
    return sim;
}

}

const PairConfig* Config::find_pair(std::string_view symbol) const {
    for (const auto& p : pairs) {
        if (p.symbol == symbol) {
            return &p;
        }
    }
    return nullptr;
}

std::optional<std::size_t> Config::pair_index(std::string_view symbol) const {
    for (std::size_t i = 0; i < pairs.size(); ++i) {
        if (pairs[i].symbol == symbol) {
            return i;
        }
    }
    return std::nullopt;
}

std::optional<std::size_t> Config::source_index(std::string_view id) const {
    for (std::size_t i = 0; i < engine.sources.size(); ++i) {
        if (engine.sources[i] == id) {
            return i;
        }
    }
    return std::nullopt;
}

Config parse_config(std::string_view text) {
    json root;
    try {
        root = json::parse(text);
    } catch (const json::parse_error& e) {
        throw ConfigError(std::string("config is not valid JSON: ") + e.what());
    }
    Section top(root, "config");
    Config c;
    c.engine = read_engine(top.child("engine"));

    const json& pairs = top.at("pairs");
    if (!pairs.is_array() || pairs.empty() || pairs.size() > 16) {
        top.fail_key("pairs", "must be a non-empty array of at most 16 pairs");
    }
    for (std::size_t i = 0; i < pairs.size(); ++i) {
        c.pairs.push_back(read_pair(Section(pairs[i], "config.pairs[" + std::to_string(i) + "]")));
    }
    std::set<std::string> symbols;
    for (const auto& p : c.pairs) {
        if (!symbols.insert(p.symbol).second) {
            top.fail_key("pairs", "duplicate pair " + p.symbol);
        }
    }

    c.pricing = read_pricing(top.child("pricing"));
    c.http = read_http(top.child("http"));
    c.simulation = read_simulation(top.child("simulation"));
    if (top.has("agreement")) {
        c.agreement = read_agreement(top.child("agreement"));
    }
    top.finish();

    if (c.simulation.quote_interval >= c.engine.max_source_age ||
        c.simulation.quote_interval >= c.engine.max_ingress_age) {
        throw ConfigError("config.simulation.quote_interval_ms: feeds could never stay fresh");
    }
    if (c.simulation.rate_refresh >= c.engine.max_rate_age) {
        throw ConfigError(
            "config.simulation.rate_refresh_ms: must be shorter than max_rate_age_ms");
    }
    return c;
}

Config load_config(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        throw ConfigError("cannot open config file " + path.string());
    }
    std::ostringstream buf;
    buf << in.rdbuf();
    return parse_config(buf.str());
}

std::string describe(const Config& c) {
    std::ostringstream out;
    out << "sources=";
    for (std::size_t i = 0; i < c.engine.sources.size(); ++i) {
        out << (i ? "," : "") << c.engine.sources[i];
    }
    out << " pairs=";
    for (std::size_t i = 0; i < c.pairs.size(); ++i) {
        out << (i ? "," : "") << c.pairs[i].symbol;
    }
    out << " min_quorum=" << c.engine.min_quorum
        << " recovery=" << c.engine.recovery_consecutive_quotes
        << " max_source_age_ms=" << c.engine.max_source_age.count()
        << " max_ingress_age_ms=" << c.engine.max_ingress_age.count()
        << " queue_capacity=" << c.engine.queue_capacity << " http=" << c.http.host << ":"
        << c.http.port << " seed=" << c.simulation.seed;
    return out.str();
}

}
