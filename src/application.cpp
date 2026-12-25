#include <pixie/artifact.h>

#include "terminal_color.h"
#include "tree_commands.h"
#ifdef PIXIE_CLI_FOREST
#include "forest_commands.h"
#endif
#ifdef PIXIE_CLI_PROFILE
#include "cpu_profile.h"
#endif
#include <pixie/file_archive/implementations.h>
#include <pixie/io/file_output_sink.h>
#include <pixie/io/mapped_file.h>
#include <pixie/rank_select/implementations.h>
#include <pixie/rmq/implementations.h>
#include <pixie/serialization.h>
#include <pixie/storage/read_only_view.h>
#include <pixie/wavelet_tree/implementations.h>
#include <pixie_cli/application.h>
#include <simdjson.h>
#include <unistd.h>

#include <CLI/CLI.hpp>
#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#ifndef PIXIE_CLI_VERSION
#define PIXIE_CLI_VERSION "development"
#endif

#ifndef PIXIE_CLI_PIXIE_REVISION
#define PIXIE_CLI_PIXIE_REVISION "unknown"
#endif

namespace pixie_cli {
namespace {

constexpr int kSuccess = 0;
constexpr int kComparisonMismatch = 1;
constexpr int kUsageError = 2;
constexpr int kInputError = 3;
constexpr int kRuntimeError = 4;
constexpr std::string_view kRankImplementationName = "rank-select-support";
constexpr std::string_view kWaveletImplementationName = "wavelet-tree-index";

// Style the rendered fields after CLI11 has aligned and wrapped the text.
class TerminalHelpFormatter final : public CLI::Formatter {
  static void Highlight(std::string& text,
                        const std::string& field,
                        const char* style) {
    const auto pos = text.find(field);
    if (!field.empty() && pos != std::string::npos) {
      text.insert(pos + field.size(), kReset);
      text.insert(pos, style);
    }
  }

  std::string make_group(std::string group,
                         bool positional,
                         std::vector<const CLI::Option*> opts) const override {
    auto text = Formatter::make_group(group, positional, std::move(opts));
    Highlight(text, group + ":", "\033[1m");
    return text;
  }

  std::string make_option(const CLI::Option* opt,
                          bool positional) const override {
    auto text = Formatter::make_option(opt, positional);
    if (!positional) {
      for (const auto& name : opt->get_snames()) {
        Highlight(text, "-" + name, "\033[36m");
      }
      for (const auto& name : opt->get_lnames()) {
        Highlight(text, "--" + name, "\033[36m");
      }
    }
    return text;
  }

  std::string make_subcommands(const CLI::App* app,
                               CLI::AppFormatMode mode) const override {
    auto text = Formatter::make_subcommands(app, mode);
    Highlight(text, "SUBCOMMANDS:", "\033[1m");
    return text;
  }

  std::string make_subcommand(const CLI::App* sub) const override {
    auto text = Formatter::make_subcommand(sub);
    Highlight(text, sub->get_display_name(true), "\033[36m");
    return text;
  }

  std::string make_usage(const CLI::App* app, std::string name) const override {
    auto text = Formatter::make_usage(app, name);
    Highlight(text, name, "\033[36m");
    return text;
  }
};

class InvalidInput : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

enum class OutputFormat { kJson, kJsonLines, kText };
enum class ArtifactLoadMode { kRam, kMmap };
enum class WaveletInputType { kUtf8, kBytes, kIntegers };
enum class WaveletOutputType { kIntegers, kUtf8 };
enum class QueryFamily { kRankSelect, kRmq, kWaveletTree, kFileArchive };
enum class QueryOperation {
  kAccess,
  kRank1,
  kRank0,
  kSelect1,
  kSelect0,
  kArgMin,
  kMin,
  kRank,
  kSelect,
  kSegment,
  kExtract,
};

constexpr std::string_view OperationName(QueryOperation operation) {
  switch (operation) {
    case QueryOperation::kAccess:
      return "access";
    case QueryOperation::kRank1:
      return "rank1";
    case QueryOperation::kRank0:
      return "rank0";
    case QueryOperation::kSelect1:
      return "select1";
    case QueryOperation::kSelect0:
      return "select0";
    case QueryOperation::kArgMin:
      return "arg_min";
    case QueryOperation::kMin:
      return "min";
    case QueryOperation::kRank:
      return "rank";
    case QueryOperation::kSelect:
      return "select";
    case QueryOperation::kSegment:
      return "segment";
    case QueryOperation::kExtract:
      return "extract";
  }
  throw std::logic_error("unreachable query operation");
}

struct PackedBits {
  std::vector<std::uint64_t> words;
  std::size_t bit_count = 0;
  std::size_t one_count = 0;
};

struct WaveletData {
  std::vector<std::uint64_t> symbols;
  std::size_t alphabet_size = 0;
};

struct WaveletHistogram {
  std::vector<std::size_t> symbol_counts;
  std::size_t alphabet_size = 0;
};

struct JsonValue {
  using Integer = std::variant<std::int64_t, std::uint64_t>;
  using IntegerArray = std::vector<Integer>;
  using IntegerArrays = std::vector<IntegerArray>;
  using StringArray = std::vector<std::string>;
  using Storage = std::variant<bool,
                               std::int64_t,
                               std::uint64_t,
                               std::string,
                               IntegerArray,
                               IntegerArrays,
                               StringArray>;

  JsonValue(bool value) : storage(value) {}
  JsonValue(std::int64_t value) : storage(value) {}
  JsonValue(std::uint64_t value) : storage(value) {}
  JsonValue(const char* value) : storage(std::string(value)) {}
  JsonValue(std::string value) : storage(std::move(value)) {}
  JsonValue(std::string_view value) : storage(std::string(value)) {}
  JsonValue(IntegerArray value) : storage(std::move(value)) {}
  JsonValue(IntegerArrays value) : storage(std::move(value)) {}
  JsonValue(StringArray value) : storage(std::move(value)) {}

  template <class Integer>
    requires(std::is_integral_v<Integer> &&
             !std::is_same_v<std::remove_cv_t<Integer>, bool> &&
             !std::is_same_v<std::remove_cv_t<Integer>, std::int64_t> &&
             !std::is_same_v<std::remove_cv_t<Integer>, std::uint64_t>)
  JsonValue(Integer value)
      : storage([&]() -> Storage {
          if constexpr (std::is_signed_v<Integer>) {
            return static_cast<std::int64_t>(value);
          } else {
            return static_cast<std::uint64_t>(value);
          }
        }()) {}

  friend bool operator==(const JsonValue&, const JsonValue&) = default;

  Storage storage;
};

class JsonObject {
 public:
  using Field = std::pair<std::string, JsonValue>;

  JsonObject(std::initializer_list<Field> fields) : fields_(fields) {
    std::sort(fields_.begin(), fields_.end(),
              [](const Field& left, const Field& right) {
                return left.first < right.first;
              });
  }

  void Set(std::string field, JsonValue value) {
    const auto position = std::lower_bound(
        fields_.begin(), fields_.end(), std::string_view(field),
        [](const Field& existing, std::string_view name) {
          return existing.first < name;
        });
    if (position != fields_.end() && position->first == field) {
      position->second = std::move(value);
      return;
    }
    fields_.insert(position, Field(std::move(field), std::move(value)));
  }

  const JsonValue* Find(std::string_view field) const {
    const auto position =
        std::lower_bound(fields_.begin(), fields_.end(), field,
                         [](const Field& existing, std::string_view name) {
                           return existing.first < name;
                         });
    if (position != fields_.end() && position->first == field) {
      return &position->second;
    }
    return nullptr;
  }

  const std::vector<Field>& fields() const { return fields_; }

 private:
  std::vector<Field> fields_;
};

struct Query {
  std::size_t line = 0;
  QueryOperation operation = QueryOperation::kArgMin;
  std::optional<JsonValue> id;
  std::size_t first = 0;
  std::uint64_t symbol = 0;
  std::optional<std::uint64_t> separator;
  std::string path;
  bool ranges_specified = false;
  std::span<const std::pair<std::size_t, std::size_t>> ranges;
};

class InputSource {
 public:
  InputSource(const std::string& path, std::istream& standard_input)
      : stream_(&standard_input) {
    if (path == "-") {
      return;
    }
    file_.open(path);
    if (!file_) {
      throw InvalidInput("cannot open input file '" + path + "'");
    }
    stream_ = &file_;
  }

  std::istream& stream() { return *stream_; }

 private:
  std::ifstream file_;
  std::istream* stream_;
};

std::string VersionString() {
  return std::string("pixie ") + PIXIE_CLI_VERSION + " (Pixie " +
         PIXIE_CLI_PIXIE_REVISION + ")";
}

OutputFormat ParseOutputFormat(const std::string& format) {
  if (format == "json") {
    return OutputFormat::kJson;
  }
  if (format == "jsonl") {
    return OutputFormat::kJsonLines;
  }
  if (format == "text") {
    return OutputFormat::kText;
  }
  throw InvalidInput("unsupported output format '" + format + "'");
}

ArtifactLoadMode ParseArtifactLoadMode(const std::string& mode) {
  if (mode == "ram") {
    return ArtifactLoadMode::kRam;
  }
  if (mode == "mmap") {
    return ArtifactLoadMode::kMmap;
  }
  throw InvalidInput("unsupported artifact load mode '" + mode + "'");
}

pixie::DeserializationValidation ParseValidationMode(const std::string& mode) {
  if (mode == "quick") {
    return pixie::DeserializationValidation::kQuick;
  }
  if (mode == "full") {
    return pixie::DeserializationValidation::kFull;
  }
  throw InvalidInput("unsupported validation mode '" + mode + "'");
}

WaveletInputType ParseWaveletInputType(std::string_view value) {
  if (value == "utf8") {
    return WaveletInputType::kUtf8;
  }
  if (value == "bytes") {
    return WaveletInputType::kBytes;
  }
  if (value == "integers") {
    return WaveletInputType::kIntegers;
  }
  throw InvalidInput("unsupported wavelet input type '" + std::string(value) +
                     "'");
}

WaveletOutputType ParseWaveletOutputType(std::string_view value) {
  if (value == "integers") {
    return WaveletOutputType::kIntegers;
  }
  if (value == "utf8") {
    return WaveletOutputType::kUtf8;
  }
  throw InvalidInput("unsupported wavelet output type '" + std::string(value) +
                     "'");
}

pixie::WaveletTreeBuildType ParseWaveletBuildType(std::string_view value) {
  if (value == "standard") {
    return pixie::WaveletTreeBuildType::Standard;
  }
  if (value == "huffman") {
    return pixie::WaveletTreeBuildType::Huffman;
  }
  throw InvalidInput("unsupported wavelet build type '" + std::string(value) +
                     "'");
}

bool IsBlank(std::string_view line) {
  return std::all_of(line.begin(), line.end(), [](unsigned char character) {
    return std::isspace(character) != 0;
  });
}

template <class Callback>
void ForEachInputChunk(std::istream& input,
                       std::string_view read_error,
                       Callback callback) {
  std::array<char, 64 * 1024> buffer{};
  while (input) {
    input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
    callback(std::span<const char>(buffer.data(),
                                   static_cast<std::size_t>(input.gcount())));
  }
  if (input.bad()) {
    throw InvalidInput(std::string(read_error));
  }
}

PackedBits ReadPackedBits(std::istream& input) {
  PackedBits result;
  ForEachInputChunk(
      input, "failed while reading bit input",
      [&](std::span<const char> chunk) {
        for (const char raw_character : chunk) {
          const auto character = static_cast<unsigned char>(raw_character);
          if (std::isspace(character) != 0) {
            continue;
          }
          if (character != '0' && character != '1') {
            std::ostringstream message;
            message << "bit input contains invalid character '"
                    << static_cast<char>(character) << "'";
            throw InvalidInput(message.str());
          }
          if ((result.bit_count & 63U) == 0) {
            result.words.push_back(0);
          }
          if (character == '1') {
            result.words.back() |= std::uint64_t{1} << (result.bit_count & 63U);
            ++result.one_count;
          }
          ++result.bit_count;
        }
      });
  return result;
}

std::vector<std::int64_t> ReadInt64Values(std::istream& input) {
  std::vector<std::int64_t> result;
  std::string token;
  const auto append_token = [&]() {
    if (token.empty()) {
      return;
    }
    std::int64_t value = 0;
    const char* const begin = token.data();
    const char* const end = begin + token.size();
    const auto [position, error] = std::from_chars(begin, end, value, 10);
    if (error != std::errc() || position != end) {
      throw InvalidInput("invalid signed 64-bit integer '" + token + "'");
    }
    result.push_back(value);
    token.clear();
  };

  ForEachInputChunk(input, "failed while reading RMQ values",
                    [&](std::span<const char> chunk) {
                      for (const char raw_character : chunk) {
                        const auto character =
                            static_cast<unsigned char>(raw_character);
                        if (std::isspace(character) != 0) {
                          append_token();
                        } else {
                          token.push_back(static_cast<char>(character));
                        }
                      }
                    });
  append_token();
  return result;
}

class Utf8Decoder {
 public:
  template <class Callback>
  void Consume(std::uint8_t byte, std::size_t offset, Callback callback) {
    if (remaining_ == 0) {
      sequence_offset_ = offset;
      if (byte <= 0x7fU) {
        callback(byte);
      } else if (byte >= 0xc2U && byte <= 0xdfU) {
        code_point_ = byte & 0x1fU;
        minimum_ = 0x80U;
        remaining_ = 1;
      } else if (byte >= 0xe0U && byte <= 0xefU) {
        code_point_ = byte & 0x0fU;
        minimum_ = 0x800U;
        remaining_ = 2;
      } else if (byte >= 0xf0U && byte <= 0xf4U) {
        code_point_ = byte & 0x07U;
        minimum_ = 0x10000U;
        remaining_ = 3;
      } else {
        Fail(offset);
      }
      return;
    }

    if ((byte & 0xc0U) != 0x80U) {
      Fail(offset);
    }
    code_point_ = (code_point_ << 6U) | (byte & 0x3fU);
    --remaining_;
    if (remaining_ != 0) {
      return;
    }
    if (code_point_ < minimum_ || code_point_ > 0x10ffffU ||
        (code_point_ >= 0xd800U && code_point_ <= 0xdfffU)) {
      Fail(sequence_offset_);
    }
    callback(code_point_);
  }

  void Finish() const {
    if (remaining_ != 0) {
      throw InvalidInput("invalid UTF-8 sequence at byte offset " +
                         std::to_string(sequence_offset_) + ": truncated");
    }
  }

 private:
  [[noreturn]] static void Fail(std::size_t offset) {
    throw InvalidInput("invalid UTF-8 sequence at byte offset " +
                       std::to_string(offset));
  }

