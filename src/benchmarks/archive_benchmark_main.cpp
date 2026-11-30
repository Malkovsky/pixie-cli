#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "archive_read_benchmark.h"
#include "zstd_random_access_archive.h"

namespace {

namespace fs = std::filesystem;
using pixie_cli::benchmarks::WriteStatisticsJson;
using pixie_cli::benchmarks::ZstdArchive;
using pixie_cli::benchmarks::ZstdArchiveBuilder;
using pixie_cli::benchmarks::ZstdVersion;

constexpr std::string_view kLinuxCommit =
    "66498c75b4f8017f62d720d9b59675bdf3abce91";
constexpr std::uint64_t kLinuxEntries = 95862;
constexpr std::uint64_t kLinuxLogicalBytes = 1638619542;
constexpr std::uint32_t kDefaultBlockSize = 131072;
constexpr int kDefaultCompressionLevel = 3;

[[noreturn]] void Fail(std::string message) {
  throw std::runtime_error(std::move(message));
}

void Usage(std::ostream& output) {
  output
      << "usage:\n"
      << "  pixie-archive-bench zstd build --root DIR --output ARCHIVE "
         "[--manifest FILE|-] [--level 3] [--block-size 131072]\n"
      << "  pixie-archive-bench zstd inspect ARCHIVE\n"
      << "  pixie-archive-bench zstd extract-bytes ARCHIVE PATH LEFT RIGHT\n"
      << "  pixie-archive-bench zstd extract-lines ARCHIVE PATH LEFT RIGHT\n"
      << "  pixie-archive-bench read-lines --root DIR --pixie ARCHIVE "
         "--zstd ARCHIVE [--queries 1000] [--lines 10] "
         "[--repetitions 5] [--seed 42]\n"
      << "  pixie-archive-bench run linux-kernel --root DIR --pixie-bin FILE "
         "--output-dir DIR [--allow-corpus-mismatch]\n";
}

std::uint64_t ParseUnsigned(std::string_view text, std::string_view name) {
  std::uint64_t value = 0;
  const auto [position, error] =
      std::from_chars(text.data(), text.data() + text.size(), value);
  if (error != std::errc() || position != text.data() + text.size()) {
    Fail("invalid " + std::string(name) + ": '" + std::string(text) + "'");
  }
  return value;
}

std::string RequireOptionValue(int argc,
                               char** argv,
                               int& index,
                               std::string_view option) {
  if (index + 1 >= argc) {
    Fail("option '" + std::string(option) + "' requires a value");
  }
  return argv[++index];
}

std::string JsonEscape(std::string_view value) {
  std::string result;
  result.reserve(value.size() + 2);
  for (const unsigned char character : value) {
    switch (character) {
      case '"':
        result += "\\\"";
        break;
      case '\\':
        result += "\\\\";
        break;
      case '\n':
        result += "\\n";
        break;
      case '\r':
        result += "\\r";
        break;
      case '\t':
        result += "\\t";
        break;
      default:
        if (character < 0x20U) {
          constexpr char digits[] = "0123456789abcdef";
          result += "\\u00";
          result += digits[character >> 4U];
          result += digits[character & 0x0fU];
        } else {
          result.push_back(static_cast<char>(character));
        }
    }
  }
  return result;
}

std::string ReadText(const fs::path& path) {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    Fail("cannot open '" + path.string() + "'");
  }
  std::string result((std::istreambuf_iterator<char>(input)),
                     std::istreambuf_iterator<char>());
  while (!result.empty() && (result.back() == '\n' || result.back() == '\r')) {
    result.pop_back();
  }
  return result;
}

struct ProcessResult {
  int exit_code = 0;
  double elapsed_seconds = 0;
  long maximum_rss_kib = 0;
};

