#include "fxquorum/telemetry/metrics.hpp"

#include <cmath>
#include <limits>
#include <map>
#include <prometheus/counter.h>
#include <prometheus/family.h>
#include <prometheus/gauge.h>
#include <prometheus/histogram.h>
#include <prometheus/registry.h>
#include <prometheus/text_serializer.h>
#include <sstream>

#if defined(__APPLE__)
#include <mach/mach.h>
#endif
#include <fstream>
#include <sys/resource.h>

namespace fxq {

namespace {

using prometheus::Counter;
using prometheus::Family;
using prometheus::Gauge;
using prometheus::Histogram;

const Histogram::BucketBoundaries& latency_buckets() {
    static const Histogram::BucketBoundaries b{10e-6,  50e-6, 100e-6, 250e-6, 500e-6, 1e-3,
                                               2.5e-3, 5e-3,  10e-3,  25e-3,  50e-3,  100e-3};
    return b;
}

constexpr std::array<std::string_view, 5> kEventKinds{"connect", "disconnect", "quote", "rate",
                                                      "tick"};

std::size_t kind_index(std::string_view kind) {
    for (std::size_t i = 0; i < kEventKinds.size(); ++i) {
        if (kEventKinds[i] == kind) {
            return i;
        }
    }
    return kEventKinds.size() - 1;
}

double seconds(Nanos d) {
    return std::chrono::duration<double>(d).count();
}

struct ProcessStats {
    double resident_bytes = std::numeric_limits<double>::quiet_NaN();
    double cpu_seconds = 0.0;
    double threads = std::numeric_limits<double>::quiet_NaN();
};

ProcessStats process_stats() {
    ProcessStats s;
    rusage ru{};
    if (getrusage(RUSAGE_SELF, &ru) == 0) {
        s.cpu_seconds = static_cast<double>(ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) +
                        static_cast<double>(ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) / 1e6;
    }
#if defined(__APPLE__)
    mach_task_basic_info info{};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info),
                  &count) == KERN_SUCCESS) {
        s.resident_bytes = static_cast<double>(info.resident_size);
    }
    thread_act_array_t threads = nullptr;
    mach_msg_type_number_t thread_count = 0;
    if (task_threads(mach_task_self(), &threads, &thread_count) == KERN_SUCCESS) {
        s.threads = thread_count;
        for (mach_msg_type_number_t i = 0; i < thread_count; ++i) {
            mach_port_deallocate(mach_task_self(), threads[i]);
        }
        vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(threads),
                      thread_count * sizeof(thread_act_t));
    }
#else
    std::ifstream status("/proc/self/status");
    std::string key;
    while (status >> key) {
        if (key == "VmRSS:") {
            double kb = 0;
            status >> kb;
            s.resident_bytes = kb * 1024.0;
        } else if (key == "Threads:") {
            status >> s.threads;
        }
    }
#endif
    return s;
}

}

struct Metrics::Impl {
    const Config& config;
    std::shared_ptr<prometheus::Registry> registry = std::make_shared<prometheus::Registry>();

    Family<Counter>& ingress;
    Family<Counter>& validation;
    Family<Gauge>& provider_eligible;
    Family<Gauge>& quote_age;
    Family<Gauge>& quorum_size;
    Family<Gauge>& pair_available;
    Family<Gauge>& pair_status;
    Family<Counter>& decisions;
    Family<Counter>& publications;
    Family<Gauge>& forward_available;
    Family<Gauge>& rate_age;
    Family<Gauge>& queue_depth;
    Family<Counter>& overload;
    Family<Histogram>& queue_wait;
    Family<Histogram>& processing;
    Family<Counter>& expired_reads;
    Family<Histogram>& http_duration;
    Family<Gauge>& sse_subscribers;
    Family<Counter>& sse_dropped;
    Family<Gauge>& process;

    std::array<Histogram*, kEventKinds.size()> queue_wait_by_kind{};
    std::array<Histogram*, kEventKinds.size()> processing_by_kind{};
    std::vector<std::array<std::array<std::array<Counter*, kReasonCount>, 3>, kSourceCount>>
        validation_cache;
    std::vector<std::array<std::array<Counter*, kReasonCount>, 3>> decision_cache;
    std::vector<std::uint64_t> seen_spot_version;
    std::vector<std::uint64_t> seen_forward_revision;

    std::mutex request_mutex;
    std::map<std::pair<std::string, std::string>, Histogram*> http_cache;
    std::array<std::array<Counter*, 8>, kSourceCount> ingress_cache{};
    std::mutex ingress_mutex;

