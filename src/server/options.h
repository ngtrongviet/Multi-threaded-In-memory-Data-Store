// Command-line surface of coreshard-server: what it accepts and how it identifies itself.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace coreshard::server {

// How the threads share the keys (--mode). Both designs live in one code base, so that they are
// measured against each other rather than argued about.
enum class Mode : std::uint8_t {
  kLocked,         // M3: every thread serves any key, from one table of mutex-protected stripes
  kSharedNothing,  // M4: each thread owns a shard of the keys; the others send it messages
};

// Every mode, in the order --help lists them.
inline constexpr std::array kModes{Mode::kLocked, Mode::kSharedNothing};

// sn mode opens a ring for every ordered pair of shards: N x (N - 1) of them, 4,032 at 64.
inline constexpr std::size_t kMaxShards = 64;

// Messages per ring, by default (spec M4 task 1). A power of two.
inline constexpr std::size_t kDefaultQueueCapacity = 4096;

// The name --mode accepts for `mode`: "locked" or "sn".
[[nodiscard]] std::string_view mode_name(Mode mode) noexcept;

// Everything the server can be told on its command line.
struct Options {
  std::uint16_t port = 7379;
  Mode mode = Mode::kLocked;
  std::size_t threads = 1;  // event-loop threads (spec M3 task 1); in sn mode, shards
  std::vector<int> cpus;    // empty: no pinning; otherwise one CPU per thread (spec M3 task 2)
  std::size_t queue_capacity = kDefaultQueueCapacity;  // sn mode: messages per ring
  // M7's candidate optimisations (docs/OPTIMISATIONS.md), all off by default, so that one binary
  // is measured with and without each.
  bool suppress_wakeups = false;    // sn mode: wake another shard only while it sleeps
  bool prefetch = false;            // sn mode: prefetch forwarded keys' buckets, a batch at a time
  bool stop_at_short_read = false;  // stop reading a socket at a short read, not at EAGAIN
};

// The candidates that `options` turns on, by their option names without the dashes, e.g.
// "suppress-wakeups,prefetch"; empty if none. The startup line and run.json show it.
[[nodiscard]] std::string optimisations(const Options& options);

// Parsing ended the program's work instead: --help or --version was handled, or the arguments
// were rejected. The message has already been printed; main() only returns this code.
struct ExitCode {
  int value = 0;
};

using ParseResult = std::variant<Options, ExitCode>;

// Parses argv-style arguments, where args[0] is the program name. Help and version text go to
// `out`, errors to `err`. The streams are parameters, not std::cout/std::cerr, so tests can
// capture exactly what a user would see.
[[nodiscard]] ParseResult parse_options(std::span<const char* const> args, std::ostream& out,
                                        std::ostream& err);

// One line naming this exact binary, e.g. "coreshard-server 0.0.1 (RelWithDebInfo, GNU 13.3.0)"
// or "coreshard-server 0.0.1 (Debug, Clang 18.1.3, asan)".
// Benchmark scripts record it, so a Debug or sanitizer build can't be measured by mistake.
[[nodiscard]] std::string version_string();

}  // namespace coreshard::server
