#include "General/ZipWriter.h"

#include <zlib.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <exception>
#include <filesystem>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "General/Utf8Path.h"

namespace octarine {

namespace {

constexpr std::uint32_t kLocalFileHeaderSig = 0x04034b50U;
constexpr std::uint32_t kCentralDirHeaderSig = 0x02014b50U;
constexpr std::uint32_t kEndOfCentralDirSig = 0x06054b50U;
constexpr std::uint16_t kVersionNeeded = 20U;
constexpr std::uint16_t kVersionMadeBy = 20U;
constexpr std::uint16_t kFlagUtf8 = 0x0800U;
constexpr std::uint16_t kMethodStore = 0U;
constexpr std::uint16_t kMethodDeflate = 8U;
constexpr std::size_t kMaxEntriesZip32 = 65535U;
constexpr std::size_t kMaxNameBytes = 65535U;

void SetError(std::string* outError, const std::string& msg) {
  if (outError != nullptr) {
    *outError = msg;
  }
}

void AppendLe16(std::string& out, std::uint16_t v) {
  const auto u = static_cast<unsigned int>(v);
  out.push_back(static_cast<char>(u & 0xFFU));
  out.push_back(static_cast<char>((u >> 8U) & 0xFFU));
}

void AppendLe32(std::string& out, std::uint32_t v) {
  out.push_back(static_cast<char>(v & 0xFFU));
  out.push_back(static_cast<char>((v >> 8U) & 0xFFU));
  out.push_back(static_cast<char>((v >> 16U) & 0xFFU));
  out.push_back(static_cast<char>((v >> 24U) & 0xFFU));
}

std::pair<std::uint16_t, std::uint16_t> CurrentDosDateTime() noexcept {
  const auto now = std::chrono::system_clock::now();
  const std::time_t tt = std::chrono::system_clock::to_time_t(now);
  std::tm tmBuf{};
#if defined(_WIN32)
  localtime_s(&tmBuf, &tt);
#else
  localtime_r(&tt, &tmBuf);
#endif
  const auto year = static_cast<unsigned int>(std::clamp(tmBuf.tm_year + 1900, 1980, 2107));
  const auto month = static_cast<unsigned int>(std::clamp(tmBuf.tm_mon + 1, 1, 12));
  const auto day = static_cast<unsigned int>(std::clamp(tmBuf.tm_mday, 1, 31));
  const auto hour = static_cast<unsigned int>(std::clamp(tmBuf.tm_hour, 0, 23));
  const auto minute = static_cast<unsigned int>(std::clamp(tmBuf.tm_min, 0, 59));
  const auto second = static_cast<unsigned int>(std::clamp(tmBuf.tm_sec, 0, 59));

  const auto dosTime = static_cast<std::uint16_t>((hour << 11U) | (minute << 5U) | (second / 2U));
  const auto dosDate = static_cast<std::uint16_t>(((year - 1980U) << 9U) | (month << 5U) | day);
  return {dosTime, dosDate};
}

std::uint32_t ComputeCrc32Chunked(const void* data, std::size_t size) noexcept {
  if (size == 0 || data == nullptr) {
    return 0U;
  }
  const auto* ptr = static_cast<const Bytef*>(data);
  uLong crc = ::crc32(0L, Z_NULL, 0);
  std::size_t remaining = size;
  constexpr auto kMaxChunk = static_cast<std::size_t>(std::numeric_limits<uInt>::max());
  while (remaining > 0) {
    const auto chunk = static_cast<uInt>(std::min(remaining, kMaxChunk));
    crc = ::crc32(crc, ptr, chunk);
    ptr += chunk;
    remaining -= chunk;
  }
  return static_cast<std::uint32_t>(crc);
}

bool ValidateAndNormalizeEntryName(std::string_view rawName, std::string& normalized, std::string* outError) {
  if (rawName.empty() || rawName.size() > kMaxNameBytes) {
    SetError(outError, "zip entry name is empty or exceeds 65535 bytes");
    return false;
  }
  if (rawName.find('\0') != std::string_view::npos) {
    SetError(outError, "zip entry name contains null byte");
    return false;
  }
  normalized.assign(rawName.begin(), rawName.end());
  std::replace(normalized.begin(), normalized.end(), '\\', '/');
  if (normalized.front() == '/' || normalized.back() == '/') {
    SetError(outError, "zip entry name must be a relative file path");
    return false;
  }
  std::size_t pos = 0;
  while (pos <= normalized.size()) {
    const std::size_t slash = normalized.find('/', pos);
    const std::string_view segment = (slash == std::string::npos)
                                         ? std::string_view(normalized).substr(pos)
                                         : std::string_view(normalized).substr(pos, slash - pos);
    if (segment.empty() || segment == "." || segment == "..") {
      SetError(outError, "zip entry name contains invalid path segment");
      return false;
    }
    if (slash == std::string::npos) break;
    pos = slash + 1;
  }
  return true;
}

bool DeflateRaw(const void* data, std::size_t size, std::vector<std::uint8_t>& outCompressed) {
  if (size == 0 || data == nullptr) {
    return false;
  }
  z_stream strm{};
  if (::deflateInit2(&strm, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
    return false;
  }

  const uLong bound = ::deflateBound(&strm, static_cast<uLong>(size));
  if (bound > std::numeric_limits<uInt>::max()) {
    ::deflateEnd(&strm);
    return false;
  }
  outCompressed.resize(static_cast<std::size_t>(bound));
  strm.next_in = const_cast<Bytef*>(static_cast<const Bytef*>(data));
  strm.avail_in = static_cast<uInt>(size);
  strm.next_out = outCompressed.data();
  strm.avail_out = static_cast<uInt>(outCompressed.size());

  const int rc = ::deflate(&strm, Z_FINISH);
  const auto totalOut = static_cast<std::size_t>(strm.total_out);
  ::deflateEnd(&strm);

  if (rc != Z_STREAM_END || totalOut >= size) {
    outCompressed.clear();
    return false;
  }
  outCompressed.resize(totalOut);
  return true;
}

std::string EncodeLocalHeader(const std::string& name, std::uint16_t method, std::uint16_t modTime,
                              std::uint16_t modDate, std::uint32_t crc, std::uint32_t compSize,
                              std::uint32_t uncompSize) {
  std::string buf;
  buf.reserve(30U + name.size());
  AppendLe32(buf, kLocalFileHeaderSig);
  AppendLe16(buf, kVersionNeeded);
  AppendLe16(buf, kFlagUtf8);
  AppendLe16(buf, method);
  AppendLe16(buf, modTime);
  AppendLe16(buf, modDate);
  AppendLe32(buf, crc);
  AppendLe32(buf, compSize);
  AppendLe32(buf, uncompSize);
  AppendLe16(buf, static_cast<std::uint16_t>(name.size()));
  AppendLe16(buf, 0U);
  buf.append(name);
  return buf;
}

std::string EncodeCentralDirHeader(const std::string& name, std::uint16_t method, std::uint16_t modTime,
                                   std::uint16_t modDate, std::uint32_t crc, std::uint32_t compSize,
                                   std::uint32_t uncompSize, std::uint32_t localOffset) {
  std::string buf;
  buf.reserve(46U + name.size());
  AppendLe32(buf, kCentralDirHeaderSig);
  AppendLe16(buf, kVersionMadeBy);
  AppendLe16(buf, kVersionNeeded);
  AppendLe16(buf, kFlagUtf8);
  AppendLe16(buf, method);
  AppendLe16(buf, modTime);
  AppendLe16(buf, modDate);
  AppendLe32(buf, crc);
  AppendLe32(buf, compSize);
  AppendLe32(buf, uncompSize);
  AppendLe16(buf, static_cast<std::uint16_t>(name.size()));
  AppendLe16(buf, 0U);
  AppendLe16(buf, 0U);
  AppendLe16(buf, 0U);
  AppendLe16(buf, 0U);
  AppendLe32(buf, 0U);
  AppendLe32(buf, localOffset);
  buf.append(name);
  return buf;
}

std::string EncodeEocd(std::uint16_t entryCount, std::uint32_t cdSize, std::uint32_t cdOffset) {
  std::string buf;
  buf.reserve(22U);
  AppendLe32(buf, kEndOfCentralDirSig);
  AppendLe16(buf, 0U);
  AppendLe16(buf, 0U);
  AppendLe16(buf, entryCount);
  AppendLe16(buf, entryCount);
  AppendLe32(buf, cdSize);
  AppendLe32(buf, cdOffset);
  AppendLe16(buf, 0U);
  return buf;
}

}  // namespace

ZipWriter::~ZipWriter() {
  if (file_.is_open() && !finalized_) {
    try {
      static_cast<void>(Finalize(nullptr));
    } catch (const std::exception& e) {
      std::fprintf(stderr, "ZipWriter destructor Finalize error: %s\n", e.what());
    } catch (...) {
      std::fputs("ZipWriter destructor Finalize unknown error\n", stderr);
    }
  }
}

ZipWriter::ZipWriter(ZipWriter&& other) noexcept
    : file_(std::move(other.file_)),
      entries_(std::move(other.entries_)),
      bytes_written_(other.bytes_written_),
      finalized_(other.finalized_) {
  other.bytes_written_ = 0;
  other.finalized_ = true;
}

ZipWriter& ZipWriter::operator=(ZipWriter&& other) noexcept {
  if (this != &other) {
    if (file_.is_open() && !finalized_) {
      try {
        static_cast<void>(Finalize(nullptr));
      } catch (const std::exception& e) {
        std::fprintf(stderr, "ZipWriter move-assign Finalize error: %s\n", e.what());
      } catch (...) {
        std::fputs("ZipWriter move-assign Finalize unknown error\n", stderr);
      }
    }
    file_ = std::move(other.file_);
    entries_ = std::move(other.entries_);
    bytes_written_ = other.bytes_written_;
    finalized_ = other.finalized_;
    other.bytes_written_ = 0;
    other.finalized_ = true;
  }
  return *this;
}

bool ZipWriter::Open(const std::string& outputPath, std::string* outError) {
  if (outputPath.empty()) {
    SetError(outError, "zip output path is empty");
    return false;
  }
  if (file_.is_open()) {
    file_.close();
  }
  entries_.clear();
  bytes_written_ = 0;
  finalized_ = false;

  const std::filesystem::path target = Utf8Path(outputPath);
  if (target.has_parent_path()) {
    std::error_code ec;
    std::filesystem::create_directories(target.parent_path(), ec);
    if (ec) {
      SetError(outError, "failed to create parent directory: " + ec.message());
      return false;
    }
  }

  file_.open(target, std::ios::binary | std::ios::trunc);
  if (!file_.is_open()) {
    SetError(outError, "failed to open zip file for writing: " + outputPath);
    return false;
  }
  return true;
}

bool ZipWriter::WriteRaw(const void* data, std::size_t size, std::string* outError) {
  if (size == 0) {
    return true;
  }
  file_.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
  if (!file_.good()) {
    SetError(outError, "zip write failed");
    return false;
  }
  bytes_written_ += size;
  return true;
}

bool ZipWriter::AddBytes(std::string_view entryName, const void* data, std::size_t size, std::string* outError) {
  if (!IsOpen()) {
    SetError(outError, "zip archive is not open");
    return false;
  }
  if (entries_.size() >= kMaxEntriesZip32) {
    SetError(outError, "zip archive exceeds 65535 entry limit");
    return false;
  }
  if (size > 0 && data == nullptr) {
    SetError(outError, "zip entry data pointer is null for non-empty size");
    return false;
  }
  constexpr std::uint64_t kMaxZip32Bytes = std::numeric_limits<std::uint32_t>::max();
  if (size > kMaxZip32Bytes || bytes_written_ > kMaxZip32Bytes) {
    SetError(outError, "zip entry or archive exceeds 32-bit zip limit");
    return false;
  }

  std::string normalizedName;
  if (!ValidateAndNormalizeEntryName(entryName, normalizedName, outError)) {
    return false;
  }

  const auto [dosTime, dosDate] = CurrentDosDateTime();
  const std::uint32_t crc = ComputeCrc32Chunked(data, size);

  std::vector<std::uint8_t> deflated;
  const bool useDeflate = (size > 0) && DeflateRaw(data, size, deflated);
  const std::uint16_t method = useDeflate ? kMethodDeflate : kMethodStore;
  const void* payloadPtr = useDeflate ? static_cast<const void*>(deflated.data()) : data;
  const std::size_t payloadSize = useDeflate ? deflated.size() : size;

  const auto localOffset = static_cast<std::uint32_t>(bytes_written_);
  const std::string header =
      EncodeLocalHeader(normalizedName, method, dosTime, dosDate, crc, static_cast<std::uint32_t>(payloadSize),
                        static_cast<std::uint32_t>(size));
  if (!WriteRaw(header.data(), header.size(), outError) || !WriteRaw(payloadPtr, payloadSize, outError)) {
    return false;
  }

  entries_.push_back(EntryRecord{
      .name = std::move(normalizedName),
      .crc32 = crc,
      .compressedSize = static_cast<std::uint32_t>(payloadSize),
      .uncompressedSize = static_cast<std::uint32_t>(size),
      .localHeaderOffset = localOffset,
      .compressionMethod = method,
      .modTime = dosTime,
      .modDate = dosDate,
  });
  return true;
}

bool ZipWriter::AddString(std::string_view entryName, std::string_view content, std::string* outError) {
  return AddBytes(entryName, content.data(), content.size(), outError);
}

bool ZipWriter::Finalize(std::string* outError) {
  if (!file_.is_open()) {
    SetError(outError, "zip archive is not open");
    return false;
  }
  if (finalized_) {
    return true;
  }

  constexpr std::uint64_t kMaxZip32Bytes = std::numeric_limits<std::uint32_t>::max();
  if (bytes_written_ > kMaxZip32Bytes) {
    SetError(outError, "zip central directory offset exceeds 32-bit limit");
    return false;
  }

  const auto cdOffset = static_cast<std::uint32_t>(bytes_written_);
  std::uint64_t cdSize = 0;
  for (const auto& entry : entries_) {
    const std::string cdHeader =
        EncodeCentralDirHeader(entry.name, entry.compressionMethod, entry.modTime, entry.modDate, entry.crc32,
                               entry.compressedSize, entry.uncompressedSize, entry.localHeaderOffset);
    if (!WriteRaw(cdHeader.data(), cdHeader.size(), outError)) {
      return false;
    }
    cdSize += cdHeader.size();
  }

  if (cdSize > kMaxZip32Bytes) {
    SetError(outError, "zip central directory size exceeds 32-bit limit");
    return false;
  }

  const std::string eocd =
      EncodeEocd(static_cast<std::uint16_t>(entries_.size()), static_cast<std::uint32_t>(cdSize), cdOffset);
  if (!WriteRaw(eocd.data(), eocd.size(), outError)) {
    return false;
  }

  file_.flush();
  const bool ok = file_.good();
  file_.close();
  finalized_ = true;
  if (!ok) {
    SetError(outError, "failed to flush zip archive");
  }
  return ok;
}

}  // namespace octarine
