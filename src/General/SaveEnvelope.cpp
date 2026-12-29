#include "General/SaveEnvelope.h"

#include <zlib.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <limits>
#include <random>
#include <span>
#include <string>
#include <string_view>

#include "Crypto/Hash.h"
#include "Crypto/KeyDerivation.h"

namespace octarine {

namespace {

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

void AppendLe64(std::string& out, std::uint64_t v) {
  for (unsigned shift = 0; shift < 64; shift += 8) {
    out.push_back(static_cast<char>((v >> shift) & 0xFFU));
  }
}

std::uint16_t ReadLe16(const std::uint8_t* p) noexcept {
  return static_cast<std::uint16_t>(static_cast<unsigned int>(p[0]) | (static_cast<unsigned int>(p[1]) << 8U));
}

std::uint32_t ReadLe32(const std::uint8_t* p) noexcept {
  return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8U) |
         (static_cast<std::uint32_t>(p[2]) << 16U) | (static_cast<std::uint32_t>(p[3]) << 24U);
}

std::uint64_t ReadLe64(const std::uint8_t* p) noexcept {
  std::uint64_t v = 0;
  for (unsigned i = 0; i < 8; ++i) {
    v |= static_cast<std::uint64_t>(p[i]) << (i * 8U);
  }
  return v;
}

std::uint32_t ComputeCrc32(const void* data, std::size_t size) noexcept {
  if (size == 0 || data == nullptr) {
    return 0;
  }
  const uLong crc = ::crc32(0L, static_cast<const Bytef*>(data), static_cast<uInt>(size));
  return static_cast<std::uint32_t>(crc);
}

std::array<std::uint8_t, 16> GenerateRandomSalt() {
  std::random_device rd;
  std::array<std::uint32_t, 4> raw{};
  for (auto& word : raw) {
    word = rd();
  }
  const auto nowNs = static_cast<std::uint64_t>(std::chrono::high_resolution_clock::now().time_since_epoch().count());
  const std::uint64_t lo = octarine::crypto::Fnv1a64(raw.data(), 8, octarine::crypto::kFnv1aOffsetBasis64 ^ nowNs);
  const std::uint64_t hi = octarine::crypto::Fnv1a64(
      raw.data() + 2, 8, octarine::crypto::kFnv1aOffsetBasis64 ^ (nowNs + 0x9e3779b97f4a7c15ULL));
  std::array<std::uint8_t, 16> salt{};
  std::memcpy(salt.data(), &lo, 8);
  std::memcpy(salt.data() + 8, &hi, 8);
  return salt;
}

bool ConstantTimeEqual16(const std::uint8_t* a, const std::uint8_t* b) noexcept {
  std::uint8_t diff = 0;
  for (std::size_t i = 0; i < 16; ++i) {
    diff |= static_cast<std::uint8_t>(a[i] ^ b[i]);
  }
  return diff == 0;
}

std::uint64_t CurrentUtcEpochSeconds() noexcept {
  const auto now = std::chrono::system_clock::now().time_since_epoch();
  const auto secs = std::chrono::duration_cast<std::chrono::seconds>(now).count();
  return secs > 0 ? static_cast<std::uint64_t>(secs) : 0ULL;
}

bool CompressZlib(std::string_view input, int level, std::string& out, std::string* outError) {
  if (input.size() > static_cast<std::size_t>(std::numeric_limits<uLong>::max())) {
    SetError(outError, "input exceeds zlib uLong maximum");
    return false;
  }
  const auto srcLen = static_cast<uLong>(input.size());
  uLongf dstLen = ::compressBound(srcLen);
  if (dstLen < srcLen) {
    SetError(outError, "zlib compressBound overflow");
    return false;
  }
  out.resize(static_cast<std::size_t>(dstLen));
  const auto* srcPtr =
      input.empty() ? reinterpret_cast<const Bytef*>("") : reinterpret_cast<const Bytef*>(input.data());
  const int rc = ::compress2(reinterpret_cast<Bytef*>(out.data()), &dstLen, srcPtr, srcLen, level);
  if (rc != Z_OK) {
    out.clear();
    SetError(outError, "zlib compression failed with code " + std::to_string(rc));
    return false;
  }
  out.resize(static_cast<std::size_t>(dstLen));
  return true;
}

bool DecompressZlib(const std::uint8_t* src, std::size_t srcSize, std::size_t expectedSize, std::string& out,
                    std::string* outError) {
  if (srcSize == 0 || src == nullptr) {
    SetError(outError, "empty compressed zlib stream");
    return false;
  }
  z_stream strm{};
  if (::inflateInit(&strm) != Z_OK) {
    SetError(outError, "zlib inflateInit failed");
    return false;
  }

  std::array<Bytef, 1> dummyOut{};
  if (expectedSize == 0) {
    out.clear();
    strm.next_out = dummyOut.data();
    strm.avail_out = static_cast<uInt>(dummyOut.size());
  } else {
    out.resize(expectedSize);
    strm.next_out = reinterpret_cast<Bytef*>(out.data());
    strm.avail_out = static_cast<uInt>(expectedSize);
  }
  strm.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(src));
  strm.avail_in = static_cast<uInt>(srcSize);

