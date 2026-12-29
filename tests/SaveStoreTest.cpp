#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <glm/glm.hpp>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

#include "Crypto/KeyDerivation.h"
#include "General/BinaryArchive.h"
#include "General/Logger.h"
#include "General/SaveEnvelope.h"
#include "General/SaveStore.h"
#include "TestHarness.h"

using octarine::BinaryReader;
using octarine::BinaryWriter;
using octarine::kSaveEnvelopeHeaderSize;
using octarine::SaveEnvelopeError;
using octarine::SaveErrorCode;
using octarine::SaveListOptions;
using octarine::SaveSortOrder;
using octarine::SaveStore;
using octarine::SaveStoreDefaults;
using octarine::SaveWriteOptions;
using octarine::test::Check;
using octarine::test::CheckEq;

namespace {

struct PlayerSlotMeta {
  std::string zoneName{};
  std::uint32_t level{1};
  std::uint64_t gold{0};
};

struct PlayerSaveData {
  std::string heroName{};
  std::uint32_t level{1};
  std::uint64_t gold{0};
  float hp{100.0F};
  glm::vec2 position{0.0F, 0.0F};
  std::vector<std::string> inventory{};
  std::uint32_t stamina{100};  // Added in v2 schema; v1 migrates to 100
};

struct TaggedTextCodec {
  std::string prefix{"TAG:"};

  bool Encode(const std::string& value, std::string& outBytes, std::string* /*outError*/) const {
    outBytes = prefix + value;
    return true;
  }

  bool Decode(std::string_view bytes, std::uint32_t /*schemaVersion*/, std::string& outValue,
              std::string* outError) const {
    if (!bytes.starts_with(prefix)) {
      if (outError != nullptr) *outError = "missing prefix";
      return false;
    }
    outValue.assign(bytes.substr(prefix.size()));
    return true;
  }
};

struct BoundedSave {
  std::uint32_t value{0};
};

}  // namespace

namespace octarine {

template <>
struct SaveSerializer<PlayerSlotMeta> {
  static bool Encode(const PlayerSlotMeta& value, std::string& outBytes, std::string* outError) {
    outBytes.clear();
    BinaryWriter w(outBytes);
    if (!w.WriteString(value.zoneName)) {
      if (outError != nullptr) *outError = "zoneName too long";
      return false;
    }
    w.WriteU32(value.level);
    w.WriteU64(value.gold);
    return true;
  }

  static bool Decode(std::string_view bytes, std::uint32_t /*schemaVersion*/, PlayerSlotMeta& outValue,
                     std::string* outError) {
    BinaryReader r(bytes);
    if (!r.ReadString(outValue.zoneName, 4096) || !r.ReadU32(outValue.level) || !r.ReadU64(outValue.gold) ||
        !r.AtEnd()) {
      if (outError != nullptr) *outError = "corrupt PlayerSlotMeta binary payload";
      return false;
    }
    return true;
  }
};

template <>
struct SaveSerializer<PlayerSaveData> {
  static constexpr std::uint32_t kSchemaVersion = 2;

  static bool Encode(const PlayerSaveData& value, std::string& outBytes, std::string* outError) {
    outBytes.clear();
    BinaryWriter w(outBytes);
    if (!w.WriteString(value.heroName)) {
      if (outError != nullptr) *outError = "heroName too long";
      return false;
    }
    w.WriteU32(value.level);
    w.WriteU64(value.gold);
    w.WriteF32(value.hp);
    w.WriteVec2(value.position);
    if (!w.WriteVector(value.inventory,
                       [](BinaryWriter& bw, const std::string& item) { return bw.WriteString(item); })) {
      if (outError != nullptr) *outError = "inventory entry too long";
      return false;
    }
    w.WriteU32(value.stamina);
    return true;
  }

  static bool Decode(std::string_view bytes, std::uint32_t schemaVersion, PlayerSaveData& outValue,
                     std::string* outError) {
    BinaryReader r(bytes);
    if (!r.ReadString(outValue.heroName, 4096) || !r.ReadU32(outValue.level) || !r.ReadU64(outValue.gold) ||
        !r.ReadF32(outValue.hp) || !r.ReadVec2(outValue.position) ||
        !r.ReadVector(
            outValue.inventory, [](BinaryReader& br, std::string& item) { return br.ReadString(item, 1024); }, 1024)) {
      if (outError != nullptr) *outError = "truncated PlayerSaveData binary payload";
      return false;
    }
    if (schemaVersion <= 1U) {
      outValue.stamina = 100U;
    } else if (!r.ReadU32(outValue.stamina)) {
      if (outError != nullptr) *outError = "missing v2 stamina field";
      return false;
    }
    if (!r.AtEnd()) {
      if (outError != nullptr) *outError = "unexpected trailing bytes in PlayerSaveData";
      return false;
    }
    return true;
  }
};

template <>
struct SaveSerializer<BoundedSave> {
  static constexpr std::uint32_t kMinSchemaVersion = 2;
  static constexpr std::uint32_t kSchemaVersion = 4;

