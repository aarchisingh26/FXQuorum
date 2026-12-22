#include "fxquorum/experiment/replay.hpp"

#include "fxquorum/engine/engine.hpp"
#include "fxquorum/feed/decoder.hpp"
#include "fxquorum/pricing/decimal.hpp"

#include <sstream>

namespace fxq {

namespace {

class OutcomeRecorder final : public EngineObserver {
public:
    explicit OutcomeRecorder(std::vector<QuoteOutcome>& out) : out_(out) {}
    std::int64_t now_ns = 0;

    void on_quote(SourceIndex s, PairIndex p, Outcome o, Reason r) override {
        out_.push_back({now_ns, s, p, o, r});
    }

private:
    std::vector<QuoteOutcome>& out_;
};

int sampled_tenor(const Config& config) {
    const auto& t = config.pricing.tenors_days;
    return std::find(t.begin(), t.end(), 90) != t.end() ? 90 : t.front();
}

}

ReplayResult replay_trace(const Config& config, const Trace& trace, SpotPolicy policy) {
    ReplayResult result;
    result.policy = std::string(to_string(policy));
    OutcomeRecorder recorder(result.outcomes);
    SnapshotStore store;
    Engine engine(config, policy, trace.manifest.trace_id, store, &recorder);
    const Timestamp origin = trace.manifest.time_origin;
    const int tenor = sampled_tenor(config);
    std::vector<std::array<std::int64_t, kSourceCount>> feed_mid(config.pairs.size());
    std::vector<std::array<std::int64_t, kSourceCount>> feed_ts(
        config.pairs.size(), std::array<std::int64_t, kSourceCount>{-1, -1, -1});

    for (const auto& r : trace.records) {
        Timestamp now = origin + Nanos{r.processing_ns};
        Timestamp ingress = origin + Nanos{r.ingress_ns};
        recorder.now_ns = r.processing_ns;
        switch (r.kind) {
        case RecordKind::Lifecycle:
            if (r.connect) {
                engine.apply(SourceConnected{r.source, r.session_id, ingress}, now);
            } else {
                engine.apply(SourceDisconnected{r.source, r.session_id, ingress, "trace"}, now);
            }
            ++result.events;
            break;
        case RecordKind::Quote: {
            auto decoded = decode_quote(r.frame, r.source, ingress, config);
            if (auto* q = std::get_if<QuoteReceived>(&decoded)) {
                feed_mid[q->quote.pair][q->quote.source] = q->quote.twice_mid();
                feed_ts[q->quote.pair][q->quote.source] = (q->quote.source_time - origin).count();
                engine.apply(*q, now);
            } else if (auto* rej = std::get_if<QuoteRejected>(&decoded)) {
                engine.apply(*rej, now);
            } else {
                ++result.adapter_rejects;
            }
            ++result.events;
            break;
        }
        case RecordKind::Rate:
            std::visit([&](const auto& e) { engine.apply(e, now); },
                       decode_rate_snapshot(r.frame, ingress, config));
            ++result.events;
            break;
        case RecordKind::Tick:
            engine.apply(ExpiryTick{now}, now);
            ++result.events;
            break;
        case RecordKind::Sample: {
            auto bundle = store.load();
            for (PairIndex p : trace.manifest.pairs) {
                const auto& ps = bundle->pairs[p];
                SampleRow row;
                row.offset_ns = r.processing_ns;
                row.pair = p;
                row.version = ps.version;
                row.agreement_centi_bps = ps.spot.agreement_centi_bps;
                row.expired_view = ps.spot.available() && now >= ps.spot.valid_until;
                row.available = ps.spot.available() && !row.expired_view;
                row.status = row.available ? ps.spot.status : Status::Unavailable;
                row.reason = row.expired_view ? Reason::SnapshotExpired : ps.spot.reason;
                if (row.available) {
                    row.bid = ps.spot.bid;
                    row.ask = ps.spot.ask;
                    row.valid_until_ns = (ps.spot.valid_until - origin).count();
                    for (const auto& c : ps.spot.contributors) {
                        row.contributes[c.source] = true;
                    }
                }
                for (const auto& e : ps.spot.excluded) {
                    row.source_reason[e.source] = e.reason;
                }
                if (const auto* f = ps.forward(tenor)) {
                    bool f_expired = f->available() && now >= f->valid_until;
                    row.forward_available = f->available() && !f_expired;
                    row.forward_reason = f_expired ? Reason::SnapshotExpired : f->reason;
                    if (row.forward_available && f->price) {
                        row.forward_mid = f->price->mid;
                        row.forward_points_milli_pips = f->price->points_milli_pips;
                    }
                }
                row.feed_twice_mid = feed_mid[p];
                row.feed_source_ns = feed_ts[p];
                result.samples.push_back(row);
            }
            break;
        }
        }
    }
    return result;
}

std::string samples_csv_header() {
    return "policy,offset_ns,pair,status,reason,available,expired_view,bid,ask,mid_ticks_x2,"
           "valid_until_ns,version,contrib_a,contrib_b,contrib_c,reason_a,reason_b,reason_c,"
           "forward_available,forward_reason";
}

std::string sample_csv_row(const Config& config, const std::string& policy, const SampleRow& r) {
    const auto& pc = config.pairs[r.pair];
    std::ostringstream out;
    out << policy << ',' << r.offset_ns << ',' << pc.symbol << ',' << to_string(r.status) << ','
        << to_string(r.reason) << ',' << (r.available ? 1 : 0) << ',' << (r.expired_view ? 1 : 0)
        << ',';
    if (r.available) {
        out << format_decimal(r.bid, pc.decimals) << ',' << format_decimal(r.ask, pc.decimals)
            << ',' << (r.bid + r.ask) << ',' << r.valid_until_ns;
    } else {
        out << ",,,";
    }
    out << ',' << r.version;
    for (bool c : r.contributes) {
        out << ',' << (c ? 1 : 0);
    }
    for (Reason reason : r.source_reason) {
        out << ',' << (reason == Reason::None ? "" : to_string(reason));
    }
    out << ',' << (r.forward_available ? 1 : 0) << ',' << to_string(r.forward_reason);
    return out.str();
}

}
