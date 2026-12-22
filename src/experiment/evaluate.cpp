#include "fxquorum/experiment/evaluate.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <sstream>

namespace fxq {

namespace {

using json = nlohmann::ordered_json;
constexpr std::int64_t kMs = 1'000'000;

bool target_state(ExperimentPolicy policy, const SampleRow& s) {
    if (!s.available) {
        return false;
    }
    return policy != ExperimentPolicy::StrictQuorum || s.status == Status::Healthy;
}

bool lineage_ok(ExperimentPolicy policy, const SampleRow& s) {
    auto n = std::count(s.contributes.begin(), s.contributes.end(), true);
    switch (policy) {
    case ExperimentPolicy::StrictQuorum:
        return n >= 2;
    case ExperimentPolicy::NaiveSingleFeed:
    case ExperimentPolicy::ValidatedSingleFeed:
        return n == 1 && s.contributes[0];
    case ExperimentPolicy::PriorityFailover:
        return n == 1;
    }
    return false;
}

void add_sample(SampleCounts& c, const SampleRow& s, double reference_mid, ExperimentPolicy policy,
                const EvaluationOptions& opt) {
    ++c.eligible;
    if (!s.available) {
        return;
    }
    ++c.available;
    double mid = static_cast<double>(s.bid + s.ask) / 2.0;
    double error = 10'000.0 * std::abs(mid - reference_mid) / reference_mid;
    c.errors_bps.push_back(error);
    bool error_bad = error > opt.error_threshold_bps;
    bool stale = s.offset_ns >= s.valid_until_ns;
    bool structural = s.bid <= 0 || s.ask <= s.bid;
    bool lineage = !lineage_ok(policy, s);
    c.error_violations += error_bad ? 1 : 0;
    c.stale_violations += stale ? 1 : 0;
    c.structural_violations += structural ? 1 : 0;
    c.lineage_violations += lineage ? 1 : 0;
    if (error_bad || stale || structural || lineage) {
        ++c.bad_available;
    }
}

std::string optional_text(const std::optional<std::int64_t>& v) {
    return v.has_value() ? std::to_string(v.value()) : std::string();
}

bool window_applies(const FaultWindow& w, PairIndex pair) {
    return !w.pair || *w.pair == pair;
}

bool is_source_fault(const FaultWindow& w) {
    return w.kind != "jump" && w.kind != "rate_freeze" && w.kind != "volatility_regime";
}

std::int64_t scored_end_ms(const FaultWindow& w, const EvaluationOptions& opt) {
    return w.kind == "jump" ? w.start_ms + opt.healthy_grace_ms : w.end_ms;
}

json ratio(std::uint64_t num, std::uint64_t den) {
    if (den == 0) {
        return nullptr;
    }
    return static_cast<double>(num) / static_cast<double>(den);
}

}

std::optional<ErrorSummary> summarize_errors(std::vector<double> errors) {
    if (errors.empty()) {
        return std::nullopt;
    }
    std::sort(errors.begin(), errors.end());
    auto rank = [&](double q) {
        auto idx = static_cast<std::size_t>(std::ceil(q * static_cast<double>(errors.size())));
        return errors[std::clamp<std::size_t>(idx, 1, errors.size()) - 1];
    };
    return ErrorSummary{rank(0.5), rank(0.95), rank(0.99), errors.back()};
}

PolicyEvaluation evaluate(const Config& config, const Trace& trace, const ReplayResult& result,
                          ExperimentPolicy policy, const EvaluationOptions& opt) {
    const auto& m = trace.manifest;
    PolicyEvaluation ev;
    ev.policy = result.policy;

    std::map<std::pair<std::int64_t, PairIndex>, double> truth;
    for (const auto& t : trace.truth) {
        truth[{t.offset_ns, t.pair}] = t.reference_mid_ticks;
    }

    for (const auto& w : m.faults) {
        ev.windows.push_back({w.label,
                              w.kind,
                              {},
                              w.pair ? config.pairs[*w.pair].symbol : "",
                              w.start_ms,
                              w.end_ms,
                              {},
                              false,
                              std::nullopt,
                              false});
        for (auto s : w.sources) {
            ev.windows.back().sources.push_back(config.engine.sources[s]);
        }
    }

    const std::int64_t warmup_ns = m.warmup_ms * kMs;
    std::vector<std::vector<const SampleRow*>> by_pair(config.pairs.size());

    for (const auto& s : result.samples) {
        if (s.offset_ns < warmup_ns) {
            continue;
        }
        auto it = truth.find({s.offset_ns, s.pair});
        if (it == truth.end()) {
            throw std::runtime_error("no truth for sample at " + std::to_string(s.offset_ns) +
                                     "ns");
        }
        by_pair[s.pair].push_back(&s);
        double ref = it->second;
        add_sample(ev.whole_run, s, ref, policy, opt);

        std::int64_t t_ms = s.offset_ns / kMs;
        bool any_fault = false;
        std::int64_t recent_end = -1;
        for (std::size_t i = 0; i < m.faults.size(); ++i) {
            const auto& w = m.faults[i];
            if (!window_applies(w, s.pair)) {
                continue;
            }
            bool inside = t_ms >= w.start_ms && t_ms < scored_end_ms(w, opt);
            if (inside) {
                add_sample(ev.windows[i].counts, s, ref, policy, opt);
            }
            if (is_source_fault(w)) {
                any_fault |= inside;
                if (w.end_ms <= t_ms) {
                    recent_end = std::max(recent_end, w.end_ms);
                }
            }
        }
        bool in_grace = recent_end >= 0 && t_ms < recent_end + opt.healthy_grace_ms;
        if (!any_fault && !in_grace) {
            add_sample(ev.healthy, s, ref, policy, opt);
        }

        for (SourceIndex src = 0; src < kSourceCount; ++src) {
            bool labeled = false;
            for (const auto& w : m.faults) {
                if ((w.kind == "price_offset" || w.kind == "jitter") && window_applies(w, s.pair) &&
                    t_ms >= w.start_ms && t_ms < w.end_ms &&
                    std::find(w.sources.begin(), w.sources.end(), src) != w.sources.end()) {
                    labeled = true;
                }
            }
            bool predicted = s.source_reason[src] == Reason::OutlierRelativeToQuorum;
            auto& c = ev.outlier_detection;
            (predicted ? (labeled ? c.tp : c.fp) : (labeled ? c.fn : c.tn))++;
        }
    }

    for (std::size_t i = 0; i < m.faults.size(); ++i) {
        const auto& w = m.faults[i];
        auto& out = ev.windows[i];
        std::int64_t start_ns = w.start_ms * kMs;
        std::int64_t end_ns = w.end_ms * kMs;
        std::int64_t settle_ns = opt.recovery_samples * m.sample_interval_ms * kMs;
        std::optional<std::int64_t> worst;
        bool censored = false;
        bool disrupted = false;
        for (PairIndex p = 0; p < config.pairs.size(); ++p) {
            if (!window_applies(w, p) || by_pair[p].empty()) {
                continue;
            }
            const auto& rows = by_pair[p];
            for (const auto* r : rows) {
                if (r->offset_ns >= start_ns && r->offset_ns < end_ns + settle_ns &&
                    !target_state(policy, *r)) {
                    disrupted = true;
                }
            }
            std::optional<std::int64_t> found;
            int run = 0;
            for (std::size_t k = 0; k < rows.size(); ++k) {
                if (rows[k]->offset_ns < end_ns) {
                    continue;
                }
                run = target_state(policy, *rows[k]) ? run + 1 : 0;
                if (run == opt.recovery_samples) {
                    found =
                        rows[k + 1 - static_cast<std::size_t>(opt.recovery_samples)]->offset_ns -
                        end_ns;
                    break;
                }
            }
            if (!found) {
                censored = true;
            } else if (!worst || *found > *worst) {
                worst = found;
            }
        }
        out.disrupted = disrupted;
        out.censored = censored;
        if (worst && !censored) {
            out.recovery_ms = *worst / kMs;
        }
    }
    return ev;
}

json counts_json(const SampleCounts& c) {
    json errors = nullptr;
    if (auto e = summarize_errors(c.errors_bps)) {
        errors = {{"median", e->median}, {"p95", e->p95}, {"p99", e->p99}, {"max", e->max}};
    }
    return {{"eligible_samples", c.eligible},
            {"available_samples", c.available},
            {"unavailable_samples", c.unavailable()},
            {"bad_available_samples", c.bad_available},
            {"violations",
             {{"error_over_threshold", c.error_violations},
              {"stale_contributor", c.stale_violations},
              {"structural", c.structural_violations},
              {"lineage", c.lineage_violations}}},
            {"availability", ratio(c.available, c.eligible)},
            {"bad_quote_rate_given_available", ratio(c.bad_available, c.available)},
            {"unsafe_output_fraction", ratio(c.bad_available, c.eligible)},
            {"withheld_fraction", ratio(c.unavailable(), c.eligible)},
            {"error_bps", errors}};
}

json evaluation_json(const PolicyEvaluation& e) {
    json windows = json::array();
    for (const auto& w : e.windows) {
        json recovery = nullptr;
        if (w.recovery_ms) {
            recovery = *w.recovery_ms;
        }
        windows.push_back({{"label", w.label},
                           {"kind", w.kind},
                           {"sources", w.sources},
                           {"pair", w.pair.empty() ? json(nullptr) : json(w.pair)},
                           {"start_ms", w.start_ms},
                           {"end_ms", w.end_ms},
                           {"disrupted", w.disrupted},
                           {"recovery_ms", recovery},
                           {"recovery_censored", w.censored},
                           {"samples", counts_json(w.counts)}});
    }
    auto healthy = counts_json(e.healthy);
    healthy["false_withdrawal_rate"] = ratio(e.healthy.unavailable(), e.healthy.eligible);
    const auto& c = e.outlier_detection;
    return {{"policy", e.policy},
            {"whole_run", counts_json(e.whole_run)},
            {"healthy_windows", healthy},
            {"fault_windows", windows},
            {"outlier_detection",
             {{"unit", "source-pair-sample after warm-up"},
              {"true_positive", c.tp},
              {"false_positive", c.fp},
              {"false_negative", c.fn},
              {"true_negative", c.tn},
              {"precision", ratio(c.tp, c.tp + c.fp)},
              {"recall", ratio(c.tp, c.tp + c.fn)}}}};
}

std::string fault_windows_csv(const std::vector<PolicyEvaluation>& evaluations) {
    std::ostringstream out;
    out << "policy,label,kind,sources,pair,start_ms,end_ms,eligible_samples,available_samples,"
           "bad_available_samples,disrupted,recovery_ms,recovery_censored\n";
    for (const auto& e : evaluations) {
        for (const auto& w : e.windows) {
            std::string sources;
            for (const auto& s : w.sources) {
                sources += (sources.empty() ? "" : "|") + s;
            }
            out << e.policy << ',' << w.label << ',' << w.kind << ',' << sources << ',' << w.pair
                << ',' << w.start_ms << ',' << w.end_ms << ',' << w.counts.eligible << ','
                << w.counts.available << ',' << w.counts.bad_available << ','
                << (w.disrupted ? 1 : 0) << ',' << optional_text(w.recovery_ms) << ','
                << (w.censored ? 1 : 0) << '\n';
        }
    }
    return out.str();
}

}
