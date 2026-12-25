// coreshard-loadgen: the open-loop load generator (spec M6 task 2). One run, one summary:
//
//   coreshard-loadgen --port 7379 --preload --keys 1000000 --value-size 64
//   coreshard-loadgen --port 7379 --threads 8 --connections 4 --rate 200000
//       --mix get:95,set:5 --warmup 10 --duration 60 --json run.json --hgrm run.hgrm
//
// Exit status: 0 for a valid run, 3 for a run that finished but fails a validity check (the
// summary says which), 1 for a run that couldn't start.
#include <CLI/CLI.hpp>
#include <algorithm>
#include <cstdio>
#include <exception>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

#include "loadgen/engine.h"
#include "loadgen/report.h"
#include "server/options.h"

namespace {

constexpr int kExitInvalid = 3;

struct FileCloser {
  void operator()(std::FILE* file) const noexcept { std::fclose(file); }
};

bool write_file(const std::string& path, const std::string& text) {
  const std::unique_ptr<std::FILE, FileCloser> file(std::fopen(path.c_str(), "w"));
  return file != nullptr && std::fputs(text.c_str(), file.get()) >= 0;
}

bool write_hgrm(const std::string& path, const coreshard::loadgen::Histogram& histogram) {
  const std::unique_ptr<std::FILE, FileCloser> file(std::fopen(path.c_str(), "w"));
  return file != nullptr && histogram.write_hgrm(file.get(), 1e3);  // microseconds
}

// Everything main() does, so that main() can catch whatever escapes from it.
int run_cli(int argc, char** argv) {
  using namespace coreshard::loadgen;
  std::string version = coreshard::server::version_string();
  version.replace(0, std::string("coreshard-server").size(), "coreshard-loadgen");

  Config config;
  Limits limits;
  std::string mix = "get:95,set:5";
  std::string distribution = "uniform";
  bool closed_loop = false;
  bool preload = false;
  std::string json_path;
  std::string hgrm_path;

  CLI::App app{"Open-loop load generator for coreshard and Redis", "coreshard-loadgen"};
  app.set_version_flag("--version", version);
  app.add_option("--host", config.host, "Server IPv4 address")->capture_default_str();
  app.add_option("--port", config.port, "Server port")->capture_default_str();
  app.add_option("--threads", config.threads, "Threads, each with its own epoll")
      ->check(CLI::Range(1U, 256U))
      ->capture_default_str();
  app.add_option("--connections", config.connections, "Connections per thread")
      ->check(CLI::Range(1U, 4096U))
      ->capture_default_str();
  app.add_option("--pipeline", config.pipeline, "Most requests in flight per connection")
      ->check(CLI::Range(1U, 1024U))
      ->capture_default_str();
  app.add_option("--rate", config.rate, "Offered load in requests/s over all connections")
      ->check(CLI::PositiveNumber)
      ->capture_default_str();
  app.add_flag("--closed-loop", closed_loop,
               "Keep --pipeline requests in flight instead (cross-checks only: its latency is "
               "not corrected for coordinated omission)");
  app.add_flag("--preload", preload, "SET every key once, then exit");
  app.add_option("--warmup", config.warmup_s, "Seconds before the measured window")
      ->check(CLI::NonNegativeNumber)
      ->capture_default_str();
  app.add_option("--duration", config.duration_s, "Seconds in the measured window")
      ->check(CLI::PositiveNumber)
      ->capture_default_str();
  app.add_option("--drain", config.drain_s, "Seconds in-window requests may take to complete")
      ->check(CLI::NonNegativeNumber)
      ->capture_default_str();
  app.add_option("--seed", config.seed, "Seed for every schedule and key choice")
      ->capture_default_str();
  app.add_option("--mix", mix, "Command weights, e.g. get:95,set:5 or mget:100")
      ->capture_default_str();
  app.add_option("--mget-keys", config.workload.mix.mget_keys, "Keys per MGET")
      ->check(CLI::Range(1U, 1000U))
      ->capture_default_str();
  app.add_option("--keys", config.workload.keys.count, "Key ids in use (and to preload)")
      ->check(CLI::PositiveNumber)
      ->capture_default_str();
  app.add_option("--first-key", config.workload.keys.first, "Lowest key id")->capture_default_str();
  app.add_option("--key-prefix", config.workload.keys.prefix, "Key name before the id")
      ->capture_default_str();
  app.add_option("--distribution", distribution, "uniform or zipf")
      ->check(CLI::IsMember({"uniform", "zipf"}))
      ->capture_default_str();
  app.add_option("--zipf-theta", config.workload.zipf_theta, "Zipf skew, 0 < theta < 1")
      ->check(CLI::Range(0.0, 1.0))
      ->capture_default_str();
  app.add_option("--value-size", config.workload.value_size, "Bytes per SET value")
      ->check(CLI::Range(std::size_t{0}, std::size_t{64} << 20U))
      ->capture_default_str();
  app.add_option("--max-lag-p99-us", limits.max_send_lag_p99_us,
                 "Validity: largest acceptable send-lag p99")
      ->capture_default_str();
  app.add_option("--max-thread-cpu", limits.max_thread_cpu,
                 "Validity: largest acceptable CPU share of any thread")
      ->capture_default_str();
  app.add_option("--json", json_path, "Write the JSON summary here");
  app.add_option("--hgrm", hgrm_path, "Write the latency percentile distribution (.hgrm) here");
  CLI11_PARSE(app, argc, argv);

  try {
    config.workload.mix = [&] {
      Mix parsed = parse_mix(mix);
      parsed.mget_keys = config.workload.mix.mget_keys;
      return parsed;
    }();
    config.workload.distribution =
        distribution == "zipf" ? Distribution::Zipf : Distribution::Uniform;
    if (preload && closed_loop) {
      throw std::invalid_argument("--preload and --closed-loop don't go together");
    }
    config.mode = preload ? Mode::Preload : closed_loop ? Mode::Closed : Mode::Open;
    if (config.mode == Mode::Preload) {
      config.pipeline = std::max(config.pipeline, 64U);  // the whole load as fast as it goes
    }

    const Result result = run(config);
    const Report report{.version = version,
                        .config = &config,
                        .limits = &limits,
                        .result = &result,
                        .invalid = invalid_reasons(result, config, limits)};
    std::cout << to_line(report) << '\n';
    if (!json_path.empty() && !write_file(json_path, to_json(report))) {
      std::cerr << "coreshard-loadgen: can't write " << json_path << '\n';
      return 1;
    }
    if (!hgrm_path.empty() && !write_hgrm(hgrm_path, result.latency)) {
      std::cerr << "coreshard-loadgen: can't write " << hgrm_path << '\n';
      return 1;
    }
    return report.invalid.empty() ? 0 : kExitInvalid;
  } catch (const std::exception& error) {
    std::cerr << "coreshard-loadgen: " << error.what() << '\n';
    return 1;
  }
}

}  // namespace

int main(int argc, char** argv) {
  try {
    return run_cli(argc, argv);
  } catch (...) {  // run_cli reports the expected errors itself; this is for bad_alloc and friends
    std::cerr << "coreshard-loadgen: unexpected error\n";
    return 1;
  }
}
