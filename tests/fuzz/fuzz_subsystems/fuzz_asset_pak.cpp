#include <SDL3/SDL.h>

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <unistd.h>
#endif

#include "AssetManager/AssetCatalog.h"
#include "AssetManager/AssetPak.h"
#include "Crypto/ChaCha20.h"
#include "Crypto/Hash.h"
#include "Crypto/KeyDerivation.h"
#include "Crypto/LuaBytecodeScrambler.h"
#include "Crypto/LuaProtect.h"
#include "General/FileSandbox.h"
#include "General/Logger.h"
#include "General/SaveEnvelope.h"
#include "General/SaveStore.h"
#include "General/Utf8Path.h"
#include "General/ZipWriter.h"

namespace {

constexpr std::size_t kMaxInputBytes = 64 * 1024;
constexpr std::size_t kFuzzMaxUncompressed = 128 * 1024;
constexpr std::size_t kFuzzMaxMeta = 16 * 1024;

std::string TempDirPath() {
  static const std::string dir = []() {
    std::error_code ec;
    const auto base = std::filesystem::temp_directory_path(ec);
    const auto pid =
#if !defined(_WIN32)
        static_cast<unsigned long long>(::getpid());
#else
        0ULL;
#endif
    const auto path = base / ("octarine_fuzz_asset_pak_" + std::to_string(pid));
    std::filesystem::create_directories(path, ec);
    return path.string();
  }();
  return dir;
}

uint16_t ReadLe16(const uint8_t* p) {
  return static_cast<uint16_t>(static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8U));
}

uint32_t ReadLe32(const uint8_t* p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8U) | (static_cast<uint32_t>(p[2]) << 16U) |
         (static_cast<uint32_t>(p[3]) << 24U);
}

uint64_t ReadLe64(const uint8_t* p) {
  uint64_t v = 0;
  for (unsigned i = 0; i < 8; ++i) {
    v |= static_cast<uint64_t>(p[i]) << (i * 8U);
  }
  return v;
}

// Mode 0: Untrusted SaveEnvelope parsing (ParseHeader, PeekMeta, Unpack)
void FuzzSaveEnvelopeUnpack(const uint8_t* data, std::size_t size) {
  if (size == 0) return;
  const std::string_view sv(reinterpret_cast<const char*>(data), size);

  octarine::SaveEnvelopeHeader hdr{};
  std::string err{};
  (void)octarine::SaveEnvelope::ParseHeader(sv, hdr, kFuzzMaxMeta, &err);

  std::string meta{};
  (void)octarine::SaveEnvelope::PeekMeta(sv, hdr, meta, kFuzzMaxMeta, &err);

  octarine::SaveEnvelopeUnpackOptions opts{};
  opts.requireSignature = (data[0] & 0x01U) != 0U;
  opts.maxUncompressedBytes = kFuzzMaxUncompressed;
  opts.maxMetaBytes = kFuzzMaxMeta;

  octarine::SaveEnvelopeResult res{};
  const auto code = octarine::SaveEnvelope::Unpack(sv, opts, res, &err);
  assert(octarine::SaveEnvelopeErrorToString(code) != nullptr);
  if (code == octarine::SaveEnvelopeError::Ok) {
    assert(res.payload.size() == res.header.uncompressedSize);
    assert(res.meta.size() == res.header.metaSize);
  }
}

