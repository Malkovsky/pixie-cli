#include <gtest/gtest.h>
#include <pixie_cli/application.h>
#include <simdjson.h>
#include <unistd.h>

#include <atomic>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace {

class Json {
 public:
  using Array = std::vector<Json>;
  using Object = std::map<std::string, Json>;
  using Storage = std::
      variant<bool, std::int64_t, std::uint64_t, std::string, Array, Object>;

  Json(bool value) : storage_(value) {}
  Json(std::int64_t value) : storage_(value) {}
  Json(std::uint64_t value) : storage_(value) {}
  Json(const char* value) : storage_(std::string(value)) {}
  Json(std::string value) : storage_(std::move(value)) {}
  Json(Array value) : storage_(std::move(value)) {}
  Json(Object value) : storage_(std::move(value)) {}

  template <class Integer>
    requires(std::is_integral_v<Integer> &&
             !std::is_same_v<std::remove_cv_t<Integer>, bool> &&
             !std::is_same_v<std::remove_cv_t<Integer>, std::int64_t> &&
             !std::is_same_v<std::remove_cv_t<Integer>, std::uint64_t>)
  Json(Integer value)
      : storage_([&]() -> Storage {
          if constexpr (std::is_signed_v<Integer>) {
            return static_cast<std::int64_t>(value);
          } else {
            return static_cast<std::uint64_t>(value);
          }
        }()) {}

  static Json parse(const std::string& input) {
    simdjson::dom::parser parser;
    simdjson::padded_string padded(input);
    return FromElement(parser.parse(padded));
  }

  static Json array(std::initializer_list<Json> values) {
    return Json(Array(values));
  }

  const Json& operator[](std::string_view key) const {
    return std::get<Object>(storage_).at(std::string(key));
  }

  template <class Value>
  Value get() const {
    if constexpr (std::is_integral_v<Value>) {
      if (const auto* signed_value = std::get_if<std::int64_t>(&storage_)) {
        return static_cast<Value>(*signed_value);
      }
      return static_cast<Value>(std::get<std::uint64_t>(storage_));
    } else {
      static_assert(!sizeof(Value), "unsupported test JSON conversion");
    }
  }

  friend bool operator==(const Json& left, const Json& right) {
    const auto* left_signed = std::get_if<std::int64_t>(&left.storage_);
    const auto* left_unsigned = std::get_if<std::uint64_t>(&left.storage_);
    const auto* right_signed = std::get_if<std::int64_t>(&right.storage_);
    const auto* right_unsigned = std::get_if<std::uint64_t>(&right.storage_);
    if (left_signed != nullptr && right_unsigned != nullptr) {
      return *left_signed >= 0 &&
             static_cast<std::uint64_t>(*left_signed) == *right_unsigned;
    }
    if (left_unsigned != nullptr && right_signed != nullptr) {
      return *right_signed >= 0 &&
             *left_unsigned == static_cast<std::uint64_t>(*right_signed);
    }
    return left.storage_ == right.storage_;
  }

 private:
  static Json FromElement(simdjson::dom::element element) {
    switch (element.type()) {
      case simdjson::dom::element_type::ARRAY: {
        Array result;
        for (simdjson::dom::element child : element.get_array()) {
          result.push_back(FromElement(child));
        }
        return result;
      }
      case simdjson::dom::element_type::OBJECT: {
        Object result;
        for (simdjson::dom::key_value_pair field : element.get_object()) {
          result.emplace(std::string(field.key), FromElement(field.value));
        }
        return result;
      }
      case simdjson::dom::element_type::INT64:
        return element.get_int64().value();
      case simdjson::dom::element_type::UINT64:
        return element.get_uint64().value();
      case simdjson::dom::element_type::STRING:
        return std::string(element.get_string().value());
      case simdjson::dom::element_type::BOOL:
        return element.get_bool().value();
      case simdjson::dom::element_type::DOUBLE:
      case simdjson::dom::element_type::BIGINT:
      case simdjson::dom::element_type::NULL_VALUE:
        throw std::runtime_error("unexpected JSON value in CLI test output");
    }
    throw std::logic_error("unreachable JSON element type");
  }

  Storage storage_;
};

class TemporaryFile {
 public:
  explicit TemporaryFile(const std::string& contents) {
    static std::atomic<std::size_t> sequence = 0;
    path_ = std::filesystem::temp_directory_path() /
            ("pixie_cli_test_" + std::to_string(::getpid()) + "_" +
             std::to_string(sequence.fetch_add(1)));
    std::ofstream output(path_);
    output << contents;
    if (!output) {
      throw std::runtime_error("failed to create temporary test file");
    }
  }

  TemporaryFile(const TemporaryFile&) = delete;
  TemporaryFile& operator=(const TemporaryFile&) = delete;

  ~TemporaryFile() {
    std::error_code ignored;
    std::filesystem::remove(path_, ignored);
  }

  std::string path() const { return path_.string(); }

 private:
  std::filesystem::path path_;
};

class TemporaryDirectory {
 public:
  TemporaryDirectory() {
    static std::atomic<std::size_t> sequence = 0;
    path_ = std::filesystem::temp_directory_path() /
            ("pixie_cli_test_dir_" + std::to_string(::getpid()) + "_" +
             std::to_string(sequence.fetch_add(1)));
    if (!std::filesystem::create_directory(path_)) {
      throw std::runtime_error("failed to create temporary test directory");
    }
  }

  TemporaryDirectory(const TemporaryDirectory&) = delete;
  TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;

  ~TemporaryDirectory() {
    std::error_code ignored;
    std::filesystem::remove_all(path_, ignored);
  }

  void Write(std::string_view relative_path, std::string_view contents) const {
    const std::filesystem::path destination = path_ / relative_path;
    std::filesystem::create_directories(destination.parent_path());
    std::ofstream output(destination, std::ios::binary);
    output.write(contents.data(),
                 static_cast<std::streamsize>(contents.size()));
    if (!output) {
      throw std::runtime_error("failed to create temporary test input");
    }
  }

  void Symlink(std::string_view target, std::string_view relative_path) const {
    std::filesystem::create_symlink(target, path_ / relative_path);
  }

  std::string path() const { return path_.string(); }

 private:
  std::filesystem::path path_;
};

struct Invocation {
  int exit_code;
  std::string output;
  std::string error;
};

Invocation Invoke(std::vector<std::string> arguments,
                  const std::string& standard_input = "") {
  arguments.insert(arguments.begin(), "pixie");
  std::vector<char*> argv;
  argv.reserve(arguments.size());
  for (std::string& argument : arguments) {
    argv.push_back(argument.data());
  }

  std::istringstream input(standard_input);
  std::ostringstream output;
  std::ostringstream error;
  const int exit_code = pixie_cli::Run(static_cast<int>(argv.size()),
                                       argv.data(), input, output, error);
  return {exit_code, output.str(), error.str()};
}

Json SingleJsonLine(const std::string& output) {
  std::istringstream lines(output);
  std::string line;
  EXPECT_TRUE(std::getline(lines, line));
  std::string extra;
  EXPECT_FALSE(std::getline(lines, extra));
  return Json::parse(line);
}

std::string ReadBinaryFile(const std::string& path) {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    throw std::runtime_error("failed to open binary test file");
  }
  std::ostringstream contents;
  contents << input.rdbuf();
  if (input.bad()) {
    throw std::runtime_error("failed to read binary test file");
  }
  return contents.str();
}

TEST(ApplicationTest, HelpAndVersionAreSuccessful) {
  const Invocation help = Invoke({"--help"});
  EXPECT_EQ(help.exit_code, 0);
  EXPECT_NE(help.output.find("rank-select"), std::string::npos);
  EXPECT_NE(help.output.find("rmq"), std::string::npos);
  EXPECT_NE(help.output.find("wavelet-tree, wt"), std::string::npos);
  EXPECT_NE(help.output.find("archive"), std::string::npos);
  EXPECT_TRUE(help.error.empty());

  const Invocation version = Invoke({"--version"});
  EXPECT_EQ(version.exit_code, 0);
  EXPECT_NE(version.output.find("pixie " PIXIE_CLI_VERSION), std::string::npos);
  EXPECT_NE(version.output.find(PIXIE_CLI_PIXIE_REVISION), std::string::npos);
}

