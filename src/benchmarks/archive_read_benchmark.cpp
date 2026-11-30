#include "archive_read_benchmark.h"

#include <pixie/file_archive.h>
#include <pixie/io/mapped_file.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <random>
#include <span>
#include <stdexcept>
#include <streambuf>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "zstd_random_access_archive.h"

namespace pixie_cli::benchmarks {
namespace {

namespace fs = std::filesystem;

struct Options {
  fs::path root;
  fs::path pixie_archive;
  fs::path zstd_archive;
  std::size_t queries = 1000;
  std::size_t lines_per_query = 10;
  std::size_t repetitions = 5;
  std::uint64_t seed = 42;
};

struct LineQuery {
  std::string path;
  std::size_t archive_index = 0;
  std::size_t left = 0;
  std::size_t right = 0;
};

struct Digest {
  std::uint64_t hash = 1469598103934665603ULL;
  std::uint64_t bytes = 0;

  void append(const char* data, std::size_t size) {
    for (std::size_t index = 0; index < size; ++index) {
      hash ^= static_cast<unsigned char>(data[index]);
      hash *= 1099511628211ULL;
    }
    bytes += size;
  }

  void append(std::span<const std::byte> bytes) {
    append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
  }

  bool operator==(const Digest&) const = default;
};

class DigestBuffer : public std::streambuf {
 public:
  explicit DigestBuffer(Digest& digest) : digest_(digest) {}

 protected:
  std::streamsize xsputn(const char* data, std::streamsize size) override {
    digest_.append(data, static_cast<std::size_t>(size));
    return size;
  }

  int overflow(int character) override {
    if (character != traits_type::eof()) {
      const char value = static_cast<char>(character);
      digest_.append(&value, 1);
    }
    return character;
  }

 private:
  Digest& digest_;
};

struct TimedResult {
  Digest digest;
  double elapsed_seconds = 0;
};

[[noreturn]] void Fail(std::string message) {
  throw std::runtime_error(std::move(message));
}

std::size_t ParseSize(std::string_view text, std::string_view name) {
  std::size_t value = 0;
  for (const char character : text) {
    if (character < '0' || character > '9' ||
        value > (std::numeric_limits<std::size_t>::max() -
                 static_cast<std::size_t>(character - '0')) /
                    10) {
      Fail("invalid " + std::string(name) + ": '" + std::string(text) + "'");
    }
    value = value * 10 + static_cast<std::size_t>(character - '0');
  }
  return value;
}

Options ParseOptions(int argc, char** argv) {
  Options options;
  for (int index = 2; index < argc; ++index) {
    const std::string_view option = argv[index];
    if (index + 1 >= argc) {
      Fail("option '" + std::string(option) + "' requires a value");
    }
    const std::string_view value = argv[++index];
    if (option == "--root") {
      options.root = value;
    } else if (option == "--pixie") {
      options.pixie_archive = value;
    } else if (option == "--zstd") {
      options.zstd_archive = value;
    } else if (option == "--queries") {
      options.queries = ParseSize(value, "query count");
    } else if (option == "--lines") {
      options.lines_per_query = ParseSize(value, "line count");
    } else if (option == "--repetitions") {
      options.repetitions = ParseSize(value, "repetition count");
    } else if (option == "--seed") {
      options.seed = ParseSize(value, "seed");
    } else {
      Fail("unknown read-lines option '" + std::string(option) + "'");
    }
  }
  if (options.root.empty() || options.pixie_archive.empty() ||
      options.zstd_archive.empty() || options.queries == 0 ||
      options.lines_per_query == 0 || options.repetitions == 0) {
    Fail(
        "read-lines requires --root, --pixie, --zstd, and positive workload "
        "sizes");
  }
  return options;
}

std::vector<LineQuery> MakeQueries(const pixie::FileArchiveView& archive,
                                   const Options& options) {
  std::vector<std::size_t> eligible;
  for (std::size_t index = 0; index < archive.size(); ++index) {
    const pixie::FileArchiveEntry entry = archive.entry(index);
    if (entry.type == pixie::FileArchiveEntryType::kRegular && entry.is_text &&
        entry.line_count >= options.lines_per_query) {
      eligible.push_back(index);
    }
  }
  if (eligible.empty()) {
    Fail("archive has no text files large enough for the requested line range");
  }

  std::mt19937_64 generator(options.seed);
  std::vector<LineQuery> queries;
  queries.reserve(options.queries);
  for (std::size_t count = 0; count < options.queries; ++count) {
    const std::size_t index = eligible[generator() % eligible.size()];
    const pixie::FileArchiveEntry entry = archive.entry(index);
    const std::size_t start_count =
        entry.line_count - options.lines_per_query + 1;
    const std::size_t left = generator() % start_count;
    queries.push_back({.path = std::string(entry.path),
                       .archive_index = index,
                       .left = left,
                       .right = left + options.lines_per_query});
  }
  return queries;
}

std::vector<std::byte> ReadWholeFile(const fs::path& path) {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    Fail("cannot open raw source '" + path.string() + "'");
  }
  const std::vector<char> characters((std::istreambuf_iterator<char>(input)),
                                     std::istreambuf_iterator<char>());
  if (input.bad()) {
    Fail("cannot read raw source '" + path.string() + "'");
  }
  const auto bytes = std::as_bytes(
      std::span<const char>(characters.data(), characters.size()));
  return {bytes.begin(), bytes.end()};
}

void AppendRawLines(const fs::path& root,
                    const LineQuery& query,
                    Digest& digest) {
  const std::vector<std::byte> content = ReadWholeFile(root / query.path);
  std::size_t current_line = 0;
  std::size_t begin = query.left == 0 ? 0 : content.size();
  std::size_t end = query.right == 0 ? 0 : content.size();
  for (std::size_t index = 0; index < content.size(); ++index) {
    if (content[index] != std::byte{'\n'}) {
      continue;
    }
    ++current_line;
    if (current_line == query.left) {
      begin = index + 1;
    }
    if (current_line == query.right) {
      end = index + 1;
      break;
    }
  }
  if (query.right == current_line + 1 && end == content.size()) {
    end = content.size();
  }
  if (begin > end || end > content.size()) {
    Fail("raw line range escaped source bounds");
  }
  digest.append(std::span(content).subspan(begin, end - begin));
}

template <class Work>
TimedResult Measure(const std::vector<LineQuery>& queries,
                    std::size_t repetitions,
                    Work&& work) {
  TimedResult result;
  const auto start = std::chrono::steady_clock::now();
  for (std::size_t repetition = 0; repetition < repetitions; ++repetition) {
    for (const LineQuery& query : queries) {
      work(query, result.digest);
    }
  }
  result.elapsed_seconds =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - start)
          .count();
  return result;
}