// Mode 1: SaveEnvelope Pack -> Unpack round-trip and tamper rejection
void FuzzSaveEnvelopeRoundTrip(const uint8_t* data, std::size_t size) {
  if (size < 6) return;
  const uint8_t flags = data[0];
  const uint32_t schemaVer = data[1];
  const int compLevel = static_cast<int>(data[2] % 10);
  const std::size_t metaLen = std::min<std::size_t>(data[3], (size - 4) / 2);
  const std::string_view meta(reinterpret_cast<const char*>(data + 4), metaLen);
  const std::string_view payload(reinterpret_cast<const char*>(data + 4 + metaLen), size - 4 - metaLen);

  octarine::SaveEnvelopePackOptions popts{};
  popts.compress = (flags & 0x01U) != 0U;
  popts.sign = (flags & 0x02U) != 0U;
  popts.schemaVersion = schemaVer;
  popts.timestampUtc = static_cast<std::uint64_t>(flags) * 1000ULL;
  popts.compressionLevel = compLevel;
  popts.maxUncompressedBytes = kFuzzMaxUncompressed;
  popts.maxMetaBytes = kFuzzMaxMeta;
  if ((flags & 0x04U) != 0U) {
    std::array<uint8_t, 32> key{};
    key.fill(static_cast<uint8_t>(flags ^ 0x5AU));
    popts.key = key;
  }
  if ((flags & 0x08U) != 0U) {
    std::array<uint8_t, 16> salt{};
    salt.fill(data[1]);
    popts.saltOverride = salt;
  }

  std::string packed;
  std::string err;
  const auto packErr = octarine::SaveEnvelope::Pack(payload, meta, popts, packed, &err);
  assert(packErr == octarine::SaveEnvelopeError::Ok);

  octarine::SaveEnvelopeUnpackOptions uopts{};
  uopts.requireSignature = popts.sign;
  uopts.key = popts.key;
  uopts.maxUncompressedBytes = kFuzzMaxUncompressed;
  uopts.maxMetaBytes = kFuzzMaxMeta;

  octarine::SaveEnvelopeResult unpacked{};
  const auto unpackErr = octarine::SaveEnvelope::Unpack(packed, uopts, unpacked, &err);
  assert(unpackErr == octarine::SaveEnvelopeError::Ok);
  assert(unpacked.payload == payload);
  assert(unpacked.meta == meta);
  assert(unpacked.header.schemaVersion == schemaVer);

  octarine::SaveEnvelopeHeader peekHdr{};
  std::string peekMeta;
  const auto peekErr = octarine::SaveEnvelope::PeekMeta(packed, peekHdr, peekMeta, kFuzzMaxMeta, &err);
  assert(peekErr == octarine::SaveEnvelopeError::Ok);
  assert(peekMeta == meta);

  if (popts.sign && !packed.empty()) {
    const std::size_t flipIdx = static_cast<std::size_t>(flags) % packed.size();
    packed[flipIdx] = static_cast<char>(static_cast<uint8_t>(packed[flipIdx]) ^ 0x01U);
    octarine::SaveEnvelopeResult tampered{};
    const auto tamperErr = octarine::SaveEnvelope::Unpack(packed, uopts, tampered, &err);
    assert(tamperErr != octarine::SaveEnvelopeError::Ok);
  }
}