    std::mutex scrape_mutex;
    std::uint64_t last_overloads = 0;
    std::uint64_t last_expired_spot = 0;
    std::uint64_t last_expired_forward = 0;
    std::uint64_t last_sse_slow = 0;
    std::uint64_t last_sse_gone = 0;
    std::uint64_t last_sse_full = 0;

    explicit Impl(const Config& c)
        : config(c), ingress(prometheus::BuildCounter()
                                 .Name("fxq_ingress_events_total")
                                 .Help("Events received at the adapter boundary")
                                 .Register(*registry)),
          validation(prometheus::BuildCounter()
                         .Name("fxq_quote_validation_total")
                         .Help("Quote events by primary outcome and reason")
                         .Register(*registry)),
          provider_eligible(prometheus::BuildGauge()
                                .Name("fxq_provider_eligible")
                                .Help("1 if the source is active and fresh for the pair")
                                .Register(*registry)),
          quote_age(
              prometheus::BuildGauge()
                  .Name("fxq_source_quote_age_seconds")
                  .Help("Seconds since the last quote from the source for the pair; NaN before any")
                  .Register(*registry)),
          quorum_size(prometheus::BuildGauge()
                          .Name("fxq_quorum_size")
                          .Help("Contributing sources in the published spot snapshot")
                          .Register(*registry)),
          pair_available(prometheus::BuildGauge()
                             .Name("fxq_pair_available")
                             .Help("1 if the last published spot snapshot is available")
                             .Register(*registry)),
          pair_status(prometheus::BuildGauge()
                          .Name("fxq_pair_status")
                          .Help("One-hot pair status")
                          .Register(*registry)),
          decisions(prometheus::BuildCounter()
                        .Name("fxq_quorum_decisions_total")
                        .Help("Every evaluated spot decision")
                        .Register(*registry)),
          publications(prometheus::BuildCounter()
                           .Name("fxq_snapshot_publications_total")
                           .Help("Semantic spot or forward changes published")
                           .Register(*registry)),
          forward_available(prometheus::BuildGauge()
                                .Name("fxq_forward_available")
                                .Help("1 if the forward for the tenor is available")
                                .Register(*registry)),
          rate_age(prometheus::BuildGauge()
                       .Name("fxq_rate_snapshot_age_seconds")
                       .Help("Age of the current rate snapshot; NaN when none")
                       .Register(*registry)),
          queue_depth(prometheus::BuildGauge()
                          .Name("fxq_queue_depth")
                          .Help("Approximate engine queue occupancy")
                          .Register(*registry)),
          overload(prometheus::BuildCounter()
                       .Name("fxq_overload_total")
                       .Help("Events refused because the engine queue was full")
                       .Register(*registry)),
          queue_wait(prometheus::BuildHistogram()
                         .Name("fxq_queue_wait_seconds")
                         .Help("Trusted ingress to processing start")
                         .Register(*registry)),
          processing(prometheus::BuildHistogram()
                         .Name("fxq_event_processing_seconds")
                         .Help("Engine processing time per event, excluding queue wait")
                         .Register(*registry)),
          expired_reads(prometheus::BuildCounter()
                            .Name("fxq_snapshot_expired_reads_total")
                            .Help("Reads answered with an expiry view")
                            .Register(*registry)),
          http_duration(prometheus::BuildHistogram()
                            .Name("fxq_http_request_duration_seconds")
                            .Help("Non-streaming HTTP handler latency")
                            .Register(*registry)),
          sse_subscribers(prometheus::BuildGauge()
                              .Name("fxq_sse_subscribers")
                              .Help("Connected event stream clients")
                              .Register(*registry)),
          sse_dropped(prometheus::BuildCounter()
                          .Name("fxq_sse_dropped_clients_total")
                          .Help("Event stream clients that left or were dropped")
                          .Register(*registry)),
          process(prometheus::BuildGauge()
                      .Name("fxq_process")
                      .Help("Process resource indicators")
                      .Register(*registry)) {
        for (std::size_t k = 0; k < kEventKinds.size(); ++k) {
            std::string kind(kEventKinds[k]);
            queue_wait_by_kind[k] = &queue_wait.Add({{"kind", kind}}, latency_buckets());
            processing_by_kind[k] = &processing.Add({{"kind", kind}}, latency_buckets());
        }
        validation_cache.resize(c.pairs.size());
        decision_cache.resize(c.pairs.size());
        seen_spot_version.assign(c.pairs.size(), 0);
        seen_forward_revision.assign(c.pairs.size(), 0);
        for (const auto& p : c.pairs) {
            for (auto st : {Status::Healthy, Status::Degraded, Status::Unavailable}) {
                pair_status.Add({{"pair", p.symbol}, {"status", std::string(to_string(st))}})
                    .Set(0);
            }
            pair_available.Add({{"pair", p.symbol}}).Set(0);
            quorum_size.Add({{"pair", p.symbol}}).Set(0);
            for (int t : c.pricing.tenors_days) {
                forward_available.Add({{"pair", p.symbol}, {"tenor", std::to_string(t)}}).Set(0);
            }
        }
        overload.Add({{"kind", "engine_queue"}});
        expired_reads.Add({{"kind", "spot"}});
        expired_reads.Add({{"kind", "forward"}});
        for (const char* r : {"slow", "disconnected", "limit"}) {
            sse_dropped.Add({{"reason", r}});
        }
    }