  std::uint32_t code_point_ = 0;
  std::uint32_t minimum_ = 0;
  std::size_t sequence_offset_ = 0;
  std::uint8_t remaining_ = 0;
};

template <class Callback>
void ForEachWaveletSymbol(std::istream& input,
                          WaveletInputType input_type,
                          std::uint64_t requested_alphabet_size,
                          Callback callback) {
  if (requested_alphabet_size > std::numeric_limits<std::size_t>::max()) {
    throw InvalidInput("--alphabet-size exceeds size_t");
  }

  std::size_t symbol_position = 0;
  const auto append_symbol = [&](std::uint64_t symbol) {
    if (requested_alphabet_size != 0 && symbol >= requested_alphabet_size) {
      throw InvalidInput("wavelet symbol " + std::to_string(symbol) +
                         " at position " + std::to_string(symbol_position) +
                         " must satisfy symbol < alphabet size " +
                         std::to_string(requested_alphabet_size));
    }
    callback(symbol);
    if (symbol_position == std::numeric_limits<std::size_t>::max()) {
      throw InvalidInput("wavelet input contains too many symbols");
    }
    ++symbol_position;
  };

  std::string integer_token;
  const auto append_integer = [&]() {
    if (integer_token.empty()) {
      return;
    }
    std::uint64_t value = 0;
    const char* const begin = integer_token.data();
    const char* const end = begin + integer_token.size();
    const auto [position, error] = std::from_chars(begin, end, value, 10);
    if (error != std::errc() || position != end) {
      throw InvalidInput("invalid unsigned 64-bit integer '" + integer_token +
                         "'");
    }
    append_symbol(value);
    integer_token.clear();
  };

  Utf8Decoder utf8;
  std::size_t byte_offset = 0;
  ForEachInputChunk(input, "failed while reading wavelet input",
                    [&](std::span<const char> chunk) {
                      for (const char raw_character : chunk) {
                        const auto byte =
                            static_cast<std::uint8_t>(raw_character);
                        if (input_type == WaveletInputType::kBytes) {
                          append_symbol(byte);
                        } else if (input_type == WaveletInputType::kUtf8) {
                          utf8.Consume(byte, byte_offset, append_symbol);
                        } else if (std::isspace(byte) != 0) {
                          append_integer();
                        } else {
                          integer_token.push_back(static_cast<char>(byte));
                        }
                        ++byte_offset;
                      }
                    });
  if (input_type == WaveletInputType::kUtf8) {
    utf8.Finish();
  } else if (input_type == WaveletInputType::kIntegers) {
    append_integer();
  }
}

WaveletData ReadWaveletData(std::istream& input,
                            WaveletInputType input_type,
                            std::uint64_t requested_alphabet_size) {
  WaveletData result;
  std::uint64_t maximum_symbol = 0;
  ForEachWaveletSymbol(input, input_type, requested_alphabet_size,
                       [&](std::uint64_t symbol) {
                         maximum_symbol = std::max(maximum_symbol, symbol);
                         result.symbols.push_back(symbol);
                       });

  if (requested_alphabet_size != 0) {
    result.alphabet_size = static_cast<std::size_t>(requested_alphabet_size);
  } else if (!result.symbols.empty()) {
    if (maximum_symbol >= std::numeric_limits<std::size_t>::max()) {
      throw InvalidInput("cannot infer alphabet size because maximum symbol " +
                         std::to_string(maximum_symbol) +
                         " cannot be incremented");
    }
    result.alphabet_size = static_cast<std::size_t>(maximum_symbol + 1U);
  }
  return result;
}

WaveletHistogram CountWaveletSymbols(std::istream& input,
                                     WaveletInputType input_type,
                                     std::uint64_t requested_alphabet_size) {
  WaveletHistogram result;
  if (requested_alphabet_size != 0) {
    if (requested_alphabet_size > std::numeric_limits<std::size_t>::max()) {
      throw InvalidInput("--alphabet-size exceeds size_t");
    }
    result.symbol_counts.resize(
        static_cast<std::size_t>(requested_alphabet_size));
  }

  ForEachWaveletSymbol(
      input, input_type, requested_alphabet_size, [&](std::uint64_t symbol) {
        if (requested_alphabet_size == 0) {
          if (symbol >= std::numeric_limits<std::size_t>::max()) {
            throw InvalidInput(
                "cannot infer alphabet size because maximum symbol " +
                std::to_string(symbol) + " cannot be incremented");
          }
          const std::size_t required_size =
              static_cast<std::size_t>(symbol) + 1;
          if (result.symbol_counts.size() < required_size) {
            result.symbol_counts.resize(required_size);
          }
        }
        std::size_t& count =
            result.symbol_counts[static_cast<std::size_t>(symbol)];
        if (count == std::numeric_limits<std::size_t>::max()) {
          throw InvalidInput("wavelet symbol count exceeds size_t");
        }
        ++count;
      });
  result.alphabet_size = result.symbol_counts.size();
  return result;
}

class TemporaryWaveletInput {
 public:
  explicit TemporaryWaveletInput(std::istream& input) {
    std::string path_template =
        (std::filesystem::temp_directory_path() / "pixie-wt-input-XXXXXX")
            .string();
    std::vector<char> mutable_path(path_template.begin(), path_template.end());
    mutable_path.push_back('\0');
    const int descriptor = ::mkstemp(mutable_path.data());
    if (descriptor == -1) {
      throw InvalidInput(
          "cannot create temporary wavelet input: " +
          std::error_code(errno, std::generic_category()).message());
    }
    path_ = mutable_path.data();
    if (::close(descriptor) != 0) {
      const std::string message =
          std::error_code(errno, std::generic_category()).message();
      Remove();
      throw InvalidInput("cannot close temporary wavelet input: " + message);
    }

    try {
      std::ofstream output(path_, std::ios::binary | std::ios::trunc);
      if (!output) {
        throw InvalidInput("cannot open temporary wavelet input");
      }
      ForEachInputChunk(input, "failed while reading wavelet input from stdin",
                        [&](std::span<const char> chunk) {
                          output.write(
                              chunk.data(),
                              static_cast<std::streamsize>(chunk.size()));
                          if (!output) {
                            throw InvalidInput(
                                "failed while writing temporary wavelet input");
                          }
                        });
      output.close();
      if (!output) {
        throw InvalidInput("failed while closing temporary wavelet input");
      }
    } catch (...) {
      Remove();
      throw;
    }
  }

  TemporaryWaveletInput(const TemporaryWaveletInput&) = delete;
  TemporaryWaveletInput& operator=(const TemporaryWaveletInput&) = delete;

  ~TemporaryWaveletInput() { Remove(); }

  const std::string& path() const { return path_; }

 private:
  void Remove() noexcept {
    std::error_code ignored;
    std::filesystem::remove(path_, ignored);
  }

