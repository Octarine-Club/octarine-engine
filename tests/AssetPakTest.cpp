// Comprehensive unit tests for zero-copy mmap/CreateFileMappingW AssetPak:
//   1. Random-access seek/read across multiple encrypted entries (64B ChaCha20 block boundaries).
//   2. Concurrent multi-thread SDL_IOStream reads over shared mapped archive.
//   3. Corrupt TOC MAC, truncated, 0-byte, and directory rejection + move/double-close safety.
//   4. Streaming MIX_Audio (predecode=false) + TTF_Font open & teardown safety (zero UAF).
//   5. Non-ASCII UTF-8 path round-trip ("Tëst_Пользователь_テスト").

#include <SDL3/SDL.h>
#include <SDL3_mixer/SDL_mixer.h>
#include <SDL3_ttf/SDL_ttf.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <numbers>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "AssetManager/AssetCatalog.h"
#include "AssetManager/AssetPak.h"
#include "General/Utf8Path.h"
#include "TestHarness.h"

using octarine::test::Check;
using octarine::test::CheckEq;

namespace {

constexpr unsigned char kMinimalTestTtf[] = {
    0x00, 0x01, 0x00, 0x00, 0x00, 0x0A, 0x00, 0x80, 0x00, 0x03, 0x00, 0x20, 0x4F, 0x53, 0x2F, 0x32, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0xAC, 0x00, 0x00, 0x00, 0x56, 0x63, 0x6D, 0x61, 0x70, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x01, 0x04, 0x00, 0x00, 0x00, 0x2C, 0x67, 0x6C, 0x79, 0x66, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x30, 0x00,
    0x00, 0x00, 0x22, 0x68, 0x65, 0x61, 0x64, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x54, 0x00, 0x00, 0x00, 0x36,
    0x68, 0x68, 0x65, 0x61, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x8C, 0x00, 0x00, 0x00, 0x24, 0x68, 0x6D, 0x74,
    0x78, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0xB0, 0x00, 0x00, 0x00, 0x06, 0x6C, 0x6F, 0x63, 0x61, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x01, 0xB8, 0x00, 0x00, 0x00, 0x06, 0x6D, 0x61, 0x78, 0x70, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x01, 0xC0, 0x00, 0x00, 0x00, 0x20, 0x6E, 0x61, 0x6D, 0x65, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0xE0,
    0x00, 0x00, 0x00, 0x06, 0x70, 0x6F, 0x73, 0x74, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0xE8, 0x00, 0x00, 0x00,
    0x20, 0x00, 0x01, 0x02, 0x58, 0x01, 0x90, 0x00, 0x05, 0x00, 0x00, 0x01, 0xF4, 0x01, 0xF4, 0x00, 0x00, 0x00, 0x64,
    0x01, 0xF4, 0x01, 0xF4, 0x00, 0x00, 0x01, 0x2C, 0x00, 0x32, 0x00, 0xFA, 0x00, 0x64, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x54, 0x45, 0x53, 0x54, 0x00, 0x40, 0x00, 0x20, 0x00, 0x7E, 0x03, 0x20, 0xFF, 0x38, 0x00, 0x00, 0x03,
    0x20, 0x00, 0xC8, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x03,
    0x00, 0x01, 0x00, 0x00, 0x00, 0x0C, 0x00, 0x04, 0x00, 0x20, 0x00, 0x00, 0x00, 0x04, 0x00, 0x04, 0x00, 0x01, 0x00,
    0x00, 0x00, 0x7E, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x20, 0xFF, 0xFF, 0xFF, 0xE1, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x01, 0x00, 0x32, 0x00, 0x00, 0x02, 0x26, 0x02, 0xBC, 0x00, 0x03, 0x00, 0x00, 0x01, 0x01, 0x01, 0x01, 0x00,
    0x32, 0x01, 0xF4, 0x00, 0x00, 0xFE, 0x0C, 0x00, 0x00, 0x00, 0x00, 0x02, 0xBC, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
    0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x5F, 0x0F, 0x3C, 0xF5, 0x00, 0x0B, 0x03, 0xE8, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x32, 0x00, 0x00,
    0x02, 0x26, 0x02, 0xBC, 0x00, 0x00, 0x00, 0x08, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00,
    0x00, 0x03, 0x20, 0xFF, 0x38, 0x00, 0x00, 0x02, 0x58, 0x00, 0x32, 0x00, 0x00, 0x02, 0x26, 0x00, 0x01, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02, 0x58, 0x00, 0x32, 0x00,
    0x32, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x11, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x02, 0x00, 0x04,
    0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x06, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0xFF, 0xCE, 0x00, 0x32, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};

void WriteBytes(const std::filesystem::path& path, const std::vector<std::uint8_t>& data) {
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!data.empty()) {
    out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
  }
}

