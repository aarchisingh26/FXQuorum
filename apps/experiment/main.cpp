#include "fxquorum/clock/time_format.hpp"
#include "fxquorum/config/config.hpp"
#include "fxquorum/experiment/evaluate.hpp"
#include "fxquorum/simulation/random.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <sstream>
#include <thread>

namespace fs = std::filesystem;
using json = nlohmann::ordered_json;

namespace {

struct Options {
    std::string config_path = "configs/default.json";
    std::string scenario_dir = "configs/scenarios";
    std::vector<std::string> scenarios;
    std::vector<std::uint64_t> seeds;
    std::string out_dir;
    std::string run_id = "policy-comparison";
    std::string origin = "2026-01-01T12:00:00Z";
    double error_threshold_bps = 5.0;
    std::vector<std::int64_t> sweep{1, 2, 3, 5, 10, 15, 20};
    std::vector<unsigned> rotations{0, 1, 2};
    unsigned jobs = std::max(1U, std::thread::hardware_concurrency());
};

void usage(std::ostream& out) {
    out << "usage: fxq_experiment [--config PATH] [--scenario-dir DIR] [--scenarios a,b,...]\n"
           "                      [--seeds 1-10|1,2,3] [--run-id ID] [--out DIR]\n"
           "                      [--error-threshold-bps X] [--sweep 1,2,3,5,10,15,20]\n"
           "                      [--rotations 0,1,2] [--jobs N]\n";
}

std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> out;
    std::stringstream in(s);
    std::string item;
    while (std::getline(in, item, sep)) {
        if (!item.empty()) {
            out.push_back(item);
        }
    }
    return out;
}

std::vector<std::uint64_t> parse_seeds(const std::string& s) {
    std::vector<std::uint64_t> out;
    auto dash = s.find('-');
    if (dash != std::string::npos && s.find(',') == std::string::npos) {
        auto lo = std::stoull(s.substr(0, dash));
        auto hi = std::stoull(s.substr(dash + 1));
        for (auto v = lo; v <= hi; ++v) {
            out.push_back(v);
        }
        return out;
    }
    for (const auto& part : split(s, ',')) {
        out.push_back(std::stoull(part));
    }
    return out;
}

std::optional<Options> parse_args(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (i + 1 >= argc) {
            return std::nullopt;
        }
        std::string v = argv[++i];
        if (arg == "--config") {
            o.config_path = v;
        } else if (arg == "--scenario-dir") {
            o.scenario_dir = v;
        } else if (arg == "--scenarios") {
            o.scenarios = split(v, ',');
        } else if (arg == "--seeds") {
            o.seeds = parse_seeds(v);
        } else if (arg == "--run-id") {
            o.run_id = v;
        } else if (arg == "--out") {
            o.out_dir = v;
        } else if (arg == "--origin") {
            o.origin = v;
        } else if (arg == "--error-threshold-bps") {
            o.error_threshold_bps = std::stod(v);
        } else if (arg == "--sweep") {
            o.sweep.clear();
            for (const auto& part : split(v, ',')) {
                o.sweep.push_back(std::stoll(part));
            }
        } else if (arg == "--rotations") {
            o.rotations.clear();
            for (const auto& part : split(v, ',')) {
                o.rotations.push_back(static_cast<unsigned>(std::stoul(part)));
            }
        } else if (arg == "--jobs") {
            o.jobs = static_cast<unsigned>(std::max(1, std::stoi(v)));
        } else {
            return std::nullopt;
        }
    }
    if (o.seeds.empty()) {
        o.seeds = parse_seeds("1-10");
    }
    if (o.out_dir.empty()) {
        o.out_dir = "results/" + o.run_id;
    }
    return o;
}

std::string read_file(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

void write_file(const fs::path& p, const std::string& text) {
    std::ofstream out(p, std::ios::binary);
    out << text;
    if (!out) {
        throw std::runtime_error("cannot write " + p.string());
    }
}

std::string hex(std::uint64_t v) {
    char buf[17];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(v));
    return buf;
}