// Mode 2: Crypto primitives (ChaCha20, Hash, LuaBytecodeScrambler, DecryptLuaBytes)
void FuzzCrypto(const uint8_t* data, std::size_t size) {
  if (size < 4) return;
  const uint8_t sub = data[0] & 0x03U;

  if (sub == 0) {
    if (size < 54) return;
    std::array<uint8_t, 32> key{};
    std::array<uint8_t, 12> nonce{};
    std::memcpy(key.data(), data + 1, 32);
    std::memcpy(nonce.data(), data + 33, 12);
    const uint32_t initCounter = ReadLe32(data + 45);
    const uint64_t byteOffset = ReadLe32(data + 49);
    const std::size_t splitAt = data[53];

    const uint8_t* plain = data + 54;
    const std::size_t len = size - 54;
    octarine::crypto::ChaCha20 cipher(key, nonce, initCounter);

    std::vector<uint8_t> whole(len);
    cipher.Crypt(plain, whole.data(), len, byteOffset);

    std::vector<uint8_t> chunked(len);
    const std::size_t first = std::min(splitAt, len);
    cipher.Crypt(plain, chunked.data(), first, byteOffset);
    cipher.Crypt(plain + first, chunked.data() + first, len - first, byteOffset + first);
    assert(whole == chunked);

    cipher.XorInPlace(whole.data(), whole.size(), byteOffset);
    assert(len == 0 || std::memcmp(whole.data(), plain, len) == 0);
  } else if (sub == 1) {
    const std::string_view sv(reinterpret_cast<const char*>(data + 1), size - 1);
    const uint64_t hPtr = octarine::crypto::Fnv1a64(data + 1, size - 1);
    const uint64_t hSv = octarine::crypto::Fnv1a64(sv);
    assert(hPtr == hSv);

    const std::string raw(sv);
    const uint64_t hp1 = octarine::crypto::HashPath(raw);
    const uint64_t hp2 = octarine::crypto::HashPath("./" + raw);
    if (!raw.starts_with("./") && !raw.starts_with(".\\") && !raw.starts_with('/') && !raw.starts_with('\\')) {
      assert(hp1 == hp2);
    }
  } else if (sub == 2) {
    if (size < 9) return;
    const uint64_t seed = ReadLe64(data + 1);
    std::vector<uint8_t> orig(data + 9, data + size);

    std::vector<uint8_t> bufA = orig;
    if (octarine::crypto::ScrambleLua55Bytecode(bufA.data(), bufA.size(), seed)) {
      const bool okBack = octarine::crypto::DescrambleLua55Bytecode(bufA.data(), bufA.size(), seed);
      assert(okBack);
      assert(bufA == orig);
    }

    std::vector<uint8_t> bufB = orig;
    if (octarine::crypto::DescrambleLua55Bytecode(bufB.data(), bufB.size(), seed)) {
      const bool okFwd = octarine::crypto::ScrambleLua55Bytecode(bufB.data(), bufB.size(), seed);
      assert(okFwd);
      assert(bufB == orig);
    }
  } else {
    // DecryptLuaBytes: exercise raw bytes + active-seed scrambled Lua 5.5 round-trip.
    std::string bytes(reinterpret_cast<const char*>(data + 1), size - 1);
    const bool reqProtected = (data[0] & 0x04U) != 0U;
    if ((data[0] & 0x08U) != 0U && bytes.size() >= octarine::crypto::kLua55MinChunkSize) {
      std::string scrambled = bytes;
      const uint64_t activeSeed = octarine::crypto::GetActiveBytecodeSeed();
      if (octarine::crypto::ScrambleLua55Bytecode(reinterpret_cast<uint8_t*>(scrambled.data()), scrambled.size(),
                                                  activeSeed)) {
        const bool ok = DecryptLuaBytes(scrambled, true);
        assert(ok);
        assert(scrambled == bytes);
      }
    }
    (void)DecryptLuaBytes(bytes, reqProtected);
  }
}

