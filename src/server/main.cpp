// coreshard-server entry point. Deliberately thin: everything testable lives in coreshard_core.
#include <signal.h>

#include <cstddef>
#include <exception>
#include <iostream>
#include <span>
#include <variant>

#include "cmd/table.h"
#include "server/loop.h"
#include "server/options.h"
#include "store/store.h"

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
    // Declared before the loop, so they outlive it: the loop's connections refer to both.
    const coreshard::cmd::CommandTable table = coreshard::cmd::make_command_table();
    coreshard::store::Store store;
    server::EventLoop loop(table, store, options.port);

    // Flushed at once: a script that starts the server waits for this line.
    std::cout << server::version_string() << " listening on " << server::kListenAddress << ':'
              << loop.port() << '\n'
              << std::flush;
    const int stopped_by = loop.run();
    std::cout << "coreshard-server: " << (stopped_by == SIGINT ? "SIGINT" : "SIGTERM")
              << " received, shutting down\n";
    return 0;
  } catch (const std::exception& e) {
    std::cerr << "coreshard-server: " << e.what() << '\n';
    return 1;
  }
}
