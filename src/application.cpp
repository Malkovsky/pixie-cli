#include <pixie/io/file_output_sink.h>
#include <pixie/io/mapped_file.h>
#include <pixie/rank_select/implementations.h>
#include <pixie/rmq/implementations.h>
#include <pixie/serialization.h>
#include <pixie/storage/read_only_view.h>
#include <pixie_cli/application.h>
#include <simdjson.h>

#include <CLI/CLI.hpp>
#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iostream>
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

class InvalidInput : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

enum class OutputFormat { kJson, kJsonLines, kText };
enum class ArtifactLoadMode { kRam, kMmap };
enum class QueryFamily { kRankSelect, kRmq };
enum class QueryOperation {
  kAccess,
  kRank1,
  kRank0,
  kSelect1,
  kSelect0,
  kArgMin,
  kMin,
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
  }
  throw std::logic_error("unreachable query operation");
}

struct PackedBits {
  std::vector<std::uint64_t> words;
  std::size_t bit_count = 0;
  std::size_t one_count = 0;
};

struct JsonValue {
  using Integer = std::variant<std::int64_t, std::uint64_t>;
  using IntegerArray = std::vector<Integer>;
  using StringArray = std::vector<std::string>;
  using Storage = std::variant<bool,
                               std::int64_t,
                               std::uint64_t,
                               std::string,
                               IntegerArray,
                               StringArray>;

  JsonValue(bool value) : storage(value) {}
  JsonValue(std::int64_t value) : storage(value) {}
  JsonValue(std::uint64_t value) : storage(value) {}
  JsonValue(const char* value) : storage(std::string(value)) {}
  JsonValue(std::string value) : storage(std::move(value)) {}
  JsonValue(std::string_view value) : storage(std::string(value)) {}
  JsonValue(IntegerArray value) : storage(std::move(value)) {}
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

std::size_t ReadIndexValue(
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

enum QueryField : std::uint8_t {
  kIdField = 1U << 0U,
  kOpField = 1U << 1U,
  kPositionField = 1U << 2U,
  kEndField = 1U << 3U,
  kRankField = 1U << 4U,
  kRangesField = 1U << 5U,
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
  } else if (field == "ranges") {
    return kRangesField;
  }
  throw InvalidInput("query line " + std::to_string(line) +
                     " contains unknown field '" + std::string(field) + "'");
}

void ValidateFields(std::uint8_t fields,
                    std::uint8_t allowed,
                    std::size_t line) {
  constexpr std::array<std::pair<QueryField, std::string_view>, 6> names = {{
      {kEndField, "end"},
      {kIdField, "id"},
      {kOpField, "op"},
      {kPositionField, "position"},
      {kRangesField, "ranges"},
      {kRankField, "rank"},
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
    std::string_view operation_name;
    bool has_op = false;
    bool has_ranges = false;
    std::uint8_t fields = 0;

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
constexpr std::uint32_t kSerializableRmqVersion = 1;
constexpr std::size_t kSerializableRmqHeaderBytes = 48;
constexpr std::size_t kSerializableRmqLeafSize = 512;

struct RmqArchiveHeader {
  std::uint32_t format_version = 0;
  std::size_t artifact_bytes = 0;
  std::size_t value_count = 0;
};

RmqArchiveHeader ReadRmqArchiveHeader(std::span<const std::byte> bytes) {
  pixie::BinaryReader reader(bytes);
  for (const std::uint8_t expected : kSerializableRmqMagic) {
    const std::size_t offset = reader.byte_offset();
    if (reader.read_u8() != expected) {
      throw pixie::SerializationError("Serialized artifact has the wrong magic",
                                      offset);
    }
  }

  const std::uint32_t format_version = reader.read_u32();
  if (format_version != kSerializableRmqVersion || reader.read_u8() != 1 ||
      reader.read_u8() != sizeof(std::uint64_t) ||
      reader.read_u8() != sizeof(std::int64_t) ||
      reader.read_u8() != sizeof(std::size_t)) {
    throw std::invalid_argument("Incompatible serialized RMQ artifact");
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
              bits.words, reader, validation);
          RequireCompleteArtifact(reader);
          RequireRankSourceSize(bits, support);
          return QueryRankIndex(query_path, format_name, support,
                                standard_input, output);
        }
        const auto support =
            pixie::RankSelectSupport<pixie::ReadOnlyStorageView>::deserialize(
                bits.words, reader, validation);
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
            SerializableRmq::deserialize(values, reader, validation);
        RequireCompleteArtifact(reader);
        const RmqIndexModel<SerializableRmq> index(std::move(implementation));
        return QueryRmqIndex(query_path, format_name, values, index,
                             standard_input, output);
      });
}

int HandleRmqInspect(const std::string& archive_path,
                     const std::string& format_name,
                     std::istream& standard_input,
                     std::ostream& output) {
  if (archive_path == "-") {
    throw InvalidInput("RMQ inspection requires a named archive file");
  }
  return WithArtifactBytes(
      archive_path, ArtifactLoadMode::kMmap, standard_input,
      [&](std::span<const std::byte> bytes) {
        const RmqArchiveHeader header = ReadRmqArchiveHeader(bytes);
        std::unique_ptr<std::int64_t[]> placeholder_values =
            std::make_unique_for_overwrite<std::int64_t[]>(header.value_count);
        const std::span<const std::int64_t> values(placeholder_values.get(),
                                                   header.value_count);
        pixie::BinaryReader reader(bytes);
        const SerializableRmq index = SerializableRmq::deserialize(
            values, reader, pixie::DeserializationValidation::kQuick);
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

struct CommandOptions {
  std::string data_path;
  std::string index_path;
  std::string output_path;
  std::string query_path = "-";
  std::string format = "jsonl";
  std::string load_mode = "mmap";
  std::string select_support = "both";
  std::string validation_mode = "quick";
  std::string implementation = "hybrid-btree";
  std::vector<std::string> implementations;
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
  app.set_version_flag("--version", VersionString());
  app.require_subcommand(1);

  CommandOptions rank_build_options;
  CommandOptions rank_query_options;
  CommandOptions rank_inspect_options;
  CommandOptions rank_compare_options;
  CommandOptions rmq_build_options;
  CommandOptions rmq_query_options;
  CommandOptions rmq_inspect_options;
  CommandOptions rmq_compare_options;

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

  try {
    app.parse(argc, argv);
  } catch (const CLI::ParseError& parse_error) {
    app.exit(parse_error, standard_output, standard_error);
    return parse_error.get_exit_code() == 0 ? kSuccess : kUsageError;
  }

  try {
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
      return HandleRmqInspect(rmq_inspect_options.index_path,
                              rmq_inspect_options.format, standard_input,
                              standard_output);
    }
    if (*rmq_compare) {
      return HandleRmqCompare(
          rmq_compare_options.data_path, rmq_compare_options.query_path,
          rmq_compare_options.format, rmq_compare_options.implementations,
          standard_input, standard_output, standard_error);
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