TEST(ApplicationTest, ArchiveQueryHelpDocumentsJsonLinesSchema) {
  const Invocation help = Invoke({"archive", "query", "--help"});

  EXPECT_EQ(help.exit_code, 0);
  EXPECT_TRUE(help.error.empty());
  EXPECT_NE(help.output.find("ARCHIVE QUERY SCHEMA (JSONL)"),
            std::string::npos);
  EXPECT_NE(help.output.find("complete file or symlink target"),
            std::string::npos);
  EXPECT_NE(help.output.find("zero-based half-open line ranges"),
            std::string::npos);
  EXPECT_NE(help.output.find("Results are always arrays"), std::string::npos);
  EXPECT_NE(help.output.find("Encoding is declared as utf8 or base64"),
            std::string::npos);
}

TEST(ApplicationTest, RmqQueryHelpDocumentsJsonLinesSchema) {
  const Invocation help = Invoke({"rmq", "query", "--help"});

  EXPECT_EQ(help.exit_code, 0);
  EXPECT_TRUE(help.error.empty());
  EXPECT_NE(help.output.find("RMQ QUERY SCHEMA (JSONL)"), std::string::npos);
  EXPECT_NE(help.output.find("- \"ranges\" is required and non-empty."),
            std::string::npos);
  EXPECT_NE(help.output.find("- \"op\" is optional and defaults to "
                             "\"arg_min\"."),
            std::string::npos);
  EXPECT_NE(help.output.find("indices i such that left <= i < right"),
            std::string::npos);
  EXPECT_NE(help.output.find("0 <= left < right <= number"), std::string::npos);
  EXPECT_NE(help.output.find("of values."), std::string::npos);
  EXPECT_NE(help.output.find("\"arg_min\" returns the smallest minimizing "
                             "index; \"min\" returns its value"),
            std::string::npos);
  EXPECT_NE(help.output.find("\n\nExample:\n\n{\n"
                             "  \"id\": \"batch-1\",\n"
                             "  \"op\": \"min\",\n"
                             "  \"ranges\": [\n"
                             "    [0, 8],\n"
                             "    [8, 16]\n"
                             "  ]\n"
                             "}"),
            std::string::npos);
}

TEST(ApplicationTest, WaveletQueryHelpDocumentsJsonLinesSchema) {
  const Invocation help = Invoke({"wt", "query", "--help"});

  EXPECT_EQ(help.exit_code, 0);
  EXPECT_TRUE(help.error.empty());
  EXPECT_NE(help.output.find("WAVELET-TREE QUERY SCHEMA (JSONL)"),
            std::string::npos);
  EXPECT_NE(help.output.find("counts S in [0, E)"), std::string::npos);
  EXPECT_NE(help.output.find("one-based occurrence rank"), std::string::npos);
  EXPECT_NE(help.output.find("ranges list must be non-empty"),
            std::string::npos);
  EXPECT_NE(help.output.find("an individual range may be empty"),
            std::string::npos);
  EXPECT_NE(help.output.find("preserving range order"), std::string::npos);
  EXPECT_NE(help.output.find("makes ranges address records between"),
            std::string::npos);
  EXPECT_NE(help.output.find("a trailing separator does not create an extra "
                             "record"),
            std::string::npos);
  EXPECT_NE(help.output.find("exactly one Unicode code point"),
            std::string::npos);
  EXPECT_NE(help.output.find("--output-type controls segment results"),
            std::string::npos);
  EXPECT_NE(help.output.find("\n\nExample:\n\n{\n"
                             "  \"id\": \"prefix-a\",\n"
                             "  \"op\": \"segment\",\n"
                             "  \"separator\": \"\\n\",\n"
                             "  \"ranges\": [\n"
                             "    [0, 3],\n"
                             "    [3, 6]\n"
                             "  ]\n"
                             "}"),
            std::string::npos);
}

TEST(ApplicationTest, UsageErrorsReturnTwo) {
  const Invocation missing_command = Invoke({});
  EXPECT_EQ(missing_command.exit_code, 2);
  EXPECT_FALSE(missing_command.error.empty());

  const TemporaryFile bits("101");
  const Invocation missing_compare_implementation =
      Invoke({"rank-select", "compare", "--data", bits.path()}, "{}\n");
  EXPECT_EQ(missing_compare_implementation.exit_code, 2);

  const Invocation load_mode_without_index = Invoke(
      {"rank-select", "query", "--data", bits.path(), "--load-mode", "ram"},
      R"({"op":"rank1","end":3})"
      "\n");
  EXPECT_EQ(load_mode_without_index.exit_code, 2);
}

TEST(ApplicationTest, BufferedTextReadersHandleChunkBoundaries) {
  const TemporaryFile values(std::string(65535, ' ') + "-7 3");
  const Invocation rmq = Invoke({"rmq", "query", "--data", values.path()},
                                R"({"op":"min","ranges":[[0,2]]})"
                                "\n");
  ASSERT_EQ(rmq.exit_code, 0) << rmq.error;
  EXPECT_EQ(SingleJsonLine(rmq.output)["result"], Json::array({-7}));

  const TemporaryFile bits(std::string(65536, ' ') + "10");
  const Invocation rank =
      Invoke({"rank-select", "query", "--data", bits.path()},
             R"({"op":"rank1","end":2})"
             "\n");
  ASSERT_EQ(rank.exit_code, 0) << rank.error;
  EXPECT_EQ(SingleJsonLine(rank.output)["result"], 1);
}

TEST(RankSelectTest, ExecutesEveryQueryOperationAsJsonLines) {
  const TemporaryFile bits("10 10\n01");
  const std::string queries = R"({"id":"bit","op":"access","position":2})"
                              "\n"
                              R"({"op":"rank1","end":4})"
                              "\n"
                              R"({"op":"rank0","end":4})"
                              "\n"
                              R"({"op":"select1","rank":3})"
                              "\n"
                              R"({"op":"select0","rank":2})"
                              "\n";
  const Invocation invocation =
      Invoke({"rank-select", "query", "--data", bits.path()}, queries);

  ASSERT_EQ(invocation.exit_code, 0) << invocation.error;
  EXPECT_TRUE(invocation.error.empty());
  std::istringstream output(invocation.output);
  std::vector<Json> records;
  std::string line;
  while (std::getline(output, line)) {
    records.push_back(Json::parse(line));
  }
  ASSERT_EQ(records.size(), 5u);
  EXPECT_EQ(records[0]["id"], "bit");
  EXPECT_EQ(records[0]["result"], 1);
  EXPECT_EQ(records[1]["result"], 2);
  EXPECT_EQ(records[2]["result"], 2);
  EXPECT_EQ(records[3]["result"], 5);
  EXPECT_EQ(records[4]["result"], 3);
  EXPECT_EQ(records[4]["line"], 5);
}

TEST(RankSelectTest, SupportsTextOutput) {
  const TemporaryFile bits("10101");
  const Invocation invocation = Invoke(
      {"rank-select", "query", "--data", bits.path(), "--format", "text"},
      R"({"id":"answer","op":"rank1","end":5})"
      "\n");

  ASSERT_EQ(invocation.exit_code, 0) << invocation.error;
  EXPECT_EQ(invocation.output, R"("answer"	3)"
                               "\n");
}

TEST(RankSelectTest, InspectReportsLogicalAndAuxiliarySizes) {
  const TemporaryFile bits("101001");
  const Invocation invocation =
      Invoke({"rank-select", "inspect", "--data", bits.path(),
              "--select-support", "select1"});

  ASSERT_EQ(invocation.exit_code, 0) << invocation.error;
  const Json result = Json::parse(invocation.output);
  EXPECT_NE(invocation.output.find("\n  \""), std::string::npos);
  EXPECT_EQ(result["family"], "rank-select");
  EXPECT_EQ(result["implementation"], "rank-select-support");
  EXPECT_EQ(result["size"], 6);
  EXPECT_EQ(result["source_bytes"], 1);
  EXPECT_EQ(result["ones"], 3);
  EXPECT_EQ(result["zeros"], 3);
  EXPECT_EQ(result["select_support"], "select1");
  EXPECT_GT(result["auxiliary_bytes"].get<std::size_t>(), 0u);
}

