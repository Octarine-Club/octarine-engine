#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace octarine {

inline constexpr std::array<char, 4> kSaveEnvelopeMagic = {'O', 'C', 'S', 'V'};
inline constexpr std::uint16_t kSaveEnvelopeVersion = 1;
inline constexpr std::size_t kSaveEnvelopeHeaderSize = 56;
inline constexpr std::size_t kSaveEnvelopeTrailerSize = 16;
inline constexpr std::size_t kSaveEnvelopeMinSize = kSaveEnvelopeHeaderSize + kSaveEnvelopeTrailerSize;
inline constexpr std::size_t kSaveEnvelopeDefaultMaxPayloadBytes = 32ULL * 1024ULL * 1024ULL;
inline constexpr std::size_t kSaveEnvelopeDefaultMaxMetaBytes = 16ULL * 1024ULL;

inline constexpr std::uint16_t kSaveFlagCompressed = 0x0001U;
inline constexpr std::uint16_t kSaveFlagKeyedMac = 0x0002U;
inline constexpr std::uint16_t kSaveFlagHasMeta = 0x0004U;
inline constexpr std::uint16_t kSaveFlagEncrypted = 0x0008U;
inline constexpr std::uint16_t kSaveFlagKnownMask = 0x000FU;

enum class SaveEnvelopeError : std::uint8_t {
  Ok = 0,
  InvalidFormat,
  UnsupportedVersion,
  Corrupt,
  Tampered,
  TooLarge,
  DecompressionFailed,
  CompressionFailed,
};

[[nodiscard]] const char* SaveEnvelopeErrorToString(SaveEnvelopeError err) noexcept;

struct SaveEnvelopeHeader {
  std::uint16_t envelopeVersion{kSaveEnvelopeVersion};
  std::uint16_t flags{0};
  std::uint32_t schemaVersion{0};
  std::uint64_t timestampUtc{0};
  std::uint32_t uncompressedSize{0};
  std::uint32_t compressedSize{0};
  std::uint32_t metaSize{0};
  std::uint32_t metaCrc32{0};
  std::uint32_t payloadCrc32{0};
  std::array<std::uint8_t, 16> salt{};
};

struct SaveEnvelopePackOptions {
  bool compress{true};
  bool sign{true};
  std::uint32_t schemaVersion{0};
  std::optional<std::uint64_t> timestampUtc{};
  std::optional<std::array<std::uint8_t, 32>> key{};
  std::optional<std::array<std::uint8_t, 16>> saltOverride{};
  std::size_t maxUncompressedBytes{kSaveEnvelopeDefaultMaxPayloadBytes};
  std::size_t maxMetaBytes{kSaveEnvelopeDefaultMaxMetaBytes};
  int compressionLevel{6};
};

struct SaveEnvelopeUnpackOptions {
  bool requireSignature{false};
  std::optional<std::array<std::uint8_t, 32>> key{};
  std::size_t maxUncompressedBytes{kSaveEnvelopeDefaultMaxPayloadBytes};
  std::size_t maxMetaBytes{kSaveEnvelopeDefaultMaxMetaBytes};
};

struct SaveEnvelopeResult {
  SaveEnvelopeHeader header{};
  std::string meta{};
  std::string payload{};
};

// Pure octarine_core binary save envelope (OCSV v1): 56B LE header, optional uncompressed metadata,
// optional zlib-compressed payload, and 16B keyed MAC128 trailer over file[0 .. end - 16].
class SaveEnvelope {
 public:
  [[nodiscard]] static SaveEnvelopeError Pack(std::string_view payload, std::string_view meta,
                                              const SaveEnvelopePackOptions& opts, std::string& outBytes,
                                              std::string* outError = nullptr);

  [[nodiscard]] static SaveEnvelopeError Unpack(std::string_view fileBytes, const SaveEnvelopeUnpackOptions& opts,
                                                SaveEnvelopeResult& outResult, std::string* outError = nullptr);

  [[nodiscard]] static SaveEnvelopeError ParseHeader(std::string_view headerBytes, SaveEnvelopeHeader& outHeader,
                                                     std::size_t maxMetaBytes = kSaveEnvelopeDefaultMaxMetaBytes,
                                                     std::string* outError = nullptr);

  [[nodiscard]] static SaveEnvelopeError PeekMeta(std::string_view prefixBytes, SaveEnvelopeHeader& outHeader,
                                                  std::string& outMetaBytes,
                                                  std::size_t maxMetaBytes = kSaveEnvelopeDefaultMaxMetaBytes,
                                                  std::string* outError = nullptr);
};

}  // namespace octarine
