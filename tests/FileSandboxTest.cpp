// Unit checks for the sandboxed Lua file-write surface. gtest-free; exit code = failed-check
// count. Covers the file_sandbox helpers (lexical containment + atomic write) directly, then the
// storage.* module end-to-end through a fake LuaBindingContext host.

#include <filesystem>
#include <fstream>
#include <sol/sol.hpp>
#include <sstream>
#include <string>
#include <vector>

#include "Game/EngineContext.h"
#include "General/FileSandbox.h"
#include "General/Logger.h"
#include "Lua/LuaBindingContext.h"
#include "Lua/Modules/StorageModuleLuaBinding.h"
#include "TestHarness.h"

using octarine::test::Check;

namespace {

class FakeHost : public LuaBindingContext {
 public:
  FakeHost(std::string saveRoot, std::string projectRoot)
      : save_root_(std::move(saveRoot)), project_root_(std::move(projectRoot)) {}

  [[nodiscard]] Registry* GetRegistry() const override { return nullptr; }
  [[nodiscard]] SDL_Renderer* GetRenderer() const override { return nullptr; }
  [[nodiscard]] EngineContext& GetContext() override { return context_; }

  void LoadScene(const std::string& /*scenePath*/) override {}
  void ReloadScene() override {}
  void StopScene() override {}
  void TrackSceneAssets(const std::vector<std::string>& /*assetIds*/) override {}

  [[nodiscard]] bool IsBakeMode() const override { return false; }
  void RecordBakeValidationFailures(int /*failures*/) override {}

  [[nodiscard]] std::string GetProjectPath() const override { return project_root_; }
  std::string GetSaveDataPath() override { return save_root_; }

  void RequestQuit() override {}

