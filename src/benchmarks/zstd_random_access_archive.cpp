#include "zstd_random_access_archive.h"

#include <sys/stat.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <ostream>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

extern "C" {
std::size_t ZSTD_compressBound(std::size_t source_size);
std::size_t ZSTD_compress(void* destination,
                          std::size_t destination_capacity,
                          const void* source,
                          std::size_t source_size,
                          int compression_level);
std::size_t ZSTD_decompress(void* destination,
                            std::size_t destination_capacity,
                            const void* source,
                            std::size_t compressed_size);
unsigned ZSTD_isError(std::size_t code);
const char* ZSTD_getErrorName(std::size_t code);
const char* ZSTD_versionString();
}

namespace pixie_cli::benchmarks {
namespace {

constexpr std::array<char, 8> kArchiveMagic{'Z', 'S', 'T', 'D',
                                            'R', 'N', 'D', '1'};
constexpr std::array<char, 8> kIndexMagic{'Z', 'I', 'D', 'X',
                                          '0', '0', '0', '1'};
constexpr std::uint32_t kFormatVersion = 1;
constexpr std::uint64_t kHeaderSize = 72;
constexpr std::uint64_t kIndexHeaderSize = 16;
constexpr std::uint64_t kBlockRecordSize = 32;
constexpr std::uint64_t kFileRecordSize = 56;

struct BlockRecord {
  std::uint64_t raw_offset = 0;
  std::uint64_t compressed_offset = 0;
  std::uint64_t newline_prefix = 0;
  std::uint32_t raw_size = 0;
  std::uint32_t compressed_size = 0;
};

struct FileRecord {
  std::uint64_t path_offset = 0;
  std::uint64_t path_size = 0;
  std::uint64_t content_offset = 0;
  std::uint64_t content_size = 0;
  std::uint64_t newline_base = 0;
  std::uint64_t line_count = 0;
  std::uint32_t type = 0;
  std::uint32_t mode = 0;
};

[[noreturn]] void Fail(std::string message) {
  throw std::runtime_error(std::move(message));
}

std::uint64_t CheckedAdd(std::uint64_t left, std::uint64_t right) {
  if (right > std::numeric_limits<std::uint64_t>::max() - left) {
    Fail("archive size overflows uint64_t");
  }
  return left + right;
}

std::uint64_t CheckedMultiply(std::uint64_t left, std::uint64_t right) {
  if (left != 0 && right > std::numeric_limits<std::uint64_t>::max() / left) {
    Fail("archive size overflows uint64_t");
  }
  return left * right;
}

std::size_t CheckedSize(std::uint64_t value) {
  if (value > std::numeric_limits<std::size_t>::max()) {
    Fail("archive is too large for this process");
  }
  return static_cast<std::size_t>(value);
}

void WriteExact(std::ostream& output, const void* data, std::size_t size) {
  output.write(static_cast<const char*>(data),
               static_cast<std::streamsize>(size));
  if (!output) {
    Fail("archive write failed");
  }
}

void ReadExact(std::istream& input, void* data, std::size_t size) {
  input.read(static_cast<char*>(data), static_cast<std::streamsize>(size));
  if (!input) {
    Fail("unexpected end of archive");
  }
}

void WriteU32(std::ostream& output, std::uint32_t value) {
  std::array<unsigned char, 4> bytes{};
  for (unsigned index = 0; index < bytes.size(); ++index) {
    bytes[index] = static_cast<unsigned char>(value >> (8U * index));
  }
  WriteExact(output, bytes.data(), bytes.size());
}

void WriteU64(std::ostream& output, std::uint64_t value) {
  std::array<unsigned char, 8> bytes{};
  for (unsigned index = 0; index < bytes.size(); ++index) {
    bytes[index] = static_cast<unsigned char>(value >> (8U * index));
  }
  WriteExact(output, bytes.data(), bytes.size());
}

std::uint32_t ReadU32(std::istream& input) {
  std::array<unsigned char, 4> bytes{};
  ReadExact(input, bytes.data(), bytes.size());
  std::uint32_t value = 0;
  for (unsigned index = 0; index < bytes.size(); ++index) {
    value |= static_cast<std::uint32_t>(bytes[index]) << (8U * index);
  }
  return value;
}

std::uint64_t ReadU64(std::istream& input) {
  std::array<unsigned char, 8> bytes{};
  ReadExact(input, bytes.data(), bytes.size());
  std::uint64_t value = 0;
  for (unsigned index = 0; index < bytes.size(); ++index) {
    value |= static_cast<std::uint64_t>(bytes[index]) << (8U * index);
  }
  return value;
}

std::uint64_t Tell(std::ostream& output) {
  const std::streampos position = output.tellp();
  if (position < 0) {
    Fail("cannot determine archive output position");
  }
  return static_cast<std::uint64_t>(position);
}

void CheckZstd(std::size_t result, std::string_view operation) {
  if (ZSTD_isError(result) != 0U) {
    Fail(std::string(operation) + ": " + ZSTD_getErrorName(result));
  }
}

void ValidateRelativePath(std::string_view relative_path) {
  const std::filesystem::path path(relative_path);
  if (relative_path.empty() || path.is_absolute()) {
    Fail("manifest paths must be non-empty and relative");
  }
  for (const auto& component : path) {
    if (component == "..") {
      Fail("manifest paths must not contain '..'");
    }
  }
}

}  // namespace

class ZstdArchiveBuilder::Implementation {
 public:
  Implementation(const std::filesystem::path& output,
                 std::uint32_t block_size,
                 int compression_level)
      : output_(output, std::ios::binary | std::ios::trunc),
        block_size_(block_size),
        compression_level_(compression_level) {
    if (!output_) {
      Fail("cannot open output archive '" + output.string() + "'");
    }
    if (block_size_ == 0) {
      Fail("block size must be positive");
    }
    std::array<char, kHeaderSize> empty_header{};
    WriteExact(output_, empty_header.data(), empty_header.size());
    raw_.reserve(block_size_);
    compressed_.resize(ZSTD_compressBound(block_size_));
  }

