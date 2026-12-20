#pragma once

#include <algorithm>
#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "General/SaveEnvelope.h"

namespace octarine {

inline constexpr std::size_t kMaxConfigurableSaveBytes = 256ULL * 1024ULL * 1024ULL;
inline constexpr std::size_t kDefaultCopySaveCapBytes = 64ULL * 1024ULL * 1024ULL;

enum class SaveErrorCode : std::uint8_t {
  Ok = 0,
  NotFound,
  InvalidPath,
  InvalidFormat,
  UnsupportedVersion,
  Tampered,
  Corrupt,
  DecompressionFailed,
  CompressionFailed,
  TooLarge,
  Timeout,
  IoError,
};

[[nodiscard]] const char* SaveErrorCodeToString(SaveErrorCode code) noexcept;
[[nodiscard]] SaveErrorCode SaveErrorCodeFromEnvelope(SaveEnvelopeError err) noexcept;
[[nodiscard]] bool IsQuarantinableSaveError(SaveErrorCode code, bool hasExplicitKeyOverride = false) noexcept;

// Specialize SaveSerializer<T> for any C++ save or metadata type to enable zero-boilerplate
// SaveStore::WriteSaveTyped / ReadSaveTyped / PeekSaveMetaTyped calls.
//
// Required static interface:
//   static bool Encode(const T& value, std::string& outBytes, std::string* outError);
//   static bool Decode(std::string_view bytes, std::uint32_t schemaVersion, T& outValue, std::string* outError);
//
// Optional static members:
//   static constexpr std::uint32_t kSchemaVersion = ...;      (auto-fills write schema & max read bound)
//   static constexpr std::uint32_t kMinSchemaVersion = ...;   (auto-fills min read bound)
template <typename T>
struct SaveSerializer;

template <typename Codec, typename T>
concept SaveCodec = requires(const Codec& codec, const T& value, std::string& outBytes, std::string_view bytes,
                             std::uint32_t schemaVersion, T& outValue, std::string* outError) {
  { codec.Encode(value, outBytes, outError) } -> std::convertible_to<bool>;
  { codec.Decode(bytes, schemaVersion, outValue, outError) } -> std::convertible_to<bool>;
};

template <typename Codec>
concept HasCodecSchemaVersion = requires {
  { Codec::kSchemaVersion } -> std::convertible_to<std::uint32_t>;
};

template <typename Codec>
concept HasCodecMinSchemaVersion = requires {
  { Codec::kMinSchemaVersion } -> std::convertible_to<std::uint32_t>;
};

template <typename T>
struct DefaultSaveCodecVersionBase {};

template <typename T>
  requires requires {
    { SaveSerializer<T>::kSchemaVersion } -> std::convertible_to<std::uint32_t>;
  }
struct DefaultSaveCodecVersionBase<T> {
  static constexpr std::uint32_t kSchemaVersion = static_cast<std::uint32_t>(SaveSerializer<T>::kSchemaVersion);
};

template <typename T>
struct DefaultSaveCodecMinVersionBase {};

template <typename T>
  requires requires {
    { SaveSerializer<T>::kMinSchemaVersion } -> std::convertible_to<std::uint32_t>;
  }
struct DefaultSaveCodecMinVersionBase<T> {
  static constexpr std::uint32_t kMinSchemaVersion = static_cast<std::uint32_t>(SaveSerializer<T>::kMinSchemaVersion);
};

// Bridges static SaveSerializer<T> specializations to the SaveCodec concept.
template <typename T>
struct DefaultSaveCodec : DefaultSaveCodecVersionBase<T>, DefaultSaveCodecMinVersionBase<T> {
  bool Encode(const T& value, std::string& outBytes, std::string* outError) const {
    return SaveSerializer<T>::Encode(value, outBytes, outError);
  }
  bool Decode(std::string_view bytes, std::uint32_t schemaVersion, T& outValue, std::string* outError) const {
    return SaveSerializer<T>::Decode(bytes, schemaVersion, outValue, outError);
  }
};

// Built-in identity serializer for raw byte buffers.
template <>
struct SaveSerializer<std::string> {
  static bool Encode(const std::string& value, std::string& outBytes, std::string* /*outError*/) {
    outBytes = value;
    return true;
  }
  static bool Decode(std::string_view bytes, std::uint32_t /*schemaVersion*/, std::string& outValue,
                     std::string* /*outError*/) {
    outValue.assign(bytes.data(), bytes.size());
    return true;
  }
};

struct SaveStoreDefaults {
  bool compress{true};
  bool sign{true};
  bool backup{true};
  int maxBackups{1};
  bool requireSignature{false};
  std::size_t maxUncompressedBytes{kSaveEnvelopeDefaultMaxPayloadBytes};
  std::size_t maxMetaBytes{kSaveEnvelopeDefaultMaxMetaBytes};
  int compressionLevel{6};
  std::optional<std::array<std::uint8_t, 32>> key{};
  std::optional<std::uint32_t> minSchemaVersion{};
  std::optional<std::uint32_t> maxSchemaVersion{};
};

struct SaveWriteOptions {
  std::optional<bool> compress{};
  std::optional<bool> sign{};
  std::optional<bool> backup{};
  std::optional<int> maxBackups{};
  std::optional<std::uint32_t> schemaVersion{};
  std::optional<std::uint64_t> timestampUtc{};
  std::optional<std::array<std::uint8_t, 32>> key{};
  std::optional<int> compressionLevel{};
};

struct SaveReadOptions {
  bool useBackup{true};
  std::optional<bool> requireSignature{};
  std::optional<std::array<std::uint8_t, 32>> key{};
  std::optional<std::size_t> maxUncompressedBytes{};
  std::optional<std::size_t> maxMetaBytes{};
  std::optional<std::uint32_t> minSchemaVersion{};
  std::optional<std::uint32_t> maxSchemaVersion{};
  bool allowBackupOnUnsupportedVersion{false};
  bool allowRawFallback{false};
  bool quarantineOnCorrupt{false};
  bool quiet{false};
};

struct SavePeekOptions {
  std::optional<std::size_t> maxMetaBytes{};
};

enum class SaveSortOrder : std::uint8_t {
  NameAsc = 0,
  TimestampDesc,
};

struct SaveListOptions {
  bool peekMeta{false};
  bool inspectEnvelope{true};
  SaveSortOrder sortOrder{SaveSortOrder::NameAsc};
  std::optional<std::size_t> maxMetaBytes{};
  std::vector<std::string> extensions{".sav"};
};

struct SaveWriteResult {
  bool ok{false};
  SaveErrorCode error{SaveErrorCode::Ok};
  std::string errorMessage{};