  std::string path_;
};

std::vector<std::byte> ReadBinaryInput(const std::string& path,
                                       std::istream& standard_input) {
  std::ifstream file;
  std::istream* input = &standard_input;
  if (path != "-") {
    file.open(path, std::ios::binary);
    if (!file) {
      throw InvalidInput("cannot open index file '" + path + "'");
    }
    input = &file;
  }

  std::vector<std::byte> bytes;
  const std::string read_error =
      "failed while reading index file '" + path + "'";
  ForEachInputChunk(*input, read_error, [&](std::span<const char> chunk) {
    const auto byte_chunk = std::as_bytes(chunk);
    bytes.insert(bytes.end(), byte_chunk.begin(), byte_chunk.end());
  });
  return bytes;
}

void RequireCompleteArtifact(const pixie::BinaryReader& reader) {
  if (!reader.empty()) {
    throw InvalidInput("index artifact contains trailing bytes");
  }
}

template <class Callback>
int WithArtifactBytes(const std::string& path,
                      ArtifactLoadMode mode,
                      std::istream& standard_input,
                      Callback callback) {
  try {
    if (mode == ArtifactLoadMode::kRam) {
      const std::vector<std::byte> bytes =
          ReadBinaryInput(path, standard_input);
      return callback(std::span<const std::byte>(bytes));
    }
    if (path == "-") {
      throw InvalidInput("--load-mode mmap requires a named --index file");
    }
    const pixie::io::MappedFile mapping(path);
    return callback(mapping.as_bytes());
  } catch (const InvalidInput&) {
    throw;
  } catch (const std::invalid_argument& error) {
    throw InvalidInput("invalid index artifact '" + path +
                       "': " + error.what());
  } catch (const std::length_error& error) {
    throw InvalidInput("invalid index artifact '" + path +
                       "': " + error.what());
  } catch (const std::system_error& error) {
    throw InvalidInput("cannot load index file '" + path +
                       "': " + error.what());
  }
}

template <class Index>
void WriteArtifact(const std::string& path, const Index& index) {
  if (path == "-") {
    throw InvalidInput(
        "--output requires a named seekable file; stdout is unsupported");
  }
  pixie::io::FileOutputSink sink(path);
  pixie::BinaryWriter writer(sink);
  index.serialize(writer);
  writer.finish();
}

std::string IndexedFieldName(std::string_view field,
                             std::size_t outer_index,
                             std::size_t inner_index) {
  std::string result(field);
  if (outer_index != std::numeric_limits<std::size_t>::max()) {
    result += '[' + std::to_string(outer_index) + ']';
  }
  if (inner_index != std::numeric_limits<std::size_t>::max()) {
    result += '[' + std::to_string(inner_index) + ']';
  }
  return result;
}

std::uint64_t ReadUint64Value(
    simdjson::ondemand::value value,
    std::string_view field,
    std::size_t line,
    std::size_t outer_index = std::numeric_limits<std::size_t>::max(),
    std::size_t inner_index = std::numeric_limits<std::size_t>::max()) {
  std::uint64_t unsigned_value = 0;
  if (value.type() != simdjson::ondemand::json_type::number) {
    throw InvalidInput("query line " + std::to_string(line) + " field '" +
                       IndexedFieldName(field, outer_index, inner_index) +
                       "' must be an integer");
  }
  simdjson::ondemand::number number = value.get_number();
  switch (number.get_number_type()) {
    case simdjson::ondemand::number_type::signed_integer: {
      const std::int64_t signed_value = number.get_int64();
      if (signed_value < 0) {
        throw InvalidInput("query line " + std::to_string(line) + " field '" +
                           IndexedFieldName(field, outer_index, inner_index) +
                           "' must be non-negative");
      }
      unsigned_value = static_cast<std::uint64_t>(signed_value);
      break;
    }
    case simdjson::ondemand::number_type::unsigned_integer:
      unsigned_value = number.get_uint64();
      break;
    case simdjson::ondemand::number_type::floating_point_number:
    case simdjson::ondemand::number_type::big_integer:
      throw InvalidInput("query line " + std::to_string(line) + " field '" +
                         IndexedFieldName(field, outer_index, inner_index) +
                         "' must be an integer");
  }
  return unsigned_value;
}

std::uint64_t ReadWaveletSymbol(simdjson::ondemand::value value,
                                std::string_view field,
                                std::size_t line) {
  if (value.type() == simdjson::ondemand::json_type::number) {
    return ReadUint64Value(value, field, line);
  }
  const auto fail = [field, line]() -> void {
    throw InvalidInput("query line " + std::to_string(line) + " field '" +
                       std::string(field) +
                       "' must be an unsigned integer or a UTF-8 string "
                       "containing exactly one Unicode code point");
  };
  if (value.type() != simdjson::ondemand::json_type::string) {
    fail();
  }

  std::optional<std::uint64_t> symbol;
  Utf8Decoder decoder;
  try {
    const std::string_view encoded = value.get_string();
    for (std::size_t offset = 0; offset < encoded.size(); ++offset) {
      decoder.Consume(static_cast<std::uint8_t>(encoded[offset]), offset,
                      [&](std::uint64_t code_point) {
                        if (symbol.has_value()) {
                          fail();
                        }
                        symbol = code_point;
                      });
    }
    decoder.Finish();
  } catch (const InvalidInput&) {
    fail();
  }
  if (!symbol.has_value()) {
    fail();
  }
  return *symbol;
}

std::size_t ReadIndexValue(
    simdjson::ondemand::value value,
    std::string_view field,
    std::size_t line,
    std::size_t outer_index = std::numeric_limits<std::size_t>::max(),
    std::size_t inner_index = std::numeric_limits<std::size_t>::max()) {
  const std::uint64_t unsigned_value =
      ReadUint64Value(value, field, line, outer_index, inner_index);
  if (unsigned_value > std::numeric_limits<std::size_t>::max()) {
    throw InvalidInput("query line " + std::to_string(line) + " field '" +
                       IndexedFieldName(field, outer_index, inner_index) +
                       "' exceeds size_t");
  }
  return static_cast<std::size_t>(unsigned_value);
}

JsonValue ReadId(simdjson::ondemand::value value, std::size_t line) {
  if (value.type() == simdjson::ondemand::json_type::string) {
    return std::string(std::string_view(value.get_string()));
  }
  if (value.type() != simdjson::ondemand::json_type::number) {
    throw InvalidInput("query line " + std::to_string(line) +
                       " field 'id' must be a string or integer");
  }
  simdjson::ondemand::number number = value.get_number();
  switch (number.get_number_type()) {
    case simdjson::ondemand::number_type::signed_integer:
      return number.get_int64();
    case simdjson::ondemand::number_type::unsigned_integer:
      return number.get_uint64();
    case simdjson::ondemand::number_type::floating_point_number:
    case simdjson::ondemand::number_type::big_integer:
      throw InvalidInput("query line " + std::to_string(line) +
                         " field 'id' must be a string or integer");
  }
  throw std::logic_error("unreachable JSON number type");
}

enum QueryField : std::uint16_t {
  kIdField = 1U << 0U,
  kOpField = 1U << 1U,
  kPositionField = 1U << 2U,
  kEndField = 1U << 3U,
  kRankField = 1U << 4U,
  kRangesField = 1U << 5U,
  kSymbolField = 1U << 6U,
  kSeparatorField = 1U << 7U,
  kPathField = 1U << 8U,
};

QueryField ParseQueryField(std::string_view field,
                           QueryFamily family,
                           std::size_t line) {
  if (field == "id") {
    return kIdField;
  }
  if (field == "op") {
    return kOpField;
  }
  if (family == QueryFamily::kRankSelect) {
    if (field == "position") {
      return kPositionField;
    }
    if (field == "end") {
      return kEndField;
    }
    if (field == "rank") {
      return kRankField;
    }
  } else if (family == QueryFamily::kRmq) {
    if (field == "ranges") {
      return kRangesField;
    }
  } else if (family == QueryFamily::kWaveletTree) {
    if (field == "symbol") {
      return kSymbolField;
    }
    if (field == "end") {
      return kEndField;
    }
    if (field == "rank") {
      return kRankField;
    }
    if (field == "ranges") {
      return kRangesField;
    }
    if (field == "separator") {
      return kSeparatorField;
    }
  } else {
    if (field == "path") {
      return kPathField;
    }
    if (field == "ranges") {
      return kRangesField;
    }
  }
  throw InvalidInput("query line " + std::to_string(line) +
                     " contains unknown field '" + std::string(field) + "'");
}

void ValidateFields(std::uint16_t fields,
                    std::uint16_t allowed,
                    std::size_t line) {
  constexpr std::array<std::pair<QueryField, std::string_view>, 9> names = {{
      {kEndField, "end"},
      {kIdField, "id"},
      {kOpField, "op"},
      {kPathField, "path"},
      {kPositionField, "position"},
      {kRangesField, "ranges"},
      {kRankField, "rank"},
      {kSeparatorField, "separator"},
      {kSymbolField, "symbol"},
  }};
  for (const auto& [bit, name] : names) {
    if ((fields & bit) != 0U && (allowed & bit) == 0U) {
      throw InvalidInput("query line " + std::to_string(line) +
                         " contains unknown field '" + std::string(name) + "'");
    }
  }
}

void RequireField(bool present, std::string_view field, std::size_t line) {
  if (!present) {
    throw InvalidInput("query line " + std::to_string(line) +
                       " is missing field '" + std::string(field) + "'");
  }
}

Query ParseQuery(simdjson::ondemand::parser& parser,
                 std::string& line,
                 std::vector<std::pair<std::size_t, std::size_t>>& ranges,
                 std::size_t line_number,
                 QueryFamily family) {
  try {
    if (line.capacity() - line.size() < simdjson::SIMDJSON_PADDING) {
      line.reserve(line.size() + simdjson::SIMDJSON_PADDING);
    }
    simdjson::ondemand::document document = parser.iterate(line);
    if (document.type() != simdjson::ondemand::json_type::object) {
      throw InvalidInput("query line " + std::to_string(line_number) +
                         " must contain a JSON object");
    }

    Query query;
    query.line = line_number;
    ranges.clear();
    std::optional<std::size_t> position;
    std::optional<std::size_t> end;
    std::optional<std::size_t> rank;
    std::optional<std::uint64_t> symbol;
    std::optional<std::uint64_t> separator;
    std::optional<std::string> path;
    std::string_view operation_name;
    bool has_op = false;
    bool has_ranges = false;
    std::uint16_t fields = 0;

    for (simdjson::ondemand::field field : document.get_object()) {
      const std::string_view name = field.unescaped_key();
      const QueryField field_bit = ParseQueryField(name, family, line_number);
      fields |= field_bit;
      simdjson::ondemand::value value = field.value();
      if (field_bit == kIdField) {
        query.id = ReadId(value, line_number);
      } else if (field_bit == kOpField) {
        if (value.type() != simdjson::ondemand::json_type::string) {
          throw InvalidInput("query line " + std::to_string(line_number) +
                             " field 'op' must be a string");
        }
        operation_name = value.get_string();
        has_op = true;
      } else if (field_bit == kPositionField) {
        position = ReadIndexValue(value, "position", line_number);
      } else if (field_bit == kEndField) {
        end = ReadIndexValue(value, "end", line_number);
      } else if (field_bit == kRankField) {
        rank = ReadIndexValue(value, "rank", line_number);
      } else if (field_bit == kSymbolField) {
        symbol = ReadWaveletSymbol(value, "symbol", line_number);
      } else if (field_bit == kSeparatorField) {
        separator = ReadWaveletSymbol(value, "separator", line_number);
      } else if (field_bit == kPathField) {
        if (value.type() != simdjson::ondemand::json_type::string) {
          throw InvalidInput("query line " + std::to_string(line_number) +
                             " field 'path' must be a string");
        }
        path = std::string(std::string_view(value.get_string()));
      } else if (field_bit == kRangesField) {
        has_ranges = true;
        ranges.clear();
        if (value.type() != simdjson::ondemand::json_type::array) {
          throw InvalidInput("query line " + std::to_string(line_number) +
                             " field 'ranges' must be an array");
        }
        std::size_t range_index = 0;
        for (simdjson::ondemand::value range_value : value.get_array()) {
          if (range_value.type() != simdjson::ondemand::json_type::array) {
            throw InvalidInput("query line " + std::to_string(line_number) +
                               " field 'ranges[" + std::to_string(range_index) +
                               "]' must be a two-element array");
          }
          std::array<std::size_t, 2> bounds{};
          std::size_t bound_count = 0;
          for (simdjson::ondemand::value bound : range_value.get_array()) {
            if (bound_count < bounds.size()) {
              bounds[bound_count] = ReadIndexValue(bound, "ranges", line_number,
                                                   range_index, bound_count);
            }
            ++bound_count;
          }
          if (bound_count != bounds.size()) {
            throw InvalidInput("query line " + std::to_string(line_number) +
                               " field 'ranges[" + std::to_string(range_index) +
                               "]' must be a two-element array");
          }
          ranges.emplace_back(bounds[0], bounds[1]);
          ++range_index;
        }
      }
    }
    if (!document.at_end()) {
      throw simdjson::simdjson_error(simdjson::TRAILING_CONTENT);
    }

    if (family == QueryFamily::kRmq) {
      if (has_op && operation_name == "min") {
        query.operation = QueryOperation::kMin;
      } else if (has_op && operation_name != "arg_min") {
        throw InvalidInput("query line " + std::to_string(line_number) +
                           " has unsupported RMQ operation '" +
                           std::string(operation_name) + "'");
      }
      ValidateFields(fields, kIdField | kOpField | kRangesField, line_number);
      RequireField(has_ranges, "ranges", line_number);
      if (ranges.empty()) {
        throw InvalidInput("query line " + std::to_string(line_number) +
                           " field 'ranges' must not be empty");
      }
      query.ranges = ranges;
      return query;
    }

    if (family == QueryFamily::kWaveletTree) {
      RequireField(has_op, "op", line_number);
      if (operation_name == "rank") {
        query.operation = QueryOperation::kRank;
        ValidateFields(fields, kIdField | kOpField | kSymbolField | kEndField,
                       line_number);
        RequireField(symbol.has_value(), "symbol", line_number);
        RequireField(end.has_value(), "end", line_number);
        query.symbol = *symbol;
        query.first = *end;
      } else if (operation_name == "select") {
        query.operation = QueryOperation::kSelect;
        ValidateFields(fields, kIdField | kOpField | kSymbolField | kRankField,
                       line_number);
        RequireField(symbol.has_value(), "symbol", line_number);
        RequireField(rank.has_value(), "rank", line_number);
        query.symbol = *symbol;
        query.first = *rank;
      } else if (operation_name == "segment") {
        query.operation = QueryOperation::kSegment;
        ValidateFields(fields,
                       kIdField | kOpField | kRangesField | kSeparatorField,
                       line_number);
        RequireField(has_ranges, "ranges", line_number);
        if (ranges.empty()) {
          throw InvalidInput("query line " + std::to_string(line_number) +
                             " field 'ranges' must not be empty");
        }
        query.ranges = ranges;
        query.separator = separator;
      } else {
        throw InvalidInput("query line " + std::to_string(line_number) +
                           " has unsupported wavelet-tree operation '" +
                           std::string(operation_name) + "'");
      }
      return query;
    }

    if (family == QueryFamily::kFileArchive) {
      RequireField(has_op, "op", line_number);
      if (operation_name != "extract") {
        throw InvalidInput("query line " + std::to_string(line_number) +
                           " has unsupported archive operation '" +
                           std::string(operation_name) + "'");
      }
      query.operation = QueryOperation::kExtract;
      ValidateFields(fields, kIdField | kOpField | kPathField | kRangesField,
                     line_number);
      RequireField(path.has_value(), "path", line_number);
      if (has_ranges && ranges.empty()) {
        throw InvalidInput("query line " + std::to_string(line_number) +
                           " field 'ranges' must not be empty");
      }
      query.path = std::move(*path);
      query.ranges_specified = has_ranges;
      query.ranges = ranges;
      return query;
    }

    RequireField(has_op, "op", line_number);
    if (operation_name == "access") {
      query.operation = QueryOperation::kAccess;
    } else if (operation_name == "rank1") {
      query.operation = QueryOperation::kRank1;
    } else if (operation_name == "rank0") {
      query.operation = QueryOperation::kRank0;
    } else if (operation_name == "select1") {
      query.operation = QueryOperation::kSelect1;
    } else if (operation_name == "select0") {
      query.operation = QueryOperation::kSelect0;
    } else {
      throw InvalidInput("query line " + std::to_string(line_number) +
                         " has unsupported rank-select operation '" +
                         std::string(operation_name) + "'");
    }
    if (query.operation == QueryOperation::kAccess) {
      ValidateFields(fields, kIdField | kOpField | kPositionField, line_number);
      RequireField(position.has_value(), "position", line_number);
      query.first = *position;
    } else if (query.operation == QueryOperation::kRank1 ||
               query.operation == QueryOperation::kRank0) {
      ValidateFields(fields, kIdField | kOpField | kEndField, line_number);
      RequireField(end.has_value(), "end", line_number);
      query.first = *end;
    } else {
      ValidateFields(fields, kIdField | kOpField | kRankField, line_number);
      RequireField(rank.has_value(), "rank", line_number);
      query.first = *rank;
    }
    return query;
  } catch (const simdjson::simdjson_error& error) {
    throw InvalidInput("query line " + std::to_string(line_number) +
                       " is not valid JSON: " + error.what());
  }
}

template <class Callback>
void ForEachQuery(std::istream& input, QueryFamily family, Callback callback) {
  std::size_t line_number = 0;
  simdjson::ondemand::parser parser;
  std::vector<std::pair<std::size_t, std::size_t>> ranges;
  std::string line;
  while (std::getline(input, line)) {
    ++line_number;
    if (IsBlank(line)) {
      continue;
    }
    if (!callback(ParseQuery(parser, line, ranges, line_number, family))) {
      break;
    }
  }
  if (input.bad()) {
    throw InvalidInput("failed while reading JSONL queries");
  }
}

void AppendIndent(simdjson::builder::string_builder& builder,
                  std::size_t depth) {
  for (std::size_t index = 0; index < depth; ++index) {
    builder.append_raw("  ");
  }
}

void AppendIntegerArray(simdjson::builder::string_builder& builder,
                        const JsonValue::IntegerArray& values,
                        bool pretty,
                        std::size_t depth) {
  builder.start_array();
  for (std::size_t index = 0; index < values.size(); ++index) {
    if (index != 0) {
      builder.append_comma();
    }
    if (pretty) {
      builder.append_raw("\n");
      AppendIndent(builder, depth + 1);
    }
    std::visit([&](const auto integer) { builder.append(integer); },
               values[index]);
  }
  if (pretty && !values.empty()) {
    builder.append_raw("\n");
    AppendIndent(builder, depth);
  }
  builder.end_array();
}

void AppendIntegerArrays(simdjson::builder::string_builder& builder,
                         const JsonValue::IntegerArrays& arrays,
                         bool pretty,
                         std::size_t depth) {
  builder.start_array();
  for (std::size_t index = 0; index < arrays.size(); ++index) {
    if (index != 0) {
      builder.append_comma();
    }
    if (pretty) {
      builder.append_raw("\n");
      AppendIndent(builder, depth + 1);
    }
    AppendIntegerArray(builder, arrays[index], pretty, depth + 1);
  }
  if (pretty && !arrays.empty()) {
    builder.append_raw("\n");
    AppendIndent(builder, depth);
  }
  builder.end_array();
}

void AppendJsonValue(simdjson::builder::string_builder& builder,
                     const JsonValue& value,
                     bool pretty,
                     std::size_t depth) {
  std::visit(
      [&](const auto& item) {
        using Item = std::remove_cvref_t<decltype(item)>;
        if constexpr (std::is_same_v<Item, std::string>) {
          builder.escape_and_append_with_quotes(item);
        } else if constexpr (std::is_same_v<Item, JsonValue::IntegerArray>) {
          AppendIntegerArray(builder, item, pretty, depth);
        } else if constexpr (std::is_same_v<Item, JsonValue::IntegerArrays>) {
          AppendIntegerArrays(builder, item, pretty, depth);
        } else if constexpr (std::is_same_v<Item, JsonValue::StringArray>) {
          builder.start_array();
          for (std::size_t index = 0; index < item.size(); ++index) {
            if (index != 0) {
              builder.append_comma();
            }
            if (pretty) {
              builder.append_raw("\n");
              AppendIndent(builder, depth + 1);
            }
            builder.escape_and_append_with_quotes(item[index]);
          }
          if (pretty && !item.empty()) {
            builder.append_raw("\n");
            AppendIndent(builder, depth);
          }
          builder.end_array();
        } else {
          builder.append(item);
        }
      },
      value.storage);
}

void AppendJsonObject(simdjson::builder::string_builder& builder,
                      const JsonObject& object,
                      bool pretty) {
  builder.start_object();
  const auto& fields = object.fields();
  for (std::size_t index = 0; index < fields.size(); ++index) {
    if (index != 0) {
      builder.append_comma();
    }
    if (pretty) {
      builder.append_raw("\n");
      AppendIndent(builder, 1);
    }
    builder.escape_and_append_with_quotes(fields[index].first);
    builder.append_colon();
    if (pretty) {
      builder.append_raw(" ");
    }
    AppendJsonValue(builder, fields[index].second, pretty, 1);
  }
  if (pretty && !fields.empty()) {
    builder.append_raw("\n");
  }
  builder.end_object();
}

std::string_view JsonView(simdjson::builder::string_builder& builder) {
  std::string_view view;
  const simdjson::error_code error = builder.view().get(view);
  if (error != simdjson::SUCCESS) {
    throw std::runtime_error(std::string("failed to serialize JSON: ") +
                             simdjson::error_message(error));
  }
  return view;
}

simdjson::builder::string_builder& ResetJsonBuilder() {
  thread_local simdjson::builder::string_builder builder;
  builder.clear();
  return builder;
}

void AppendCompactJson(simdjson::builder::string_builder& builder,
                       const JsonValue& value) {
  AppendJsonValue(builder, value, false, 0);
}

void AppendCompactJson(simdjson::builder::string_builder& builder,
                       const JsonValue::IntegerArray& values) {
  AppendIntegerArray(builder, values, false, 0);
}

template <class Value>
void WriteCompactJson(std::ostream& output, const Value& value) {
  auto& builder = ResetJsonBuilder();
  AppendCompactJson(builder, value);
  output << JsonView(builder);
}

template <class Result>
void WriteQueryResult(std::ostream& output,
                      OutputFormat format,
                      const Query& query,
                      const Result& result) {
  if (format == OutputFormat::kJsonLines) {
    auto& builder = ResetJsonBuilder();
    builder.start_object();
    if (query.id.has_value()) {
      builder.escape_and_append_with_quotes("id");
      builder.append_colon();
      AppendJsonValue(builder, *query.id, false, 0);
      builder.append_comma();
    }
    builder.escape_and_append_with_quotes("line");
    builder.append_colon();
    builder.append(query.line);
    builder.append_comma();
    builder.escape_and_append_with_quotes("op");
    builder.append_colon();
    builder.escape_and_append_with_quotes(OperationName(query.operation));
    builder.append_comma();
    builder.escape_and_append_with_quotes("result");
    builder.append_colon();
    AppendCompactJson(builder, result);
    builder.end_object();
    output << JsonView(builder) << '\n';
    return;
  }
  if (query.id.has_value()) {
    WriteCompactJson(output, *query.id);
    output << '\t';
  }
  WriteCompactJson(output, result);
  output << '\n';
}

void WriteObject(std::ostream& output,
                 OutputFormat format,
                 const JsonObject& object,
                 std::initializer_list<std::string_view> text_field_order) {
  if (format != OutputFormat::kText) {
    auto& builder = ResetJsonBuilder();
    AppendJsonObject(builder, object, format == OutputFormat::kJson);
    output << JsonView(builder) << '\n';
    return;
  }
  for (const std::string_view field : text_field_order) {
    const JsonValue* value = object.Find(field);
    if (value != nullptr) {
      output << field << '=';
      if (const auto* string = std::get_if<std::string>(&value->storage)) {
        output << *string;
      } else {
        WriteCompactJson(output, *value);
      }
      output << '\n';
    }
  }
}

pixie::RankSelectSupport<>::SelectSupport ParseSelectSupport(
    std::string_view value) {
  using SelectSupport = pixie::RankSelectSupport<>::SelectSupport;
  if (value == "none") {
    return SelectSupport::kNone;
  }
  if (value == "select1") {
    return SelectSupport::kSelect1;
  }
  if (value == "select0") {
    return SelectSupport::kSelect0;
  }
  if (value == "both") {
    return SelectSupport::kBoth;
  }
  throw InvalidInput("unsupported select support '" + std::string(value) + "'");
}

pixie::RankSelectSupport<> BuildRankSupport(
    const PackedBits& bits,
    std::string_view select_support_name) {
  return pixie::RankSelectSupport<>(bits.words, bits.bit_count,
                                    ParseSelectSupport(select_support_name),
                                    bits.one_count);
}

template <class MetadataStorage>
void ValidateRankQuery(
    const Query& query,
    const pixie::RankSelectSupport<MetadataStorage>& support) {
  const std::size_t bit_count = support.size();
  if (query.operation == QueryOperation::kAccess) {
    if (query.first >= bit_count) {
      throw InvalidInput("query line " + std::to_string(query.line) +
                         " position is outside [0, size)");
    }
    return;
  }
  if (query.operation == QueryOperation::kRank1 ||
      query.operation == QueryOperation::kRank0) {
    if (query.first > bit_count) {
      throw InvalidInput("query line " + std::to_string(query.line) +
                         " end is outside [0, size]");
    }
    return;
  }
  if (query.first == 0) {
    throw InvalidInput("query line " + std::to_string(query.line) +
                       " select rank must be one-based");
  }
  const std::size_t one_count = support.rank(bit_count);
  if (query.operation == QueryOperation::kSelect1) {
    if (!support.supports_select1()) {
      throw InvalidInput("query line " + std::to_string(query.line) +
                         " requires select1 support");
    }
    if (query.first > one_count) {
      throw InvalidInput("query line " + std::to_string(query.line) +
                         " select1 rank exceeds the one count");
    }
    return;
  }
  if (!support.supports_select0()) {
    throw InvalidInput("query line " + std::to_string(query.line) +
                       " requires select0 support");
  }
  if (query.first > bit_count - one_count) {
    throw InvalidInput("query line " + std::to_string(query.line) +
                       " select0 rank exceeds the zero count");
  }
}

template <class MetadataStorage>
JsonValue ExecuteRankQuery(
    const Query& query,
    const pixie::RankSelectSupport<MetadataStorage>& support) {
  if (query.operation == QueryOperation::kAccess) {
    return support[query.first] ? 1 : 0;
  }
  if (query.operation == QueryOperation::kRank1) {
    return support.rank(query.first);
  }
  if (query.operation == QueryOperation::kRank0) {
    return support.rank0(query.first);
  }
  if (query.operation == QueryOperation::kSelect1) {
    return support.select(query.first);
  }
  return support.select0(query.first);
}

bool BitAt(const PackedBits& bits, std::size_t position) {
  return ((bits.words[position >> 6U] >> (position & 63U)) & 1U) != 0;
}

JsonValue ExecuteNaiveRankQuery(const Query& query, const PackedBits& bits) {
  if (query.operation == QueryOperation::kAccess) {
    return BitAt(bits, query.first) ? 1 : 0;
  }
  if (query.operation == QueryOperation::kRank1 ||
      query.operation == QueryOperation::kRank0) {
    std::size_t ones = 0;
    for (std::size_t position = 0; position < query.first; ++position) {
      ones += BitAt(bits, position) ? 1U : 0U;
    }
    return query.operation == QueryOperation::kRank1 ? ones
                                                     : query.first - ones;
  }
  const bool selected_bit = query.operation == QueryOperation::kSelect1;
  std::size_t remaining = query.first;
  for (std::size_t position = 0; position < bits.bit_count; ++position) {
    if (BitAt(bits, position) == selected_bit && --remaining == 0) {
      return position;
    }
  }
  throw std::logic_error("validated select query has no naive answer");
}

struct SegmentLayout {
  std::size_t range_limit = 0;
  std::size_t separator_occurrences = 0;
};

template <class Index>
SegmentLayout GetSegmentLayout(const Query& query, const Index& index) {
  const std::size_t size = index.size();
  if (!query.separator.has_value()) {
    return {.range_limit = size};
  }
  if (size == 0) {
    return {};
  }

  const std::uint64_t separator = *query.separator;
  const std::size_t occurrences = index.rank(separator, size);
  const bool ends_with_separator =
      occurrences != index.rank(separator, size - 1);
  return {.range_limit =
              occurrences + static_cast<std::size_t>(!ends_with_separator),
          .separator_occurrences = occurrences};
}

template <class Index>
std::size_t ResolveSegmentBoundary(const Query& query,
                                   const Index& index,
                                   const SegmentLayout& layout,
                                   std::size_t boundary) {
  if (!query.separator.has_value() || boundary == 0) {
    return boundary;
  }
  if (boundary > layout.separator_occurrences) {
    return index.size();
  }
  if (*query.separator == 0 && layout.separator_occurrences == index.size()) {
    // Pixie's rootless all-zero representation has no select metadata.
    return boundary;
  }
  return index.select(*query.separator, boundary) + 1;
}

template <class Index>
void ValidateWaveletQuery(const Query& query, const Index& index) {
  const std::size_t size = index.size();
  if (query.operation == QueryOperation::kRank) {
    if (query.first > size) {
      throw InvalidInput("query line " + std::to_string(query.line) + " end " +
                         std::to_string(query.first) +
                         " must satisfy 0 <= end <= " + std::to_string(size));
    }
    return;
  }
  if (query.operation == QueryOperation::kSelect) {
    if (query.first == 0) {
      throw InvalidInput("query line " + std::to_string(query.line) +
                         " select rank must be one-based");
    }
    const std::size_t occurrences = index.rank(query.symbol, size);
    if (query.first > occurrences) {
      throw InvalidInput("query line " + std::to_string(query.line) +
                         " select rank " + std::to_string(query.first) +
                         " for symbol " + std::to_string(query.symbol) +
                         " exceeds its occurrence count " +
                         std::to_string(occurrences));
    }
    return;
  }
  const SegmentLayout layout = GetSegmentLayout(query, index);
  for (const auto& [left, right] : query.ranges) {
    if (left <= right && right <= layout.range_limit) {
      continue;
    }
    const std::string coordinate_name =
        query.separator.has_value() ? "record count " : "size ";
    throw InvalidInput(
        "query line " + std::to_string(query.line) + " segment range [" +
        std::to_string(left) + ", " + std::to_string(right) +
        ") must satisfy 0 <= left <= right <= " + coordinate_name +
        std::to_string(layout.range_limit));
  }
}

std::string EncodeUtf8Segment(const Query& query,
                              std::size_t range_index,
                              std::span<const std::uint64_t> segment) {
  std::string encoded;
  encoded.reserve(segment.size());
  for (std::size_t position = 0; position < segment.size(); ++position) {
    const std::uint64_t symbol = segment[position];
    if (symbol > 0x10ffffU || (symbol >= 0xd800U && symbol <= 0xdfffU)) {
      throw InvalidInput("query line " + std::to_string(query.line) +
                         " segment range " + std::to_string(range_index) +
                         " symbol " + std::to_string(symbol) +
                         " at result position " + std::to_string(position) +
                         " is not a Unicode scalar value");
    }
    if (symbol <= 0x7fU) {
      encoded.push_back(static_cast<char>(symbol));
    } else if (symbol <= 0x7ffU) {
      encoded.push_back(static_cast<char>(0xc0U | (symbol >> 6U)));
      encoded.push_back(static_cast<char>(0x80U | (symbol & 0x3fU)));
    } else if (symbol <= 0xffffU) {
      encoded.push_back(static_cast<char>(0xe0U | (symbol >> 12U)));
      encoded.push_back(static_cast<char>(0x80U | ((symbol >> 6U) & 0x3fU)));
      encoded.push_back(static_cast<char>(0x80U | (symbol & 0x3fU)));
    } else {
      encoded.push_back(static_cast<char>(0xf0U | (symbol >> 18U)));
      encoded.push_back(static_cast<char>(0x80U | ((symbol >> 12U) & 0x3fU)));
      encoded.push_back(static_cast<char>(0x80U | ((symbol >> 6U) & 0x3fU)));
      encoded.push_back(static_cast<char>(0x80U | (symbol & 0x3fU)));
    }
  }
  return encoded;
}

template <class Index>
JsonValue ExecuteWaveletQuery(
    const Query& query,
    const Index& index,
    WaveletOutputType output_type = WaveletOutputType::kIntegers) {
  if (query.operation == QueryOperation::kRank) {
    return index.rank(query.symbol, query.first);
  }
  if (query.operation == QueryOperation::kSelect) {
    return index.select(query.symbol, query.first);
  }

  const bool all_zeroes =
      index.size() != 0 && index.rank(0, index.size()) == index.size();
  const SegmentLayout layout = GetSegmentLayout(query, index);
  if (output_type == WaveletOutputType::kUtf8) {
    JsonValue::StringArray results;
    results.reserve(query.ranges.size());
    for (std::size_t range_index = 0; range_index < query.ranges.size();
         ++range_index) {
      const auto [range_left, range_right] = query.ranges[range_index];
      const std::size_t left =
          ResolveSegmentBoundary(query, index, layout, range_left);
      const std::size_t right =
          ResolveSegmentBoundary(query, index, layout, range_right);
      std::vector<std::uint64_t> segment;
      // Pixie's rootless one-symbol representation cannot reconstruct ranges.
      if (all_zeroes) {
        segment.assign(right - left, 0);
      } else {
        segment = index.get_segment(left, right);
      }
      results.push_back(EncodeUtf8Segment(query, range_index, segment));
    }
    return results;
  }
  JsonValue::IntegerArrays results;
  results.reserve(query.ranges.size());
  for (const auto& [range_left, range_right] : query.ranges) {
    const std::size_t left =
        ResolveSegmentBoundary(query, index, layout, range_left);
    const std::size_t right =
        ResolveSegmentBoundary(query, index, layout, range_right);
    std::vector<std::uint64_t> segment;
    if (all_zeroes) {
      segment.assign(right - left, 0);
    } else {
      segment = index.get_segment(left, right);
    }
    JsonValue::IntegerArray symbols;
    symbols.reserve(segment.size());
    for (const std::uint64_t symbol : segment) {
      symbols.emplace_back(symbol);
    }
    results.push_back(std::move(symbols));
  }
  return results;
}

JsonValue ExecuteNaiveWaveletQuery(const Query& query,
                                   std::span<const std::uint64_t> symbols) {
  if (query.operation == QueryOperation::kRank) {
    return static_cast<std::size_t>(std::count(
        symbols.begin(), symbols.begin() + query.first, query.symbol));
  }
  if (query.operation == QueryOperation::kSelect) {
    std::size_t remaining = query.first;
    for (std::size_t position = 0; position < symbols.size(); ++position) {
      if (symbols[position] == query.symbol && --remaining == 0) {
        return position;
      }
    }
    throw std::logic_error("validated wavelet select query has no answer");
  }
  std::vector<std::size_t> record_boundaries;
  if (query.separator.has_value()) {
    record_boundaries.push_back(0);
    for (std::size_t position = 0; position < symbols.size(); ++position) {
      if (symbols[position] == *query.separator) {
        record_boundaries.push_back(position + 1);
      }
    }
    if (!symbols.empty() && record_boundaries.back() != symbols.size()) {
      record_boundaries.push_back(symbols.size());
    }
  }
  JsonValue::IntegerArrays results;
  results.reserve(query.ranges.size());
  for (const auto& [range_left, range_right] : query.ranges) {
    const std::size_t left = query.separator.has_value()
                                 ? record_boundaries[range_left]
                                 : range_left;
    const std::size_t right = query.separator.has_value()
                                  ? record_boundaries[range_right]
                                  : range_right;
    JsonValue::IntegerArray result;
    result.reserve(right - left);
    for (std::size_t position = left; position < right; ++position) {
      result.emplace_back(symbols[position]);
    }
    results.push_back(std::move(result));
  }
  return results;
}

class RmqIndex {
 public:
  virtual ~RmqIndex() = default;
  virtual std::size_t size() const = 0;
  virtual std::size_t arg_min(std::size_t left, std::size_t right) const = 0;
  virtual std::int64_t range_min(std::size_t left, std::size_t right) const = 0;
  virtual std::size_t memory_usage_bytes() const = 0;
};

template <class Implementation>
class RmqIndexModel final : public RmqIndex {
 public:
  explicit RmqIndexModel(std::span<const std::int64_t> values)
      : implementation_(values) {}

