#include "fxquorum/clock/time_format.hpp"
#include "fxquorum/pricing/decimal.hpp"
#include "fxquorum/simulation/random.hpp"
#include "fxquorum/simulation/trace.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>

namespace fxq {

namespace {

using nlohmann::ordered_json;

constexpr std::int64_t kMs = 1'000'000;

struct Pending {
    TraceRecord record;
    std::uint64_t insertion = 0;
};

class LatentPath {
public:
    LatentPath(const Scenario& sc, PairIndex pair, std::uint64_t seed) {
        Stream stream(seed, "latent/" + std::to_string(pair));
        auto steps = static_cast<std::size_t>(sc.duration_ms) + 2;
        ticks_.resize(steps);
        double sigma = sc.volatility_bps_per_sqrt_s / 10'000.0 * std::sqrt(0.001);
        double p = static_cast<double>(sc.start_ticks.at(pair));
        for (std::size_t ms = 0; ms < steps; ++ms) {
            if (ms > 0) {
                double s = sigma;
                for (const auto& f : sc.faults) {
                    if (f.kind == FaultKind::VolatilityRegime && f.applies_to_pair(pair) &&
                        f.covers(static_cast<std::int64_t>(ms))) {
                        s *= f.multiplier;
                    }
                }
                p *= std::exp(s * stream.normal() - 0.5 * s * s);
            }
            for (const auto& f : sc.faults) {
                if (f.kind == FaultKind::Jump && f.applies_to_pair(pair) &&
                    static_cast<std::int64_t>(ms) == f.start_ms) {
                    p *= 1.0 + f.jump_bps / 10'000.0;
                }
            }
            ticks_[ms] = p;
        }
    }

    double at_ns(std::int64_t ns) const {
        auto ms =
            std::clamp<std::int64_t>(ns / kMs, 0, static_cast<std::int64_t>(ticks_.size()) - 1);
        return ticks_[static_cast<std::size_t>(ms)];
    }

private:
    std::vector<double> ticks_;
};

std::string session_name(const Config& config, SourceIndex s, int generation) {
    char buf[96];
    std::snprintf(buf, sizeof buf, "%s-%04d", config.engine.sources[s].c_str(), generation);
    return buf;
}

class Generator {
public:
    Generator(const Config& config, const Scenario& sc, std::uint64_t seed, Timestamp origin)
        : config_(config), sc_(sc), seed_(seed), origin_(origin) {
        for (PairIndex p : sc.pairs) {
            paths_.emplace(p, LatentPath(sc, p, seed));
        }
    }

    Trace run() {
        emit_lifecycle();
        emit_rates();
        for (PairIndex p : sc_.pairs) {
            for (SourceIndex s = 0; s < kSourceCount; ++s) {
                emit_quotes(s, p);
            }
        }
        emit_ticks_and_samples();

        std::stable_sort(pending_.begin(), pending_.end(), [](const Pending& a, const Pending& b) {
            if (a.record.processing_ns != b.record.processing_ns) {
                return a.record.processing_ns < b.record.processing_ns;
            }
            if (a.record.kind != b.record.kind) {
                return a.record.kind < b.record.kind;
            }
            if (a.record.ingress_ns != b.record.ingress_ns) {
                return a.record.ingress_ns < b.record.ingress_ns;
            }
            return a.insertion < b.insertion;
        });

        Trace trace;
        trace.records.reserve(pending_.size());
        std::uint64_t index = 0;
        for (auto& p : pending_) {
            p.record.index = index++;
            trace.records.push_back(std::move(p.record));
        }
        trace.truth = build_truth();
        trace.manifest = build_manifest();
        return trace;
    }

private:
    void push(TraceRecord r) { pending_.push_back({std::move(r), next_insertion_++}); }

    std::int64_t stalled(std::int64_t processing_ns) const {
        for (const auto& f : sc_.faults) {
            if (f.kind == FaultKind::Stall && f.covers(processing_ns / kMs)) {
                return f.end_ms * kMs;
            }
        }
        return processing_ns;
    }

