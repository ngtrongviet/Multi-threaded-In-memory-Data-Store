#include "loadgen/report.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <initializer_list>
#include <string>
#include <utility>

namespace coreshard::loadgen {
namespace {

std::string quoted(std::string_view text) {
  std::string out = "\"";
  for (const char c : text) {
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      default:
        if (static_cast<unsigned char>(c) < 0x20) {
          std::array<char, 8> escaped{};
          std::snprintf(escaped.data(), escaped.size(), "\\u%04x", static_cast<unsigned>(c));
          out += escaped.data();
        } else {
          out += c;
        }
    }
  }
  return out + "\"";
}

std::string number(double value) {
  if (!std::isfinite(value)) {
    return "null";
  }
  std::array<char, 32> text{};
  std::snprintf(text.data(), text.size(), "%.10g", value);
  return text.data();
}

std::string number(std::uint64_t value) { return std::to_string(value); }

// A histogram's summary in microseconds.
std::string percentiles(const Histogram& histogram,
                        std::initializer_list<std::pair<const char*, double>> points) {
  std::string out = "{\"count\": " + std::to_string(histogram.count());
  if (histogram.count() > 0) {
    out += ", \"min\": " + number(static_cast<double>(histogram.min()) / 1e3);
    out += ", \"mean\": " + number(histogram.mean() / 1e3);
    for (const auto& [name, percentile] : points) {
      out += ", \"" + std::string(name) +
             "\": " + number(static_cast<double>(histogram.at_percentile(percentile)) / 1e3);
    }
    out += ", \"max\": " + number(static_cast<double>(histogram.max()) / 1e3);
  }
  return out + "}";
}

std::string strings(const std::vector<std::string>& items) {
  std::string out = "[";
  for (std::size_t i = 0; i < items.size(); ++i) {
    out += (i == 0 ? "" : ", ") + quoted(items[i]);
  }
  return out + "]";
}

const char* mode_name(Mode mode) {
  switch (mode) {
    case Mode::Open:
      return "open";
    case Mode::Closed:
      return "closed";
    case Mode::Preload:
      return "preload";
  }
  return "?";
}

}  // namespace