  const int rc = ::inflate(&strm, Z_FINISH);
  const uLong totalOut = strm.total_out;
  const uInt remainingIn = strm.avail_in;
  ::inflateEnd(&strm);

  if (rc != Z_STREAM_END || totalOut != static_cast<uLong>(expectedSize) || remainingIn != 0) {
    out.clear();
    SetError(outError, "zlib decompression failed or size mismatch");
    return false;
  }
  return true;
}

SaveEnvelopeError ParseAndValidateHeaderPrefix(std::string_view bytes, SaveEnvelopeHeader& out,
                                               std::size_t maxMetaBytes, std::string* outError) {
  if (bytes.size() < kSaveEnvelopeHeaderSize) {
    SetError(outError, "save file shorter than 56-byte OCSV header");
    return SaveEnvelopeError::InvalidFormat;
  }
  const auto* p = reinterpret_cast<const std::uint8_t*>(bytes.data());
  if (std::memcmp(p, kSaveEnvelopeMagic.data(), kSaveEnvelopeMagic.size()) != 0) {
    SetError(outError, "invalid OCSV magic");
    return SaveEnvelopeError::InvalidFormat;
  }

  out.envelopeVersion = ReadLe16(p + 4);
  out.flags = ReadLe16(p + 6);
  out.schemaVersion = ReadLe32(p + 8);
  out.timestampUtc = ReadLe64(p + 12);
  out.uncompressedSize = ReadLe32(p + 20);
  out.compressedSize = ReadLe32(p + 24);
  out.metaSize = ReadLe32(p + 28);
  out.metaCrc32 = ReadLe32(p + 32);
  out.payloadCrc32 = ReadLe32(p + 36);
  std::memcpy(out.salt.data(), p + 40, out.salt.size());

  if (out.envelopeVersion != kSaveEnvelopeVersion) {
    SetError(outError, "unsupported OCSV envelope version " + std::to_string(out.envelopeVersion));
    return SaveEnvelopeError::UnsupportedVersion;
  }
  const auto flags = static_cast<unsigned int>(out.flags);
  if ((flags & ~static_cast<unsigned int>(kSaveFlagKnownMask)) != 0U ||
      (flags & static_cast<unsigned int>(kSaveFlagEncrypted)) != 0U) {
    SetError(outError, "unsupported OCSV envelope flags");
    return SaveEnvelopeError::UnsupportedVersion;
  }
  if (out.metaSize > maxMetaBytes) {
    SetError(outError, "metadata size exceeds limit");
    return SaveEnvelopeError::TooLarge;
  }
  if (((out.flags & kSaveFlagHasMeta) != 0) != (out.metaSize != 0)) {
    SetError(outError, "metadata flag disagrees with metadata size");
    return SaveEnvelopeError::Corrupt;
  }
  return SaveEnvelopeError::Ok;
}