    void lifecycle(SourceIndex s, std::int64_t ms, bool connect, int generation) {
        TraceRecord r;
        r.kind = RecordKind::Lifecycle;
        r.source = s;
        r.connect = connect;
        r.session_id = session_name(config_, s, generation);
        r.ingress_ns = ms * kMs;
        r.processing_ns = stalled(ms * kMs);
        push(std::move(r));
    }

    void emit_lifecycle() {
        for (SourceIndex s = 0; s < kSourceCount; ++s) {
            int generation = 1;
            lifecycle(s, 0, true, generation);
            std::vector<const FaultSpec*> outages;
            for (const auto& f : sc_.faults) {
                if (f.kind == FaultKind::Disconnect && f.applies_to(s)) {
                    outages.push_back(&f);
                }
            }
            std::sort(outages.begin(), outages.end(),
                      [](auto* a, auto* b) { return a->start_ms < b->start_ms; });
            for (const auto* f : outages) {
                lifecycle(s, f->start_ms, false, generation);
                if (f->end_ms <= sc_.duration_ms) {
                    lifecycle(s, f->end_ms, true, ++generation);
                }
            }
        }
    }

    int generation_at(SourceIndex s, std::int64_t ms) const {
        int gen = 1;
        for (const auto& f : sc_.faults) {
            if (f.kind == FaultKind::Disconnect && f.applies_to(s) && ms >= f.end_ms) {
                ++gen;
            }
        }
        return gen;
    }

    bool disconnected(SourceIndex s, std::int64_t ms) const {
        return std::any_of(sc_.faults.begin(), sc_.faults.end(), [&](const FaultSpec& f) {
            return f.kind == FaultKind::Disconnect && f.applies_to(s) && f.covers(ms);
        });
    }

    void emit_rates() {
        std::uint64_t version = 0;
        for (std::int64_t ms = 0; ms <= sc_.duration_ms; ms += sc_.rate_refresh_ms) {
            bool frozen =
                std::any_of(sc_.faults.begin(), sc_.faults.end(), [&](const FaultSpec& f) {
                    return f.kind == FaultKind::RateFreeze && f.covers(ms);
                });
            if (frozen) {
                continue;
            }
            ordered_json rates = ordered_json::object();
            std::vector<std::string> ccys;
            for (const auto& p : config_.pairs) {
                ccys.push_back(p.base);
                ccys.push_back(p.quote);
            }
            std::sort(ccys.begin(), ccys.end());
            ccys.erase(std::unique(ccys.begin(), ccys.end()), ccys.end());
            for (const auto& c : ccys) {
                rates[c] = c == "EUR"   ? "0.0250"
                           : c == "USD" ? "0.0400"
                           : c == "CAD" ? "0.0300"
                           : c == "JPY" ? "0.0050"
                                        : "0.0200";
            }
            ordered_json frame{{"type", "rate_snapshot"},
                               {"schema_version", 1},
                               {"version", ++version},
                               {"as_of", format_utc(origin_ + Millis{ms})},
                               {"rates", rates}};
            TraceRecord r;
            r.kind = RecordKind::Rate;
            r.ingress_ns = ms * kMs;
            r.processing_ns = stalled(ms * kMs);
            r.frame = frame.dump();
            push(std::move(r));
        }
    }

    const FaultSpec* active(FaultKind kind, SourceIndex s, PairIndex p, std::int64_t ms) const {
        for (const auto& f : sc_.faults) {
            if (f.kind == kind && f.applies_to(s) && f.applies_to_pair(p) && f.covers(ms)) {
                return &f;
            }
        }
        return nullptr;
    }

    const FaultSpec* first_after(FaultKind kind, SourceIndex s, PairIndex p, std::int64_t prev_ms,
                                 std::int64_t ms) const {
        for (const auto& f : sc_.faults) {
            if (f.kind == kind && f.applies_to(s) && f.applies_to_pair(p) && f.start_ms > prev_ms &&
                f.start_ms <= ms) {
                return &f;
            }
        }
        return nullptr;
    }

