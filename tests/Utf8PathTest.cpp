// UTF-8 path round-trip and Windows/cross-platform filesystem safety tests under a non-ASCII
// temp directory ("Tëst_Пользователь_テスト") covering Utf8Path, FileSandbox, SaveStore,
// UserSettings, InstanceLock, and Logger.

#include <filesystem>
#include <fstream>
#include <string>

#include "Game/UserSettings.h"
#include "General/FileSandbox.h"
#include "General/InstanceLock.h"
#include "General/Logger.h"
#include "General/SaveStore.h"
#include "General/Utf8Path.h"
#include "TestHarness.h"

using octarine::test::Check;
using octarine::test::CheckEq;

namespace {

constexpr const char* kUnicodeDirName =
    "T\xC3\xABst_\xD0\x9F\xD0\xBE\xD0\xBB\xD1\x8C\xD0\xB7\xD0\xBE\xD0\xB2"
    "\xD0\xB0\xD1\x82\xD0\xB5\xD0\xBB\xD1\x8C_\xE3\x83\x86\xE3\x82\xB9\xE3\x83\x88";

void TestUtf8RoundTrip() {
  std::cout << "[utf8-path: Utf8Path / PathToUtf8 / PathToGenericUtf8 round-trip]\n";

  Check(octarine::Utf8Path("").empty(), "Utf8Path('') returns empty path");
  Check(octarine::PathToUtf8(std::filesystem::path{}).empty(), "PathToUtf8(empty) returns empty string");

  const std::string sample = std::string(kUnicodeDirName) + "/sub/file_\xC3\xA9.dat";
  const std::filesystem::path fsPath = octarine::Utf8Path(sample);
  const std::string genericBack = octarine::PathToGenericUtf8(fsPath);
  CheckEq(genericBack, sample, "Utf8Path -> PathToGenericUtf8 preserves Latin/Cyrillic/Katakana UTF-8 bytes");
  Check(!octarine::PathToUtf8(fsPath).empty(), "PathToUtf8 returns non-empty UTF-8 string");
}

void TestFileSandboxUnicode(const std::filesystem::path& rootPath) {
  std::cout << "[utf8-path: FileSandbox operations under Unicode root]\n";

  const std::string rootUtf8 = octarine::PathToUtf8(rootPath);
  const std::string resolved = file_sandbox::Resolve(rootUtf8, "saves/slot_\xC3\xA9.dat");
  Check(!resolved.empty(), "file_sandbox::Resolve accepts Unicode root and relative filename");

  Check(file_sandbox::WriteFileAtomicWithBackup(resolved, "payload-v1", 2),
        "WriteFileAtomicWithBackup v1 succeeds under Unicode dir");
  Check(file_sandbox::WriteFileAtomicWithBackup(resolved, "payload-v2", 2),
        "WriteFileAtomicWithBackup v2 rotates backup under Unicode dir");

  const auto backups = file_sandbox::GetBackupPaths(resolved);
  CheckEq(backups.size(), std::size_t{1}, "GetBackupPaths finds rotated backup under Unicode dir");

  const std::string copyDst = file_sandbox::Resolve(rootUtf8, "saves/copy_\xE3\x83\x86.dat");
  Check(file_sandbox::CopyFileAtomicWithBackup(resolved, copyDst, 1),
        "CopyFileAtomicWithBackup succeeds under Unicode dir");

  const std::string quarantined = file_sandbox::QuarantineCorruptFile(copyDst);
  Check(!quarantined.empty() && std::filesystem::exists(octarine::Utf8Path(quarantined)),
        "QuarantineCorruptFile renames file under Unicode dir");

  Check(file_sandbox::RemoveWithSidecars(resolved), "RemoveWithSidecars removes target and backups under Unicode dir");
}

void TestSaveStoreUnicode(const std::filesystem::path& rootPath) {
  std::cout << "[utf8-path: SaveStore operations under Unicode root]\n";

  const std::string rootUtf8 = octarine::PathToUtf8(rootPath / "store");
  octarine::SaveStore store(rootUtf8);

  Check(store.WriteRaw("raw_\xC3\xAB.txt", "hello-utf8"), "SaveStore::WriteRaw succeeds under Unicode dir");
  std::string rawOut;
  Check(store.ReadRaw("raw_\xC3\xAB.txt", rawOut), "SaveStore::ReadRaw succeeds under Unicode dir");
  CheckEq(rawOut, std::string("hello-utf8"), "SaveStore::ReadRaw round-trips payload");
  Check(store.Exists("raw_\xC3\xAB.txt"), "SaveStore::Exists finds file under Unicode dir");

  const auto writeRes = store.WriteSave("slots/main.sav", "{\"hp\":100}", "{\"slot\":1}");
  Check(writeRes.ok, "SaveStore::WriteSave succeeds under Unicode dir");

  const auto readRes = store.ReadSave("slots/main.sav");
  Check(readRes.ok && readRes.payloadBytes == "{\"hp\":100}" && readRes.metaBytes == "{\"slot\":1}",
        "SaveStore::ReadSave round-trips envelope under Unicode dir");

  const auto listed = store.ListSaves("slots");
  CheckEq(listed.size(), std::size_t{1}, "SaveStore::ListSaves lists slot under Unicode dir");

  const auto copyRes = store.CopySave("slots/main.sav", "slots/copy.sav");
  Check(copyRes.ok, "SaveStore::CopySave succeeds under Unicode dir");
  Check(store.RemoveSave("slots/copy.sav"), "SaveStore::RemoveSave succeeds under Unicode dir");
}

void TestUserSettingsAndLoggerUnicode(const std::filesystem::path& rootPath) {
  std::cout << "[utf8-path: UserSettings, InstanceLock, and Logger under Unicode root]\n";

  const std::string saveUtf8 = octarine::PathToUtf8(rootPath / "profile");

  octarine::UserSettings written;
  written.masterVolume = 0.42F;
  written.SetCustomSetting("player_name", kUnicodeDirName);
  Check(written.Save(saveUtf8), "UserSettings::Save succeeds under Unicode dir");

  octarine::UserSettings loaded;
  Check(loaded.Load(saveUtf8), "UserSettings::Load succeeds under Unicode dir");
  CheckEq(loaded.GetCustomSetting("player_name"), std::string(kUnicodeDirName),
          "UserSettings round-trips custom setting under Unicode dir");

  {
    octarine::InstanceLock lock;
    Check(lock.TryAcquire(saveUtf8), "InstanceLock::TryAcquire succeeds under Unicode dir");
    Check(lock.IsAcquired(), "InstanceLock reports acquired under Unicode dir");
    lock.Release();
  }

  Logger::Shutdown();
  Logger::Init();
  const bool attached = Logger::AttachFileSink(saveUtf8);
  Check(attached, "Logger::AttachFileSink succeeds under Unicode dir");
  Logger::Info("utf8_path_logger_marker");
  Logger::Flush();

  const std::filesystem::path logFile = octarine::Utf8Path(Logger::GetLogFilePath());
  Check(!logFile.empty() && std::filesystem::exists(logFile), "engine.log created under Unicode dir");
  {
    std::ifstream in(logFile, std::ios::binary);
    const std::string contents((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    Check(contents.find("utf8_path_logger_marker") != std::string::npos, "engine.log contains flushed log marker");
  }
  Logger::Shutdown();
  Logger::Init();
}

}  // namespace

OCTARINE_TEST_SUITE(Utf8PathTest) {
  Logger::Init();

  const std::filesystem::path baseTmp =
      std::filesystem::temp_directory_path() / "octarine_utf8_path_test" / octarine::Utf8Path(kUnicodeDirName);
  std::error_code ec;
  std::filesystem::remove_all(baseTmp.parent_path(), ec);
  std::filesystem::create_directories(baseTmp, ec);

  TestUtf8RoundTrip();
  TestFileSandboxUnicode(baseTmp);
  TestSaveStoreUnicode(baseTmp);
  TestUserSettingsAndLoggerUnicode(baseTmp);

  std::filesystem::remove_all(baseTmp.parent_path(), ec);
  return octarine::test::ReportSummary("Utf8PathTest");
}