std::vector<std::uint8_t> MakePatternBytes(const std::size_t len, const std::uint8_t seed) {
  std::vector<std::uint8_t> out(len);
  for (std::size_t i = 0; i < len; ++i) {
    out[i] =
        static_cast<std::uint8_t>((i * 31U + static_cast<std::size_t>(seed) * std::size_t{17} + (i >> 6U)) & 0xFFU);
  }
  return out;
}

void WriteSyntheticWav(const std::filesystem::path& path, const std::uint32_t sampleRate, const std::uint32_t frames) {
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  std::vector<std::int16_t> samples(frames);
  for (std::uint32_t i = 0; i < frames; ++i) {
    const double t = static_cast<double>(i) / static_cast<double>(sampleRate);
    const double v = 0.25 * std::sin(2.0 * std::numbers::pi * 440.0 * t);
    samples[i] = static_cast<std::int16_t>(std::lrint(v * 32767.0));
  }
  const auto dataBytes = static_cast<std::uint32_t>(samples.size() * sizeof(std::int16_t));
  const std::uint32_t fileSize = 36U + dataBytes;
  const std::uint16_t numChannels = 1;
  const std::uint16_t bitsPerSample = 16;
  const std::uint16_t blockAlign = numChannels * (bitsPerSample / 8U);
  const std::uint32_t byteRate = sampleRate * blockAlign;
  const std::uint16_t audioFormat = 1;
  const std::uint32_t fmtSize = 16;

  std::ofstream f(path, std::ios::binary | std::ios::trunc);
  f.write("RIFF", 4);
  f.write(reinterpret_cast<const char*>(&fileSize), 4);
  f.write("WAVE", 4);
  f.write("fmt ", 4);
  f.write(reinterpret_cast<const char*>(&fmtSize), 4);
  f.write(reinterpret_cast<const char*>(&audioFormat), 2);
  f.write(reinterpret_cast<const char*>(&numChannels), 2);
  f.write(reinterpret_cast<const char*>(&sampleRate), 4);
  f.write(reinterpret_cast<const char*>(&byteRate), 4);
  f.write(reinterpret_cast<const char*>(&blockAlign), 2);
  f.write(reinterpret_cast<const char*>(&bitsPerSample), 2);
  f.write("data", 4);
  f.write(reinterpret_cast<const char*>(&dataBytes), 4);
  f.write(reinterpret_cast<const char*>(samples.data()), static_cast<std::streamsize>(dataBytes));
}

bool VerifySeekSlice(SDL_IOStream* io, const std::vector<std::uint8_t>& expected, const Sint64 offset,
                     const std::size_t len) {
  if (SDL_SeekIO(io, offset, SDL_IO_SEEK_SET) != offset) {
    return false;
  }
  std::vector<std::uint8_t> buf(len);
  const size_t got = SDL_ReadIO(io, buf.data(), len);
  if (got != len) {
    return false;
  }
  return std::memcmp(buf.data(), expected.data() + offset, len) == 0;
}

