#include <zlib.h>

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "General/Utf8Path.h"
#include "General/ZipWriter.h"
#include "TestHarness.h"

namespace fs = std::filesystem;
using octarine::ZipWriter;
using octarine::test::Check;
using octarine::test::CheckEq;

namespace {

struct ParsedZipEntry {
  std::string name;
  std::uint16_t flags = 0;
  std::uint16_t method = 0;
  std::uint32_t crc32 = 0;
  std::uint32_t compSize = 0;
  std::uint32_t uncompSize = 0;
  std::string payload;
};

std::uint16_t ReadLe16(const std::uint8_t* p) noexcept {
  return static_cast<std::uint16_t>(static_cast<std::uint16_t>(p[0]) | (static_cast<std::uint16_t>(p[1]) << 8U));
}

std::uint32_t ReadLe32(const std::uint8_t* p) noexcept {
  return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8U) |
         (static_cast<std::uint32_t>(p[2]) << 16U) | (static_cast<std::uint32_t>(p[3]) << 24U);
}

std::string ReadWholeFile(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  return {(std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()};
}

bool InflateRaw(const std::uint8_t* src, std::size_t srcSize, std::size_t expectedSize, std::string& out) {
  z_stream strm{};
  if (::inflateInit2(&strm, -MAX_WBITS) != Z_OK) {
    return false;
  }
  out.resize(expectedSize);
  strm.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(src));
  strm.avail_in = static_cast<uInt>(srcSize);
  strm.next_out = reinterpret_cast<Bytef*>(out.data());
  strm.avail_out = static_cast<uInt>(expectedSize);
  const int rc = ::inflate(&strm, Z_FINISH);
  const auto totalOut = static_cast<std::size_t>(strm.total_out);
  const uInt remIn = strm.avail_in;
  ::inflateEnd(&strm);
  return rc == Z_STREAM_END && totalOut == expectedSize && remIn == 0U;
}

bool ParseAndVerifyZip(const fs::path& zipPath, std::unordered_map<std::string, ParsedZipEntry>& outEntries) {
  outEntries.clear();
  const std::string bytes = ReadWholeFile(zipPath);
  if (bytes.size() < 22U) return false;

  const auto* p = reinterpret_cast<const std::uint8_t*>(bytes.data());
  const std::size_t eocdOffset = bytes.size() - 22U;
  if (ReadLe32(p + eocdOffset) != 0x06054b50U) return false;

  const std::uint16_t countDisk = ReadLe16(p + eocdOffset + 8U);
  const std::uint16_t countTotal = ReadLe16(p + eocdOffset + 10U);
  const std::uint32_t cdSize = ReadLe32(p + eocdOffset + 12U);
  const std::uint32_t cdOffset = ReadLe32(p + eocdOffset + 16U);
  if (countDisk != countTotal) return false;
  if (static_cast<std::size_t>(cdOffset) + cdSize != eocdOffset) return false;

  std::size_t cursor = cdOffset;
  for (std::uint16_t i = 0; i < countTotal; ++i) {
    if (cursor + 46U > eocdOffset || ReadLe32(p + cursor) != 0x02014b50U) return false;
    ParsedZipEntry entry{};
    entry.flags = ReadLe16(p + cursor + 8U);
    entry.method = ReadLe16(p + cursor + 10U);
    entry.crc32 = ReadLe32(p + cursor + 16U);
    entry.compSize = ReadLe32(p + cursor + 20U);
    entry.uncompSize = ReadLe32(p + cursor + 24U);
    const std::uint16_t nameLen = ReadLe16(p + cursor + 28U);
    const std::uint16_t extraLen = ReadLe16(p + cursor + 30U);
    const std::uint16_t commentLen = ReadLe16(p + cursor + 32U);
    const std::uint32_t localOffset = ReadLe32(p + cursor + 42U);
    if (cursor + 46U + nameLen + extraLen + commentLen > eocdOffset) return false;
    entry.name.assign(reinterpret_cast<const char*>(p + cursor + 46U), nameLen);
    cursor += 46U + nameLen + extraLen + commentLen;

    if (static_cast<std::size_t>(localOffset) + 30U > cdOffset) return false;
    if (ReadLe32(p + localOffset) != 0x04034b50U) return false;
    const std::uint16_t localNameLen = ReadLe16(p + localOffset + 26U);
    const std::uint16_t localExtraLen = ReadLe16(p + localOffset + 28U);
    const std::size_t dataOffset = static_cast<std::size_t>(localOffset) + 30U + localNameLen + localExtraLen;
    if (dataOffset + entry.compSize > cdOffset) return false;

    if (entry.method == 0U) {
      entry.payload.assign(reinterpret_cast<const char*>(p + dataOffset), entry.compSize);
    } else if (entry.method == 8U) {
      if (!InflateRaw(p + dataOffset, entry.compSize, entry.uncompSize, entry.payload)) {
        return false;
      }
    } else {
      return false;
    }

    const uLong actualCrc = entry.payload.empty() ? 0UL
                                                  : ::crc32(0L, reinterpret_cast<const Bytef*>(entry.payload.data()),
                                                            static_cast<uInt>(entry.payload.size()));
    if (static_cast<std::uint32_t>(actualCrc) != entry.crc32) return false;
    outEntries.emplace(entry.name, std::move(entry));
  }
  return cursor == eocdOffset;
}