// Mode 3: AssetPak untrusted Open, valid-MAC crafted TOC Open, and Pack->Open + move semantics
void FuzzAssetPak(const uint8_t* data, std::size_t size) {
  if (size < 2) return;
  const std::string pakPath = TempDirPath() + "/fuzz.pak";
  const uint8_t sub = data[0] % 3;

  if (sub == 0) {
    {
      std::ofstream out(pakPath, std::ios::binary | std::ios::trunc);
      if (!out) return;
      out.write(reinterpret_cast<const char*>(data + 1), static_cast<std::streamsize>(size - 1));
    }
    AssetPak pak;
    if (pak.Open(pakPath)) {
      (void)pak.Contains("test.txt");
      pak.Close();
    }
  } else if (sub == 1) {
    if (size < 40) return;
    const std::size_t entryCount = data[1] % 5;
    std::size_t pos = 2;
    const uint8_t rawPayloadLen = data[pos++];
    const std::size_t payloadLen = std::min<std::size_t>(rawPayloadLen, size - pos);
    const uint8_t* payload = data + pos;
    pos += payloadLen;

#pragma pack(push, 1)
    struct RawHeader {
      char magic[4];
      uint32_t version;
      uint64_t tocOffset;
      uint32_t tocCount;
      uint32_t flags;
      uint8_t salt[16];
      uint8_t tocMac[16];
    };
    struct RawTocEntry {
      uint64_t pathHash;
      uint64_t offset;
      uint64_t size;
    };
#pragma pack(pop)

    const auto key = octarine::crypto::GetActivePackageKey();
    RawHeader hdr{};
    std::memcpy(hdr.magic, "OCPK", 4);
    hdr.version = 1;
    hdr.flags = 1;
    for (std::size_t i = 0; i < 16; ++i) {
      hdr.salt[i] = (pos < size) ? data[pos++] : static_cast<uint8_t>(i);
    }

    const uint64_t dataStart = sizeof(RawHeader);
    hdr.tocOffset = dataStart + payloadLen;
    hdr.tocCount = static_cast<uint32_t>(entryCount);

    std::vector<RawTocEntry> toc(entryCount);
    for (std::size_t i = 0; i < entryCount; ++i) {
      const std::string name = "e" + std::to_string(i);
      toc[i].pathHash = octarine::crypto::HashPath(name);
      if (pos + 16 <= size) {
        toc[i].offset = ReadLe64(data + pos);
        toc[i].size = ReadLe64(data + pos + 8);
        pos += 16;
      } else {
        toc[i].offset = dataStart;
        toc[i].size = payloadLen;
      }
    }

    const std::size_t tocBytes = toc.size() * sizeof(RawTocEntry);
    std::vector<uint8_t> macInput(24 + tocBytes);
    std::memcpy(macInput.data(), &hdr, 24);
    if (tocBytes > 0) {
      std::memcpy(macInput.data() + 24, toc.data(), tocBytes);
    }
    const auto mac = octarine::crypto::ComputeKeyedMac128(key, std::span<const uint8_t, 16>(hdr.salt, 16),
                                                          macInput.data(), macInput.size());
    std::memcpy(hdr.tocMac, mac.data(), 16);

    std::vector<RawTocEntry> encToc = toc;
    if (!encToc.empty()) {
      std::array<uint8_t, 12> tocNonce{};
      std::memcpy(tocNonce.data(), hdr.salt, 12);
      octarine::crypto::ChaCha20 tocCipher(key, tocNonce, 0);
      tocCipher.XorInPlace(reinterpret_cast<uint8_t*>(encToc.data()), tocBytes, 0);
    }

    {
      std::ofstream out(pakPath, std::ios::binary | std::ios::trunc);
      if (!out) return;
      out.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
      if (payloadLen > 0) {
        out.write(reinterpret_cast<const char*>(payload), static_cast<std::streamsize>(payloadLen));
      }
      if (tocBytes > 0) {
        out.write(reinterpret_cast<const char*>(encToc.data()), static_cast<std::streamsize>(tocBytes));
      }
    }

    AssetPak pak;
    if (pak.Open(pakPath)) {
      AssetPak movedPak(std::move(pak));
      AssetPak assignedPak;
      assignedPak = std::move(movedPak);
      assert(assignedPak.IsOpen());
      for (std::size_t i = 0; i < entryCount; ++i) {
        const std::string name = "e" + std::to_string(i);
        if (SDL_IOStream* io = assignedPak.OpenIO(name)) {
          (void)SDL_GetIOSize(io);
          const Sint64 seekOff = (pos + 8 <= size) ? static_cast<Sint64>(ReadLe64(data + pos)) : 0;
          const SDL_IOWhence whence = (pos < size) ? static_cast<SDL_IOWhence>(data[pos] % 3) : SDL_IO_SEEK_SET;
          (void)SDL_SeekIO(io, seekOff, whence);
          std::array<uint8_t, 64> buf{};
          (void)SDL_ReadIO(io, buf.data(), buf.size());
          SDL_CloseIO(io);
        }
      }
      assignedPak.Close();
    }
  } else {
    // Pack with catalog entries + pathOverrides + extraFiles -> Open -> OpenIO round-trip
    const std::string baseDir = TempDirPath() + "/pak_src";
    std::error_code ec;
    std::filesystem::create_directories(baseDir, ec);
    const std::string fileA = baseDir + "/a.bin";
    const std::string fileB = baseDir + "/b.png";
    const std::string overrideB = baseDir + "/b_override.png";
    const std::string content(reinterpret_cast<const char*>(data + 1), std::min<std::size_t>(size - 1, 4096));
    {
      std::ofstream out(fileA, std::ios::binary | std::ios::trunc);
      if (!out) return;
      out.write(content.data(), static_cast<std::streamsize>(content.size()));
    }
    {
      std::ofstream out(overrideB, std::ios::binary | std::ios::trunc);
      if (!out) return;
      out.write("OVR", 3);
    }

    AssetCatalog catalog;
    CatalogEntry catEntry{};
    catEntry.type = AssetType::Texture;
    catEntry.id = "b";
    catEntry.fullPath = fileB;
    catalog.InsertOrReplace(std::move(catEntry));
    const std::map<std::string, std::string> overrides = {{"b.png", overrideB}};

    if (AssetPak::Pack(catalog, pakPath, baseDir, {fileA, fileA}, overrides)) {
      AssetPak pak;
      assert(pak.Open(pakPath));
      assert(pak.Contains("a.bin"));
      assert(pak.Contains("b.png"));
      SDL_IOStream* io = pak.OpenIO("a.bin");
      assert(io != nullptr);
      assert(SDL_GetIOSize(io) == static_cast<Sint64>(content.size()));
      std::string readBack(content.size(), '\0');
      if (!content.empty()) {
        const std::size_t got = SDL_ReadIO(io, readBack.data(), readBack.size());
        assert(got == content.size());
        assert(readBack == content);
      }
      SDL_CloseIO(io);
      pak.Close();
    }
  }
}

