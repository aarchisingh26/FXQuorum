#include "fxquorum/experiment/policies.hpp"
#include "fxquorum/feed/decoder.hpp"
#include "fxquorum/validation/validator.hpp"

namespace fxq {

namespace {

constexpr SourceIndex kPrimary = 0;

struct NaiveState {
    std::optional<Quote> latest;
};

}

std::string_view to_string(ExperimentPolicy p) {
    switch (p) {
    case ExperimentPolicy::NaiveSingleFeed:
        return "naive_single_feed_v1";
    case ExperimentPolicy::ValidatedSingleFeed:
        return to_string(SpotPolicy::ValidatedSingleFeed);
    case ExperimentPolicy::StrictQuorum:
        return to_string(SpotPolicy::StrictQuorum);
    case ExperimentPolicy::PriorityFailover:
        return to_string(SpotPolicy::PriorityFailover);
    }
    return "unknown";
}

std::optional<ExperimentPolicy> experiment_policy_from_string(std::string_view s) {
    for (auto p : kAllExperimentPolicies) {
        if (to_string(p) == s) {
            return p;
        }
    }
    return std::nullopt;
}

ReplayResult replay_naive(const Config& config, const Trace& trace) {
    ReplayResult result;
    result.policy = std::string(to_string(ExperimentPolicy::NaiveSingleFeed));
    const Timestamp origin = trace.manifest.time_origin;
    std::optional<std::string> session;
    std::vector<NaiveState> pairs(config.pairs.size());

    for (const auto& r : trace.records) {
        Timestamp ingress = origin + Nanos{r.ingress_ns};
        switch (r.kind) {
        case RecordKind::Lifecycle:
            ++result.events;
            if (r.source != kPrimary) {
                break;
            }
            if (r.connect) {
                session = r.session_id;
            } else if (session == r.session_id) {
                session.reset();
            }
            for (auto& p : pairs) {
                p.latest.reset();
            }
            break;
        case RecordKind::Quote: {
            ++result.events;
            if (r.source != kPrimary) {
                break;
            }
            auto decoded = decode_quote(r.frame, r.source, ingress, config);
            if (auto* q = std::get_if<QuoteReceived>(&decoded)) {
                const Quote& quote = q->quote;
                bool usable = session && quote.session_id == *session && quote.bid > 0 &&
                              quote.ask > quote.bid;
                if (usable) {
                    pairs[quote.pair].latest = quote;
                }
            } else if (std::holds_alternative<AdapterReject>(decoded)) {
                ++result.adapter_rejects;
            }
            break;
        }
        case RecordKind::Rate:
        case RecordKind::Tick:
            ++result.events;
            break;
        case RecordKind::Sample:
            for (PairIndex p : trace.manifest.pairs) {
                SampleRow row;
                row.offset_ns = r.processing_ns;
                row.pair = p;
                if (const auto& q = pairs[p].latest) {
                    row.available = true;
                    row.status = Status::Degraded;
                    row.reason = Reason::SingleSourceSelected;
                    row.bid = q->bid;
                    row.ask = q->ask;
                    row.valid_until_ns = (quote_expiry(*q, config.engine) - origin).count();
                    row.contributes[kPrimary] = true;
                } else {
                    row.reason = session ? Reason::NoQuote : Reason::SourceDisconnected;
                }
                result.samples.push_back(row);
            }
            break;
        }
    }
    return result;
}

ReplayResult run_policy(const Config& config, const Trace& trace, ExperimentPolicy policy) {
    switch (policy) {
    case ExperimentPolicy::NaiveSingleFeed:
        return replay_naive(config, trace);
    case ExperimentPolicy::ValidatedSingleFeed:
        return replay_trace(config, trace, SpotPolicy::ValidatedSingleFeed);
    case ExperimentPolicy::StrictQuorum:
        return replay_trace(config, trace, SpotPolicy::StrictQuorum);
    case ExperimentPolicy::PriorityFailover:
        return replay_trace(config, trace, SpotPolicy::PriorityFailover);
    }
    return {};
}

}