void TestEmptyAndInvalidEntries(const fs::path& rootDir) {
  const fs::path emptyZip = rootDir / "empty.zip";
  ZipWriter zip;
  std::string err;
  Check(zip.Open(octarine::PathToUtf8(emptyZip), &err), "ZipWriter opens empty archive");
  Check(!zip.AddString("", "x", &err), "ZipWriter rejects empty entry name");
  Check(!zip.AddString("/abs.txt", "x", &err), "ZipWriter rejects leading slash");
  Check(!zip.AddString("../escape.txt", "x", &err), "ZipWriter rejects parent traversal");
  Check(!zip.AddString("sub/../escape.txt", "x", &err), "ZipWriter rejects embedded traversal");
  Check(zip.Finalize(&err), "ZipWriter finalizes empty archive");
  CheckEq(zip.EntryCount(), static_cast<std::size_t>(0), "empty archive has 0 entries");

  std::unordered_map<std::string, ParsedZipEntry> parsed;
  Check(ParseAndVerifyZip(emptyZip, parsed), "empty archive parses with valid EOCD");
  CheckEq(parsed.size(), static_cast<std::size_t>(0), "parsed empty archive has 0 entries");
}

void TestSingleAndMultiEntry(const fs::path& rootDir) {
  const fs::path singleZip = rootDir / "single.zip";
  {
    ZipWriter zip;
    Check(zip.Open(octarine::PathToUtf8(singleZip)), "ZipWriter opens single-entry archive");
    Check(zip.AddString("hello.txt", "Hello Octarine!"), "ZipWriter adds single text entry");
    Check(zip.Finalize(), "ZipWriter finalizes single-entry archive");
  }
  std::unordered_map<std::string, ParsedZipEntry> parsed;
  Check(ParseAndVerifyZip(singleZip, parsed), "single-entry zip validates");
  CheckEq(parsed.size(), static_cast<std::size_t>(1), "single-entry zip has 1 entry");
  CheckEq(parsed["hello.txt"].payload, std::string("Hello Octarine!"), "single-entry payload matches");

  // Multi-entry: compressible text, empty entry, and incompressible binary.
  const fs::path multiZip = rootDir / "multi.zip";
  std::string compressible(2048U, 'A');
  compressible += "tail-marker";

  std::string binaryData(64U, '\0');
  std::uint32_t state = 0x12345678U;
  for (char& ch : binaryData) {
    state = state * 1664525U + 1013904223U;
    ch = static_cast<char>((state >> 16U) & 0xFFU);
  }

  {
    ZipWriter zip;
    Check(zip.Open(octarine::PathToUtf8(multiZip)), "ZipWriter opens multi-entry archive");
    Check(zip.AddString("logs/engine.log", compressible), "adds compressible text entry");
    Check(zip.AddString("empty.txt", ""), "adds empty entry");
    Check(zip.AddBytes("bin\\blob.dat", binaryData.data(), binaryData.size()), "adds binary entry with backslash norm");
    Check(zip.Finalize(), "finalizes multi-entry archive");
  }

  Check(ParseAndVerifyZip(multiZip, parsed), "multi-entry zip validates CRC32 + inflate");
  CheckEq(parsed.size(), static_cast<std::size_t>(3), "multi-entry zip has 3 entries");
  CheckEq(parsed["logs/engine.log"].method, static_cast<std::uint16_t>(8U), "compressible text uses Deflate (8)");
  Check(parsed["logs/engine.log"].compSize < parsed["logs/engine.log"].uncompSize, "deflated size < uncompressed size");
  CheckEq(parsed["logs/engine.log"].payload, compressible, "deflated text round-trips identically");
  CheckEq(parsed["empty.txt"].method, static_cast<std::uint16_t>(0U), "empty entry uses Store (0)");
  CheckEq(parsed["empty.txt"].payload, std::string(""), "empty entry round-trips empty");
  CheckEq(parsed["bin/blob.dat"].method, static_cast<std::uint16_t>(0U), "incompressible binary falls back to Store");
  CheckEq(parsed["bin/blob.dat"].payload, binaryData, "binary entry round-trips identically");
  Check((parsed["logs/engine.log"].flags & 0x0800U) != 0U, "UTF-8 general purpose bit 11 is set");
}

