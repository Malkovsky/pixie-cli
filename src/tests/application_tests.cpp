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
  EXPECT_TRUE(help.error.empty());

  const Invocation version = Invoke({"--version"});
  EXPECT_EQ(version.exit_code, 0);
  EXPECT_NE(version.output.find("pixie 0.1.0"), std::string::npos);
  EXPECT_NE(version.output.find("6683da755a027d16eab37b8bc1dc75746567b81d"),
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

}  // namespace
