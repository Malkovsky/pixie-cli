#include "cpu_profile.h"
#include "terminal_color.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace pixie_cli {
const char* BestCpuProfile() {
  __builtin_cpu_init();
  if (__builtin_cpu_supports("x86-64-v4") &&
      __builtin_cpu_supports("avx512vpopcntdq") &&
      __builtin_cpu_supports("avx512bitalg") &&
      __builtin_cpu_supports("avx512vbmi") &&
      __builtin_cpu_supports("avx512vbmi2")) {
    return "avx512-full";
  }
  if (__builtin_cpu_supports("x86-64-v3")) {
    return "x86-64-v3";
  }
  return __builtin_cpu_supports("avx2") ? "avx2" : "sse2";
}

void RequireCpuProfile(int, char**, char** environment) {
  const char* best = BestCpuProfile();
  if (std::strcmp(PIXIE_CLI_PROFILE, "sse2") == 0 ||
      std::strcmp(PIXIE_CLI_PROFILE, best) == 0 ||
      (std::strcmp(PIXIE_CLI_PROFILE, "avx2") == 0 &&
       __builtin_cpu_supports("avx2")) ||
      std::strcmp(best, "avx512-full") == 0) {
    return;
  }
  const bool color = UseTerminalColor(STDERR_FILENO, environment);
  std::fprintf(stderr,
               "%serror: this pixie build requires %s. Install the %s build for "
               "this machine.%s\n",
               color ? kYellow : "", PIXIE_CLI_PROFILE, best, color ? kReset : "");
  std::_Exit(4);
}
}  // namespace pixie_cli