// Mode 4: FileSandbox (Resolve + Atomic writes + Rolling backups + Copy + Quarantine + Remove) & Utf8Path
void FuzzFileSandboxAndUtf8Path(const uint8_t* data, std::size_t size) {
  if (size < 3) return;
  const uint8_t sub = data[0] & 0x01U;

  if (sub == 0) {
    const std::size_t split = static_cast<std::size_t>(data[1]) % (size - 1) + 1;
    const std::string root = (split > 2) ? std::string(reinterpret_cast<const char*>(data + 2), split - 2) : "/tmp/sb";
    const std::string rel(reinterpret_cast<const char*>(data + split), size - split);

    const std::string resolved = file_sandbox::Resolve(root, rel);
    if (rel.find('\0') != std::string::npos) {
      assert(resolved.empty());
    }
    if (!resolved.empty()) {
      const auto baseNorm = octarine::Utf8Path(root).lexically_normal();
      const auto fullNorm = octarine::Utf8Path(resolved).lexically_normal();
      const auto backRel = fullNorm.lexically_relative(baseNorm);
      assert(!backRel.empty() && *backRel.begin() != "..");
    }

    const auto p = octarine::Utf8Path(rel);
    (void)octarine::PathToUtf8(p);
    (void)octarine::PathToGenericUtf8(p);
  } else {
    // Exercise FileSandbox atomic write, rolling backup rotation (single + multi + legacy migration),
    // CopyFileAtomicWithBackup, QuarantineCorruptFile, GetBackupPaths, and RemoveWithSidecars.
    const std::string sbDir = TempDirPath() + "/sb_ops";
    std::error_code ec;
    std::filesystem::create_directories(sbDir, ec);
    const std::string f0 = sbDir + "/slot.dat";
    const std::string f1 = sbDir + "/copy.dat";

    std::size_t pos = 1;
    std::size_t steps = 0;
    while (pos + 2 <= size && steps < 6) {
      ++steps;
      const uint8_t op = data[pos++] % 6U;
      const uint8_t arg = data[pos++];
      if (op == 0) {
        const std::size_t len = (pos < size) ? std::min<std::size_t>(arg, size - pos) : 0;
        const std::string body(reinterpret_cast<const char*>(data + pos), len);
        pos += len;
        (void)file_sandbox::WriteFileAtomicWithBackup(f0, body, static_cast<int>(arg % 5U));
      } else if (op == 1) {
        (void)file_sandbox::CopyFileAtomicWithBackup(f0, f1, static_cast<int>(arg % 4U), 64 * 1024);
      } else if (op == 2) {
        (void)file_sandbox::GetBackupPaths(f0);
      } else if (op == 3) {
        const std::string q = file_sandbox::QuarantineCorruptFile(f0);
        if (!q.empty()) {
          std::filesystem::remove(octarine::Utf8Path(q), ec);
        }
      } else if (op == 4) {
        (void)file_sandbox::WriteFileAtomic(f0, "v");
      } else {
        (void)file_sandbox::RemoveWithSidecars(f0);
        (void)file_sandbox::RemoveWithSidecars(f1);
      }
    }
  }
}

