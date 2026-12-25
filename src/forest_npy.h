#pragma once

#include <cstddef>
#include <iosfwd>
#include <string>
#include <vector>

namespace pixie_cli {
struct NpyInput {
  NpyInput(std::istream& input, std::size_t width);
  void append_row(std::istream& input, std::vector<double>& values);

  std::size_t rows;
  std::string dtype;
  std::vector<char> buffer;
};

void WriteNpyHeader(std::ostream& output,
                    std::size_t rows,
                    std::size_t columns);
}  // namespace pixie_cli
