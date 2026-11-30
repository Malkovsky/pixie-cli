#pragma once

#include <unistd.h>

#include <cstring>

namespace pixie_cli {
inline constexpr char kYellow[] = "\033[33m";
inline constexpr char kReset[] = "\033[0m";

inline bool UseTerminalColor(int fd, char* const environment[]) {
  if (!isatty(fd) || !environment) {
    return false;
  }
  for (auto entry = environment; *entry; ++entry) {
    if (std::strncmp(*entry, "NO_COLOR=", 9) == 0 ||
        std::strcmp(*entry, "TERM=dumb") == 0) {
      return false;
    }
  }
  return true;
}
}  // namespace pixie_cli
