#include "General/InstanceLock.h"

#include <filesystem>
#include <string>
#include <utility>

#include "General/Logger.h"
#include "General/Utf8Path.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#endif

namespace octarine {

namespace {

bool EnsureParentDirectory(const std::filesystem::path& dirPath) {
  std::error_code ec;
  std::filesystem::create_directories(dirPath, ec);
  if (ec) {
    Logger::Warn("InstanceLock: failed to create directory '" + PathToUtf8(dirPath) + "': " + ec.message());
    return false;
  }
  return true;
}

}  // namespace

InstanceLock::~InstanceLock() { Release(); }

InstanceLock::InstanceLock(InstanceLock&& other) noexcept
    :
#if defined(_WIN32)
      handle_(std::exchange(other.handle_, nullptr)),
#else
      fd_(std::exchange(other.fd_, -1)),
#endif
      last_result_(std::exchange(other.last_result_, AcquireResult::Error)),
      lock_path_(std::move(other.lock_path_)) {
  other.lock_path_.clear();
}

InstanceLock& InstanceLock::operator=(InstanceLock&& other) noexcept {
  if (this != &other) {
    Release();
#if defined(_WIN32)
    handle_ = std::exchange(other.handle_, nullptr);
#else
    fd_ = std::exchange(other.fd_, -1);
#endif
    last_result_ = std::exchange(other.last_result_, AcquireResult::Error);
    lock_path_ = std::move(other.lock_path_);
    other.lock_path_.clear();
  }
  return *this;
}

bool InstanceLock::IsAcquired() const noexcept {
#if defined(_WIN32)
  return handle_ != nullptr;
#else
  return fd_ >= 0;
#endif
}

bool InstanceLock::TryAcquire(const std::string& saveDataPath) {
  Release();
  last_result_ = AcquireResult::Error;
  if (saveDataPath.empty()) {
    return false;
  }

  const std::filesystem::path dirPath = Utf8Path(saveDataPath);
  if (!EnsureParentDirectory(dirPath)) {
    return false;
  }

  const std::filesystem::path lockFile = dirPath / ".instance.lock";
  const std::string lockFileUtf8 = PathToUtf8(lockFile);

#if defined(_WIN32)
  HANDLE h = CreateFileW(lockFile.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                         OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    Logger::Warn("InstanceLock: CreateFileW failed for '" + lockFileUtf8 + "' (error " +
                 std::to_string(GetLastError()) + ")");
    return false;
  }

  OVERLAPPED overlapped{};
  const BOOL locked = LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &overlapped);
  if (!locked) {
    const DWORD err = GetLastError();
    CloseHandle(h);
    if (err == ERROR_LOCK_VIOLATION) {
      last_result_ = AcquireResult::AlreadyRunning;
    } else {
      Logger::Warn("InstanceLock: LockFileEx failed for '" + lockFileUtf8 + "' (error " + std::to_string(err) + ")");
    }
    return false;
  }

  handle_ = h;
  last_result_ = AcquireResult::Acquired;
  lock_path_ = lockFileUtf8;
  return true;
#else
  unsigned int openFlags = static_cast<unsigned int>(O_CREAT) | static_cast<unsigned int>(O_RDWR);
#ifdef O_CLOEXEC
  openFlags |= static_cast<unsigned int>(O_CLOEXEC);
#endif
  const int fd = ::open(lockFile.c_str(), static_cast<int>(openFlags), 0600);
  if (fd < 0) {
    Logger::Warn("InstanceLock: open failed for '" + lockFileUtf8 + "': " + std::strerror(errno));
    return false;
  }

  int rc = ::flock(fd, LOCK_EX | LOCK_NB);
  while (rc < 0 && errno == EINTR) {
    rc = ::flock(fd, LOCK_EX | LOCK_NB);
  }

  if (rc < 0) {
    const int err = errno;
    ::close(fd);
    if (err == EWOULDBLOCK || err == EAGAIN) {
      last_result_ = AcquireResult::AlreadyRunning;
    } else {
      Logger::Warn("InstanceLock: flock failed for '" + lockFileUtf8 + "': " + std::strerror(err));
    }
    return false;
  }

  fd_ = fd;
  last_result_ = AcquireResult::Acquired;
  lock_path_ = lockFileUtf8;
  return true;
#endif
}

void InstanceLock::Release() {
#if defined(_WIN32)
  if (handle_ != nullptr) {
    OVERLAPPED overlapped{};
    UnlockFileEx(handle_, 0, 1, 0, &overlapped);
    CloseHandle(handle_);
    handle_ = nullptr;
  }
#else
  if (fd_ >= 0) {
    ::flock(fd_, LOCK_UN);
    ::close(fd_);
    fd_ = -1;
  }
#endif
  lock_path_.clear();
}

}  // namespace octarine