void TestRandomAccessSeekAndRead() {
  std::cout << "[asset-pak: random-access seek/read across multiple encrypted entries]\n";

  const std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / "octarine_asset_pak_seek_test";
  std::error_code ec;
  std::filesystem::remove_all(tmpDir, ec);
  std::filesystem::create_directories(tmpDir, ec);

  const auto payloadLarge = MakePatternBytes(5003, 1);
  const auto payloadBlock = MakePatternBytes(192, 2);
  const auto payloadTiny = MakePatternBytes(1, 3);
  const std::vector<std::uint8_t> payloadEmpty;

  WriteBytes(tmpDir / "data" / "large.bin", payloadLarge);
  WriteBytes(tmpDir / "data" / "block.bin", payloadBlock);
  WriteBytes(tmpDir / "data" / "tiny.bin", payloadTiny);
  WriteBytes(tmpDir / "data" / "empty.bin", payloadEmpty);

  AssetCatalog emptyCatalog;
  const std::filesystem::path pakPath = tmpDir / "seek_test.pak";
  const std::vector<std::string> extras = {
      octarine::PathToUtf8(tmpDir / "data" / "large.bin"),
      octarine::PathToUtf8(tmpDir / "data" / "block.bin"),
      octarine::PathToUtf8(tmpDir / "data" / "tiny.bin"),
      octarine::PathToUtf8(tmpDir / "data" / "empty.bin"),
  };
  Check(AssetPak::Pack(emptyCatalog, octarine::PathToUtf8(pakPath), octarine::PathToUtf8(tmpDir), extras),
        "AssetPak::Pack succeeds for multi-entry seek test");

  AssetPak pak;
  Check(pak.Open(octarine::PathToUtf8(pakPath)), "AssetPak::Open maps multi-entry archive");
  CheckEq(pak.Size(), std::size_t{4}, "pak reports 4 entries");
  Check(pak.MappedSize() > 56U, "MappedSize reports mapped file size");

  SDL_IOStream* io = pak.OpenIO("data/large.bin");
  Check(io != nullptr, "OpenIO returns stream for data/large.bin");
  if (io != nullptr) {
    CheckEq(SDL_GetIOSize(io), static_cast<Sint64>(payloadLarge.size()), "SDL_GetIOSize matches payload size");
    Check(VerifySeekSlice(io, payloadLarge, 61, 10), "cross-64B-block read at offset 61 len 10 matches");
    Check(VerifySeekSlice(io, payloadLarge, 4096, 257), "aligned 4KB offset read matches");
    Check(VerifySeekSlice(io, payloadLarge, 0, 129), "seek back to 0 and read 129B matches");
    Check(VerifySeekSlice(io, payloadLarge, 127, 65), "unaligned 127..192 read matches");

    // Relative SEEK_CUR backward and SEEK_END reads.
    CheckEq(SDL_SeekIO(io, -16, SDL_IO_SEEK_END), static_cast<Sint64>(payloadLarge.size() - 16),
            "SDL_IO_SEEK_END -16 lands at expected offset");
    std::vector<std::uint8_t> tail(16);
    CheckEq(SDL_ReadIO(io, tail.data(), tail.size()), std::size_t{16}, "tail 16B read succeeds");
    Check(std::memcmp(tail.data(), payloadLarge.data() + payloadLarge.size() - 16, 16) == 0,
          "tail 16B matches expected payload");

    CheckEq(SDL_SeekIO(io, -32, SDL_IO_SEEK_CUR), static_cast<Sint64>(payloadLarge.size() - 32),
            "SDL_IO_SEEK_CUR -32 rewinds cleanly");
    CheckEq(SDL_SeekIO(io, -1, SDL_IO_SEEK_SET), Sint64{-1}, "out-of-range negative seek returns -1");
    CheckEq(SDL_SeekIO(io, static_cast<Sint64>(payloadLarge.size()) + 1, SDL_IO_SEEK_SET), Sint64{-1},
            "out-of-range past-EOF seek returns -1");
    SDL_CloseIO(io);
  }

  SDL_IOStream* tinyIo = pak.OpenIO("data/tiny.bin");
  Check(tinyIo != nullptr, "OpenIO returns stream for 1-byte entry");
  if (tinyIo != nullptr) {
    std::uint8_t b = 0;
    CheckEq(SDL_ReadIO(tinyIo, &b, 1), std::size_t{1}, "1-byte entry reads 1 byte");
    CheckEq(b, payloadTiny[0], "1-byte entry content matches");
    CheckEq(SDL_ReadIO(tinyIo, &b, 1), std::size_t{0}, "read past EOF returns 0");
    SDL_CloseIO(tinyIo);
  }

  SDL_IOStream* emptyIo = pak.OpenIO("data/empty.bin");
  Check(emptyIo != nullptr, "OpenIO returns stream for 0-byte entry");
  if (emptyIo != nullptr) {
    std::uint8_t b = 0;
    CheckEq(SDL_GetIOSize(emptyIo), Sint64{0}, "0-byte entry reports size 0");
    CheckEq(SDL_ReadIO(emptyIo, &b, 1), std::size_t{0}, "0-byte entry reads 0 bytes");
    SDL_CloseIO(emptyIo);
  }

  // Move semantics and double-Close safety (cannot double-unmap).
  AssetPak movedPak(std::move(pak));
  // NOLINTNEXTLINE(bugprone-use-after-move)
  Check(!pak.IsOpen() && pak.MappedSize() == 0U, "moved-from AssetPak is closed");
  Check(movedPak.IsOpen() && movedPak.Contains("data/block.bin"), "moved-to AssetPak stays usable");
  AssetPak assignedPak;
  assignedPak = std::move(movedPak);
  // NOLINTNEXTLINE(bugprone-use-after-move)
  Check(!movedPak.IsOpen() && assignedPak.IsOpen(), "move-assigned AssetPak transfers ownership cleanly");
  assignedPak.Close();
  assignedPak.Close();
  Check(!assignedPak.IsOpen() && assignedPak.Size() == 0U, "idempotent double Close() leaves pak closed");

  std::filesystem::remove_all(tmpDir, ec);
}

