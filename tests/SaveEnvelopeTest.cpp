#include <zlib.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "Crypto/KeyDerivation.h"
#include "General/SaveEnvelope.h"
#include "TestHarness.h"

using octarine::SaveEnvelope;
using octarine::SaveEnvelopeError;
using octarine::SaveEnvelopeHeader;
using octarine::SaveEnvelopePackOptions;
using octarine::SaveEnvelopeResult;
using octarine::SaveEnvelopeUnpackOptions;
using octarine::test::Check;
using octarine::test::CheckEq;

namespace {

void WriteLe32(std::string& buf, std::size_t offset, std::uint32_t v) {
  buf[offset + 0] = static_cast<char>(v & 0xFFU);
  buf[offset + 1] = static_cast<char>((v >> 8U) & 0xFFU);
  buf[offset + 2] = static_cast<char>((v >> 16U) & 0xFFU);
  buf[offset + 3] = static_cast<char>((v >> 24U) & 0xFFU);
}

void WriteLe16(std::string& buf, std::size_t offset, std::uint16_t v) {
  buf[offset + 0] = static_cast<char>(v & 0xFFU);
  buf[offset + 1] = static_cast<char>((static_cast<unsigned int>(v) >> 8U) & 0xFFU);
}

void FlipByteBit0(std::string& buf, const std::size_t offset) {
  const auto byteVal = static_cast<std::uint8_t>(buf[offset]);
  buf[offset] = static_cast<char>(byteVal ^ 0x01U);
}

void TestPackUnpackCombos() {
  std::cout << "[SaveEnvelope: Pack/Unpack combinations]\n";
  const std::string payload =
      "return {\n  [\"bone\"] = 1250,\n  [\"lantern\"] = \"specter_evelyn\",\n  [\"ok\"] = true\n}\n";
  const std::string meta = "return {\n  [\"bone\"] = 1250,\n  [\"version\"] = 3\n}\n";
  const auto customKey = octarine::crypto::DeriveKey256("custom-save-test-key");

  for (const bool compress : {true, false}) {
    for (const bool sign : {true, false}) {
      for (const bool withMeta : {true, false}) {
        SaveEnvelopePackOptions packOpts;
        packOpts.compress = compress;
        packOpts.sign = sign;
        packOpts.schemaVersion = 3;
        packOpts.timestampUtc = 1765432100ULL;
        packOpts.key = customKey;

        std::string packed;
        std::string err;
        const auto packErr = SaveEnvelope::Pack(payload, withMeta ? meta : "", packOpts, packed, &err);
        Check(packErr == SaveEnvelopeError::Ok, "Pack succeeds");
        Check(packed.size() >= octarine::kSaveEnvelopeMinSize, "Packed meets minimum envelope size");

        SaveEnvelopeUnpackOptions unpackOpts;
        unpackOpts.requireSignature = sign;
        unpackOpts.key = customKey;

        SaveEnvelopeResult res;
        const auto unpackErr = SaveEnvelope::Unpack(packed, unpackOpts, res, &err);
        Check(unpackErr == SaveEnvelopeError::Ok, "Unpack succeeds");
        CheckEq(res.payload, payload, "Unpacked payload matches");
        CheckEq(res.meta, withMeta ? meta : std::string{}, "Unpacked meta matches");
        CheckEq(res.header.schemaVersion, 3U, "Schema version preserved");
        CheckEq(res.header.timestampUtc, 1765432100ULL, "Timestamp preserved");
        CheckEq((res.header.flags & octarine::kSaveFlagCompressed) != 0, compress, "Compressed flag matches");
        CheckEq((res.header.flags & octarine::kSaveFlagKeyedMac) != 0, sign, "Signed flag matches");
        CheckEq((res.header.flags & octarine::kSaveFlagHasMeta) != 0, withMeta, "HasMeta flag matches");
      }
    }
  }

  // Empty payload roundtrip
  {
    SaveEnvelopePackOptions packOpts;
    packOpts.compress = true;
    packOpts.sign = true;
    std::string packed;
    std::string err;
    Check(SaveEnvelope::Pack("", "", packOpts, packed, &err) == SaveEnvelopeError::Ok, "Pack empty payload succeeds");
    SaveEnvelopeResult res;
    Check(SaveEnvelope::Unpack(packed, {}, res, &err) == SaveEnvelopeError::Ok, "Unpack empty payload succeeds");
    Check(res.payload.empty(), "Empty payload round-trips as empty");
    Check(res.meta.empty(), "Empty meta round-trips as empty");
  }
}

void TestPeekMeta() {
  std::cout << "[SaveEnvelope: PeekMeta]\n";
  const std::string payload(4096, 'x');
  const std::string meta = "return {\n  [\"slot\"] = 2,\n  [\"runs\"] = 14\n}\n";

  SaveEnvelopePackOptions packOpts;
  packOpts.schemaVersion = 7;
  packOpts.timestampUtc = 1700000042ULL;
  std::string packed;
  std::string err;
  Check(SaveEnvelope::Pack(payload, meta, packOpts, packed, &err) == SaveEnvelopeError::Ok, "Pack for PeekMeta");

  const std::string prefix = packed.substr(0, octarine::kSaveEnvelopeHeaderSize + meta.size());
  SaveEnvelopeHeader hdr{};
  std::string outMeta;
  Check(SaveEnvelope::PeekMeta(prefix, hdr, outMeta, octarine::kSaveEnvelopeDefaultMaxMetaBytes, &err) ==
            SaveEnvelopeError::Ok,
        "PeekMeta succeeds on prefix alone");
  CheckEq(outMeta, meta, "PeekMeta returns exact meta bytes");
  CheckEq(hdr.schemaVersion, 7U, "PeekMeta returns schemaVersion");
  CheckEq(hdr.timestampUtc, 1700000042ULL, "PeekMeta returns timestampUtc");

  // Flip a byte in meta inside prefix -> Corrupt
  std::string badPrefix = prefix;
  FlipByteBit0(badPrefix, octarine::kSaveEnvelopeHeaderSize + 2);
  Check(SaveEnvelope::PeekMeta(badPrefix, hdr, outMeta, octarine::kSaveEnvelopeDefaultMaxMetaBytes, &err) ==
            SaveEnvelopeError::Corrupt,
        "PeekMeta detects corrupted meta CRC32");

  // Truncated prefix
  Check(SaveEnvelope::PeekMeta(prefix.substr(0, octarine::kSaveEnvelopeHeaderSize + 4), hdr, outMeta) ==
            SaveEnvelopeError::Corrupt,
        "PeekMeta detects truncated metadata");
}

void TestTamperAndCorruptionRejection() {
  std::cout << "[SaveEnvelope: Tamper, Corruption & Zip-Bomb Rejection]\n";
  const std::string payload = "return {\n  [\"bone\"] = 9999,\n  [\"notes\"] = \"aaaaabbbbbcccccddddd\"\n}\n";
  const std::string meta = "return {\n  [\"bone\"] = 9999\n}\n";

  SaveEnvelopePackOptions packOpts;
  packOpts.compress = true;
  packOpts.sign = true;
  packOpts.key = octarine::crypto::DeriveKey256("key-alpha");

  std::string packed;
  std::string err;
  Check(SaveEnvelope::Pack(payload, meta, packOpts, packed, &err) == SaveEnvelopeError::Ok, "Pack signed save");

  SaveEnvelopeUnpackOptions goodOpts;
  goodOpts.key = octarine::crypto::DeriveKey256("key-alpha");
  goodOpts.requireSignature = true;

  // Wrong key rejected as Tampered
  {
    SaveEnvelopeUnpackOptions wrongKey = goodOpts;
    wrongKey.key = octarine::crypto::DeriveKey256("key-beta");
    SaveEnvelopeResult res;
    Check(SaveEnvelope::Unpack(packed, wrongKey, res, &err) == SaveEnvelopeError::Tampered, "Wrong key rejected");
  }

  // Flip 1 bit in header salt (offset 44), meta, payload, and MAC trailer
  for (const std::size_t pos :
       {std::size_t{8}, std::size_t{44}, std::size_t{60}, packed.size() - 20, packed.size() - 1}) {
    std::string tampered = packed;
    FlipByteBit0(tampered, pos);
    SaveEnvelopeResult res;
    Check(SaveEnvelope::Unpack(tampered, goodOpts, res, &err) == SaveEnvelopeError::Tampered,
          "1-bit flip at offset " + std::to_string(pos) + " rejected as Tampered");
  }

  // Unsigned save rejected when requireSignature = true, accepted when false
  {
    SaveEnvelopePackOptions unsignedOpts;
    unsignedOpts.sign = false;
    std::string unsignedPacked;
    Check(SaveEnvelope::Pack(payload, meta, unsignedOpts, unsignedPacked) == SaveEnvelopeError::Ok, "Pack unsigned");

    SaveEnvelopeResult res;
    SaveEnvelopeUnpackOptions reqSig;
    reqSig.requireSignature = true;
    Check(SaveEnvelope::Unpack(unsignedPacked, reqSig, res) == SaveEnvelopeError::Tampered,
          "Unsigned save rejected when requireSignature=true");

    SaveEnvelopeUnpackOptions allowUnsigned;
    allowUnsigned.requireSignature = false;
    Check(SaveEnvelope::Unpack(unsignedPacked, allowUnsigned, res) == SaveEnvelopeError::Ok,
          "Unsigned save accepted when requireSignature=false");

    // Corrupt payload CRC32 on unsigned save -> Corrupt
    std::string badPayloadCrc = unsignedPacked;
    FlipByteBit0(badPayloadCrc, 36);
    Check(SaveEnvelope::Unpack(badPayloadCrc, allowUnsigned, res) == SaveEnvelopeError::Corrupt,
          "Payload CRC mismatch rejected as Corrupt");

    // Corrupt meta CRC32 on unsigned save -> Corrupt
    std::string badMetaCrc = unsignedPacked;
    FlipByteBit0(badMetaCrc, 32);
    Check(SaveEnvelope::Unpack(badMetaCrc, allowUnsigned, res) == SaveEnvelopeError::Corrupt,
          "Meta CRC mismatch rejected as Corrupt");

    // Trailing byte -> Corrupt
    Check(SaveEnvelope::Unpack(unsignedPacked + "x", allowUnsigned, res) == SaveEnvelopeError::Corrupt,
          "Trailing byte rejected as Corrupt");
  }

  // Wrong magic, unsupported version, reserved flags, too-large bounds
  {
    SaveEnvelopeResult res;
    std::string badMagic = packed;
    badMagic[0] = 'X';
    Check(SaveEnvelope::Unpack(badMagic, {}, res) == SaveEnvelopeError::InvalidFormat, "Bad magic -> InvalidFormat");

    std::string badVer = packed;
    WriteLe16(badVer, 4, 99);
    Check(SaveEnvelope::Unpack(badVer, {}, res) == SaveEnvelopeError::UnsupportedVersion,
          "Unsupported version -> UnsupportedVersion");

    std::string encFlag = packed;
    WriteLe16(encFlag, 6, octarine::kSaveFlagCompressed | octarine::kSaveFlagEncrypted);
    Check(SaveEnvelope::Unpack(encFlag, {}, res) == SaveEnvelopeError::UnsupportedVersion,
          "Encrypted flag -> UnsupportedVersion");

    // Symmetric metadata flag mismatch: kSaveFlagHasMeta set with metaSize == 0 -> Corrupt
    std::string noMetaPacked;
    Check(SaveEnvelope::Pack(payload, "", {}, noMetaPacked) == SaveEnvelopeError::Ok,
          "Pack unsigned save without metadata");
    WriteLe16(noMetaPacked, 6, octarine::kSaveFlagCompressed | octarine::kSaveFlagHasMeta);
    Check(SaveEnvelope::Unpack(noMetaPacked, {}, res) == SaveEnvelopeError::Corrupt,
          "kSaveFlagHasMeta set with metaSize == 0 -> Corrupt");

    SaveEnvelopeUnpackOptions smallLimit = goodOpts;
    smallLimit.maxUncompressedBytes = 10;
    Check(SaveEnvelope::Unpack(packed, smallLimit, res) == SaveEnvelopeError::TooLarge,
          "Header uncompressed_size exceeding maxUncompressedBytes -> TooLarge");

    SaveEnvelopePackOptions smallPack;
    smallPack.maxUncompressedBytes = 10;
    std::string dummy;
    Check(SaveEnvelope::Pack(payload, "", smallPack, dummy) == SaveEnvelopeError::TooLarge,
          "Pack rejects payload exceeding maxUncompressedBytes");
  }

  // Zip bomb: crafted unsigned envelope claiming uncompressed_size = 8 for a 2048-byte zlib stream
  {
    const std::string bombPlain(2048, 'Z');
    uLongf compLen = ::compressBound(static_cast<uLong>(bombPlain.size()));
    std::string bombComp(compLen, '\0');
    Check(
        ::compress2(reinterpret_cast<Bytef*>(bombComp.data()), &compLen,
                    reinterpret_cast<const Bytef*>(bombPlain.data()), static_cast<uLong>(bombPlain.size()), 6) == Z_OK,
        "zlib compress2 for zip-bomb fixture");
    bombComp.resize(compLen);

    std::string crafted(octarine::kSaveEnvelopeHeaderSize, '\0');
    std::memcpy(crafted.data(), octarine::kSaveEnvelopeMagic.data(), 4);
    WriteLe16(crafted, 4, 1);
    WriteLe16(crafted, 6, octarine::kSaveFlagCompressed);
    WriteLe32(crafted, 20, 8U);  // Lies: claims uncompressed size is 8 bytes
    WriteLe32(crafted, 24, static_cast<std::uint32_t>(bombComp.size()));
    const uLong crc = ::crc32(0L, reinterpret_cast<const Bytef*>(bombComp.data()), static_cast<uInt>(bombComp.size()));
    WriteLe32(crafted, 36, static_cast<std::uint32_t>(crc));
    crafted.append(bombComp);
    crafted.append(octarine::kSaveEnvelopeTrailerSize, '\0');

    SaveEnvelopeResult res;
    Check(SaveEnvelope::Unpack(crafted, {}, res) == SaveEnvelopeError::DecompressionFailed,
          "Zip-bomb stream exceeding header uncompressed_size rejected cleanly");
  }
}

}  // namespace

OCTARINE_TEST_SUITE(SaveEnvelopeTest) {
  TestPackUnpackCombos();
  TestPeekMeta();
  TestTamperAndCorruptionRejection();
  return octarine::test::ReportSummary("OctarineSaveEnvelopeTest");
}
