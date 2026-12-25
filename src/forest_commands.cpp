#include "forest_commands.h"

#include <pixie/io/file_output_sink.h>
#include <pixie/serialization.h>
#include <simdjson.h>

#include <charconv>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <vector>

#include "forest_import.h"
#include "forest_mcp.h"
#include "forest_npy.h"
#include "forest_scorer.h"

namespace pixie_cli {
using namespace pixie::decision_tree;

ForestScorer::ForestScorer(const Model& model,
                           std::size_t limit,
                           bool per_tree,
                           Accumulation accumulation)
    : model_(model),
      limit_(limit),
      per_tree_(per_tree),
      accumulation_(accumulation) {
  if (limit > model.tree_count()) {
    throw std::invalid_argument("--tree-limit exceeds tree count");
  }
  columns_ =
      per_tree ? model.tree_output_offsets()[limit] : model.output_count();
}

template <class T>
void ForestScorer::score(const std::vector<T>& data,
                         std::size_t rows,
                         std::vector<double>& scores) const {
  if (rows && columns_ > scores.max_size() / rows) {
    throw std::invalid_argument("score shape overflow");
  }
  scores.resize(rows * columns_);
  if (per_tree_) {
    model_.predict_per_tree<T>(data, rows, model_.feature_count(), scores,
                               limit_);
  } else {
    model_.predict<T>(data, rows, model_.feature_count(), scores, accumulation_,
                      limit_);
  }
}

template void ForestScorer::score(const std::vector<float>&,
                                  std::size_t,
                                  std::vector<double>&) const;
template void ForestScorer::score(const std::vector<double>&,
                                  std::size_t,
                                  std::vector<double>&) const;

namespace {

void ParseCsv(std::string_view line, std::vector<double>& values) {
  for (;;) {
    auto comma = line.find(',');
    auto field = line.substr(0, comma);
    while (field.starts_with(' ') || field.starts_with('\t')) {
      field.remove_prefix(1);
    }
    while (field.ends_with(' ') || field.ends_with('\t')) {
      field.remove_suffix(1);
    }
    double value;
    const auto [end, error] =
        std::from_chars(field.data(), field.data() + field.size(), value);
    if (error != std::errc{} || end != field.data() + field.size()) {
      throw std::invalid_argument("expected numeric CSV field");
    }
    values.push_back(value);
    if (comma == line.npos) {
      return;
    }
    line.remove_prefix(comma + 1);
  }
}

double Feature(simdjson::dom::element value) {
  return value.is_null() ? std::numeric_limits<double>::quiet_NaN()
                         : value.get_double().value();
}

void ParseJson(simdjson::dom::element row,
               std::size_t width,
               std::optional<double> fill,
               std::vector<double>& values) {
  if (row.is_array()) {
    for (auto item : row.get_array()) {
      values.push_back(Feature(item));
    }
    return;
  }
  const auto object = row.get_object().value();
  if (object.size() != 2 || row["indices"].error() || row["values"].error()) {
    throw std::invalid_argument(
        "expected an array or sparse object with only indices and values");
  }
  if (!fill) {
    throw std::invalid_argument(
        "sparse input requires --sparse-default when source semantics are "
        "unavailable");
  }
  auto indices = row["indices"].get_array().value();
  auto data = row["values"].get_array().value();
  if (indices.size() != data.size()) {
    throw std::invalid_argument("sparse array length mismatch");
  }
  const auto base = values.size();
  values.insert(values.end(), width, *fill);
  auto value = data.begin();
  std::size_t minimum = 0;
  for (auto item : indices) {
    const auto index = item.get_uint64().value();
    if (index >= width || index < minimum) {
      throw std::invalid_argument(
          "expected increasing in-range feature indices");
    }
    values[base + index] = Feature(*value);
    ++value;
    minimum = index + 1;
  }
}

void WriteScores(std::ostream& output,
                 std::span<const double> scores,
                 std::size_t rows,
                 std::size_t columns,
                 bool binary) {
  if (binary) {
    if (!scores.empty()) {
      output.write(reinterpret_cast<const char*>(scores.data()),
                   scores.size_bytes());
    }
  } else {
    for (std::size_t i = 0; i < rows; ++i) {
      output.put('[');
      for (std::size_t j = 0; j < columns; ++j) {
        if (j) {
          output.put(',');
        }
        char buffer[64];
        const auto result =
            std::to_chars(buffer, buffer + sizeof(buffer),
                          scores[i * columns + j], std::chars_format::general);
        output.write(buffer, result.ptr - buffer);
      }
      output << "]\n";
    }
  }
}

template <class T>
void Predict(const ForestCommands& options,
             const Model& model,
             std::istream& input,
             std::ostream& output) {
  const auto width = model.feature_count();
  const auto limit = options.tree_limit.value_or(model.tree_count());
  const auto accumulation = options.accumulation == "fast"
                                ? Accumulation::Fast
                                : Accumulation::Accurate;
  const ForestScorer scorer(model, limit, options.per_tree, accumulation);
  const auto columns = scorer.columns();
  std::optional<double> fill;
  if (options.sparse_default == "nan" ||
      (options.sparse_default.empty() &&
       model.metadata().source == "xgboost")) {
    fill = std::numeric_limits<double>::quiet_NaN();
  }
  if (options.sparse_default == "zero" ||
      (options.sparse_default.empty() &&
       model.metadata().source == "lightgbm")) {
    fill = 0;
  }

  std::string line;
  if (options.validate_input) {
    if (options.input_format != "csv") {
      throw std::invalid_argument(
          "--validate-input requires CSV with a feature header");
    }
    const auto& names = model.metadata().feature_names;
    if (names.empty()) {
      throw std::invalid_argument("feature name metadata unavailable");
    }
    if (!std::getline(input, line)) {
      throw std::invalid_argument("missing CSV header");
    }
    if (line.ends_with('\r')) {
      line.pop_back();
    }
    std::string_view header = line;
    for (std::size_t i = 0; i < names.size(); ++i) {
      auto comma = header.find(',');
      if (header.substr(0, comma) != names[i] ||
          (comma == header.npos) != (i + 1 == names.size())) {
        throw std::invalid_argument("CSV header mismatch at feature " +
                                    std::to_string(i));
      }
      if (comma != header.npos) {
        header.remove_prefix(comma + 1);
      }
    }
  }
  std::optional<NpyInput> npy;
  if (options.input_format == "npy") {
    npy.emplace(input, width);
  }
  const bool binary = options.output_format == "npy";
  const bool flush_batches =
      options.output_path == "-" ||
      !std::filesystem::is_regular_file(options.output_path);
  if (binary) {
    if (!npy && (options.output_path == "-" || output.tellp() != 0)) {
      throw std::invalid_argument(
          "npy output requires known row count or a seekable output file");
    }
    WriteNpyHeader(output, npy ? npy->rows : 0, columns);
  }

  std::vector<double> scores;
  std::vector<T> batch;
  std::size_t total = 0;
  auto emit = [&](const auto& data, std::size_t count) {
    scorer.score(data, count, scores);
    if (!binary) {
      for (std::size_t i = 0; i < scores.size(); ++i) {
        if (!std::isfinite(scores[i])) {
          throw std::invalid_argument(
              "nonfinite JSON score at row " +
              std::to_string(total - count + 1 + i / columns));
        }
      }
    }
    WriteScores(output, scores, count, columns, binary);
    if (flush_batches) {
      output.flush();
    }
    if (!output) {
      throw std::runtime_error("failed to write scores");
    }
  };
  if (npy && npy->dtype == (sizeof(T) == 4 ? "<f4" : "<f8")) {
    while (total < npy->rows) {
      const auto count = std::min(options.batch_size, npy->rows - total);
      npy->read_batch(input, batch, count, total);
      total += count;
      emit(batch, count);
    }
  } else {
    simdjson::dom::parser parser;
    std::vector<double> values;
    while (true) {
      values.clear();
      std::size_t count = 0;
      while (count < options.batch_size) {
        if (npy ? total == npy->rows : !std::getline(input, line)) {
          break;
        }
        ++total;
        const auto base = values.size();
        try {
          if (npy) {
            npy->append_row(input, values);
          } else if (options.input_format == "csv") {
            if (line.ends_with('\r')) {
              line.pop_back();
            }
            ParseCsv(line, values);
          } else {
            ParseJson(parser.parse(line).value(), width, fill, values);
          }
          if (values.size() - base != width) {
            throw std::invalid_argument("expected " + std::to_string(width) +
                                        " features");
          }
        } catch (const std::exception& e) {
          throw std::invalid_argument("row " + std::to_string(total) + ": " +
                                      e.what());
        }
        ++count;
      }
      if (input.bad() || (input.fail() && !input.eof())) {
        throw std::invalid_argument("failed to read feature data");
      }
      if (!count) {
        break;
      }
      if constexpr (std::is_same_v<T, float>) {
        batch.clear();
        batch.reserve(values.size());
        for (double value : values) {
          if (std::isfinite(value) &&
              std::abs(value) > std::numeric_limits<float>::max()) {
            throw std::invalid_argument(
                "row " +
                std::to_string(total - count + 1 + batch.size() / width) +
                ": feature outside float32 range");
          }
          batch.push_back(static_cast<float>(value));
        }
        emit(batch, count);
      } else {
        emit(values, count);
      }
    }
  }
  if (npy && (input.peek() != std::char_traits<char>::eof() || input.bad())) {
    throw std::invalid_argument("unexpected data after npy matrix");
  }
  if (binary && !npy) {
    output.seekp(0);
    WriteNpyHeader(output, total, columns);
  }
  if (!output.flush()) {
    throw std::runtime_error("failed to finish scores");
  }
}
}  // namespace

ForestCommands::ForestCommands(CLI::App& app) {
  group = app.add_subcommand("decision-forest",
                             "Convert, score or serve decision forests")
              ->require_subcommand(1);
  convert =
      group->add_subcommand("convert", "Write a native Pixie forest archive");
  predict =
      group->add_subcommand("predict", "Predict raw scores in input order");
  serve = group->add_subcommand("serve", "Serve one resident decision forest");
  serve->add_flag("--mcp", mcp, "MCP over stdio")
      ->required()
      ->disable_flag_override();
  for (auto* command : {convert, predict, serve}) {
    command->add_option("--model,model", model, "Model file")->required();
    command->add_option("--source", source, "Model format (default: pixie)")
        ->check(CLI::IsMember({"pixie", "lightgbm", "xgboost", "catboost"}));
    command
        ->add_option("--optimization", optimization,
                     "Execution policy (default: balanced)")
        ->check(CLI::IsMember({"balanced", "throughput", "scalar"}));
    auto* enable =
        command->add_flag("--fuse-weights", fuse, "Fold weights into leaves")
            ->disable_flag_override();
    command->add_flag("--no-fuse-weights", unfuse, "Keep separate tree weights")
        ->disable_flag_override()
        ->excludes(enable);
  }
  convert->add_option("--output", output_path, "Named archive file")
      ->required();
  convert->add_option("--archive", archive, "Archive format (default: logical)")
      ->check(CLI::IsMember({"logical", "throughput", "balanced"}));
  convert->add_flag("--no-metadata", omit_metadata, "Omit optional metadata");
  predict->add_option("--input", input_path, "Features (default: stdin)");
  predict->add_option("--output", output_path, "Scores (default: stdout)");
  predict
      ->add_option("--input-format", input_format,
                   "Row format (default: jsonl)")
      ->check(CLI::IsMember({"csv", "jsonl", "npy"}));
  predict
      ->add_option("--output-format", output_format,
                   "Score format (default: jsonl)")
      ->check(CLI::IsMember({"jsonl", "npy"}));
  predict
      ->add_option("--batch-size", batch_size, "Rows per batch (default: 1024)")
      ->check(CLI::PositiveNumber);
  predict->add_option("--tree-limit", tree_limit, "Physical tree prefix length")
      ->check(CLI::NonNegativeNumber);
  auto* trees = predict->add_flag("--per-tree", per_tree,
                                  "Emit unscaled source-order tree values");
  predict
      ->add_option("--accumulation", accumulation, "Summation (default: fast)")
      ->check(CLI::IsMember({"fast", "accurate"}))
      ->excludes(trees);
  predict->add_flag("--validate-input", validate_input,
                    "Check CSV header against model feature names");
  predict
      ->add_option("--sparse-default", sparse_default,
                   "Value for absent sparse JSON features")
      ->check(CLI::IsMember({"nan", "zero"}));
}

void ForestCommands::run(std::istream& input, std::ostream& output) const {
  auto policy = Optimization::Balanced;
  if (optimization == "throughput") {
    policy = Optimization::Throughput;
  }
  if (optimization == "scalar") {
    policy = Optimization::Scalar;
  }
  std::optional<bool> fusion;
  if (fuse || unfuse) {
    fusion = fuse;
  }
  const auto forest = LoadForest(model, source, policy, fusion);
  if (*serve) {
    ServeForest(forest, input, output);
    return;
  }
  if (output_path != "-" && std::filesystem::exists(output_path) &&
      (std::filesystem::equivalent(output_path, model) ||
       (*predict && input_path != "-" && std::filesystem::exists(input_path) &&
        std::filesystem::equivalent(output_path, input_path)))) {
    throw std::invalid_argument("output would overwrite an input file");
  }
  if (*convert) {
    if (output_path == "-") {
      throw std::invalid_argument(
          "archive requires a named seekable output file");
    }
    auto format = ArchiveFormat::Logical;
    if (archive == "throughput") {
      format = ArchiveFormat::Throughput;
    }
    if (archive == "balanced") {
      format = ArchiveFormat::Balanced;
    }
    pixie::io::FileOutputSink sink(output_path);
    pixie::BinaryWriter writer(sink);
    forest.serialize(writer, format, !omit_metadata);
    writer.finish();
    return;
  }
  // Keep file I/O independent of the inference batch size, even for one row.
  constexpr std::size_t kBufferBytes = 64 * 1024;
  std::vector<char> read_buffer, write_buffer;
  std::ifstream file;
  if (input_path != "-") {
    if (input_format == "npy" && std::filesystem::is_regular_file(input_path)) {
      read_buffer.resize(kBufferBytes);
      file.rdbuf()->pubsetbuf(read_buffer.data(), read_buffer.size());
    }
    file.open(input_path, std::ios::binary);
    if (!file) {
      throw std::invalid_argument("cannot open input file '" + input_path +
                                  "'");
    }
  }
  std::ofstream destination;
  if (output_path != "-") {
    if (output_format == "npy") {
      write_buffer.resize(kBufferBytes);
      destination.rdbuf()->pubsetbuf(write_buffer.data(), write_buffer.size());
    }
    destination.open(output_path, std::ios::binary);
    if (!destination) {
      throw std::runtime_error("cannot open output file '" + output_path + "'");
    }
  }
  const auto predict = forest.is_float32() ? Predict<float> : Predict<double>;
  predict(*this, forest, file.is_open() ? file : input,
          destination.is_open() ? destination : output);
  if (destination.is_open()) {
    destination.close();
    if (!destination) {
      throw std::runtime_error("failed to close output file");
    }
  }
}
}  // namespace pixie_cli