    void emit_quotes(SourceIndex s, PairIndex p) {
        const auto& pc = config_.pairs[p];
        Stream timing(seed_, "timing/" + std::to_string(s) + "/" + std::to_string(p));
        Stream noise(seed_, "noise/" + std::to_string(s) + "/" + std::to_string(p));
        std::int64_t phase_ns =
            static_cast<std::int64_t>(s) * 7 * kMs + static_cast<std::int64_t>(p) * 3 * kMs;
        std::int64_t source_lag_ns = static_cast<std::int64_t>(s) * 2 * kMs;
        std::uint64_t sequence = 0;
        int current_gen = 1;
        std::int64_t prev_ms = -1;
        std::optional<std::size_t> held_out_of_order;
        std::optional<TraceRecord> last_delivered;

        for (std::int64_t k = 0;; ++k) {
            std::int64_t gen_ns =
                phase_ns + k * sc_.quote_interval_ms * kMs + timing.between(0, 4 * kMs);
            std::int64_t gen_ms = gen_ns / kMs;
            if (gen_ms >= sc_.duration_ms) {
                break;
            }
            std::int64_t net_ns = timing.between(kMs, 3 * kMs);
            std::int64_t queue_ns = timing.between(0, kMs / 2);
            double noise_draw =
                static_cast<double>(noise.between(-sc_.noise_ticks, sc_.noise_ticks));

            if (disconnected(s, gen_ms)) {
                prev_ms = gen_ms;
                continue;
            }
            int gen = generation_at(s, gen_ms);
            if (gen != current_gen) {
                current_gen = gen;
                sequence = 0;
                last_delivered.reset();
            }
            ++sequence;
            bool gap = first_after(FaultKind::SequenceGap, s, p, prev_ms, gen_ms) != nullptr;
            bool frozen = active(FaultKind::Freeze, s, p, gen_ms) != nullptr;
            const FaultSpec* dup = first_after(FaultKind::Duplicate, s, p, prev_ms, gen_ms);
            const FaultSpec* ooo = first_after(FaultKind::OutOfOrder, s, p, prev_ms, gen_ms);
            const FaultSpec* bad = first_after(FaultKind::InvalidPrice, s, p, prev_ms, gen_ms);
            const FaultSpec* stale = active(FaultKind::StaleTimestamp, s, p, gen_ms);
            const FaultSpec* future = active(FaultKind::FutureTimestamp, s, p, gen_ms);
            const FaultSpec* wide = active(FaultKind::WideSpread, s, p, gen_ms);
            const FaultSpec* offset = active(FaultKind::PriceOffset, s, p, gen_ms);
            const FaultSpec* jitter = active(FaultKind::Jitter, s, p, gen_ms);
            prev_ms = gen_ms;

            if (dup && last_delivered) {
                TraceRecord copy = *last_delivered;
                copy.ingress_ns = gen_ns + net_ns;
                copy.processing_ns = stalled(copy.ingress_ns + queue_ns);
                push(std::move(copy));
            }
            if (frozen || gap) {
                continue;
            }

            double reference = paths_.at(p).at_ns(gen_ns - source_lag_ns);
            if (offset) {
                auto it = offset->offsets_bps.find(s);
                if (it != offset->offsets_bps.end()) {
                    reference *= 1.0 + it->second / 10'000.0;
                }
            }
            if (jitter) {
                auto it = jitter->offsets_bps.find(s);
                if (it != jitter->offsets_bps.end()) {
                    double sign = k % 2 == 0 ? 1.0 : -1.0;
                    reference *= 1.0 + sign * it->second / 10'000.0;
                }
            }
            auto mid = static_cast<std::int64_t>(std::llround(reference + noise_draw));
            std::int64_t half =
                wide ? (wide->spread_ticks + 1) / 2 : 2 + static_cast<std::int64_t>(s);
            std::string bid = format_decimal(mid - half, pc.decimals);
            std::string ask = format_decimal(mid + half, pc.decimals);
            if (bad) {
                if (bad->variant == "crossed") {
                    std::swap(bid, ask);
                } else if (bad->variant == "zero") {
                    bid = format_decimal(0, pc.decimals);
                } else if (bad->variant == "precision") {
                    bid += '1';
                } else {
                    bid.insert(bid.begin(), '-');
                }
            }
            std::int64_t ts_ns = gen_ns;
            if (stale) {
                ts_ns -= stale->shift_ms * kMs;
            }
            if (future) {
                ts_ns += future->shift_ms * kMs;
            }

            ordered_json frame{{"type", "quote"},
                               {"schema_version", 1},
                               {"source_id", config_.engine.sources[s]},
                               {"session_id", session_name(config_, s, current_gen)},
                               {"pair", pc.symbol},
                               {"sequence", sequence},
                               {"source_timestamp", format_utc(origin_ + Nanos{ts_ns})},
                               {"bid", bid},
                               {"ask", ask}};
            TraceRecord r;
            r.kind = RecordKind::Quote;
            r.source = s;
            r.ingress_ns = gen_ns + net_ns;
            r.processing_ns = stalled(r.ingress_ns + queue_ns);
            r.frame = frame.dump();
            last_delivered = r;

            if (held_out_of_order) {
                auto& held = pending_[*held_out_of_order].record;
                held.processing_ns = std::max(held.processing_ns, r.processing_ns + 1000);
                held.ingress_ns = std::max(held.ingress_ns, r.ingress_ns + 1000);
                held_out_of_order.reset();
            }
            push(std::move(r));
            if (ooo) {
                held_out_of_order = pending_.size() - 1;
            }
        }
    }

