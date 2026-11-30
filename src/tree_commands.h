#pragma once
#include <CLI/CLI.hpp>
#include <iosfwd>
#include <optional>
namespace pixie_cli {
struct TreeCommands {
  explicit TreeCommands(CLI::App& app);
  void run(std::istream& input, std::ostream& output, bool color) const;
  CLI::App *group, *convert, *query, *inspect, *print, *draw;
  std::optional<size_t> root, cache_size;
  size_t max_nodes = 50;
  std::string source, encoding, dest, sidecar, perm, queries = "-",
                                                     mode = "mmap";
};
}  // namespace pixie_cli