    const std::string& pair_name(PairIndex p) const { return config.pairs[p].symbol; }
    const std::string& source_name(SourceIndex s) const { return config.engine.sources[s]; }
};

Metrics::Metrics(const Config& config) : impl_(std::make_unique<Impl>(config)) {}
Metrics::~Metrics() = default;

void Metrics::on_event(std::string_view kind, Nanos elapsed) {
    impl_->processing_by_kind[kind_index(kind)]->Observe(seconds(elapsed));
}

void Metrics::on_queue_wait(std::string_view kind, Nanos wait) {
    impl_->queue_wait_by_kind[kind_index(kind)]->Observe(seconds(std::max(wait, Nanos{0})));
}

void Metrics::on_quote(SourceIndex source, PairIndex pair, Outcome outcome, Reason reason) {
    auto& slot = impl_->validation_cache[pair][source][static_cast<std::size_t>(outcome)]
                                        [static_cast<std::size_t>(reason)];
    if (!slot) {
        slot = &impl_->validation.Add({{"source", impl_->source_name(source)},
                                       {"pair", impl_->pair_name(pair)},
                                       {"outcome", std::string(to_string(outcome))},
                                       {"reason", std::string(to_string(reason))}});
    }
    slot->Increment();
}

void Metrics::on_decision(PairIndex pair, const SpotDecision& d) {
    auto& slot = impl_->decision_cache[pair][static_cast<std::size_t>(d.status)]
                                      [static_cast<std::size_t>(d.reason)];
    if (!slot) {
        slot = &impl_->decisions.Add({{"pair", impl_->pair_name(pair)},
                                      {"status", std::string(to_string(d.status))},
                                      {"reason", std::string(to_string(d.reason))}});
    }
    slot->Increment();
}

void Metrics::on_publish(const std::shared_ptr<const SnapshotBundle>& bundle) {
    auto& m = *impl_;
    for (const auto& ps : bundle->pairs) {
        const auto& name = m.pair_name(ps.pair);
        if (ps.version != m.seen_spot_version[ps.pair]) {
            m.seen_spot_version[ps.pair] = ps.version;
            m.publications
                .Add({{"pair", name},
                      {"kind", "spot"},
                      {"status", std::string(to_string(ps.spot.status))}})
                .Increment();
        }
        if (ps.forward_revision != m.seen_forward_revision[ps.pair]) {
            m.seen_forward_revision[ps.pair] = ps.forward_revision;
            m.publications
                .Add({{"pair", name},
                      {"kind", "forward"},
                      {"status", std::string(to_string(ps.spot.status))}})
                .Increment();
        }
    }
}

void Metrics::on_request(std::string_view route, unsigned status, Nanos elapsed) {
    std::string status_class = std::to_string(status / 100) + "xx";
    std::lock_guard lock(impl_->request_mutex);
    auto key = std::make_pair(std::string(route), status_class);
    auto it = impl_->http_cache.find(key);
    if (it == impl_->http_cache.end()) {
        auto* h = &impl_->http_duration.Add({{"route", key.first}, {"status_class", status_class}},
                                            latency_buckets());
        it = impl_->http_cache.emplace(key, h).first;
    }
    it->second->Observe(seconds(elapsed));
}