ProcessResult RunProcess(const std::vector<std::string>& arguments,
                         const std::optional<fs::path>& standard_input,
                         const std::optional<fs::path>& standard_output,
                         const std::optional<fs::path>& standard_error) {
  if (arguments.empty()) {
    Fail("cannot run an empty command");
  }
  const auto start = std::chrono::steady_clock::now();
  const pid_t child = ::fork();
  if (child == -1) {
    Fail("fork failed: " + std::string(std::strerror(errno)));
  }
  if (child == 0) {
    const auto redirect = [](const std::optional<fs::path>& path,
                             int descriptor, int flags) {
      if (!path.has_value()) {
        return;
      }
      const int opened = ::open(path->c_str(), flags, 0600);
      if (opened == -1 ||
          (opened != descriptor && ::dup2(opened, descriptor) == -1)) {
        std::cerr << "cannot redirect '" << path->string()
                  << "': " << std::strerror(errno) << '\n';
        ::_exit(126);
      }
      if (opened != descriptor) {
        ::close(opened);
      }
    };
    redirect(standard_input, STDIN_FILENO, O_RDONLY);
    redirect(standard_output, STDOUT_FILENO, O_WRONLY | O_CREAT | O_TRUNC);
    redirect(standard_error, STDERR_FILENO, O_WRONLY | O_CREAT | O_TRUNC);

    std::vector<char*> raw_arguments;
    raw_arguments.reserve(arguments.size() + 1);
    for (const std::string& argument : arguments) {
      raw_arguments.push_back(const_cast<char*>(argument.c_str()));
    }
    raw_arguments.push_back(nullptr);
    ::execvp(raw_arguments.front(), raw_arguments.data());
    std::cerr << "cannot execute '" << arguments.front()
              << "': " << std::strerror(errno) << '\n';
    ::_exit(127);
  }

  int status = 0;
  struct rusage usage {};
  while (::wait4(child, &status, 0, &usage) == -1) {
    if (errno != EINTR) {
      Fail("wait4 failed: " + std::string(std::strerror(errno)));
    }
  }
  ProcessResult result;
  result.elapsed_seconds =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - start)
          .count();
  result.maximum_rss_kib = usage.ru_maxrss;
  if (WIFEXITED(status)) {
    result.exit_code = WEXITSTATUS(status);
  } else if (WIFSIGNALED(status)) {
    result.exit_code = 128 + WTERMSIG(status);
  } else {
    result.exit_code = 125;
  }
  return result;
}

void RequireSuccess(const ProcessResult& result,
                    std::string_view operation,
                    const fs::path& error_log) {
  if (result.exit_code != 0) {
    std::string detail;
    if (fs::exists(error_log)) {
      detail = ReadText(error_log);
    }
    Fail(std::string(operation) + " failed with exit code " +
         std::to_string(result.exit_code) +
         (detail.empty() ? "" : ": " + detail));
  }
}

struct CorpusStatistics {
  std::uint64_t entries = 0;
  std::uint64_t logical_bytes = 0;
};

CorpusStatistics InspectManifest(const fs::path& root,
                                 const fs::path& manifest) {
  std::ifstream input(manifest, std::ios::binary);
  if (!input) {
    Fail("cannot open manifest '" + manifest.string() + "'");
  }
  CorpusStatistics result;
  std::string relative;
  while (std::getline(input, relative, '\0')) {
    if (relative.empty()) {
      continue;
    }
    struct stat information {};
    const fs::path path = root / relative;
    if (::lstat(path.c_str(), &information) != 0) {
      Fail("lstat failed for '" + relative + "': " + std::strerror(errno));
    }
    std::uint64_t size = 0;
    if (S_ISREG(information.st_mode)) {
      size = static_cast<std::uint64_t>(information.st_size);
    } else if (S_ISLNK(information.st_mode)) {
      size = fs::read_symlink(path).native().size();
    } else {
      Fail("unsupported manifest entry '" + relative + "'");
    }
    if (size >
        std::numeric_limits<std::uint64_t>::max() - result.logical_bytes) {
      Fail("corpus logical size overflows uint64_t");
    }
    result.logical_bytes += size;
    ++result.entries;
  }
  if (!input.eof()) {
    Fail("failed while reading manifest");
  }
  return result;
}