  void Add(const std::filesystem::path& root, std::string_view relative_path) {
    if (finished_) {
      Fail("cannot add a file after finishing the archive");
    }
    ValidateRelativePath(relative_path);
    const std::filesystem::path path =
        root / std::filesystem::path(relative_path);
    struct stat information {};
    if (::lstat(path.c_str(), &information) != 0) {
      Fail("lstat failed for '" + std::string(relative_path) +
           "': " + std::strerror(errno));
    }

    FileRecord file;
    file.path_offset = paths_.size();
    file.path_size = relative_path.size();
    file.content_offset = logical_size_;
    file.newline_base = newline_count_;
    file.mode = static_cast<std::uint32_t>(information.st_mode);
    paths_.append(relative_path);

    std::uint64_t local_newlines = 0;
    bool has_content = false;
    unsigned char last_byte = 0;
    const auto consume = [&](const char* data, std::size_t size) {
      if (size == 0) {
        return;
      }
      has_content = true;
      last_byte = static_cast<unsigned char>(data[size - 1]);
      local_newlines +=
          static_cast<std::uint64_t>(std::count(data, data + size, '\n'));
      Append(data, size);
    };

    if (S_ISLNK(information.st_mode)) {
      file.type = 1;
      const std::string target = std::filesystem::read_symlink(path).native();
      consume(target.data(), target.size());
    } else if (S_ISREG(information.st_mode)) {
      file.type = 0;
      std::ifstream input(path, std::ios::binary);
      if (!input) {
        Fail("cannot open input file '" + std::string(relative_path) + "'");
      }
      std::array<char, 1U << 20U> buffer{};
      while (input) {
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const std::streamsize size = input.gcount();
        if (size > 0) {
          consume(buffer.data(), static_cast<std::size_t>(size));
        }
      }
      if (!input.eof()) {
        Fail("failed while reading '" + std::string(relative_path) + "'");
      }
      file.line_count =
          has_content ? local_newlines + (last_byte == '\n' ? 0U : 1U) : 0U;
    } else {
      Fail("unsupported manifest file type: '" + std::string(relative_path) +
           "'");
    }

    file.content_size = logical_size_ - file.content_offset;
    files_.push_back(file);
  }