SaveEnvelopeError VerifyMac(std::string_view fileBytes, const SaveEnvelopeHeader& header,
                            const SaveEnvelopeUnpackOptions& opts, std::string* outError) {
  const bool hasMac = (header.flags & kSaveFlagKeyedMac) != 0;
  if (!hasMac) {
    if (opts.requireSignature) {
      SetError(outError, "unsigned save rejected");
      return SaveEnvelopeError::Tampered;
    }
    return SaveEnvelopeError::Ok;
  }

  const auto key = opts.key.has_value() ? *opts.key : octarine::crypto::GetActivePackageKey();
  const std::size_t signedBytes = fileBytes.size() - kSaveEnvelopeTrailerSize;
  const std::span<const std::uint8_t, 16> saltSpan(header.salt.data(), header.salt.size());
  const auto expectedMac = octarine::crypto::ComputeKeyedMac128(key, saltSpan, fileBytes.data(), signedBytes);
  const auto* actualMac = reinterpret_cast<const std::uint8_t*>(fileBytes.data()) + signedBytes;
  if (!ConstantTimeEqual16(expectedMac.data(), actualMac)) {
    SetError(outError, "save signature verification failed");
    return SaveEnvelopeError::Tampered;
  }
  return SaveEnvelopeError::Ok;
}

SaveEnvelopeError VerifyMetaCrcAndExtract(const std::uint8_t* metaPtr, const SaveEnvelopeHeader& header,
                                          std::string& outMeta, std::string* outError) {
  if (header.metaSize == 0) {
    if (header.metaCrc32 != 0) {
      SetError(outError, "non-zero meta CRC32 on empty metadata");
      return SaveEnvelopeError::Corrupt;
    }
    outMeta.clear();
    return SaveEnvelopeError::Ok;
  }
  const std::uint32_t actualCrc = ComputeCrc32(metaPtr, header.metaSize);
  if (actualCrc != header.metaCrc32) {
    SetError(outError, "metadata CRC32 mismatch");
    return SaveEnvelopeError::Corrupt;
  }
  outMeta.assign(reinterpret_cast<const char*>(metaPtr), header.metaSize);
  return SaveEnvelopeError::Ok;
}

void WriteHeader(std::string& out, const SaveEnvelopeHeader& h) {
  out.append(kSaveEnvelopeMagic.data(), kSaveEnvelopeMagic.size());
  AppendLe16(out, h.envelopeVersion);
  AppendLe16(out, h.flags);
  AppendLe32(out, h.schemaVersion);
  AppendLe64(out, h.timestampUtc);
  AppendLe32(out, h.uncompressedSize);
  AppendLe32(out, h.compressedSize);
  AppendLe32(out, h.metaSize);
  AppendLe32(out, h.metaCrc32);
  AppendLe32(out, h.payloadCrc32);
  out.append(reinterpret_cast<const char*>(h.salt.data()), h.salt.size());
}

