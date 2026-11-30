#include <pixie_cli/application.h>

#include <iostream>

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
  return pixie_cli::Run(argc, argv, std::cin, std::cout, std::cerr);
}