TEST(RankSelectTest, CompareChecksTheNaiveOracle) {
  const TemporaryFile bits("101001");
  const std::string queries = R"({"op":"rank1","end":6})"
                              "\n"
                              R"({"op":"select0","rank":3})"
                              "\n";
  const Invocation invocation =
      Invoke({"rank-select", "compare", "--data", bits.path(),
              "--implementation", "rank-select-support"},
             queries);

  ASSERT_EQ(invocation.exit_code, 0) << invocation.error;
  const Json result = SingleJsonLine(invocation.output);
  EXPECT_EQ(result["status"], "match");
  EXPECT_EQ(result["queries"], 2);
  EXPECT_EQ(result["implementations"], Json::array({"rank-select-support"}));
}

TEST(RankSelectTest, RejectsInvalidDataAndQueries) {
  const TemporaryFile invalid_bits("100x01");
  const Invocation invalid_data =
      Invoke({"rank-select", "inspect", "--data", invalid_bits.path()});
  EXPECT_EQ(invalid_data.exit_code, 3);
  EXPECT_NE(invalid_data.error.find("invalid character"), std::string::npos);

  const TemporaryFile bits("101");
  const Invocation unknown_field =
      Invoke({"rank-select", "query", "--data", bits.path()},
             R"({"op":"rank1","end":2,"typo":1})"
             "\n");
  EXPECT_EQ(unknown_field.exit_code, 3);
  EXPECT_NE(unknown_field.error.find("unknown field 'typo'"),
            std::string::npos);

  const Invocation out_of_range =
      Invoke({"rank-select", "query", "--data", bits.path()},
             R"({"op":"access","position":3})"
             "\n");
  EXPECT_EQ(out_of_range.exit_code, 3);
  EXPECT_NE(out_of_range.error.find("outside [0, size)"), std::string::npos);

  const Invocation zero_select =
      Invoke({"rank-select", "query", "--data", bits.path()},
             R"({"op":"select1","rank":0})"
             "\n");
  EXPECT_EQ(zero_select.exit_code, 3);
  EXPECT_NE(zero_select.error.find("one-based"), std::string::npos);
}

TEST(RankSelectTest, EnforcesSelectedMetadataDirection) {
  const TemporaryFile bits("1010");
  const Invocation invocation =
      Invoke({"rank-select", "query", "--data", bits.path(), "--select-support",
              "select1"},
             R"({"op":"select0","rank":1})"
             "\n");
  EXPECT_EQ(invocation.exit_code, 3);
  EXPECT_NE(invocation.error.find("requires select0 support"),
            std::string::npos);
}

TEST(RankSelectTest, BuildsAndLoadsArtifactsInRamAndMmap) {
  const TemporaryFile bits("10 10\n01");
  const TemporaryFile artifact("");
  const Invocation build =
      Invoke({"rank-select", "build", "--data", bits.path(), "--output",
              artifact.path(), "--select-support", "both"});
  ASSERT_EQ(build.exit_code, 0) << build.error;
  EXPECT_TRUE(build.output.empty());
  EXPECT_TRUE(build.error.empty());
  EXPECT_GT(std::filesystem::file_size(artifact.path()), 0u);

  const std::string queries = R"({"op":"rank1","end":6})"
                              "\n"
                              R"({"op":"select0","rank":2})"
                              "\n";
  for (const std::string load_mode : {"ram", "mmap"}) {
    for (const std::string validation_mode : {"quick", "full"}) {
      const Invocation query =
          Invoke({"rank-select", "query", "--data", bits.path(), "--index",
                  artifact.path(), "--load-mode", load_mode,
                  "--validation-mode", validation_mode},
                 queries);
      ASSERT_EQ(query.exit_code, 0)
          << load_mode << '/' << validation_mode << ": " << query.error;
      std::istringstream output(query.output);
      std::string line;
      ASSERT_TRUE(std::getline(output, line));
      EXPECT_EQ(Json::parse(line)["result"], 3);
      ASSERT_TRUE(std::getline(output, line));
      EXPECT_EQ(Json::parse(line)["result"], 3);
    }
  }

  const Invocation construction_option_with_index =
      Invoke({"rank-select", "query", "--data", bits.path(), "--index",
              artifact.path(), "--select-support", "both"},
             queries);
  EXPECT_EQ(construction_option_with_index.exit_code, 2);
}

TEST(RankSelectTest, ValidatesArtifactSourceAndLoadConstraints) {
  const TemporaryFile bits("101001");
  const TemporaryFile different_bits("111001");
  const TemporaryFile longer_bits("1010010");
  const TemporaryFile artifact("");
  ASSERT_EQ(Invoke({"rank-select", "build", "--data", bits.path(), "--output",
                    artifact.path()})
                .exit_code,
            0);

  const std::string query = R"({"op":"rank1","end":6})"
                            "\n";
  const Invocation mismatched =
      Invoke({"rank-select", "query", "--data", different_bits.path(),
              "--index", artifact.path(), "--validation-mode", "full"},
             query);
  EXPECT_EQ(mismatched.exit_code, 3);
  EXPECT_NE(mismatched.error.find("invalid index artifact"), std::string::npos);

  const Invocation wrong_size =
      Invoke({"rank-select", "query", "--data", longer_bits.path(), "--index",
              artifact.path(), "--validation-mode", "quick"},
             R"({"op":"rank1","end":7})"
             "\n");
  EXPECT_EQ(wrong_size.exit_code, 3);
  EXPECT_NE(wrong_size.error.find("bit count does not match"),
            std::string::npos);

  const TemporaryFile query_file(query);
  const Invocation buffered_stdin =
      Invoke({"rank-select", "query", "--data", bits.path(), "--index", "-",
              "--queries", query_file.path(), "--load-mode", "ram"},
             ReadBinaryFile(artifact.path()));
  ASSERT_EQ(buffered_stdin.exit_code, 0) << buffered_stdin.error;
  EXPECT_EQ(SingleJsonLine(buffered_stdin.output)["result"], 3);

  const Invocation mapped_stdin =
      Invoke({"rank-select", "query", "--data", bits.path(), "--index", "-",
              "--queries", query_file.path(), "--load-mode", "mmap"});
  EXPECT_EQ(mapped_stdin.exit_code, 3);
  EXPECT_NE(mapped_stdin.error.find("requires a named --index file"),
            std::string::npos);

  const Invocation stdout_artifact =
      Invoke({"rank-select", "build", "--data", bits.path(), "--output", "-"});
  EXPECT_EQ(stdout_artifact.exit_code, 3);
  EXPECT_NE(stdout_artifact.error.find("seekable file"), std::string::npos);

  {
    std::ofstream append(artifact.path(), std::ios::binary | std::ios::app);
    append.put('\0');
    ASSERT_TRUE(append);
  }
  const Invocation trailing =
      Invoke({"rank-select", "query", "--data", bits.path(), "--index",
              artifact.path(), "--load-mode", "ram"},
             query);
  EXPECT_EQ(trailing.exit_code, 3);
  EXPECT_NE(trailing.error.find("trailing bytes"), std::string::npos);
}

TEST(RmqTest, EveryStableImplementationMatchesExpectedQueries) {
  const TemporaryFile values("7 2 2 -1 5");
  const std::vector<std::string> implementations = {
      "sparse-table",  "segment-tree",           "hybrid-btree",
      "cartesian-rmm", "cartesian-hybrid-btree", "cartesian-btree"};
  const std::string queries = R"({"id":7,"ranges":[[1,3],[0,5]]})"
                              "\n"
                              R"({"op":"min","ranges":[[0,5],[1,3]]})"
                              "\n";

  for (const std::string& implementation : implementations) {
    const Invocation invocation =
        Invoke({"rmq", "query", "--data", values.path(), "--implementation",
                implementation},
               queries);
    ASSERT_EQ(invocation.exit_code, 0)
        << implementation << ": " << invocation.error;
    std::istringstream output(invocation.output);
    std::string line;
    ASSERT_TRUE(std::getline(output, line));
    const Json positions = Json::parse(line);
    EXPECT_EQ(positions["id"], 7);
    EXPECT_EQ(positions["op"], "arg_min");
    EXPECT_EQ(positions["result"], Json::array({1, 3})) << implementation;
    ASSERT_TRUE(std::getline(output, line));
    const Json minima = Json::parse(line);
    EXPECT_EQ(minima["op"], "min");
    EXPECT_EQ(minima["result"], Json::array({-1, 2})) << implementation;
    EXPECT_FALSE(std::getline(output, line));
  }
}