void TestConcurrentMultiThreadReads() {
  std::cout << "[asset-pak: concurrent multi-thread SDL_IOStream reads]\n";

  const std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / "octarine_asset_pak_mt_test";
  std::error_code ec;
  std::filesystem::remove_all(tmpDir, ec);
  std::filesystem::create_directories(tmpDir, ec);

  constexpr int kEntryCount = 4;
  std::vector<std::string> relNames;
  std::vector<std::vector<std::uint8_t>> expectedPayloads;
  std::vector<std::string> extraPaths;
  for (int i = 0; i < kEntryCount; ++i) {
    const std::string rel = "mt/blob_" + std::to_string(i) + ".bin";
    relNames.push_back(rel);
    expectedPayloads.push_back(
        MakePatternBytes(4096U + static_cast<std::size_t>(i) * 777U, static_cast<uint8_t>(i + 9)));
    const std::filesystem::path full = tmpDir / rel;
    WriteBytes(full, expectedPayloads.back());
    extraPaths.push_back(octarine::PathToUtf8(full));
  }

  AssetCatalog emptyCatalog;
  const std::filesystem::path pakPath = tmpDir / "mt_test.pak";
  Check(AssetPak::Pack(emptyCatalog, octarine::PathToUtf8(pakPath), octarine::PathToUtf8(tmpDir), extraPaths),
        "AssetPak::Pack succeeds for multi-thread test");

  AssetPak pak;
  Check(pak.Open(octarine::PathToUtf8(pakPath)), "AssetPak::Open succeeds for multi-thread test");

  constexpr int kThreads = 8;
  constexpr int kIterationsPerThread = 64;
  std::atomic<int> mismatchCount{0};
  std::vector<std::thread> workers;
  workers.reserve(kThreads);

  for (int t = 0; t < kThreads; ++t) {
    workers.emplace_back([&, t]() {
      std::mt19937 rng(static_cast<std::uint32_t>(1000 + t * 97));
      for (int iter = 0; iter < kIterationsPerThread; ++iter) {
        const auto entryIdx = static_cast<std::size_t>((t + iter) % kEntryCount);
        const auto& want = expectedPayloads[entryIdx];
        SDL_IOStream* io = pak.OpenIO(relNames[entryIdx]);
        if (io == nullptr) {
          mismatchCount.fetch_add(1);
          continue;
        }
        std::uniform_int_distribution<std::size_t> offDist(0, want.size() - 1);
        for (int s = 0; s < 4; ++s) {
          const std::size_t off = offDist(rng);
          const std::size_t maxLen = std::min<std::size_t>(256, want.size() - off);
          const std::size_t len = 1 + (rng() % maxLen);
          if (!VerifySeekSlice(io, want, static_cast<Sint64>(off), len)) {
            mismatchCount.fetch_add(1);
          }
        }
        SDL_CloseIO(io);
      }
    });
  }
  for (auto& w : workers) {
    w.join();
  }
  CheckEq(mismatchCount.load(), 0, "8 threads x 64 streams x 4 random seeks decoded with zero mismatches");

  std::filesystem::remove_all(tmpDir, ec);
}