  ZstdArchiveStatistics Finish() {
    if (finished_) {
      Fail("archive has already been finished");
    }
    finished_ = true;
    Flush();
    const std::uint64_t index_offset = Tell(output_);
    WriteExact(output_, kIndexMagic.data(), kIndexMagic.size());
    WriteU64(output_, paths_.size());
    for (const BlockRecord& block : blocks_) {
      WriteU64(output_, block.raw_offset);
      WriteU64(output_, block.compressed_offset);
      WriteU64(output_, block.newline_prefix);
      WriteU32(output_, block.raw_size);
      WriteU32(output_, block.compressed_size);
    }
    for (const FileRecord& file : files_) {
      WriteU64(output_, file.path_offset);
      WriteU64(output_, file.path_size);
      WriteU64(output_, file.content_offset);
      WriteU64(output_, file.content_size);
      WriteU64(output_, file.newline_base);
      WriteU64(output_, file.line_count);
      WriteU32(output_, file.type);
      WriteU32(output_, file.mode);
    }
    WriteExact(output_, paths_.data(), paths_.size());
    const std::uint64_t archive_size = Tell(output_);

    ZstdArchiveStatistics statistics;
    statistics.block_size = block_size_;
    statistics.compression_level =
        static_cast<std::uint32_t>(compression_level_);
    statistics.logical_bytes = logical_size_;
    statistics.file_count = files_.size();
    statistics.block_count = blocks_.size();
    statistics.compressed_frame_bytes = index_offset - kHeaderSize;
    statistics.index_bytes = archive_size - index_offset;
    statistics.archive_bytes = archive_size;
    statistics.newline_count = newline_count_;

    output_.seekp(0);
    WriteExact(output_, kArchiveMagic.data(), kArchiveMagic.size());
    WriteU32(output_, kFormatVersion);
    WriteU32(output_, statistics.block_size);
    WriteU32(output_, statistics.compression_level);
    WriteU32(output_, 0);
    WriteU64(output_, statistics.logical_bytes);
    WriteU64(output_, statistics.file_count);
    WriteU64(output_, statistics.block_count);
    WriteU64(output_, index_offset);
    WriteU64(output_, statistics.index_bytes);
    WriteU64(output_, statistics.newline_count);
    output_.flush();
    if (!output_) {
      Fail("failed while finishing archive");
    }
    return statistics;
  }

 private:
  void Append(const char* data, std::size_t size) {
    while (size != 0) {
      if (raw_.empty()) {
        block_newline_prefix_ = newline_count_;
      }
      const std::size_t amount =
          std::min<std::size_t>(size, block_size_ - raw_.size());
      raw_.insert(raw_.end(), data, data + amount);
      newline_count_ +=
          static_cast<std::uint64_t>(std::count(data, data + amount, '\n'));
      logical_size_ = CheckedAdd(logical_size_, amount);
      data += amount;
      size -= amount;
      if (raw_.size() == block_size_) {
        Flush();
      }
    }
  }

  void Flush() {
    if (raw_.empty()) {
      return;
    }
    const std::size_t compressed_size =
        ZSTD_compress(compressed_.data(), compressed_.size(), raw_.data(),
                      raw_.size(), compression_level_);
    CheckZstd(compressed_size, "zstd compression failed");
    if (compressed_size > std::numeric_limits<std::uint32_t>::max()) {
      Fail("compressed frame is too large");
    }
    blocks_.push_back(
        {.raw_offset = logical_size_ - raw_.size(),
         .compressed_offset = Tell(output_),
         .newline_prefix = block_newline_prefix_,
         .raw_size = static_cast<std::uint32_t>(raw_.size()),
         .compressed_size = static_cast<std::uint32_t>(compressed_size)});
    WriteExact(output_, compressed_.data(), compressed_size);
    raw_.clear();
  }