  explicit RmqIndexModel(Implementation implementation)
      : implementation_(std::move(implementation)) {}

  std::size_t size() const override { return implementation_.size(); }

  std::size_t arg_min(std::size_t left, std::size_t right) const override {
    return implementation_.arg_min(left, right);
  }

  std::int64_t range_min(std::size_t left, std::size_t right) const override {
    return implementation_.range_min(left, right);
  }

  std::size_t memory_usage_bytes() const override {
    return implementation_.memory_usage_bytes();
  }

 private:
  Implementation implementation_;
};

using RmqFactory = std::unique_ptr<RmqIndex> (*)(std::span<const std::int64_t>);

template <class Implementation>
std::unique_ptr<RmqIndex> MakeRmqIndexModel(
    std::span<const std::int64_t> values) {
  return std::make_unique<RmqIndexModel<Implementation>>(values);
}

struct RmqImplementationDescriptor {
  std::string_view name;
  RmqFactory factory;
  bool serializable;
};

constexpr std::array<RmqImplementationDescriptor, 6> kRmqImplementations = {{
    {"sparse-table", MakeRmqIndexModel<pixie::rmq::SparseTable<std::int64_t>>,
     false},
    {"segment-tree", MakeRmqIndexModel<pixie::rmq::SegmentTree<std::int64_t>>,
     false},
    {"hybrid-btree", MakeRmqIndexModel<pixie::rmq::HybridBTree<std::int64_t>>,
     false},
    {"cartesian-rmm", MakeRmqIndexModel<pixie::rmq::CartesianRmM<std::int64_t>>,
     false},
    {"cartesian-hybrid-btree",
     MakeRmqIndexModel<pixie::rmq::CartesianHybridBTree<std::int64_t>>, true},
    {"cartesian-btree",
     MakeRmqIndexModel<pixie::rmq::CartesianBTree<std::int64_t>>, false},
}};

constexpr std::string_view SerializableRmqName() {
  for (const auto& implementation : kRmqImplementations) {
    if (implementation.serializable) {
      return implementation.name;
    }
  }
  return {};
}

constexpr std::string_view kSerializableRmqName = SerializableRmqName();
static_assert(!kSerializableRmqName.empty());

std::vector<std::string> RmqImplementationNames() {
  std::vector<std::string> names;
  names.reserve(kRmqImplementations.size());
  for (const auto& implementation : kRmqImplementations) {
    names.emplace_back(implementation.name);
  }
  return names;
}

std::unique_ptr<RmqIndex> MakeRmqIndex(std::string_view name,
                                       std::span<const std::int64_t> values) {
  const auto implementation = std::find_if(
      kRmqImplementations.begin(), kRmqImplementations.end(),
      [&](const auto& candidate) { return candidate.name == name; });
  if (implementation != kRmqImplementations.end()) {
    return implementation->factory(values);
  }
  throw InvalidInput("unsupported RMQ implementation '" + std::string(name) +
                     "'");
}

using SerializableRmq = pixie::rmq::CartesianHybridBTree<std::int64_t>;
constexpr std::array<std::uint8_t, 8> kSerializableRmqMagic = {
    'P', 'I', 'X', 'I', 'E', 'R', 'M', 'Q'};
constexpr std::uint32_t kSerializableRmqVersion = 4;
constexpr std::size_t kSerializableRmqHeaderBytes = 48;
constexpr std::size_t kSerializableRmqLeafSize = 512;

struct RmqArchiveHeader {
  std::uint32_t format_version = 0;
  std::size_t artifact_bytes = 0;
  std::size_t value_count = 0;
};

RmqArchiveHeader ReadRmqArchiveHeader(std::span<const std::byte> bytes) {
  pixie::BinaryReader reader(bytes);
  uint32_t format_version;
  if (pixie::BinaryReader(bytes).read_u64() ==
      static_cast<uint64_t>(pixie::ArtifactKind::kCartesianRmq)) {
    format_version = pixie::inspect_artifact(reader).version;
    if (format_version != 1) {
      throw std::invalid_argument("unsupported RMQ version");
    }
    reader.skip(16);
  } else {
    for (const std::uint8_t expected : kSerializableRmqMagic) {
      const std::size_t offset = reader.byte_offset();
      if (reader.read_u8() != expected) {
        throw pixie::SerializationError(
            "Serialized artifact has the wrong magic", offset);
      }
    }

    format_version = reader.read_u32();
    if (format_version != kSerializableRmqVersion || reader.read_u8() != 1 ||
        reader.read_u8() != sizeof(std::uint64_t) ||
        reader.read_u8() != sizeof(std::int64_t) ||
        reader.read_u8() != sizeof(std::size_t)) {
      throw std::invalid_argument("Incompatible serialized RMQ artifact");
    }
  }
  const std::uint64_t encoded_artifact_bytes = reader.read_u64();
  if (encoded_artifact_bytes > std::numeric_limits<std::size_t>::max()) {
    throw std::length_error("Serialized artifact size does not fit in size_t");
  }
  const std::size_t artifact_bytes =
      static_cast<std::size_t>(encoded_artifact_bytes);
  if (artifact_bytes < kSerializableRmqHeaderBytes ||
      artifact_bytes > bytes.size()) {
    throw std::invalid_argument("Truncated serialized artifact");
  }
  if (artifact_bytes % sizeof(std::uint64_t) != 0) {
    throw std::invalid_argument("Serialized artifact is not word padded");
  }

  const std::size_t value_count = reader.read_size();
  if (reader.read_size() != kSerializableRmqLeafSize ||
      reader.read_u32() != 1 || reader.read_u32() != 0) {
    throw std::invalid_argument("Incompatible serialized RMQ configuration");
  }
  if (artifact_bytes <= std::numeric_limits<std::size_t>::max() / 4 &&
      value_count > artifact_bytes * 4) {
    throw std::invalid_argument(
        "Serialized RMQ source value count is inconsistent with artifact "
        "size");
  }
  if (value_count >
      std::numeric_limits<std::size_t>::max() / sizeof(std::int64_t)) {
    throw std::length_error("Serialized RMQ source size is too large");
  }
  return {format_version, artifact_bytes, value_count};
}

void ValidateRmqQuery(const Query& query, std::size_t size) {
  for (std::size_t index = 0; index < query.ranges.size(); ++index) {
    const auto [left, right] = query.ranges[index];
    if (left >= right || right > size) {
      throw InvalidInput(
          "query line " + std::to_string(query.line) + " range [" +
          std::to_string(left) + ", " + std::to_string(right) +
          ") must satisfy 0 <= left < right <= " + std::to_string(size));
    }
  }
}

void ExecuteRmqQuery(const Query& query,
                     const RmqIndex& index,
                     JsonValue::IntegerArray& results) {
  results.clear();
  results.reserve(query.ranges.size());
  for (const auto& [left, right] : query.ranges) {
    if (query.operation == QueryOperation::kArgMin) {
      results.emplace_back(
          static_cast<std::uint64_t>(index.arg_min(left, right)));
    } else {
      results.emplace_back(
          static_cast<std::int64_t>(index.range_min(left, right)));
    }
  }
}

void ExecuteNaiveRmqQuery(const Query& query,
                          std::span<const std::int64_t> values,
                          JsonValue::IntegerArray& results) {
  results.clear();
  results.reserve(query.ranges.size());
  for (const auto& [left, right] : query.ranges) {
    std::size_t best = left;
    for (std::size_t position = left + 1; position < right; ++position) {
      if (values[position] < values[best]) {
        best = position;
      }
    }
    if (query.operation == QueryOperation::kArgMin) {
      results.emplace_back(static_cast<std::uint64_t>(best));
    } else {
      results.emplace_back(static_cast<std::int64_t>(values[best]));
    }
  }
}

void ValidateUniqueImplementations(
    const std::vector<std::string>& implementations) {
  std::unordered_set<std::string> seen;
  for (const std::string& implementation : implementations) {
    if (!seen.insert(implementation).second) {
      throw InvalidInput("implementation '" + implementation +
                         "' was specified more than once");
    }
  }
}

void WriteComparisonMismatch(std::ostream& output,
                             OutputFormat format,
                             const Query& query,
                             std::string_view implementation,
                             JsonValue actual,
                             JsonValue expected) {
  JsonObject result{
      {"actual", std::move(actual)},          {"expected", std::move(expected)},
      {"implementation", implementation},     {"line", query.line},
      {"op", OperationName(query.operation)}, {"status", "mismatch"}};
  if (query.id.has_value()) {
    result.Set("id", *query.id);
  }
  WriteObject(output, format, result,
              {"status", "line", "op", "implementation", "expected", "actual"});
}

void WriteComparisonSuccess(std::ostream& output,
                            OutputFormat format,
                            std::size_t query_count,
                            const std::vector<std::string>& implementations) {
  JsonValue::StringArray implementation_values(implementations.begin(),
                                               implementations.end());
  const JsonObject result{{"implementations", std::move(implementation_values)},
                          {"queries", query_count},
                          {"status", "match"}};
  WriteObject(output, format, result, {"status", "queries", "implementations"});
}

void WriteWaveletComparisonMismatch(std::ostream& output,
                                    OutputFormat format,
                                    const Query& query,
                                    std::string_view build_type,
                                    JsonValue actual,
                                    JsonValue expected) {
  JsonObject result{
      {"actual", std::move(actual)},          {"build_type", build_type},
      {"expected", std::move(expected)},      {"line", query.line},
      {"op", OperationName(query.operation)}, {"status", "mismatch"}};
  if (query.id.has_value()) {
    result.Set("id", *query.id);
  }
  WriteObject(output, format, result,
              {"status", "line", "op", "build_type", "expected", "actual"});
}

void WriteWaveletComparisonSuccess(
    std::ostream& output,
    OutputFormat format,
    std::size_t query_count,
    const std::vector<std::string>& build_types) {
  JsonValue::StringArray values(build_types.begin(), build_types.end());
  const JsonObject result{{"build_types", std::move(values)},
                          {"queries", query_count},
                          {"status", "match"}};
  WriteObject(output, format, result, {"status", "queries", "build_types"});
}

void ValidateInputStreams(const std::string& data_path,
                          const std::string& query_path,
                          const std::string& index_path = "") {
  if (data_path == "-" && query_path == "-") {
    throw InvalidInput(
        "--data and --queries cannot both read from standard input");
  }
  if (!index_path.empty() && index_path == "-" && data_path == "-") {
    throw InvalidInput(
        "--data and --index cannot both read from standard input");
  }
  if (!index_path.empty() && index_path == "-" && query_path == "-") {
    throw InvalidInput(
        "--queries and --index cannot both read from standard input");
  }
}

void ValidateArtifactOutput(const std::string& data_path,
                            const std::string& output_path) {
  if (output_path == "-") {
    throw InvalidInput(
        "--output requires a named seekable file; stdout is unsupported");
  }
  if (data_path != "-" && data_path == output_path) {
    throw InvalidInput("--output must not overwrite --data");
  }
}

template <class MetadataStorage>
int QueryRankIndex(const std::string& query_path,
                   const std::string& format_name,
                   const pixie::RankSelectSupport<MetadataStorage>& support,
                   std::istream& standard_input,
                   std::ostream& output) {
  InputSource query_source(query_path, standard_input);
  const OutputFormat format = ParseOutputFormat(format_name);
  ForEachQuery(query_source.stream(), QueryFamily::kRankSelect,
               [&](const Query& query) {
                 ValidateRankQuery(query, support);
                 WriteQueryResult(output, format, query,
                                  ExecuteRankQuery(query, support));
                 return true;
               });
  return kSuccess;
}

template <class MetadataStorage>
void RequireRankSourceSize(
    const PackedBits& bits,
    const pixie::RankSelectSupport<MetadataStorage>& support) {
  if (support.size() != bits.bit_count) {
    throw InvalidInput(
        "index artifact bit count does not match the supplied --data");
  }
}

int HandleRankBuild(const std::string& data_path,
                    const std::string& output_path,
                    const std::string& select_support_name,
                    std::istream& standard_input) {
  ValidateArtifactOutput(data_path, output_path);
  InputSource data_source(data_path, standard_input);
  PackedBits bits = ReadPackedBits(data_source.stream());
  const pixie::RankSelectSupport<> support =
      BuildRankSupport(bits, select_support_name);
  WriteArtifact(output_path, support);
  return kSuccess;
}

int HandleRankQuery(const std::string& data_path,
                    const std::string& query_path,
                    const std::string& index_path,
                    const std::string& load_mode_name,
                    const std::string& validation_mode_name,
                    const std::string& select_support_name,
                    const std::string& format_name,
                    std::istream& standard_input,
                    std::ostream& output) {
  ValidateInputStreams(data_path, query_path, index_path);
  InputSource data_source(data_path, standard_input);
  PackedBits bits = ReadPackedBits(data_source.stream());

  if (index_path.empty()) {
    const pixie::RankSelectSupport<> support =
        BuildRankSupport(bits, select_support_name);
    return QueryRankIndex(query_path, format_name, support, standard_input,
                          output);
  }

  const ArtifactLoadMode load_mode = ParseArtifactLoadMode(load_mode_name);
  const pixie::DeserializationValidation validation =
      ParseValidationMode(validation_mode_name);
  return WithArtifactBytes(
      index_path, load_mode, standard_input,
      [&](std::span<const std::byte> bytes) {
        pixie::BinaryReader reader(bytes);
        if (load_mode == ArtifactLoadMode::kRam) {
          const auto support = pixie::RankSelectSupport<>::deserialize(
              reader, bits.words, validation);
          RequireCompleteArtifact(reader);
          RequireRankSourceSize(bits, support);
          return QueryRankIndex(query_path, format_name, support,
                                standard_input, output);
        }
        const auto support =
            pixie::RankSelectSupport<pixie::ReadOnlyStorageView>::deserialize(
                reader, bits.words, validation);
        RequireCompleteArtifact(reader);
        RequireRankSourceSize(bits, support);
        return QueryRankIndex(query_path, format_name, support, standard_input,
                              output);
      });
}

int HandleRankInspect(const std::string& data_path,
                      const std::string& select_support_name,
                      const std::string& format_name,
                      std::istream& standard_input,
                      std::ostream& output) {
  InputSource data_source(data_path, standard_input);
  PackedBits bits = ReadPackedBits(data_source.stream());
  const pixie::RankSelectSupport<> support =
      BuildRankSupport(bits, select_support_name);
  const JsonObject inspection{{"auxiliary_bytes", support.memory_usage_bytes()},
                              {"family", "rank-select"},
                              {"implementation", kRankImplementationName},
                              {"ones", bits.one_count},
                              {"select_support", select_support_name},
                              {"size", bits.bit_count},
                              {"source_bytes", (bits.bit_count + 7U) / 8U},
                              {"zeros", bits.bit_count - bits.one_count}};
  WriteObject(output, ParseOutputFormat(format_name), inspection,
              {"family", "implementation", "size", "source_bytes",
               "auxiliary_bytes", "ones", "zeros", "select_support"});
  return kSuccess;
}

int HandleRankCompare(const std::string& data_path,
                      const std::string& query_path,
                      const std::string& select_support_name,
                      const std::string& format_name,
                      const std::vector<std::string>& implementations,
                      std::istream& standard_input,
                      std::ostream& output,
                      std::ostream& error) {
  ValidateInputStreams(data_path, query_path);
  ValidateUniqueImplementations(implementations);
  for (const std::string& implementation : implementations) {
    if (implementation != kRankImplementationName) {
      throw InvalidInput("unsupported rank-select implementation '" +
                         implementation + "'");
    }
  }

  InputSource data_source(data_path, standard_input);
  PackedBits bits = ReadPackedBits(data_source.stream());
  const pixie::RankSelectSupport<> support =
      BuildRankSupport(bits, select_support_name);

  InputSource query_source(query_path, standard_input);
  const OutputFormat format = ParseOutputFormat(format_name);
  bool mismatch = false;
  std::size_t query_count = 0;
  ForEachQuery(
      query_source.stream(), QueryFamily::kRankSelect, [&](const Query& query) {
        ValidateRankQuery(query, support);
        const JsonValue expected = ExecuteNaiveRankQuery(query, bits);
        const JsonValue actual = ExecuteRankQuery(query, support);
        ++query_count;
        if (actual != expected) {
          WriteComparisonMismatch(output, format, query,
                                  kRankImplementationName, actual, expected);
          error << "comparison mismatch at query line " << query.line << '\n';
          mismatch = true;
        }
        return !mismatch;
      });
  if (mismatch) {
    return kComparisonMismatch;
  }
  WriteComparisonSuccess(output, format, query_count, implementations);
  return kSuccess;
}

int QueryRmqIndex(const std::string& query_path,
                  const std::string& format_name,
                  std::span<const std::int64_t> values,
                  const RmqIndex& index,
                  std::istream& standard_input,
                  std::ostream& output) {
  InputSource query_source(query_path, standard_input);
  const OutputFormat format = ParseOutputFormat(format_name);
  JsonValue::IntegerArray results;
  ForEachQuery(query_source.stream(), QueryFamily::kRmq,
               [&](const Query& query) {
                 ValidateRmqQuery(query, values.size());
                 ExecuteRmqQuery(query, index, results);
                 WriteQueryResult(output, format, query, results);
                 return true;
               });
  return kSuccess;
}

int HandleRmqBuild(const std::string& data_path,
                   const std::string& output_path,
                   const std::string& implementation_name,
                   std::istream& standard_input) {
  ValidateArtifactOutput(data_path, output_path);
  if (implementation_name != kSerializableRmqName) {
    throw InvalidInput("RMQ artifacts support only implementation '" +
                       std::string(kSerializableRmqName) + "'");
  }
  InputSource data_source(data_path, standard_input);
  std::vector<std::int64_t> values = ReadInt64Values(data_source.stream());
  const SerializableRmq index(values);
  WriteArtifact(output_path, index);
  return kSuccess;
}

int HandleRmqQuery(const std::string& data_path,
                   const std::string& query_path,
                   const std::string& index_path,
                   const std::string& load_mode_name,
                   const std::string& validation_mode_name,
                   const std::string& implementation_name,
                   bool implementation_explicit,
                   const std::string& format_name,
                   std::istream& standard_input,
                   std::ostream& output) {
  ValidateInputStreams(data_path, query_path, index_path);
  InputSource data_source(data_path, standard_input);
  std::vector<std::int64_t> values = ReadInt64Values(data_source.stream());

  if (index_path.empty()) {
    const std::unique_ptr<RmqIndex> index =
        MakeRmqIndex(implementation_name, values);
    return QueryRmqIndex(query_path, format_name, values, *index,
                         standard_input, output);
  }

  const std::string loaded_implementation =
      implementation_explicit ? implementation_name
                              : std::string(kSerializableRmqName);
  if (loaded_implementation != kSerializableRmqName) {
    throw InvalidInput("RMQ artifacts support only implementation '" +
                       std::string(kSerializableRmqName) + "'");
  }
  const ArtifactLoadMode load_mode = ParseArtifactLoadMode(load_mode_name);
  const pixie::DeserializationValidation validation =
      ParseValidationMode(validation_mode_name);
  return WithArtifactBytes(
      index_path, load_mode, standard_input,
      [&](std::span<const std::byte> bytes) {
        pixie::BinaryReader reader(bytes);
        SerializableRmq implementation =
            SerializableRmq::deserialize(reader, values, validation);
        RequireCompleteArtifact(reader);
        const RmqIndexModel<SerializableRmq> index(std::move(implementation));
        return QueryRmqIndex(query_path, format_name, values, index,
                             standard_input, output);
      });
}

int HandleRmqInspect(const std::string& archive_path,
                     const std::string& format_name,
                     const std::string& load_mode,
                     std::istream& standard_input,
                     std::ostream& output) {
  if (archive_path == "-") {
    throw InvalidInput("RMQ inspection requires a named archive file");
  }
  return WithArtifactBytes(
      archive_path, ParseArtifactLoadMode(load_mode), standard_input,
      [&](std::span<const std::byte> bytes) {
        const RmqArchiveHeader header = ReadRmqArchiveHeader(bytes);
        std::unique_ptr<std::int64_t[]> placeholder_values =
            std::make_unique_for_overwrite<std::int64_t[]>(header.value_count);
        const std::span<const std::int64_t> values(placeholder_values.get(),
                                                   header.value_count);
        pixie::BinaryReader reader(bytes);
        const SerializableRmq index = SerializableRmq::deserialize(
            reader, values, pixie::DeserializationValidation::kQuick);
        RequireCompleteArtifact(reader);

        const JsonObject inspection{
            {"archive_bytes", header.artifact_bytes},
            {"auxiliary_bytes", index.memory_usage_bytes()},
            {"family", "rmq"},
            {"format_version", header.format_version},
            {"implementation", kSerializableRmqName},
            {"size", index.size()},
            {"source_bytes", header.value_count * sizeof(std::int64_t)},
            {"source_validated", false},
            {"structurally_valid", true},
            {"value_type", "int64"}};
        WriteObject(output, ParseOutputFormat(format_name), inspection,
                    {"family", "implementation", "format_version", "value_type",
                     "size", "source_bytes", "archive_bytes", "auxiliary_bytes",
                     "structurally_valid", "source_validated"});
        return kSuccess;
      });
}

int HandleRmqCompare(const std::string& data_path,
                     const std::string& query_path,
                     const std::string& format_name,
                     const std::vector<std::string>& implementation_names,
                     std::istream& standard_input,
                     std::ostream& output,
                     std::ostream& error) {
  ValidateInputStreams(data_path, query_path);
  ValidateUniqueImplementations(implementation_names);
  InputSource data_source(data_path, standard_input);
  std::vector<std::int64_t> values = ReadInt64Values(data_source.stream());

  std::vector<std::pair<std::string, std::unique_ptr<RmqIndex>>> indexes;
  indexes.reserve(implementation_names.size());
  for (const std::string& name : implementation_names) {
    indexes.emplace_back(name, MakeRmqIndex(name, values));
  }

  InputSource query_source(query_path, standard_input);
  const OutputFormat format = ParseOutputFormat(format_name);
  bool mismatch = false;
  std::size_t query_count = 0;
  JsonValue::IntegerArray expected;
  JsonValue::IntegerArray actual;
  ForEachQuery(query_source.stream(), QueryFamily::kRmq,
               [&](const Query& query) {
                 ValidateRmqQuery(query, values.size());
                 ExecuteNaiveRmqQuery(query, values, expected);
                 query_count += query.ranges.size();
                 for (const auto& [name, index] : indexes) {
                   ExecuteRmqQuery(query, *index, actual);
                   if (actual == expected) {
                     continue;
                   }
                   WriteComparisonMismatch(output, format, query, name, actual,
                                           expected);
                   error << "comparison mismatch at query line " << query.line
                         << " for " << name << '\n';
                   mismatch = true;
                   break;
                 }
                 return !mismatch;
               });
  if (mismatch) {
    return kComparisonMismatch;
  }
  WriteComparisonSuccess(output, format, query_count, implementation_names);
  return kSuccess;
}

template <class Index>
int QueryWaveletIndex(const std::string& query_path,
                      const std::string& format_name,
                      WaveletOutputType output_type,
                      const Index& index,
                      std::istream& standard_input,
                      std::ostream& output) {
  InputSource query_source(query_path, standard_input);
  const OutputFormat format = ParseOutputFormat(format_name);
  ForEachQuery(query_source.stream(), QueryFamily::kWaveletTree,
               [&](const Query& query) {
                 ValidateWaveletQuery(query, index);
                 WriteQueryResult(
                     output, format, query,
                     ExecuteWaveletQuery(query, index, output_type));
                 return true;
               });
  return kSuccess;
}

int HandleWaveletBuild(const std::string& data_path,
                       const std::string& output_path,
                       const std::string& input_type_name,
                       std::uint64_t requested_alphabet_size,
                       const std::string& build_type_name,
                       std::istream& standard_input) {
  ValidateArtifactOutput(data_path, output_path);
  const WaveletInputType input_type = ParseWaveletInputType(input_type_name);
  std::unique_ptr<TemporaryWaveletInput> temporary_input;
  std::string replayable_path = data_path;
  if (data_path == "-") {
    temporary_input = std::make_unique<TemporaryWaveletInput>(standard_input);
    replayable_path = temporary_input->path();
  }

  InputSource histogram_source(replayable_path, standard_input);
  const WaveletHistogram histogram = CountWaveletSymbols(
      histogram_source.stream(), input_type, requested_alphabet_size);
  const pixie::WaveletTree<std::uint64_t> index(
      histogram.alphabet_size, histogram.symbol_counts,
      [&](auto emit_symbol) {
        InputSource symbol_source(replayable_path, standard_input);
        ForEachWaveletSymbol(symbol_source.stream(), input_type,
                             histogram.alphabet_size, emit_symbol);
      },
      ParseWaveletBuildType(build_type_name));
  WriteArtifact(output_path, index);
  return kSuccess;
}

int HandleWaveletQuery(const std::string& data_path,
                       const std::string& query_path,
                       const std::string& index_path,
                       const std::string& input_type_name,
                       std::uint64_t requested_alphabet_size,
                       const std::string& build_type_name,
                       const std::string& load_mode_name,
                       const std::string& validation_mode_name,
                       const std::string& output_type_name,
                       const std::string& format_name,
                       std::istream& standard_input,
                       std::ostream& output) {
  if (data_path.empty() == index_path.empty()) {
    throw InvalidInput(
        "wavelet-tree query requires exactly one of --data or "
        "--index");
  }
  ValidateInputStreams(data_path, query_path, index_path);
  const WaveletOutputType output_type =
      ParseWaveletOutputType(output_type_name);
  if (!data_path.empty()) {
    InputSource data_source(data_path, standard_input);
    WaveletData data = ReadWaveletData(data_source.stream(),
                                       ParseWaveletInputType(input_type_name),
                                       requested_alphabet_size);
    const pixie::WaveletTree<std::uint64_t> index(
        data.alphabet_size, data.symbols,
        ParseWaveletBuildType(build_type_name));
    return QueryWaveletIndex(query_path, format_name, output_type, index,
                             standard_input, output);
  }

  const ArtifactLoadMode load_mode = ParseArtifactLoadMode(load_mode_name);
  const pixie::DeserializationValidation validation =
      ParseValidationMode(validation_mode_name);
  return WithArtifactBytes(
      index_path, load_mode, standard_input,
      [&](std::span<const std::byte> bytes) {
        pixie::BinaryReader reader(bytes);
        const pixie::WaveletTreeView<std::uint64_t> index =
            pixie::WaveletTreeView<std::uint64_t>::deserialize(reader,
                                                               validation);
        RequireCompleteArtifact(reader);
        return QueryWaveletIndex(query_path, format_name, output_type, index,
                                 standard_input, output);
      });
}

int HandleWaveletInspect(const std::string& archive_path,
                         const std::string& format_name,
                         const std::string& load_mode,
                         std::istream& standard_input,
                         std::ostream& output) {
  if (archive_path == "-") {
    throw InvalidInput("wavelet-tree inspection requires a named archive file");
  }
  return WithArtifactBytes(
      archive_path, ParseArtifactLoadMode(load_mode), standard_input,
      [&](std::span<const std::byte> bytes) {
        pixie::BinaryReader reader(bytes);
        const pixie::WaveletTreeView<std::uint64_t> index =
            pixie::WaveletTreeView<std::uint64_t>::deserialize(
                reader, pixie::DeserializationValidation::kFull);
        RequireCompleteArtifact(reader);
        const JsonObject inspection{
            {"archive_bytes", bytes.size()},
            {"family", "wavelet-tree"},
            {"implementation", kWaveletImplementationName},
            {"size", index.size()},
            {"structurally_valid", true}};
        WriteObject(output, ParseOutputFormat(format_name), inspection,
                    {"family", "implementation", "size", "archive_bytes",
                     "structurally_valid"});
        return kSuccess;
      });
}

int HandleWaveletCompare(const std::string& data_path,
                         const std::string& query_path,
                         const std::string& input_type_name,
                         std::uint64_t requested_alphabet_size,
                         const std::string& format_name,
                         const std::vector<std::string>& build_types,
                         std::istream& standard_input,
                         std::ostream& output,
                         std::ostream& error) {
  ValidateInputStreams(data_path, query_path);
  std::unordered_set<std::string> seen;
  for (const std::string& build_type : build_types) {
    if (!seen.insert(build_type).second) {
      throw InvalidInput("build type '" + build_type +
                         "' was specified more than once");
    }
  }

  InputSource data_source(data_path, standard_input);
  WaveletData data = ReadWaveletData(data_source.stream(),
                                     ParseWaveletInputType(input_type_name),
                                     requested_alphabet_size);
  std::vector<std::pair<std::string, pixie::WaveletTree<std::uint64_t>>>
      indexes;
  indexes.reserve(build_types.size());
  for (const std::string& build_type : build_types) {
    indexes.emplace_back(build_type, pixie::WaveletTree<std::uint64_t>(
                                         data.alphabet_size, data.symbols,
                                         ParseWaveletBuildType(build_type)));
  }

  InputSource query_source(query_path, standard_input);
  const OutputFormat format = ParseOutputFormat(format_name);
  bool mismatch = false;
  std::size_t query_count = 0;
  ForEachQuery(query_source.stream(), QueryFamily::kWaveletTree,
               [&](const Query& query) {
                 ValidateWaveletQuery(query, indexes.front().second);
                 const JsonValue expected =
                     ExecuteNaiveWaveletQuery(query, data.symbols);
                 query_count += query.operation == QueryOperation::kSegment
                                    ? query.ranges.size()
                                    : 1;
                 for (const auto& [build_type, index] : indexes) {
                   const JsonValue actual = ExecuteWaveletQuery(query, index);
                   if (actual == expected) {
                     continue;
                   }
                   WriteWaveletComparisonMismatch(output, format, query,
                                                  build_type, actual, expected);
                   error << "comparison mismatch at query line " << query.line
                         << " for build type " << build_type << '\n';
                   mismatch = true;
                   break;
                 }
                 return !mismatch;
               });
  if (mismatch) {
    return kComparisonMismatch;
  }
  WriteWaveletComparisonSuccess(output, format, query_count, build_types);
  return kSuccess;
}

std::string EncodeBase64(std::span<const std::byte> bytes) {
  constexpr std::string_view alphabet =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string encoded;
  encoded.reserve((bytes.size() + 2) / 3 * 4);
  for (std::size_t offset = 0; offset < bytes.size(); offset += 3) {
    const std::uint32_t first = std::to_integer<std::uint8_t>(bytes[offset]);
    const std::uint32_t second =
        offset + 1 < bytes.size()
            ? std::to_integer<std::uint8_t>(bytes[offset + 1])
            : 0;
    const std::uint32_t third =
        offset + 2 < bytes.size()
            ? std::to_integer<std::uint8_t>(bytes[offset + 2])
            : 0;
    const std::uint32_t value = (first << 16U) | (second << 8U) | third;
    encoded.push_back(alphabet[(value >> 18U) & 0x3fU]);
    encoded.push_back(alphabet[(value >> 12U) & 0x3fU]);
    encoded.push_back(
        offset + 1 < bytes.size() ? alphabet[(value >> 6U) & 0x3fU] : '=');
    encoded.push_back(offset + 2 < bytes.size() ? alphabet[value & 0x3fU]
                                                : '=');
  }
  return encoded;
}

std::string BytesToString(std::span<const std::byte> bytes) {
  return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

constexpr std::string_view ArchiveEntryTypeName(
    pixie::FileArchiveEntryType type) {
  return type == pixie::FileArchiveEntryType::kRegular ? "regular" : "symlink";
}

template <class Archive>
int QueryFileArchive(const std::string& query_path,
                     const Archive& archive,
                     std::istream& standard_input,
                     std::ostream& output) {
  InputSource query_source(query_path, standard_input);
  ForEachQuery(
      query_source.stream(), QueryFamily::kFileArchive,
      [&](const Query& query) {
        const std::optional<std::size_t> index = archive.find(query.path);
        if (!index.has_value()) {
          throw InvalidInput("query line " + std::to_string(query.line) +
                             " archive path '" + query.path +
                             "' was not found");
        }
        const pixie::FileArchiveEntry metadata = archive.entry(*index);
        JsonValue::StringArray results;
        std::string encoding;
        if (!query.ranges_specified) {
          const std::vector<std::byte> bytes = archive.extract(*index);
          if (metadata.is_text) {
            encoding = "utf8";
            results.push_back(BytesToString(bytes));
          } else {
            encoding = "base64";
            results.push_back(EncodeBase64(bytes));
          }
        } else {
          if (metadata.type != pixie::FileArchiveEntryType::kRegular) {
            throw InvalidInput("query line " + std::to_string(query.line) +
                               " line ranges require a regular file, but '" +
                               query.path + "' is a symlink");
          }
          if (!metadata.is_text) {
            throw InvalidInput("query line " + std::to_string(query.line) +
                               " line ranges require UTF-8 text, but '" +
                               query.path + "' is binary");
          }
          encoding = "utf8";
          results.reserve(query.ranges.size());
          for (const auto& [left, right] : query.ranges) {
            if (left > right || right > metadata.line_count) {
              throw InvalidInput(
                  "query line " + std::to_string(query.line) + " range [" +
                  std::to_string(left) + ", " + std::to_string(right) +
                  ") must satisfy 0 <= left <= right <= line count " +
                  std::to_string(metadata.line_count) + " for '" + query.path +
                  "'");
            }
            results.push_back(
                BytesToString(archive.extract_lines(*index, left, right)));
          }
        }

        JsonObject result{{"encoding", encoding},
                          {"line", query.line},
                          {"op", "extract"},
                          {"path", query.path},
                          {"result", std::move(results)},
                          {"type", ArchiveEntryTypeName(metadata.type)}};
        if (query.id.has_value()) {
          result.Set("id", *query.id);
        }
        WriteObject(output, OutputFormat::kJsonLines, result, {});
        return true;
      });
  return kSuccess;
}

std::vector<std::string> ReadArchiveManifest(std::istream& input,
                                             std::string_view format) {
  std::string contents;
  ForEachInputChunk(input, "failed while reading archive path manifest",
                    [&](std::span<const char> chunk) {
                      contents.append(chunk.data(), chunk.size());
                    });
  std::vector<std::string> paths;
  if (format == "lines") {
    std::size_t begin = 0;
    while (begin < contents.size()) {
      const std::size_t end = contents.find('\n', begin);
      const std::size_t length =
          end == std::string::npos ? contents.size() - begin : end - begin;
      if (length == 0) {
        throw InvalidInput("archive path manifest contains an empty path");
      }
      paths.emplace_back(contents.substr(begin, length));
      if (end == std::string::npos) {
        break;
      }
      begin = end + 1;
    }
    return paths;
  }
  if (format != "nul") {
    throw InvalidInput("unsupported archive path-list format '" +
                       std::string(format) + "'");
  }
  if (!contents.empty() && contents.back() != '\0') {
    throw InvalidInput("NUL archive path manifest must end with NUL");
  }
  std::size_t begin = 0;
  while (begin < contents.size()) {
    const std::size_t end = contents.find('\0', begin);
    if (end == begin) {
      throw InvalidInput("archive path manifest contains an empty path");
    }
    paths.emplace_back(contents.substr(begin, end - begin));
    begin = end + 1;
  }
  return paths;
}

std::string NormalizeArchivePath(const std::string& raw) {
  if (raw.find('\0') != std::string::npos) {
    throw InvalidInput("archive paths must not contain NUL bytes");
  }
  Utf8Decoder decoder;
  for (std::size_t offset = 0; offset < raw.size(); ++offset) {
    decoder.Consume(static_cast<std::uint8_t>(raw[offset]), offset,
                    [](std::uint32_t) {});
  }
  decoder.Finish();

  const std::filesystem::path path(raw);
  if (path.empty() || path.is_absolute() || path.has_root_path()) {
    throw InvalidInput("archive path '" + raw + "' must be relative to --root");
  }
  const std::filesystem::path normalized = path.lexically_normal();
  if (normalized.empty() || normalized == ".") {
    throw InvalidInput("archive path '" + raw +
                       "' is empty after normalization");
  }
  for (const auto& component : normalized) {
    if (component == "..") {
      throw InvalidInput("archive path '" + raw + "' must not contain '..'");
    }
  }
  return normalized.generic_string();
}

template <class Consume>
void ForEachArchiveFileChunk(const std::filesystem::path& path,
                             Consume&& consume) {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    throw InvalidInput("cannot open archive input file '" + path.string() +
                       "'");
  }
  ForEachInputChunk(
      input, "failed while reading archive input file '" + path.string() + "'",
      [&](std::span<const char> chunk) { consume(std::as_bytes(chunk)); });
}

std::filesystem::path ResolveArchiveSourcePath(
    const std::filesystem::path& root,
    std::string_view normalized) {
  std::filesystem::path source_path = root;
  const std::filesystem::path relative_path(normalized);
  for (auto component = relative_path.begin(); component != relative_path.end();
       ++component) {
    source_path /= *component;
    if (std::next(component) != relative_path.end() &&
        std::filesystem::is_symlink(
            std::filesystem::symlink_status(source_path))) {
      throw InvalidInput("archive path '" + std::string(normalized) +
                         "' has a symlinked parent component");
    }
  }
  return source_path;
}

int HandleArchiveBuild(const std::string& root_name,
                       const std::string& manifest_path,
                       const std::string& manifest_format,
                       const std::string& output_path,
                       const std::string& build_type_name,
                       std::istream& standard_input) {
  if (output_path == "-") {
    throw InvalidInput(
        "--output requires a named seekable file; stdout is unsupported");
  }
  InputSource manifest_source(manifest_path, standard_input);
  std::vector<std::string> paths =
      ReadArchiveManifest(manifest_source.stream(), manifest_format);
  const std::filesystem::path root(root_name);
  std::error_code error;
  if (!std::filesystem::is_directory(root, error) || error) {
    throw InvalidInput("archive root '" + root_name +
                       "' is not a readable directory");
  }

  std::unordered_set<std::string> seen;
  std::vector<pixie::FileArchiveSourceMetadata> sources;
  sources.reserve(paths.size());
  try {
    for (const std::string& raw : paths) {
      const std::string normalized = NormalizeArchivePath(raw);
      if (!seen.insert(normalized).second) {
        throw InvalidInput("archive path '" + normalized +
                           "' was specified more than once");
      }
      const std::filesystem::path source_path =
          ResolveArchiveSourcePath(root, normalized);
      const std::filesystem::file_status status =
          std::filesystem::symlink_status(source_path);
      pixie::FileArchiveSourceMetadata source;
      source.path = normalized;
      source.mode = static_cast<std::uint32_t>(status.permissions() &
                                               std::filesystem::perms::mask);
      if (std::filesystem::is_regular_file(status)) {
        source.type = pixie::FileArchiveEntryType::kRegular;
      } else if (std::filesystem::is_symlink(status)) {
        source.type = pixie::FileArchiveEntryType::kSymlink;
      } else {
        throw InvalidInput("archive path '" + normalized +
                           "' is not a regular file or symlink");
      }
      sources.push_back(std::move(source));
    }
  } catch (const std::filesystem::filesystem_error& exception) {
    throw InvalidInput("cannot read archive input: " +
                       std::string(exception.what()));
  }

  const auto read_source = [&](const pixie::FileArchiveSourceMetadata& source,
                               auto&& consume) {
    try {
      const std::filesystem::path source_path =
          ResolveArchiveSourcePath(root, source.path);
      const std::filesystem::file_status status =
          std::filesystem::symlink_status(source_path);
      if (source.type == pixie::FileArchiveEntryType::kRegular &&
          std::filesystem::is_regular_file(status)) {
        ForEachArchiveFileChunk(source_path, consume);
        return;
      }
      if (source.type == pixie::FileArchiveEntryType::kSymlink &&
          std::filesystem::is_symlink(status)) {
        const std::string target =
            std::filesystem::read_symlink(source_path).native();
        consume(std::as_bytes(std::span(target.data(), target.size())));
        return;
      }
      throw InvalidInput("archive path '" + source.path +
                         "' changed type during construction");
    } catch (const std::filesystem::filesystem_error& exception) {
      throw InvalidInput("cannot read archive input: " +
                         std::string(exception.what()));
    }
  };
  const pixie::FileArchive archive(std::move(sources), read_source,
                                   ParseWaveletBuildType(build_type_name));
  WriteArtifact(output_path, archive);
  return kSuccess;
}

int HandleArchiveQuery(const std::string& index_path,
                       const std::string& query_path,
                       const std::string& load_mode_name,
                       const std::string& validation_mode_name,
                       std::istream& standard_input,
                       std::ostream& output) {
  ValidateInputStreams(index_path, query_path);
  return WithArtifactBytes(
      index_path, ParseArtifactLoadMode(load_mode_name), standard_input,
      [&](std::span<const std::byte> bytes) {
        pixie::BinaryReader reader(bytes);
        const pixie::FileArchiveView archive =
            pixie::FileArchiveView::deserialize(
                reader, ParseValidationMode(validation_mode_name));
        RequireCompleteArtifact(reader);
        return QueryFileArchive(query_path, archive, standard_input, output);
      });
}

int HandleArchiveInspect(const std::string& archive_path,
                         const std::string& format_name,
                         const std::string& load_mode,
                         std::istream& standard_input,
                         std::ostream& output) {
  if (archive_path == "-") {
    throw InvalidInput("archive inspection requires a named archive file");
  }
  return WithArtifactBytes(
      archive_path, ParseArtifactLoadMode(load_mode), standard_input,
      [&](std::span<const std::byte> bytes) {
        pixie::BinaryReader reader(bytes);
        const pixie::FileArchiveView archive =
            pixie::FileArchiveView::deserialize(
                reader, pixie::DeserializationValidation::kFull);
        RequireCompleteArtifact(reader);
        std::size_t regular = 0;
        std::size_t symlinks = 0;
        std::size_t text = 0;
        for (std::size_t index = 0; index < archive.size(); ++index) {
          const pixie::FileArchiveEntry entry = archive.entry(index);
          regular += entry.type == pixie::FileArchiveEntryType::kRegular;
          symlinks += entry.type == pixie::FileArchiveEntryType::kSymlink;
          text += entry.type == pixie::FileArchiveEntryType::kRegular &&
                  entry.is_text;
        }
        const std::size_t metadata_bytes = archive.metadata_bytes();
        const JsonObject inspection{
            {"archive_bytes", bytes.size()},
            {"binary_files", regular - text},
            {"build_type",
             archive.build_type() == pixie::WaveletTreeBuildType::Huffman
                 ? "huffman"
                 : "standard"},
            {"family", "archive"},
            {"file_table_bytes", archive.file_table_bytes()},
            {"files", archive.size()},
            {"format_version",
             pixie::BinaryReader(bytes.subspan(8)).read_u32()},
            {"logical_bytes", archive.logical_size_bytes()},
            {"metadata_bytes", metadata_bytes},
            {"path_bytes", archive.path_storage_bytes()},
            {"regular_files", regular},
            {"structurally_valid", true},
            {"symlinks", symlinks},
            {"text_files", text},
            {"wavelet_tree_bytes", bytes.size() - metadata_bytes}};
        WriteObject(
            output, ParseOutputFormat(format_name), inspection,
            {"family", "format_version", "build_type", "files", "regular_files",
             "text_files", "binary_files", "symlinks", "logical_bytes",
             "archive_bytes", "metadata_bytes", "file_table_bytes",
             "path_bytes", "wavelet_tree_bytes", "structurally_valid"});
        return kSuccess;
      });
}

struct CommandOptions {
  std::string data_path;
  std::string root_path = ".";
  std::string files_path = "-";
  std::string files_format = "lines";
  std::string index_path;
  std::string output_path;
  std::string query_path = "-";
  std::string format = "jsonl";
  std::string load_mode = "mmap";
  std::string select_support = "both";
  std::string validation_mode = "quick";
  std::string implementation = "hybrid-btree";
  std::string input_type = "utf8";
  std::string output_type = "integers";
  std::string build_type = "standard";
  std::uint64_t alphabet_size = 0;
  std::vector<std::string> implementations;
  std::vector<std::string> build_types;
};

void AddDataOption(CLI::App& command, std::string& path) {
  command.add_option("--data", path, "Input data path, or - for stdin")
      ->required();
}

void AddQueryOptions(CLI::App& command,
                     std::string& path,
                     std::string& format) {
  command.add_option("--queries", path, "JSONL query path, or - for stdin")
      ->capture_default_str();
  command.add_option("--format", format, "Output format")
      ->check(CLI::IsMember({"jsonl", "text"}))
      ->capture_default_str();
}

void AddInspectionFormatOption(CLI::App& command, std::string& format) {
  format = "json";
  command.add_option("--format", format, "Output format")
      ->check(CLI::IsMember({"json", "text"}))
      ->capture_default_str();
}

CLI::Option* AddArtifactLoadOptions(CLI::App& command,
                                    std::string& index_path,
                                    std::string& load_mode,
                                    std::string& validation_mode) {
  CLI::Option* const index = command.add_option(
      "--index", index_path, "Serialized index path, or - for buffered stdin");
  command.add_option("--load-mode", load_mode, "Index loading: ram or mmap")
      ->check(CLI::IsMember({"ram", "mmap"}))
      ->needs(index)
      ->capture_default_str();
  command
      .add_option("--validation-mode", validation_mode,
                  "Deserialization validation: quick or full")
      ->check(CLI::IsMember({"quick", "full"}))
      ->needs(index)
      ->capture_default_str();
  return index;
}

void AddOutputOption(CLI::App& command, std::string& path) {
  command
      .add_option("--output", path,
                  "Serialized index output path (named seekable file)")
      ->required();
}

CLI::Option* AddSelectSupportOption(CLI::App& command, std::string& value) {
  return command
      .add_option("--select-support", value,
                  "Select metadata for newly constructed indexes")
      ->check(CLI::IsMember({"none", "select1", "select0", "both"}))
      ->capture_default_str();
}

}  // namespace

int Run(int argc,
        char** argv,
        std::istream& standard_input,
        std::ostream& standard_output,
        std::ostream& standard_error) {
  CLI::App app{"Build, query, inspect, and compare Pixie's succinct indexes",
               "pixie"};
  const bool color = &standard_output == &std::cout &&
                     UseTerminalColor(STDOUT_FILENO, environ);
  if (color) {
    app.formatter(std::make_shared<TerminalHelpFormatter>());
  }
  app.set_version_flag("--version", VersionString());
  app.require_subcommand(1);

  TreeCommands trees(app);
#ifdef PIXIE_CLI_FOREST
  ForestCommands forests(app);
#endif
  CommandOptions rank_build_options;
  CommandOptions rank_query_options;
  CommandOptions rank_inspect_options;
  CommandOptions rank_compare_options;
  CommandOptions rmq_build_options;
  CommandOptions rmq_query_options;
  CommandOptions rmq_inspect_options;
  CommandOptions rmq_compare_options;
  CommandOptions wavelet_build_options;
  CommandOptions wavelet_query_options;
  CommandOptions wavelet_inspect_options;
  CommandOptions wavelet_compare_options;
  CommandOptions archive_build_options;
  CommandOptions archive_query_options;
  CommandOptions archive_inspect_options;

  CLI::App* const rank =
      app.add_subcommand("rank-select", "Packed bit-vector rank/select");
  rank->require_subcommand(1);
  CLI::App* const rank_build =
      rank->add_subcommand("build", "Build a serialized rank/select index");
  AddDataOption(*rank_build, rank_build_options.data_path);
  AddOutputOption(*rank_build, rank_build_options.output_path);
  AddSelectSupportOption(*rank_build, rank_build_options.select_support);

  CLI::App* const rank_query =
      rank->add_subcommand("query", "Execute rank/select JSONL queries");
  AddDataOption(*rank_query, rank_query_options.data_path);
  AddQueryOptions(*rank_query, rank_query_options.query_path,
                  rank_query_options.format);
  CLI::Option* const rank_query_index = AddArtifactLoadOptions(
      *rank_query, rank_query_options.index_path, rank_query_options.load_mode,
      rank_query_options.validation_mode);
  AddSelectSupportOption(*rank_query, rank_query_options.select_support)
      ->excludes(rank_query_index);

  CLI::App* const rank_inspect =
      rank->add_subcommand("inspect", "Inspect a rank/select index");
  AddDataOption(*rank_inspect, rank_inspect_options.data_path);
  AddInspectionFormatOption(*rank_inspect, rank_inspect_options.format);
  AddSelectSupportOption(*rank_inspect, rank_inspect_options.select_support);

  CLI::App* const rank_compare = rank->add_subcommand(
      "compare", "Compare rank/select with a naive oracle");
  AddDataOption(*rank_compare, rank_compare_options.data_path);
  AddQueryOptions(*rank_compare, rank_compare_options.query_path,
                  rank_compare_options.format);
  AddSelectSupportOption(*rank_compare, rank_compare_options.select_support);
  rank_compare
      ->add_option("--implementation", rank_compare_options.implementations,
                   "Implementation to compare (repeatable)")
      ->required()
      ->expected(1, -1)
      ->check(CLI::IsMember({std::string(kRankImplementationName)}));

  const std::vector<std::string> rmq_implementations = RmqImplementationNames();
  CLI::App* const rmq = app.add_subcommand("rmq", "Static range-minimum query");
  rmq->require_subcommand(1);
  CLI::App* const rmq_build =
      rmq->add_subcommand("build", "Build a serialized RMQ index");
  AddDataOption(*rmq_build, rmq_build_options.data_path);
  AddOutputOption(*rmq_build, rmq_build_options.output_path);
  rmq_build_options.implementation = std::string(kSerializableRmqName);
  rmq_build
      ->add_option("--implementation", rmq_build_options.implementation,
                   "Serializable RMQ implementation")
      ->check(CLI::IsMember({std::string(kSerializableRmqName)}))
      ->capture_default_str();

  CLI::App* const rmq_query =
      rmq->add_subcommand("query", "Execute RMQ JSONL queries");
  rmq_query->footer(
      "RMQ QUERY SCHEMA (JSONL)\n"
      "\n"
      "- \"ranges\" is required and non-empty. Each entry is a "
      "[left, right] pair.\n"
      "- [left, right) is a zero-based half-open interval: it considers "
      "indices i such that left <= i < right.\n"
      "- Bounds must satisfy "
      "0 <= left < right <= number of values.\n"
      "- \"op\" is optional and defaults to \"arg_min\". \"arg_min\" "
      "returns the smallest minimizing index; \"min\" returns its value.\n"
      "- \"id\" is an optional string or integer copied to the output.\n"
      "- Results preserve range order. Unknown fields are rejected.\n"
      "\n"
      "Example:\n"
      "\n"
      "{\n"
      "  \"id\": \"batch-1\",\n"
      "  \"op\": \"min\",\n"
      "  \"ranges\": [\n"
      "    [0, 8],\n"
      "    [8, 16]\n"
      "  ]\n"
      "}");
  rmq_query->get_formatter()->enable_footer_formatting(false);
  AddDataOption(*rmq_query, rmq_query_options.data_path);
  AddQueryOptions(*rmq_query, rmq_query_options.query_path,
                  rmq_query_options.format);
  AddArtifactLoadOptions(*rmq_query, rmq_query_options.index_path,
                         rmq_query_options.load_mode,
                         rmq_query_options.validation_mode);
  CLI::Option* const rmq_query_implementation =
      rmq_query
          ->add_option("--implementation", rmq_query_options.implementation,
                       "RMQ implementation; artifact loads default to "
                       "cartesian-hybrid-btree")
          ->check(CLI::IsMember(rmq_implementations))
          ->capture_default_str();

  CLI::App* const rmq_inspect =
      rmq->add_subcommand("inspect", "Inspect a serialized RMQ archive");
  rmq_inspect
      ->add_option("archive", rmq_inspect_options.index_path,
                   "Serialized RMQ archive path")
      ->required();
  rmq_inspect
      ->add_option("--load-mode", rmq_inspect_options.load_mode,
                   "Binary input loading")
      ->check(CLI::IsMember({"ram", "mmap"}))
      ->capture_default_str();
  AddInspectionFormatOption(*rmq_inspect, rmq_inspect_options.format);

  CLI::App* const rmq_compare = rmq->add_subcommand(
      "compare", "Compare RMQ implementations with a naive oracle");
  AddDataOption(*rmq_compare, rmq_compare_options.data_path);
  AddQueryOptions(*rmq_compare, rmq_compare_options.query_path,
                  rmq_compare_options.format);
  rmq_compare
      ->add_option("--implementation", rmq_compare_options.implementations,
                   "Implementation to compare (repeatable)")
      ->required()
      ->expected(1, -1)
      ->check(CLI::IsMember(rmq_implementations));

  CLI::App* const wavelet =
      app.add_subcommand("wavelet-tree", "Wavelet-tree sequence index");
  wavelet->alias("wt");
  wavelet->require_subcommand(1);

  CLI::App* const wavelet_build =
      wavelet->add_subcommand("build", "Build a serialized wavelet-tree index");
  AddDataOption(*wavelet_build, wavelet_build_options.data_path);
  AddOutputOption(*wavelet_build, wavelet_build_options.output_path);
  wavelet_build
      ->add_option("--input-type", wavelet_build_options.input_type,
                   "Input decoding: utf8, bytes, or integers")
      ->check(CLI::IsMember({"utf8", "bytes", "integers"}))
      ->capture_default_str();
  wavelet_build
      ->add_option("--alphabet-size", wavelet_build_options.alphabet_size,
                   "Alphabet size; 0 infers max(symbol)+1")
      ->capture_default_str();
  wavelet_build
      ->add_option("--build-type", wavelet_build_options.build_type,
                   "Construction type: standard or huffman")
      ->check(CLI::IsMember({"standard", "huffman"}))
      ->capture_default_str();

  CLI::App* const wavelet_query =
      wavelet->add_subcommand("query", "Execute wavelet-tree JSONL queries");
  wavelet_query->footer(
      "WAVELET-TREE QUERY SCHEMA (JSONL)\n"
      "\n"
      "- rank: {\"op\":\"rank\",\"symbol\":S,\"end\":E} counts S in "
      "[0, E).\n"
      "- select: {\"op\":\"select\",\"symbol\":S,\"rank\":R} uses a "
      "one-based occurrence rank and returns a zero-based position.\n"
      "- segment: {\"op\":\"segment\",\"ranges\":[[L,R],...]} returns "
      "one sequence for each range, preserving range order.\n"
      "- Segment ranges are zero-based and half-open [L, R); the ranges list "
      "must be non-empty, but an individual range may be empty.\n"
      "- Optional \"separator\": S makes ranges address records between "
      "occurrences of S instead of symbol positions. Separators are retained, "
      "and a trailing separator does not create an extra record.\n"
      "- S may be an unsigned integer or a UTF-8 string containing exactly "
      "one Unicode code point.\n"
      "- \"id\" is an optional string or integer copied to the output.\n"
      "- --output-type controls segment results: utf8 strings or integer "
      "arrays (default).\n"
      "- Unknown fields are rejected.\n"
      "\n"
      "Example:\n"
      "\n"
      "{\n"
      "  \"id\": \"prefix-a\",\n"
      "  \"op\": \"segment\",\n"
      "  \"separator\": \"\\n\",\n"
      "  \"ranges\": [\n"
      "    [0, 3],\n"
      "    [3, 6]\n"
      "  ]\n"
      "}");
  wavelet_query->get_formatter()->enable_footer_formatting(false);
  CLI::Option_group* const wavelet_source = wavelet_query->add_option_group(
      "Source", "Choose source data or an index");
  CLI::Option* const wavelet_query_data =
      wavelet_source->add_option("--data", wavelet_query_options.data_path,
                                 "Input data path, or - for stdin");
  CLI::Option* const wavelet_query_index = wavelet_source->add_option(
      "--index", wavelet_query_options.index_path,
      "Serialized index path, or - for buffered stdin");
  wavelet_source->require_option(1);
  AddQueryOptions(*wavelet_query, wavelet_query_options.query_path,
                  wavelet_query_options.format);
  wavelet_query
      ->add_option("--output-type", wavelet_query_options.output_type,
                   "Segment symbols: integers or utf8")
      ->check(CLI::IsMember({"integers", "utf8"}))
      ->capture_default_str();
  wavelet_query
      ->add_option("--input-type", wavelet_query_options.input_type,
                   "Input decoding: utf8, bytes, or integers")
      ->check(CLI::IsMember({"utf8", "bytes", "integers"}))
      ->needs(wavelet_query_data)
      ->capture_default_str();
  wavelet_query
      ->add_option("--alphabet-size", wavelet_query_options.alphabet_size,
                   "Alphabet size; 0 infers max(symbol)+1")
      ->needs(wavelet_query_data)
      ->capture_default_str();
  wavelet_query
      ->add_option("--build-type", wavelet_query_options.build_type,
                   "Construction type: standard or huffman")
      ->check(CLI::IsMember({"standard", "huffman"}))
      ->needs(wavelet_query_data)
      ->capture_default_str();
  wavelet_query
      ->add_option("--load-mode", wavelet_query_options.load_mode,
                   "Index loading: ram or mmap")
      ->check(CLI::IsMember({"ram", "mmap"}))
      ->needs(wavelet_query_index)
      ->capture_default_str();
  wavelet_query
      ->add_option("--validation-mode", wavelet_query_options.validation_mode,
                   "Deserialization validation: quick or full")
      ->check(CLI::IsMember({"quick", "full"}))
      ->needs(wavelet_query_index)
      ->capture_default_str();

  CLI::App* const wavelet_inspect = wavelet->add_subcommand(
      "inspect", "Inspect a serialized wavelet-tree archive");
  wavelet_inspect
      ->add_option("archive", wavelet_inspect_options.index_path,
                   "Serialized wavelet-tree archive path")
      ->required();
  wavelet_inspect
      ->add_option("--load-mode", wavelet_inspect_options.load_mode,
                   "Binary input loading")
      ->check(CLI::IsMember({"ram", "mmap"}))
      ->capture_default_str();
  AddInspectionFormatOption(*wavelet_inspect, wavelet_inspect_options.format);

  CLI::App* const wavelet_compare = wavelet->add_subcommand(
      "compare", "Compare wavelet-tree build types with a naive oracle");
  AddDataOption(*wavelet_compare, wavelet_compare_options.data_path);
  AddQueryOptions(*wavelet_compare, wavelet_compare_options.query_path,
                  wavelet_compare_options.format);
  wavelet_compare
      ->add_option("--input-type", wavelet_compare_options.input_type,
                   "Input decoding: utf8, bytes, or integers")
      ->check(CLI::IsMember({"utf8", "bytes", "integers"}))
      ->capture_default_str();
  wavelet_compare
      ->add_option("--alphabet-size", wavelet_compare_options.alphabet_size,
                   "Alphabet size; 0 infers max(symbol)+1")
      ->capture_default_str();
  wavelet_compare
      ->add_option("--build-type", wavelet_compare_options.build_types,
                   "Build type to compare (repeatable)")
      ->required()
      ->expected(1, -1)
      ->check(CLI::IsMember({"standard", "huffman"}));

  CLI::App* const archive =
      app.add_subcommand("archive", "Self-contained repository file archive");
  archive->require_subcommand(1);

  CLI::App* const archive_build =
      archive->add_subcommand("build", "Build a native Pixie file archive");
  archive_build
      ->add_option("--root", archive_build_options.root_path,
                   "Root directory for manifest-relative paths")
      ->capture_default_str();
  archive_build
      ->add_option("--files", archive_build_options.files_path,
                   "Path manifest, or - for stdin")
      ->capture_default_str();
  archive_build
      ->add_option("--files-format", archive_build_options.files_format,
                   "Path manifest format: lines or nul")
      ->check(CLI::IsMember({"lines", "nul"}))
      ->capture_default_str();
  AddOutputOption(*archive_build, archive_build_options.output_path);
  archive_build_options.build_type = "huffman";
  archive_build
      ->add_option("--build-type", archive_build_options.build_type,
                   "Construction type: standard or huffman")
      ->check(CLI::IsMember({"standard", "huffman"}))
      ->capture_default_str();

  CLI::App* const archive_query =
      archive->add_subcommand("query", "Execute archive JSONL queries");
  archive_query->footer(
      "ARCHIVE QUERY SCHEMA (JSONL)\n"
      "\n"
      "- {\"op\":\"extract\",\"path\":P} returns the complete file or "
      "symlink target.\n"
      "- Optional \"ranges\":[[L,R],...] extracts zero-based half-open line "
      "ranges from UTF-8 regular files.\n"
      "- The ranges list must be non-empty; individual ranges may be empty. "
      "LF terminators are retained.\n"
      "- Results are always arrays. Encoding is declared as utf8 or base64.\n"
      "- \"id\" is an optional string or integer copied to the output. "
      "Unknown fields are rejected.\n"
      "\n"
      "Example:\n"
      "\n"
      "{\n"
      "  \"id\": \"source\",\n"
      "  \"op\": \"extract\",\n"
      "  \"path\": \"src/main.cpp\",\n"
      "  \"ranges\": [\n"
      "    [0, 5],\n"
      "    [10, 15]\n"
      "  ]\n"
      "}");
  archive_query->get_formatter()->enable_footer_formatting(false);
  archive_query
      ->add_option("--queries", archive_query_options.query_path,
                   "JSONL query path, or - for stdin")
      ->capture_default_str();
  AddArtifactLoadOptions(*archive_query, archive_query_options.index_path,
                         archive_query_options.load_mode,
                         archive_query_options.validation_mode)
      ->required();

  CLI::App* const archive_inspect =
      archive->add_subcommand("inspect", "Inspect a native Pixie file archive");
  archive_inspect
      ->add_option("archive", archive_inspect_options.index_path,
                   "Serialized file archive path")
      ->required();
  archive_inspect
      ->add_option("--load-mode", archive_inspect_options.load_mode,
                   "Binary input loading")
      ->check(CLI::IsMember({"ram", "mmap"}))
      ->capture_default_str();
  AddInspectionFormatOption(*archive_inspect, archive_inspect_options.format);

  try {
    app.parse(argc, argv);
  } catch (const CLI::ParseError& parse_error) {
    app.exit(parse_error, standard_output, standard_error);
#ifdef PIXIE_CLI_PROFILE
    if ((dynamic_cast<const CLI::CallForHelp*>(&parse_error) ||
         dynamic_cast<const CLI::CallForAllHelp*>(&parse_error)) &&
        std::string_view(PIXIE_CLI_PROFILE) != BestCpuProfile()) {
      standard_output << "\n"
                      << (color ? kYellow : "")
                      << "warning: this pixie build uses " PIXIE_CLI_PROFILE
                      << ". This machine also supports " << BestCpuProfile()
                      << "." << (color ? kReset : "") << "\n";
    }
#endif
    return parse_error.get_exit_code() == 0 ? kSuccess : kUsageError;
  }

  try {
#ifdef PIXIE_CLI_FOREST
    if (*forests.group) {
      try {
        forests.run(standard_input, standard_output);
      } catch (const std::logic_error& e) {
        throw InvalidInput(e.what());
      } catch (const simdjson::simdjson_error& e) {
        throw InvalidInput(e.what());
      }
      return kSuccess;
    }
#endif
    if (*trees.group) {
      try {
        trees.run(standard_input, standard_output, color);
      } catch (const std::invalid_argument& e) {
        throw InvalidInput(e.what());
      } catch (const std::out_of_range& e) {
        throw InvalidInput(e.what());
      } catch (const simdjson::simdjson_error& e) {
        throw InvalidInput(e.what());
      }
      return kSuccess;
    }
    if (*rank_build) {
      return HandleRankBuild(rank_build_options.data_path,
                             rank_build_options.output_path,
                             rank_build_options.select_support, standard_input);
    }
    if (*rank_query) {
      return HandleRankQuery(
          rank_query_options.data_path, rank_query_options.query_path,
          rank_query_options.index_path, rank_query_options.load_mode,
          rank_query_options.validation_mode, rank_query_options.select_support,
          rank_query_options.format, standard_input, standard_output);
    }
    if (*rank_inspect) {
      return HandleRankInspect(
          rank_inspect_options.data_path, rank_inspect_options.select_support,
          rank_inspect_options.format, standard_input, standard_output);
    }
    if (*rank_compare) {
      return HandleRankCompare(
          rank_compare_options.data_path, rank_compare_options.query_path,
          rank_compare_options.select_support, rank_compare_options.format,
          rank_compare_options.implementations, standard_input, standard_output,
          standard_error);
    }
    if (*rmq_build) {
      return HandleRmqBuild(rmq_build_options.data_path,
                            rmq_build_options.output_path,
                            rmq_build_options.implementation, standard_input);
    }
    if (*rmq_query) {
      return HandleRmqQuery(
          rmq_query_options.data_path, rmq_query_options.query_path,
          rmq_query_options.index_path, rmq_query_options.load_mode,
          rmq_query_options.validation_mode, rmq_query_options.implementation,
          rmq_query_implementation->count() != 0, rmq_query_options.format,
          standard_input, standard_output);
    }
    if (*rmq_inspect) {
      return HandleRmqInspect(
          rmq_inspect_options.index_path, rmq_inspect_options.format,
          rmq_inspect_options.load_mode, standard_input, standard_output);
    }
    if (*rmq_compare) {
      return HandleRmqCompare(
          rmq_compare_options.data_path, rmq_compare_options.query_path,
          rmq_compare_options.format, rmq_compare_options.implementations,
          standard_input, standard_output, standard_error);
    }
    if (*wavelet_build) {
      return HandleWaveletBuild(
          wavelet_build_options.data_path, wavelet_build_options.output_path,
          wavelet_build_options.input_type, wavelet_build_options.alphabet_size,
          wavelet_build_options.build_type, standard_input);
    }
    if (*wavelet_query) {
      return HandleWaveletQuery(
          wavelet_query_options.data_path, wavelet_query_options.query_path,
          wavelet_query_options.index_path, wavelet_query_options.input_type,
          wavelet_query_options.alphabet_size, wavelet_query_options.build_type,
          wavelet_query_options.load_mode,
          wavelet_query_options.validation_mode,
          wavelet_query_options.output_type, wavelet_query_options.format,
          standard_input, standard_output);
    }
    if (*wavelet_inspect) {
      return HandleWaveletInspect(
          wavelet_inspect_options.index_path, wavelet_inspect_options.format,
          wavelet_inspect_options.load_mode, standard_input, standard_output);
    }
    if (*wavelet_compare) {
      return HandleWaveletCompare(
          wavelet_compare_options.data_path, wavelet_compare_options.query_path,
          wavelet_compare_options.input_type,
          wavelet_compare_options.alphabet_size, wavelet_compare_options.format,
          wavelet_compare_options.build_types, standard_input, standard_output,
          standard_error);
    }
    if (*archive_build) {
      return HandleArchiveBuild(
          archive_build_options.root_path, archive_build_options.files_path,
          archive_build_options.files_format, archive_build_options.output_path,
          archive_build_options.build_type, standard_input);
    }
    if (*archive_query) {
      return HandleArchiveQuery(archive_query_options.index_path,
                                archive_query_options.query_path,
                                archive_query_options.load_mode,
                                archive_query_options.validation_mode,
                                standard_input, standard_output);
    }
    if (*archive_inspect) {
      return HandleArchiveInspect(
          archive_inspect_options.index_path, archive_inspect_options.format,
          archive_inspect_options.load_mode, standard_input, standard_output);
    }
    standard_error << "no command selected\n";
    return kUsageError;
  } catch (const InvalidInput& input_error) {
    standard_error << "input error: " << input_error.what() << '\n';
    return kInputError;
  } catch (const std::exception& runtime_error) {
    standard_error << "runtime error: " << runtime_error.what() << '\n';
    return kRuntimeError;
  }
}

}  // namespace pixie_cli