void TestCorruptTruncatedAndZeroByteRejection() {
  std::cout << "[asset-pak: corrupt TOC MAC, truncated, 0-byte, and directory rejection]\n";

  const std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / "octarine_asset_pak_reject_test";
  std::error_code ec;
  std::filesystem::remove_all(tmpDir, ec);
  std::filesystem::create_directories(tmpDir, ec);

  // 1. 0-byte file (must be rejected before mmap / CreateFileMappingW).
  {
    const std::filesystem::path zeroPath = tmpDir / "empty.pak";
    WriteBytes(zeroPath, {});
    AssetPak pak;
    Check(!pak.Open(octarine::PathToUtf8(zeroPath)), "0-byte file rejected cleanly");
    Check(!pak.IsOpen() && pak.MappedSize() == 0U && pak.Size() == 0U, "0-byte rejection leaves pak closed");
  }

  // 2. Truncated files (< 24B, == 24B, == 55B).
  for (const std::size_t len : {std::size_t{10}, std::size_t{24}, std::size_t{55}}) {
    const std::filesystem::path truncPath = tmpDir / ("trunc_" + std::to_string(len) + ".pak");
    std::vector<std::uint8_t> bytes(len, 0);
    if (len >= 4) {
      std::memcpy(bytes.data(), "OCPK", 4);
    }
    WriteBytes(truncPath, bytes);
    AssetPak pak;
    Check(!pak.Open(octarine::PathToUtf8(truncPath)), "truncated " + std::to_string(len) + "B file rejected");
    Check(!pak.IsOpen() && pak.Size() == 0U, "truncated file leaves pak closed");
  }

  // 3. Directory path rejected cleanly.
  {
    AssetPak pak;
    Check(!pak.Open(octarine::PathToUtf8(tmpDir)), "directory path rejected cleanly");
    Check(!pak.IsOpen(), "directory rejection leaves pak closed");
  }

  // 4. Corrupt TOC MAC rejection.
  {
    const std::filesystem::path srcFile = tmpDir / "hello.txt";
    WriteBytes(srcFile, MakePatternBytes(128, 7));
    AssetCatalog emptyCatalog;
    const std::filesystem::path pakPath = tmpDir / "valid_then_corrupt.pak";
    Check(AssetPak::Pack(emptyCatalog, octarine::PathToUtf8(pakPath), octarine::PathToUtf8(tmpDir),
                         {octarine::PathToUtf8(srcFile)}),
          "packed valid archive for MAC corruption test");

    // Flip 1 bit in header tocMac (byte 44 is inside tocMac[16] at bytes 40..55).
    {
      std::fstream io(pakPath, std::ios::binary | std::ios::in | std::ios::out);
      io.seekg(44);
      char b = 0;
      io.read(&b, 1);
      b = static_cast<char>(static_cast<unsigned char>(b) ^ 0x01U);
      io.seekp(44);
      io.write(&b, 1);
    }
    AssetPak pak;
    Check(!pak.Open(octarine::PathToUtf8(pakPath)), "corrupt TOC MAC rejected cleanly");
    Check(!pak.IsOpen() && pak.Size() == 0U && pak.MappedSize() == 0U,
          "corrupt MAC leaves pak closed with zero entries");
  }

  std::filesystem::remove_all(tmpDir, ec);
}