 private:
  EngineContext context_{};
  std::string save_root_;
  std::string project_root_;
};

std::string ReadAll(const std::filesystem::path& path) {
  std::ifstream file(path, std::ios::binary);
  std::ostringstream buffer;
  buffer << file.rdbuf();
  return buffer.str();
}

void TestResolve(const std::string& root) {
  const auto base = std::filesystem::path(root).lexically_normal();
  Check(file_sandbox::Resolve(root, "a/b.txt") == (base / "a/b.txt").lexically_normal().string(),
        "Resolve joins a plain relative path");
  Check(!file_sandbox::Resolve(root, "a/../b.txt").empty(), "Resolve allows ../ that stays inside the root");
  Check(file_sandbox::Resolve(root, "../escape.txt").empty(), "Resolve rejects ../ escape");
  Check(file_sandbox::Resolve(root, "a/../../escape.txt").empty(), "Resolve rejects nested ../ escape");
  Check(file_sandbox::Resolve(root, (base / "abs.txt").string()).empty(), "Resolve rejects absolute paths");
  Check(file_sandbox::Resolve(root, std::string("bad\0path", 8)).empty(), "Resolve rejects embedded NUL");
  Check(file_sandbox::Resolve("", "a.txt").empty(), "Resolve rejects an empty root");
}

void TestWriteFileAtomic(const std::filesystem::path& root) {
  const auto target = root / "atomic" / "out.txt";
  Check(file_sandbox::WriteFileAtomic(target.string(), "first"), "WriteFileAtomic creates parent dirs + file");
  Check(ReadAll(target) == "first", "WriteFileAtomic wrote the contents");
  Check(!std::filesystem::exists(target.string() + ".tmp"), "WriteFileAtomic leaves no .tmp behind");
  Check(file_sandbox::WriteFileAtomic(target.string(), "second"), "WriteFileAtomic overwrites an existing file");
  Check(ReadAll(target) == "second", "WriteFileAtomic replaced the contents");
}

void TestBackupRotationQuarantineAndRemoval(const std::filesystem::path& root) {
  // Single backup (maxBackups = 1)
  const auto single = root / "single" / "profile.sav";
  Check(file_sandbox::WriteFileAtomicWithBackup(single.string(), "v1", 1), "Write v1 (maxBackups=1)");
  Check(!std::filesystem::exists(single.string() + ".bak"), "No .bak after initial write");
  Check(file_sandbox::WriteFileAtomicWithBackup(single.string(), "v2", 1), "Write v2 (maxBackups=1)");
  Check(ReadAll(single) == "v2", "Primary has v2");
  Check(ReadAll(single.string() + ".bak") == "v1", ".bak has v1");
  Check(file_sandbox::GetBackupPaths(single.string()).size() == 1, "GetBackupPaths finds 1 backup");

  // Multi-backup rotation (maxBackups = 3)
  const auto multi = root / "multi" / "slot.sav";
  for (int i = 1; i <= 5; ++i) {
    Check(file_sandbox::WriteFileAtomicWithBackup(multi.string(), "gen" + std::to_string(i), 3),
          "Write gen" + std::to_string(i) + " (maxBackups=3)");
  }
  Check(ReadAll(multi) == "gen5", "Multi primary has gen5");
  const auto multiBaks = file_sandbox::GetBackupPaths(multi.string());
  Check(multiBaks.size() == 3, "Multi GetBackupPaths returns 3 backups");
  Check(ReadAll(multi.string() + ".bak1") == "gen4", ".bak1 has gen4 (newest backup)");
  Check(ReadAll(multi.string() + ".bak2") == "gen3", ".bak2 has gen3");
  Check(ReadAll(multi.string() + ".bak3") == "gen2", ".bak3 has gen2 (oldest kept)");
  Check(!std::filesystem::exists(multi.string() + ".bak4"), ".bak4 evicted");

  // Transition 3 -> 1 -> 2 prunes stale backups cleanly
  Check(file_sandbox::WriteFileAtomicWithBackup(multi.string(), "gen6", 1), "Write gen6 (maxBackups=1)");
  Check(ReadAll(multi.string() + ".bak") == "gen5", ".bak has gen5 after 3->1 transition");
  Check(!std::filesystem::exists(multi.string() + ".bak1"), "Stale .bak1 pruned after 3->1 transition");
  Check(file_sandbox::GetBackupPaths(multi.string()).size() == 1, "GetBackupPaths returns 1 backup after 3->1");
  Check(file_sandbox::WriteFileAtomicWithBackup(multi.string(), "gen7", 2), "Write gen7 (maxBackups=2)");
  Check(file_sandbox::WriteFileAtomicWithBackup(multi.string(), "gen8", 2), "Write gen8 (maxBackups=2)");
  Check(!std::filesystem::exists(multi.string() + ".bak"), "Stale .bak cleared after 1->2 transition");
  const auto twoBaks = file_sandbox::GetBackupPaths(multi.string());
  Check(twoBaks.size() == 2 && ReadAll(twoBaks[0]) == "gen7" && ReadAll(twoBaks[1]) == "gen6",
        "1->2 transition keeps newest-first .bak1=gen7, .bak2=gen6");

  // RemoveWithSidecars does not remove directories
  const auto dirTarget = root / "not_a_file";
  std::filesystem::create_directories(dirTarget);
  Check(!file_sandbox::RemoveWithSidecars(dirTarget.string()), "RemoveWithSidecars skips directories");
  Check(std::filesystem::exists(dirTarget), "Directory still exists");

  // QuarantineCorruptFile never overwrites existing evidence within the same second
  const std::string q1 = file_sandbox::QuarantineCorruptFile(single.string());
  Check(!q1.empty() && std::filesystem::exists(q1), "QuarantineCorruptFile moved primary");
  Check(!std::filesystem::exists(single), "Original primary removed after quarantine");
  Check(file_sandbox::WriteFileAtomicWithBackup(single.string(), "corrupt2", 0), "Write second corrupt file");
  const std::string q2 = file_sandbox::QuarantineCorruptFile(single.string());
  Check(!q2.empty() && q2 != q1 && std::filesystem::exists(q2), "Second quarantine uses unique collision suffix");
  Check(std::filesystem::exists(q1), "First quarantined file preserved");

  // RemoveWithSidecars removes primary + .bak* + .tmp while preserving .corrupt.*
  {
    std::ofstream tmp(multi.string() + ".tmp", std::ios::binary);
    tmp << "stale";
  }
  Check(file_sandbox::RemoveWithSidecars(multi.string()), "RemoveWithSidecars succeeds");
  Check(!std::filesystem::exists(multi), "Primary removed");
  Check(!std::filesystem::exists(multi.string() + ".bak1"), ".bak1 removed");
  Check(!std::filesystem::exists(multi.string() + ".bak2"), ".bak2 removed");
  Check(!std::filesystem::exists(multi.string() + ".bak3"), ".bak3 removed");
  Check(!std::filesystem::exists(multi.string() + ".tmp"), ".tmp removed");
  Check(!file_sandbox::RemoveWithSidecars(multi.string()), "Second RemoveWithSidecars returns false");
  Check(!file_sandbox::WriteFileAtomicWithBackup("", "data", 1), "WriteFileAtomicWithBackup rejects empty path");

  // Streamed CopyFileAtomicWithBackup (> 256 KiB multi-chunk copy, cap enforcement, backup rotation)
  std::string bigPayload(std::size_t{300} * std::size_t{1024}, '\0');
  for (std::size_t i = 0; i < bigPayload.size(); ++i) {
    bigPayload[i] = static_cast<char>((i * 31U) & 0xFFU);
  }
  const auto streamSrc = root / "stream_src.sav";
  const auto streamDst = root / "nested" / "stream_dst.sav";
  Check(file_sandbox::WriteFileAtomicWithBackup(streamSrc.string(), bigPayload, 0), "Write 300 KiB stream source");
  Check(file_sandbox::WriteFileAtomicWithBackup(streamDst.string(), "old-dst", 0), "Write initial stream dst");
  Check(file_sandbox::CopyFileAtomicWithBackup(streamSrc.string(), streamDst.string(), 1),
        "CopyFileAtomicWithBackup streams 300 KiB with backup");
  Check(ReadAll(streamDst) == bigPayload, "Streamed destination matches 300 KiB source byte-for-byte");
  Check(ReadAll(streamDst.string() + ".bak") == "old-dst", "CopyFileAtomicWithBackup rotated previous dst to .bak");
  Check(!file_sandbox::CopyFileAtomicWithBackup(streamSrc.string(), (root / "too_big.sav").string(), 0, 1024),
        "CopyFileAtomicWithBackup rejects source exceeding maxBytes");
  Check(!file_sandbox::CopyFileAtomicWithBackup((root / "missing.sav").string(), streamDst.string(), 0),
        "CopyFileAtomicWithBackup rejects missing source");
  Check(!file_sandbox::CopyFileAtomicWithBackup((root / "nested").string(), streamDst.string(), 0),
        "CopyFileAtomicWithBackup rejects directory source");
  Check(!file_sandbox::CopyFileAtomicWithBackup("", streamDst.string(), 0),
        "CopyFileAtomicWithBackup rejects empty src");
  Check(file_sandbox::CopyFileAtomicWithBackup(streamSrc.string(), streamSrc.string(), 1),
        "CopyFileAtomicWithBackup same-path is a safe no-op");

  // Pruning excess numbered backups while leaving non-numeric .bak* files untouched
  const auto pruneTarget = root / "prune.sav";
  Check(file_sandbox::WriteFileAtomicWithBackup(pruneTarget.string(), "v1", 3), "Write prune v1");
  Check(file_sandbox::WriteFileAtomicWithBackup(pruneTarget.string(), "v2", 3), "Write prune v2");
  Check(file_sandbox::WriteFileAtomicWithBackup(pruneTarget.string(), "v3", 3), "Write prune v3");
  Check(file_sandbox::WriteFileAtomicWithBackup(pruneTarget.string(), "v4", 3), "Write prune v4");
  {
    std::ofstream customBak(pruneTarget.string() + ".bakcustom", std::ios::binary);
    customBak << "keep";
    std::ofstream overflowBak(pruneTarget.string() + ".bak999999999999999999999", std::ios::binary);
    overflowBak << "keep-overflow";
  }
  Check(file_sandbox::WriteFileAtomicWithBackup(pruneTarget.string(), "v5", 1),
        "Lowering maxBackups to 1 prunes numbered backups above 1");
  Check(!std::filesystem::exists(pruneTarget.string() + ".bak2"), "Pruned .bak2 when maxBackups lowered to 1");
  Check(!std::filesystem::exists(pruneTarget.string() + ".bak3"), "Pruned .bak3 when maxBackups lowered to 1");
  Check(std::filesystem::exists(pruneTarget.string() + ".bakcustom"),
        "Non-numeric .bakcustom preserved during pruning");
  Check(std::filesystem::exists(pruneTarget.string() + ".bak999999999999999999999"),
        "Overflow numeric .bak suffix preserved safely");
}

void TestStorageModule(LuaBindingContext& host, const std::filesystem::path& saveRoot) {
  sol::state lua;
  lua.open_libraries(sol::lib::base, sol::lib::string, sol::lib::table);
  LuaModuleBinding<StorageModule>::install(lua, host);

  Check(lua["storage"].get_type() == sol::type::table, "storage table installed");
  Check(lua.script("return storage.write('saves/slot1.json', 'hello')").get<bool>(), "storage.write");
  Check(std::filesystem::exists(saveRoot / "saves/slot1.json"), "storage.write landed under the save root");
  Check(lua.script("return storage.read('saves/slot1.json')").get<std::string>() == "hello", "storage.read roundtrip");
  Check(lua.script("return storage.read('saves/missing.json') == nil").get<bool>(),
        "storage.read returns nil for a missing file");
  Check(lua.script("return storage.exists('saves/slot1.json')").get<bool>(), "storage.exists");
  Check(lua.script("return storage.list('saves')[1]").get<std::string>() == "slot1.json", "storage.list");
  Check(lua.script("return storage.list()[1]").get<std::string>() == "saves", "storage.list() lists the save root");
  Check(!lua.script("return storage.write('../evil.txt', 'x')").get<bool>(), "storage.write rejects traversal");
  Check(!std::filesystem::exists(saveRoot.parent_path() / "evil.txt"), "traversal write created nothing");
  Check(lua.script("return storage.remove('saves/slot1.json')").get<bool>(), "storage.remove");
  Check(!std::filesystem::exists(saveRoot / "saves/slot1.json"), "storage.remove deleted the file");

  // Roundtrip structured table
  const std::string script = R"(
    local t = { x = 10, y = "hello", flag = true, nested = { a = 1 } }
    return storage.write_table("saves/table.lua", t)
  )";
  Check(lua.script(script).get<bool>(), "storage.write_table");
  Check(lua.script("local t = storage.read_table('saves/table.lua'); return t.x == 10 and t.y == 'hello' and t.flag == "
                   "true and t.nested.a == 1")
            .get<bool>(),
        "storage.read_table roundtrips structured table");
}

}  // namespace

OCTARINE_TEST_SUITE(FileSandboxTest) {
  Logger::Init();

  const auto testRoot = std::filesystem::temp_directory_path() / "octarine-file-sandbox-test";
  std::filesystem::remove_all(testRoot);
  const auto saveRoot = testRoot / "save";
  const auto projectRoot = testRoot / "project";
  std::filesystem::create_directories(saveRoot);
  std::filesystem::create_directories(projectRoot);

  std::cout << "[file_sandbox helpers]\n";
  TestResolve(saveRoot.string());
  TestWriteFileAtomic(testRoot / "helper");
  TestBackupRotationQuarantineAndRemoval(testRoot / "backups");

  std::cout << "[storage module]\n";
  FakeHost host(saveRoot.string(), projectRoot.string());
  TestStorageModule(host, saveRoot);

  std::filesystem::remove_all(testRoot);
  return octarine::test::Result();
}
