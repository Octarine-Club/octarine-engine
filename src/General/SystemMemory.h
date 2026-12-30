#pragma once

#include <cstdint>
#include <string_view>

namespace SystemMemory {

struct ProcessMemorySnapshot {
  std::uint64_t residentBytes = 0;       // Current RSS / Windows WorkingSetSize
  std::uint64_t physFootprintBytes = 0;  // macOS TASK_VM_INFO phys_footprint / Windows PagefileUsage
  std::uint64_t peakRssBytes = 0;        // Lifetime HWM in bytes (macOS ru_maxrss / Linux VmHWM / Win PeakWorkingSet)
  std::uint64_t pssBytes = 0;            // Linux /proc/self/smaps_rollup Pss (0 on non-Linux)
  std::uint64_t rssAnonBytes = 0;        // Linux RssAnon (0 on non-Linux)
  std::uint64_t rssFileBytes = 0;        // Linux RssFile (0 on non-Linux)
  std::uint64_t rssShmemBytes = 0;       // Linux RssShmem (0 on non-Linux)
};

// Resident memory of the current process in bytes (Windows working set, POSIX RSS), or 0 if the
// platform query fails. Cheap (single syscall / small proc read) but not free - callers that poll
// per frame should throttle.
[[nodiscard]] std::uint64_t GetResidentBytes();

// Pull-based extended OS process memory snapshot (resident bytes, macOS phys_footprint, lifetime
// peak RSS / HWM normalized to bytes, and Linux smaps_rollup / status breakdown).
[[nodiscard]] ProcessMemorySnapshot GetProcessMemorySnapshot();

// Parses Linux /proc/self/smaps_rollup and /proc/self/status contents into `outSnapshot`.
// Exposed for deterministic cross-platform unit tests on all hosts.
void ParseLinuxProcMemoryText(std::string_view smapsRollupText, std::string_view statusText,
                              ProcessMemorySnapshot& outSnapshot) noexcept;

}  // namespace SystemMemory
