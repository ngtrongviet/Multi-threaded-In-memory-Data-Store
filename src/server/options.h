// Command-line surface of coreshard-server. Step 3 adds Options and parse_options() (CLI11).
#pragma once

#include <string>

namespace coreshard::server {

// One line naming this exact binary, e.g. "coreshard-server 0.1.0 (RelWithDebInfo, GNU 13.3.0)".
// Benchmark scripts record it, so a Debug or sanitizer build can't be measured by mistake.
[[nodiscard]] std::string version_string();

}  // namespace coreshard::server