  explicit operator bool() const noexcept { return ok; }
};

struct SaveAttemptRecord {
  std::string path{};
  SaveErrorCode code{SaveErrorCode::Ok};
  std::string message{};
};

struct SaveReadResult {
  bool ok{false};
  SaveErrorCode error{SaveErrorCode::Ok};
  std::string errorMessage{};
  std::string path{};
  std::string loadedPath{};
  SaveEnvelopeHeader header{};
  std::string metaBytes{};
  std::string payloadBytes{};
  bool rawFallback{false};
  bool recoveredFromBackup{false};
  std::optional<SaveErrorCode> primaryError{};
  std::string primaryErrorMessage{};
  std::vector<SaveAttemptRecord> attempted{};
  std::vector<std::string> quarantined{};

  explicit operator bool() const noexcept { return ok; }
};

struct SavePeekResult {
  bool ok{false};
  SaveErrorCode error{SaveErrorCode::Ok};
  std::string errorMessage{};
  std::string path{};
  SaveEnvelopeHeader header{};
  std::string metaBytes{};
  bool hasMeta{false};

  explicit operator bool() const noexcept { return ok; }
};

struct SaveListEntry {
  std::string name{};
  std::string path{};
  bool valid{false};
  std::uint64_t sizeBytes{0};
  std::uint64_t timestampUtc{0};
  std::uint32_t schemaVersion{0};
  SaveErrorCode error{SaveErrorCode::Ok};
  std::string errorMessage{};
  std::string metaBytes{};
  bool hasMeta{false};
};

template <typename TPayload, typename TMeta = std::string>
struct SaveTypedReadResult {
  bool ok{false};
  SaveErrorCode error{SaveErrorCode::Ok};
  std::string errorMessage{};
  std::string path{};
  std::string loadedPath{};
  SaveEnvelopeHeader header{};
  std::optional<TMeta> meta{};
  TPayload payload{};
  bool rawFallback{false};
  bool recoveredFromBackup{false};
  std::optional<SaveErrorCode> primaryError{};
  std::string primaryErrorMessage{};
  std::vector<SaveAttemptRecord> attempted{};
  std::vector<std::string> quarantined{};

  explicit operator bool() const noexcept { return ok; }