// Mode 5: ZipWriter fuzzing + structural PKZIP validation + move/auto-finalize
void FuzzZipWriter(const uint8_t* data, std::size_t size) {
  if (size < 2) return;
  const std::string zipPath = TempDirPath() + "/fuzz.zip";
  const bool exerciseMove = (data[0] & 0x80U) != 0U;
  const bool exerciseDestructorFinalize = (data[0] & 0x40U) != 0U;

  std::size_t added = 0;
  {
    octarine::ZipWriter writer;
    std::string err;
    if (!writer.Open(zipPath, &err)) return;

    if (exerciseMove) {
      octarine::ZipWriter moved(std::move(writer));
      writer = std::move(moved);
      // Verify null data pointer rejection on non-empty size.
      assert(!writer.AddBytes("null.bin", nullptr, 4, &err));
    }

    std::size_t pos = 1;
    while (pos + 2 <= size && added < 16) {
      const uint8_t rawNameLen = data[pos++];
      const std::size_t nameLen = std::min<std::size_t>(rawNameLen, size - pos);
      const std::string_view name(reinterpret_cast<const char*>(data + pos), nameLen);
      pos += nameLen;
      if (pos >= size) break;
      const uint8_t rawBodyLen = data[pos++];
      const std::size_t bodyLen = std::min<std::size_t>(rawBodyLen, size - pos);
      const std::string_view body(reinterpret_cast<const char*>(data + pos), bodyLen);
      pos += bodyLen;

      const bool ok = writer.AddString(name, body, &err);
      if (ok) {
        ++added;
      }
      assert(writer.EntryCount() == added);
    }

    if (!exerciseDestructorFinalize) {
      const bool finOk = writer.Finalize(&err);
      assert(finOk);
      assert(!writer.IsOpen());
    }
  }

  std::ifstream in(zipPath, std::ios::binary);
  if (!in) return;
  const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  assert(bytes.size() >= 22);
  const std::size_t eocdPos = bytes.size() - 22;
  assert(ReadLe32(bytes.data() + eocdPos) == 0x06054b50U);
  assert(ReadLe16(bytes.data() + eocdPos + 10) == static_cast<uint16_t>(added));
}

