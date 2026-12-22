#include "fxquorum/feed/decoder.hpp"

#include "fxquorum/clock/time_format.hpp"
#include "fxquorum/pricing/decimal.hpp"

#include <algorithm>
#include <nlohmann/json.hpp>
#include <set>

namespace fxq {

namespace {

using nlohmann::json;

constexpr std::size_t kMaxIdBytes = 64;

bool valid_id(const json& v) {
    if (!v.is_string()) {
        return false;
    }
    const auto& s = v.get_ref<const std::string&>();
    return !s.empty() && s.size() <= kMaxIdBytes &&
           std::all_of(s.begin(), s.end(), [](unsigned char c) { return c > 0x20 && c < 0x7f; });
}

std::optional<json> parse_object(std::string_view frame, std::size_t max_bytes) {
    if (frame.size() > max_bytes) {
        return std::nullopt;
    }
    json doc = json::parse(frame, nullptr, false);
    if (doc.is_discarded() || !doc.is_object()) {
        return std::nullopt;
    }
    return doc;
}

bool has_only(const json& doc, std::initializer_list<std::string_view> keys) {
    for (const auto& item : doc.items()) {
        if (std::find(keys.begin(), keys.end(), item.key()) == keys.end()) {
            return false;
        }
    }
    return true;
}

bool is_type(const json& doc, std::string_view type) {
    auto it = doc.find("type");
    return it != doc.end() && it->is_string() && it->get_ref<const std::string&>() == type;
}

bool is_schema_v1(const json& doc) {
    auto it = doc.find("schema_version");
    return it != doc.end() && it->is_number_unsigned() && it->get<std::uint64_t>() == 1;
}

}

QuoteDecodeResult decode_quote(std::string_view frame, SourceIndex adapter_source,
                               Timestamp received_at, const Config& config) {
    auto parsed = parse_object(frame, config.engine.max_frame_bytes);
    if (!parsed || !is_type(*parsed, "quote")) {
        return AdapterReject{Reason::MalformedMessage};
    }
    const json& doc = *parsed;
    if (!is_schema_v1(doc)) {
        return AdapterReject{Reason::UnsupportedSchema};
    }
    auto src = doc.find("source_id");
    if (src == doc.end() || !valid_id(*src)) {
        return AdapterReject{Reason::MalformedMessage};
    }
    auto source = config.source_index(src->get_ref<const std::string&>());
    if (!source) {
        return AdapterReject{Reason::UnknownSource};
    }
    if (*source != adapter_source) {
        return AdapterReject{Reason::SourceIdMismatch};
    }
    auto session = doc.find("session_id");
    if (session == doc.end() || !valid_id(*session)) {
        return AdapterReject{Reason::MalformedMessage};
    }
    auto pair_field = doc.find("pair");
    if (pair_field == doc.end() || !pair_field->is_string()) {
        return AdapterReject{Reason::MalformedMessage};
    }
    auto pair = config.pair_index(pair_field->get_ref<const std::string&>());
    if (!pair) {
        return AdapterReject{Reason::UnknownPair};
    }

    QuoteRejected rejected;
    rejected.source = *source;
    rejected.pair = *pair;
    rejected.session_id = session->get<std::string>();
    rejected.received_at = received_at;

    auto seq = doc.find("sequence");
    if (seq == doc.end() || !seq->is_number_unsigned() || seq->get<std::uint64_t>() == 0) {
        rejected.reason = Reason::MalformedMessage;
        return rejected;
    }
    rejected.sequence = seq->get<std::uint64_t>();

    if (!has_only(doc, {"type", "schema_version", "source_id", "session_id", "pair", "sequence",
                        "source_timestamp", "bid", "ask"})) {
        rejected.reason = Reason::MalformedMessage;
        return rejected;
    }
    auto ts_field = doc.find("source_timestamp");
    std::optional<Timestamp> source_time;
    if (ts_field != doc.end() && ts_field->is_string()) {
        source_time = parse_utc(ts_field->get_ref<const std::string&>());
    }
    if (!source_time) {
        rejected.reason = Reason::MalformedMessage;
        return rejected;
    }

    const auto& pc = config.pairs[*pair];
    auto price = [&](const char* key) -> std::optional<std::int64_t> {
        auto it = doc.find(key);
        if (it == doc.end() || !it->is_string()) {
            return std::nullopt;
        }
        return parse_price_ticks(it->get_ref<const std::string&>(), pc.decimals);
    };
    auto bid = price("bid");
    auto ask = price("ask");
    if (!bid || !ask) {
        rejected.reason = Reason::InvalidPrice;
        return rejected;
    }

    Quote q;
    q.source = *source;
    q.pair = *pair;
    q.session_id = std::move(rejected.session_id);
    q.sequence = rejected.sequence;
    q.source_time = *source_time;
    q.received_at = received_at;
    q.bid = *bid;
    q.ask = *ask;
    return QuoteReceived{std::move(q)};
}

RateDecodeResult decode_rate_snapshot(std::string_view frame, Timestamp received_at,
                                      const Config& config) {
    RateRejected rejected;
    rejected.received_at = received_at;
    auto parsed = parse_object(frame, config.engine.max_frame_bytes);
    if (!parsed || !is_type(*parsed, "rate_snapshot")) {
        rejected.reason = Reason::MalformedMessage;
        return rejected;
    }
    const json& doc = *parsed;
    auto version = doc.find("version");
    if (version != doc.end() && version->is_number_unsigned() &&
        version->get<std::uint64_t>() > 0) {
        rejected.version = version->get<std::uint64_t>();
    }
    if (!is_schema_v1(doc)) {
        rejected.reason = Reason::UnsupportedSchema;
        return rejected;
    }
    if (!rejected.version ||
        !has_only(doc, {"type", "schema_version", "version", "as_of", "rates"})) {
        rejected.reason = Reason::InvalidRateSnapshot;
        return rejected;
    }
    auto as_of_field = doc.find("as_of");
    std::optional<Timestamp> as_of;
    if (as_of_field != doc.end() && as_of_field->is_string()) {
        as_of = parse_utc(as_of_field->get_ref<const std::string&>());
    }
    auto rates = doc.find("rates");
    if (!as_of || rates == doc.end() || !rates->is_object()) {
        rejected.reason = Reason::InvalidRateSnapshot;
        return rejected;
    }

    std::set<std::string> required;
    for (const auto& p : config.pairs) {
        required.insert(p.base);
        required.insert(p.quote);
    }
    RateSnapshot snap;
    snap.version = *rejected.version;
    snap.as_of = *as_of;
    for (const auto& item : rates->items()) {
        if (!required.contains(item.key()) || !item.value().is_string()) {
            rejected.reason = Reason::InvalidRateSnapshot;
            return rejected;
        }
        auto r = parse_rate(item.value().get_ref<const std::string&>());
        if (!r || *r < config.pricing.rate_min || *r > config.pricing.rate_max) {
            rejected.reason = Reason::InvalidRateSnapshot;
            return rejected;
        }
        snap.rates.emplace_back(item.key(), *r);
    }
    if (snap.rates.size() != required.size()) {
        rejected.reason = Reason::InvalidRateSnapshot;
        return rejected;
    }
    std::sort(snap.rates.begin(), snap.rates.end());
    return RateReceived{std::move(snap), received_at};
}

}