std::string to_json(const Report& report) {
  const Config& config = *report.config;
  const Result& result = *report.result;
  const WorkloadSpec& workload = config.workload;
  const bool zipf = workload.distribution == Distribution::Zipf;
  const double max_cpu = result.thread_cpu.empty() ? 0.0
                                                   : *std::max_element(result.thread_cpu.begin(),
                                                                       result.thread_cpu.end());
  std::string cpu = "[";
  for (std::size_t i = 0; i < result.thread_cpu.size(); ++i) {
    cpu += (i == 0 ? "" : ", ") + number(result.thread_cpu[i]);
  }
  cpu += "]";

  std::string out = "{\n";
  out += "  \"tool\": \"coreshard-loadgen\",\n";
  out += "  \"version\": " + quoted(report.version) + ",\n";
  out += "  \"mode\": " + quoted(mode_name(config.mode)) + ",\n";
  out += "  \"config\": {\"host\": " + quoted(config.host) +
         ", \"port\": " + std::to_string(config.port) +
         ", \"threads\": " + std::to_string(config.threads) +
         ", \"connections_per_thread\": " + std::to_string(config.connections) +
         ", \"pipeline\": " + std::to_string(config.pipeline) +
         ", \"rate\": " + (config.mode == Mode::Open ? number(config.rate) : "null") +
         ", \"warmup_s\": " + number(config.warmup_s) +
         ", \"duration_s\": " + number(config.duration_s) +
         ", \"drain_s\": " + number(config.drain_s) + ", \"seed\": " + number(config.seed) +
         ",\n             \"mix\": {\"get\": " + std::to_string(workload.mix.get) +
         ", \"set\": " + std::to_string(workload.mix.set) +
         ", \"mget\": " + std::to_string(workload.mix.mget) +
         ", \"mget_keys\": " + std::to_string(workload.mix.mget_keys) +
         "}, \"keys\": {\"first\": " + number(workload.keys.first) +
         ", \"count\": " + number(workload.keys.count) +
         ", \"prefix\": " + quoted(workload.keys.prefix) +
         "}, \"distribution\": " + quoted(zipf ? "zipf" : "uniform") +
         ", \"zipf_theta\": " + (zipf ? number(workload.zipf_theta) : "null") +
         ", \"value_size\": " + std::to_string(workload.value_size) + "},\n";
  out += "  \"window_s\": " + number(result.window_s) + ",\n";
  out += "  \"offered_rps\": " + (config.mode == Mode::Open ? number(config.rate) : "null") + ",\n";
  out += "  \"scheduled\": " + number(result.scheduled) + ",\n";
  out += "  \"completed\": " + number(result.completed) + ",\n";
  out += "  \"unfinished\": " + number(result.unfinished()) + ",\n";
  out += "  \"error_replies\": " + number(result.error_replies) + ",\n";
  out += "  \"connection_errors\": " + number(result.connection_errors) + ",\n";
  out += "  \"throughput_rps\": " + number(result.throughput()) + ",\n";
  out += "  \"latency_us\": " +
         percentiles(
             result.latency,
             {{"p50", 50.0}, {"p90", 90.0}, {"p99", 99.0}, {"p99.9", 99.9}, {"p99.99", 99.99}}) +
         ",\n";
  // From the actual send, as memtier times: for the low-load cross-check only (engine.h).
  out += "  \"latency_from_send_us\": " +
         percentiles(result.latency_from_send,
                     {{"p50", 50.0}, {"p90", 90.0}, {"p99", 99.0}, {"p99.9", 99.9}}) +
         ",\n";
  out += "  \"send_lag_us\": " +
         percentiles(result.send_lag, {{"p50", 50.0}, {"p99", 99.0}, {"p99.9", 99.9}}) + ",\n";
  out += "  \"thread_cpu\": " + cpu + ",\n";
  out += "  \"max_thread_cpu\": " + number(max_cpu) + ",\n";
  out += "  \"limits\": {\"max_send_lag_p99_us\": " + number(report.limits->max_send_lag_p99_us) +
         ", \"max_thread_cpu\": " + number(report.limits->max_thread_cpu) + "},\n";
  out += "  \"valid\": " + std::string(report.invalid.empty() ? "true" : "false") + ",\n";
  out += "  \"invalid_reasons\": " + strings(report.invalid) + ",\n";
  out += "  \"failures\": " + strings(result.failures) + "\n";
  out += "}\n";
  return out;
}

std::string to_line(const Report& report) {
  const Config& config = *report.config;
  const Result& result = *report.result;
  std::array<char, 512> line{};
  const auto us = [](std::int64_t ns) { return static_cast<double>(ns) / 1e3; };
  if (config.mode == Mode::Preload) {
    std::snprintf(line.data(), line.size(), "preload: %llu keys set, %llu error replies",
                  static_cast<unsigned long long>(result.completed),
                  static_cast<unsigned long long>(result.error_replies));
  } else {
    const double max_cpu = result.thread_cpu.empty() ? 0.0
                                                     : *std::max_element(result.thread_cpu.begin(),
                                                                         result.thread_cpu.end());
    std::snprintf(line.data(), line.size(),
                  "%s loop: %.0f req/s completed (%llu of %llu), p50 %.1f us, p99 %.1f us, "
                  "p99.9 %.1f us, max %.1f us, send lag p99 %.1f us, busiest thread %.0f%% CPU",
                  config.mode == Mode::Open ? "open" : "closed", result.throughput(),
                  static_cast<unsigned long long>(result.completed),
                  static_cast<unsigned long long>(result.scheduled),
                  us(result.latency.at_percentile(50.0)), us(result.latency.at_percentile(99.0)),
                  us(result.latency.at_percentile(99.9)), us(result.latency.max()),
                  us(result.send_lag.at_percentile(99.0)), max_cpu * 100.0);
  }
  std::string out = line.data();
  if (report.invalid.empty()) {
    out += ": valid";
  } else {
    out += ": INVALID";
    for (const std::string& reason : report.invalid) {
      out += "; " + reason;
    }
  }
  return out;
}

}  // namespace coreshard::loadgen