  static bool Encode(const BoundedSave& v, std::string& outBytes, std::string* /*outError*/) {
    outBytes.clear();
    BinaryWriter w(outBytes);
    w.WriteU32(v.value);
    return true;
  }

  static bool Decode(std::string_view bytes, std::uint32_t /*schemaVersion*/, BoundedSave& outValue,
                     std::string* /*outError*/) {
    BinaryReader r(bytes);
    return r.ReadU32(outValue.value) && r.AtEnd();
  }
};

}  // namespace octarine

namespace {

void TestBinaryArchive() {
  std::cout << "[BinaryArchive: round-trip & bounds]\n";
  std::string buf;
  BinaryWriter w(buf);
  w.Reserve(128);
  w.WriteBool(true);
  w.WriteBool(false);
  w.WriteU8(0xABU);
  w.WriteU16(0xBEEFU);
  w.WriteU32(0x12345678U);
  w.WriteU64(0x0102030405060708ULL);
  w.WriteI8(-42);
  w.WriteI16(-1234);
  w.WriteI32(-987654);
  w.WriteI64(-900000000000LL);
  w.WriteF32(3.5F);
  w.WriteF64(-12.25);
  w.WriteVec2({1.25F, -2.5F});
  w.WriteVec3({3.0F, 4.0F, 5.0F});
  w.WriteVec4({6.0F, 7.0F, 8.0F, 9.0F});
  const std::array<std::uint8_t, 3> rawSpan = {9U, 8U, 7U};
  w.WriteBytes(rawSpan);
  Check(w.WriteString("octarine"), "WriteString succeeds");
  const std::vector<std::uint16_t> nums = {10U, 20U, 30U};
  Check(w.WriteVector(nums, [](BinaryWriter& bw, std::uint16_t v) { bw.WriteU16(v); }), "WriteVector succeeds");

  BinaryReader r(buf);
  bool b1 = false;
  bool b2 = true;
  std::uint8_t u8 = 0;
  std::uint16_t u16 = 0;
  std::uint32_t u32 = 0;
  std::uint64_t u64 = 0;
  std::int8_t i8 = 0;
  std::int16_t i16 = 0;
  std::int32_t i32 = 0;
  std::int64_t i64 = 0;
  float f32 = 0.0F;
  double f64 = 0.0;
  glm::vec2 v2{};
  glm::vec3 v3{};
  glm::vec4 v4{};
  std::array<std::uint8_t, 3> outSpan{};
  std::string outStr;
  std::vector<std::uint16_t> outNums;

  Check(r.ReadBool(b1) && r.ReadBool(b2) && b1 && !b2, "ReadBool round-trip");
  Check(r.ReadU8(u8) && u8 == 0xABU, "ReadU8 round-trip");
  Check(r.ReadU16(u16) && u16 == 0xBEEFU, "ReadU16 round-trip");
  Check(r.ReadU32(u32) && u32 == 0x12345678U, "ReadU32 round-trip");
  Check(r.ReadU64(u64) && u64 == 0x0102030405060708ULL, "ReadU64 round-trip");
  Check(r.ReadI8(i8) && i8 == -42, "ReadI8 round-trip");
  Check(r.ReadI16(i16) && i16 == -1234, "ReadI16 round-trip");
  Check(r.ReadI32(i32) && i32 == -987654, "ReadI32 round-trip");
  Check(r.ReadI64(i64) && i64 == -900000000000LL, "ReadI64 round-trip");
  Check(r.ReadF32(f32) && std::abs(f32 - 3.5F) < 1e-6F, "ReadF32 round-trip");
  Check(r.ReadF64(f64) && std::abs(f64 + 12.25) < 1e-12, "ReadF64 round-trip");
  Check(r.ReadVec2(v2) && v2.x == 1.25F && v2.y == -2.5F, "ReadVec2 round-trip");
  Check(r.ReadVec3(v3) && v3.x == 3.0F && v3.z == 5.0F, "ReadVec3 round-trip");
  Check(r.ReadVec4(v4) && v4.x == 6.0F && v4.w == 9.0F, "ReadVec4 round-trip");
  Check(r.ReadBytes(outSpan) && outSpan == rawSpan, "ReadBytes round-trip");
  Check(r.ReadString(outStr) && outStr == "octarine", "ReadString round-trip");
  Check(r.ReadVector(outNums, [](BinaryReader& br, std::uint16_t& v) { return br.ReadU16(v); }) && outNums == nums,
        "ReadVector round-trip");
  Check(r.AtEnd() && r.Remaining() == 0, "Reader consumed exact buffer");

  // Malformed length / count / invalid bool rejection
  std::string forged;
  BinaryWriter fw(forged);
  fw.WriteU32(999999999U);
  BinaryReader fr(forged);
  std::string badStr;
  Check(!fr.ReadString(badStr), "ReadString rejects forged huge length prefix");
  BinaryReader fr2(forged);
  std::vector<std::uint8_t> badVec;
  Check(!fr2.ReadVector(badVec, [](BinaryReader& br, std::uint8_t& v) { return br.ReadU8(v); }),
        "ReadVector rejects forged huge element count without OOM");

  const std::string badBoolBytes(1, '\x02');
  BinaryReader brBadBool(badBoolBytes);
  bool bv = false;
  Check(!brBadBool.ReadBool(bv), "ReadBool rejects non-0/1 byte");

  // WriteVector and ReadVector accept inline mutable lambdas.
  std::string mutBuf;
  BinaryWriter mutWriter(mutBuf);
  int wroteCount = 0;
  Check(mutWriter.WriteVector(nums,
                              [&wroteCount, seen = 0](BinaryWriter& bw, const std::uint16_t v) mutable {
                                ++seen;
                                wroteCount = seen;
                                bw.WriteU16(v);
                              }),
        "WriteVector accepts inline mutable lambda");
  Check(wroteCount == 3, "WriteVector invoked mutable lambda for each element");

  BinaryReader mutReader(mutBuf);
  std::vector<std::uint16_t> mutOut;
  int readCount = 0;
  Check(mutReader.ReadVector(mutOut,
                             [&readCount, seen = 0](BinaryReader& br, std::uint16_t& v) mutable {
                               ++seen;
                               readCount = seen;
                               return br.ReadU16(v);
                             }) &&
            mutOut == nums && readCount == 3,
        "ReadVector accepts inline mutable lambda");
}

void TestSaveStoreTypedAndMigrations(const std::filesystem::path& root) {
  std::cout << "[SaveStore: raw, typed SaveSerializer, migration, & custom codec]\n";
  SaveStore store(root.string());

  // Raw sandboxed operations & path traversal rejection
  Check(store.WriteRaw("raw/note.txt", "hello-cpp"), "WriteRaw succeeds");
  std::string rawOut;
  SaveErrorCode rawErr = SaveErrorCode::Ok;
  Check(store.ReadRaw("raw/note.txt", rawOut, 9, &rawErr) && rawOut == "hello-cpp",
        "ReadRaw succeeds at exact maxBytes");
  Check(!store.WriteRaw("../escape.txt", "nope"), "WriteRaw rejects traversal");
  Check(!store.ReadRaw("raw/note.txt", rawOut, 8, &rawErr) && rawErr == SaveErrorCode::TooLarge,
        "ReadRaw enforces maxBytes");
  Check(store.WriteRaw("raw/empty.txt", ""), "WriteRaw empty file succeeds");
  Check(store.ReadRaw("raw/empty.txt", rawOut, 16, &rawErr) && rawOut.empty(), "ReadRaw empty file succeeds");
  Check(store.RemoveRaw("raw/empty.txt"), "RemoveRaw empty file succeeds");
  Check(store.Exists("raw/note.txt"), "Exists returns true");
  Check(store.ListEntries("raw") == std::vector<std::string>{"note.txt"}, "ListEntries returns sorted names");
  Check(store.RemoveRaw("raw/note.txt") && !store.Exists("raw/note.txt"), "RemoveRaw deletes file");

  // Typed write & peek & read using SaveSerializer<PlayerSaveData> (auto-fills kSchemaVersion = 2)
  const PlayerSaveData v2Player{
      .heroName = "Ferry",
      .level = 12,
      .gold = 4500,
      .hp = 87.5F,
      .position = {128.0F, 256.0F},
      .inventory = {"lantern", "compass", "rope"},
      .stamina = 65,
  };
  const PlayerSlotMeta slotMeta{
      .zoneName = "Dockyard",
      .level = 12,
      .gold = 4500,
  };
  SaveWriteOptions wOpts;
  wOpts.timestampUtc = 1700000500ULL;
  const auto wr = store.WriteSaveTyped("slots/hero.csav", v2Player, slotMeta, wOpts);
  Check(wr.ok, "WriteSaveTyped succeeds");

  const auto peekRes = store.PeekSaveMetaTyped<PlayerSlotMeta>("slots/hero.csav");
  Check(peekRes.ok && peekRes.hasMeta && peekRes.meta.has_value(), "PeekSaveMetaTyped succeeds");
  CheckEq(peekRes.header.schemaVersion, 2U, "SaveSerializer::kSchemaVersion auto-populated header");
  if (peekRes.meta.has_value()) {
    CheckEq(peekRes.meta->zoneName, std::string("Dockyard"), "PeekSaveMetaTyped decoded binary meta zoneName");
    CheckEq(peekRes.meta->gold, 4500ULL, "PeekSaveMetaTyped decoded binary meta gold");
  }

  const auto readRes = store.ReadSaveTyped<PlayerSaveData, PlayerSlotMeta>("slots/hero.csav");
  Check(readRes.ok && readRes.meta.has_value(), "ReadSaveTyped succeeds");
  CheckEq(readRes.payload.heroName, std::string("Ferry"), "ReadSaveTyped heroName");
  CheckEq(readRes.payload.stamina, 65U, "ReadSaveTyped v2 stamina");
  CheckEq(readRes.payload.inventory.size(), std::size_t{3}, "ReadSaveTyped inventory size");
  Check(readRes.payload.position.x == 128.0F && readRes.payload.position.y == 256.0F, "ReadSaveTyped glm::vec2");

  // Schema v1 -> v2 migration (bytes without stamina field, schemaVersion = 1)
  std::string v1Bytes;
  {
    BinaryWriter w(v1Bytes);
    Check(w.WriteString("LegacyHero"), "Write v1 heroName");
    w.WriteU32(5);
    w.WriteU64(900);
    w.WriteF32(50.0F);
    w.WriteVec2({10.0F, 20.0F});
    Check(w.WriteVector(std::vector<std::string>{"torch"},
                        [](BinaryWriter& bw, const std::string& item) { return bw.WriteString(item); }),
          "Write v1 inventory");
  }
  SaveWriteOptions v1Opts;
  v1Opts.schemaVersion = 1U;
  Check(store.WriteSave("slots/legacy_v1.csav", v1Bytes, {}, v1Opts).ok, "Write raw v1 save");
  const auto migrated = store.ReadSaveTyped<PlayerSaveData>("slots/legacy_v1.csav");
  Check(migrated.ok, "ReadSaveTyped migrates v1 binary payload to v2 struct");
  CheckEq(migrated.header.schemaVersion, 1U, "Preserves original schemaVersion=1 in header");
  CheckEq(migrated.payload.heroName, std::string("LegacyHero"), "Migrated v1 heroName");
  CheckEq(migrated.payload.stamina, 100U, "Migrated v1 defaults stamina=100");

  // Explicit SaveCodec overload
  const TaggedTextCodec tagCodec{"CUSTOM:"};
  Check(store.WriteSaveWithCodec("slots/custom.csav", std::string("payload-body"), tagCodec).ok,
        "WriteSaveWithCodec succeeds");
  const auto tagRead = store.ReadSaveWithCodec<std::string>("slots/custom.csav", tagCodec);
  Check(tagRead.ok && tagRead.payload == "payload-body", "ReadSaveWithCodec round-trips");
}

void TestBackupRecoveryQuarantineListingAndDefaults(const std::filesystem::path& root) {
  std::cout << "[SaveStore: decoder backup recovery, selective quarantine, list, copy, defaults]\n";
  SaveStoreDefaults defaults;
  defaults.maxBackups = 2;
  defaults.requireSignature = true;
  defaults.key = octarine::crypto::DeriveKey256("cpp-store-default-key");
  SaveStore store(root.string(), defaults);

  // Generation 1 & Generation 2 using TaggedTextCodec
  const TaggedTextCodec tagCodec{"V1:"};
  Check(store.WriteSaveWithCodec("slots/rec.csav", std::string("first-gen"), tagCodec, {.timestampUtc = 100}).ok,
        "Write gen1");
  Check(store.WriteSaveWithCodec("slots/rec.csav", std::string("second-gen"), tagCodec, {.timestampUtc = 200}).ok,
        "Write gen2");

  // Overwrite primary (rotating second-gen -> .bak1) with a VALID signed OCSV envelope whose payload fails custom
  // decoder
  Check(store.WriteSave("slots/rec.csav", "BAD:corrupt-custom-payload", {}, {.timestampUtc = 300}).ok,
        "Overwrite primary with valid OCSV envelope containing invalid custom payload");

  // ReadSaveWithCodec runs decoder INSIDE candidate loop -> detects decoder failure on primary & recovers gen2!
  const auto recRes = store.ReadSaveWithCodec<std::string>("slots/rec.csav", tagCodec);
  Check(recRes.ok, "ReadSaveWithCodec recovers from .bak1 when primary custom decode fails");
  Check(recRes.recoveredFromBackup, "recoveredFromBackup == true");
  Check(recRes.primaryError.has_value() && *recRes.primaryError == SaveErrorCode::Corrupt, "primaryError == Corrupt");
  CheckEq(recRes.payload, std::string("second-gen"), "Recovered gen2 payload");

  // Selective quarantine: wrong explicit key must spare valid save; built-in/default key tamper must quarantine
  const auto wrongKeyRes = store.ReadSave(
      "slots/rec.csav", {.key = octarine::crypto::DeriveKey256("wrong"), .quarantineOnCorrupt = true, .quiet = true});
  Check(!wrongKeyRes.ok && wrongKeyRes.error == SaveErrorCode::Tampered, "Wrong explicit key fails as Tampered");
  Check(wrongKeyRes.quarantined.empty(), "Wrong explicit key does not quarantine valid files");
  Check(store.Exists("slots/rec.csav"), "Spared file still exists");

  // Corrupt primary AND backups with invalid OCSV bytes -> quarantine all failed candidates
  Check(store.WriteRaw("slots/bad.csav", "not-ocsv-1"), "Write bad primary");
  Check(store.WriteRaw("slots/bad.csav.bak1", "not-ocsv-2"), "Write bad backup");
  const auto qRes = store.ReadSave("slots/bad.csav", {.quarantineOnCorrupt = true, .quiet = true});
  Check(!qRes.ok && qRes.error == SaveErrorCode::InvalidFormat, "Unrecoverable read fails with InvalidFormat");
  CheckEq(qRes.quarantined.size(), std::size_t{2}, "Both corrupt candidates quarantined");
  Check(!store.Exists("slots/bad.csav") && !store.Exists("slots/bad.csav.bak1"), "Quarantined files moved");

  // ListSaves with custom extension & TimestampDesc sort
  Check(store.WriteSave("slots/older.csav", "a", {}, {.backup = false, .timestampUtc = 100}).ok, "Write older.csav");
  Check(store.WriteSave("slots/newer.csav", "b", "meta-b", {.backup = false, .timestampUtc = 500}).ok,
        "Write newer.csav");
  SaveListOptions listOpts;
  listOpts.peekMeta = true;
  listOpts.sortOrder = SaveSortOrder::TimestampDesc;
  listOpts.extensions = {".csav"};
  const auto listDesc = store.ListSaves("slots", listOpts);
  Check(listDesc.size() >= 2 && listDesc[0].name == "newer.csav" && listDesc[0].metaBytes == "meta-b",
        "ListSaves sorts TimestampDesc and peeks raw meta bytes");
  const auto listTrailingSlash = store.ListSaves("slots//", listOpts);
  Check(!listTrailingSlash.empty() && listTrailingSlash[0].path == "slots/newer.csav",
        "ListSaves normalizes repeated trailing separators");

  // CopySave & RemoveSave
  Check(store.CopySave("slots/newer.csav", "slots/copied.csav").ok, "CopySave succeeds");
  Check(store.ReadSave("slots/copied.csav").payloadBytes == "b", "Copied save verifies and reads");
  Check(store.RemoveSave("slots/copied.csav") && !store.Exists("slots/copied.csav"), "RemoveSave deletes save");

  // Raw fallback when allowRawFallback=true and requireSignature=false
  Check(store.WriteRaw("slots/raw_legacy.bin", "raw-bytes-v0"), "Write raw legacy file");
  const auto rawDeny = store.ReadSave("slots/raw_legacy.bin", {.allowRawFallback = true, .quiet = true});
  Check(!rawDeny.ok && rawDeny.error == SaveErrorCode::InvalidFormat,
        "requireSignature default (true) blocks raw fallback");
  const auto rawAllow = store.ReadSave("slots/raw_legacy.bin", {.requireSignature = false, .allowRawFallback = true});
  Check(rawAllow.ok && rawAllow.rawFallback && rawAllow.payloadBytes == "raw-bytes-v0",
        "Explicit requireSignature=false + allowRawFallback=true loads raw bytes");
}

void TestErrorMappingPeekAndListEdgeCases(const std::filesystem::path& root) {
  std::cout << "[SaveStore error mapping, peek, list, and copy edge cases]\n";
  Check(std::string(SaveErrorCodeToString(SaveErrorCode::Ok)) == "ok", "Error string Ok");
  Check(std::string(SaveErrorCodeToString(SaveErrorCode::NotFound)) == "not_found", "Error string NotFound");
  Check(std::string(SaveErrorCodeToString(SaveErrorCode::InvalidPath)) == "invalid_path", "Error string InvalidPath");
  Check(std::string(SaveErrorCodeToString(SaveErrorCode::InvalidFormat)) == "invalid_format",
        "Error string InvalidFormat");
  Check(std::string(SaveErrorCodeToString(SaveErrorCode::UnsupportedVersion)) == "unsupported_version",
        "Error string UnsupportedVersion");
  Check(std::string(SaveErrorCodeToString(SaveErrorCode::Tampered)) == "tampered", "Error string Tampered");
  Check(std::string(SaveErrorCodeToString(SaveErrorCode::Corrupt)) == "corrupt", "Error string Corrupt");
  Check(std::string(SaveErrorCodeToString(SaveErrorCode::DecompressionFailed)) == "decompression_failed",
        "Error string DecompressionFailed");
  Check(std::string(SaveErrorCodeToString(SaveErrorCode::CompressionFailed)) == "compression_failed",
        "Error string CompressionFailed");
  Check(std::string(SaveErrorCodeToString(SaveErrorCode::TooLarge)) == "too_large", "Error string TooLarge");
  Check(std::string(SaveErrorCodeToString(SaveErrorCode::Timeout)) == "timeout", "Error string Timeout");
  Check(std::string(SaveErrorCodeToString(SaveErrorCode::IoError)) == "io_error", "Error string IoError");

  Check(SaveErrorCodeFromEnvelope(SaveEnvelopeError::Ok) == SaveErrorCode::Ok, "Envelope Ok");
  Check(SaveErrorCodeFromEnvelope(SaveEnvelopeError::InvalidFormat) == SaveErrorCode::InvalidFormat,
        "Envelope InvalidFormat");
  Check(SaveErrorCodeFromEnvelope(SaveEnvelopeError::UnsupportedVersion) == SaveErrorCode::UnsupportedVersion,
        "Envelope UnsupportedVersion");
  Check(SaveErrorCodeFromEnvelope(SaveEnvelopeError::Corrupt) == SaveErrorCode::Corrupt, "Envelope Corrupt");
  Check(SaveErrorCodeFromEnvelope(SaveEnvelopeError::Tampered) == SaveErrorCode::Tampered, "Envelope Tampered");
  Check(SaveErrorCodeFromEnvelope(SaveEnvelopeError::TooLarge) == SaveErrorCode::TooLarge, "Envelope TooLarge");
  Check(SaveErrorCodeFromEnvelope(SaveEnvelopeError::DecompressionFailed) == SaveErrorCode::DecompressionFailed,
        "Envelope DecompressionFailed");
  Check(SaveErrorCodeFromEnvelope(SaveEnvelopeError::CompressionFailed) == SaveErrorCode::CompressionFailed,
        "Envelope CompressionFailed");

  SaveStore store(root.string());
  std::filesystem::create_directories(root / "edge" / "subdir");

  // Directory path rejected on ReadSave, PeekSaveMeta, and CopySave
  const auto readDir = store.ReadSave("edge/subdir", {.quiet = true});
  Check(!readDir.ok && readDir.error == SaveErrorCode::IoError, "ReadSave rejects directory with IoError");
  const auto peekDir = store.PeekSaveMeta("edge/subdir");
  Check(!peekDir.ok && peekDir.error == SaveErrorCode::IoError, "PeekSaveMeta rejects directory with IoError");
  const auto peekMissing = store.PeekSaveMeta("edge/missing.sav");
  Check(!peekMissing.ok && peekMissing.error == SaveErrorCode::NotFound,
        "PeekSaveMeta reports NotFound for missing file");
  const auto peekBadPath = store.PeekSaveMeta("../escape.sav");
  Check(!peekBadPath.ok && peekBadPath.error == SaveErrorCode::InvalidPath,
        "PeekSaveMeta rejects traversal with InvalidPath");

  // Short/truncated file rejected on PeekSaveMeta and reported invalid in ListSaves
  {
    std::ofstream out(root / "edge" / "short.sav", std::ios::binary);
    out << "OCSV";
  }
  const auto peekShort = store.PeekSaveMeta("edge/short.sav");
  Check(!peekShort.ok && peekShort.error == SaveErrorCode::InvalidFormat,
        "PeekSaveMeta rejects file shorter than OCSV header");

  // File with valid header but truncated metadata
  Check(store.WriteSave("edge/valid.sav", "payload-body", "meta-block-data", {.backup = false}).ok,
        "Write valid save with metadata");
  {
    std::ifstream in(root / "edge" / "valid.sav", std::ios::binary);
    std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::ofstream truncMeta(root / "edge" / "trunc_meta.sav", std::ios::binary);
    truncMeta.write(bytes.data(), static_cast<std::streamsize>(kSaveEnvelopeHeaderSize + 2));
    std::ofstream truncBody(root / "edge" / "trunc_body.sav", std::ios::binary);
    truncBody.write(bytes.data(), static_cast<std::streamsize>(bytes.size() - 2));
  }
  const auto peekTruncMeta = store.PeekSaveMeta("edge/trunc_meta.sav");
  Check(!peekTruncMeta.ok && peekTruncMeta.error == SaveErrorCode::Corrupt,
        "PeekSaveMeta rejects truncated metadata block");
  const auto peekTruncBody = store.PeekSaveMeta("edge/trunc_body.sav");
  Check(!peekTruncBody.ok && peekTruncBody.error == SaveErrorCode::Corrupt, "PeekSaveMeta rejects file size mismatch");

  // ListSaves with empty extensions filters .tmp and .bak, and inspectEnvelope=false skips header parsing
  {
    std::ofstream tmpOut(root / "edge" / "valid.sav.tmp", std::ios::binary);
    tmpOut << "temp";
    std::ofstream bakOut(root / "edge" / "valid.sav.bak", std::ios::binary);
    bakOut << "bak";
  }
  const auto listAllNoInspect =
      store.ListSaves("edge/", {.inspectEnvelope = false, .sortOrder = SaveSortOrder::NameAsc});
  Check(listAllNoInspect.size() == std::size_t{4} && listAllNoInspect[0].valid,
        "ListSaves with empty extensions filters .tmp/.bak and skips envelope inspection when disabled");
  const auto listMissingDir = store.ListSaves("nonexistent_dir");
  Check(listMissingDir.empty(), "ListSaves returns empty vector for missing directory");
  const auto listBadPath = store.ListSaves("../escape");
  Check(listBadPath.empty(), "ListSaves returns empty vector for traversal path");

  // CopySave error paths
  Check(store.CopySave("edge/valid.sav", "edge/valid.sav").ok, "CopySave same-path succeeds as no-op");
  Check(store.CopySave("edge/missing.sav", "edge/dst.sav").error == SaveErrorCode::NotFound,
        "CopySave missing source returns NotFound");
  Check(store.CopySave("edge/subdir", "edge/dst.sav").error == SaveErrorCode::IoError,
        "CopySave directory source returns IoError");
  Check(store.CopySave("../bad.sav", "edge/dst.sav").error == SaveErrorCode::InvalidPath,
        "CopySave traversal returns InvalidPath");
  Check(!store.RemoveSave("../bad.sav"), "RemoveSave rejects traversal path");

  // ListSaves(".") normalizes prefix identically to ListSaves("")
  Check(store.WriteSave("root_slot.sav", "root-body", "", {.backup = false}).ok, "Write root save");
  const auto dotList = store.ListSaves(".", {.extensions = {".sav"}});
  Check(dotList.size() == std::size_t{1} && dotList[0].path == "root_slot.sav",
        "ListSaves('.') normalizes entry paths without './' prefix");

  // ReadRaw with maxBytes == SIZE_MAX does not wrap remaining + 1
  Check(store.WriteRaw("edge/raw.txt", "raw-payload"), "WriteRaw fixture");
  std::string rawOut;
  Check(store.ReadRaw("edge/raw.txt", rawOut, std::numeric_limits<std::size_t>::max()) && rawOut == "raw-payload",
        "ReadRaw with SIZE_MAX succeeds without overflow");
}

void TestSchemaVersionGuard(const std::filesystem::path& root) {
  std::cout << "[SaveStore: schema version guard & downgrade protection]\n";
  SaveStore store(root.string());

  const PlayerSaveData v2Data{
      .heroName = "V2Hero",
      .level = 9,
      .gold = 100,
      .hp = 80.0F,
      .position = {1.0F, 2.0F},
      .inventory = {"map"},
      .stamina = 77,
  };
  const PlayerSlotMeta v2Meta{.zoneName = "Harbor", .level = 9, .gold = 100};
  const PlayerSlotMeta v3Meta{.zoneName = "Citadel", .level = 15, .gold = 999};

  // Write v2 first (will rotate to .bak), then overwrite with a v3 save from a newer game build.
  Check(store.WriteSaveTyped("slots/future.csav", v2Data, v2Meta, {.timestampUtc = 100}).ok, "Write v2 save");
  Check(store
            .WriteSaveTyped("slots/future.csav", std::string("v3-binary-body"), v3Meta,
                            {.schemaVersion = 3U, .timestampUtc = 200})
            .ok,
        "Overwrite with v3 save");

  // Auto-enforces maxSchemaVersion = PlayerSaveData::kSchemaVersion (2), spares primary from
  // quarantine, and stops before rolling back to the older v2 .bak!
  const auto blocked = store.ReadSaveTyped<PlayerSaveData, PlayerSlotMeta>(
      "slots/future.csav", {.quarantineOnCorrupt = true, .quiet = true});
  Check(!blocked.ok && blocked.error == SaveErrorCode::UnsupportedVersion,
        "Future schema v3 rejected with UnsupportedVersion");
  Check(blocked.quarantined.empty() && store.Exists("slots/future.csav"),
        "UnsupportedVersion save spared from quarantine");
  Check(!blocked.recoveredFromBackup && blocked.attempted.size() == std::size_t{1},
        "UnsupportedVersion stops candidate loop instead of rolling back to .bak");

  // Explicit opt-in allows backup fallback
  const auto fallbackAllowed = store.ReadSaveTyped<PlayerSaveData, PlayerSlotMeta>(
      "slots/future.csav", {.allowBackupOnUnsupportedVersion = true, .quiet = true});
  Check(fallbackAllowed.ok && fallbackAllowed.recoveredFromBackup && fallbackAllowed.payload.heroName == "V2Hero",
        "allowBackupOnUnsupportedVersion=true opts into .bak recovery");

  // PeekSaveMeta and ListSaves remain version-agnostic so UI can display 'Newer version (v3)'
  const auto peekFuture = store.PeekSaveMetaTyped<PlayerSlotMeta>("slots/future.csav");
  Check(peekFuture.ok && peekFuture.header.schemaVersion == 3U && peekFuture.meta.has_value() &&
            peekFuture.meta->zoneName == "Citadel",
        "PeekSaveMetaTyped remains version-agnostic for future v3 saves");
  const auto listedFuture = store.ListSaves("slots", {.peekMeta = true, .extensions = {".csav"}});
  Check(listedFuture.size() == std::size_t{1} && listedFuture[0].valid && listedFuture[0].schemaVersion == 3U,
        "ListSaves remains valid=true with schemaVersion=3");

  // Untyped ReadSave has no codec bound and reads v3 payload
  const auto rawV3 = store.ReadSave("slots/future.csav");
  Check(rawV3.ok && rawV3.payloadBytes == "v3-binary-body", "Unbounded ReadSave reads v3 payload");

  // kMinSchemaVersion (2) & kSchemaVersion (4) range on BoundedSave
  Check(store.WriteSaveTyped("slots/bounded.csav", BoundedSave{11}, {.backup = false, .schemaVersion = 1U}).ok,
        "Write v1 bounded save");
  const auto tooOld = store.ReadSaveTyped<BoundedSave>("slots/bounded.csav", {.quiet = true});
  Check(!tooOld.ok && tooOld.error == SaveErrorCode::UnsupportedVersion,
        "Save below kMinSchemaVersion=2 rejected as UnsupportedVersion");

  // Explicit opts.minSchemaVersion overrides codec kMinSchemaVersion
  const auto overrideMin = store.ReadSaveTyped<BoundedSave>("slots/bounded.csav", {.minSchemaVersion = 1U});
  Check(overrideMin.ok && overrideMin.header.schemaVersion == 1U && overrideMin.payload.value == 11U,
        "Explicit opts.minSchemaVersion overrides codec kMinSchemaVersion");

  Check(store.WriteSaveTyped("slots/bounded.csav", BoundedSave{42}, {.backup = false}).ok,
        "Write bounded save with auto schemaVersion=4");
  const auto inRange = store.ReadSaveTyped<BoundedSave>("slots/bounded.csav");
  Check(inRange.ok && inRange.header.schemaVersion == 4U && inRange.payload.value == 42U,
        "Save within [kMinSchemaVersion, kSchemaVersion] succeeds");

  // Explicit opts.maxSchemaVersion overrides codec kSchemaVersion
  Check(store.WriteSaveTyped("slots/bounded_v5.csav", BoundedSave{99}, {.backup = false, .schemaVersion = 5U}).ok,
        "Write v5 bounded save");
  const auto overrideMax = store.ReadSaveTyped<BoundedSave>("slots/bounded_v5.csav", {.maxSchemaVersion = UINT32_MAX});
  Check(overrideMax.ok && overrideMax.header.schemaVersion == 5U && overrideMax.payload.value == 99U,
        "Explicit opts.maxSchemaVersion overrides codec kSchemaVersion");

  // SaveStoreDefaults bounds apply to untyped ReadSave, but do not relax stricter codec bounds
  store.Defaults().minSchemaVersion = 2U;
  store.Defaults().maxSchemaVersion = 10U;
  const auto defaultRejectedRaw = store.ReadSave("slots/bounded.csav", {.quiet = true});
  Check(defaultRejectedRaw.ok && defaultRejectedRaw.header.schemaVersion == 4U,
        "Untyped ReadSave succeeds within SaveStoreDefaults [2, 10]");
  Check(store.WriteSave("slots/raw_v1.csav", "raw-v1", "", {.backup = false, .schemaVersion = 1U}).ok,
        "Write raw v1 save");
  const auto defaultTooOld = store.ReadSave("slots/raw_v1.csav", {.quiet = true});
  Check(!defaultTooOld.ok && defaultTooOld.error == SaveErrorCode::UnsupportedVersion,
        "Untyped ReadSave enforces SaveStoreDefaults::minSchemaVersion");
  const auto codecStillStrict = store.ReadSaveTyped<BoundedSave>("slots/bounded_v5.csav", {.quiet = true});
  Check(!codecStillStrict.ok && codecStillStrict.error == SaveErrorCode::UnsupportedVersion,
        "Codec kSchemaVersion=4 is not relaxed by looser SaveStoreDefaults::maxSchemaVersion=10");
  const auto quietTraversal = store.ReadSave("../escape.sav", {.quiet = true});
  Check(!quietTraversal.ok && quietTraversal.error == SaveErrorCode::InvalidPath,
        "Quiet ReadSave rejects path traversal with InvalidPath");
  store.Defaults() = SaveStoreDefaults{};
}

}  // namespace

OCTARINE_TEST_SUITE(SaveStoreTest) {
  Logger::Init();
  const auto testRoot = std::filesystem::temp_directory_path() / "octarine-save-store-test";
  std::filesystem::remove_all(testRoot);
  std::filesystem::create_directories(testRoot);

  TestBinaryArchive();
  TestSaveStoreTypedAndMigrations(testRoot / "typed");
  TestBackupRecoveryQuarantineListingAndDefaults(testRoot / "recovery");
  TestErrorMappingPeekAndListEdgeCases(testRoot / "edge_cases");
  TestSchemaVersionGuard(testRoot / "version_guard");

  std::filesystem::remove_all(testRoot);
  return octarine::test::ReportSummary("OctarineSaveStoreTest");
}
