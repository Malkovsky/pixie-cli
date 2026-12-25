#pragma once

#include <CLI/CLI.hpp>
#include <cstddef>
#include <iosfwd>
#include <optional>
#include <string>

namespace pixie_cli {
struct ForestCommands {
  explicit ForestCommands(CLI::App& app);
  void run(std::istream& input, std::ostream& output) const;

  CLI::App *group, *convert, *predict, *serve;
  bool mcp = false;
  std::string model, source = "pixie", optimization = "balanced";
  std::string archive = "logical", input_path = "-", output_path = "-";
  std::string input_format = "jsonl", output_format = "jsonl";
  std::string accumulation = "fast", sparse_default;
  bool fuse = false, unfuse = false, omit_metadata = false;
  bool per_tree = false, validate_input = false;
  std::size_t batch_size = 1024;
  std::optional<std::size_t> tree_limit;
};
}  // namespace pixie_cli