struct Job {
    std::string scenario_name;
    fxq::Scenario scenario;
    unsigned rotation = 0;
    std::uint64_t seed = 0;
    bool showcase = false;
};

json run_job(const fxq::Config& config, const Options& opt, const Job& job, fxq::Timestamp origin,
             const fs::path& dir) {
    auto trace = fxq::generate_trace(config, job.scenario, job.seed, origin);
    fxq::EvaluationOptions eval;
    eval.error_threshold_bps = opt.error_threshold_bps;

    std::vector<fxq::PolicyEvaluation> evaluations;
    std::ostringstream samples;
    samples << fxq::samples_csv_header() << '\n';
    json policies = json::array();
    for (auto p : fxq::kAllExperimentPolicies) {
        auto result = fxq::run_policy(config, trace, p);
        evaluations.push_back(fxq::evaluate(config, trace, result, p, eval));
        policies.push_back(fxq::evaluation_json(evaluations.back()));
        if (job.showcase) {
            for (const auto& row : result.samples) {
                samples << fxq::sample_csv_row(config, result.policy, row) << '\n';
            }
        }
    }

    json sweep = json::array();
    for (auto bps : opt.sweep) {
        fxq::Config swept = config;
        for (auto& pc : swept.pairs) {
            pc.agreement_bps = bps;
        }
        auto result = fxq::run_policy(swept, trace, fxq::ExperimentPolicy::StrictQuorum);
        auto e = fxq::evaluate(swept, trace, result, fxq::ExperimentPolicy::StrictQuorum, eval);
        auto healthy = fxq::counts_json(e.healthy);
        json fw = nullptr;
        if (e.healthy.eligible > 0) {
            fw = static_cast<double>(e.healthy.unavailable()) /
                 static_cast<double>(e.healthy.eligible);
        }
        healthy["false_withdrawal_rate"] = fw;
        sweep.push_back({{"agreement_bps", bps},
                         {"whole_run", fxq::counts_json(e.whole_run)},
                         {"healthy_windows", healthy}});
    }

    fs::create_directories(dir);
    json source_map = json::object();
    for (fxq::SourceIndex src = 0; src < fxq::kSourceCount; ++src) {
        source_map[config.engine.sources[src]] =
            config.engine.sources[(src + job.rotation) % fxq::kSourceCount];
    }
    json metrics{{"trace_id", trace.manifest.trace_id},
                 {"scenario", job.scenario_name},
                 {"rotation", job.rotation},
                 {"fault_source_map", source_map},
                 {"seed", job.seed},
                 {"config_hash", trace.manifest.config_hash},
                 {"warmup_ms", trace.manifest.warmup_ms},
                 {"sample_interval_ms", trace.manifest.sample_interval_ms},
                 {"duration_ms", trace.manifest.duration_ms},
                 {"error_threshold_bps", opt.error_threshold_bps},
                 {"policies", policies},
                 {"agreement_sweep", sweep}};
    write_file(dir / "aggregate_metrics.json", metrics.dump(2) + "\n");
    write_file(dir / "fault_windows.csv", fxq::fault_windows_csv(evaluations));
    if (job.showcase) {
        fxq::write_trace(config, trace, dir);
        write_file(dir / "policy_samples.csv", samples.str());
    }
    return {{"scenario", job.scenario_name},
            {"rotation", job.rotation},
            {"seed", job.seed},
            {"trace_id", trace.manifest.trace_id},
            {"path", fs::relative(dir, fs::path(opt.out_dir)).generic_string()},
            {"has_samples", job.showcase}};
}
}