TEST(RmqTest, BuildsAndLoadsArtifactsInRamAndMmap) {
  const TemporaryFile values("7 2 2 -1 5");
  const TemporaryFile artifact("");
  const Invocation build = Invoke(
      {"rmq", "build", "--data", values.path(), "--output", artifact.path()});
  ASSERT_EQ(build.exit_code, 0) << build.error;
  EXPECT_TRUE(build.output.empty());
  EXPECT_TRUE(build.error.empty());
  EXPECT_GT(std::filesystem::file_size(artifact.path()), 0u);

  const std::string queries = R"({"ranges":[[1,3],[0,5]]})"
                              "\n"
                              R"({"op":"min","ranges":[[0,5]]})"
                              "\n";
  for (const std::string load_mode : {"ram", "mmap"}) {
    for (const std::string validation_mode : {"quick", "full"}) {
      const Invocation query = Invoke(
          {"rmq", "query", "--data", values.path(), "--index", artifact.path(),
           "--load-mode", load_mode, "--validation-mode", validation_mode},
          queries);
      ASSERT_EQ(query.exit_code, 0)
          << load_mode << '/' << validation_mode << ": " << query.error;
      std::istringstream output(query.output);
      std::string line;
      ASSERT_TRUE(std::getline(output, line));
      EXPECT_EQ(Json::parse(line)["result"], Json::array({1, 3}));
      ASSERT_TRUE(std::getline(output, line));
      EXPECT_EQ(Json::parse(line)["result"], Json::array({-1}));
    }
  }
}

TEST(RmqTest, ValidatesArtifactSourceAndImplementation) {
  const TemporaryFile values("7 2 2 -1 5");
  const TemporaryFile different_values("1 2 3 4 5");
  const TemporaryFile artifact("");
  ASSERT_EQ(Invoke({"rmq", "build", "--data", values.path(), "--output",
                    artifact.path()})
                .exit_code,
            0);

  const std::string query = R"({"ranges":[[0,5]]})"
                            "\n";
  const Invocation mismatched =
      Invoke({"rmq", "query", "--data", different_values.path(), "--index",
              artifact.path(), "--validation-mode", "full"},
             query);
  EXPECT_EQ(mismatched.exit_code, 3);
  EXPECT_NE(mismatched.error.find("invalid index artifact"), std::string::npos);

  const Invocation unsupported =
      Invoke({"rmq", "query", "--data", values.path(), "--index",
              artifact.path(), "--implementation", "cartesian-btree"},
             query);
  EXPECT_EQ(unsupported.exit_code, 3);
  EXPECT_NE(unsupported.error.find("cartesian-hybrid-btree"),
            std::string::npos);
}

TEST(RmqTest, InspectsSerializedArchiveWithoutSourceData) {
  const TemporaryFile values("7 2 2 -1 5");
  const TemporaryFile artifact("");
  ASSERT_EQ(Invoke({"rmq", "build", "--data", values.path(), "--output",
                    artifact.path()})
                .exit_code,
            0);

  const Invocation invocation = Invoke({"rmq", "inspect", artifact.path()});

  ASSERT_EQ(invocation.exit_code, 0) << invocation.error;
  const Json result = Json::parse(invocation.output);
  EXPECT_NE(invocation.output.find("\n  \""), std::string::npos);
  EXPECT_EQ(result["family"], "rmq");
  EXPECT_EQ(result["implementation"], "cartesian-hybrid-btree");
  EXPECT_EQ(result["format_version"], 1);
  EXPECT_EQ(result["value_type"], "int64");
  EXPECT_EQ(result["size"], 5);
  EXPECT_EQ(result["source_bytes"], 40);
  EXPECT_EQ(result["archive_bytes"], ReadBinaryFile(artifact.path()).size());
  EXPECT_GT(result["auxiliary_bytes"].get<std::size_t>(), 0u);
  EXPECT_EQ(result["structurally_valid"], true);
  EXPECT_EQ(result["source_validated"], false);

  const Invocation text =
      Invoke({"rmq", "inspect", artifact.path(), "--format", "text"});
  ASSERT_EQ(text.exit_code, 0) << text.error;
  EXPECT_NE(text.output.find("family=rmq\n"), std::string::npos);
  EXPECT_NE(text.output.find("implementation=cartesian-hybrid-btree\n"),
            std::string::npos);
  EXPECT_NE(text.output.find("structurally_valid=true\n"), std::string::npos);
  EXPECT_NE(text.output.find("source_validated=false\n"), std::string::npos);
}

TEST(RmqTest, RejectsInvalidAndTrailingInspectionArchives) {
  const TemporaryFile invalid("not an RMQ archive");
  const Invocation invalid_result = Invoke({"rmq", "inspect", invalid.path()});
  EXPECT_EQ(invalid_result.exit_code, 3);
  EXPECT_NE(invalid_result.error.find("invalid index artifact"),
            std::string::npos);

  const TemporaryFile values("7 2 2 -1 5");
  const TemporaryFile artifact("");
  ASSERT_EQ(Invoke({"rmq", "build", "--data", values.path(), "--output",
                    artifact.path()})
                .exit_code,
            0);
  const TemporaryFile trailing(ReadBinaryFile(artifact.path()) + "x");
  const Invocation trailing_result =
      Invoke({"rmq", "inspect", trailing.path()});
  EXPECT_EQ(trailing_result.exit_code, 3);
  EXPECT_NE(trailing_result.error.find("trailing bytes"), std::string::npos);

  const Invocation legacy = Invoke({"rmq", "inspect", "--data", values.path()});
  EXPECT_EQ(legacy.exit_code, 2);
}

TEST(RmqTest, CompareAcceptsExplicitImplementationList) {
  const TemporaryFile values("5 4 4 -2 7 1");
  const std::string queries = R"({"ranges":[[1,3],[0,6]]})"
                              "\n"
                              "\n"
                              R"({"op":"min","ranges":[[0,6]]})"
                              "\n";
  const Invocation invocation =
      Invoke({"rmq", "compare", "--data", values.path(), "--implementation",
              "hybrid-btree", "--implementation", "cartesian-rmm",
              "--implementation", "cartesian-hybrid-btree"},
             queries);

  ASSERT_EQ(invocation.exit_code, 0) << invocation.error;
  const Json result = SingleJsonLine(invocation.output);
  EXPECT_EQ(result["status"], "match");
  EXPECT_EQ(result["queries"], 3);
  EXPECT_EQ(
      result["implementations"],
      Json::array({"hybrid-btree", "cartesian-rmm", "cartesian-hybrid-btree"}));
}

TEST(RmqTest, RejectsInvalidIntegersRangesAndDuplicateImplementations) {
  const TemporaryFile invalid_values("1 2 9223372036854775808");
  const Invocation invalid_integer = Invoke(
      {"rmq", "query", "--data", invalid_values.path()}, R"({"ranges":[[0,1]]})"
                                                         "\n");
  EXPECT_EQ(invalid_integer.exit_code, 3);
  EXPECT_NE(invalid_integer.error.find("invalid signed 64-bit integer"),
            std::string::npos);

  const TemporaryFile values("1 2 3");
  const Invocation invalid_range =
      Invoke({"rmq", "query", "--data", values.path()}, R"({"ranges":[[2,2]]})"
                                                        "\n");
  EXPECT_EQ(invalid_range.exit_code, 3);
  EXPECT_NE(invalid_range.error.find("query line 1 range [2, 2) must satisfy "
                                     "0 <= left < right <= 3"),
            std::string::npos);

  const Invocation duplicate =
      Invoke({"rmq", "compare", "--data", values.path(), "--implementation",
              "hybrid-btree", "--implementation", "hybrid-btree"},
             R"({"ranges":[[0,3]]})"
             "\n");
  EXPECT_EQ(duplicate.exit_code, 3);
  EXPECT_NE(duplicate.error.find("more than once"), std::string::npos);
}

