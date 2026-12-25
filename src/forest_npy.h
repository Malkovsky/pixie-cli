#pragma once

#include <cstddef>
#include <istream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace pixie_cli {
struct NpyInput {
  NpyInput(std::istream& input, std::size_t width);
  void append_row(std::istream& input, std::vector<double>& values);

  // The caller has already matched the input dtype to T.
  template <class T>
  void read_batch(std::istream& input,
                  std::vector<T>& data,
                  std::size_t count,
                  std::size_t total) const {
    if (!count || buffer.empty()) {
      return;
    }
    const auto width = buffer.size() / sizeof(T);
    if (count > data.max_size() / width ||
        count > std::numeric_limits<std::streamsize>::max() / buffer.size()) {
      throw std::invalid_argument("npy batch overflow");
    }
    data.resize(count * width);
    if (!input.read(reinterpret_cast<char*>(data.data()),
                    data.size() * sizeof(T))) {
      const auto row = total + input.gcount() / buffer.size() + 1;
      throw std::invalid_argument("row " + std::to_string(row) +
                                  ": truncated npy data");
    }
  }

  std::size_t rows;
  std::string dtype;
  std::vector<char> buffer;
};

void WriteNpyHeader(std::ostream& output,
                    std::size_t rows,
                    std::size_t columns);
}  // namespace pixie_cli
