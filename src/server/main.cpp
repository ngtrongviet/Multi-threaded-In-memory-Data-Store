// coreshard-server entry point. Deliberately thin: everything testable lives in coreshard_core.
#include <iostream>

#include "server/options.h"

int main() {
  std::cout << coreshard::server::version_string() << '\n';
  return 0;
}