TEST(RmqTest, RejectsInvalidBatchSchemaAndLegacyOperation) {
  const TemporaryFile values("1 2 3");

  const Invocation empty_ranges =
      Invoke({"rmq", "query", "--data", values.path()}, R"({"ranges":[]})"
                                                        "\n");
  EXPECT_EQ(empty_ranges.exit_code, 3);
  EXPECT_NE(empty_ranges.error.find("must not be empty"), std::string::npos);

  const Invocation malformed_range = Invoke(
      {"rmq", "query", "--data", values.path()}, R"({"ranges":[[0,2,3]]})"
                                                 "\n");
  EXPECT_EQ(malformed_range.exit_code, 3);
  EXPECT_NE(malformed_range.error.find("two-element array"), std::string::npos);

  const Invocation non_integer_bound = Invoke(
      {"rmq", "query", "--data", values.path()}, R"({"ranges":[[0,"2"]]})"
                                                 "\n");
  EXPECT_EQ(non_integer_bound.exit_code, 3);
  EXPECT_NE(non_integer_bound.error.find("ranges[0][1]"), std::string::npos);

  const Invocation legacy_operation =
      Invoke({"rmq", "query", "--data", values.path()},
             R"({"op":"range_min","ranges":[[0,3]]})"
             "\n");
  EXPECT_EQ(legacy_operation.exit_code, 3);
  EXPECT_NE(legacy_operation.error.find("unsupported RMQ operation"),
            std::string::npos);

  const Invocation legacy_bounds = Invoke(
      {"rmq", "query", "--data", values.path()}, R"({"left":0,"right":3})"
                                                 "\n");
  EXPECT_EQ(legacy_bounds.exit_code, 3);
  EXPECT_NE(legacy_bounds.error.find("unknown field 'left'"),
            std::string::npos);
}

TEST(WaveletTreeTest, ExecutesEveryOperationForUtf8AndBothBuildTypes) {
  const TemporaryFile text(
      "a\xc3\xa9"
      " a");
  const std::string queries = R"({"id":"r","op":"rank","symbol":"a","end":4})"
                              "\n"
                              R"({"op":"rank","symbol":"\u00e9","end":4})"
                              "\n"
                              R"({"op":"select","symbol":"a","rank":2})"
                              "\n"
                              R"({"op":"segment","ranges":[[1,3],[2,2],[0,1]]})"
                              "\n";

  for (const std::string build_type : {"standard", "huffman"}) {
    const Invocation invocation = Invoke(
        {"wt", "query", "--data", text.path(), "--build-type", build_type},
        queries);
    ASSERT_EQ(invocation.exit_code, 0)
        << build_type << ": " << invocation.error;
    std::istringstream output(invocation.output);
    std::string line;
    ASSERT_TRUE(std::getline(output, line));
    const Json rank = Json::parse(line);
    EXPECT_EQ(rank["id"], "r");
    EXPECT_EQ(rank["result"], 2);
    ASSERT_TRUE(std::getline(output, line));
    EXPECT_EQ(Json::parse(line)["result"], 1);
    ASSERT_TRUE(std::getline(output, line));
    EXPECT_EQ(Json::parse(line)["result"], 3);
    ASSERT_TRUE(std::getline(output, line));
    EXPECT_EQ(Json::parse(line)["result"],
              Json::array({Json::array({233, 32}), Json::array({}),
                           Json::array({97})}));
    EXPECT_FALSE(std::getline(output, line));
  }

  const Invocation utf8_segment =
      Invoke({"wt", "query", "--data", text.path(), "--output-type", "utf8"},
             R"({"op":"segment","ranges":[[1,3],[0,1]]})"
             "\n");
  ASSERT_EQ(utf8_segment.exit_code, 0) << utf8_segment.error;
  EXPECT_EQ(SingleJsonLine(utf8_segment.output)["result"],
            Json::array({"é ", "a"}));
}

TEST(WaveletTreeTest, SegmentsSeparatorDelimitedRecords) {
  const TemporaryFile text("zero\none\n\ntwo");
  const std::string query =
      R"({"op":"segment","separator":"\n","ranges":[[0,2],[2,3],[3,4],[4,4]]})"
      "\n";

  for (const std::string build_type : {"standard", "huffman"}) {
    const Invocation invocation =
        Invoke({"wt", "query", "--data", text.path(), "--build-type",
                build_type, "--output-type", "utf8"},
               query);
    ASSERT_EQ(invocation.exit_code, 0)
        << build_type << ": " << invocation.error;
    EXPECT_EQ(SingleJsonLine(invocation.output)["result"],
              Json::array({"zero\none\n", "\n", "two", ""}));
  }
}

TEST(WaveletTreeTest, SupportsBytesIntegersAndAutomaticAlphabet) {
  const TemporaryFile bytes(std::string("\0\xff\n", 3));
  const Invocation byte_query = Invoke({"wavelet-tree", "query", "--data",
                                        bytes.path(), "--input-type", "bytes"},
                                       R"({"op":"segment","ranges":[[0,3]]})"
                                       "\n");
  ASSERT_EQ(byte_query.exit_code, 0) << byte_query.error;
  EXPECT_EQ(SingleJsonLine(byte_query.output)["result"],
            Json::array({Json::array({0, 255, 10})}));

  const TemporaryFile integers("0 7\n3 7");
  const Invocation integer_query =
      Invoke({"wt", "query", "--data", integers.path(), "--input-type",
              "integers", "--alphabet-size", "8"},
             R"({"op":"rank","symbol":7,"end":4})"
             "\n");
  ASSERT_EQ(integer_query.exit_code, 0) << integer_query.error;
  EXPECT_EQ(SingleJsonLine(integer_query.output)["result"], 2);

  const TemporaryFile zeroes("0 0 0");
  for (const std::string build_type : {"standard", "huffman"}) {
    const Invocation zero_segment =
        Invoke({"wt", "query", "--data", zeroes.path(), "--input-type",
                "integers", "--build-type", build_type},
               R"({"op":"segment","ranges":[[0,3]]})"
               "\n");
    ASSERT_EQ(zero_segment.exit_code, 0)
        << build_type << ": " << zero_segment.error;
    EXPECT_EQ(SingleJsonLine(zero_segment.output)["result"],
              Json::array({Json::array({0, 0, 0})}));

    const Invocation zero_records =
        Invoke({"wt", "query", "--data", zeroes.path(), "--input-type",
                "integers", "--build-type", build_type},
               R"({"op":"segment","separator":0,"ranges":[[0,2],[2,3]]})"
               "\n");
    ASSERT_EQ(zero_records.exit_code, 0)
        << build_type << ": " << zero_records.error;
    EXPECT_EQ(SingleJsonLine(zero_records.output)["result"],
              Json::array({Json::array({0, 0}), Json::array({0})}));
  }

  const TemporaryFile empty("");
  const Invocation empty_segment =
      Invoke({"wt", "query", "--data", empty.path()},
             R"({"op":"segment","ranges":[[0,0]]})"
             "\n");
  ASSERT_EQ(empty_segment.exit_code, 0) << empty_segment.error;
  EXPECT_EQ(SingleJsonLine(empty_segment.output)["result"],
            Json::array({Json::array({})}));

  const Invocation empty_records =
      Invoke({"wt", "query", "--data", empty.path()},
             R"({"op":"segment","separator":"\n","ranges":[[0,0]]})"
             "\n");
  ASSERT_EQ(empty_records.exit_code, 0) << empty_records.error;
  EXPECT_EQ(SingleJsonLine(empty_records.output)["result"],
            Json::array({Json::array({})}));
}

