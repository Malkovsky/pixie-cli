#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iosfwd>
#include <memory>
#include <string>
#include <string_view>

namespace pixie_cli::benchmarks {

struct ZstdArchiveStatistics {
  std::uint32_t block_size = 0;
  std::uint32_t compression_level = 0;
  std::uint64_t logical_bytes = 0;
  std::uint64_t file_count = 0;
  std::uint64_t block_count = 0;
  std::uint64_t compressed_frame_bytes = 0;
  std::uint64_t index_bytes = 0;
  std::uint64_t archive_bytes = 0;
  std::uint64_t newline_count = 0;
};

class ZstdArchiveBuilder {
 public:
  ZstdArchiveBuilder(const std::filesystem::path& output,
                     std::uint32_t block_size,
                     int compression_level);
  ~ZstdArchiveBuilder();

  ZstdArchiveBuilder(const ZstdArchiveBuilder&) = delete;
  ZstdArchiveBuilder& operator=(const ZstdArchiveBuilder&) = delete;

  void add(const std::filesystem::path& root, std::string_view relative_path);
  ZstdArchiveStatistics finish();

 private:
  class Implementation;
  std::unique_ptr<Implementation> implementation_;
};

class ZstdArchive {
 public:
  explicit ZstdArchive(const std::filesystem::path& archive);
  ~ZstdArchive();

  ZstdArchive(const ZstdArchive&) = delete;
  ZstdArchive& operator=(const ZstdArchive&) = delete;

  const ZstdArchiveStatistics& statistics() const;
  void extract_bytes(std::string_view path,
                     std::uint64_t left,
                     std::uint64_t right,
                     std::ostream& output);
  void extract_lines(std::string_view path,
                     std::uint64_t left,
                     std::uint64_t right,
                     std::ostream& output);

 private:
  class Implementation;
  std::unique_ptr<Implementation> implementation_;
};

std::string ZstdVersion();
void WriteStatisticsJson(std::ostream& output,
                         const ZstdArchiveStatistics& statistics);

}  // namespace pixie_cli::benchmarks