void TestUtf8Paths(const fs::path& rootDir) {
  const std::string utf8Name =
      "T\xC3\xABst_\xD0\x9F\xD0\xBE\xD0\xBB\xD1\x8C\xD0\xB7\xD0\xBE\xD0\xB2\xD0\xB0\xD1\x82\xD0\xB5\xD0\xBB\xD1\x8C_"
      "\xE3\x83\x86\xE3\x82\xB9\xE3\x83\x88";
  const fs::path utf8Zip = rootDir / octarine::Utf8Path(utf8Name) / octarine::Utf8Path(utf8Name + ".zip");
  const std::string entryPath = utf8Name + "/notes.txt";
  const std::string body = "UTF-8 payload: " + utf8Name;

  ZipWriter zip;
  Check(zip.Open(octarine::PathToUtf8(utf8Zip)), "ZipWriter opens non-ASCII UTF-8 archive path");
  Check(zip.AddString(entryPath, body), "ZipWriter adds non-ASCII UTF-8 entry name");
  Check(zip.Finalize(), "ZipWriter finalizes non-ASCII UTF-8 archive");

  std::unordered_map<std::string, ParsedZipEntry> parsed;
  Check(ParseAndVerifyZip(utf8Zip, parsed), "non-ASCII UTF-8 archive parses and validates");
  Check(parsed.contains(entryPath), "parsed archive preserves UTF-8 entry name");
  if (parsed.contains(entryPath)) {
    CheckEq(parsed[entryPath].payload, body, "UTF-8 entry payload matches");
    Check((parsed[entryPath].flags & 0x0800U) != 0U, "UTF-8 bit 11 set on non-ASCII entry");
  }
}

}  // namespace

OCTARINE_TEST_SUITE(ZipWriterTest) {
  const fs::path rootDir = fs::temp_directory_path() / "octarine-zip-writer-test";
  std::error_code ec;
  fs::remove_all(rootDir, ec);

  TestEmptyAndInvalidEntries(rootDir);
  TestSingleAndMultiEntry(rootDir);
  TestUtf8Paths(rootDir);

  fs::remove_all(rootDir, ec);
  return octarine::test::Result();
}