int main(int argc, char** argv) {
    auto opts = parse_args(argc, argv);
    if (!opts) {
        usage(std::cerr);
        return 2;
    }
    auto origin = fxq::parse_utc(opts->origin);
    if (!origin) {
        std::cerr << "bad --origin\n";
        return 2;
    }
    try {
        auto config = fxq::load_config(opts->config_path);
        if (opts->scenarios.empty()) {
            for (const auto& entry : fs::directory_iterator(opts->scenario_dir)) {
                if (entry.path().extension() == ".json") {
                    opts->scenarios.push_back(entry.path().stem().string());
                }
            }
            std::sort(opts->scenarios.begin(), opts->scenarios.end());
        }

        json scenario_list = json::array();
        std::vector<Job> jobs;
        for (const auto& name : opts->scenarios) {
            fs::path path = fs::path(opts->scenario_dir) / (name + ".json");
            auto text = read_file(path);
            auto scenario = fxq::load_scenario(path, config);
            std::vector<unsigned> rotations{0};
            if (fxq::has_source_faults(scenario)) {
                rotations = opts->rotations;
            }
            scenario_list.push_back({{"name", name},
                                     {"file", path.generic_string()},
                                     {"fnv1a64", hex(fxq::fnv1a64(text))},
                                     {"description", scenario.description},
                                     {"rotations", rotations}});
            for (std::size_t r = 0; r < rotations.size(); ++r) {
                auto rotated = fxq::rotate_sources(scenario, rotations[r]);
                for (std::size_t i = 0; i < opts->seeds.size(); ++i) {
                    jobs.push_back({name, rotated, rotations[r], opts->seeds[i], i == 0});
                }
            }
        }

        fs::path out(opts->out_dir);
        fs::remove_all(out / "runs");
        fs::create_directories(out);

        std::vector<json> entries(jobs.size());
        std::atomic<std::size_t> next{0};
        std::mutex error_mutex;
        std::string first_error;
        auto worker = [&] {
            while (true) {
                auto i = next.fetch_add(1);
                if (i >= jobs.size()) {
                    return;
                }
                const auto& job = jobs[i];
                try {
                    entries[i] = run_job(config, *opts, job, *origin,
                                         out / "runs" / job.scenario_name /
                                             ("rot-" + std::to_string(job.rotation)) /
                                             ("seed-" + std::to_string(job.seed)));
                } catch (const std::exception& e) {
                    std::lock_guard lock(error_mutex);
                    if (first_error.empty()) {
                        first_error = job.scenario_name + " seed " + std::to_string(job.seed) +
                                      ": " + e.what();
                    }
                }
            }
        };
        std::vector<std::jthread> threads;
        for (unsigned t = 0; t < std::min<std::size_t>(opts->jobs, jobs.size()); ++t) {
            threads.emplace_back(worker);
        }
        threads.clear();
        if (!first_error.empty()) {
            std::cerr << "experiment failed: " << first_error << "\n";
            return 1;
        }

        json policies = json::array();
        for (auto p : fxq::kAllExperimentPolicies) {
            policies.push_back(fxq::to_string(p));
        }
        fxq::EvaluationOptions eval;
        json manifest{{"run_id", opts->run_id},
                      {"config_file", opts->config_path},
                      {"config_hash", fxq::config_hash(config)},
                      {"generator_version", fxq::kGeneratorVersion},
                      {"trace_schema_version", fxq::kTraceSchemaVersion},
                      {"time_origin", opts->origin},
                      {"policies", policies},
                      {"seeds", opts->seeds},
                      {"showcase_seed", opts->seeds.front()},
                      {"error_threshold_bps", opts->error_threshold_bps},
                      {"recovery_samples", eval.recovery_samples},
                      {"healthy_grace_ms", eval.healthy_grace_ms},
                      {"agreement_sweep_bps", opts->sweep},
                      {"fault_rotations", opts->rotations},
                      {"scenarios", scenario_list},
                      {"runs", entries}};
        write_file(out / "manifest.json", manifest.dump(2) + "\n");
        std::cout << "wrote " << jobs.size() << " runs (" << opts->scenarios.size()
                  << " scenarios, " << opts->seeds.size() << " seeds, up to "
                  << opts->rotations.size() << " fault rotations) to " << out.string() << "\n";
    } catch (const std::exception& e) {
        std::cerr << "experiment failed: " << e.what() << "\n";
        return 1;
    }
    return 0;
}