  std::ofstream output_;
  std::uint32_t block_size_;
  int compression_level_;
  bool finished_ = false;
  std::uint64_t logical_size_ = 0;
  std::uint64_t newline_count_ = 0;
  std::uint64_t block_newline_prefix_ = 0;
  std::vector<char> raw_;
  std::vector<char> compressed_;
  std::vector<BlockRecord> blocks_;
  std::vector<FileRecord> files_;
  std::string paths_;
};

class ZstdArchive::Implementation {
 public:
  explicit Implementation(const std::filesystem::path& archive)
      : input_(archive, std::ios::binary),
        archive_size_(std::filesystem::file_size(archive)) {
    if (!input_) {
      Fail("cannot open archive '" + archive.string() + "'");
    }
    ReadHeader();
    ReadIndex();
    Validate();
  }

  const ZstdArchiveStatistics& Statistics() const { return statistics_; }

  void ExtractBytes(std::string_view path,
                    std::uint64_t left,
                    std::uint64_t right,
                    std::ostream& output) {
    const FileRecord& file = FindFile(path);
    if (left > right || right > file.content_size) {
      Fail("byte range must satisfy 0 <= left <= right <= " +
           std::to_string(file.content_size));
    }
    ExtractGlobal(file.content_offset + left, file.content_offset + right,
                  output);
  }

  void ExtractLines(std::string_view path,
                    std::uint64_t left,
                    std::uint64_t right,
                    std::ostream& output) {
    const FileRecord& file = FindFile(path);
    if (file.type != 0) {
      Fail("line extraction is defined only for regular files");
    }
    if (left > right || right > file.line_count) {
      Fail("line range must satisfy 0 <= left <= right <= " +
           std::to_string(file.line_count));
    }
    ExtractGlobal(LineBoundary(file, left), LineBoundary(file, right), output);
  }

 private:
  void ReadHeader() {
    std::array<char, 8> magic{};
    ReadExact(input_, magic.data(), magic.size());
    if (magic != kArchiveMagic) {
      Fail("not a zstd random-access reference archive");
    }
    if (ReadU32(input_) != kFormatVersion) {
      Fail("unsupported zstd reference archive version");
    }
    statistics_.block_size = ReadU32(input_);
    statistics_.compression_level = ReadU32(input_);
    (void)ReadU32(input_);
    statistics_.logical_bytes = ReadU64(input_);
    statistics_.file_count = ReadU64(input_);
    statistics_.block_count = ReadU64(input_);
    index_offset_ = ReadU64(input_);
    statistics_.index_bytes = ReadU64(input_);
    statistics_.newline_count = ReadU64(input_);
    statistics_.archive_bytes = archive_size_;
    if (statistics_.block_size == 0 || index_offset_ < kHeaderSize ||
        index_offset_ > archive_size_ ||
        statistics_.index_bytes != archive_size_ - index_offset_) {
      Fail("invalid zstd reference archive header");
    }
    statistics_.compressed_frame_bytes = index_offset_ - kHeaderSize;
  }

  void ReadIndex() {
    input_.seekg(static_cast<std::streamoff>(index_offset_));
    std::array<char, 8> magic{};
    ReadExact(input_, magic.data(), magic.size());
    if (magic != kIndexMagic) {
      Fail("invalid zstd reference archive index");
    }
    const std::uint64_t path_size = ReadU64(input_);
    const std::uint64_t expected_size = CheckedAdd(
        CheckedAdd(kIndexHeaderSize,
                   CheckedMultiply(statistics_.block_count, kBlockRecordSize)),
        CheckedAdd(CheckedMultiply(statistics_.file_count, kFileRecordSize),
                   path_size));
    if (expected_size != statistics_.index_bytes) {
      Fail("zstd reference archive index has an invalid size");
    }

    blocks_.resize(CheckedSize(statistics_.block_count));
    for (BlockRecord& block : blocks_) {
      block.raw_offset = ReadU64(input_);
      block.compressed_offset = ReadU64(input_);
      block.newline_prefix = ReadU64(input_);
      block.raw_size = ReadU32(input_);
      block.compressed_size = ReadU32(input_);
    }
    files_.resize(CheckedSize(statistics_.file_count));
    for (FileRecord& file : files_) {
      file.path_offset = ReadU64(input_);
      file.path_size = ReadU64(input_);
      file.content_offset = ReadU64(input_);
      file.content_size = ReadU64(input_);
      file.newline_base = ReadU64(input_);
      file.line_count = ReadU64(input_);
      file.type = ReadU32(input_);
      file.mode = ReadU32(input_);
    }
    paths_.resize(CheckedSize(path_size));
    ReadExact(input_, paths_.data(), paths_.size());
  }