    void emit_ticks_and_samples() {
        std::int64_t tick_ns = config_.engine.expiry_tick.count() * kMs;
        for (std::int64_t ns = tick_ns; ns <= sc_.duration_ms * kMs; ns += tick_ns) {
            if (stalled(ns) != ns) {
                continue;
            }
            TraceRecord r;
            r.kind = RecordKind::Tick;
            r.ingress_ns = r.processing_ns = ns;
            push(std::move(r));
        }
        for (std::int64_t ms = 0; ms <= sc_.duration_ms; ms += sc_.sample_interval_ms) {
            TraceRecord r;
            r.kind = RecordKind::Sample;
            r.ingress_ns = r.processing_ns = ms * kMs;
            push(std::move(r));
        }
    }

    std::vector<TruthRecord> build_truth() const {
        std::vector<TruthRecord> out;
        for (std::int64_t ms = 0; ms <= sc_.duration_ms; ms += sc_.sample_interval_ms) {
            for (PairIndex p : sc_.pairs) {
                TruthRecord t;
                t.offset_ns = ms * kMs;
                t.pair = p;
                t.reference_mid_ticks = paths_.at(p).at_ns(ms * kMs);
                for (const auto& f : sc_.faults) {
                    if (f.covers(ms) && f.applies_to_pair(p)) {
                        std::string label = f.label;
                        for (auto s : f.sources) {
                            label += ":" + config_.engine.sources[s];
                        }
                        t.active_faults.push_back(std::move(label));
                    }
                }
                out.push_back(std::move(t));
            }
        }
        return out;
    }

    TraceManifest build_manifest() const {
        TraceManifest m;
        m.trace_id =
            sc_.name + "-seed" + std::to_string(seed_) + "-" + std::string(kGeneratorVersion);
        m.scenario = sc_.name;
        m.seed = seed_;
        m.time_origin = origin_;
        m.config_hash = config_hash(config_);
        m.duration_ms = sc_.duration_ms;
        m.sample_interval_ms = sc_.sample_interval_ms;
        m.warmup_ms = sc_.warmup_ms;
        m.pairs = sc_.pairs;
        for (const auto& f : sc_.faults) {
            m.faults.push_back(
                {std::string(to_string(f.kind)), f.label, f.sources, f.pair, f.start_ms, f.end_ms});
        }
        return m;
    }

    const Config& config_;
    const Scenario& sc_;
    std::uint64_t seed_;
    Timestamp origin_;
    std::map<PairIndex, LatentPath> paths_;
    std::vector<Pending> pending_;
    std::uint64_t next_insertion_ = 0;
};

}

Trace generate_trace(const Config& config, const Scenario& scenario, std::uint64_t seed,
                     Timestamp origin) {
    return Generator(config, scenario, seed, origin).run();
}

}