  void CopyDiagnosticsFrom(const SaveReadResult& src) {
    ok = src.ok;
    error = src.error;
    errorMessage = src.errorMessage;
    path = src.path;
    loadedPath = src.loadedPath;
    header = src.header;
    rawFallback = src.rawFallback;
    recoveredFromBackup = src.recoveredFromBackup;
    primaryError = src.primaryError;
    primaryErrorMessage = src.primaryErrorMessage;
    attempted = src.attempted;
    quarantined = src.quarantined;
  }
};

template <typename TMeta>
struct SaveTypedPeekResult {
  bool ok{false};
  SaveErrorCode error{SaveErrorCode::Ok};
  std::string errorMessage{};
  std::string path{};
  SaveEnvelopeHeader header{};
  std::optional<TMeta> meta{};
  bool hasMeta{false};

  explicit operator bool() const noexcept { return ok; }
};

// Format-agnostic, synchronous C++ save manager rooted at a sandboxed directory.
// Wraps file_sandbox atomic writes, rolling backup recovery, selective quarantine, and
// OCSV v1 SaveEnvelope integrity/compression. Shared by C++ game systems and Lua storage.*.
class SaveStore {
 public:
  using DecodeCallback =
      std::function<bool(std::string_view payloadBytes, std::string_view metaBytes, const SaveEnvelopeHeader& header,
                         bool isRawFallback, SaveErrorCode& outError, std::string& outMessage)>;

  explicit SaveStore(std::string rootPath = {}, SaveStoreDefaults defaults = {})
      : rootPath_(std::move(rootPath)), defaults_(defaults) {}

  [[nodiscard]] const std::string& GetRootPath() const noexcept { return rootPath_; }
  void SetRootPath(std::string rootPath) { rootPath_ = std::move(rootPath); }

  [[nodiscard]] const SaveStoreDefaults& Defaults() const noexcept { return defaults_; }
  [[nodiscard]] SaveStoreDefaults& Defaults() noexcept { return defaults_; }

  [[nodiscard]] std::string ResolvePath(const std::string& relativePath, const char* opLabel = "save",
                                        bool quiet = false) const;

  // Low-level sandboxed raw file primitives
  [[nodiscard]] bool WriteRaw(const std::string& relativePath, std::string_view contents) const;
  [[nodiscard]] bool ReadRaw(const std::string& relativePath, std::string& outBytes,
                             std::size_t maxBytes = kMaxConfigurableSaveBytes, SaveErrorCode* outError = nullptr,
                             std::string* outErrorMessage = nullptr) const;
  [[nodiscard]] bool Exists(const std::string& relativePath) const;
  [[nodiscard]] bool RemoveRaw(const std::string& relativePath) const;
  [[nodiscard]] std::vector<std::string> ListEntries(const std::string& relativeDir = {}) const;

  // High-level byte-oriented OCSV v1 operations
  [[nodiscard]] SaveWriteResult WriteSave(const std::string& relativePath, std::string_view payloadBytes,
                                          std::string_view metaBytes = {}, const SaveWriteOptions& opts = {}) const;

  [[nodiscard]] SaveReadResult ReadSave(const std::string& relativePath, const SaveReadOptions& opts = {}) const;

  // Runs `decodeFn` inside the backup-fallback candidate loop so custom decode errors trigger
  // backup recovery and selective quarantine automatically.
  [[nodiscard]] SaveReadResult ReadSaveWithDecoder(const std::string& relativePath, const SaveReadOptions& opts,
                                                   const DecodeCallback& decodeFn) const;

  [[nodiscard]] SavePeekResult PeekSaveMeta(const std::string& relativePath, const SavePeekOptions& opts = {}) const;

  [[nodiscard]] std::vector<SaveListEntry> ListSaves(const std::string& dirRel = {},
                                                     const SaveListOptions& opts = {}) const;

  [[nodiscard]] SaveWriteResult CopySave(const std::string& srcRelativePath, const std::string& dstRelativePath,
                                         std::optional<int> maxBackups = std::nullopt) const;

  [[nodiscard]] bool RemoveSave(const std::string& relativePath) const;

  // Typed C++20 codec helpers (explicit codec overloads)
  template <typename TPayload, SaveCodec<TPayload> Codec>
  [[nodiscard]] SaveWriteResult WriteSaveWithCodec(const std::string& relativePath, const TPayload& payload,
                                                   const Codec& codec, const SaveWriteOptions& opts = {}) const {
    std::string payloadBytes;
    std::string err;
    if (!codec.Encode(payload, payloadBytes, &err)) {
      return MakeEncodeFailure(relativePath, "payload", err);
    }
    return WriteSave(relativePath, payloadBytes, {}, ApplyCodecSchemaVersion(codec, opts));
  }