TEST(WaveletTreeTest, BuildsLoadsAndInspectsSelfContainedArtifacts) {
  const TemporaryFile values("2 1 2 0");
  const TemporaryFile artifact("");
  const std::string queries =
      R"({"op":"rank","symbol":2,"end":4})"
      "\n"
      R"({"op":"segment","ranges":[[1,4]]})"
      "\n"
      R"({"op":"segment","separator":2,"ranges":[[0,2]]})"
      "\n";

  for (const std::string build_type : {"standard", "huffman"}) {
    const Invocation build = Invoke({"wt", "build", "--data", values.path(),
                                     "--input-type", "integers", "--build-type",
                                     build_type, "--output", artifact.path()});
    ASSERT_EQ(build.exit_code, 0) << build_type << ": " << build.error;
    EXPECT_TRUE(build.output.empty());
    EXPECT_TRUE(build.error.empty());

    for (const std::string load_mode : {"ram", "mmap"}) {
      for (const std::string validation_mode : {"quick", "full"}) {
        const Invocation query = Invoke(
            {"wavelet-tree", "query", "--index", artifact.path(), "--load-mode",
             load_mode, "--validation-mode", validation_mode},
            queries);
        ASSERT_EQ(query.exit_code, 0) << build_type << '/' << load_mode << '/'
                                      << validation_mode << ": " << query.error;
        std::istringstream output(query.output);
        std::string line;
        ASSERT_TRUE(std::getline(output, line));
        EXPECT_EQ(Json::parse(line)["result"], 2);
        ASSERT_TRUE(std::getline(output, line));
        EXPECT_EQ(Json::parse(line)["result"],
                  Json::array({Json::array({1, 2, 0})}));
        ASSERT_TRUE(std::getline(output, line));
        EXPECT_EQ(Json::parse(line)["result"],
                  Json::array({Json::array({2, 1, 2})}));
        EXPECT_FALSE(std::getline(output, line));
      }
    }
  }

  const Invocation inspect = Invoke({"wt", "inspect", artifact.path()});
  ASSERT_EQ(inspect.exit_code, 0) << inspect.error;
  const Json inspection = Json::parse(inspect.output);
  EXPECT_NE(inspect.output.find("\n  \""), std::string::npos);
  EXPECT_EQ(inspection["family"], "wavelet-tree");
  EXPECT_EQ(inspection["implementation"], "wavelet-tree-index");
  EXPECT_EQ(inspection["size"], 4);
  EXPECT_EQ(inspection["archive_bytes"],
            ReadBinaryFile(artifact.path()).size());
  EXPECT_EQ(inspection["structurally_valid"], true);

  const Invocation inspect_text =
      Invoke({"wavelet-tree", "inspect", artifact.path(), "--format", "text"});
  ASSERT_EQ(inspect_text.exit_code, 0) << inspect_text.error;
  EXPECT_NE(inspect_text.output.find("family=wavelet-tree\n"),
            std::string::npos);
  EXPECT_NE(inspect_text.output.find("structurally_valid=true\n"),
            std::string::npos);

  const TemporaryFile text("banana");
  ASSERT_EQ(Invoke({"wt", "build", "--data", text.path(), "--output",
                    artifact.path()})
                .exit_code,
            0);
  const Invocation utf8_segment = Invoke(
      {"wt", "query", "--index", artifact.path(), "--output-type", "utf8"},
      R"({"op":"segment","ranges":[[1,4]]})"
      "\n");
  ASSERT_EQ(utf8_segment.exit_code, 0) << utf8_segment.error;
  EXPECT_EQ(SingleJsonLine(utf8_segment.output)["result"],
            Json::array({"ana"}));
}

TEST(WaveletTreeTest, BuildsSingleSymbolArtifactsFromReplayableStdin) {
  const TemporaryFile artifact("");
  const std::string query = R"({"op":"segment","ranges":[[0,3]]})"
                            "\n";

  for (const std::string build_type : {"standard", "huffman"}) {
    const Invocation build =
        Invoke({"wt", "build", "--data", "-", "--input-type", "integers",
                "--build-type", build_type, "--output", artifact.path()},
               "0 0 0");
    ASSERT_EQ(build.exit_code, 0) << build_type << ": " << build.error;

    const Invocation result =
        Invoke({"wt", "query", "--index", artifact.path()}, query);
    ASSERT_EQ(result.exit_code, 0) << build_type << ": " << result.error;
    EXPECT_EQ(SingleJsonLine(result.output)["result"],
              Json::array({Json::array({0, 0, 0})}));
  }
}

TEST(WaveletTreeTest, SupportsBufferedArtifactsAndRejectsInvalidArchives) {
  const TemporaryFile values("1 0 1");
  const TemporaryFile artifact("");
  ASSERT_EQ(Invoke({"wt", "build", "--data", values.path(), "--input-type",
                    "integers", "--output", artifact.path()})
                .exit_code,
            0);
  const TemporaryFile queries(R"({"op":"select","symbol":1,"rank":2})"
                              "\n");
  const Invocation buffered =
      Invoke({"wt", "query", "--index", "-", "--load-mode", "ram", "--queries",
              queries.path()},
             ReadBinaryFile(artifact.path()));
  ASSERT_EQ(buffered.exit_code, 0) << buffered.error;
  EXPECT_EQ(SingleJsonLine(buffered.output)["result"], 2);

  const Invocation mapped =
      Invoke({"wt", "query", "--index", "-", "--load-mode", "mmap", "--queries",
              queries.path()});
  EXPECT_EQ(mapped.exit_code, 3);
  EXPECT_NE(mapped.error.find("requires a named --index file"),
            std::string::npos);

  const TemporaryFile trailing(ReadBinaryFile(artifact.path()) + "x");
  const Invocation trailing_inspect =
      Invoke({"wt", "inspect", trailing.path()});
  EXPECT_EQ(trailing_inspect.exit_code, 3);
  EXPECT_NE(trailing_inspect.error.find("trailing bytes"), std::string::npos);

  const TemporaryFile invalid("not a wavelet tree");
  const Invocation invalid_inspect =
      Invoke({"wavelet-tree", "inspect", invalid.path()});
  EXPECT_EQ(invalid_inspect.exit_code, 3);
  EXPECT_NE(invalid_inspect.error.find("invalid index artifact"),
            std::string::npos);
}

TEST(WaveletTreeTest, CompareChecksBothBuildTypes) {
  const TemporaryFile values("3 1 3 2 1");
  const std::string queries =
      R"({"op":"rank","symbol":1,"end":5})"
      "\n"
      R"({"op":"select","symbol":3,"rank":2})"
      "\n"
      R"({"op":"segment","separator":1,"ranges":[[0,1],[1,2]]})"
      "\n";
  const Invocation invocation = Invoke(
      {"wt", "compare", "--data", values.path(), "--input-type", "integers",
       "--build-type", "standard", "--build-type", "huffman"},
      queries);

  ASSERT_EQ(invocation.exit_code, 0) << invocation.error;
  const Json result = SingleJsonLine(invocation.output);
  EXPECT_EQ(result["status"], "match");
  EXPECT_EQ(result["queries"], 4);
  EXPECT_EQ(result["build_types"], Json::array({"standard", "huffman"}));
}

