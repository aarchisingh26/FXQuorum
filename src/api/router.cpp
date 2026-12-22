#include "fxquorum/api/router.hpp"

#include "fxquorum/api/views.hpp"

#include <charconv>
#include <variant>

namespace fxq {

namespace {

using json = nlohmann::ordered_json;

HttpResult json_result(unsigned status, const json& body) {
    return {status, body.dump(), "application/json", true};
}

HttpResult error(unsigned status, std::string_view code, std::string_view message) {
    return json_result(status, error_json(code, message));
}

bool is_ccy(std::string_view s) {
    return s.size() == 3 &&
           std::all_of(s.begin(), s.end(), [](char c) { return c >= 'A' && c <= 'Z'; });
}

struct Target {
    std::string_view path;
    std::string_view query;
};

Target split_target(std::string_view target) {
    auto q = target.find('?');
    if (q == std::string_view::npos) {
        return {target, {}};
    }
    return {target.substr(0, q), target.substr(q + 1)};
}

std::optional<std::string_view> query_param(std::string_view query, std::string_view key) {
    while (!query.empty()) {
        auto amp = query.find('&');
        auto part = query.substr(0, amp);
        auto eq = part.find('=');
        if (eq != std::string_view::npos && part.substr(0, eq) == key) {
            return part.substr(eq + 1);
        }
        if (amp == std::string_view::npos) {
            break;
        }
        query.remove_prefix(amp + 1);
    }
    return std::nullopt;
}

using PairLookup = std::variant<PairIndex, HttpResult>;

PairLookup lookup_pair(const Config& config, std::string_view rest) {
    auto slash = rest.find('/');
    if (slash == std::string_view::npos || !is_ccy(rest.substr(0, slash)) ||
        !is_ccy(rest.substr(slash + 1))) {
        return error(400, "MALFORMED_PAIR", "pair must look like EUR/USD");
    }
    std::string symbol(rest);
    auto idx = config.pair_index(symbol);
    if (!idx) {
        return error(404, "UNKNOWN_PAIR", symbol + " is not configured");
    }
    return *idx;
}

std::shared_ptr<const SnapshotBundle> current_bundle(const ApiContext& ctx) {
    return ctx.store.load();
}

HttpResult quote(const ApiContext& ctx, std::string_view rest) {
    auto found = lookup_pair(ctx.config, rest);
    if (auto* failure = std::get_if<HttpResult>(&found)) {
        return *failure;
    }
    PairIndex pair = std::get<PairIndex>(found);
    auto bundle = current_bundle(ctx);
    if (!bundle) {
        return error(503, "ENGINE_NOT_READY", "no snapshot published yet");
    }
    bool expired = false;
    auto body = spot_json(ctx.config, *bundle, bundle->pairs[pair], ctx.clock.now(), &expired);
    if (expired && ctx.counters) {
        ctx.counters->expired_spot_reads.fetch_add(1, std::memory_order_relaxed);
    }
    return json_result(200, body);
}

HttpResult forward(const ApiContext& ctx, std::string_view rest, std::string_view query) {
    auto found = lookup_pair(ctx.config, rest);
    if (auto* failure = std::get_if<HttpResult>(&found)) {
        return *failure;
    }
    PairIndex pair = std::get<PairIndex>(found);
    auto days_text = query_param(query, "days");
    int days = 0;
    if (!days_text) {
        return error(400, "INVALID_MATURITY", "days query parameter is required");
    }
    auto [ptr, ec] =
        std::from_chars(days_text->data(), days_text->data() + days_text->size(), days);
    if (ec != std::errc{} || ptr != days_text->data() + days_text->size() || days < 1 ||
        days > 365) {
        return error(400, "INVALID_MATURITY", "days must be an integer between 1 and 365");
    }
    auto bundle = current_bundle(ctx);
    if (!bundle) {
        return error(503, "ENGINE_NOT_READY", "no snapshot published yet");
    }
    const auto& ps = bundle->pairs[pair];
    Timestamp now = ctx.clock.now();
    ForwardSnapshot computed;
    const ForwardSnapshot* fwd = ps.forward(days);
    if (!fwd) {
        computed =
            build_forward(ctx.config.pairs[ps.pair], ps.spot, ps.version, bundle->rates, days, now);
        fwd = &computed;
    }
    bool expired = false;
    auto body = forward_json(ctx.config, *bundle, ps, *fwd, now, &expired);
    if (expired && ctx.counters) {
        ctx.counters->expired_forward_reads.fetch_add(1, std::memory_order_relaxed);
    }
    return json_result(200, body);
}

HttpResult health(const ApiContext& ctx) {
    Timestamp beat = ctx.heartbeat ? ctx.heartbeat() : ctx.clock.now();
    auto lag = ctx.clock.now() - beat;
    bool ok = lag <= ctx.heartbeat_limit;
    return json_result(ok ? 200 : 503, {{"status", ok ? "ok" : "stalled"},
                                        {"heartbeat_lag_ms",
                                         std::chrono::duration<double, std::milli>(lag).count()}});
}

HttpResult ready(const ApiContext& ctx) {
    auto bundle = current_bundle(ctx);
    bool ok = bundle && (!ctx.ready || ctx.ready());
    json pairs = json::object();
    if (bundle) {
        Timestamp now = ctx.clock.now();
        for (const auto& ps : bundle->pairs) {
            bool expired = ps.spot.available() && now >= ps.spot.valid_until;
            pairs[ctx.config.pairs[ps.pair].symbol] =
                to_string(expired ? Status::Unavailable : ps.spot.status);
        }
    }
    return json_result(ok ? 200 : 503, {{"ready", ok}, {"pairs", pairs}});
}

}

std::string_view route_label(std::string_view target) {
    auto path = split_target(target).path;
    if (path.starts_with("/v1/quotes/")) {
        return "/v1/quotes";
    }
    if (path.starts_with("/v1/forwards/")) {
        return "/v1/forwards";
    }
    for (std::string_view known :
         {"/v1/pairs", "/v1/providers", "/v1/events", "/healthz", "/readyz", "/metrics"}) {
        if (path == known) {
            return known;
        }
    }
    return "other";
}

HttpResult route_request(const ApiContext& ctx, std::string_view method, std::string_view target) {
    if (target.size() > 512) {
        return error(400, "MALFORMED_REQUEST", "request target too long");
    }
    auto [path, query] = split_target(target);
    bool known = route_label(target) != "other";
    if (method != "GET") {
        return known ? error(405, "METHOD_NOT_ALLOWED", "only GET is supported")
                     : error(404, "NOT_FOUND", "no such route");
    }
    if (path.starts_with("/v1/quotes/")) {
        return quote(ctx, path.substr(11));
    }
    if (path.starts_with("/v1/forwards/")) {
        return forward(ctx, path.substr(13), query);
    }
    if (path == "/v1/pairs" || path == "/v1/providers") {
        auto bundle = current_bundle(ctx);
        if (!bundle) {
            return error(503, "ENGINE_NOT_READY", "no snapshot published yet");
        }
        return json_result(200, path == "/v1/pairs"
                                    ? pairs_json(ctx.config, *bundle, ctx.clock.now())
                                    : providers_json(ctx.config, *bundle, ctx.clock.now()));
    }
    if (path == "/healthz") {
        return health(ctx);
    }
    if (path == "/readyz") {
        return ready(ctx);
    }
    if (path == "/metrics" && ctx.metrics) {
        return {200, ctx.metrics(), "text/plain; version=0.0.4", true};
    }
    return error(404, "NOT_FOUND", "no such route");
}

}
