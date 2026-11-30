#pragma once

namespace pixie_cli {
const char* BestCpuProfile();
void RequireCpuProfile(int, char**, char** environment);
}  // namespace pixie_cli
