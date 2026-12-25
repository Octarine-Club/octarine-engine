#include <zlib.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_map>

#include "General/DiagnosticBundle.h"
#include "General/EnvVar.h"
#include "General/Utf8Path.h"
#include "TestHarness.h"

namespace fs = std::filesystem;
using octarine::test::Check;
using octarine::test::CheckEq;

namespace {

std::uint16_t ReadLe16(const std::uint8_t* p) noexcept {
  return static_cast<std::uint16_t>(static_cast<std::uint16_t>(p[0]) | (static_cast<std::uint16_t>(p[1]) << 8U));
}

std::uint32_t ReadLe32(const std::uint8_t* p) noexcept {
  return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8U) |
         (static_cast<std::uint32_t>(p[2]) << 16U) | (static_cast<std::uint32_t>(p[3]) << 24U);
}

void WriteFile(const fs::path& path, const std::string& content) {
  std::error_code ec;
  fs::create_directories(path.parent_path(), ec);
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

bool InflateRaw(const std::uint8_t* src, std::size_t srcSize, std::size_t expectedSize, std::string& out) {
  z_stream strm{};
  if (::inflateInit2(&strm, -MAX_WBITS) != Z_OK) {
    return false;
  }
  out.resize(expectedSize);
  strm.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(src));
  strm.avail_in = static_cast<uInt>(srcSize);
  strm.next_out = reinterpret_cast<Bytef*>(out.data());
  strm.avail_out = static_cast<uInt>(expectedSize);
  const int rc = ::inflate(&strm, Z_FINISH);
  const auto totalOut = static_cast<std::size_t>(strm.total_out);
  ::inflateEnd(&strm);
  return rc == Z_STREAM_END && totalOut == expectedSize;
}

bool ReadZipEntries(const fs::path& zipPath, std::unordered_map<std::string, std::string>& outEntries) {
  outEntries.clear();
  std::ifstream in(zipPath, std::ios::binary);
  if (!in.is_open()) return false;
  const std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  if (bytes.size() < 22U) return false;

  const auto* p = reinterpret_cast<const std::uint8_t*>(bytes.data());
  const std::size_t eocd = bytes.size() - 22U;
  if (ReadLe32(p + eocd) != 0x06054b50U) return false;
  const std::uint16_t count = ReadLe16(p + eocd + 10U);
  const std::uint32_t cdOffset = ReadLe32(p + eocd + 16U);

  std::size_t cursor = cdOffset;
  for (std::uint16_t i = 0; i < count; ++i) {
    if (cursor + 46U > eocd || ReadLe32(p + cursor) != 0x02014b50U) return false;
    const std::uint16_t method = ReadLe16(p + cursor + 10U);
    const std::uint32_t compSize = ReadLe32(p + cursor + 20U);
    const std::uint32_t uncompSize = ReadLe32(p + cursor + 24U);
    const std::uint16_t nameLen = ReadLe16(p + cursor + 28U);
    const std::uint16_t extraLen = ReadLe16(p + cursor + 30U);
    const std::uint16_t commentLen = ReadLe16(p + cursor + 32U);
    const std::uint32_t localOffset = ReadLe32(p + cursor + 42U);
    const std::string name(reinterpret_cast<const char*>(p + cursor + 46U), nameLen);
    cursor += 46U + nameLen + extraLen + commentLen;

    const std::uint16_t localNameLen = ReadLe16(p + localOffset + 26U);
    const std::uint16_t localExtraLen = ReadLe16(p + localOffset + 28U);
    const std::size_t dataOffset = static_cast<std::size_t>(localOffset) + 30U + localNameLen + localExtraLen;
    std::string payload;
    if (method == 0U) {
      payload.assign(reinterpret_cast<const char*>(p + dataOffset), compSize);
    } else if (method == 8U) {
      if (!InflateRaw(p + dataOffset, compSize, uncompSize, payload)) return false;
    } else {
      return false;
    }
    outEntries.emplace(name, std::move(payload));
  }
  return true;
}

void TestScrubPii() {
  CheckEq(octarine::ScrubPii("Opened /Users/alice/Library/Logs/engine.log"),
          std::string("Opened <HOME>/Library/Logs/engine.log"), "ScrubPii redacts macOS /Users/<name>");
  CheckEq(octarine::ScrubPii("Config at /home/bob/.local/share/game/settings.ini"),
          std::string("Config at <HOME>/.local/share/game/settings.ini"), "ScrubPii redacts Linux /home/<name>");
  CheckEq(octarine::ScrubPii(R"(Save in C:\Users\carol\AppData\Roaming\Game\user_settings.ini)"),
          std::string(R"(Save in <HOME>\AppData\Roaming\Game\user_settings.ini)"),
          "ScrubPii redacts Windows C:\\Users\\<name>");
  CheckEq(octarine::ScrubPii("Path C:/Users/carol/Documents/test.txt"), std::string("Path <HOME>/Documents/test.txt"),
          "ScrubPii redacts forward-slash C:/Users/<name>");
  CheckEq(octarine::ScrubPii(R"({"path": "C:\\Users\\carol\\logs\\engine.log"})"),
          std::string(R"({"path": "<HOME>\\logs\\engine.log"})"), "ScrubPii redacts JSON-escaped Windows path");

  const std::string envHome = octarine::GetEnvVar("HOME");
  if (envHome.size() > 1U) {
    const std::string sample = "Active home: " + envHome + "/project/test.log";
    const std::string scrubbed = octarine::ScrubPii(sample);
    Check(scrubbed.find(envHome) == std::string::npos, "ScrubPii strips active $HOME env value");
    Check(scrubbed.find("<HOME>") != std::string::npos, "ScrubPii replaces active $HOME with <HOME>");
  }
}