fs::path ExecutablePath() {
  return fs::read_symlink("/proc/self/exe");
}

int HandleZstdBuild(int argc, char** argv) {
  fs::path root;
  fs::path output;
  std::string manifest_name = "-";
  std::uint32_t block_size = kDefaultBlockSize;
  int compression_level = kDefaultCompressionLevel;
  for (int index = 3; index < argc; ++index) {
    const std::string_view option = argv[index];
    if (option == "--root") {
      root = RequireOptionValue(argc, argv, index, option);
    } else if (option == "--output") {
      output = RequireOptionValue(argc, argv, index, option);
    } else if (option == "--manifest") {
      manifest_name = RequireOptionValue(argc, argv, index, option);
    } else if (option == "--block-size") {
      const std::uint64_t value = ParseUnsigned(
          RequireOptionValue(argc, argv, index, option), "block size");
      if (value == 0 || value > std::numeric_limits<std::uint32_t>::max()) {
        Fail("block size must fit a positive uint32_t");
      }
      block_size = static_cast<std::uint32_t>(value);
    } else if (option == "--level") {
      const std::uint64_t value = ParseUnsigned(
          RequireOptionValue(argc, argv, index, option), "compression level");
      if (value > std::numeric_limits<int>::max()) {
        Fail("compression level exceeds int");
      }
      compression_level = static_cast<int>(value);
    } else {
      Fail("unknown zstd build option '" + std::string(option) + "'");
    }
  }
  if (root.empty() || output.empty()) {
    Fail("zstd build requires --root and --output");
  }

  std::ifstream manifest_file;
  std::istream* manifest = &std::cin;
  if (manifest_name != "-") {
    manifest_file.open(manifest_name, std::ios::binary);
    if (!manifest_file) {
      Fail("cannot open manifest '" + manifest_name + "'");
    }
    manifest = &manifest_file;
  }
  ZstdArchiveBuilder builder(output, block_size, compression_level);
  std::string relative;
  while (std::getline(*manifest, relative, '\0')) {
    if (!relative.empty()) {
      builder.add(root, relative);
    }
  }
  if (!manifest->eof()) {
    Fail("failed while reading NUL-delimited manifest");
  }
  WriteStatisticsJson(std::cout, builder.finish());
  return 0;
}

int HandleZstd(int argc, char** argv) {
  if (argc < 3) {
    Usage(std::cerr);
    return 2;
  }
  const std::string_view operation = argv[2];
  if (operation == "build") {
    return HandleZstdBuild(argc, argv);
  }
  if (operation == "inspect") {
    if (argc != 4) {
      Fail("zstd inspect requires exactly one archive path");
    }
    const ZstdArchive archive(argv[3]);
    WriteStatisticsJson(std::cout, archive.statistics());
    return 0;
  }
  if (operation == "extract-bytes" || operation == "extract-lines") {
    if (argc != 7) {
      Fail(std::string(operation) + " requires ARCHIVE PATH LEFT RIGHT");
    }
    ZstdArchive archive(argv[3]);
    const std::uint64_t left = ParseUnsigned(argv[5], "left boundary");
    const std::uint64_t right = ParseUnsigned(argv[6], "right boundary");
    if (operation == "extract-bytes") {
      archive.extract_bytes(argv[4], left, right, std::cout);
    } else {
      archive.extract_lines(argv[4], left, right, std::cout);
    }
    return 0;
  }
  Fail("unknown zstd operation '" + std::string(operation) + "'");
}

struct RunOptions {
  fs::path root;
  std::string pixie_binary;
  fs::path output_directory;
  bool allow_corpus_mismatch = false;
};

