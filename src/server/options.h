// Command-line surface of coreshard-server: what it accepts and how it identifies itself.
#pragma once

#include <cstdint>
#include <iosfwd>
#include <span>
#include <string>
#include <variant>

namespace coreshard::server {

// Everything the server can be told on its command line. M3 adds --threads, --mode and --cpus.
struct Options {
  std::uint16_t port = 7379;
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
