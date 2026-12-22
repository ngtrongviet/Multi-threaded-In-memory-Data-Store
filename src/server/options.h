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

// How the threads share the keys (--mode). M3 builds the striped-lock design; M4 adds
// shared-nothing ("sn") next to it, so the two are measured on the same code.
enum class Mode : std::uint8_t {
  kLocked,  // every thread serves any key, from one table split into mutex-protected stripes
};

// Every mode, in the order --help lists them.
inline constexpr std::array kModes{Mode::kLocked};

// The name --mode accepts for `mode`, e.g. "locked".
[[nodiscard]] std::string_view mode_name(Mode mode) noexcept;

// Everything the server can be told on its command line.
struct Options {
  std::uint16_t port = 7379;
  Mode mode = Mode::kLocked;
  std::size_t threads = 1;  // event-loop threads (spec M3 task 1)
  std::vector<int> cpus;    // empty: no pinning; otherwise one CPU per thread (spec M3 task 2)
};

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
