#include <SDL3/SDL_iostream.h>
#include <benchmark/benchmark.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "AssetManager/AssetCatalog.h"
#include "AssetManager/AssetPak.h"
#include "BenchCommon.h"
#include "General/Utf8Path.h"

namespace {

constexpr int kTocSmallEntryCount = 60;
constexpr std::size_t kSmallPayloadBytes = 2048U;
constexpr std::size_t kMediumPayloadBytes = 4096U;
constexpr std::size_t kLargePayloadBytes = 65536U;
constexpr std::size_t kHugePayloadBytes = 262144U;

std::vector<std::uint8_t> MakePatternBytes(const std::size_t len, const std::uint8_t seed) {
  std::vector<std::uint8_t> out(len);
  for (std::size_t i = 0; i < len; ++i) {
    out[i] =
        static_cast<std::uint8_t>((i * 31U + static_cast<std::size_t>(seed) * std::size_t{17} + (i >> 6U)) & 0xFFU);
  }
  return out;
}

void WriteBytes(const std::filesystem::path& path, const std::vector<std::uint8_t>& data) {
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!data.empty()) {
    out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
  }
}

std::atomic<std::uint64_t>& TempDirCounter() noexcept {
  static std::atomic<std::uint64_t> counter{0};
  return counter;
}

class AssetPakBenchFixture : public benchmark::Fixture {
 public:
  void SetUp(benchmark::State& state) override {
    const auto nowTicks = static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    const std::uint64_t seq = TempDirCounter().fetch_add(1U, std::memory_order_relaxed);
    tmpDir_ = std::filesystem::temp_directory_path() /
              ("octarine_bench_pak_" + std::to_string(nowTicks) + "_" + std::to_string(seq));
    std::error_code ec;
    std::filesystem::remove_all(tmpDir_, ec);
    std::filesystem::create_directories(tmpDir_, ec);

    std::vector<std::string> extras;
    extras.reserve(static_cast<std::size_t>(kTocSmallEntryCount) + 4U);

    for (int i = 0; i < kTocSmallEntryCount; ++i) {
      const std::filesystem::path p = tmpDir_ / "scripts" / ("mod_" + std::to_string(i) + ".lua");
      WriteBytes(p,
                 MakePatternBytes(kSmallPayloadBytes, static_cast<std::uint8_t>(static_cast<unsigned int>(i) & 0xFFU)));
      extras.push_back(octarine::PathToUtf8(p));
    }

    const std::pair<const char*, std::size_t> blobs[] = {
        {"blobs/read_4k.bin", kMediumPayloadBytes},
        {"blobs/read_64k.bin", kLargePayloadBytes},
        {"blobs/read_256k.bin", kHugePayloadBytes},
    };
    for (std::size_t i = 0; i < std::size(blobs); ++i) {
      const std::filesystem::path p = tmpDir_ / blobs[i].first;
      WriteBytes(p, MakePatternBytes(blobs[i].second, static_cast<std::uint8_t>(100U + i)));
      extras.push_back(octarine::PathToUtf8(p));
    }

    AssetCatalog emptyCatalog;
    pakPath_ = octarine::PathToUtf8(tmpDir_ / "bench.pak");
    entryCount_ = extras.size();
    if (!AssetPak::Pack(emptyCatalog, pakPath_, octarine::PathToUtf8(tmpDir_), extras)) {
      state.SkipWithError("AssetPak::Pack failed during benchmark fixture setup");
    }
  }

  void TearDown(const benchmark::State& /*state*/) override {
    if (!tmpDir_.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(tmpDir_, ec);
      tmpDir_.clear();
    }
  }

 protected:
  std::filesystem::path tmpDir_{};
  std::string pakPath_{};
  std::size_t entryCount_ = 0U;
};

}  // namespace

BENCHMARK_DEFINE_F(AssetPakBenchFixture, OpenVerifyToc)(benchmark::State& state) {
  {
    AssetPak warmup;
    if (!warmup.Open(pakPath_)) {
      state.SkipWithError("AssetPak::Open failed during warmup");
      return;
    }
    warmup.Close();
  }

  bench::AllocScope allocScope;
  bench::HwCounterScope hwScope(static_cast<double>(entryCount_));

  for (auto _ : state) {
    AssetPak pak;
    bool ok = pak.Open(pakPath_);
    benchmark::DoNotOptimize(ok);
    benchmark::DoNotOptimize(pak.Size());
    pak.Close();
  }

  allocScope.Stop();
  hwScope.Stop();
  bench::ReportPerEntity(state, static_cast<double>(entryCount_));
  allocScope.Report(state);
  hwScope.Report(state);
}
BENCHMARK_REGISTER_F(AssetPakBenchFixture, OpenVerifyToc)->Name("Misc/AssetPak/OpenVerifyToc");

BENCHMARK_DEFINE_F(AssetPakBenchFixture, StreamReadChaCha20)(benchmark::State& state) {
  const auto targetBytes = static_cast<std::size_t>(state.range(0));
  const char* relPath = "blobs/read_4k.bin";
  if (targetBytes >= kHugePayloadBytes) {
    relPath = "blobs/read_256k.bin";
  } else if (targetBytes >= kLargePayloadBytes) {
    relPath = "blobs/read_64k.bin";
  }

  AssetPak pak;
  if (!pak.Open(pakPath_)) {
    state.SkipWithError("AssetPak::Open failed");
    return;
  }

  constexpr std::size_t kChunkBytes = 4096U;
  std::vector<std::uint8_t> chunkBuf(kChunkBytes);

  // Warm-up read verifies entry size and primes page cache.
  {
    SDL_IOStream* io = pak.OpenIO(relPath);
    if (io == nullptr) {
      state.SkipWithError("AssetPak::OpenIO returned nullptr");
      return;
    }
    std::size_t total = 0U;
    while (total < targetBytes) {
      const std::size_t toRead = std::min(kChunkBytes, targetBytes - total);
      const std::size_t got = SDL_ReadIO(io, chunkBuf.data(), toRead);
      if (got == 0U) break;
      total += got;
    }
    SDL_CloseIO(io);
    if (total != targetBytes) {
      state.SkipWithError("AssetPak stream read size mismatch");
      return;
    }
  }

  bench::AllocScope allocScope;
  bench::HwCounterScope hwScope(0.0);

  for (auto _ : state) {
    SDL_IOStream* io = pak.OpenIO(relPath);
    std::size_t total = 0U;
    std::uint8_t checksum = 0U;
    while (total < targetBytes) {
      const std::size_t toRead = std::min(kChunkBytes, targetBytes - total);
      const std::size_t got = SDL_ReadIO(io, chunkBuf.data(), toRead);
      if (got == 0U) break;
      checksum ^= chunkBuf[0];
      total += got;
    }
    SDL_CloseIO(io);
    benchmark::DoNotOptimize(checksum);
    benchmark::DoNotOptimize(total);
  }

  allocScope.Stop();
  hwScope.Stop();

  state.SetBytesProcessed(static_cast<std::int64_t>(state.iterations()) * static_cast<std::int64_t>(targetBytes));
  allocScope.Report(state);
  hwScope.Report(state);
}
BENCHMARK_REGISTER_F(AssetPakBenchFixture, StreamReadChaCha20)
    ->Name("Misc/AssetPak/StreamReadChaCha20")
    ->Arg(4096)
    ->Arg(65536)
    ->Arg(262144);
