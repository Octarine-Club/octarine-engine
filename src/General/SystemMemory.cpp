#include "General/SystemMemory.h"

#include <algorithm>
#include <charconv>
#include <limits>
#include <string_view>

#if defined(_WIN32)
// PSAPI_VERSION 2 routes GetProcessMemoryInfo to K32GetProcessMemoryInfo in kernel32, so no extra
// psapi.lib link is needed.
#define PSAPI_VERSION 2
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
// clang-format off
#include <windows.h>
#include <psapi.h>  // requires windows.h first
// clang-format on
#elif defined(__APPLE__)
#include <mach/mach.h>
#include <sys/resource.h>
#else  // Linux / Android
#include <sys/resource.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#endif

namespace {

constexpr std::uint64_t kBytesPerKiB = 1024ULL;

[[nodiscard]] bool ParseKiBField(const std::string_view line, const std::string_view prefix,
                                 std::uint64_t& outBytes) noexcept {
  if (line.size() < prefix.size() || !line.starts_with(prefix)) {
    return false;
  }
  const char* cur = line.data() + prefix.size();
  const char* const end = line.data() + line.size();
  while (cur < end && (*cur == ' ' || *cur == '\t')) {
    ++cur;
  }
  if (cur == end) {
    return false;
  }
  std::uint64_t kib = 0;
  const auto [ptr, ec] = std::from_chars(cur, end, kib);
  if (ec != std::errc{} || ptr == cur) {
    return false;
  }
  if (kib > (std::numeric_limits<std::uint64_t>::max() / kBytesPerKiB)) {
    outBytes = std::numeric_limits<std::uint64_t>::max();
  } else {
    outBytes = kib * kBytesPerKiB;
  }
  return true;
}

template <typename LineFn>
void ForEachLine(const std::string_view text, const LineFn& fn) noexcept {
  std::size_t pos = 0;
  while (pos < text.size()) {
    const std::size_t nl = text.find('\n', pos);
    const std::size_t end = (nl == std::string_view::npos) ? text.size() : nl;
    std::size_t len = end - pos;
    if (len > 0U && text[pos + len - 1U] == '\r') {
      --len;
    }
    fn(std::string_view(text.data() + pos, len));
    if (nl == std::string_view::npos) {
      break;
    }
    pos = nl + 1U;
  }
}

#if !defined(_WIN32) && !defined(__APPLE__)
constexpr int kStatmBufLen = 64;
constexpr int kDecimalBase = 10;

[[nodiscard]] std::string ReadProcTextFile(const char* path) {
  std::ifstream in(path);
  if (!in.is_open()) {
    return {};
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}
#endif

void ApplySmapsRollupLine(const std::string_view line, SystemMemory::ProcessMemorySnapshot& out) noexcept {
  std::uint64_t val = 0;
  if (ParseKiBField(line, "Rss:", val)) {
    out.residentBytes = val;
  } else if (ParseKiBField(line, "Pss:", val)) {
    out.pssBytes = val;
  } else if (ParseKiBField(line, "RssAnon:", val)) {
    out.rssAnonBytes = val;
  } else if (ParseKiBField(line, "RssFile:", val)) {
    out.rssFileBytes = val;
  } else if (ParseKiBField(line, "RssShmem:", val)) {
    out.rssShmemBytes = val;
  }
}

void ApplyProcStatusLine(const std::string_view line, SystemMemory::ProcessMemorySnapshot& out) noexcept {
  std::uint64_t val = 0;
  if (ParseKiBField(line, "VmHWM:", val)) {
    out.peakRssBytes = val;
  } else if (out.residentBytes == 0 && ParseKiBField(line, "VmRSS:", val)) {
    out.residentBytes = val;
  } else if (out.rssAnonBytes == 0 && ParseKiBField(line, "RssAnon:", val)) {
    out.rssAnonBytes = val;
  } else if (out.rssFileBytes == 0 && ParseKiBField(line, "RssFile:", val)) {
    out.rssFileBytes = val;
  } else if (out.rssShmemBytes == 0 && ParseKiBField(line, "RssShmem:", val)) {
    out.rssShmemBytes = val;
  }
}

}  // namespace

void SystemMemory::ParseLinuxProcMemoryText(const std::string_view smapsRollupText, const std::string_view statusText,
                                            ProcessMemorySnapshot& outSnapshot) noexcept {
  ForEachLine(smapsRollupText, [&](const std::string_view line) noexcept { ApplySmapsRollupLine(line, outSnapshot); });
  ForEachLine(statusText, [&](const std::string_view line) noexcept { ApplyProcStatusLine(line, outSnapshot); });
}

#if defined(_WIN32)

std::uint64_t SystemMemory::GetResidentBytes() {
  PROCESS_MEMORY_COUNTERS counters{};
  if (GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters)) == 0) {
    return 0;
  }
  return static_cast<std::uint64_t>(counters.WorkingSetSize);
}

