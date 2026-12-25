#pragma once

#include <cstddef>
#include <cstdint>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

namespace octarine {

// Compact, MIT-clean PKZIP archive writer backed by ZLIB::ZLIB (raw deflate + CRC32).
// Sets general-purpose bit 11 (UTF-8 filenames) and falls back to Store (method 0) when
// an entry is empty or deflation does not shrink the payload.
class ZipWriter {
 public:
  ZipWriter() = default;
  ~ZipWriter();

  ZipWriter(const ZipWriter&) = delete;
  ZipWriter& operator=(const ZipWriter&) = delete;
  ZipWriter(ZipWriter&&) noexcept;
  ZipWriter& operator=(ZipWriter&&) noexcept;

  // Opens a new archive at `outputPath` (UTF-8). Creates missing parent directories.
  [[nodiscard]] bool Open(const std::string& outputPath, std::string* outError = nullptr);

  // Appends an entry with raw bytes. `entryName` must be a non-empty relative UTF-8 path
  // (backslashes are normalized to '/'). Rejects leading slashes and '..' segments.
  [[nodiscard]] bool AddBytes(std::string_view entryName, const void* data, std::size_t size,
                              std::string* outError = nullptr);

  // Convenience overload for UTF-8 text or string-backed byte buffers.
  [[nodiscard]] bool AddString(std::string_view entryName, std::string_view content, std::string* outError = nullptr);

  // Writes the central directory and End of Central Directory (EOCD) record, then closes.
  [[nodiscard]] bool Finalize(std::string* outError = nullptr);

  [[nodiscard]] bool IsOpen() const noexcept { return file_.is_open() && !finalized_; }
  [[nodiscard]] std::size_t EntryCount() const noexcept { return entries_.size(); }

 private:
  struct EntryRecord {
    std::string name;
    std::uint32_t crc32 = 0;
    std::uint32_t compressedSize = 0;
    std::uint32_t uncompressedSize = 0;
    std::uint32_t localHeaderOffset = 0;
    std::uint16_t compressionMethod = 0;
    std::uint16_t modTime = 0;
    std::uint16_t modDate = 0;
  };

  bool WriteRaw(const void* data, std::size_t size, std::string* outError);

  std::ofstream file_;
  std::vector<EntryRecord> entries_;
  std::uint64_t bytes_written_ = 0;
  bool finalized_ = false;
};

}  // namespace octarine
