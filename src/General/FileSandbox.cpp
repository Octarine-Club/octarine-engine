#include "General/FileSandbox.h"

#include <fcntl.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <io.h>
#include <share.h>
#include <sys/stat.h>
#else
#include <unistd.h>
#endif

#include "General/Logger.h"
#include "General/Utf8Path.h"

namespace file_sandbox {

namespace {

bool WriteBufferToFd(int fd, const char* data, std::size_t size, const std::filesystem::path& tempPath,
                     const char* opLabel) {
#ifdef _WIN32
  std::size_t written = 0;
  while (written < size) {
    const unsigned chunk = static_cast<unsigned>(
        std::min<std::size_t>(size - written, static_cast<std::size_t>(std::numeric_limits<int>::max())));
    const int n = ::_write(fd, data + written, chunk);
    if (n <= 0) {
      Logger::Error(std::string(opLabel) + ": write failed for " + octarine::PathToUtf8(tempPath));
      return false;
    }
    written += static_cast<std::size_t>(n);
  }
  return true;
#else
  std::size_t written = 0;
  while (written < size) {
    const ssize_t n = ::write(fd, data + written, size - written);
    if (n <= 0) {
      if (n < 0 && errno == EINTR) continue;
      const char* reason = (n == 0) ? "zero-byte write" : std::strerror(errno);
      Logger::Error(std::string(opLabel) + ": write failed for " + octarine::PathToUtf8(tempPath) + ": " + reason);
      return false;
    }
    written += static_cast<std::size_t>(n);
  }
  return true;
#endif
}

#ifndef _WIN32
bool FsyncPosixFd(int fd, const std::filesystem::path& tempPath, const char* opLabel) {
  while (::fsync(fd) != 0) {
    if (errno == EINTR) continue;
    if (errno == EINVAL || errno == ENOTSUP) return true;
    Logger::Error(std::string(opLabel) + ": fsync failed for " + octarine::PathToUtf8(tempPath) + ": " +
                  std::strerror(errno));
    return false;
  }
  return true;
}
#endif

int OpenTempFd(const std::filesystem::path& tempPath, const char* opLabel) {
#ifdef _WIN32
  int fd = -1;
  if (::_wsopen_s(&fd, tempPath.wstring().c_str(), _O_WRONLY | _O_CREAT | _O_TRUNC | _O_BINARY, _SH_DENYNO,
                  _S_IREAD | _S_IWRITE) != 0) {
    fd = -1;
  }
#else
  const int fd = ::open(tempPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
#endif
  if (fd < 0) {
    Logger::Error(std::string(opLabel) + ": failed to open " + octarine::PathToUtf8(tempPath) + " for writing");
  }
  return fd;
}

bool SyncAndCloseTempFd(int fd, bool writeOk, const std::filesystem::path& tempPath, const char* opLabel) {
#ifdef _WIN32
  const bool synced = writeOk && (::_commit(fd) == 0);
  if (writeOk && !synced) {
    Logger::Error(std::string(opLabel) + ": _commit failed for " + octarine::PathToUtf8(tempPath));
  }
  ::_close(fd);
  if (!synced) {
    std::error_code ec;
    std::filesystem::remove(tempPath, ec);
    return false;
  }
  return true;
#else
  const bool synced = writeOk && FsyncPosixFd(fd, tempPath, opLabel);
  if (::close(fd) != 0 || !synced) {
    if (synced) {
      Logger::Error(std::string(opLabel) + ": close failed for " + octarine::PathToUtf8(tempPath));
    }
    std::error_code ec;
    std::filesystem::remove(tempPath, ec);
    return false;
  }
  return true;
#endif
}

void FsyncParentDirectoryBestEffort(const std::filesystem::path& target, const char* opLabel) {
#ifdef _WIN32
  (void)target;
  (void)opLabel;
#else
  const std::filesystem::path parent = target.has_parent_path() ? target.parent_path() : std::filesystem::path(".");
  auto flags = static_cast<unsigned int>(O_RDONLY);
#ifdef O_DIRECTORY
  flags |= static_cast<unsigned int>(O_DIRECTORY);
#endif
  const int dirFd = ::open(parent.c_str(), static_cast<int>(flags));
  if (dirFd < 0) {
    if (errno != EACCES && errno != EINVAL && errno != ENOTSUP && errno != EPERM) {
      Logger::Warn(std::string(opLabel) + ": failed to open parent dir for fsync (" + octarine::PathToUtf8(parent) +
                   "): " + std::strerror(errno));
    }
    return;
  }
  while (::fsync(dirFd) != 0) {
    if (errno == EINTR) continue;
    if (errno != EINVAL && errno != ENOTSUP && errno != EACCES && errno != EPERM) {
      Logger::Warn(std::string(opLabel) + ": parent dir fsync failed (" + octarine::PathToUtf8(parent) +
                   "): " + std::strerror(errno));
    }
    break;
  }
  ::close(dirFd);
#endif
}

bool WriteAllBytesDurable(const std::filesystem::path& tempPath, const std::string& contents, const char* opLabel) {
  const int fd = OpenTempFd(tempPath, opLabel);
  if (fd < 0) {
    return false;
  }
  const bool ok = WriteBufferToFd(fd, contents.data(), contents.size(), tempPath, opLabel);
  return SyncAndCloseTempFd(fd, ok, tempPath, opLabel);
}

bool ValidateRegularSourceFile(const std::filesystem::path& src, std::size_t maxBytes) {
  std::error_code ec;
  if (!std::filesystem::exists(src, ec) || std::filesystem::is_directory(src, ec)) {
    return false;
  }
  const auto fileSize = std::filesystem::file_size(src, ec);
  return !ec && fileSize <= maxBytes;
}

bool StreamCopyToTempDurable(const std::filesystem::path& src, const std::filesystem::path& tempDst,
                             std::size_t maxBytes, const char* opLabel) {
  if (!ValidateRegularSourceFile(src, maxBytes)) {
    return false;
  }
  std::ifstream in(src, std::ios::binary);
  if (!in.is_open()) {
    return false;
  }
  const int fd = OpenTempFd(tempDst, opLabel);
  if (fd < 0) {
    return false;
  }

  constexpr std::size_t kChunkBytes = 64ULL * 1024ULL;
  std::array<char, kChunkBytes> buf{};
  std::size_t totalWritten = 0;
  bool ok = true;
  while (in) {
    in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
    const auto count = static_cast<std::size_t>(in.gcount());
    if (count > 0 && (count > maxBytes - totalWritten || !WriteBufferToFd(fd, buf.data(), count, tempDst, opLabel))) {
      ok = false;
      break;
    }
    totalWritten += count;
    if (in.bad()) {
      ok = false;
      break;
    }
  }
  return SyncAndCloseTempFd(fd, ok, tempDst, opLabel);
}

bool CopyExistingFileDurable(const std::filesystem::path& src, const std::filesystem::path& dst, const char* opLabel) {
  std::filesystem::path tempDst = dst;
  tempDst += ".tmp";
  if (!StreamCopyToTempDurable(src, tempDst, std::numeric_limits<std::size_t>::max(), opLabel)) {
    return false;
  }
  std::error_code ec;
  std::filesystem::rename(tempDst, dst, ec);
  if (ec) {
    std::filesystem::remove(tempDst, ec);
    return false;
  }
  FsyncParentDirectoryBestEffort(dst, opLabel);
  return true;
}

bool ParseBackupSuffixNumber(const std::string& suffix, int& outNumber) {
  if (suffix.empty()) return false;
  int value = 0;
  for (const char ch : suffix) {
    if (std::isdigit(static_cast<unsigned char>(ch)) == 0) {
      return false;
    }
    const int digit = ch - '0';
    if (value > (std::numeric_limits<int>::max() - digit) / 10) {
      return false;
    }
    value = value * 10 + digit;
  }
  outNumber = value;
  return value > 0;
}

void PruneNumberedBackupsAbove(const std::filesystem::path& target, int keepCount) {
  std::error_code ec;
  const std::filesystem::path parent = target.has_parent_path() ? target.parent_path() : std::filesystem::path(".");
  const std::string prefix = octarine::PathToUtf8(target.filename()) + ".bak";
  for (const auto& entry : std::filesystem::directory_iterator(parent, ec)) {
    if (entry.is_directory(ec)) continue;
    const std::string fname = octarine::PathToUtf8(entry.path().filename());
    if (fname.size() <= prefix.size() || fname.compare(0, prefix.size(), prefix) != 0) {
      continue;
    }
    int idx = 0;
    if (ParseBackupSuffixNumber(fname.substr(prefix.size()), idx) && idx > keepCount) {
      std::filesystem::remove(entry.path(), ec);
    }
  }
}

bool RotateSingleBackup(const std::filesystem::path& target, const char* opLabel) {
  std::filesystem::path bakPath = target;
  bakPath += ".bak";
  if (!CopyExistingFileDurable(target, bakPath, opLabel)) {
    return false;
  }
  PruneNumberedBackupsAbove(target, 0);
  return true;
}

bool MigrateLegacySingleBackup(const std::filesystem::path& target, const char* opLabel) {
  std::error_code ec;
  std::filesystem::path singleBak = target;
  singleBak += ".bak";
  if (!std::filesystem::exists(singleBak, ec)) {
    return true;
  }
  std::filesystem::path firstMultiBak = target;
  firstMultiBak += ".bak1";
  if (!std::filesystem::exists(firstMultiBak, ec)) {
    std::filesystem::rename(singleBak, firstMultiBak, ec);
    if (ec) {
      Logger::Error(std::string(opLabel) + ": failed to migrate .bak to .bak1: " + ec.message());
      return false;
    }
    return true;
  }
  std::filesystem::remove(singleBak, ec);
  if (ec) {
    Logger::Error(std::string(opLabel) + ": failed to remove stale .bak: " + ec.message());
    return false;
  }
  return true;
}

bool ShiftMultiBackupsUp(const std::filesystem::path& target, int maxBackups, const char* opLabel) {
  if (!MigrateLegacySingleBackup(target, opLabel)) {
    return false;
  }

  std::error_code ec;
  std::filesystem::path oldest = target;
  oldest += ".bak" + std::to_string(maxBackups);
  if (std::filesystem::exists(oldest, ec)) {
    std::filesystem::remove(oldest, ec);
  }
  for (int i = maxBackups - 1; i >= 1; --i) {
    std::filesystem::path src = target;
    src += ".bak" + std::to_string(i);
    if (std::filesystem::exists(src, ec)) {
      std::filesystem::path dst = target;
      dst += ".bak" + std::to_string(i + 1);
      std::filesystem::rename(src, dst, ec);
      if (ec) {
        Logger::Error(std::string(opLabel) + ": backup rotation rename failed: " + ec.message());
        return false;
      }
    }
  }
  return true;
}

bool RotateMultiBackups(const std::filesystem::path& target, int maxBackups, const char* opLabel) {
  // Stage and fsync the new .bak1 copy BEFORE evicting or shifting older backups so a disk-full
  // or read failure leaves existing generations completely intact.
  std::filesystem::path firstMultiBak = target;
  firstMultiBak += ".bak1";
  std::filesystem::path stagedBak = firstMultiBak;
  stagedBak += ".tmp";
  if (!StreamCopyToTempDurable(target, stagedBak, std::numeric_limits<std::size_t>::max(), opLabel)) {
    return false;
  }

  std::error_code ec;
  if (!ShiftMultiBackupsUp(target, maxBackups, opLabel)) {
    std::filesystem::remove(stagedBak, ec);
    return false;
  }
  std::filesystem::rename(stagedBak, firstMultiBak, ec);
  if (ec) {
    Logger::Error(std::string(opLabel) + ": failed to promote staged backup: " + ec.message());
    std::filesystem::remove(stagedBak, ec);
    return false;
  }
  PruneNumberedBackupsAbove(target, maxBackups);
  FsyncParentDirectoryBestEffort(firstMultiBak, opLabel);
  return true;
}

bool PrepareTargetParentDir(const std::filesystem::path& target, const char* opLabel) {
  if (!target.has_parent_path()) return true;
  std::error_code ec;
  std::filesystem::create_directories(target.parent_path(), ec);
  if (ec) {
    Logger::Error(std::string(opLabel) + ": failed to create directories for " + octarine::PathToUtf8(target) + ": " +
                  ec.message());
    return false;
  }
  return true;
}

bool PromoteTempFileWithBackup(const std::filesystem::path& tempPath, const std::filesystem::path& target,
                               int maxBackups, const char* opLabel) {
  const int clampedBackups = std::clamp(maxBackups, 0, 64);
  std::error_code ec;
  if (clampedBackups > 0 && std::filesystem::exists(target, ec) && !std::filesystem::is_directory(target, ec)) {
    const bool backupOk = (clampedBackups == 1) ? RotateSingleBackup(target, opLabel)
                                                : RotateMultiBackups(target, clampedBackups, opLabel);
    if (!backupOk) {
      Logger::Error(std::string(opLabel) + ": failed to rotate backup for " + octarine::PathToUtf8(target));
      std::filesystem::remove(tempPath, ec);
      return false;
    }
  }

  std::filesystem::rename(tempPath, target, ec);
  if (ec) {
    Logger::Error(std::string(opLabel) + ": rename to " + octarine::PathToUtf8(target) + " failed: " + ec.message());
    std::filesystem::remove(tempPath, ec);
    return false;
  }
  FsyncParentDirectoryBestEffort(target, opLabel);
  return true;
}

}  // namespace

std::string Resolve(const std::string& root, const std::string& relative) {
  if (root.empty() || relative.find('\0') != std::string::npos) {
    return {};
  }
  const std::filesystem::path inputPath = octarine::Utf8Path(relative);
  if (inputPath.is_absolute() || inputPath.has_root_path() || inputPath.has_root_name()) {
    return {};
  }
  const std::filesystem::path basePath = octarine::Utf8Path(root).lexically_normal();
  const std::filesystem::path fullPath = (basePath / inputPath).lexically_normal();
  const auto rel = fullPath.lexically_relative(basePath);
  if (rel.empty() || *rel.begin() == "..") {
    return {};
  }
  return octarine::PathToUtf8(fullPath);
}

bool WriteFileAtomic(const std::string& fullPath, const std::string& contents) {
  return WriteFileAtomicWithBackup(fullPath, contents, 0);
}

bool WriteFileAtomicWithBackup(const std::string& fullPath, const std::string& contents, int maxBackups) {
  if (fullPath.empty()) {
    return false;
  }
  const std::filesystem::path target = octarine::Utf8Path(fullPath);
  if (!PrepareTargetParentDir(target, "WriteFileAtomicWithBackup")) {
    return false;
  }
  std::filesystem::path tempPath = target;
  tempPath += ".tmp";
  if (!WriteAllBytesDurable(tempPath, contents, "WriteFileAtomicWithBackup")) {
    return false;
  }
  return PromoteTempFileWithBackup(tempPath, target, maxBackups, "WriteFileAtomicWithBackup");
}

bool CopyFileAtomicWithBackup(const std::string& srcFullPath, const std::string& dstFullPath, int maxBackups,
                              std::size_t maxBytes) {
  if (srcFullPath.empty() || dstFullPath.empty()) {
    return false;
  }
  const std::filesystem::path src = octarine::Utf8Path(srcFullPath);
  const std::filesystem::path dst = octarine::Utf8Path(dstFullPath);
  if (!ValidateRegularSourceFile(src, maxBytes)) {
    return false;
  }
  if (src.lexically_normal() == dst.lexically_normal()) {
    return true;
  }
  if (!PrepareTargetParentDir(dst, "CopyFileAtomicWithBackup")) {
    return false;
  }
  std::filesystem::path tempPath = dst;
  tempPath += ".tmp";
  if (!StreamCopyToTempDurable(src, tempPath, maxBytes, "CopyFileAtomicWithBackup")) {
    return false;
  }
  return PromoteTempFileWithBackup(tempPath, dst, maxBackups, "CopyFileAtomicWithBackup");
}

std::vector<std::string> GetBackupPaths(const std::string& fullPath) {
  std::vector<std::string> result;
  if (fullPath.empty()) return result;

  std::error_code ec;
  const std::filesystem::path target = octarine::Utf8Path(fullPath);
  std::filesystem::path singleBak = target;
  singleBak += ".bak";
  if (std::filesystem::exists(singleBak, ec) && !std::filesystem::is_directory(singleBak, ec)) {
    result.push_back(octarine::PathToUtf8(singleBak));
  }

  const std::filesystem::path parent = target.has_parent_path() ? target.parent_path() : std::filesystem::path(".");
  const std::string prefix = octarine::PathToUtf8(target.filename()) + ".bak";
  std::vector<std::pair<int, std::string>> numbered;
  for (const auto& entry : std::filesystem::directory_iterator(parent, ec)) {
    if (entry.is_directory(ec)) continue;
    const std::string fname = octarine::PathToUtf8(entry.path().filename());
    if (fname.size() <= prefix.size() || fname.compare(0, prefix.size(), prefix) != 0) {
      continue;
    }
    int idx = 0;
    if (ParseBackupSuffixNumber(fname.substr(prefix.size()), idx)) {
      numbered.emplace_back(idx, octarine::PathToUtf8(entry.path()));
    }
  }
  std::sort(numbered.begin(), numbered.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  for (auto& item : numbered) {
    result.push_back(std::move(item.second));
  }
  return result;
}

std::string QuarantineCorruptFile(const std::string& fullPath) {
  std::error_code ec;
  const std::filesystem::path src = octarine::Utf8Path(fullPath);
  if (!std::filesystem::exists(src, ec) || std::filesystem::is_directory(src, ec)) {
    return {};
  }

  const auto secs =
      std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  const std::string base = fullPath + ".corrupt." + std::to_string(secs > 0 ? secs : 0);
  std::filesystem::path dst = octarine::Utf8Path(base);
  for (int suffix = 1; std::filesystem::exists(dst, ec) && suffix < 1000; ++suffix) {
    dst = octarine::Utf8Path(base + "." + std::to_string(suffix));
  }
  if (std::filesystem::exists(dst, ec)) {
    return {};
  }
  std::filesystem::rename(src, dst, ec);
  if (ec) {
    Logger::Error("QuarantineCorruptFile: failed to rename " + fullPath + " -> " + octarine::PathToUtf8(dst) + ": " +
                  ec.message());
    return {};
  }
  FsyncParentDirectoryBestEffort(dst, "QuarantineCorruptFile");
  return octarine::PathToUtf8(dst);
}

bool RemoveWithSidecars(const std::string& fullPath) {
  if (fullPath.empty()) return false;
  std::vector<std::string> candidates = {
      fullPath,
      fullPath + ".tmp",
      fullPath + ".bak.tmp",
      fullPath + ".bak1.tmp",
  };
  for (auto& bak : GetBackupPaths(fullPath)) {
    candidates.push_back(std::move(bak));
  }

  bool removedAny = false;
  bool allOk = true;
  for (const auto& pathStr : candidates) {
    std::error_code ec;
    const std::filesystem::path p = octarine::Utf8Path(pathStr);
    if (!std::filesystem::exists(p, ec) || std::filesystem::is_directory(p, ec)) continue;
    ec.clear();
    if (std::filesystem::remove(p, ec)) {
      removedAny = true;
    } else if (ec) {
      Logger::Error("RemoveWithSidecars: failed to remove " + pathStr + ": " + ec.message());
      allOk = false;
    }
  }
  return removedAny && allOk;
}

}  // namespace file_sandbox
