#pragma once

#include <cstdint>
#include <string>

namespace octarine {

// RAII single-instance lock backed by an OS-reclaimed exclusive file lock on
// <saveDataPath>/.instance.lock. Automatically released on destruction or process exit.
class InstanceLock {
 public:
  enum class AcquireResult : std::uint8_t {
    Acquired,
    AlreadyRunning,
    Error,
  };

  InstanceLock() = default;
  ~InstanceLock();

  InstanceLock(const InstanceLock&) = delete;
  InstanceLock& operator=(const InstanceLock&) = delete;

  InstanceLock(InstanceLock&& other) noexcept;
  InstanceLock& operator=(InstanceLock&& other) noexcept;

  // Attempts a non-blocking exclusive lock on <saveDataPath>/.instance.lock, creating
  // <saveDataPath> if needed. Returns false if another instance holds the lock or on error.
  [[nodiscard]] bool TryAcquire(const std::string& saveDataPath);

  // Releases the held lock (safe no-op if not acquired).
  void Release();

  [[nodiscard]] bool IsAcquired() const noexcept;
  [[nodiscard]] AcquireResult LastAcquireResult() const noexcept { return last_result_; }
  [[nodiscard]] const std::string& LockPath() const noexcept { return lock_path_; }

 private:
#if defined(_WIN32)
  void* handle_ = nullptr;
#else
  int fd_ = -1;
#endif
  AcquireResult last_result_ = AcquireResult::Error;
  std::string lock_path_{};
};

}  // namespace octarine