  void Validate() {
    const std::uint64_t expected_blocks =
        statistics_.logical_bytes / statistics_.block_size +
        (statistics_.logical_bytes % statistics_.block_size != 0 ? 1U : 0U);
    if (statistics_.block_count != expected_blocks) {
      Fail("zstd reference archive block count is inconsistent");
    }
    std::uint64_t raw_offset = 0;
    std::uint64_t compressed_offset = kHeaderSize;
    std::uint64_t newline_prefix = 0;
    for (const BlockRecord& block : blocks_) {
      if (block.raw_offset != raw_offset ||
          block.compressed_offset != compressed_offset || block.raw_size == 0 ||
          block.raw_size > statistics_.block_size ||
          block.compressed_size == 0 || block.newline_prefix < newline_prefix) {
        Fail("invalid zstd reference archive block record");
      }
      raw_offset = CheckedAdd(raw_offset, block.raw_size);
      compressed_offset = CheckedAdd(compressed_offset, block.compressed_size);
      newline_prefix = block.newline_prefix;
    }
    if (raw_offset != statistics_.logical_bytes ||
        compressed_offset != index_offset_) {
      Fail("zstd reference archive block extents are inconsistent");
    }

    std::uint64_t content_offset = 0;
    for (std::size_t index = 0; index < files_.size(); ++index) {
      const FileRecord& file = files_[index];
      if (file.path_offset > paths_.size() ||
          file.path_size > paths_.size() - file.path_offset ||
          file.content_offset != content_offset || file.type > 1 ||
          file.newline_base > statistics_.newline_count) {
        Fail("invalid zstd reference archive file record");
      }
      content_offset = CheckedAdd(content_offset, file.content_size);
      const std::string path = paths_.substr(CheckedSize(file.path_offset),
                                             CheckedSize(file.path_size));
      if (path.empty() || !lookup_.emplace(path, index).second) {
        Fail("duplicate or empty path in zstd reference archive");
      }
    }
    if (content_offset != statistics_.logical_bytes) {
      Fail("zstd reference archive file extents are inconsistent");
    }
  }

  const FileRecord& FindFile(std::string_view path) const {
    const auto iterator = lookup_.find(std::string(path));
    if (iterator == lookup_.end()) {
      Fail("path not found in archive: '" + std::string(path) + "'");
    }
    return files_[iterator->second];
  }

  std::vector<char> Decompress(const BlockRecord& block) {
    std::vector<char> compressed(block.compressed_size);
    input_.clear();
    input_.seekg(static_cast<std::streamoff>(block.compressed_offset));
    ReadExact(input_, compressed.data(), compressed.size());
    std::vector<char> raw(block.raw_size);
    const std::size_t size = ZSTD_decompress(
        raw.data(), raw.size(), compressed.data(), compressed.size());
    CheckZstd(size, "zstd decompression failed");
    if (size != raw.size()) {
      Fail("decompressed frame has an unexpected size");
    }
    return raw;
  }

  std::uint64_t LineBoundary(const FileRecord& file, std::uint64_t line) {
    if (line == 0) {
      return file.content_offset;
    }
    if (line == file.line_count) {
      return file.content_offset + file.content_size;
    }
    const std::uint64_t target = CheckedAdd(file.newline_base, line);
    auto iterator =
        std::lower_bound(blocks_.begin(), blocks_.end(), target,
                         [](const BlockRecord& block, std::uint64_t value) {
                           return block.newline_prefix < value;
                         });
    if (iterator == blocks_.begin()) {
      Fail("invalid newline prefix index");
    }
    --iterator;
    const std::vector<char> raw = Decompress(*iterator);
    std::uint64_t remaining = target - iterator->newline_prefix;
    for (std::size_t index = 0; index < raw.size(); ++index) {
      if (raw[index] == '\n' && --remaining == 0) {
        const std::uint64_t result = iterator->raw_offset + index + 1;
        if (result < file.content_offset ||
            result > file.content_offset + file.content_size) {
          Fail("newline index escaped file bounds");
        }
        return result;
      }
    }
    Fail("indexed newline was not present in its frame");
  }