void TestStreamingAudioAndFontTeardownSafety() {
  std::cout << "[asset-pak: streaming MIX_Audio + TTF_Font open & teardown safety (zero UAF)]\n";

  const std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / "octarine_asset_pak_media_test";
  std::error_code ec;
  std::filesystem::remove_all(tmpDir, ec);
  std::filesystem::create_directories(tmpDir, ec);

  const std::filesystem::path fontPath = tmpDir / "fonts" / "test.ttf";
  WriteBytes(fontPath, std::vector<std::uint8_t>(kMinimalTestTtf, kMinimalTestTtf + sizeof(kMinimalTestTtf)));
  const std::filesystem::path wavPath = tmpDir / "audio" / "tone.wav";
  WriteSyntheticWav(wavPath, 48000, 48000);

  AssetCatalog emptyCatalog;
  const std::filesystem::path pakPath = tmpDir / "media.pak";
  Check(AssetPak::Pack(emptyCatalog, octarine::PathToUtf8(pakPath), octarine::PathToUtf8(tmpDir),
                       {octarine::PathToUtf8(fontPath), octarine::PathToUtf8(wavPath)}),
        "AssetPak::Pack succeeds for streaming audio + font fixture");

  TTF_Init();
  const bool mixOk = MIX_Init();

  // Exercise BOTH normal teardown (close media before pak) and reverse teardown (close pak before
  // media) to prove zero UAF under either ordering.
  for (const bool closePakFirst : {false, true}) {
    AssetPak pak;
    Check(pak.Open(octarine::PathToUtf8(pakPath)),
          std::string("AssetPak::Open succeeds (closePakFirst=") + (closePakFirst ? "true)" : "false)"));

    SDL_IOStream* fontIo = pak.OpenIO("fonts/test.ttf");
    TTF_Font* font = fontIo != nullptr ? TTF_OpenFontIO(fontIo, true, 16.0F) : nullptr;
    Check(font != nullptr, "TTF_OpenFontIO succeeds from mmap AssetPak");

    MIX_Mixer* mixer = nullptr;
    MIX_Audio* audio = nullptr;
    MIX_Track* track = nullptr;
    if (mixOk) {
      SDL_AudioSpec spec{SDL_AUDIO_F32, 1, 48000};
      mixer = MIX_CreateMixer(&spec);
      if (mixer != nullptr) {
        SDL_IOStream* audioIo = pak.OpenIO("audio/tone.wav");
        // predecode=false exercises lazy streaming reads from the mmap-backed ChaCha20 stream.
        audio = audioIo != nullptr ? MIX_LoadAudio_IO(mixer, audioIo, /*predecode=*/false, /*closeio=*/true) : nullptr;
        Check(audio != nullptr, "MIX_LoadAudio_IO(predecode=false) succeeds from mmap AssetPak");
        if (audio != nullptr) {
          track = MIX_CreateTrack(mixer);
          if (track != nullptr) {
            MIX_SetTrackAudio(track, audio);
            MIX_PlayTrack(track, 0);
          }
        }
      }
    }

    if (closePakFirst) {
      pak.Close();
    }

    // Stream additional audio frames and query font metrics even after pak.Close() when closePakFirst=true.
    if (font != nullptr) {
      Check(TTF_GetFontHeight(font) > 0, "TTF_GetFontHeight readable on open font");
    }
    if (mixer != nullptr && track != nullptr) {
      std::vector<float> pcm(1024, 0.0F);
      const bool genOk = MIX_Generate(mixer, pcm.data(), static_cast<int>(pcm.size() * sizeof(float)));
      Check(genOk, "MIX_Generate streams decoded audio from mmap AssetPak without UAF");
    }

    if (track != nullptr) MIX_DestroyTrack(track);
    if (audio != nullptr) MIX_DestroyAudio(audio);
    if (mixer != nullptr) MIX_DestroyMixer(mixer);
    if (font != nullptr) TTF_CloseFont(font);
    if (!closePakFirst) {
      pak.Close();
    }
  }

  if (mixOk) {
    MIX_Quit();
  }
  TTF_Quit();
  std::filesystem::remove_all(tmpDir, ec);
}