TEST(WaveletTreeTest, RejectsInvalidInputQueriesAndOptionCombinations) {
  const TemporaryFile invalid_utf8(std::string("\xc0\xaf", 2));
  const Invocation utf8 = Invoke({"wt", "query", "--data", invalid_utf8.path()},
                                 R"({"op":"segment","ranges":[[0,0]]})"
                                 "\n");
  EXPECT_EQ(utf8.exit_code, 3);
  EXPECT_NE(utf8.error.find("byte offset 0"), std::string::npos);

  const TemporaryFile truncated_utf8(std::string(65535, 'a') + "\xc3");
  const Invocation truncated =
      Invoke({"wt", "query", "--data", truncated_utf8.path()},
             R"({"op":"rank","symbol":97,"end":0})"
             "\n");
  EXPECT_EQ(truncated.exit_code, 3);
  EXPECT_NE(truncated.error.find("byte offset 65535: truncated"),
            std::string::npos);

  const TemporaryFile too_large("0 8");
  const Invocation alphabet =
      Invoke({"wt", "query", "--data", too_large.path(), "--input-type",
              "integers", "--alphabet-size", "8"},
             R"({"op":"rank","symbol":0,"end":0})"
             "\n");
  EXPECT_EQ(alphabet.exit_code, 3);
  EXPECT_NE(alphabet.error.find("symbol 8 at position 1"), std::string::npos);

  const TemporaryFile max_symbol("18446744073709551615");
  const Invocation inference = Invoke(
      {"wt", "query", "--data", max_symbol.path(), "--input-type", "integers"},
      R"({"op":"rank","symbol":0,"end":0})"
      "\n");
  EXPECT_EQ(inference.exit_code, 3);
  EXPECT_NE(inference.error.find("cannot infer alphabet size"),
            std::string::npos);

  const TemporaryFile values("1 2 1");
  const Invocation invalid_select = Invoke(
      {"wt", "query", "--data", values.path(), "--input-type", "integers"},
      R"({"op":"select","symbol":2,"rank":2})"
      "\n");
  EXPECT_EQ(invalid_select.exit_code, 3);
  EXPECT_NE(invalid_select.error.find("occurrence count 1"), std::string::npos);

  const Invocation zero_select = Invoke(
      {"wt", "query", "--data", values.path(), "--input-type", "integers"},
      R"({"op":"select","symbol":1,"rank":0})"
      "\n");
  EXPECT_EQ(zero_select.exit_code, 3);
  EXPECT_NE(zero_select.error.find("one-based"), std::string::npos);

  const Invocation unknown_field = Invoke(
      {"wt", "query", "--data", values.path(), "--input-type", "integers"},
      R"({"op":"rank","symbol":1,"end":3,"typo":0})"
      "\n");
  EXPECT_EQ(unknown_field.exit_code, 3);
  EXPECT_NE(unknown_field.error.find("unknown field 'typo'"),
            std::string::npos);

  for (const std::string invalid_symbol : {R"("")", R"("ab")"}) {
    const Invocation symbol = Invoke(
        {"wt", "query", "--data", values.path(), "--input-type", "integers"},
        "{\"op\":\"rank\",\"symbol\":" + invalid_symbol + ",\"end\":3}\n");
    EXPECT_EQ(symbol.exit_code, 3);
    EXPECT_NE(symbol.error.find("exactly one Unicode code point"),
              std::string::npos);
  }

  const TemporaryFile surrogate("55296");
  const Invocation invalid_utf8_output =
      Invoke({"wt", "query", "--data", surrogate.path(), "--input-type",
              "integers", "--output-type", "utf8"},
             R"({"op":"segment","ranges":[[0,1]]})"
             "\n");
  EXPECT_EQ(invalid_utf8_output.exit_code, 3);
  EXPECT_NE(invalid_utf8_output.error.find("not a Unicode scalar value"),
            std::string::npos);

  const Invocation invalid_segment = Invoke(
      {"wt", "query", "--data", values.path(), "--input-type", "integers"},
      R"({"op":"segment","ranges":[[3,2]]})"
      "\n");
  EXPECT_EQ(invalid_segment.exit_code, 3);
  EXPECT_NE(invalid_segment.error.find("segment range [3, 2)"),
            std::string::npos);

  const Invocation invalid_record_range = Invoke(
      {"wt", "query", "--data", values.path(), "--input-type", "integers"},
      R"({"op":"segment","separator":1,"ranges":[[0,3]]})"
      "\n");
  EXPECT_EQ(invalid_record_range.exit_code, 3);
  EXPECT_NE(invalid_record_range.error.find("record count 2"),
            std::string::npos);

  const Invocation invalid_separator = Invoke(
      {"wt", "query", "--data", values.path(), "--input-type", "integers"},
      R"({"op":"segment","separator":"ab","ranges":[[0,1]]})"
      "\n");
  EXPECT_EQ(invalid_separator.exit_code, 3);
  EXPECT_NE(invalid_separator.error.find("field 'separator'"),
            std::string::npos);

  const Invocation separator_on_rank = Invoke(
      {"wt", "query", "--data", values.path(), "--input-type", "integers"},
      R"({"op":"rank","symbol":1,"end":3,"separator":1})"
      "\n");
  EXPECT_EQ(separator_on_rank.exit_code, 3);
  EXPECT_NE(separator_on_rank.error.find("unknown field 'separator'"),
            std::string::npos);

  const Invocation empty_ranges = Invoke(
      {"wt", "query", "--data", values.path(), "--input-type", "integers"},
      R"({"op":"segment","ranges":[]})"
      "\n");
  EXPECT_EQ(empty_ranges.exit_code, 3);
  EXPECT_NE(empty_ranges.error.find("field 'ranges' must not be empty"),
            std::string::npos);

  const Invocation malformed_range = Invoke(
      {"wt", "query", "--data", values.path(), "--input-type", "integers"},
      R"({"op":"segment","ranges":[[0,1,2]]})"
      "\n");
  EXPECT_EQ(malformed_range.exit_code, 3);
  EXPECT_NE(malformed_range.error.find("field 'ranges[0]' must be a "
                                       "two-element array"),
            std::string::npos);

  const Invocation legacy_bounds = Invoke(
      {"wt", "query", "--data", values.path(), "--input-type", "integers"},
      R"({"op":"segment","left":0,"right":1})"
      "\n");
  EXPECT_EQ(legacy_bounds.exit_code, 3);
  EXPECT_NE(legacy_bounds.error.find("unknown field 'left'"),
            std::string::npos);

  const Invocation no_source = Invoke({"wt", "query"}, "{}\n");
  EXPECT_EQ(no_source.exit_code, 2);

  const TemporaryFile artifact("");
  ASSERT_EQ(Invoke({"wt", "build", "--data", values.path(), "--input-type",
                    "integers", "--output", artifact.path()})
                .exit_code,
            0);
  const Invocation construction_with_index = Invoke(
      {"wt", "query", "--index", artifact.path(), "--input-type", "bytes"},
      R"({"op":"rank","symbol":1,"end":3})"
      "\n");
  EXPECT_EQ(construction_with_index.exit_code, 2);

  const Invocation duplicate = Invoke(
      {"wt", "compare", "--data", values.path(), "--input-type", "integers",
       "--build-type", "standard", "--build-type", "standard"},
      R"({"op":"rank","symbol":1,"end":3})"
      "\n");
  EXPECT_EQ(duplicate.exit_code, 3);
  EXPECT_NE(duplicate.error.find("more than once"), std::string::npos);
}

TEST(FileArchiveTest, BuildsQueriesAndInspectsRepositoryArchive) {
  const TemporaryDirectory root;
  root.Write("src/main.cpp", "zero\none\n\ntwo");
  root.Write("assets/data.bin", std::string("\0\xff\n", 3));
  root.Symlink("src/main.cpp", "current");
  const TemporaryFile manifest("src/main.cpp\nassets/data.bin\ncurrent\n");
  const TemporaryFile artifact("");

  const Invocation build =
      Invoke({"archive", "build", "--root", root.path(), "--files",
              manifest.path(), "--output", artifact.path()});
  ASSERT_EQ(build.exit_code, 0) << build.error;
  EXPECT_TRUE(build.output.empty());

  const std::string queries =
      R"({"id":"full","op":"extract","path":"src/main.cpp"})"
      "\n"
      R"({"op":"extract","path":"src/main.cpp","ranges":[[1,3],[1,1],[4,4]]})"
      "\n"
      R"({"op":"extract","path":"assets/data.bin"})"
      "\n"
      R"({"op":"extract","path":"current"})"
      "\n";
  for (const std::string load_mode : {"ram", "mmap"}) {
    for (const std::string validation_mode : {"quick", "full"}) {
      const Invocation query =
          Invoke({"archive", "query", "--index", artifact.path(), "--load-mode",
                  load_mode, "--validation-mode", validation_mode},
                 queries);
      ASSERT_EQ(query.exit_code, 0)
          << load_mode << '/' << validation_mode << ": " << query.error;
      std::istringstream output(query.output);
      std::string line;
      ASSERT_TRUE(std::getline(output, line));
      const Json full = Json::parse(line);
      EXPECT_EQ(full["id"], "full");
      EXPECT_EQ(full["encoding"], "utf8");
      EXPECT_EQ(full["type"], "regular");
      EXPECT_EQ(full["result"], Json::array({"zero\none\n\ntwo"}));
      ASSERT_TRUE(std::getline(output, line));
      EXPECT_EQ(Json::parse(line)["result"], Json::array({"one\n\n", "", ""}));
      ASSERT_TRUE(std::getline(output, line));
      const Json binary = Json::parse(line);
      EXPECT_EQ(binary["encoding"], "base64");
      EXPECT_EQ(binary["result"], Json::array({"AP8K"}));
      ASSERT_TRUE(std::getline(output, line));
      const Json symlink = Json::parse(line);
      EXPECT_EQ(symlink["type"], "symlink");
      EXPECT_EQ(symlink["result"], Json::array({"src/main.cpp"}));
      EXPECT_FALSE(std::getline(output, line));
    }
  }

  const Invocation inspect = Invoke({"archive", "inspect", artifact.path()});
  ASSERT_EQ(inspect.exit_code, 0) << inspect.error;
  const Json inspection = Json::parse(inspect.output);
  EXPECT_NE(inspect.output.find("\n  \""), std::string::npos);
  EXPECT_EQ(inspection["family"], "archive");
  EXPECT_EQ(inspection["format_version"], 1);
  EXPECT_EQ(inspection["build_type"], "huffman");
  EXPECT_EQ(inspection["files"], 3);
  EXPECT_EQ(inspection["regular_files"], 2);
  EXPECT_EQ(inspection["text_files"], 1);
  EXPECT_EQ(inspection["binary_files"], 1);
  EXPECT_EQ(inspection["symlinks"], 1);
  EXPECT_EQ(inspection["logical_bytes"], 28);
  EXPECT_EQ(inspection["structurally_valid"], true);
  EXPECT_EQ(inspection["archive_bytes"],
            ReadBinaryFile(artifact.path()).size());
}