SystemMemory::ProcessMemorySnapshot SystemMemory::GetProcessMemorySnapshot() {
  ProcessMemorySnapshot snap{};
  PROCESS_MEMORY_COUNTERS counters{};
  if (GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters)) != 0) {
    snap.residentBytes = static_cast<std::uint64_t>(counters.WorkingSetSize);
    snap.peakRssBytes = static_cast<std::uint64_t>(counters.PeakWorkingSetSize);
    snap.physFootprintBytes = static_cast<std::uint64_t>(counters.PagefileUsage);
  }
  return snap;
}

#elif defined(__APPLE__)

std::uint64_t SystemMemory::GetResidentBytes() {
  mach_task_basic_info info{};
  mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
  if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS) {
    return 0;
  }
  return static_cast<std::uint64_t>(info.resident_size);
}

SystemMemory::ProcessMemorySnapshot SystemMemory::GetProcessMemorySnapshot() {
  ProcessMemorySnapshot snap{};
  snap.residentBytes = GetResidentBytes();

  task_vm_info_data_t vmInfo{};
  mach_msg_type_number_t vmCount = TASK_VM_INFO_COUNT;
  if (task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&vmInfo), &vmCount) == KERN_SUCCESS) {
    snap.physFootprintBytes = static_cast<std::uint64_t>(vmInfo.phys_footprint);
    if (snap.residentBytes == 0) {
      snap.residentBytes = static_cast<std::uint64_t>(vmInfo.resident_size);
    }
  }

  rusage usage{};
  // On macOS/Darwin, rusage::ru_maxrss is reported directly in bytes (unlike Linux KiB).
  if (getrusage(RUSAGE_SELF, &usage) == 0 && usage.ru_maxrss > 0) {
    snap.peakRssBytes = static_cast<std::uint64_t>(usage.ru_maxrss);
  }
  return snap;
}

#else  // Linux / Android

std::uint64_t SystemMemory::GetResidentBytes() {
  std::FILE* file = std::fopen("/proc/self/statm", "r");
  if (file == nullptr) {
    return 0;
  }
  // statm fields are in pages: size resident shared ...
  char buf[kStatmBufLen] = {};
  const bool readOk = std::fgets(buf, sizeof(buf), file) != nullptr;
  std::fclose(file);
  if (!readOk) return 0;
  char* end1 = nullptr;
  char* end2 = nullptr;
  std::strtoull(buf, &end1, kDecimalBase);
  if (end1 == buf) return 0;
  const unsigned long long residentPages = std::strtoull(end1, &end2, kDecimalBase);
  if (end2 == end1) return 0;
  const long pageSize = sysconf(_SC_PAGESIZE);
  if (pageSize <= 0) {
    return 0;
  }
  return static_cast<std::uint64_t>(residentPages) * static_cast<std::uint64_t>(pageSize);
}

SystemMemory::ProcessMemorySnapshot SystemMemory::GetProcessMemorySnapshot() {
  ProcessMemorySnapshot snap{};
  const std::string smapsRollup = ReadProcTextFile("/proc/self/smaps_rollup");
  const std::string status = ReadProcTextFile("/proc/self/status");
  ParseLinuxProcMemoryText(smapsRollup, status, snap);

  if (snap.residentBytes == 0) {
    snap.residentBytes = GetResidentBytes();
  }

  rusage usage{};
  // On Linux, rusage::ru_maxrss is reported in KiB - normalize cleanly to bytes.
  if (getrusage(RUSAGE_SELF, &usage) == 0 && usage.ru_maxrss > 0) {
    const std::uint64_t rusageBytes = static_cast<std::uint64_t>(usage.ru_maxrss) * kBytesPerKiB;
    snap.peakRssBytes = std::max(snap.peakRssBytes, rusageBytes);
  }
  return snap;
}

#endif
