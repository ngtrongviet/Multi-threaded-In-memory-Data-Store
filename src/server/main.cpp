// coreshard-server entry point. Deliberately thin: everything testable lives in coreshard_core.
#include <signal.h>

#include <cstddef>
#include <exception>
#include <iostream>
#include <span>
#include <string>
#include <variant>

#include "cmd/table.h"
#include "server/loop.h"
#include "server/options.h"
#include "server/server.h"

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
    // Declared before the server, so it outlives it: every thread reads the command table.
    const coreshard::cmd::CommandTable table = coreshard::cmd::make_command_table();
    server::Server server(table, {.mode = options.mode,
                                  .port = options.port,
                                  .threads = options.threads,
                                  .cpus = options.cpus,
                                  .queue_capacity = options.queue_capacity,
                                  .tuning = {.suppress_wakeups = options.suppress_wakeups,
                                             .prefetch = options.prefetch},
                                  .limits = {.stop_at_short_read = options.stop_at_short_read}});
    server.start();

    // Flushed at once: a script that starts the server waits for the first line, which keeps its
    // M1 form. The second says how this server shares its keys.
    std::cout << server::version_string() << " listening on " << server::kListenAddress << ':'
              << server.port() << '\n'
              << "coreshard-server: mode=" << server::mode_name(options.mode)
              << " threads=" << options.threads;
    if (options.mode == server::Mode::kLocked) {
      std::cout << " stripes=" << server.stripe_count();
    } else {
      std::cout << " queue_capacity=" << options.queue_capacity;
    }
    std::cout << " cpus=";
    if (options.cpus.empty()) {
      std::cout << "any";
    }
    for (std::size_t i = 0; i < options.cpus.size(); ++i) {
      std::cout << (i == 0 ? "" : ",") << options.cpus[i];
    }
    // Only when some are on, so the line keeps its M4 form for the code measured before M7.
    if (const std::string names = server::optimisations(options); !names.empty()) {
      std::cout << " optimisations=" << names;
    }
    std::cout << '\n' << std::flush;

    const int stopped_by = server.wait_for_stop_signal();
    std::cout << "coreshard-server: " << (stopped_by == SIGINT ? "SIGINT" : "SIGTERM")
              << " received, shutting down\n";
    return 0;
  } catch (const std::exception& e) {
    std::cerr << "coreshard-server: " << e.what() << '\n';
    return 1;
  }
}