void BuildAndSignEnvelope(std::string_view storedPayload, std::size_t uncompressedSize, std::string_view meta,
                          const SaveEnvelopePackOptions& opts, std::string& outBytes) {
  SaveEnvelopeHeader header{};
  header.envelopeVersion = kSaveEnvelopeVersion;
  header.flags = 0;
  if (opts.compress) header.flags |= kSaveFlagCompressed;
  if (opts.sign) header.flags |= kSaveFlagKeyedMac;
  if (!meta.empty()) header.flags |= kSaveFlagHasMeta;
  header.schemaVersion = opts.schemaVersion;
  header.timestampUtc = opts.timestampUtc.value_or(CurrentUtcEpochSeconds());
  header.uncompressedSize = static_cast<std::uint32_t>(uncompressedSize);
  header.compressedSize = static_cast<std::uint32_t>(storedPayload.size());
  header.metaSize = static_cast<std::uint32_t>(meta.size());
  header.metaCrc32 = ComputeCrc32(meta.data(), meta.size());
  header.payloadCrc32 = ComputeCrc32(storedPayload.data(), storedPayload.size());
  if (opts.sign) {
    header.salt = opts.saltOverride.value_or(GenerateRandomSalt());
  }

  outBytes.reserve(kSaveEnvelopeHeaderSize + meta.size() + storedPayload.size() + kSaveEnvelopeTrailerSize);
  WriteHeader(outBytes, header);
  outBytes.append(meta.data(), meta.size());
  outBytes.append(storedPayload.data(), storedPayload.size());

  if (opts.sign) {
    const auto key = opts.key.has_value() ? *opts.key : octarine::crypto::GetActivePackageKey();
    const std::span<const std::uint8_t, 16> saltSpan(header.salt.data(), header.salt.size());
    const auto mac = octarine::crypto::ComputeKeyedMac128(key, saltSpan, outBytes.data(), outBytes.size());
    outBytes.append(reinterpret_cast<const char*>(mac.data()), mac.size());
  } else {
    outBytes.append(kSaveEnvelopeTrailerSize, '\0');
  }
}

}  // namespace

const char* SaveEnvelopeErrorToString(SaveEnvelopeError err) noexcept {
  switch (err) {
    case SaveEnvelopeError::Ok:
      return "ok";
    case SaveEnvelopeError::InvalidFormat:
      return "invalid_format";
    case SaveEnvelopeError::UnsupportedVersion:
      return "unsupported_version";
    case SaveEnvelopeError::Corrupt:
      return "corrupt";
    case SaveEnvelopeError::Tampered:
      return "tampered";
    case SaveEnvelopeError::TooLarge:
      return "too_large";
    case SaveEnvelopeError::DecompressionFailed:
      return "decompression_failed";
    case SaveEnvelopeError::CompressionFailed:
      return "compression_failed";
  }
  return "unknown";
}

SaveEnvelopeError SaveEnvelope::Pack(std::string_view payload, std::string_view meta,
                                     const SaveEnvelopePackOptions& opts, std::string& outBytes,
                                     std::string* outError) {
  outBytes.clear();
  if (payload.size() > opts.maxUncompressedBytes || payload.size() > std::numeric_limits<std::uint32_t>::max()) {
    SetError(outError, "payload exceeds maximum allowed size");
    return SaveEnvelopeError::TooLarge;
  }
  if (meta.size() > opts.maxMetaBytes || meta.size() > std::numeric_limits<std::uint32_t>::max()) {
    SetError(outError, "metadata exceeds maximum allowed size");
    return SaveEnvelopeError::TooLarge;
  }

  std::string compressedBuffer;
  std::string_view storedPayload = payload;
  if (opts.compress) {
    if (!CompressZlib(payload, opts.compressionLevel, compressedBuffer, outError)) {
      return SaveEnvelopeError::CompressionFailed;
    }
    if (compressedBuffer.size() > std::numeric_limits<std::uint32_t>::max()) {
      SetError(outError, "compressed payload exceeds uint32 limit");
      return SaveEnvelopeError::TooLarge;
    }
    storedPayload = compressedBuffer;
  }

  BuildAndSignEnvelope(storedPayload, payload.size(), meta, opts, outBytes);
  return SaveEnvelopeError::Ok;
}

