#include "General/SaveStore.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <system_error>

#include "General/FileSandbox.h"
#include "General/Logger.h"
#include "General/Utf8Path.h"

namespace octarine {

namespace {

bool HasOcsvMagic(std::string_view bytes) noexcept {
  return bytes.size() >= kSaveEnvelopeMagic.size() &&
         std::memcmp(bytes.data(), kSaveEnvelopeMagic.data(), kSaveEnvelopeMagic.size()) == 0;
}

std::string MakeRelativeToRoot(const std::string& root, const std::string& fullPath) {
  const std::filesystem::path full = Utf8Path(fullPath);
  const auto rel = full.lexically_relative(Utf8Path(root).lexically_normal());
  if (!rel.empty() && *rel.begin() != "..") {
    return PathToGenericUtf8(rel);
  }
  return PathToUtf8(full.filename());
}

std::string TrimTrailingSeparators(std::string_view dir) {
  while (!dir.empty() && (dir.back() == '/' || dir.back() == '\\')) {
    dir.remove_suffix(1);
  }
  return std::string(dir);
}

std::string JoinRelPath(const std::string& cleanDir, const std::string& fname) {
  if (cleanDir.empty()) return fname;
  std::string joined = cleanDir;
  joined += '/';
  joined += fname;
  return joined;
}

std::uint64_t FileTimeToUnixSeconds(const std::filesystem::path& path) {
  std::error_code ec;
  const auto ftime = std::filesystem::last_write_time(path, ec);
  if (ec) return 0;
  const auto sysNow = std::chrono::system_clock::now();
  const auto fileNow = std::filesystem::file_time_type::clock::now();
  const auto sysTime = std::chrono::time_point_cast<std::chrono::system_clock::duration>(ftime - fileNow + sysNow);
  const auto secs = std::chrono::duration_cast<std::chrono::seconds>(sysTime.time_since_epoch()).count();
  return secs > 0 ? static_cast<std::uint64_t>(secs) : 0ULL;
}

bool AppendRemainingFileCapped(std::ifstream& file, std::size_t maxBytes, std::string& outBytes, SaveErrorCode& outCode,
                               std::string& outMsg) {
  std::array<char, 4096> chunk{};
  while (file.good()) {
    const std::size_t remaining = (maxBytes > outBytes.size()) ? (maxBytes - outBytes.size()) : 0;
    const std::size_t toRead = (remaining < chunk.size()) ? (remaining + 1) : chunk.size();
    file.read(chunk.data(), static_cast<std::streamsize>(toRead));
    const auto got = static_cast<std::size_t>(file.gcount());
    if (got == 0) break;
    if (got > remaining) {
      outBytes.clear();
      outCode = SaveErrorCode::TooLarge;
      outMsg = "save file exceeds maximum size limit";
      return false;
    }
    outBytes.append(chunk.data(), got);
  }
  if (file.bad()) {
    outBytes.clear();
    outCode = SaveErrorCode::IoError;
    outMsg = "failed reading file";
    return false;
  }
  return true;
}

bool ReadFileCapped(const std::filesystem::path& path, std::size_t maxBytes, std::string& outBytes,
                    SaveErrorCode& outCode, std::string& outMsg) {
  std::error_code ec;
  if (!std::filesystem::exists(path, ec)) {
    outCode = SaveErrorCode::NotFound;
    outMsg = "file does not exist";
    return false;
  }
  if (std::filesystem::is_directory(path, ec)) {
    outCode = SaveErrorCode::IoError;
    outMsg = "path is a directory";
    return false;
  }
  const auto sz = std::filesystem::file_size(path, ec);
  if (ec) {
    outCode = SaveErrorCode::IoError;
    outMsg = "cannot stat file: " + ec.message();
    return false;
  }
  if (sz > maxBytes) {
    outCode = SaveErrorCode::TooLarge;
    outMsg = "save file exceeds maximum size limit";
    return false;
  }
  std::ifstream file(path, std::ios::binary);
  if (!file.is_open()) {
    outCode = SaveErrorCode::IoError;
    outMsg = "failed to open file";
    return false;
  }
  const auto initialSize = static_cast<std::size_t>(sz);
  outBytes.resize(initialSize);
  if (initialSize > 0) {
    file.read(outBytes.data(), static_cast<std::streamsize>(initialSize));
    if (file.bad()) {
      outBytes.clear();
      outCode = SaveErrorCode::IoError;
      outMsg = "failed reading file";
      return false;
    }
    outBytes.resize(static_cast<std::size_t>(file.gcount()));
  }
  return AppendRemainingFileCapped(file, maxBytes, outBytes, outCode, outMsg);
}

std::vector<std::string> CollectSaveCandidates(const std::string& fullPath, bool useBackup) {
  std::vector<std::string> candidates = {fullPath};
  if (useBackup) {
    for (auto& bak : file_sandbox::GetBackupPaths(fullPath)) {
      candidates.push_back(std::move(bak));
    }
  }
  return candidates;
}

SaveErrorCode ReadPrefixAndPeekMeta(const std::filesystem::path& path, std::size_t maxMetaBytes,
                                    SaveEnvelopeHeader& outHdr, std::string& outMetaBytes, std::string& outErrMsg) {
  std::error_code ec;
  if (!std::filesystem::exists(path, ec)) {
    outErrMsg = "save file not found";
    return SaveErrorCode::NotFound;
  }
  if (std::filesystem::is_directory(path, ec)) {
    outErrMsg = "path is a directory";
    return SaveErrorCode::IoError;
  }
  const auto fileSize = std::filesystem::file_size(path, ec);
  if (ec) {
    outErrMsg = "cannot stat save file: " + ec.message();
    return SaveErrorCode::IoError;
  }
  std::ifstream file(path, std::ios::binary);
  if (!file.is_open()) {
    outErrMsg = "failed to open save file";
    return SaveErrorCode::IoError;
  }
  std::string prefix(kSaveEnvelopeHeaderSize, '\0');
  file.read(prefix.data(), static_cast<std::streamsize>(prefix.size()));
  if (file.gcount() != static_cast<std::streamsize>(kSaveEnvelopeHeaderSize)) {
    outErrMsg = "save file shorter than OCSV header";
    return SaveErrorCode::InvalidFormat;
  }
  const SaveEnvelopeError hdrErr = SaveEnvelope::ParseHeader(prefix, outHdr, maxMetaBytes, &outErrMsg);
  if (hdrErr != SaveEnvelopeError::Ok) {
    return SaveErrorCodeFromEnvelope(hdrErr);
  }
  if (outHdr.metaSize > 0) {
    prefix.resize(kSaveEnvelopeHeaderSize + outHdr.metaSize);
    file.read(prefix.data() + kSaveEnvelopeHeaderSize, static_cast<std::streamsize>(outHdr.metaSize));
    if (file.gcount() != static_cast<std::streamsize>(outHdr.metaSize)) {
      outErrMsg = "truncated metadata block";
      return SaveErrorCode::Corrupt;
    }
  }
  const SaveEnvelopeError envErr = SaveEnvelope::PeekMeta(prefix, outHdr, outMetaBytes, maxMetaBytes, &outErrMsg);
  if (envErr != SaveEnvelopeError::Ok) {
    return SaveErrorCodeFromEnvelope(envErr);
  }
  const std::uint64_t expectedTotal =
      static_cast<std::uint64_t>(kSaveEnvelopeMinSize) + outHdr.metaSize + outHdr.compressedSize;
  if (static_cast<std::uint64_t>(fileSize) != expectedTotal) {
    outErrMsg = "OCSV file size mismatch";
    return SaveErrorCode::Corrupt;
  }
  return SaveErrorCode::Ok;
}

bool ShouldIncludeSaveEntry(const std::string& filename, const std::vector<std::string>& extensions) {
  if (filename.find(".corrupt.") != std::string::npos) return false;
  if (extensions.empty()) {
    if (filename.size() >= 4 && filename.compare(filename.size() - 4, 4, ".tmp") == 0) return false;
    return filename.find(".bak") == std::string::npos;
  }
  return std::ranges::any_of(extensions, [&](const std::string& ext) {
    return !ext.empty() && filename.size() >= ext.size() &&
           filename.compare(filename.size() - ext.size(), ext.size(), ext) == 0;
  });
}

std::size_t ClampMaxUncompressed(std::size_t requested) noexcept {
  return std::clamp<std::size_t>(requested, 1, kMaxConfigurableSaveBytes);
}

std::size_t ClampMaxMeta(std::size_t requested) noexcept {
  return std::clamp<std::size_t>(requested, 64, 16ULL * 1024ULL * 1024ULL);
}

struct ResolvedReadConfig {
  SaveEnvelopeUnpackOptions unpack{};
  bool useBackup{true};
  std::optional<std::uint32_t> minSchemaVersion{};
  std::optional<std::uint32_t> maxSchemaVersion{};
  bool allowBackupOnUnsupportedVersion{false};
  bool allowRawFallback{false};
  bool quarantineOnCorrupt{false};
  bool quiet{false};
  bool hasExplicitKeyOverride{false};
};

ResolvedReadConfig BuildResolvedReadConfig(const SaveStoreDefaults& defaults, const SaveReadOptions& opts) {
  ResolvedReadConfig cfg;
  cfg.unpack.requireSignature = opts.requireSignature.value_or(defaults.requireSignature);
  cfg.hasExplicitKeyOverride = opts.key.has_value();
  cfg.unpack.key = opts.key.has_value() ? opts.key : defaults.key;
  cfg.unpack.maxUncompressedBytes =
      ClampMaxUncompressed(opts.maxUncompressedBytes.value_or(defaults.maxUncompressedBytes));
  cfg.unpack.maxMetaBytes = ClampMaxMeta(opts.maxMetaBytes.value_or(defaults.maxMetaBytes));
  cfg.useBackup = opts.useBackup;
  cfg.minSchemaVersion = opts.minSchemaVersion.has_value() ? opts.minSchemaVersion : defaults.minSchemaVersion;
  cfg.maxSchemaVersion = opts.maxSchemaVersion.has_value() ? opts.maxSchemaVersion : defaults.maxSchemaVersion;
  cfg.allowBackupOnUnsupportedVersion = opts.allowBackupOnUnsupportedVersion;
  cfg.allowRawFallback = opts.allowRawFallback;
  cfg.quarantineOnCorrupt = opts.quarantineOnCorrupt;
  cfg.quiet = opts.quiet;
  return cfg;
}

bool ValidateSchemaVersionBounds(std::uint32_t schemaVersion, const ResolvedReadConfig& cfg, SaveErrorCode& outCode,
                                 std::string& outMsg) {
  if (cfg.maxSchemaVersion.has_value() && schemaVersion > *cfg.maxSchemaVersion) {
    outCode = SaveErrorCode::UnsupportedVersion;
    outMsg = "save schema version " + std::to_string(schemaVersion) + " exceeds max supported version " +
             std::to_string(*cfg.maxSchemaVersion);
    return false;
  }
  if (cfg.minSchemaVersion.has_value() && schemaVersion < *cfg.minSchemaVersion) {
    outCode = SaveErrorCode::UnsupportedVersion;
    outMsg = "save schema version " + std::to_string(schemaVersion) + " is below min supported version " +
             std::to_string(*cfg.minSchemaVersion);
    return false;
  }
  return true;
}

bool TryDecodeCandidateBytes(const std::filesystem::path& fullPath, const ResolvedReadConfig& cfg,
                             const SaveStore::DecodeCallback& decodeFn, SaveEnvelopeResult& outEnv,
                             bool& outIsRawFallback, SaveErrorCode& outCode, std::string& outMsg, bool& outExisted) {
  std::string fileBytes;
  const std::size_t maxFileRead = cfg.unpack.maxUncompressedBytes + cfg.unpack.maxMetaBytes + 1024ULL * 1024ULL;
  if (!ReadFileCapped(fullPath, maxFileRead, fileBytes, outCode, outMsg)) {
    outExisted = (outCode != SaveErrorCode::NotFound);
    return false;
  }
  outExisted = true;

  if (HasOcsvMagic(fileBytes) || !cfg.allowRawFallback || cfg.unpack.requireSignature) {
    outIsRawFallback = false;
    const SaveEnvelopeError envErr = SaveEnvelope::Unpack(fileBytes, cfg.unpack, outEnv, &outMsg);
    if (envErr != SaveEnvelopeError::Ok) {
      outCode = SaveErrorCodeFromEnvelope(envErr);
      return false;
    }
    if (!ValidateSchemaVersionBounds(outEnv.header.schemaVersion, cfg, outCode, outMsg)) {
      return false;
    }
  } else {
    outIsRawFallback = true;
    outEnv = SaveEnvelopeResult{};
    if (fileBytes.size() > cfg.unpack.maxUncompressedBytes) {
      outCode = SaveErrorCode::TooLarge;
      outMsg = "raw save payload exceeds maximum byte limit";
      return false;
    }
    outEnv.payload = std::move(fileBytes);
  }

  if (decodeFn && !decodeFn(outEnv.payload, outEnv.meta, outEnv.header, outIsRawFallback, outCode, outMsg)) {
    if (outCode == SaveErrorCode::Ok) {
      outCode = SaveErrorCode::Corrupt;
    }
    return false;
  }
  return true;
}

struct CandidateAccumulator {
  SaveReadResult result{};
  bool anyExisted{false};
  std::optional<SaveErrorCode> firstExistedCode{};
  std::string firstExistedMsg{};
  std::vector<std::string> corruptCandidatePaths{};
};

void RecordFailedCandidate(CandidateAccumulator& acc, std::size_t idx, const std::string& candFull,
                           const std::string& candRel, SaveErrorCode errCode, const std::string& errMsg, bool existed,
                           bool hasExplicitKeyOverride) {
  if (idx == 0) {
    acc.result.primaryError = errCode;
    acc.result.primaryErrorMessage = errMsg;
  }
  if (!existed) return;
  acc.anyExisted = true;
  if (!acc.firstExistedCode.has_value()) {
    acc.firstExistedCode = errCode;
    acc.firstExistedMsg = errMsg;
  }
  if (IsQuarantinableSaveError(errCode, hasExplicitKeyOverride)) {
    acc.corruptCandidatePaths.push_back(candFull);
  }
  acc.result.attempted.push_back(SaveAttemptRecord{candRel, errCode, errMsg});
}

void FinalizeReadFailure(const std::string& root, const std::string& relativePath, const ResolvedReadConfig& cfg,
                         CandidateAccumulator& acc) {
  acc.result.ok = false;
  acc.result.path = relativePath;
  if (!acc.anyExisted) {
    acc.result.error = SaveErrorCode::NotFound;
    acc.result.errorMessage = "save file not found";
    return;
  }

  const bool missingPrimary =
      (!acc.result.primaryError.has_value() || *acc.result.primaryError == SaveErrorCode::NotFound);
  const SaveErrorCode chosenCode =
      missingPrimary ? acc.firstExistedCode.value_or(SaveErrorCode::Corrupt) : *acc.result.primaryError;
  const std::string& chosenMsg = missingPrimary ? acc.firstExistedMsg : acc.result.primaryErrorMessage;

  acc.result.error = (chosenCode == SaveErrorCode::Ok) ? SaveErrorCode::Corrupt : chosenCode;
  acc.result.errorMessage = chosenMsg.empty() ? std::string("save files unreadable") : chosenMsg;

  if (cfg.quarantineOnCorrupt && !acc.corruptCandidatePaths.empty()) {
    for (const auto& candFull : acc.corruptCandidatePaths) {
      const std::string qPath = file_sandbox::QuarantineCorruptFile(candFull);
      if (!qPath.empty()) {
        acc.result.quarantined.push_back(MakeRelativeToRoot(root, qPath));
      }
    }
  }

  const std::string logLine = "SaveStore::ReadSave(" + relativePath + ") failed (" +
                              SaveErrorCodeToString(acc.result.error) + "): " + acc.result.errorMessage;
  if (cfg.quiet) {
    Logger::Warn(logLine);
  } else {
    Logger::Error(logLine);
  }
}

SaveListEntry BuildListEntry(const std::filesystem::directory_entry& entry, const std::string& cleanDir,
                             const std::string& fname, std::size_t maxMeta, const SaveListOptions& opts) {
  std::error_code ec;
  SaveListEntry item;
  item.name = fname;
  item.path = JoinRelPath(cleanDir, fname);
  item.sizeBytes = static_cast<std::uint64_t>(entry.file_size(ec));
  item.timestampUtc = FileTimeToUnixSeconds(entry.path());

  if (!opts.inspectEnvelope) {
    item.valid = true;
    return item;
  }

  SaveEnvelopeHeader hdr{};
  std::string metaBytes;
  std::string errMsg;
  const SaveErrorCode err = ReadPrefixAndPeekMeta(entry.path(), maxMeta, hdr, metaBytes, errMsg);
  if (err != SaveErrorCode::Ok) {
    item.valid = false;
    item.error = err;
    item.errorMessage = std::move(errMsg);
    return item;
  }

  item.valid = true;
  item.timestampUtc = hdr.timestampUtc;
  item.schemaVersion = hdr.schemaVersion;
  item.hasMeta = !metaBytes.empty();
  if (opts.peekMeta) {
    item.metaBytes = std::move(metaBytes);
  }
  return item;
}

}  // namespace

const char* SaveErrorCodeToString(SaveErrorCode code) noexcept {
  switch (code) {
    case SaveErrorCode::Ok:
      return "ok";
    case SaveErrorCode::NotFound:
      return "not_found";
    case SaveErrorCode::InvalidPath:
      return "invalid_path";
    case SaveErrorCode::InvalidFormat:
      return "invalid_format";
    case SaveErrorCode::UnsupportedVersion:
      return "unsupported_version";
    case SaveErrorCode::Tampered:
      return "tampered";
    case SaveErrorCode::Corrupt:
      return "corrupt";
    case SaveErrorCode::DecompressionFailed:
      return "decompression_failed";
    case SaveErrorCode::CompressionFailed:
      return "compression_failed";
    case SaveErrorCode::TooLarge:
      return "too_large";
    case SaveErrorCode::Timeout:
      return "timeout";
    case SaveErrorCode::IoError:
      return "io_error";
  }
  return "io_error";
}

SaveErrorCode SaveErrorCodeFromEnvelope(SaveEnvelopeError err) noexcept {
  switch (err) {
    case SaveEnvelopeError::Ok:
      return SaveErrorCode::Ok;
    case SaveEnvelopeError::InvalidFormat:
      return SaveErrorCode::InvalidFormat;
    case SaveEnvelopeError::UnsupportedVersion:
      return SaveErrorCode::UnsupportedVersion;
    case SaveEnvelopeError::Corrupt:
      return SaveErrorCode::Corrupt;
    case SaveEnvelopeError::Tampered:
      return SaveErrorCode::Tampered;
    case SaveEnvelopeError::TooLarge:
      return SaveErrorCode::TooLarge;
    case SaveEnvelopeError::DecompressionFailed:
      return SaveErrorCode::DecompressionFailed;
    case SaveEnvelopeError::CompressionFailed:
      return SaveErrorCode::CompressionFailed;
  }
  return SaveErrorCode::Corrupt;
}

bool IsQuarantinableSaveError(SaveErrorCode code, bool hasExplicitKeyOverride) noexcept {
  if (code == SaveErrorCode::Corrupt || code == SaveErrorCode::InvalidFormat ||
      code == SaveErrorCode::DecompressionFailed) {
    return true;
  }
  return !hasExplicitKeyOverride && code == SaveErrorCode::Tampered;
}

SaveWriteResult SaveStore::MakeEncodeFailure(const std::string& relativePath, const char* part,
                                             const std::string& err) {
  const std::string msg = err.empty() ? (std::string("failed to serialize ") + part) : err;
  Logger::Error("SaveStore::WriteSave(" + relativePath + ") " + part + " encode error: " + msg);
  return SaveWriteResult{false, SaveErrorCode::InvalidFormat, msg};
}

std::string SaveStore::ResolvePath(const std::string& relativePath, const char* opLabel, bool quiet) const {
  auto logFail = [quiet](const std::string& msg) {
    if (quiet) {
      Logger::Warn(msg);
    } else {
      Logger::Error(msg);
    }
  };
  if (rootPath_.empty()) {
    logFail(std::string("SaveStore::") + opLabel + ": no save-data root available");
    return {};
  }
  std::string fullPath = file_sandbox::Resolve(rootPath_, relativePath);
  if (fullPath.empty()) {
    logFail(std::string("SaveStore::") + opLabel + ": path rejected: " + relativePath);
  }
  return fullPath;
}

bool SaveStore::WriteRaw(const std::string& relativePath, std::string_view contents) const {
  const std::string fullPath = ResolvePath(relativePath, "WriteRaw");
  if (fullPath.empty()) return false;
  return file_sandbox::WriteFileAtomic(fullPath, std::string(contents));
}

bool SaveStore::ReadRaw(const std::string& relativePath, std::string& outBytes, std::size_t maxBytes,
                        SaveErrorCode* outError, std::string* outErrorMessage) const {
  const std::string fullPath = ResolvePath(relativePath, "ReadRaw");
  if (fullPath.empty()) {
    if (outError != nullptr) *outError = SaveErrorCode::InvalidPath;
    if (outErrorMessage != nullptr) *outErrorMessage = "invalid or unsafe save path";
    return false;
  }
  SaveErrorCode code = SaveErrorCode::Ok;
  std::string msg;
  const bool ok = ReadFileCapped(Utf8Path(fullPath), maxBytes, outBytes, code, msg);
  if (outError != nullptr) *outError = ok ? SaveErrorCode::Ok : code;
  if (outErrorMessage != nullptr) *outErrorMessage = ok ? std::string{} : std::move(msg);
  return ok;
}

bool SaveStore::Exists(const std::string& relativePath) const {
  const std::string fullPath = ResolvePath(relativePath, "Exists");
  if (fullPath.empty()) return false;
  std::error_code ec;
  return std::filesystem::exists(Utf8Path(fullPath), ec);
}

bool SaveStore::RemoveRaw(const std::string& relativePath) const {
  const std::string fullPath = ResolvePath(relativePath, "RemoveRaw");
  if (fullPath.empty()) return false;
  std::error_code ec;
  return std::filesystem::remove(Utf8Path(fullPath), ec);
}

std::vector<std::string> SaveStore::ListEntries(const std::string& relativeDir) const {
  std::vector<std::string> entries;
  const std::string fullPath = ResolvePath(relativeDir, "ListEntries");
  if (fullPath.empty()) return entries;
  std::error_code ec;
  for (const auto& entry : std::filesystem::directory_iterator(Utf8Path(fullPath), ec)) {
    entries.push_back(PathToUtf8(entry.path().filename()));
  }
  std::sort(entries.begin(), entries.end());
  return entries;
}

SaveWriteResult SaveStore::WriteSave(const std::string& relativePath, std::string_view payloadBytes,
                                     std::string_view metaBytes, const SaveWriteOptions& opts) const {
  const std::string fullPath = ResolvePath(relativePath, "WriteSave");
  if (fullPath.empty()) {
    return SaveWriteResult{false, SaveErrorCode::InvalidPath, "invalid or unsafe save path"};
  }

  SaveEnvelopePackOptions packOpts;
  packOpts.compress = opts.compress.value_or(defaults_.compress);
  packOpts.sign = opts.sign.value_or(defaults_.sign);
  packOpts.schemaVersion = opts.schemaVersion.value_or(0);
  packOpts.timestampUtc = opts.timestampUtc;
  packOpts.key = opts.key.has_value() ? opts.key : defaults_.key;
  packOpts.maxUncompressedBytes = ClampMaxUncompressed(defaults_.maxUncompressedBytes);
  packOpts.maxMetaBytes = ClampMaxMeta(defaults_.maxMetaBytes);
  packOpts.compressionLevel = opts.compressionLevel.value_or(defaults_.compressionLevel);

  const bool allowBackup = opts.backup.value_or(defaults_.backup);
  const int maxBackups = allowBackup ? std::clamp(opts.maxBackups.value_or(defaults_.maxBackups), 0, 64) : 0;

  std::string packed;
  std::string packErr;
  const SaveEnvelopeError envErr = SaveEnvelope::Pack(payloadBytes, metaBytes, packOpts, packed, &packErr);
  if (envErr != SaveEnvelopeError::Ok) {
    Logger::Error("SaveStore::WriteSave(" + relativePath + "): " + packErr);
    return SaveWriteResult{false, SaveErrorCodeFromEnvelope(envErr), packErr};
  }

  if (!file_sandbox::WriteFileAtomicWithBackup(fullPath, packed, maxBackups)) {
    return SaveWriteResult{false, SaveErrorCode::IoError, "failed to write save file atomically"};
  }
  return SaveWriteResult{true, SaveErrorCode::Ok, {}};
}

SaveReadResult SaveStore::ReadSave(const std::string& relativePath, const SaveReadOptions& opts) const {
  return ReadSaveWithDecoder(relativePath, opts, DecodeCallback{});
}

SaveReadResult SaveStore::ReadSaveWithDecoder(const std::string& relativePath, const SaveReadOptions& opts,
                                              const DecodeCallback& decodeFn) const {
  const std::string fullPath = ResolvePath(relativePath, "ReadSave", opts.quiet);
  if (fullPath.empty()) {
    SaveReadResult res;
    res.ok = false;
    res.error = SaveErrorCode::InvalidPath;
    res.errorMessage = "invalid or unsafe save path";
    res.path = relativePath;
    return res;
  }

  const ResolvedReadConfig cfg = BuildResolvedReadConfig(defaults_, opts);
  const auto candidateFullPaths = CollectSaveCandidates(fullPath, cfg.useBackup);
  CandidateAccumulator acc;

  for (std::size_t i = 0; i < candidateFullPaths.size(); ++i) {
    const std::string candRel = MakeRelativeToRoot(rootPath_, candidateFullPaths[i]);
    SaveEnvelopeResult envRes;
    bool isRawFallback = false;
    SaveErrorCode errCode = SaveErrorCode::Ok;
    std::string errMsg;
    bool existed = false;

    if (TryDecodeCandidateBytes(Utf8Path(candidateFullPaths[i]), cfg, decodeFn, envRes, isRawFallback, errCode, errMsg,
                                existed)) {
      acc.result.ok = true;
      acc.result.error = SaveErrorCode::Ok;
      acc.result.path = relativePath;
      acc.result.loadedPath = candRel;
      acc.result.header = envRes.header;
      acc.result.metaBytes = std::move(envRes.meta);
      acc.result.payloadBytes = std::move(envRes.payload);
      acc.result.rawFallback = isRawFallback;
      acc.result.recoveredFromBackup = (i > 0);
      return acc.result;
    }

    RecordFailedCandidate(acc, i, candidateFullPaths[i], candRel, errCode, errMsg, existed, cfg.hasExplicitKeyOverride);
    if (i == 0 && errCode == SaveErrorCode::UnsupportedVersion && !cfg.allowBackupOnUnsupportedVersion) {
      break;
    }
  }

  FinalizeReadFailure(rootPath_, relativePath, cfg, acc);
  return acc.result;
}

SavePeekResult SaveStore::PeekSaveMeta(const std::string& relativePath, const SavePeekOptions& opts) const {
  SavePeekResult res;
  res.path = relativePath;
  const std::string fullPath = ResolvePath(relativePath, "PeekSaveMeta");
  if (fullPath.empty()) {
    res.error = SaveErrorCode::InvalidPath;
    res.errorMessage = "invalid or unsafe save path";
    return res;
  }

  const std::size_t maxMeta = ClampMaxMeta(opts.maxMetaBytes.value_or(defaults_.maxMetaBytes));
  std::string errMsg;
  const SaveErrorCode err = ReadPrefixAndPeekMeta(Utf8Path(fullPath), maxMeta, res.header, res.metaBytes, errMsg);
  if (err != SaveErrorCode::Ok) {
    res.error = err;
    res.errorMessage = std::move(errMsg);
    return res;
  }
  res.ok = true;
  res.hasMeta = !res.metaBytes.empty();
  return res;
}

std::vector<SaveListEntry> SaveStore::ListSaves(const std::string& dirRel, const SaveListOptions& opts) const {
  std::vector<SaveListEntry> items;
  const std::string fullDir = ResolvePath(dirRel, "ListSaves");
  if (fullDir.empty()) return items;

  std::error_code ec;
  const std::filesystem::path dirPath = Utf8Path(fullDir);
  if (!std::filesystem::exists(dirPath, ec) || !std::filesystem::is_directory(dirPath, ec)) {
    return items;
  }

  std::string cleanDir = TrimTrailingSeparators(dirRel);
  if (cleanDir == ".") {
    cleanDir.clear();
  }
  const std::size_t maxMeta = ClampMaxMeta(opts.maxMetaBytes.value_or(defaults_.maxMetaBytes));

  for (const auto& entry : std::filesystem::directory_iterator(dirPath, ec)) {
    if (!entry.is_regular_file(ec)) continue;
    const std::string fname = PathToUtf8(entry.path().filename());
    if (!ShouldIncludeSaveEntry(fname, opts.extensions)) continue;
    items.push_back(BuildListEntry(entry, cleanDir, fname, maxMeta, opts));
  }

  if (opts.sortOrder == SaveSortOrder::TimestampDesc) {
    std::sort(items.begin(), items.end(), [](const SaveListEntry& a, const SaveListEntry& b) {
      if (a.timestampUtc != b.timestampUtc) return a.timestampUtc > b.timestampUtc;
      return a.name < b.name;
    });
  } else {
    std::sort(items.begin(), items.end(),
              [](const SaveListEntry& a, const SaveListEntry& b) { return a.name < b.name; });
  }
  return items;
}

SaveWriteResult SaveStore::CopySave(const std::string& srcRelativePath, const std::string& dstRelativePath,
                                    std::optional<int> maxBackups) const {
  const std::string srcFull = ResolvePath(srcRelativePath, "CopySave");
  const std::string dstFull = ResolvePath(dstRelativePath, "CopySave");
  if (srcFull.empty() || dstFull.empty()) {
    return SaveWriteResult{false, SaveErrorCode::InvalidPath, "invalid or unsafe save path"};
  }

  std::error_code ec;
  const std::filesystem::path srcPath = Utf8Path(srcFull);
  if (!std::filesystem::exists(srcPath, ec)) {
    return SaveWriteResult{false, SaveErrorCode::NotFound, "file does not exist"};
  }
  if (std::filesystem::is_directory(srcPath, ec)) {
    return SaveWriteResult{false, SaveErrorCode::IoError, "path is a directory"};
  }
  const auto srcSize = std::filesystem::file_size(srcPath, ec);
  if (ec) {
    return SaveWriteResult{false, SaveErrorCode::IoError, "cannot stat file: " + ec.message()};
  }
  const std::size_t copyCap =
      std::max<std::size_t>(kDefaultCopySaveCapBytes, ClampMaxUncompressed(defaults_.maxUncompressedBytes) +
                                                          ClampMaxMeta(defaults_.maxMetaBytes) + 1024ULL * 1024ULL);
  if (srcSize > copyCap) {
    return SaveWriteResult{false, SaveErrorCode::TooLarge, "save file exceeds maximum size limit"};
  }
  if (srcFull == dstFull) {
    return SaveWriteResult{true, SaveErrorCode::Ok, {}};
  }
  const int backups = std::clamp(maxBackups.value_or(defaults_.maxBackups), 0, 64);
  if (!file_sandbox::CopyFileAtomicWithBackup(srcFull, dstFull, backups, copyCap)) {
    return SaveWriteResult{false, SaveErrorCode::IoError, "failed to copy save file atomically"};
  }
  return SaveWriteResult{true, SaveErrorCode::Ok, {}};
}

bool SaveStore::RemoveSave(const std::string& relativePath) const {
  const std::string fullPath = ResolvePath(relativePath, "RemoveSave");
  if (fullPath.empty()) return false;
  return file_sandbox::RemoveWithSidecars(fullPath);
}

}  // namespace octarine
