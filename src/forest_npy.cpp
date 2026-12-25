#include "forest_npy.h"

#include <bit>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <istream>
#include <limits>
#include <ostream>
#include <stdexcept>
#include <string_view>

namespace pixie_cli {
namespace {
static_assert(std::endian::native == std::endian::little);

// Only parse the three literal fields of a numeric NumPy header.
struct Header {
  std::string_view text;

  bool take(std::string_view token) {
    while (text.starts_with(' ')) {
      text.remove_prefix(1);
    }
    if (!text.starts_with(token)) {
      return false;
    }
    text.remove_prefix(token.size());
    return true;
  }
  void expect(std::string_view token) {
    if (!take(token)) {
      throw std::invalid_argument("invalid npy header, expected " +
                                  std::string(token));
    }
  }
  std::string_view quoted() {
    expect("'");
    auto value = text.substr(0, text.find('\''));
    text.remove_prefix(value.size());
    expect("'");
    return value;
  }
  std::size_t dimension() {
    while (text.starts_with(' ')) {
      text.remove_prefix(1);
    }
    std::size_t n;
    auto [end, error] =
        std::from_chars(text.data(), text.data() + text.size(), n);
    if (error != std::errc{}) {
      throw std::invalid_argument("invalid npy shape");
    }
    text.remove_prefix(end - text.data());
    return n;
  }
};

template <class T>
void AppendValues(const std::vector<char>& buffer,
                  std::vector<double>& values) {
  for (std::size_t i = 0; i < buffer.size(); i += sizeof(T)) {
    T value;
    std::memcpy(&value, buffer.data() + i, sizeof(T));
    values.push_back(static_cast<double>(value));
  }
}
}  // namespace

NpyInput::NpyInput(std::istream& input, std::size_t width) {
  char prefix[8];
  if (!input.read(prefix, 8) || std::string_view(prefix, 6) != "\x93NUMPY" ||
      prefix[6] < 1 || prefix[6] > 3 || prefix[7] != 0) {
    throw std::invalid_argument("invalid npy magic or version");
  }
  std::uint32_t length = 0;
  if (!input.read(reinterpret_cast<char*>(&length), prefix[6] == 1 ? 2 : 4) ||
      length > 65536) {
    throw std::invalid_argument("invalid npy header length");
  }
  std::string bytes(length, ' ');
  if (!input.read(bytes.data(), length) || !bytes.ends_with('\n')) {
    throw std::invalid_argument("truncated npy header");
  }
  Header header{bytes};
  header.expect("{");
  bool shape = false, order = false;
  for (int i = 0; i < 3; ++i) {
    if (i) {
      header.expect(",");
    }
    auto key = header.quoted();
    header.expect(":");
    if (key == "descr") {
      dtype = header.quoted();
    } else if (key == "fortran_order") {
      header.expect("False");
      order = true;
    } else if (key == "shape") {
      header.expect("(");
      rows = header.dimension();
      header.expect(",");
      if (header.dimension() != width) {
        throw std::invalid_argument("npy feature count mismatch");
      }
      header.take(",");
      header.expect(")");
      shape = true;
    } else {
      throw std::invalid_argument("unknown npy header key");
    }
  }
  header.take(",");
  header.expect("}");
  header.expect("\n");
  if (!shape || !order || !header.text.empty()) {
    throw std::invalid_argument("invalid npy header");
  }
  if (dtype != "<f8" && dtype != "<f4" && dtype != "<i8" && dtype != "<u8" &&
      dtype != "<i4" && dtype != "<u4" && dtype != "<i2" && dtype != "<u2" &&
      dtype != "|i1" && dtype != "|u1") {
    throw std::invalid_argument("unsupported npy dtype");
  }
  const std::size_t size = dtype.back() - '0';
  if (width > buffer.max_size() / size ||
      (width && rows > SIZE_MAX / (width * size))) {
    throw std::invalid_argument("npy shape overflow");
  }
  if (rows) {
    buffer.resize(width * size);
  }
}

void NpyInput::append_row(std::istream& input, std::vector<double>& values) {
  if (buffer.empty()) {
    return;
  }
  if (!input.read(buffer.data(), buffer.size())) {
    throw std::invalid_argument("truncated npy data");
  }
  if (dtype == "<f8") {
    AppendValues<double>(buffer, values);
  } else if (dtype == "<f4") {
    AppendValues<float>(buffer, values);
  } else if (dtype == "<i8") {
    AppendValues<std::int64_t>(buffer, values);
  } else if (dtype == "<u8") {
    AppendValues<std::uint64_t>(buffer, values);
  } else if (dtype == "<i4") {
    AppendValues<std::int32_t>(buffer, values);
  } else if (dtype == "<u4") {
    AppendValues<std::uint32_t>(buffer, values);
  } else if (dtype == "<i2") {
    AppendValues<std::int16_t>(buffer, values);
  } else if (dtype == "<u2") {
    AppendValues<std::uint16_t>(buffer, values);
  } else if (dtype == "|i1") {
    AppendValues<std::int8_t>(buffer, values);
  } else {
    AppendValues<std::uint8_t>(buffer, values);
  }
}

void WriteNpyHeader(std::ostream& output,
                    std::size_t rows,
                    std::size_t columns) {
  if (columns && rows > SIZE_MAX / sizeof(double) / columns) {
    throw std::invalid_argument("npy output shape overflow");
  }
  std::string header = "{'descr': '<f8', 'fortran_order': False, 'shape': (" +
                       std::to_string(rows) + ", " + std::to_string(columns) +
                       "), }";
  // Fixed data offset allows seekable text-to-npy conversion in one pass.
  header.resize(117, ' ');
  output.write("\x93NUMPY\x01\x00\x76\x00", 10) << header << '\n';
}
}  // namespace pixie_cli