RunOptions ParseRunOptions(int argc, char** argv) {
  RunOptions result;
  for (int index = 3; index < argc; ++index) {
    const std::string_view option = argv[index];
    if (option == "--root") {
      result.root = RequireOptionValue(argc, argv, index, option);
    } else if (option == "--pixie-bin") {
      result.pixie_binary = RequireOptionValue(argc, argv, index, option);
    } else if (option == "--output-dir") {
      result.output_directory = RequireOptionValue(argc, argv, index, option);
    } else if (option == "--allow-corpus-mismatch") {
      result.allow_corpus_mismatch = true;
    } else {
      Fail("unknown run option '" + std::string(option) + "'");
    }
  }
  if (result.root.empty() || result.pixie_binary.empty() ||
      result.output_directory.empty()) {
    Fail("run linux-kernel requires --root, --pixie-bin and --output-dir");
  }
  return result;
}

void WriteProcessJson(std::ostream& output, const ProcessResult& result) {
  output << "{\"elapsed_seconds\": " << result.elapsed_seconds
         << ", \"maximum_rss_kib\": " << result.maximum_rss_kib
         << ", \"exit_code\": " << result.exit_code << '}';
}

int HandleLinuxKernelRun(int argc, char** argv) {
  const RunOptions options = ParseRunOptions(argc, argv);
  fs::create_directories(options.output_directory);
  const fs::path manifest = options.output_directory / "manifest.nul";
  const fs::path git_error = options.output_directory / "git.stderr.log";
  const ProcessResult manifest_result =
      RunProcess({"git", "-C", options.root.string(), "ls-files", "-z"},
                 std::nullopt, manifest, git_error);
  RequireSuccess(manifest_result, "git manifest generation", git_error);

  const fs::path commit_file = options.output_directory / "git-commit.txt";
  const ProcessResult commit_result =
      RunProcess({"git", "-C", options.root.string(), "rev-parse", "HEAD"},
                 std::nullopt, commit_file, git_error);
  RequireSuccess(commit_result, "git revision lookup", git_error);
  const std::string commit = ReadText(commit_file);
  const CorpusStatistics corpus = InspectManifest(options.root, manifest);
  const bool corpus_matches = commit == kLinuxCommit &&
                              corpus.entries == kLinuxEntries &&
                              corpus.logical_bytes == kLinuxLogicalBytes;
  if (!corpus_matches && !options.allow_corpus_mismatch) {
    Fail(
        "Linux corpus does not match the pinned commit and dimensions; use "
        "--allow-corpus-mismatch only for an intentional new scenario");
  }

  const fs::path zstd_archive = options.output_directory / "linux.zra";
  const fs::path pixie_archive = options.output_directory / "linux.pixar";
  const fs::path zstd_output = options.output_directory / "zstd-build.json";
  const fs::path zstd_error =
      options.output_directory / "zstd-build.stderr.log";
  const ProcessResult zstd_build = RunProcess(
      {ExecutablePath().string(), "zstd", "build", "--root",
       options.root.string(), "--manifest", manifest.string(), "--output",
       zstd_archive.string(), "--level", "3", "--block-size", "131072"},
      std::nullopt, zstd_output, zstd_error);
  RequireSuccess(zstd_build, "zstd archive build", zstd_error);

  const fs::path pixie_output =
      options.output_directory / "pixie-build.stdout.log";
  const fs::path pixie_error =
      options.output_directory / "pixie-build.stderr.log";
  const ProcessResult pixie_build = RunProcess(
      {options.pixie_binary, "archive", "build", "--root",
       options.root.string(), "--files", manifest.string(), "--files-format",
       "nul", "--output", pixie_archive.string(), "--build-type", "huffman"},
      std::nullopt, pixie_output, pixie_error);
  RequireSuccess(pixie_build, "Pixie archive build", pixie_error);

  const fs::path pixie_version_file =
      options.output_directory / "pixie-version.txt";
  const ProcessResult version_result =
      RunProcess({options.pixie_binary, "--version"}, std::nullopt,
                 pixie_version_file, pixie_error);
  RequireSuccess(version_result, "Pixie version lookup", pixie_error);

  const fs::path pixie_inspect_file =
      options.output_directory / "pixie-inspect.json";
  const fs::path pixie_inspect_error =
      options.output_directory / "pixie-inspect.stderr.log";
  const ProcessResult pixie_inspect = RunProcess(
      {options.pixie_binary, "archive", "inspect", pixie_archive.string()},
      std::nullopt, pixie_inspect_file, pixie_inspect_error);
  RequireSuccess(pixie_inspect, "Pixie full archive validation",
                 pixie_inspect_error);

  const ZstdArchive zstd(zstd_archive);
  const fs::path result_path = options.output_directory / "results.json";
  std::ofstream result(result_path);
  if (!result) {
    Fail("cannot create result file '" + result_path.string() + "'");
  }
  result << "{\n"
         << "  \"scenario\": \"linux-kernel\",\n"
         << "  \"expected_commit\": \"" << kLinuxCommit << "\",\n"
         << "  \"actual_commit\": \"" << JsonEscape(commit) << "\",\n"
         << "  \"corpus_matches_pin\": " << (corpus_matches ? "true" : "false")
         << ",\n"
         << "  \"entries\": " << corpus.entries << ",\n"
         << "  \"logical_bytes\": " << corpus.logical_bytes << ",\n"
         << "  \"zstd_version\": \"" << JsonEscape(ZstdVersion()) << "\",\n"
         << "  \"zstd_level\": 3,\n"
         << "  \"zstd_block_size\": 131072,\n"
         << "  \"pixie_version\": \""
         << JsonEscape(ReadText(pixie_version_file)) << "\",\n"
         << "  \"zstd_archive_bytes\": " << zstd.statistics().archive_bytes
         << ",\n"
         << "  \"zstd_compressed_frame_bytes\": "
         << zstd.statistics().compressed_frame_bytes << ",\n"
         << "  \"zstd_index_bytes\": " << zstd.statistics().index_bytes << ",\n"
         << "  \"pixie_archive_bytes\": " << fs::file_size(pixie_archive)
         << ",\n"
         << "  \"zstd_build\": ";
  WriteProcessJson(result, zstd_build);
  result << ",\n  \"pixie_build\": ";
  WriteProcessJson(result, pixie_build);
  result << ",\n  \"pixie_full_validation\": ";
  WriteProcessJson(result, pixie_inspect);
  result << "\n}\n";
  result.close();
  if (!result) {
    Fail("failed while writing result file");
  }
  std::cout << result_path << '\n';
  return 0;
}

int HandleRun(int argc, char** argv) {
  if (argc < 3) {
    Fail("run requires a scenario name");
  }
  if (std::string_view(argv[2]) == "linux-kernel") {
    return HandleLinuxKernelRun(argc, argv);
  }
  Fail("unknown benchmark scenario '" + std::string(argv[2]) + "'");
}

}  // namespace

int main(int argc, char** argv) {
  try {
    if (argc < 2) {
      Usage(std::cerr);
      return 2;
    }
    const std::string_view command = argv[1];
    if (command == "zstd") {
      return HandleZstd(argc, argv);
    }
    if (command == "run") {
      return HandleRun(argc, argv);
    }
    if (command == "read-lines") {
      return pixie_cli::benchmarks::RunArchiveReadBenchmark(argc, argv);
    }
    if (command == "--help" || command == "-h") {
      Usage(std::cout);
      return 0;
    }
    if (command == "--version") {
      std::cout << "pixie-archive-bench " PIXIE_CLI_VERSION "\n";
      return 0;
    }
    Fail("unknown command '" + std::string(command) + "'");
  } catch (const std::exception& error) {
    std::cerr << "error: " << error.what() << '\n';
    return 1;
  }
}
