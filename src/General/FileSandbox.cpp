#include "General/FileSandbox.h"

#include <fcntl.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <io.h>
#include <sys/stat.h>
#else
#include <unistd.h>
#endif

#include "General/Logger.h"

namespace file_sandbox {

namespace {

bool WritePosixLoop(int fd, const std::string& contents, const std::filesystem::path& tempPath, const char* opLabel) {
  std::size_t written = 0;
  while (written < contents.size()) {
    const ssize_t n = ::write(fd, contents.data() + written, contents.size() - written);
    if (n <= 0) {
      if (n < 0 && errno == EINTR) continue;
      const char* reason = (n == 0) ? "zero-byte write" : std::strerror(errno);
      Logger::Error(std::string(opLabel) + ": write failed for " + tempPath.string() + ": " + reason);
      return false;
    }
    written += static_cast<std::size_t>(n);
  }
  return true;
}

bool FsyncPosixFd(int fd, const std::filesystem::path& tempPath, const char* opLabel) {
  while (::fsync(fd) != 0) {
    if (errno == EINTR) continue;
    if (errno == EINVAL || errno == ENOTSUP) return true;
    Logger::Error(std::string(opLabel) + ": fsync failed for " + tempPath.string() + ": " + std::strerror(errno));
    return false;
  }
  return true;
}

bool WriteAllBytesDurable(const std::filesystem::path& tempPath, const std::string& contents, const char* opLabel) {
#ifdef _WIN32
  const int fd =
      ::_wopen(tempPath.wstring().c_str(), _O_WRONLY | _O_CREAT | _O_TRUNC | _O_BINARY, _S_IREAD | _S_IWRITE);
  if (fd < 0) {
    Logger::Error(std::string(opLabel) + ": failed to open " + tempPath.string() + " for writing");
    return false;
  }
  std::size_t written = 0;
  while (written < contents.size()) {
    const unsigned chunk = static_cast<unsigned>(
        std::min<std::size_t>(contents.size() - written, static_cast<std::size_t>(std::numeric_limits<int>::max())));
    const int n = ::_write(fd, contents.data() + written, chunk);
    if (n <= 0) {
      Logger::Error(std::string(opLabel) + ": write failed for " + tempPath.string());
      ::_close(fd);
      std::error_code ec;
      std::filesystem::remove(tempPath, ec);
      return false;
    }
    written += static_cast<std::size_t>(n);
  }
  if (::_commit(fd) != 0) {
    Logger::Error(std::string(opLabel) + ": _commit failed for " + tempPath.string());
    ::_close(fd);
    std::error_code ec;
    std::filesystem::remove(tempPath, ec);
    return false;
  }
  ::_close(fd);
  return true;
#else
  const int fd = ::open(tempPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) {
    Logger::Error(std::string(opLabel) + ": failed to open " + tempPath.string() + " for writing");
    return false;
  }
  const bool ok = WritePosixLoop(fd, contents, tempPath, opLabel) && FsyncPosixFd(fd, tempPath, opLabel);
  if (::close(fd) != 0 || !ok) {
    if (ok) {
      Logger::Error(std::string(opLabel) + ": close failed for " + tempPath.string());
    }
    std::error_code ec;
    std::filesystem::remove(tempPath, ec);
    return false;
  }
  return true;
#endif
}

bool ReadFileToString(const std::filesystem::path& path, std::string& out) {
  std::ifstream in(path, std::ios::binary);
  if (!in.is_open()) {
    return false;
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  if (in.bad()) {
    return false;
  }
  out = ss.str();
  return true;
}

bool CopyExistingFileDurable(const std::filesystem::path& src, const std::filesystem::path& dst) {
  std::string data;
  if (!ReadFileToString(src, data)) {
    return false;
  }
  const std::filesystem::path tempDst = dst.string() + ".tmp";
  if (!WriteAllBytesDurable(tempDst, data, "WriteFileAtomicWithBackup")) {
    return false;
  }
  std::error_code ec;
  std::filesystem::rename(tempDst, dst, ec);
  if (ec) {
    std::filesystem::remove(tempDst, ec);
    return false;
  }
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
  const std::string prefix = target.filename().string() + ".bak";
  for (const auto& entry : std::filesystem::directory_iterator(parent, ec)) {
    if (entry.is_directory(ec)) continue;
    const std::string fname = entry.path().filename().string();
    if (fname.size() <= prefix.size() || fname.compare(0, prefix.size(), prefix) != 0) {
      continue;
    }
    int idx = 0;
    if (ParseBackupSuffixNumber(fname.substr(prefix.size()), idx) && idx > keepCount) {
      std::filesystem::remove(entry.path(), ec);
    }
  }
}

bool RotateSingleBackup(const std::filesystem::path& target) {
  const std::filesystem::path bakPath(target.string() + ".bak");
  if (!CopyExistingFileDurable(target, bakPath)) {
    return false;
  }
  PruneNumberedBackupsAbove(target, 0);
  return true;
}

bool ShiftMultiBackupsUp(const std::filesystem::path& target, int maxBackups) {
  std::error_code ec;
  const std::filesystem::path singleBak(target.string() + ".bak");
  const std::filesystem::path firstMultiBak(target.string() + ".bak1");
  if (std::filesystem::exists(singleBak, ec)) {
    if (!std::filesystem::exists(firstMultiBak, ec)) {
      std::filesystem::rename(singleBak, firstMultiBak, ec);
    } else {
      std::filesystem::remove(singleBak, ec);
    }
  }

  const std::filesystem::path oldest(target.string() + ".bak" + std::to_string(maxBackups));
  if (std::filesystem::exists(oldest, ec)) {
    std::filesystem::remove(oldest, ec);
  }
  for (int i = maxBackups - 1; i >= 1; --i) {
    const std::filesystem::path src(target.string() + ".bak" + std::to_string(i));
    if (std::filesystem::exists(src, ec)) {
      const std::filesystem::path dst(target.string() + ".bak" + std::to_string(i + 1));
      std::filesystem::rename(src, dst, ec);
      if (ec) {
        Logger::Error("WriteFileAtomicWithBackup: backup rotation rename failed: " + ec.message());
        return false;
      }
    }
  }
  return true;
}

bool RotateMultiBackups(const std::filesystem::path& target, int maxBackups) {
  // Stage and fsync the new .bak1 copy BEFORE evicting or shifting older backups so a disk-full
  // or read failure leaves existing generations completely intact.
  std::string data;
  if (!ReadFileToString(target, data)) {
    return false;
  }
  const std::filesystem::path firstMultiBak(target.string() + ".bak1");
  const std::filesystem::path stagedBak(firstMultiBak.string() + ".tmp");
  if (!WriteAllBytesDurable(stagedBak, data, "WriteFileAtomicWithBackup")) {
    return false;
  }

  std::error_code ec;
  if (!ShiftMultiBackupsUp(target, maxBackups)) {
    std::filesystem::remove(stagedBak, ec);
    return false;
  }
  std::filesystem::rename(stagedBak, firstMultiBak, ec);
  if (ec) {
    Logger::Error("WriteFileAtomicWithBackup: failed to promote staged backup: " + ec.message());
    std::filesystem::remove(stagedBak, ec);
    return false;
  }
  PruneNumberedBackupsAbove(target, maxBackups);
  return true;
}

}  // namespace

std::string Resolve(const std::string& root, const std::string& relative) {
  if (root.empty() || relative.find('\0') != std::string::npos) {
    return {};
  }
  const std::filesystem::path inputPath(relative);
  if (inputPath.is_absolute() || inputPath.has_root_path() || inputPath.has_root_name()) {
    return {};
  }
  const std::filesystem::path basePath = std::filesystem::path(root).lexically_normal();
  const std::filesystem::path fullPath = (basePath / inputPath).lexically_normal();
  const auto rel = fullPath.lexically_relative(basePath);
  if (rel.empty() || *rel.begin() == "..") {
    return {};
  }
  return fullPath.string();
}

bool WriteFileAtomic(const std::string& fullPath, const std::string& contents) {
  return WriteFileAtomicWithBackup(fullPath, contents, 0);
}

bool WriteFileAtomicWithBackup(const std::string& fullPath, const std::string& contents, int maxBackups) {
  if (fullPath.empty()) {
    return false;
  }
  const int clampedBackups = std::clamp(maxBackups, 0, 64);
  const std::filesystem::path target(fullPath);
  std::error_code ec;
  if (target.has_parent_path()) {
    std::filesystem::create_directories(target.parent_path(), ec);
    if (ec) {
      Logger::Error("WriteFileAtomicWithBackup: failed to create directories for " + fullPath + ": " + ec.message());
      return false;
    }
  }

  const std::filesystem::path tempPath = target.string() + ".tmp";
  if (!WriteAllBytesDurable(tempPath, contents, "WriteFileAtomicWithBackup")) {
    return false;
  }

  if (clampedBackups > 0 && std::filesystem::exists(target, ec) && !std::filesystem::is_directory(target, ec)) {
    const bool backupOk =
        (clampedBackups == 1) ? RotateSingleBackup(target) : RotateMultiBackups(target, clampedBackups);
    if (!backupOk) {
      Logger::Error("WriteFileAtomicWithBackup: failed to rotate backup for " + fullPath);
      std::filesystem::remove(tempPath, ec);
      return false;
    }
  }

  std::filesystem::rename(tempPath, target, ec);
  if (ec) {
    Logger::Error("WriteFileAtomicWithBackup: rename to " + fullPath + " failed: " + ec.message());
    std::filesystem::remove(tempPath, ec);
    return false;
  }
  return true;
}

std::vector<std::string> GetBackupPaths(const std::string& fullPath) {
  std::vector<std::string> result;
  if (fullPath.empty()) return result;

  std::error_code ec;
  const std::filesystem::path target(fullPath);
  const std::filesystem::path singleBak(fullPath + ".bak");
  if (std::filesystem::exists(singleBak, ec) && !std::filesystem::is_directory(singleBak, ec)) {
    result.push_back(singleBak.string());
  }

  const std::filesystem::path parent = target.has_parent_path() ? target.parent_path() : std::filesystem::path(".");
  const std::string prefix = target.filename().string() + ".bak";
  std::vector<std::pair<int, std::string>> numbered;
  for (const auto& entry : std::filesystem::directory_iterator(parent, ec)) {
    if (entry.is_directory(ec)) continue;
    const std::string fname = entry.path().filename().string();
    if (fname.size() <= prefix.size() || fname.compare(0, prefix.size(), prefix) != 0) {
      continue;
    }
    int idx = 0;
    if (ParseBackupSuffixNumber(fname.substr(prefix.size()), idx)) {
      numbered.emplace_back(idx, entry.path().string());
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
  const std::filesystem::path src(fullPath);
  if (!std::filesystem::exists(src, ec) || std::filesystem::is_directory(src, ec)) {
    return {};
  }

  const auto secs =
      std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  const std::string base = fullPath + ".corrupt." + std::to_string(secs > 0 ? secs : 0);
  std::filesystem::path dst(base);
  for (int suffix = 1; std::filesystem::exists(dst, ec) && suffix < 1000; ++suffix) {
    dst = std::filesystem::path(base + "." + std::to_string(suffix));
  }
  if (std::filesystem::exists(dst, ec)) {
    return {};
  }
  std::filesystem::rename(src, dst, ec);
  if (ec) {
    Logger::Error("QuarantineCorruptFile: failed to rename " + fullPath + " -> " + dst.string() + ": " + ec.message());
    return {};
  }
  return dst.string();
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
    const std::filesystem::path p(pathStr);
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