void WriteResult(std::ostream& output,
                 std::string_view name,
                 const TimedResult& result,
                 std::size_t operations) {
  output << "    \"" << name
         << "\": {\"elapsed_seconds\": " << result.elapsed_seconds
         << ", \"per_query_microseconds\": "
         << result.elapsed_seconds * 1'000'000.0 / operations
         << ", \"output_bytes\": " << result.digest.bytes
         << ", \"output_hash\": " << result.digest.hash << '}';
}

}  // namespace

int RunArchiveReadBenchmark(int argc, char** argv) {
  const Options options = ParseOptions(argc, argv);
  pixie::io::MappedFile mapped_archive(options.pixie_archive);
  pixie::BinaryReader reader(mapped_archive.as_bytes());
  const pixie::FileArchiveView pixie_archive =
      pixie::FileArchiveView::deserialize(
          reader, pixie::DeserializationValidation::kQuick);
  if (!reader.empty()) {
    Fail("Pixie archive has trailing bytes");
  }
  ZstdArchive zstd_archive(options.zstd_archive);
  const std::vector<LineQuery> queries = MakeQueries(pixie_archive, options);

  const auto raw_work = [&](const LineQuery& query, Digest& digest) {
    AppendRawLines(options.root, query, digest);
  };
  const auto pixie_work = [&](const LineQuery& query, Digest& digest) {
    digest.append(pixie_archive.extract_lines(query.archive_index, query.left,
                                              query.right));
  };
  const auto zstd_work = [&](const LineQuery& query, Digest& digest) {
    DigestBuffer buffer(digest);
    std::ostream output(&buffer);
    zstd_archive.extract_lines(query.path, query.left, query.right, output);
  };

  const TimedResult raw_check = Measure(queries, 1, raw_work);
  const TimedResult pixie_check = Measure(queries, 1, pixie_work);
  const TimedResult zstd_check = Measure(queries, 1, zstd_work);
  if (!(raw_check.digest == pixie_check.digest &&
        pixie_check.digest == zstd_check.digest)) {
    Fail("line extraction outputs differ between backends");
  }

  const TimedResult raw = Measure(queries, options.repetitions, raw_work);
  const TimedResult pixie = Measure(queries, options.repetitions, pixie_work);
  const TimedResult zstd = Measure(queries, options.repetitions, zstd_work);
  const std::size_t operations = options.queries * options.repetitions;
  if (!(raw.digest == pixie.digest && pixie.digest == zstd.digest)) {
    Fail("timed line extraction outputs differ between backends");
  }

  std::cout << "{\n"
            << "  \"workload\": \"warm-random-line-ranges\",\n"
            << "  \"queries\": " << options.queries << ",\n"
            << "  \"lines_per_query\": " << options.lines_per_query << ",\n"
            << "  \"repetitions\": " << options.repetitions << ",\n"
            << "  \"seed\": " << options.seed << ",\n"
            << "  \"results\": {\n";
  WriteResult(std::cout, "raw_full_file_scan", raw, operations);
  std::cout << ",\n";
  WriteResult(std::cout, "pixie_huffman", pixie, operations);
  std::cout << ",\n";
  WriteResult(std::cout, "zstd_blocked_l3", zstd, operations);
  std::cout << "\n  }\n}\n";
  return 0;
}

}  // namespace pixie_cli::benchmarks