void TestBuildDiagnosticBundle(const fs::path& saveRoot) {
  WriteFile(saveRoot / "logs" / "engine.log",
            "Startup from /Users/alice/game\nLinux path /home/bob/run\nWin path C:\\Users\\carol\\save\n");
  WriteFile(saveRoot / "logs" / "auth_token.txt", "super-secret-token");
  WriteFile(saveRoot / "crashes" / "crash_20260101_000001_42.txt", "SIGSEGV at /Users/alice/bin/game\nframes: 4\n");
  WriteFile(saveRoot / "user_settings.ini", "fullscreen = false\npath = /home/bob/custom\n");
  WriteFile(saveRoot / "save_profile.sav", "PRIVATE_SAVE_BYTES");
  WriteFile(saveRoot / "telemetry_identity.json", R"({"install_id":"secret-uuid"})");

  const std::string fakePng = std::string("\x89PNG\r\n\x1a\n", 8U) + "FAKE_PNG_BODY_1234";
  const fs::path shotPath = saveRoot / "diagnostics" / "_temp_shot.png";
  WriteFile(shotPath, fakePng);

  octarine::DiagnosticBundleOptions opts{};
  opts.saveDataPath = octarine::PathToUtf8(saveRoot);
  opts.screenshotPath = octarine::PathToUtf8(shotPath);
  opts.deleteScreenshotAfterBundle = true;
  opts.flushLogger = false;
  opts.gameMetadataJson = R"({"seed": 42, "tier": "HIGH", "user_dir": "/Users/alice/sample_game"})";
  opts.runtimeInfo = octarine::CollectDiagnosticRuntimeInfo(nullptr, "SampleGame", true, 1280, 720);

  const octarine::DiagnosticBundleResult res = octarine::BuildDiagnosticBundle(opts);
  Check(res.ok, "BuildDiagnosticBundle succeeds");
  Check(!res.bundlePath.empty(), "BuildDiagnosticBundle returns non-empty bundlePath");
  Check(!fs::exists(shotPath), "deleteScreenshotAfterBundle cleans up temp screenshot");

  std::unordered_map<std::string, std::string> entries;
  Check(ReadZipEntries(octarine::Utf8Path(res.bundlePath), entries), "bundle zip parses cleanly");

  Check(entries.contains("logs/engine.log"), "bundle includes logs/engine.log");
  Check(entries.contains("crashes/crash_20260101_000001_42.txt"), "bundle includes crash txt summary");
  Check(entries.contains("user_settings.ini"), "bundle includes user_settings.ini");
  Check(entries.contains("runtime_info.json"), "bundle includes runtime_info.json");
  Check(entries.contains("game_metadata.json"), "bundle includes game_metadata.json");
  Check(entries.contains("screenshot.png"), "bundle includes screenshot.png");

  Check(!entries.contains("save_profile.sav"), "bundle excludes save_profile.sav");
  Check(!entries.contains("telemetry_identity.json"), "bundle excludes telemetry_identity.json");
  Check(!entries.contains("logs/auth_token.txt"), "bundle excludes auth_token.txt");

  Check(entries["logs/engine.log"].find("/Users/alice") == std::string::npos, "log scrubs /Users/alice");
  Check(entries["logs/engine.log"].find("/home/bob") == std::string::npos, "log scrubs /home/bob");
  Check(entries["logs/engine.log"].find("C:\\Users\\carol") == std::string::npos, "log scrubs C:\\Users\\carol");
  Check(entries["logs/engine.log"].find("<HOME>") != std::string::npos, "log contains <HOME> placeholder");
  Check(entries["crashes/crash_20260101_000001_42.txt"].find("/Users/alice") == std::string::npos,
        "crash txt scrubs /Users/alice");
  Check(entries["user_settings.ini"].find("/home/bob") == std::string::npos, "user_settings.ini scrubs /home/bob");
  Check(entries["game_metadata.json"].find("/Users/alice") == std::string::npos,
        "game_metadata.json scrubs /Users/alice");
  Check(entries["runtime_info.json"].find(R"("game_title": "SampleGame")") != std::string::npos,
        "runtime_info.json contains game_title");
  CheckEq(entries["screenshot.png"], fakePng, "screenshot.png bytes match verbatim");
}

}  // namespace

OCTARINE_TEST_SUITE(DiagnosticBundleTest) {
  const fs::path rootDir = fs::temp_directory_path() / "octarine-diag-bundle-test";
  std::error_code ec;
  fs::remove_all(rootDir, ec);

  TestScrubPii();
  TestBuildDiagnosticBundle(rootDir / "save_data");

  fs::remove_all(rootDir, ec);
  return octarine::test::Result();
}