// Mode 6: SaveStore state-machine ops (extended with CopySave, ReadSaveWithDecoder, Typed helpers, raw APIs)
void FuzzSaveStore(const uint8_t* data, std::size_t size) {
  if (size < 3) return;
  const std::string storeDir = TempDirPath() + "/store";
  std::error_code ec;
  std::filesystem::create_directories(storeDir, ec);

  octarine::SaveStoreDefaults defs{};
  defs.maxUncompressedBytes = 32 * 1024;
  defs.maxMetaBytes = 4 * 1024;
  defs.maxBackups = 2;
  octarine::SaveStore store(storeDir, defs);

  static constexpr const char* kSlots[] = {"s0.sav", "s1.sav", "sub/s2.sav"};
  std::size_t pos = 0;
  std::size_t ops = 0;
  while (pos + 2 <= size && ops < 6) {
    ++ops;
    const uint8_t op = data[pos++] % 10U;
    const uint8_t slotIdx = data[pos++];
    const std::string slot = kSlots[slotIdx % 3];
    const std::string dstSlot = kSlots[(slotIdx + 1) % 3];

    if (op == 0) {
      std::size_t len = 0;
      if (pos < size) {
        const uint8_t rawLen = data[pos++];
        len = std::min<std::size_t>(rawLen, size - pos);
      }
      const std::string_view payload(reinterpret_cast<const char*>(data + pos), len);
      pos += len;
      octarine::SaveWriteOptions wopts{};
      wopts.compress = (slotIdx & 0x08U) != 0U;
      wopts.sign = (slotIdx & 0x10U) != 0U;
      wopts.backup = (slotIdx & 0x20U) != 0U;
      wopts.schemaVersion = static_cast<std::uint32_t>(slotIdx & 0x03U);
      const auto wr = store.WriteSave(slot, payload, "m", wopts);
      assert(wr.ok);
    } else if (op == 1) {
      octarine::SaveReadOptions ropts{};
      ropts.useBackup = (slotIdx & 0x08U) != 0U;
      ropts.allowRawFallback = (slotIdx & 0x10U) != 0U;
      ropts.quarantineOnCorrupt = (slotIdx & 0x20U) != 0U;
      ropts.allowBackupOnUnsupportedVersion = (slotIdx & 0x40U) != 0U;
      ropts.quiet = true;
      if ((slotIdx & 0x80U) != 0U) {
        ropts.minSchemaVersion = 1;
        ropts.maxSchemaVersion = 2;
      }
      (void)store.ReadSave(slot, ropts);
    } else if (op == 2) {
      (void)store.PeekSaveMeta(slot);
    } else if (op == 3) {
      std::size_t len = 0;
      if (pos < size) {
        const uint8_t rawLen = data[pos++];
        len = std::min<std::size_t>(rawLen, size - pos);
      }
      const std::string_view raw(reinterpret_cast<const char*>(data + pos), len);
      pos += len;
      (void)store.WriteRaw(slot, raw);
    } else if (op == 4) {
      octarine::SaveListOptions lopts{};
      lopts.peekMeta = (slotIdx & 0x08U) != 0U;
      lopts.sortOrder =
          (slotIdx & 0x10U) != 0U ? octarine::SaveSortOrder::TimestampDesc : octarine::SaveSortOrder::NameAsc;
      (void)store.ListSaves("", lopts);
    } else if (op == 5) {
      (void)store.RemoveSave(slot);
    } else if (op == 6) {
      (void)store.CopySave(slot, dstSlot, static_cast<int>(slotIdx % 3U));
    } else if (op == 7) {
      // Custom decoder that rejects odd payload lengths to exercise decoder-failure backup fallback.
      octarine::SaveReadOptions ropts{};
      ropts.useBackup = true;
      ropts.quarantineOnCorrupt = (slotIdx & 0x08U) != 0U;
      ropts.quiet = true;
      (void)store.ReadSaveWithDecoder(
          slot, ropts,
          [](std::string_view p, std::string_view /*m*/, const octarine::SaveEnvelopeHeader& /*h*/, bool /*raw*/,
             octarine::SaveErrorCode& outCode, std::string& outMsg) {
            if ((p.size() & 1U) != 0U) {
              outCode = octarine::SaveErrorCode::Corrupt;
              outMsg = "odd length rejected";
              return false;
            }
            return true;
          });
    } else if (op == 8) {
      // Typed string helpers
      (void)store.WriteSaveTyped<std::string, std::string>(slot, std::string("typed_p"), std::string("typed_m"));
      (void)store.ReadSaveTyped<std::string, std::string>(slot);
      (void)store.PeekSaveMetaTyped<std::string>(slot);
    } else {
      // Raw helpers
      std::string outBytes;
      octarine::SaveErrorCode errCode{};
      std::string errMsg;
      (void)store.Exists(slot);
      (void)store.ReadRaw(slot, outBytes, 4096, &errCode, &errMsg);
      (void)store.ListEntries("");
      if ((slotIdx & 0x08U) != 0U) {
        (void)store.RemoveRaw(slot);
      }
    }
  }
}

}  // namespace

extern "C" int LLVMFuzzerInitialize(int* /*argc*/, char*** /*argv*/) {
  Logger::Init();
  Logger::SetLevel("off");
  Logger::SetStdoutLevel("off");
  return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, std::size_t size) {
  if (size < 2 || size > kMaxInputBytes) {
    return 0;
  }

  switch (data[0] % 7U) {
    case 0:
      FuzzSaveEnvelopeUnpack(data + 1, size - 1);
      break;
    case 1:
      FuzzSaveEnvelopeRoundTrip(data + 1, size - 1);
      break;
    case 2:
      FuzzCrypto(data + 1, size - 1);
      break;
    case 3:
      FuzzAssetPak(data + 1, size - 1);
      break;
    case 4:
      FuzzFileSandboxAndUtf8Path(data + 1, size - 1);
      break;
    case 5:
      FuzzZipWriter(data + 1, size - 1);
      break;
    case 6:
      FuzzSaveStore(data + 1, size - 1);
      break;
  }
  return 0;
}