TEST(FileArchiveTest, SupportsNulManifestAndBufferedArchive) {
  const TemporaryDirectory root;
  root.Write("one", "first\n");
  root.Write("two", "second\n");
  const TemporaryFile manifest(std::string("two\0one\0", 8));
  const TemporaryFile artifact("");
  ASSERT_EQ(Invoke({"archive", "build", "--root", root.path(), "--files",
                    manifest.path(), "--files-format", "nul", "--build-type",
                    "standard", "--output", artifact.path()})
                .exit_code,
            0);
  const TemporaryFile queries(
      R"({"op":"extract","path":"one","ranges":[[0,1]]})"
      "\n");
  const Invocation query =
      Invoke({"archive", "query", "--index", "-", "--load-mode", "ram",
              "--queries", queries.path()},
             ReadBinaryFile(artifact.path()));
  ASSERT_EQ(query.exit_code, 0) << query.error;
  EXPECT_EQ(SingleJsonLine(query.output)["result"], Json::array({"first\n"}));

  const Invocation mmap_stdin =
      Invoke({"archive", "query", "--index", "-", "--load-mode", "mmap",
              "--queries", queries.path()});
  EXPECT_EQ(mmap_stdin.exit_code, 3);
  EXPECT_NE(mmap_stdin.error.find("requires a named --index file"),
            std::string::npos);
}

TEST(FileArchiveTest, RejectsInvalidManifestsEntriesAndQueries) {
  const TemporaryDirectory root;
  root.Write("text", "a\nb\n");
  root.Write("binary", std::string("\0", 1));
  root.Write("real/nested", "contents");
  root.Symlink("text", "link");
  root.Symlink("real", "alias");
  const TemporaryFile artifact("");
  ASSERT_EQ(Invoke({"archive", "build", "--root", root.path(), "--output",
                    artifact.path()},
                   "text\nbinary\nlink\n")
                .exit_code,
            0);

  const Invocation missing =
      Invoke({"archive", "query", "--index", artifact.path()},
             R"({"op":"extract","path":"missing"})"
             "\n");
  EXPECT_EQ(missing.exit_code, 3);
  EXPECT_NE(missing.error.find("archive path 'missing' was not found"),
            std::string::npos);

  const Invocation out_of_range =
      Invoke({"archive", "query", "--index", artifact.path()},
             R"({"op":"extract","path":"text","ranges":[[1,3]]})"
             "\n");
  EXPECT_EQ(out_of_range.exit_code, 3);
  EXPECT_NE(out_of_range.error.find("range [1, 3) must satisfy 0 <= left <= "
                                    "right <= line count 2 for 'text'"),
            std::string::npos);

  const Invocation binary_range =
      Invoke({"archive", "query", "--index", artifact.path()},
             R"({"op":"extract","path":"binary","ranges":[[0,0]]})"
             "\n");
  EXPECT_EQ(binary_range.exit_code, 3);
  EXPECT_NE(binary_range.error.find("'binary' is binary"), std::string::npos);

  const Invocation symlink_range =
      Invoke({"archive", "query", "--index", artifact.path()},
             R"({"op":"extract","path":"link","ranges":[[0,0]]})"
             "\n");
  EXPECT_EQ(symlink_range.exit_code, 3);
  EXPECT_NE(symlink_range.error.find("'link' is a symlink"), std::string::npos);

  const Invocation traversal = Invoke(
      {"archive", "build", "--root", root.path(), "--output", artifact.path()},
      "../outside\n");
  EXPECT_EQ(traversal.exit_code, 3);
  EXPECT_NE(traversal.error.find("must not contain '..'"), std::string::npos);

  const Invocation duplicate = Invoke(
      {"archive", "build", "--root", root.path(), "--output", artifact.path()},
      "text\n./text\n");
  EXPECT_EQ(duplicate.exit_code, 3);
  EXPECT_NE(duplicate.error.find("specified more than once"),
            std::string::npos);

  const Invocation symlinked_parent = Invoke(
      {"archive", "build", "--root", root.path(), "--output", artifact.path()},
      "alias/nested\n");
  EXPECT_EQ(symlinked_parent.exit_code, 3);
  EXPECT_NE(symlinked_parent.error.find("symlinked parent component"),
            std::string::npos);

  const Invocation missing_nul =
      Invoke({"archive", "build", "--root", root.path(), "--files-format",
              "nul", "--output", artifact.path()},
             "text");
  EXPECT_EQ(missing_nul.exit_code, 3);
  EXPECT_NE(missing_nul.error.find("must end with NUL"), std::string::npos);
}

TEST(ApplicationTest, RejectsTwoStandardInputConsumers) {
  const Invocation invocation =
      Invoke({"rmq", "query", "--data", "-", "--queries", "-"}, "1 2 3");
  EXPECT_EQ(invocation.exit_code, 3);
  EXPECT_NE(invocation.error.find("cannot both read from standard input"),
            std::string::npos);
}

TEST(ApplicationTest, StopsAtFirstMalformedQueryAfterStreamingPriorResults) {
  const TemporaryFile values("3 1 2");
  const std::string queries = R"({"ranges":[[0,3]]})"
                              "\n"
                              R"({"ranges":[[0,3]])"
                              "\n"
                              R"({"ranges":[[0,2]]})"
                              "\n";
  const Invocation invocation =
      Invoke({"rmq", "query", "--data", values.path()}, queries);

  EXPECT_EQ(invocation.exit_code, 3);
  std::istringstream output(invocation.output);
  std::string line;
  ASSERT_TRUE(std::getline(output, line));
  EXPECT_EQ(Json::parse(line)["result"], Json::array({1}));
  EXPECT_FALSE(std::getline(output, line));
  EXPECT_NE(invocation.error.find("query line 2"), std::string::npos);
}

TEST(TreeCommands, ComposesMappingsAndQueriesOrderedPaths) {
  TemporaryDirectory dir;
  const auto tree = dir.path() + "/tree.px";
  const auto perm = dir.path() + "/tree.perm.px";
  ASSERT_EQ(Invoke({"tree", "convert", "-", "--to", "fc", "-o", tree},
                   R"({"parents":[3,3,0]})")
                .exit_code,
            0);
  for (const auto& mode : {"ram", "mmap"}) {
    const auto result = Invoke(
        {"tree", "query", tree, "--permutation", perm, "--load-mode", mode},
        "{\"op\":\"path\",\"from\":2,\"to\":1}\n");
    EXPECT_EQ(result.exit_code, 0) << result.error;
    EXPECT_EQ(result.output, "{\"result\":[2,0,3,1]}\n");
    const auto inspection =
        Invoke({"tree", "inspect", perm, "--load-mode", mode});
    ASSERT_EQ(inspection.exit_code, 0);
    EXPECT_EQ(Json::parse(inspection.output)["signature"], "PXPERMUT");
  }
  const auto failed = Invoke({"tree", "convert", "-", "--to", "bp", "-o", tree},
                             R"({"edges":[],"edges":[]})");
  EXPECT_EQ(failed.exit_code, 3);
  EXPECT_EQ(Json::parse(Invoke({"tree", "inspect", tree}).output)["signature"],
            "PXFCTREE");
}

}  // namespace