  void ExtractGlobal(std::uint64_t left,
                     std::uint64_t right,
                     std::ostream& output) {
    if (left == right) {
      return;
    }
    const std::uint64_t first = left / statistics_.block_size;
    const std::uint64_t last = (right - 1) / statistics_.block_size;
    if (last >= blocks_.size()) {
      Fail("extraction range points outside archive blocks");
    }
    for (std::uint64_t index = first; index <= last; ++index) {
      const BlockRecord& block = blocks_[CheckedSize(index)];
      const std::vector<char> raw = Decompress(block);
      const std::uint64_t block_end = block.raw_offset + block.raw_size;
      const std::uint64_t begin = std::max(left, block.raw_offset);
      const std::uint64_t end = std::min(right, block_end);
      if (begin < end) {
        WriteExact(output, raw.data() + CheckedSize(begin - block.raw_offset),
                   CheckedSize(end - begin));
      }
    }
  }

  std::ifstream input_;
  std::uint64_t archive_size_ = 0;
  std::uint64_t index_offset_ = 0;
  ZstdArchiveStatistics statistics_;
  std::vector<BlockRecord> blocks_;
  std::vector<FileRecord> files_;
  std::string paths_;
  std::unordered_map<std::string, std::size_t> lookup_;
};

ZstdArchiveBuilder::ZstdArchiveBuilder(const std::filesystem::path& output,
                                       std::uint32_t block_size,
                                       int compression_level)
    : implementation_(std::make_unique<Implementation>(output,
                                                       block_size,
                                                       compression_level)) {}

ZstdArchiveBuilder::~ZstdArchiveBuilder() = default;

void ZstdArchiveBuilder::add(const std::filesystem::path& root,
                             std::string_view relative_path) {
  implementation_->Add(root, relative_path);
}

ZstdArchiveStatistics ZstdArchiveBuilder::finish() {
  return implementation_->Finish();
}

ZstdArchive::ZstdArchive(const std::filesystem::path& archive)
    : implementation_(std::make_unique<Implementation>(archive)) {}

ZstdArchive::~ZstdArchive() = default;

const ZstdArchiveStatistics& ZstdArchive::statistics() const {
  return implementation_->Statistics();
}

void ZstdArchive::extract_bytes(std::string_view path,
                                std::uint64_t left,
                                std::uint64_t right,
                                std::ostream& output) {
  implementation_->ExtractBytes(path, left, right, output);
}

void ZstdArchive::extract_lines(std::string_view path,
                                std::uint64_t left,
                                std::uint64_t right,
                                std::ostream& output) {
  implementation_->ExtractLines(path, left, right, output);
}

std::string ZstdVersion() {
  return ZSTD_versionString();
}

void WriteStatisticsJson(std::ostream& output,
                         const ZstdArchiveStatistics& statistics) {
  const double ratio = statistics.logical_bytes == 0
                           ? 0.0
                           : 100.0 *
                                 static_cast<double>(statistics.archive_bytes) /
                                 static_cast<double>(statistics.logical_bytes);
  output << "{\n"
         << "  \"format\": \"zstd-independent-frames-reference-v1\",\n"
         << "  \"zstd_version\": \"" << ZstdVersion() << "\",\n"
         << "  \"compression_level\": " << statistics.compression_level << ",\n"
         << "  \"block_size\": " << statistics.block_size << ",\n"
         << "  \"files\": " << statistics.file_count << ",\n"
         << "  \"blocks\": " << statistics.block_count << ",\n"
         << "  \"logical_bytes\": " << statistics.logical_bytes << ",\n"
         << "  \"compressed_frame_bytes\": "
         << statistics.compressed_frame_bytes << ",\n"
         << "  \"index_bytes\": " << statistics.index_bytes << ",\n"
         << "  \"archive_bytes\": " << statistics.archive_bytes << ",\n"
         << "  \"ratio_percent\": " << ratio << "\n"
         << "}\n";
}

}  // namespace pixie_cli::benchmarks
