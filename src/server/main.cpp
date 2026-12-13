// coreshard-server entry point. Deliberately thin: everything testable lives in coreshard_core.
#include <cstddef>
#include <exception>
#include <iostream>
#include <span>
#include <variant>

#include "server/options.h"

namespace server = coreshard::server;

int main(int argc, char** argv) {
  // The program boundary: anything thrown below that nobody handled is reported here, once,
  // with a clean non-zero exit, instead of escaping main() and calling std::terminate().
  try {
    const server::ParseResult parsed = server::parse_options(
        std::span<const char* const>(argv, static_cast<std::size_t>(argc)), std::cout, std::cerr);

    if (const auto* exit_code = std::get_if<server::ExitCode>(&parsed)) {
      return exit_code->value;
    }

    const auto& options = std::get<server::Options>(parsed);
    std::cout << server::version_string() << ": configured for port " << options.port
              << " (the server itself arrives in M1)\n";
    return 0;
  } catch (const std::exception& e) {
    std::cerr << "coreshard-server: " << e.what() << '\n';
    return 1;
  }
}