void Metrics::on_ingress(SourceIndex source, std::string_view kind) {
    static constexpr std::array<std::string_view, 6> kIngressKinds{
        "quote", "rate", "connect", "disconnect", "adapter_reject", "other"};
    std::size_t k = 0;
    while (k + 1 < kIngressKinds.size() && kIngressKinds[k] != kind) {
        ++k;
    }
    std::lock_guard lock(impl_->ingress_mutex);
    auto& slot = impl_->ingress_cache[source][k];
    if (!slot) {
        slot = &impl_->ingress.Add(
            {{"source", impl_->source_name(source)}, {"kind", std::string(kIngressKinds[k])}});
    }
    slot->Increment();
}

std::string Metrics::scrape(const ScrapeInputs& in) {
    auto& m = *impl_;
    std::lock_guard lock(m.scrape_mutex);
    constexpr double nan = std::numeric_limits<double>::quiet_NaN();

    m.queue_depth.Add({}).Set(static_cast<double>(in.queue_depth));
    m.overload.Add({{"kind", "engine_queue"}})
        .Increment(static_cast<double>(in.overloads - m.last_overloads));
    m.last_overloads = in.overloads;
    m.expired_reads.Add({{"kind", "spot"}})
        .Increment(static_cast<double>(in.expired_spot_reads - m.last_expired_spot));
    m.expired_reads.Add({{"kind", "forward"}})
        .Increment(static_cast<double>(in.expired_forward_reads - m.last_expired_forward));
    m.last_expired_spot = in.expired_spot_reads;
    m.last_expired_forward = in.expired_forward_reads;

    if (in.server) {
        m.sse_subscribers.Add({}).Set(static_cast<double>(in.server->sse_subscribers));
        std::uint64_t gone = in.server->sse_disconnected -
                             std::min(in.server->sse_disconnected, in.server->sse_dropped_slow);
        m.sse_dropped.Add({{"reason", "slow"}})
            .Increment(static_cast<double>(in.server->sse_dropped_slow - m.last_sse_slow));
        m.sse_dropped.Add({{"reason", "disconnected"}})
            .Increment(static_cast<double>(gone - std::min(gone, m.last_sse_gone)));
        m.sse_dropped.Add({{"reason", "limit"}})
            .Increment(static_cast<double>(in.server->sse_rejected_full - m.last_sse_full));
        m.last_sse_slow = in.server->sse_dropped_slow;
        m.last_sse_gone = gone;
        m.last_sse_full = in.server->sse_rejected_full;
    }

    if (in.bundle) {
        const auto& b = *in.bundle;
        for (const auto& ps : b.pairs) {
            const auto& name = m.pair_name(ps.pair);
            bool expired = ps.spot.available() && in.now >= ps.spot.valid_until;
            Status status = expired ? Status::Unavailable : ps.spot.status;
            for (auto st : {Status::Healthy, Status::Degraded, Status::Unavailable}) {
                m.pair_status.Add({{"pair", name}, {"status", std::string(to_string(st))}})
                    .Set(st == status ? 1 : 0);
            }
            m.pair_available.Add({{"pair", name}}).Set(status == Status::Unavailable ? 0 : 1);
            m.quorum_size.Add({{"pair", name}})
                .Set(status == Status::Unavailable
                         ? 0
                         : static_cast<double>(ps.spot.contributors.size()));
            for (const auto& f : ps.forwards) {
                bool usable = f.available() && in.now < f.valid_until;
                m.forward_available.Add({{"pair", name}, {"tenor", std::to_string(f.days)}})
                    .Set(usable ? 1 : 0);
            }
        }
        for (const auto& d : b.providers) {
            prometheus::Labels labels{{"source", m.source_name(d.source)},
                                      {"pair", m.pair_name(d.pair)}};
            bool eligible = d.connected && d.state == ProviderState::Active;
            m.provider_eligible.Add(labels).Set(eligible ? 1 : 0);
            m.quote_age.Add(labels).Set(d.last_received_at ? seconds(in.now - *d.last_received_at)
                                                           : nan);
        }
        m.rate_age.Add({}).Set(b.rates.current ? seconds(in.now - b.rates.current->snapshot.as_of)
                                               : nan);
    }

    auto ps = process_stats();
    m.process.Add({{"kind", "resident_bytes"}}).Set(ps.resident_bytes);
    m.process.Add({{"kind", "cpu_seconds"}}).Set(ps.cpu_seconds);
    m.process.Add({{"kind", "threads"}}).Set(ps.threads);

    std::ostringstream out;
    prometheus::TextSerializer().Serialize(out, m.registry->Collect());
    return out.str();
}

std::size_t Metrics::series_count() const {
    std::size_t n = 0;
    for (const auto& family : impl_->registry->Collect()) {
        n += family.metric.size();
    }
    return n;
}

}