  template <typename TPayload, typename TMeta, SaveCodec<TPayload> PayloadCodec, SaveCodec<TMeta> MetaCodec>
  [[nodiscard]] SaveWriteResult WriteSaveWithCodec(const std::string& relativePath, const TPayload& payload,
                                                   const PayloadCodec& payloadCodec, const TMeta& meta,
                                                   const MetaCodec& metaCodec,
                                                   const SaveWriteOptions& opts = {}) const {
    std::string payloadBytes;
    std::string err;
    if (!payloadCodec.Encode(payload, payloadBytes, &err)) {
      return MakeEncodeFailure(relativePath, "payload", err);
    }
    std::string metaBytes;
    if (!metaCodec.Encode(meta, metaBytes, &err)) {
      return MakeEncodeFailure(relativePath, "meta", err);
    }
    return WriteSave(relativePath, payloadBytes, metaBytes, ApplyCodecSchemaVersion(payloadCodec, opts));
  }

  template <typename TPayload, SaveCodec<TPayload> Codec>
  [[nodiscard]] SaveTypedReadResult<TPayload> ReadSaveWithCodec(const std::string& relativePath, const Codec& codec,
                                                                const SaveReadOptions& opts = {}) const {
    SaveTypedReadResult<TPayload> typed;
    const SaveReadResult raw = ReadSaveWithDecoder(
        relativePath, ApplyCodecReadSchemaBounds(codec, opts),
        [&](std::string_view payloadBytes, std::string_view /*metaBytes*/, const SaveEnvelopeHeader& hdr,
            bool /*isRawFallback*/, SaveErrorCode& outCode, std::string& outMsg) {
          TPayload decoded{};
          std::string decodeErr;
          if (!codec.Decode(payloadBytes, hdr.schemaVersion, decoded, &decodeErr)) {
            outCode = SaveErrorCode::Corrupt;
            outMsg = decodeErr.empty() ? std::string("failed to decode save payload") : std::move(decodeErr);
            return false;
          }
          typed.payload = std::move(decoded);
          return true;
        });
    typed.CopyDiagnosticsFrom(raw);
    if (raw.ok && !raw.metaBytes.empty()) {
      typed.meta = raw.metaBytes;
    }
    return typed;
  }

  template <typename TPayload, typename TMeta, SaveCodec<TPayload> PayloadCodec, SaveCodec<TMeta> MetaCodec>
  [[nodiscard]] SaveTypedReadResult<TPayload, TMeta> ReadSaveWithCodec(const std::string& relativePath,
                                                                       const PayloadCodec& payloadCodec,
                                                                       const MetaCodec& metaCodec,
                                                                       const SaveReadOptions& opts = {}) const {
    SaveTypedReadResult<TPayload, TMeta> typed;
    const SaveReadResult raw = ReadSaveWithDecoder(
        relativePath, ApplyCodecReadSchemaBounds(payloadCodec, opts),
        [&](std::string_view payloadBytes, std::string_view metaBytes, const SaveEnvelopeHeader& hdr,
            bool /*isRawFallback*/, SaveErrorCode& outCode, std::string& outMsg) {
          TPayload decodedPayload{};
          std::string decodeErr;
          if (!payloadCodec.Decode(payloadBytes, hdr.schemaVersion, decodedPayload, &decodeErr)) {
            outCode = SaveErrorCode::Corrupt;
            outMsg = decodeErr.empty() ? std::string("failed to decode save payload") : std::move(decodeErr);
            return false;
          }
          std::optional<TMeta> decodedMeta;
          if (!metaBytes.empty()) {
            TMeta metaObj{};
            if (!metaCodec.Decode(metaBytes, hdr.schemaVersion, metaObj, &decodeErr)) {
              outCode = SaveErrorCode::Corrupt;
              outMsg = decodeErr.empty() ? std::string("failed to decode save metadata") : std::move(decodeErr);
              return false;
            }
            decodedMeta = std::move(metaObj);
          }
          typed.payload = std::move(decodedPayload);
          typed.meta = std::move(decodedMeta);
          return true;
        });
    typed.CopyDiagnosticsFrom(raw);
    return typed;
  }