void TestNonAsciiPathRoundTrip() {
  std::cout << "[asset-pak: non-ASCII UTF-8 path round-trip]\n";

  const std::string utf8DirName =
      "octarine_T\xC3\xABst_\xD0\x9F\xD0\xBE\xD0\xBB\xD1\x8C\xD0\xB7\xD0\xBE\xD0\xB2\xD0\xB0"
      "\xD1\x82\xD0\xB5\xD0\xBB\xD1\x8C_\xE3\x83\x86\xE3\x82\xB9\xE3\x83\x88";
  const std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / octarine::Utf8Path(utf8DirName);
  std::error_code ec;
  std::filesystem::remove_all(tmpDir, ec);
  std::filesystem::create_directories(tmpDir, ec);

  const auto payload = MakePatternBytes(1024, 42);
  const std::filesystem::path srcFile = tmpDir / "data" / "payload.bin";
  WriteBytes(srcFile, payload);

  const std::filesystem::path pakPath = tmpDir / octarine::Utf8Path(
                                                     "T\xC3\xABst_\xD0\x9F\xD0\xBE\xD0\xBB\xD1\x8C"
                                                     "\xD0\xB7\xD0\xBE\xD0\xB2\xD0\xB0\xD1\x82\xD0\xB5"
                                                     "\xD0\xBB\xD1\x8C_\xE3\x83\x86\xE3\x82\xB9\xE3\x83"
                                                     "\x88.pak");
  AssetCatalog emptyCatalog;
  Check(AssetPak::Pack(emptyCatalog, octarine::PathToUtf8(pakPath), octarine::PathToUtf8(tmpDir),
                       {octarine::PathToUtf8(srcFile)}),
        "AssetPak::Pack succeeds on non-ASCII UTF-8 path");

  AssetPak pak;
  Check(pak.Open(octarine::PathToUtf8(pakPath)), "AssetPak::Open maps non-ASCII UTF-8 path");
  Check(pak.IsOpen() && pak.Contains("data/payload.bin"), "non-ASCII pak exposes packed entry");

  SDL_IOStream* io = pak.OpenIO("data/payload.bin");
  Check(io != nullptr, "OpenIO succeeds on non-ASCII pak");
  if (io != nullptr) {
    Check(VerifySeekSlice(io, payload, 0, payload.size()), "non-ASCII pak payload matches byte-for-byte");
    SDL_CloseIO(io);
  }

  pak.Close();
  std::filesystem::remove_all(tmpDir, ec);
}

}  // namespace

OCTARINE_TEST_SUITE(AssetPakTest) {
  SDL_Init(0);
  TestRandomAccessSeekAndRead();
  TestConcurrentMultiThreadReads();
  TestCorruptTruncatedAndZeroByteRejection();
  TestStreamingAudioAndFontTeardownSafety();
  TestNonAsciiPathRoundTrip();
  SDL_Quit();
  return octarine::test::ReportSummary("AssetPakTest");
}