SaveEnvelopeError SaveEnvelope::Unpack(std::string_view fileBytes, const SaveEnvelopeUnpackOptions& opts,
                                       SaveEnvelopeResult& outResult, std::string* outError) {
  outResult = SaveEnvelopeResult{};
  if (fileBytes.size() < kSaveEnvelopeMinSize) {
    SetError(outError, "save file smaller than minimum OCSV envelope size");
    return SaveEnvelopeError::InvalidFormat;
  }

  const SaveEnvelopeError hdrErr =
      ParseAndValidateHeaderPrefix(fileBytes, outResult.header, opts.maxMetaBytes, outError);
  if (hdrErr != SaveEnvelopeError::Ok) {
    return hdrErr;
  }

  const SaveEnvelopeHeader& hdr = outResult.header;
  if (hdr.uncompressedSize > opts.maxUncompressedBytes) {
    SetError(outError, "uncompressed payload size exceeds limit");
    return SaveEnvelopeError::TooLarge;
  }

  const std::uint64_t expectedTotal =
      static_cast<std::uint64_t>(kSaveEnvelopeMinSize) + hdr.metaSize + hdr.compressedSize;
  if (expectedTotal != static_cast<std::uint64_t>(fileBytes.size())) {
    SetError(outError, "OCSV file size mismatch");
    return SaveEnvelopeError::Corrupt;
  }

  const SaveEnvelopeError macErr = VerifyMac(fileBytes, hdr, opts, outError);
  if (macErr != SaveEnvelopeError::Ok) {
    return macErr;
  }

  const auto* base = reinterpret_cast<const std::uint8_t*>(fileBytes.data());
  const std::uint8_t* metaPtr = base + kSaveEnvelopeHeaderSize;
  const SaveEnvelopeError metaErr = VerifyMetaCrcAndExtract(metaPtr, hdr, outResult.meta, outError);
  if (metaErr != SaveEnvelopeError::Ok) {
    return metaErr;
  }

  const std::uint8_t* payloadPtr = metaPtr + hdr.metaSize;
  if (ComputeCrc32(payloadPtr, hdr.compressedSize) != hdr.payloadCrc32) {
    outResult.meta.clear();
    SetError(outError, "payload CRC32 mismatch");
    return SaveEnvelopeError::Corrupt;
  }

  if ((hdr.flags & kSaveFlagCompressed) != 0) {
    if (!DecompressZlib(payloadPtr, hdr.compressedSize, hdr.uncompressedSize, outResult.payload, outError)) {
      outResult.meta.clear();
      return SaveEnvelopeError::DecompressionFailed;
    }
    return SaveEnvelopeError::Ok;
  }

  if (hdr.compressedSize != hdr.uncompressedSize) {
    outResult.meta.clear();
    SetError(outError, "uncompressed payload size mismatch");
    return SaveEnvelopeError::Corrupt;
  }
  outResult.payload.assign(reinterpret_cast<const char*>(payloadPtr), hdr.compressedSize);
  return SaveEnvelopeError::Ok;
}

SaveEnvelopeError SaveEnvelope::ParseHeader(std::string_view headerBytes, SaveEnvelopeHeader& outHeader,
                                            std::size_t maxMetaBytes, std::string* outError) {
  outHeader = SaveEnvelopeHeader{};
  return ParseAndValidateHeaderPrefix(headerBytes, outHeader, maxMetaBytes, outError);
}

SaveEnvelopeError SaveEnvelope::PeekMeta(std::string_view prefixBytes, SaveEnvelopeHeader& outHeader,
                                         std::string& outMetaBytes, std::size_t maxMetaBytes, std::string* outError) {
  outHeader = SaveEnvelopeHeader{};
  outMetaBytes.clear();
  const SaveEnvelopeError hdrErr = ParseAndValidateHeaderPrefix(prefixBytes, outHeader, maxMetaBytes, outError);
  if (hdrErr != SaveEnvelopeError::Ok) {
    return hdrErr;
  }
  const std::uint64_t requiredPrefix = static_cast<std::uint64_t>(kSaveEnvelopeHeaderSize) + outHeader.metaSize;
  if (static_cast<std::uint64_t>(prefixBytes.size()) < requiredPrefix) {
    SetError(outError, "truncated metadata block");
    return SaveEnvelopeError::Corrupt;
  }
  const auto* metaPtr = reinterpret_cast<const std::uint8_t*>(prefixBytes.data()) + kSaveEnvelopeHeaderSize;
  return VerifyMetaCrcAndExtract(metaPtr, outHeader, outMetaBytes, outError);
}

}  // namespace octarine
