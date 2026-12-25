#include <pixie_cli/application.h>

#include <iostream>
#include <string_view>

#ifdef PIXIE_CLI_PROFILE
#include "cpu_profile.h"

// The release payload may have static initializers compiled for its profile.
// Linux runs executable preinit callbacks before those initializers.
[[gnu::used, gnu::section(".preinit_array")]]
static void (*const check_profile)(int,
                                   char**,
                                   char**) = pixie_cli::RequireCpuProfile;
#endif

int main(int argc, char** argv) {
  if (argc > 1 && std::string_view(argv[1]) == "decision-forest") {
    // Streaming predictions and MCP replies explicitly flush at their
    // boundaries.
    std::ios::sync_with_stdio(false);
    std::cin.tie(nullptr);
  }
  return pixie_cli::Run(argc, argv, std::cin, std::cout, std::cerr);
}