  template <typename TMeta, SaveCodec<TMeta> MetaCodec>
  [[nodiscard]] SaveTypedPeekResult<TMeta> PeekSaveMetaWithCodec(const std::string& relativePath,
                                                                 const MetaCodec& metaCodec,
                                                                 const SavePeekOptions& opts = {}) const {
    SaveTypedPeekResult<TMeta> typed;
    const SavePeekResult raw = PeekSaveMeta(relativePath, opts);
    typed.error = raw.error;
    typed.errorMessage = raw.errorMessage;
    typed.path = raw.path;
    typed.header = raw.header;
    typed.hasMeta = raw.hasMeta;
    if (!raw.ok) {
      return typed;
    }
    if (raw.hasMeta) {
      TMeta decoded{};
      std::string err;
      if (!metaCodec.Decode(raw.metaBytes, raw.header.schemaVersion, decoded, &err)) {
        typed.ok = false;
        typed.error = SaveErrorCode::Corrupt;
        typed.errorMessage = err.empty() ? std::string("failed to decode save metadata") : std::move(err);
        return typed;
      }
      typed.meta = std::move(decoded);
    }
    typed.ok = true;
    return typed;
  }

  // Trait-based C++20 helpers (using octarine::SaveSerializer<T>)
  template <typename TPayload>
    requires SaveCodec<DefaultSaveCodec<TPayload>, TPayload>
  [[nodiscard]] SaveWriteResult WriteSaveTyped(const std::string& relativePath, const TPayload& payload,
                                               const SaveWriteOptions& opts = {}) const {
    return WriteSaveWithCodec(relativePath, payload, DefaultSaveCodec<TPayload>{}, opts);
  }

  template <typename TPayload, typename TMeta>
    requires SaveCodec<DefaultSaveCodec<TPayload>, TPayload> && SaveCodec<DefaultSaveCodec<TMeta>, TMeta>
  [[nodiscard]] SaveWriteResult WriteSaveTyped(const std::string& relativePath, const TPayload& payload,
                                               const TMeta& meta, const SaveWriteOptions& opts = {}) const {
    return WriteSaveWithCodec(relativePath, payload, DefaultSaveCodec<TPayload>{}, meta, DefaultSaveCodec<TMeta>{},
                              opts);
  }

  template <typename TPayload>
    requires SaveCodec<DefaultSaveCodec<TPayload>, TPayload>
  [[nodiscard]] SaveTypedReadResult<TPayload> ReadSaveTyped(const std::string& relativePath,
                                                            const SaveReadOptions& opts = {}) const {
    return ReadSaveWithCodec<TPayload>(relativePath, DefaultSaveCodec<TPayload>{}, opts);
  }

  template <typename TPayload, typename TMeta>
    requires SaveCodec<DefaultSaveCodec<TPayload>, TPayload> && SaveCodec<DefaultSaveCodec<TMeta>, TMeta>
  [[nodiscard]] SaveTypedReadResult<TPayload, TMeta> ReadSaveTyped(const std::string& relativePath,
                                                                   const SaveReadOptions& opts = {}) const {
    return ReadSaveWithCodec<TPayload, TMeta>(relativePath, DefaultSaveCodec<TPayload>{}, DefaultSaveCodec<TMeta>{},
                                              opts);
  }

  template <typename TMeta>
    requires SaveCodec<DefaultSaveCodec<TMeta>, TMeta>
  [[nodiscard]] SaveTypedPeekResult<TMeta> PeekSaveMetaTyped(const std::string& relativePath,
                                                             const SavePeekOptions& opts = {}) const {
    return PeekSaveMetaWithCodec<TMeta>(relativePath, DefaultSaveCodec<TMeta>{}, opts);
  }

 private:
  template <typename Codec>
  [[nodiscard]] static SaveWriteOptions ApplyCodecSchemaVersion(const Codec& /*codec*/,
                                                                SaveWriteOptions opts) noexcept {
    if constexpr (HasCodecSchemaVersion<Codec>) {
      if (!opts.schemaVersion.has_value()) {
        opts.schemaVersion = static_cast<std::uint32_t>(Codec::kSchemaVersion);
      }
    }
    return opts;
  }

  template <typename Codec>
  [[nodiscard]] static SaveReadOptions ApplyCodecReadSchemaBounds(const Codec& /*codec*/,
                                                                  SaveReadOptions opts) noexcept {
    if constexpr (HasCodecSchemaVersion<Codec>) {
      if (!opts.maxSchemaVersion.has_value()) {
        opts.maxSchemaVersion = static_cast<std::uint32_t>(Codec::kSchemaVersion);
      }
    }
    if constexpr (HasCodecMinSchemaVersion<Codec>) {
      if (!opts.minSchemaVersion.has_value()) {
        opts.minSchemaVersion = static_cast<std::uint32_t>(Codec::kMinSchemaVersion);
      }
    }
    return opts;
  }

  [[nodiscard]] static SaveWriteResult MakeEncodeFailure(const std::string& relativePath, const char* part,
                                                         const std::string& err);

  std::string rootPath_{};
  SaveStoreDefaults defaults_{};
};

}  // namespace octarine
