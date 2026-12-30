#include <chrono>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <sol/sol.hpp>
#include <string>

#include "AssetManager/AssetManager.h"
#include "Audio/AudioGainRegistry.h"
#include "Components/CameraComponents.h"
#include "Components/PositionComponent.h"
#include "Components/SpriteComponent.h"
#include "Components/TextLabelComponent.h"
#include "Components/UINineSliceComponent.h"
#include "Crypto/KeyDerivation.h"
#include "ECS/Registry.h"
#include "Engine/EngineBootstrap.h"
#include "EventBus/EventBus.h"
#include "Events/AudioPlayEvent.h"
#include "Game/EngineContext.h"
#include "Game/Game.h"
#include "Game/GameConfig.h"
#include "General/EnvVar.h"
#include "General/FileSandbox.h"
#include "General/Logger.h"
#include "General/SaveStore.h"
#include "Lua/Bindings/LuaComponentRegistry.h"
#include "Lua/Bindings/RegisterAllBindings.h"
#include "Lua/HotReload/ScriptHotReload.h"
#include "Lua/LuaSchemaRegistry.h"
#include "Lua/LuaSingletonBinder.h"
#include "Lua/LuaTableSaveCodec.h"
#include "Lua/Modules/RegisterAllModules.h"
#include "Renderer/SpriteRenderCache.h"
#include "Systems/ScriptSystem.h"
#include "TestHarness.h"

using octarine::test::Check;
using octarine::test::CheckEq;

namespace {

bool RunLua(sol::state& lua, const std::string& script) {
  const auto r = lua.safe_script(script, sol::script_pass_on_error);
  if (!r.valid()) {
    const sol::error err = r;
    std::cerr << "    lua error: " << err.what() << "\n";
    return false;
  }
  return true;
}

void TestLogModule(sol::state& lua) {
  std::cout << "[Lua: log module]\n";
  Check(RunLua(lua, R"LUA(
    log("Test log info message")
    log_w("Test log warn message")
    log_e("Test log error message")
    print("Test print message")
  )LUA"),
        "log/log_w/log_e/print execute cleanly");

  const auto history = Logger::GetHistory();
  bool foundInfo = false;
  bool foundWarn = false;
  bool foundError = false;
  bool foundPrint = false;
  for (const auto& entry : history) {
    if (entry.find("Test log info message") != std::string::npos) foundInfo = true;
    if (entry.find("Test log warn message") != std::string::npos) foundWarn = true;
    if (entry.find("Test log error message") != std::string::npos) foundError = true;
    if (entry.find("Test print message") != std::string::npos) foundPrint = true;
  }
  Check(foundInfo, "Logger captured info message from Lua");
  Check(foundWarn, "Logger captured warn message from Lua");
  Check(foundError, "Logger captured error message from Lua");
  Check(foundPrint, "Logger captured print message from Lua");
}

void TestStorageModule(sol::state& lua) {
  std::cout << "[Lua: storage module]\n";
  // Raw string write and read
  Check(RunLua(lua, R"LUA(
    w_ok = storage.write("test_file.txt", "hello octarine storage")
    r_content = storage.read("test_file.txt")
    ex_before = storage.exists("test_file.txt")
  )LUA"),
        "storage.write / read / exists execute");

  CheckEq(lua["w_ok"].get<bool>(), true, "storage.write returned true");
  CheckEq(lua["r_content"].get<std::string>(), "hello octarine storage", "storage.read matched written content");
  CheckEq(lua["ex_before"].get<bool>(), true, "storage.exists true for written file");

  // Table write and read
  Check(RunLua(lua, R"LUA(
    t_save = {
      score = 42000,
      hero = "Knight",
      unlocked = true,
      stats = { hp = 100, mp = 50 }
    }
    wt_ok = storage.write_table("save_data.lua", t_save)
    rt_table = storage.read_table("save_data.lua")
  )LUA"),
        "storage.write_table / read_table execute");

  CheckEq(lua["wt_ok"].get<bool>(), true, "storage.write_table succeeded");
  Check(RunLua(lua, R"LUA(
    rt_score = rt_table.score
    rt_hero = rt_table.hero
    rt_unlocked = rt_table.unlocked
    rt_hp = rt_table.stats.hp
  )LUA"),
        "read table keys");
  CheckEq(lua["rt_score"].get<int>(), 42000, "table score preserved");
  CheckEq(lua["rt_hero"].get<std::string>(), "Knight", "table hero preserved");
  CheckEq(lua["rt_unlocked"].get<bool>(), true, "table boolean preserved");
  CheckEq(lua["rt_hp"].get<int>(), 100, "nested table field preserved");

  // Listing files
  Check(RunLua(lua, R"LUA(
    list_files = storage.list()
    found_save = false
    for i = 1, #list_files do
      if list_files[i] == "save_data.lua" then found_save = true end
    end
  )LUA"),
        "storage.list contains created files");
  CheckEq(lua["found_save"].get<bool>(), true, "save_data.lua found in storage.list()");

  // File removal
  Check(RunLua(lua, R"LUA(
    rem_ok = storage.remove("test_file.txt")
    ex_after = storage.exists("test_file.txt")
  )LUA"),
        "storage.remove executes");
  CheckEq(lua["rem_ok"].get<bool>(), true, "storage.remove succeeded");
  CheckEq(lua["ex_after"].get<bool>(), false, "storage.exists false after removal");

  // Clean up save_data.lua
  RunLua(lua, "storage.remove('save_data.lua')");
}

void TestStorageSandboxing(sol::state& lua) {
  std::cout << "[Lua: storage sandboxing]\n";
  // Attempting directory traversal via ../.. should be rejected
  Check(RunLua(lua, R"LUA(
    traverse_write = storage.write("../../../../tmp/escape.txt", "pwn")
    traverse_read = storage.read("../../../../etc/passwd")
  )LUA"),
        "directory traversal commands execute without crashing");

  CheckEq(lua["traverse_write"].get<bool>(), false, "traversal write rejected");
  Check(lua["traverse_read"] == sol::lua_nil, "traversal read returns nil");
}

void TestStorageEnvelopeAndHardening(sol::state& lua, const std::filesystem::path& saveRoot) {
  std::cout << "[Lua: storage save envelope, backups, quarantine & hardened read_table]\n";

  // 1. write_save, read_save, peek_save_meta, list_saves, copy_save, remove_save
  Check(RunLua(lua, R"LUA(
    ws_ok, ws_err = storage.write_save("slots/slot_a.sav", {
      score = 9001,
      hero = "Ferry",
      nested = { rank = 3, active = true }
    }, {
      compress = true,
      sign = true,
      backup = true,
      max_backups = 1,
      schema_version = 3,
      timestamp_utc = 1700000100,
      meta = { bone = 150, label = "Slot A" }
    })

    meta_a, minfo_a = storage.peek_save_meta("slots/slot_a.sav")
    data_a, info_a = storage.read_save("slots/slot_a.sav")

    ws_b_ok = storage.write_save("slots/slot_b.sav", { score = 42 }, {
      schema_version = 3,
      timestamp_utc = 1700000200,
      meta = { bone = 50, label = "Slot B" }
    })
    listed_desc = storage.list_saves("slots", { peek_meta = true, sort_by = "timestamp_desc" })
    listed_name = storage.list_saves("slots", { sort_by = "name_asc" })
    cp_ok, cp_err = storage.copy_save("slots/slot_a.sav", "slots/slot_a_copy.sav")
    data_cp, info_cp = storage.read_save("slots/slot_a_copy.sav")
  )LUA"),
        "storage envelope save/read/peek/list/copy execute");

  CheckEq(lua["ws_ok"].get<bool>(), true, "storage.write_save succeeds");
  Check(lua["ws_err"] == sol::lua_nil, "storage.write_save returns nil error");
  CheckEq(lua["meta_a"]["bone"].get<int>(), 150, "peek_save_meta returns bone");
  CheckEq(lua["meta_a"]["label"].get<std::string>(), std::string("Slot A"), "peek_save_meta returns label");
  CheckEq(lua["minfo_a"]["ok"].get<bool>(), true, "peek_save_meta info.ok == true");
  CheckEq(lua["minfo_a"]["schema_version"].get<int>(), 3, "peek_save_meta schema_version == 3");
  CheckEq(lua["data_a"]["score"].get<int>(), 9001, "read_save score matches");
  CheckEq(lua["data_a"]["nested"]["rank"].get<int>(), 3, "read_save nested value matches");
  CheckEq(lua["info_a"]["recovered_from_backup"].get<bool>(), false, "read_save recovered_from_backup == false");
  CheckEq(lua["info_a"]["signed"].get<bool>(), true, "read_save signed == true");
  CheckEq(lua["info_a"]["compressed"].get<bool>(), true, "read_save compressed == true");

  CheckEq(lua["listed_desc"].get<sol::table>().size(), static_cast<std::size_t>(2), "list_saves finds 2 .sav files");
  CheckEq(lua["listed_desc"][1]["name"].get<std::string>(), std::string("slot_b.sav"),
          "timestamp_desc puts newer first");
  CheckEq(lua["listed_desc"][1]["meta"]["label"].get<std::string>(), std::string("Slot B"),
          "list_saves peek_meta works");
  CheckEq(lua["listed_name"][1]["name"].get<std::string>(), std::string("slot_a.sav"), "name_asc sorts alphabetically");
  CheckEq(lua["cp_ok"].get<bool>(), true, "copy_save succeeds");
  CheckEq(lua["data_cp"]["score"].get<int>(), 9001, "copied save loads identical data");

  // 2. Backup recovery (.bak) and multi-backup (.bak1..bak2)
  Check(RunLua(lua, R"LUA(
    storage.write_save("slots/slot_a.sav", { score = 9999 }, { backup = true, max_backups = 1, schema_version = 3 })
    -- Corrupt primary by flipping a byte
    local raw = storage.read("slots/slot_a.sav")
    local flipped = string.char((string.byte(raw, 1) ~ 0xFF)) .. string.sub(raw, 2)
    storage.write("slots/slot_a.sav", flipped)
    rec_data, rec_info = storage.read_save("slots/slot_a.sav", { use_backup = true, quarantine_on_corrupt = true })
  )LUA"),
        "backup recovery after primary corruption executes");

  CheckEq(lua["rec_data"]["score"].get<int>(), 9001, "read_save recovers prior generation from .bak");
  CheckEq(lua["rec_info"]["recovered_from_backup"].get<bool>(), true, "info.recovered_from_backup == true");

  // 3. Unrecoverable corruption (primary + .bak both corrupt) -> quarantine + error table
  Check(RunLua(lua, R"LUA(
    storage.write("slots/slot_a.sav", "not_ocsv_primary")
    storage.write("slots/slot_a.sav.bak", "not_ocsv_backup")
    bad_data, bad_err = storage.read_save("slots/slot_a.sav", { use_backup = true, quarantine_on_corrupt = true })
    q_count = (bad_err and bad_err.quarantined and #bad_err.quarantined) or 0
  )LUA"),
        "unrecoverable corruption triggers quarantine without crash");

  Check(lua["bad_data"] == sol::lua_nil, "unrecoverable read_save returns nil data");
  CheckEq(lua["bad_err"]["ok"].get<bool>(), false, "bad_err.ok == false");
  CheckEq(lua["bad_err"]["code"].get<std::string>(), std::string("invalid_format"), "bad_err.code == invalid_format");
  CheckEq(lua["q_count"].get<int>(), 2, "both primary and .bak quarantined");
  Check(!std::filesystem::exists(saveRoot / "slots/slot_a.sav"), "corrupt primary moved out of active path");
  Check(!std::filesystem::exists(saveRoot / "slots/slot_a.sav.bak"), "corrupt .bak moved out of active path");

  // 4. Tamper detection (1-bit flip in signed payload -> code == 'tampered') and wrong key
  Check(RunLua(lua, R"LUA(
    storage.write_save("slots/tamper.sav", { gold = 100 }, { sign = true, backup = false, key = "dev-a" })
    local ok_same, _ = storage.read_save("slots/tamper.sav", { key = "dev-a" })
    local bad_key_d, bad_key_e = storage.read_save("slots/tamper.sav", { key = "dev-b" })
    key_err_code = bad_key_e and bad_key_e.code or ""

    local bytes = storage.read("slots/tamper.sav")
    local mid = math.floor(#bytes / 2)
    local tampered = string.sub(bytes, 1, mid - 1) .. string.char((string.byte(bytes, mid) ~ 0x01)) .. string.sub(bytes, mid + 1)
    storage.write("slots/tamper.sav", tampered)
    local t_d, t_e = storage.read_save("slots/tamper.sav", { key = "dev-a", use_backup = false })
    flip_err_code = t_e and t_e.code or ""
  )LUA"),
        "tamper and key mismatch tests execute");
  CheckEq(lua["key_err_code"].get<std::string>(), std::string("tampered"), "wrong key returns code='tampered'");
  CheckEq(lua["flip_err_code"].get<std::string>(), std::string("tampered"), "1-bit flip returns code='tampered'");

  // 5. remove_save removes primary + .bak* + .tmp
  Check(RunLua(lua, R"LUA(
    storage.write_save("slots/to_del.sav", { x = 1 }, { max_backups = 2 })
    storage.write_save("slots/to_del.sav", { x = 2 }, { max_backups = 2 })
    storage.write_save("slots/to_del.sav", { x = 3 }, { max_backups = 2 })
    storage.write("slots/to_del.sav.tmp", "tmp")
    del_ok = storage.remove_save("slots/to_del.sav")
  )LUA"),
        "remove_save executes");
  CheckEq(lua["del_ok"].get<bool>(), true, "remove_save returns true");
  Check(!std::filesystem::exists(saveRoot / "slots/to_del.sav"), "remove_save removed primary");
  Check(!std::filesystem::exists(saveRoot / "slots/to_del.sav.bak1"), "remove_save removed .bak1");
  Check(!std::filesystem::exists(saveRoot / "slots/to_del.sav.bak2"), "remove_save removed .bak2");
  Check(!std::filesystem::exists(saveRoot / "slots/to_del.sav.tmp"), "remove_save removed .tmp");

  // 6. Hardened storage.read_table: fallback for non-canonical hand-edited syntax + timeout + OOM guards
  Check(RunLua(lua, R"LUA(
    storage.write("hand_edited.lua", "return { sum = 1 + 2, 'positional' }")
    hand_tbl = storage.read_table("hand_edited.lua")

    storage.write("evil_loop.lua", "while true do end return { x = 1 }")
    loop_tbl = storage.read_table("evil_loop.lua")

    storage.write("evil_rep.lua", "return { s = ('a'):rep(10^9) }")
    rep_tbl = storage.read_table("evil_rep.lua")

    storage.write("evil_concat.lua", "local s = 'a'; for i = 1, 35 do s = s .. s end; return { s = s }")
    concat_tbl = storage.read_table("evil_concat.lua")

    -- Verify normal string metatable & instruction hook restored after hardened runs
    post_rep = ("ab"):rep(3)
  )LUA"),
        "hardened read_table adversarial checks execute without hang or OOM");

  CheckEq(lua["hand_tbl"]["sum"].get<int>(), 3, "read_table allows safe hand-edited Lua fallback");
  CheckEq(lua["hand_tbl"][1].get<std::string>(), std::string("positional"),
          "read_table fallback loads positional item");
  Check(lua["loop_tbl"] == sol::lua_nil, "read_table aborts infinite loop safely");
  Check(lua["rep_tbl"] == sol::lua_nil, "read_table aborts string.rep OOM safely");
  Check(lua["concat_tbl"] == sol::lua_nil, "read_table aborts exponential concat OOM safely");
  CheckEq(lua["post_rep"].get<std::string>(), std::string("ababab"),
          "string metatable cleanly restored after read_table guard");

  // 7. Traversal rejected on new storage.* primitives
  Check(RunLua(lua, R"LUA(
    trav_ws, _ = storage.write_save("../escape.sav", { a = 1 })
    trav_rs, trav_re = storage.read_save("../escape.sav")
    trav_pm, _ = storage.peek_save_meta("../escape.sav")
    trav_ls = storage.list_saves("..")
    trav_rm = storage.remove_save("../escape.sav")
    trav_cp, _ = storage.copy_save("../escape.sav", "ok.sav")
  )LUA"),
        "traversal attempts on new storage.* primitives execute cleanly");
  CheckEq(lua["trav_ws"].get<bool>(), false, "write_save rejects traversal");
  Check(lua["trav_rs"] == sol::lua_nil, "read_save rejects traversal");
  CheckEq(lua["trav_re"]["code"].get<std::string>(), std::string("invalid_path"), "read_save reports invalid_path");
  Check(lua["trav_pm"] == sol::lua_nil, "peek_save_meta rejects traversal");
  CheckEq(lua["trav_ls"].get<sol::table>().size(), static_cast<std::size_t>(0), "list_saves rejects traversal");
  CheckEq(lua["trav_rm"].get<bool>(), false, "remove_save rejects traversal");
  CheckEq(lua["trav_cp"].get<bool>(), false, "copy_save rejects traversal");

  // 8. Truncated .sav detection in peek_save_meta/list_saves, missing primary + corrupt .bak, require_signature, small
  // max_bytes
  Check(RunLua(lua, R"LUA(
    storage.write_save("slots/trunc.sav", { big = string.rep("x", 512) }, { meta = { tag = "ok" }, backup = false })
    local full_raw = storage.read("slots/trunc.sav")
    -- Truncate after header + meta (dropping payload and trailer)
    storage.write("slots/trunc.sav", string.sub(full_raw, 1, 90))
    trunc_meta, trunc_info = storage.peek_save_meta("slots/trunc.sav")
    trunc_list = storage.list_saves("slots", { peek_meta = true })
    dir_meta, dir_info = storage.peek_save_meta("slots")

    -- Missing primary + corrupt .bak reports backup error, not "file does not exist"
    storage.write("slots/only_bad_bak.sav.bak", "corrupt_bak_bytes")
    ob_d, ob_e = storage.read_save("slots/only_bad_bak.sav", { use_backup = true, quiet = true })

    -- Plain Lua inside a .sav file is always rejected (whether require_signature is true or false)
    storage.write("slots/forged.sav", "return { bone = 999999 }")
    fg_d, fg_e = storage.read_save("slots/forged.sav", { require_signature = true, quiet = true })

    -- Small max_bytes limit (< 1024) enforced
    storage.write_save("slots/small_cap.sav", { data = "0123456789abcdef0123456789abcdef0123456789abcdef" }, { backup = false })
    sc_d, sc_e = storage.read_save("slots/small_cap.sav", { max_bytes = 16, quiet = true })
  )LUA"),
        "truncated/directory/missing-primary/require-signature/max-bytes checks execute");
  Check(lua["trunc_meta"] == sol::lua_nil, "peek_save_meta rejects truncated .sav");
  CheckEq(lua["trunc_info"]["code"].get<std::string>(), std::string("corrupt"),
          "peek_save_meta reports corrupt on truncated .sav");
  Check(lua["dir_meta"] == sol::lua_nil, "peek_save_meta rejects directory");
  CheckEq(lua["dir_info"]["code"].get<std::string>(), std::string("io_error"),
          "peek_save_meta reports io_error for directory");
  Check(lua["ob_d"] == sol::lua_nil, "missing primary + corrupt .bak returns nil");
  CheckEq(lua["ob_e"]["code"].get<std::string>(), std::string("invalid_format"),
          "missing primary + corrupt .bak reports backup error code");
  Check(lua["ob_e"]["message"].get<std::string>().find("does not exist") == std::string::npos,
        "missing primary + corrupt .bak message does not blame primary non-existence");
  Check(lua["fg_d"] == sol::lua_nil, "require_signature rejects forged plain Lua");
  CheckEq(lua["fg_e"]["code"].get<std::string>(), std::string("invalid_format"),
          "forged plain Lua reports invalid_format");
  Check(lua["sc_d"] == sol::lua_nil, "small max_bytes=16 rejects larger payload");
  CheckEq(lua["sc_e"]["code"].get<std::string>(), std::string("too_large"), "small max_bytes=16 reports too_large");

  // 9. Non-OCSV >=56B peek reports invalid_format (not too_large), quarantine_on_corrupt spares valid non-corrupt
  // failures (wrong key, too_large, unsupported_version), and non-finite numeric opts are handled safely
  Check(RunLua(lua, R"LUA(
    -- Plain text >= 56 bytes with ASCII spaces at offset 28..31 (0x20202020 > 16 KiB)
    storage.write("slots/plain_text.sav", string.rep("    ", 20))
    pt_meta, pt_info = storage.peek_save_meta("slots/plain_text.sav")

    -- Valid signed save must NOT be quarantined on wrong explicit key or too_large
    storage.write_save("slots/keep_me.sav", { gold = 777 }, { sign = true, backup = false, key = "right-key" })
    wk_d, wk_e = storage.read_save("slots/keep_me.sav", { key = "wrong-key", quarantine_on_corrupt = true, quiet = true })
    tl_d, tl_e = storage.read_save("slots/keep_me.sav", { key = "right-key", max_bytes = 4, quarantine_on_corrupt = true, quiet = true })
    still_ok, _ = storage.read_save("slots/keep_me.sav", { key = "right-key" })

    -- Built-in-key tampered save (e.g. 1-bit flip in signed payload) MUST be quarantined when quarantine_on_corrupt=true
    storage.write_save("slots/tamper_q.sav", { gold = 888 }, { sign = true, backup = false })
    local tq_raw = storage.read("slots/tamper_q.sav")
    local tq_mid = math.floor(#tq_raw / 2)
    storage.write("slots/tamper_q.sav", string.sub(tq_raw, 1, tq_mid - 1) .. string.char((string.byte(tq_raw, tq_mid) ~ 0x01)) .. string.sub(tq_raw, tq_mid + 1))
    tq_d, tq_e = storage.read_save("slots/tamper_q.sav", { quarantine_on_corrupt = true, quiet = true })

    -- Non-finite / huge numeric options fall back safely without UB or size_t overflow
    nan_d, nan_info = storage.read_save("slots/keep_me.sav", { key = "right-key", max_bytes = 0/0 })
    inf_d, inf_info = storage.read_save("slots/keep_me.sav", { key = "right-key", max_bytes = 1/0 })
    huge_d, huge_info = storage.read_save("slots/keep_me.sav", { key = "right-key", max_bytes = 1e18 })
  )LUA"),
        "peek magic-before-metaSize, selective quarantine, and numeric-opt hardening execute");
  Check(lua["pt_meta"] == sol::lua_nil, "peek_save_meta rejects plain text >= 56B");
  CheckEq(lua["pt_info"]["code"].get<std::string>(), std::string("invalid_format"),
          "peek_save_meta checks OCSV magic before metaSize");
  Check(lua["wk_d"] == sol::lua_nil, "wrong key fails");
  CheckEq(lua["wk_e"]["code"].get<std::string>(), std::string("tampered"), "wrong key reports tampered");
  Check(lua["tl_d"] == sol::lua_nil, "too_large fails");
  CheckEq(lua["tl_e"]["code"].get<std::string>(), std::string("too_large"), "too_large reported");
  Check(std::filesystem::exists(saveRoot / "slots/keep_me.sav"),
        "quarantine_on_corrupt spares valid save on tampered/too_large");
  CheckEq(lua["still_ok"]["gold"].get<int>(), 777, "spared save still loads with right key");
  Check(lua["tq_d"] == sol::lua_nil, "tampered built-in-key save fails");
  CheckEq(lua["tq_e"]["code"].get<std::string>(), std::string("tampered"), "tampered code reported");
  Check(!std::filesystem::exists(saveRoot / "slots/tamper_q.sav"),
        "tampered built-in-key save is quarantined when quarantine_on_corrupt=true");
  CheckEq(lua["nan_d"]["gold"].get<int>(), 777, "NaN max_bytes falls back safely");
  CheckEq(lua["inf_d"]["gold"].get<int>(), 777, "Inf max_bytes falls back safely");
  CheckEq(lua["huge_d"]["gold"].get<int>(), 777, "huge max_bytes clamps safely without overflow");
}

void TestCppLuaSaveInteropAndDefaults(sol::state& lua, Game& game, const std::filesystem::path& saveRoot) {
  std::cout << "[C++/Lua: SaveStore defaults inheritance & LuaTableSaveCodec interop]\n";

  // Install engine-style SaveStore singleton on Registry with C++-configured defaults.
  octarine::SaveStoreDefaults defaults;
  defaults.maxBackups = 2;
  defaults.requireSignature = true;
  defaults.key = octarine::crypto::DeriveKey256("shared-cpp-lua-key");
  auto& store = game.GetRegistry()->Set<octarine::SaveStore>(octarine::SaveStore(saveRoot.string(), defaults));

  // 1. Lua storage.write_save inherits C++ defaults (key + maxBackups=2), and Lua read_save inherits
  //    requireSignature=true + shared key; explicit Lua opts still override.
  Check(RunLua(lua, R"LUA(
    assert(storage.write_save("interop/slot.sav", { hp = 10 }, { schema_version = 4, meta = { tag = "g1" } }))
    assert(storage.write_save("interop/slot.sav", { hp = 20 }, { schema_version = 4, meta = { tag = "g2" } }))
    assert(storage.write_save("interop/slot.sav", { hp = 30 }, { schema_version = 4, meta = { tag = "g3" } }))

    -- Inherits C++ require_signature=true -> unsigned save rejected unless Lua overrides require_signature=false
    assert(storage.write_save("interop/unsigned.sav", { hp = 1 }, { sign = false, backup = false }))
    us_def_d, us_def_e = storage.read_save("interop/unsigned.sav", { quiet = true })
    us_ovr_d, us_ovr_i = storage.read_save("interop/unsigned.sav", { require_signature = false })

    -- Reads signed save written with C++ default key
    lua_read_d, lua_read_i = storage.read_save("interop/slot.sav")
  )LUA"),
        "Lua write_save/read_save inherit C++ SaveStoreDefaults");

  Check(std::filesystem::exists(saveRoot / "interop/slot.sav.bak1"), "Inherited maxBackups=2 created .bak1");
  Check(std::filesystem::exists(saveRoot / "interop/slot.sav.bak2"), "Inherited maxBackups=2 created .bak2");
  Check(lua["us_def_d"] == sol::lua_nil, "Inherited requireSignature=true rejected unsigned save");
  CheckEq(lua["us_def_e"]["code"].get<std::string>(), std::string("tampered"),
          "Inherited requireSignature reported tampered");
  CheckEq(lua["us_ovr_d"]["hp"].get<int>(), 1, "Explicit Lua require_signature=false overrode C++ default");
  CheckEq(lua["lua_read_d"]["hp"].get<int>(), 30, "Lua read_save decoded with inherited C++ default key");

  // 2. Pure C++ reads Lua-written save via LuaTableSaveCodec, then C++ writes a Lua-table save read back by Lua
  const octarine::LuaTableSaveCodec luaCodec(lua);
  const auto cppRead = store.ReadSaveWithCodec<sol::table, sol::table>("interop/slot.sav", luaCodec, luaCodec);
  Check(cppRead.ok && cppRead.meta.has_value(), "C++ ReadSaveWithCodec reads Lua-written save and meta");
  CheckEq(cppRead.payload["hp"].get<int>(), 30, "C++ decoded Lua payload hp == 30");
  if (cppRead.meta.has_value()) {
    CheckEq((*cppRead.meta)["tag"].get<std::string>(), std::string("g3"), "C++ decoded Lua meta tag == g3");
  }

  sol::table cppTbl = lua.create_table();
  cppTbl["hp"] = 999;
  cppTbl["from_cpp"] = true;
  sol::table cppMeta = lua.create_table();
  cppMeta["tag"] = "cpp_written";
  const auto cppWrite =
      store.WriteSaveWithCodec("interop/from_cpp.sav", cppTbl, luaCodec, cppMeta, luaCodec, {.schemaVersion = 5});
  Check(cppWrite.ok, "C++ WriteSaveWithCodec writes Lua-compatible OCSV save");

  Check(RunLua(lua, R"LUA(
    fc_d, fc_i = storage.read_save("interop/from_cpp.sav")
  )LUA"),
        "Lua reads C++-written Lua-table save");
  CheckEq(lua["fc_d"]["hp"].get<int>(), 999, "Lua read hp written by C++ LuaTableSaveCodec");
  CheckEq(lua["fc_d"]["from_cpp"].get<bool>(), true, "Lua read from_cpp flag");
  CheckEq(lua["fc_i"]["schema_version"].get<int>(), 5, "Lua observed C++ schema_version=5");
  CheckEq(lua["fc_i"]["meta"]["tag"].get<std::string>(), std::string("cpp_written"), "Lua observed C++ metadata");

  // schema_version above UINT32_MAX clamps to UINT32_MAX instead of wrapping modulo 2^32
  Check(RunLua(lua, R"LUA(
    assert(storage.write_save("interop/max_ver.sav", { hp = 1 }, { schema_version = 4294967297, backup = false }))
    max_d, max_i = storage.read_save("interop/max_ver.sav")
  )LUA"),
        "Lua schema_version upper-bound clamp executes");
  CheckEq(lua["max_i"]["schema_version"].get<std::uint32_t>(), std::numeric_limits<std::uint32_t>::max(),
          "schema_version above UINT32_MAX clamps to UINT32_MAX");

  // 3. Schema version bounds guard in Lua storage.read_save
  Check(RunLua(lua, R"LUA(
    assert(storage.write_save("interop/ver_slot.sav", { hp = 200 }, { schema_version = 2, backup = true }))
    assert(storage.write_save("interop/ver_slot.sav", { hp = 500 }, { schema_version = 5, backup = true }))

    -- max_schema_version=2 rejects v5 without quarantining and without silently rolling back to .bak v2
    fut_d, fut_e = storage.read_save("interop/ver_slot.sav", {
      max_schema_version = 2,
      quarantine_on_corrupt = true,
      quiet = true,
    })

    -- Opting into backup fallback recovers the v2 .bak
    fut_bak_d, fut_bak_i = storage.read_save("interop/ver_slot.sav", {
      max_schema_version = 2,
      allow_backup_on_unsupported_version = true,
      quiet = true,
    })

    -- min_schema_version=6 also rejects v5
    old_d, old_e = storage.read_save("interop/ver_slot.sav", { min_schema_version = 6, quiet = true })
  )LUA"),
        "Lua schema_version guard checks execute");
  Check(lua["fut_d"] == sol::lua_nil, "Lua rejects future schema_version > max_schema_version");
  CheckEq(lua["fut_e"]["code"].get<std::string>(), std::string("unsupported_version"),
          "Lua reports unsupported_version");
  CheckEq(lua["fut_e"]["attempted"].get<sol::table>().size(), std::size_t{1},
          "Lua stops before .bak fallback on primary unsupported_version");
  Check(std::filesystem::exists(saveRoot / "interop/ver_slot.sav"), "quarantine_on_corrupt spares future-version save");
  CheckEq(lua["fut_bak_d"]["hp"].get<int>(), 200, "allow_backup_on_unsupported_version recovers v2 backup");
  CheckEq(lua["fut_bak_i"]["recovered_from_backup"].get<bool>(), true, "recovered_from_backup == true");
  Check(lua["old_d"] == sol::lua_nil, "Lua rejects save below min_schema_version");
  CheckEq(lua["old_e"]["code"].get<std::string>(), std::string("unsupported_version"),
          "min_schema_version failure reports unsupported_version");

  // Reset defaults to standard neutral values so nothing leaks to subsequent tests
  store.Defaults() = octarine::SaveStoreDefaults{};
}

void TestGameModule(sol::state& lua, Game& game) {
  std::cout << "[Lua: game & entity module]\n";
  Check(RunLua(lua, R"LUA(
    init_p = registry.is_paused()
    registry.set_paused(true)
    during_p = registry.is_paused()
    registry.set_paused(false)
    after_p = registry.is_paused()

    set_fixed_dt(0.01)
    read_dt = get_fixed_dt()

    set_time_scale(2.5)
    read_ts = get_time_scale()
    set_time_scale(1.0)

    set_max_frame_dt(0.05)
    read_max_dt = get_max_frame_dt()
    set_max_frame_dt(-1.0)
    read_max_dt_after_invalid = get_max_frame_dt()
    set_max_frame_dt(0.10)

    read_frame_dt = get_frame_dt()
    read_sim_dt = get_sim_dt()
    read_sim_alpha = get_sim_alpha()

    win_focused = is_window_focused()
    win_minimized = is_window_minimized()
    on_window_focus_changed(function(_) end)

    set_mute_in_background(false)
    mute_bg_false = get_mute_in_background()
    set_mute_in_background(true)
    mute_bg_true = get_mute_in_background()

    local script_ent = load_entity({
      components = {
        script = {
          on_fixed_update = function(_, _) end,
          on_frame_update = function(_, _) end,
        }
      }
    })
    assert(script_ent ~= nil)

    set_master_volume(0.75)
    read_vol = get_master_volume()

    set_audio_muted(true)
    muted_during = is_audio_muted()
    set_audio_muted(false)
    muted_after = is_audio_muted()

    set_deterministic(true)
    is_det = is_deterministic()
    set_deterministic(false)

    fps_val = get_fps()
    ent_cnt = get_entity_count()
  )LUA"),
        "game / registry module functions execute");

  CheckEq(lua["init_p"].get<bool>(), false, "game initially not paused");
  CheckEq(lua["during_p"].get<bool>(), true, "game paused after registry.set_paused(true)");
  CheckEq(lua["after_p"].get<bool>(), false, "game unpaused after registry.set_paused(false)");
  CheckEq(game.GetRegistry()->IsPaused(), false, "C++ registry syncs pause state");
  Check(std::abs(lua["read_dt"].get<double>() - 0.01) < 1e-4, "fixed dt set/get round-trip");
  Check(std::abs(lua["read_ts"].get<double>() - 2.5) < 1e-4, "time scale set/get round-trip");
  Check(std::abs(lua["read_max_dt"].get<double>() - 0.05) < 1e-4, "max frame dt set/get round-trip");
  Check(std::abs(lua["read_max_dt_after_invalid"].get<double>() - 0.05) < 1e-4, "max frame dt ignores invalid <= 0");
  Check(lua["read_frame_dt"].get<double>() >= 0.0, "get_frame_dt returns non-negative");
  Check(lua["read_sim_dt"].get<double>() >= 0.0, "get_sim_dt returns non-negative");
  Check(lua["read_sim_alpha"].get<double>() >= 0.0, "get_sim_alpha returns non-negative");
  CheckEq(lua["win_focused"].get<bool>(), true, "is_window_focused defaults true");
  CheckEq(lua["win_minimized"].get<bool>(), false, "is_window_minimized defaults false");
  CheckEq(lua["mute_bg_false"].get<bool>(), false, "set_mute_in_background(false) round-trips");
  CheckEq(lua["mute_bg_true"].get<bool>(), true, "set_mute_in_background(true) round-trips");
  Check(std::abs(lua["read_vol"].get<float>() - 0.75f) < 1e-4f, "master volume set/get round-trip");
  CheckEq(lua["muted_during"].get<bool>(), true, "audio muted set/get");
  CheckEq(lua["muted_after"].get<bool>(), false, "audio unmuted set/get");
  CheckEq(lua["is_det"].get<bool>(), true, "deterministic mode toggle");
}

void TestIoModule(sol::state& lua) {
  std::cout << "[Lua: io module]\n";
  // Test reading non-existent file returns empty vector/collection without crash
  Check(RunLua(lua, R"LUA(
    missing_lines = read_file_lines("nonexistent_test_file.txt")
    len_zero = (#missing_lines == 0)
  )LUA"),
        "read_file_lines on missing file returns empty container");

  CheckEq(lua["len_zero"].get<bool>(), true, "empty container for missing file");
}

void TestEntityAndUiHelpers(sol::state& lua, Game& game) {
  std::cout << "[Lua: entity/sprite/ui helpers]\n";
  auto* reg = game.GetRegistry();
  auto& spriteCache = reg->Set<SpriteRenderCache>(SpriteRenderCache());

  const Entity parent = reg->CreateEntity();
  const Entity childA = reg->CreateEntity();
  const Entity childB = reg->CreateEntity();
  reg->SetParent(childA, parent);
  reg->SetParent(childB, parent);

  // Seed a text label and a sprite with a cached texture handle.
  TextLabelComponent label;
  label.fontId = "font_default";
  reg->AddComponent(parent, label);
  reg->AddComponent(parent, SpriteComponent("tex_old", 32.0F, 32.0F, 0, true, 1.0F, 2.0F));
  alignas(std::max_align_t) unsigned char dummyTexStorage = 0;
  auto* fakeTex = reinterpret_cast<SDL_Texture*>(&dummyTexStorage);
  spriteCache.Store(parent, fakeTex, SDL_FRect{0.0F, 0.0F, 32.0F, 32.0F}, 1);

  lua["e_parent"] = parent;
  lua["e_child_a"] = childA;
  lua["e_child_b"] = childB;

  Check(RunLua(lua, R"LUA(
    f_before = get_text_label_font(e_parent)
    set_text_label_font(e_parent, "font_bold")
    f_after = get_text_label_font(e_parent)

    set_sprite_world_size(e_parent, 64, 48)
    set_sprite_region(e_parent, "tex_new", 10, 20, 30, 40)
    rx, ry, rw, rh = get_sprite_src_rect(e_parent)

    -- Attaching SpriteComponent when missing
    set_sprite_region(e_child_a, "tex_attached", 4, 8, 16, 24)
    ax, ay, aw, ah = get_sprite_src_rect(e_child_a)

    -- UINineSliceComponent attach + update
    set_ui_nine_slice(e_parent, 4, 5, 6, 7)
    set_ui_nine_slice(e_parent, 8, 9, 10, 11)

    kids = get_entity_children(e_parent)
    kids_count = #kids
  )LUA"),
        "entity/sprite/ui helper bindings execute");

  CheckEq(lua["f_before"].get<std::string>(), "font_default", "get_text_label_font reads initial font");
  CheckEq(lua["f_after"].get<std::string>(), "font_bold", "set_text_label_font updates font");
  Check(spriteCache.Lookup(parent, 1) == nullptr, "set_sprite_region invalidates SpriteRenderCache on assetId change");
  CheckEq(reg->GetComponent<SpriteComponent>(parent).assetId, "tex_new", "set_sprite_region updates assetId");
  Check(std::abs(reg->GetComponent<SpriteComponent>(parent).width - 64.0F) < 1e-4F, "set_sprite_world_size width");
  Check(std::abs(reg->GetComponent<SpriteComponent>(parent).height - 48.0F) < 1e-4F, "set_sprite_world_size height");
  Check(std::abs(lua["rx"].get<float>() - 10.0F) < 1e-4F && std::abs(lua["ry"].get<float>() - 20.0F) < 1e-4F &&
            std::abs(lua["rw"].get<float>() - 30.0F) < 1e-4F && std::abs(lua["rh"].get<float>() - 40.0F) < 1e-4F,
        "get_sprite_src_rect returns updated region");
  Check(reg->HasComponent<SpriteComponent>(childA), "set_sprite_region attaches SpriteComponent when missing");
  Check(std::abs(lua["ax"].get<float>() - 4.0F) < 1e-4F && std::abs(lua["aw"].get<float>() - 16.0F) < 1e-4F,
        "set_sprite_region attached srcRect matches");
  Check(reg->HasComponent<UINineSliceComponent>(parent), "set_ui_nine_slice attaches component");
  const auto& ns = reg->GetComponent<UINineSliceComponent>(parent);
  Check(std::abs(ns.left - 8.0F) < 1e-4F && std::abs(ns.top - 9.0F) < 1e-4F && std::abs(ns.right - 10.0F) < 1e-4F &&
            std::abs(ns.bottom - 11.0F) < 1e-4F,
        "set_ui_nine_slice updates margins");
  CheckEq(lua["kids_count"].get<int>(), 2, "get_entity_children returns all children");
}

void TestPlatformAndUrlValidation(sol::state& lua, Game& game) {
  std::cout << "[Lua: platform, time, catalog & url validation]\n";
  auto* reg = game.GetRegistry();
  reg->Set<AssetManager>(AssetManager());
  reg->Get<GameConfig>().GetEngineOptions().headless = true;

  Check(RunLua(lua, R"LUA(
    sys_t = get_system_time()
    ts_str = get_timestamp_string()
    has_missing = has_catalog_asset("does_not_exist")
    has_empty = has_catalog_asset("")

    -- URL validation: reject http, short, control chars, whitespace, and headless valid https
    u_http = open_external_url("http://example.com")
    u_short = open_external_url("https://a")
    u_space = open_external_url("https://example.com/bad path")
    u_ctrl = open_external_url("https://example.com/\nfoo")
    u_headless_https = open_external_url("https://example.com/ok")

    -- Clipboard validation: reject empty, >1024 bytes, and headless valid text
    c_empty = set_clipboard_text("")
    c_huge = set_clipboard_text(string.rep("x", 1025))
    c_headless = set_clipboard_text("hello")

    shipped_flag = oct_shipped
    shipped_fn = is_shipped_build()
    verify_failed = has_verify_failed()
  )LUA"),
        "platform/time/url/clipboard/shipped bindings execute");

  Check(lua["sys_t"].get<double>() > 1e9, "get_system_time returns epoch seconds");
  CheckEq(lua["ts_str"].get<std::string>().size(), static_cast<std::size_t>(15),
          "get_timestamp_string returns YYYYMMDD_HHMMSS");
  CheckEq(lua["has_missing"].get<bool>(), false, "has_catalog_asset false for missing id");
  CheckEq(lua["has_empty"].get<bool>(), false, "has_catalog_asset false for empty id");
  CheckEq(lua["u_http"].get<bool>(), false, "open_external_url rejects http://");
  CheckEq(lua["u_short"].get<bool>(), false, "open_external_url rejects <10 chars");
  CheckEq(lua["u_space"].get<bool>(), false, "open_external_url rejects spaces");
  CheckEq(lua["u_ctrl"].get<bool>(), false, "open_external_url rejects control chars");
  CheckEq(lua["u_headless_https"].get<bool>(), false, "open_external_url blocked in headless mode");
  CheckEq(lua["c_empty"].get<bool>(), false, "set_clipboard_text rejects empty string");
  CheckEq(lua["c_huge"].get<bool>(), false, "set_clipboard_text rejects >1024 bytes");
  CheckEq(lua["c_headless"].get<bool>(), false, "set_clipboard_text blocked in headless mode");
  CheckEq(lua["shipped_flag"].get<bool>(), false, "oct_shipped is false in non-shipped test");
  CheckEq(lua["shipped_fn"].get<bool>(), false, "is_shipped_build() is false in non-shipped test");
  CheckEq(lua["verify_failed"].get<bool>(), false, "has_verify_failed() starts false");

  // rescan_asset_catalog(): false before scan, true + refreshes `assets` table after new file added.
  Check(RunLua(lua, "rescan_before = rescan_asset_catalog()"), "rescan_asset_catalog before scan executes");
  CheckEq(lua["rescan_before"].get<bool>(), false, "rescan_asset_catalog false before initial scan");

  const auto rescanDir = std::filesystem::temp_directory_path() / "octarine_lua_rescan_test";
  std::error_code ec;
  std::filesystem::remove_all(rescanDir, ec);
  std::filesystem::create_directories(rescanDir / "sprites", ec);
  std::ofstream(rescanDir / "sprites" / "first.png") << "stub";
  auto& am = reg->Get<AssetManager>();
  Check(am.GetCatalog().ScanFilesystem(rescanDir.string(), lua, std::nullopt), "initial scan for Lua rescan test");
  am.GetCatalog().InstallLuaIdTable(lua);
  std::ofstream(rescanDir / "sprites" / "fresh_icon.png") << "stub";
  Check(RunLua(lua, R"LUA(
    rescan_ok = rescan_asset_catalog()
    has_fresh = has_catalog_asset("fresh_icon")
    fresh_id = assets.fresh_icon
  )LUA"),
        "rescan_asset_catalog refreshes catalog and assets table");
  CheckEq(lua["rescan_ok"].get<bool>(), true, "rescan_asset_catalog returns true");
  CheckEq(lua["has_fresh"].get<bool>(), true, "has_catalog_asset sees newly scanned asset");
  CheckEq(lua["fresh_id"].get<std::string>(), std::string("fresh_icon"), "assets table updated with new id");
  std::filesystem::remove_all(rescanDir, ec);
}

void TestHotReloadTrackerBindings(sol::state& lua, Game& game) {
  std::cout << "[Lua: hot_reload.* bindings]\n";
  const auto tempDir = std::filesystem::temp_directory_path() / "octarine_hot_reload_mod_test";
  std::error_code ec;
  std::filesystem::create_directories(tempDir, ec);
  const auto scriptPath = tempDir / "tracked.lua";
  {
    std::ofstream f(scriptPath, std::ios::trunc);
    f << "return 1\n";
  }

  game.GetRegistry()->Get<GameConfig>().GetEngineOptions().hotReloadPollSeconds = 0.25F;
  lua["tracked_path"] = scriptPath.string();

  Check(RunLua(lua, R"LUA(
    hr_on = set_hot_reload_enabled(true)
    hr_check = is_hot_reload_enabled()
    hot_reload.track_script(tracked_path)
    cnt_1 = hot_reload.get_tracked_count()
    poll_none = hot_reload.poll_scripts(0.0)
    poll_none_len = #poll_none
  )LUA"),
        "hot_reload track and initial poll execute");

  CheckEq(lua["hr_on"].get<bool>(), true, "set_hot_reload_enabled(true) returns true");
  CheckEq(lua["hr_check"].get<bool>(), true, "is_hot_reload_enabled() reflects enabled");
  CheckEq(lua["cnt_1"].get<std::size_t>(), static_cast<std::size_t>(1), "hot_reload.get_tracked_count() == 1");
  CheckEq(lua["poll_none_len"].get<int>(), 0, "no changes before mtime bump");

  // Advance file mtime so FileWatcher detects modification deterministically.
  const auto oldTime = std::filesystem::last_write_time(scriptPath, ec);
  std::filesystem::last_write_time(scriptPath, oldTime + std::chrono::seconds(2), ec);

  Check(RunLua(lua, R"LUA(
    poll_early = hot_reload.poll_scripts(0.1)
    poll_early_len = #poll_early
    poll_ready = hot_reload.poll_scripts(0.2)
    poll_ready_len = #poll_ready
    poll_ready_path = poll_ready[1] or ""
    hot_reload.untrack_script(tracked_path)
    cnt_0 = hot_reload.get_tracked_count()
    set_hot_reload_enabled(false)
  )LUA"),
        "hot_reload poll interval gating + change detection + untrack execute");

  CheckEq(lua["poll_early_len"].get<int>(), 0, "poll_scripts respects pollInterval accumulator");
  CheckEq(lua["poll_ready_len"].get<int>(), 1, "poll_scripts detects modified file once interval elapses");
  const auto expectedCanonPath = std::filesystem::weakly_canonical(scriptPath, ec).string();
  CheckEq(lua["poll_ready_path"].get<std::string>(), expectedCanonPath, "poll_scripts returns modified path");
  CheckEq(lua["cnt_0"].get<std::size_t>(), static_cast<std::size_t>(0), "untrack_script drops count to 0");

  std::filesystem::remove_all(tempDir, ec);
}

void TestAudioGainRegistryBindings(sol::state& lua, Game& game) {
  std::cout << "[Lua: AudioGainRegistry bindings]\n";
  EventBus bus;
  auto* reg = game.GetRegistry();
  auto& gainReg = reg->Set<octarine::AudioGainRegistry>(octarine::AudioGainRegistry{});
  gainReg.Subscribe(bus);

  struct VolumeObserver {
    float lastVolume = -1.0F;
    float lastPitch = -1.0F;
    void OnPlay(const AudioPlayEvent& ev) {
      lastVolume = ev.volume;
      lastPitch = ev.pitch;
    }
  } observer;
  auto obsSub = bus.SubscribeEvent<VolumeObserver, AudioPlayEvent>(&observer, &VolumeObserver::OnPlay);

  Check(RunLua(lua, R"LUA(
    set_audio_cue_gain("ui_click", 0.5)
    set_native_sfx_volume(0.8, false)
  )LUA"),
        "set_audio_cue_gain and set_native_sfx_volume execute");

  // Unscaled event (volume == 1.0f) should be scaled to cue_gain * sfx_volume = 0.4f.
  bus.EmitEvent<AudioPlayEvent>("ui_click", 1.0F);
  Check(std::abs(observer.lastVolume - 0.4F) < 1e-4F, "AudioGainRegistry scales unscaled cue by gain * sfx_volume");

  // Pre-scaled event (volume != 1.0f) should pass through untouched.
  bus.EmitEvent<AudioPlayEvent>("ui_click", 0.25F);
  Check(std::abs(observer.lastVolume - 0.25F) < 1e-4F, "AudioGainRegistry preserves pre-scaled event volume");

  // Muted state zeroes all AudioPlayEvents.
  Check(RunLua(lua, "set_native_sfx_volume(0.8, true)"), "set_native_sfx_volume(muted=true) executes");
  bus.EmitEvent<AudioPlayEvent>("ui_click", 1.0F);
  Check(std::abs(observer.lastVolume - 0.0F) < 1e-4F, "AudioGainRegistry zeroes volume when muted");

  // ENG-LUA-11: Unregistered cues and explicit-volume Lua play_sound honor sfx_volume when unmuted.
  Check(RunLua(lua, "set_native_sfx_volume(0.5, false)"), "set_native_sfx_volume(0.5, false) executes");
  bus.EmitEvent<AudioPlayEvent>("unregistered_cue", 1.0F, true);
  Check(std::abs(observer.lastVolume - 0.5F) < 1e-4F, "Unregistered cue honors master sfx_volume");

  bus.EmitEvent<AudioPlayEvent>("ui_click", 0.6F, true);
  Check(std::abs(observer.lastVolume - 0.15F) < 1e-4F, "Explicit Lua volume scales by cue_gain * sfx_volume");

  bus.EmitEvent<AudioPlayEvent>("unregistered_cue", 0.6F, true);
  Check(std::abs(observer.lastVolume - 0.30F) < 1e-4F, "Explicit Lua volume on unregistered cue scales by sfx_volume");

  // Also verify Lua play_sound() directly through EngineContext.eventBus + AudioGainRegistry.
  {
    EngineContext ectx{};
    ectx.eventBus = &bus;
    reg->Set<EngineContext>(ectx);
    Check(RunLua(lua, R"LUA(
      set_native_sfx_volume(0.5, false)
      play_sound("unregistered_lua_sfx", 0.4)
      set_audio_clip_limits("sfx_rapid", 3, 0.08)
    )LUA"),
          "play_sound and set_audio_clip_limits execute");
    Check(std::abs(observer.lastVolume - 0.20F) < 1e-4F, "Lua play_sound(id, 0.4) scales by sfx_volume (0.5) -> 0.20");
    Check(std::abs(observer.lastPitch - 1.0F) < 1e-4F, "Lua play_sound(id, 0.4) defaults pitch to 1.0");
    Check(RunLua(lua, R"LUA(
      play_sound("unregistered_lua_sfx", 0.4, 1.498)
    )LUA"),
          "play_sound with 3rd pitch arg executes");
    Check(std::abs(observer.lastPitch - 1.498F) < 1e-4F, "Lua play_sound(id, 0.4, 1.498) forwards pitch");
    CheckEq(gainReg.clip_limits["sfx_rapid"].maxVoices, 3, "set_audio_clip_limits sets maxVoices");
    Check(std::abs(gainReg.clip_limits["sfx_rapid"].minIntervalSec - 0.08) < 1e-6,
          "set_audio_clip_limits sets minIntervalSec");
  }
}

void TestSandboxedIoDofileImportTagsAndXy(sol::state& lua, Game& game) {
  std::cout << "[Lua: sandboxed read_file_lines, dofile text-mode, import cache, tags & _xy getters]\n";
  const auto tempProj = std::filesystem::temp_directory_path() / "octarine_lua_batch_d_proj";
  const auto outsideFile = std::filesystem::temp_directory_path() / "octarine_outside_secret.lua";
  std::error_code ec;
  std::filesystem::remove_all(tempProj, ec);
  std::filesystem::create_directories(tempProj / "data", ec);
  std::filesystem::create_directories(tempProj / "scripts", ec);

  {
    std::ofstream f(tempProj / "config.ini", std::ios::trunc);
    f << "[Game]\nTitle = TestProj\nStartupScript = scripts/mod_counter.lua\n";
  }
  {
    std::ofstream f(tempProj / "data" / "lines.txt", std::ios::binary | std::ios::trunc);
    f << "alpha\nbeta\r\ngamma\n";
  }
  {
    std::ofstream f(tempProj / "scripts" / "mod_counter.lua", std::ios::trunc);
    f << "_G.mod_load_count = (_G.mod_load_count or 0) + 1\nreturn { version = _G.mod_load_count }\n";
  }
  {
    std::ofstream f(tempProj / "scripts" / "cyc_a.lua", std::ios::trunc);
    f << "return import('scripts/cyc_b')\n";
  }
  {
    std::ofstream f(tempProj / "scripts" / "cyc_b.lua", std::ios::trunc);
    f << "return import('scripts/cyc_a')\n";
  }
  {
    std::ofstream f(tempProj / "scripts" / "evil_bytecode.lua", std::ios::binary | std::ios::trunc);
    f.write("\x1bLua\x55\x00\x01\x02", 8);
  }
  {
    std::ofstream f(tempProj / "scripts" / "bad_runtime.lua", std::ios::trunc);
    f << "error('runtime_boom')\n";
  }
  {
    std::ofstream f(outsideFile, std::ios::trunc);
    f << "return 'escaped'\n";
  }

  auto* reg = game.GetRegistry();
  if (reg->TryGet<EngineContext>() == nullptr) {
    reg->Set<EngineContext>(EngineContext{});
  }
  engine_bootstrap::InstallLuaLibraries(lua);
  engine_bootstrap::InstallCoreSingletons(*reg, reg->Get<EngineContext>(), 800, 600, false, &lua);
  GameConfig projCfg;
  projCfg.LoadConfigFromFile(tempProj.string());
  reg->Set<GameConfig>(projCfg);
  reg->Get<AssetManager>().LoadGameConfig(projCfg);
  reg->Get<CameraComponent>().viewport.x = 320.0F;
  reg->Get<CameraComponent>().viewport.y = 180.0F;

  Check(RunLua(lua, R"LUA(
    ok_lines = read_file_lines("data/lines.txt")
    prefixed_lines = read_file_lines(get_asset_path("data/lines.txt"))
    escaped_rel = read_file_lines("../octarine_outside_secret.lua")
    escaped_abs = read_file_lines("/etc/hosts")

    df_res = dofile("scripts/mod_counter.lua")
    df_escape_ok = pcall(dofile, "../octarine_outside_secret.lua")
    df_bin_ok = pcall(dofile, "scripts/evil_bytecode.lua")

    _G.mod_load_count = 0
    m1 = import("scripts/mod_counter")
    m2 = import("scripts/mod_counter.lua")
    imp_same = rawequal(m1, m2)
    imp_count_after_cached = _G.mod_load_count
    imp_cyc_ok, imp_cyc_err = pcall(import, "scripts/cyc_a")
    imp_bad1_ok, imp_bad1_err = pcall(import, "scripts/bad_runtime")
    imp_bad2_ok, imp_bad2_err = pcall(import, "scripts/bad_runtime")
    imp_bin_ok = pcall(import, "scripts/evil_bytecode.lua")
    clear_import_cache("scripts/mod_counter")
    m3 = import("scripts/mod_counter")
    imp_count_after_clear = _G.mod_load_count

    t_ent = load_entity({ name = "UniqueLookupTarget" })
    found_ent = find_entity_by_name("UniqueLookupTarget")
    found_matches = (found_ent ~= nil and found_ent:get_id() == t_ent:get_id())

    tag_before = has_tag(t_ent, "elite_unit")
    add_tag(t_ent, "elite_unit")
    tag_during = has_tag(t_ent, "elite_unit") and registry.has_tag(t_ent, "elite_unit")
    remove_tag(t_ent, "elite_unit")
    tag_after = has_tag(t_ent, "elite_unit")

    cam_x, cam_y = get_camera_position_xy()
    map_w, map_h = get_game_map_dimensions_xy()

    print(setmetatable({}, { __tostring = function() return "safe_custom_tostring" end }))
    bad_print_ok = pcall(function()
      print(setmetatable({}, { __tostring = function() error("tostring_boom") end }))
    end)
  )LUA"),
        "sandboxed IO, dofile, import, tags, _xy getters, and safe print execute");

  sol::table okLines = lua["ok_lines"];
  sol::table prefLines = lua["prefixed_lines"];
  CheckEq(okLines.size(), static_cast<std::size_t>(3), "read_file_lines reads 3 lines from project-relative file");
  CheckEq(okLines[2].get<std::string>(), std::string("beta"), "read_file_lines strips CRLF cleanly");
  CheckEq(prefLines.size(), static_cast<std::size_t>(3), "read_file_lines accepts get_asset_path(...) path");
  CheckEq(lua["escaped_rel"].get<sol::table>().size(), static_cast<std::size_t>(0),
          "read_file_lines rejects ../ path traversal");
  CheckEq(lua["escaped_abs"].get<sol::table>().size(), static_cast<std::size_t>(0),
          "read_file_lines rejects host absolute paths outside project root");

  CheckEq(lua["df_escape_ok"].get<bool>(), false, "dofile rejects ../ path traversal");
  CheckEq(lua["df_bin_ok"].get<bool>(), false, "dofile rejects unscrambled binary bytecode in text mode");

  CheckEq(lua["imp_same"].get<bool>(), true, "import caches module across extension-less and .lua paths");
  CheckEq(lua["imp_count_after_cached"].get<int>(), 1, "cached import executes chunk once");
  CheckEq(lua["imp_cyc_ok"].get<bool>(), false, "circular import fails cleanly without stack overflow");
  Check(lua["imp_cyc_err"].get<std::string>().find("circular") != std::string::npos,
        "circular import reports circular dependency");
  CheckEq(lua["imp_bad1_ok"].get<bool>(), false, "failing import reports error");
  CheckEq(lua["imp_bad2_ok"].get<bool>(), false, "retried failing import still fails");
  Check(lua["imp_bad2_err"].get<std::string>().find("runtime_boom") != std::string::npos,
        "retried failing import does not poison loading guard with false circular error");
  Check(lua["imp_bad2_err"].get<std::string>().find("stack traceback:") != std::string::npos,
        "failing import error includes Lua stack traceback");
  {
    std::ofstream f(tempProj / "scripts" / "cyc_b.lua", std::ios::trunc);
    f << "return { repaired = true }\n";
  }
  Check(RunLua(lua, "repaired_b = import('scripts/cyc_b')"),
        "import succeeds after fixing module involved in prior longjmp cycle error");
  CheckEq(lua["repaired_b"]["repaired"].get<bool>(), true, "repaired module returns expected table");
  CheckEq(lua["imp_bin_ok"].get<bool>(), false, "import rejects binary bytecode");
  CheckEq(lua["imp_count_after_clear"].get<int>(), 2, "clear_import_cache evicts cached module");

  // Verify hot_reload.poll_scripts evicts modified scripts from import cache automatically.
  const auto modScript = tempProj / "scripts" / "mod_counter.lua";
  reg->Get<GameConfig>().GetEngineOptions().hotReloadPollSeconds = 0.05F;
  lua["mod_disk_path"] = modScript.string();
  Check(RunLua(lua, "set_hot_reload_enabled(true); hot_reload.track_script(mod_disk_path)"), "track mod_counter.lua");
  const auto prevMtime = std::filesystem::last_write_time(modScript, ec);
  std::filesystem::last_write_time(modScript, prevMtime + std::chrono::seconds(3), ec);
  Check(RunLua(lua, R"LUA(
    hot_reload.poll_scripts(0.2)
    m4 = import("scripts/mod_counter")
    imp_count_after_hot_reload = _G.mod_load_count
    set_hot_reload_enabled(false)
  )LUA"),
        "poll_scripts evicts import cache entry on mtime change");
  CheckEq(lua["imp_count_after_hot_reload"].get<int>(), 3, "import reloads module after hot_reload.poll_scripts");

  CheckEq(lua["found_matches"].get<bool>(), true, "find_entity_by_name locates entity without GetUserEntities copy");
  CheckEq(lua["tag_before"].get<bool>(), false, "has_tag initially false");
  CheckEq(lua["tag_during"].get<bool>(), true, "add_tag attaches dynamic tag visible to global and registry.has_tag");
  CheckEq(lua["tag_after"].get<bool>(), false, "remove_tag removes dynamic tag");
  Check(std::abs(lua["cam_x"].get<float>() - 320.0F) < 1e-3F && std::abs(lua["cam_y"].get<float>() - 180.0F) < 1e-3F,
        "get_camera_position_xy returns camera x, y without vec2 allocation");
  Check(lua["map_w"].is<float>() && lua["map_h"].is<float>(), "get_game_map_dimensions_xy returns numeric pair");
  CheckEq(lua["bad_print_ok"].get<bool>(), true, "print survives throwing __tostring metamethod");

  std::filesystem::remove(outsideFile, ec);
  std::filesystem::remove_all(tempProj, ec);
}

void TestLuaExceptionHandlerAndTraceback() {
  std::cout << "[Lua: LuaHandler pcall & luaL_traceback]\n";
  Game tbGame;
  tbGame.GetRegistry()->Set<GameConfig>(GameConfig{});
  sol::state& tbLua = tbGame.GetLua();
  engine_bootstrap::InstallLuaLibraries(tbLua);
  ScriptSystem scriptSystem;
  scriptSystem.CreateLuaBindings(tbLua);
  RegisterAllLuaModules(tbLua, tbGame);

  // 1. Throwing C++ binding inside pcall must return a string error message and NOT increment ErrorSequence.
  const Entity testEnt = tbGame.GetRegistry()->CreateEntity();
  tbLua["test_ent"] = testEnt;
  const std::uint64_t seqBefore = Logger::ErrorSequence();
  Check(RunLua(tbLua, R"LUA(
    pcall_ok, pcall_err = pcall(function()
      return registry.get_position(test_ent)
    end)
    pcall_err_type = type(pcall_err)
  )LUA"),
        "pcall over throwing C++ binding executes cleanly");
  tbGame.GetRegistry()->BlamEntity(testEnt);
  tbGame.GetRegistry()->ValidateInvariants();
  CheckEq(tbLua["pcall_ok"].get<bool>(), false, "pcall catches throwing C++ binding");
  CheckEq(tbLua["pcall_err_type"].get<std::string>(), std::string("string"),
          "LuaHandler pushes error string onto Lua stack");
  Check(!tbLua["pcall_err"].get<std::string>().empty(), "pcall error string is non-empty");
  CheckEq(Logger::ErrorSequence(), seqBefore, "caught pcall does not increment Logger::ErrorSequence");

  // 2. Uncaught error in sol::protected_function must include stack traceback.
  Check(RunLua(tbLua, R"LUA(
    local function inner_boom()
      error("intentional_traceback_boom")
    end
    function outer_boom()
      inner_boom()
    end
  )LUA"),
        "define traceback test functions");
  sol::protected_function outerFn = tbLua["outer_boom"];
  const auto res = outerFn();
  Check(!res.valid(), "outer_boom fails as expected");
  if (!res.valid()) {
    const sol::error err = res;
    const std::string what = err.what();
    Check(what.find("intentional_traceback_boom") != std::string::npos, "error message contains original text");
    Check(what.find("stack traceback:") != std::string::npos, "sol::protected_function attaches stack traceback");
    Check(what.find("inner_boom") != std::string::npos, "stack traceback names inner_boom frame");
  }

  // 3. Non-string error objects in sol::protected_function (__tostring and fallback).
  Check(RunLua(tbLua, R"LUA(
    function err_with_tostring()
      error(setmetatable({}, { __tostring = function() return "custom_tostring_err" end }))
    end
    function err_plain_table()
      error({})
    end
  )LUA"),
        "define non-string error test functions");
  {
    sol::protected_function fn = tbLua["err_with_tostring"];
    const auto errRes = fn();
    Check(!errRes.valid(), "err_with_tostring fails as expected");
    if (!errRes.valid()) {
      const sol::error err = errRes;
      const std::string what = err.what();
      Check(what.find("custom_tostring_err") != std::string::npos, "non-string __tostring error message preserved");
      Check(what.find("stack traceback:") != std::string::npos, "non-string __tostring error includes traceback");
    }
  }
  {
    sol::protected_function fn = tbLua["err_plain_table"];
    const auto errRes = fn();
    Check(!errRes.valid(), "err_plain_table fails as expected");
    if (!errRes.valid()) {
      const sol::error err = errRes;
      const std::string what = err.what();
      Check(what.find("error object is a table value") != std::string::npos,
            "plain table error formats typename fallback");
      Check(what.find("stack traceback:") != std::string::npos, "plain table error includes traceback");
    }
  }

  // 4. dofile error includes stack traceback.
  const auto tempDir = std::filesystem::temp_directory_path() / "octarine_traceback_test";
  std::error_code ec;
  std::filesystem::create_directories(tempDir, ec);
  const auto badScript = tempDir / "bad_dofile.lua";
  {
    std::ofstream f(badScript, std::ios::trunc);
    f << "local function leaf() error('dofile_leaf_boom') end\nleaf()\n";
  }
  tbLua["bad_dofile_path"] = badScript.string();
  Check(RunLua(tbLua, "df_ok, df_err = pcall(dofile, bad_dofile_path)"), "pcall(dofile) executes");
  CheckEq(tbLua["df_ok"].get<bool>(), false, "dofile error caught by pcall");
  const std::string dfErr = tbLua["df_err"].get<std::string>();
  Check(dfErr.find("dofile_leaf_boom") != std::string::npos, "dofile error carries message");
  Check(dfErr.find("stack traceback:") != std::string::npos, "dofile error carries stack traceback");
  std::filesystem::remove_all(tempDir, ec);
}

void TestRenderTargetSizeLayerYSortAndVerifyFailed(sol::state& lua, Game& game) {
  std::cout << "[Lua: get_render_target_size, set_layer_y_sort & mark_verify_failed]\n";
  auto* reg = game.GetRegistry();
  reg->Get<GameConfig>().windowWidth = 1280;
  reg->Get<GameConfig>().windowHeight = 720;
  if (!reg->TryGet<RenderQueue>()) {
    reg->Set<RenderQueue>(RenderQueue(64));
  }

  Check(RunLua(lua, R"LUA(
    rt_w, rt_h = get_render_target_size()
    ysort_ok = set_layer_y_sort(2, true, 8.0)
    ysort_neg = set_layer_y_sort(-1, true)
    ysort_oob = set_layer_y_sort(2048, true)
  )LUA"),
        "get_render_target_size and set_layer_y_sort execute");
  Check(std::abs(lua["rt_w"].get<float>() - 1280.0F) < 1e-3F && std::abs(lua["rt_h"].get<float>() - 720.0F) < 1e-3F,
        "get_render_target_size falls back to logical resolution without SDL_Renderer");
  CheckEq(lua["ysort_ok"].get<bool>(), true, "set_layer_y_sort accepts non-negative layer");
  CheckEq(lua["ysort_neg"].get<bool>(), false, "set_layer_y_sort rejects negative layer");
  CheckEq(lua["ysort_oob"].get<bool>(), false, "set_layer_y_sort rejects out-of-range layer");

  const auto ySortEnabled = reg->Get<RenderQueue>().GetLayerYSort(2);
  CheckEq(ySortEnabled.enabled, true, "set_layer_y_sort enables layer Y-sort in RenderQueue");
  Check(std::abs(ySortEnabled.bandPx - 8.0F) < 1e-3F, "set_layer_y_sort updates bandPx in RenderQueue");

  Check(RunLua(lua, "ysort_off = set_layer_y_sort(2, false)"), "set_layer_y_sort disables layer Y-sort");
  CheckEq(lua["ysort_off"].get<bool>(), true, "set_layer_y_sort returns true when disabling");
  const auto ySortDisabled = reg->Get<RenderQueue>().GetLayerYSort(2);
  CheckEq(ySortDisabled.enabled, false, "set_layer_y_sort persists enabled=false in RenderQueue");
  Check(std::abs(ySortDisabled.bandPx - RenderKey::kDefaultYBandPx) < 1e-3F,
        "set_layer_y_sort defaults bandPx when omitted");

  // Headless mode returns logical size directly without compositing.
  reg->Get<GameConfig>().GetEngineOptions().headless = true;
  Check(RunLua(lua, "rt_hl_w, rt_hl_h = get_render_target_size()"), "get_render_target_size executes in headless mode");
  Check(
      std::abs(lua["rt_hl_w"].get<float>() - 1280.0F) < 1e-3F && std::abs(lua["rt_hl_h"].get<float>() - 720.0F) < 1e-3F,
      "get_render_target_size returns logical resolution in headless mode");
  reg->Get<GameConfig>().GetEngineOptions().headless = false;

  // Verify Logger::Error increments ErrorSequence and mark_verify_failed sets Game::HasFatalError cleanly.
  const std::uint64_t seqBefore = Logger::ErrorSequence();
  Logger::Error("intentional_unit_test_cpp_error");
  Check(Logger::ErrorSequence() > seqBefore, "Logger::Error increments ErrorSequence");

  CheckEq(game.HasFatalError(), false, "Game::HasFatalError starts false");
#ifndef OCTARINE_SHIPPED
  Check(RunLua(lua, R"LUA(
    mark_verify_failed("intentional_unit_test_verify_failure")
    vf_after = has_verify_failed()
  )LUA"),
        "mark_verify_failed executes cleanly without std::_Exit");
  CheckEq(lua["vf_after"].get<bool>(), true, "has_verify_failed becomes true after mark_verify_failed");
  CheckEq(game.HasFatalError(), true, "mark_verify_failed sets Game::HasFatalError()");
#else
  Check(lua["mark_verify_failed"] == sol::nil && lua["has_verify_failed"] == sol::nil,
        "mark_verify_failed and has_verify_failed are omitted in shipped builds");
#endif
}

void TestDottedImportAndHotReload(sol::state& lua, Game& game) {
  std::cout << "[Lua: dotted import, in-place hot-reload merge, and Tick/Poll coordination]\n";
  auto* reg = game.GetRegistry();

  const auto tempProj = std::filesystem::temp_directory_path() / "octarine_hl3_hl4_test_proj";
  std::error_code ec;
  std::filesystem::remove_all(tempProj, ec);
  std::filesystem::create_directories(tempProj / "scripts" / "demo", ec);
  {
    std::ofstream f(tempProj / "config.ini", std::ios::trunc);
    f << "[Game]\nTitle = HL34Test\nStartupScript = scripts/demo/mod.lua\n";
  }
  const auto modFile = tempProj / "scripts" / "demo" / "mod.lua";
  {
    std::ofstream f(modFile, std::ios::trunc);
    f << "local M = { state = { kept = 7 }, value = 10 }\nfunction M.get() return M.value end\nreturn M\n";
  }

  GameConfig cfg;
  cfg.LoadConfigFromFile(tempProj.string());
  cfg.GetEngineOptions().hotReloadEnabled = true;
  cfg.GetEngineOptions().hotReloadPollSeconds = 0.01F;
  reg->Set<GameConfig>(cfg);
  reg->Get<AssetManager>().LoadGameConfig(cfg);
  reg->Set<octarine::LuaScriptHotReloadTracker>(octarine::LuaScriptHotReloadTracker{});

  Check(RunLua(lua, R"LUA(
    clear_import_cache()
    hl3_mod = import("demo.mod")
    hl3_v1 = hl3_mod.get()
    hl3_mod.state.runtime = 99
    hl3_tracked = hot_reload.get_tracked_count()
  )LUA"),
        "dotted import('demo.mod') resolves scripts/demo/mod.lua and tracks script");
  CheckEq(lua["hl3_v1"].get<int>(), 10, "dotted import returns initial value 10");
#ifndef OCTARINE_SHIPPED
  Check(lua["hl3_tracked"].get<std::size_t>() >= 1, "import auto-tracks module in LuaScriptHotReloadTracker");

  // Update file and trigger in-place reload via hot_reload.reload_module.
  {
    std::ofstream f(modFile, std::ios::trunc);
    f << "local M = { state = { kept = 7, added = 12 }, value = 42 }\nfunction M.get() return M.value * 2 end\nreturn "
         "M\n";
  }
  lua["hl3_mod_path"] = modFile.string();
  Check(RunLua(lua, R"LUA(
    hl3_reloaded = hot_reload.reload_module(hl3_mod_path)
    hl3_v2 = hl3_mod.get()
    hl3_kept_runtime = hl3_mod.state.runtime
    hl3_added_state = hl3_mod.state.added
    hl3_same_ref = rawequal(hl3_mod, import("demo.mod"))
  )LUA"),
        "hot_reload.reload_module updates cached module table in-place");
  CheckEq(lua["hl3_reloaded"].get<bool>(), true, "hot_reload.reload_module returned true");
  CheckEq(lua["hl3_v2"].get<int>(), 84, "existing local reference sees updated function and value");
  CheckEq(lua["hl3_kept_runtime"].get<int>(), 99, "in-place merge preserves runtime keys in nested sub-table");
  CheckEq(lua["hl3_added_state"].get<int>(), 12, "in-place merge adds new keys to nested sub-table");
  CheckEq(lua["hl3_same_ref"].get<bool>(), true, "import('demo.mod') still returns identical table reference");

  // Verify end-to-end Tick() detects mtime change and reloads in-place.
  {
    std::ofstream f(modFile, std::ios::trunc);
    f << "local M = { state = { kept = 7, added = 12 }, value = 50 }\nfunction M.get() return M.value + 5 end\nreturn "
         "M\n";
  }
  const auto bumpedTime = std::filesystem::last_write_time(modFile, ec) + std::chrono::seconds(2);
  std::filesystem::last_write_time(modFile, bumpedTime, ec);
  reg->Get<octarine::LuaScriptHotReloadTracker>().Tick(sol::state_view(lua.lua_state()), 0.05F, 0.01F);
  Check(RunLua(lua, "hl3_v3 = hl3_mod.get()"), "Tick() auto-reloads modified module in-place");
  CheckEq(lua["hl3_v3"].get<int>(), 55, "Tick() updated module function via FileWatcher::Poll()");

  // Verify Poll() switches tracker into manual-poll mode so Tick() does not steal mtime events.
  Check(RunLua(lua, "hot_reload.poll_scripts(0.0)"), "hot_reload.poll_scripts enters manual-poll mode");
  const auto bumpedTime2 = std::filesystem::last_write_time(modFile, ec) + std::chrono::seconds(2);
  std::filesystem::last_write_time(modFile, bumpedTime2, ec);
  reg->Get<octarine::LuaScriptHotReloadTracker>().Tick(sol::state_view(lua.lua_state()), 0.05F, 0.01F);
  Check(RunLua(lua, "hl3_manual_poll = #hot_reload.poll_scripts(0.05)"),
        "manual poll_scripts still sees mtime event after Tick() yields");
  CheckEq(lua["hl3_manual_poll"].get<int>(), 1, "Tick() yielded to manual poll_scripts without consuming event");

  // Verify on_reload callback re-enables Tick() and intercepts claimed paths.
  Check(RunLua(lua, R"LUA(
    hl3_cb_hits = 0
    hot_reload.set_on_reload(function(p)
      hl3_cb_hits = hl3_cb_hits + 1
      hl3_cb_path = p
      return true
    end)
  )LUA"),
        "hot_reload.set_on_reload installs callback");
  reg->Get<octarine::LuaScriptHotReloadTracker>().NotifyFileChanged(sol::state_view(lua.lua_state()), modFile.string());
  CheckEq(lua["hl3_cb_hits"].get<int>(), 1, "NotifyFileChanged invokes on_reload callback");
  Check(RunLua(lua, "hot_reload.set_on_reload(nil)"), "hot_reload.set_on_reload(nil) clears callback");
#endif

  std::filesystem::remove_all(tempProj, ec);
}

void TestLuaSingletonBinder(sol::state& lua, Game& game) {
  std::cout << "[Lua: LuaSingletonBinder + std::pair schema + RegisterMethodSchema]\n";
  auto* reg = game.GetRegistry();

  // Include mixed float/std::string fallback destructors to guard against sol2 metatable key collisions.
  struct DummySingleton {
    int count = 5;
    std::string label = "live_dummy_singleton_label_value";
    void SetCount(int c) { count = c; }
    [[nodiscard]] int GetCount() const noexcept { return count; }
    [[nodiscard]] float GetRatio() const noexcept { return 1.0F; }
    [[nodiscard]] std::string GetLabel() const { return label; }
    [[nodiscard]] std::pair<float, int> GetPair(float scale) const { return {scale * 2.0F, count}; }
  };

  sol::table dummyTbl = lua.create_named_table("hl4_dummy");
  octarine::lua_schema::BindSingleton<DummySingleton>(dummyTbl, "hl4_dummy", game)
      .Method("set_count", &DummySingleton::SetCount, {"count"})
      .Method("get_count", &DummySingleton::GetCount, -1)
      .Method("get_ratio", &DummySingleton::GetRatio, 1.0F)
      .Method("get_label", &DummySingleton::GetLabel, std::string("missing_singleton_heap_fallback_string"))
      .Method("get_pair", &DummySingleton::GetPair, std::pair<float, int>{0.0F, 0}, {"scale"})
      .Custom("bump", [](DummySingleton& sys, int delta) { sys.count += delta; }, {"delta"})
      .Custom("doubled_count",
              [calls = 0](const DummySingleton& sys) mutable -> int {
                ++calls;
                return sys.count * 2 + calls;
              })
      .CustomOr("add_and_get", -99, [](const DummySingleton& sys, int x) -> int { return sys.count + x; }, {"x"})
      .Raw("raw_ping", [](int x) { return x + 100; }, {"x"});

  Check(RunLua(lua, R"LUA(
    hl4_missing_count = hl4_dummy.get_count()
    hl4_missing_doubled = hl4_dummy.doubled_count()
    hl4_missing_add = hl4_dummy.add_and_get(3)
    hl4_raw_val = hl4_dummy.raw_ping(7)
    hl4_dummy.set_count(99)
    hl4_dummy.bump(5)
  )LUA"),
        "LuaSingletonBinder returns defaults when singleton is absent");
  CheckEq(lua["hl4_missing_count"].get<int>(), -1, "Method returns defaultVal when singleton absent");
  CheckEq(lua["hl4_missing_doubled"].get<int>(), 0, "Custom non-void returns default-constructed Ret when absent");
  CheckEq(lua["hl4_missing_add"].get<int>(), -99, "CustomOr returns defaultVal when singleton absent");
  CheckEq(lua["hl4_raw_val"].get<int>(), 107, "Raw dispatches without singleton lookup");

  reg->Set<DummySingleton>(DummySingleton{10});
  Check(RunLua(lua, R"LUA(
    hl4_dummy.set_count(15)
    hl4_dummy.bump(4)
    hl4_present_count = hl4_dummy.get_count()
    hl4_present_doubled = hl4_dummy.doubled_count()
    hl4_present_add = hl4_dummy.add_and_get(1)
    hl4_p1, hl4_p2 = hl4_dummy.get_pair(3.5)
  )LUA"),
        "LuaSingletonBinder dispatches methods when singleton is present");
  CheckEq(lua["hl4_present_count"].get<int>(), 19, "Method + Custom mutated singleton state");
  CheckEq(lua["hl4_present_doubled"].get<int>(), 39, "mutable Custom lambda invoked cleanly when present");
  CheckEq(lua["hl4_present_add"].get<int>(), 20, "CustomOr returned computed result");
  Check(std::abs(lua["hl4_p1"].get<float>() - 7.0F) < 1e-4F && lua["hl4_p2"].get<int>() == 19,
        "std::pair return unpacks to two Lua return values");
#ifndef OCTARINE_SHIPPED
  const auto* pairSchema = octarine::lua_schema::LuaSchemaRegistry::FindFunction("hl4_dummy.get_pair");
  Check(pairSchema != nullptr && pairSchema->returns.size() == 2 && pairSchema->params.size() == 1 &&
            pairSchema->params[0].name == "scale",
        "LuaSchemaRegistry extracts std::pair multi-return and explicit param name");
  const auto* loadEntitySchema = octarine::lua_schema::LuaSchemaRegistry::FindFunction("load_entity");
  Check(loadEntitySchema != nullptr && !loadEntitySchema->params.empty() && loadEntitySchema->params[0].type == "table",
        "SceneModuleLuaBinding registers load_entity(entity_def: table) schema");
#endif
}

void TestSafeEcsAccessAndFromLua(sol::state& lua, Game& game) {
  std::cout << "[Lua: entity:is_alive, central fromLua validation, and borrow-epoch guard]\n";
  auto* reg = game.GetRegistry();

  Check(RunLua(lua, R"LUA(
    local e = load_entity({ name = "alive_check", components = { transform = { position = { x = 11, y = 22 } } } })
    hl4_alive_before = e:is_alive()
    local pos = registry.try_get_position(e)
    -- Unrelated entity spawn increments StructuralEpoch but must NOT invalidate pos (zero false positives).
    local other = load_entity({ name = "unrelated_other", components = { transform = { position = { x = 1, y = 2 } } } })
    hl4_pos_after_unrelated = pos.x
    -- Non-table fromLua rejection for table-only component (sprite) vs scalar-accepting components.
    hl4_bad_sprite_ok, hl4_bad_sprite_err = pcall(load_entity, { components = { sprite = 123 } })
    local scalar_ent = load_entity({ components = { rotation = 45, name = "scalar_ok", ui_clip = true, ui_nine_slice = 8 } })
    hl4_scalar_ok = scalar_ent ~= nil and scalar_ent:is_alive()
    hl4_clip_enabled = registry.try_get_ui_clip(scalar_ent).enabled
    hl4_slice_left = registry.try_get_ui_nine_slice(scalar_ent).left
    -- Relocate e by adding a new component; stale pos borrow must raise luaL_error in non-shipped builds.
    registry.add_rotation(e, 90)
    hl4_stale_read_ok, hl4_stale_read_err = pcall(function() return pos.x end)
    -- Re-fetching after relocation works cleanly.
    local fresh_pos = registry.try_get_position(e)
    hl4_fresh_x = fresh_pos.x
    hl4_e_ref = e
    hl4_fresh_pos_ref = fresh_pos
    -- Queue deferred destruction (flushed on next Registry::Update).
    blam(e)
    blam(other)
    blam(scalar_ent)
  )LUA"),
        "entity:is_alive, fromLua validation, and borrow-epoch checks execute");
  reg->Update(0.016F);
  Check(RunLua(lua, R"LUA(
    hl4_alive_after = hl4_e_ref:is_alive()
    hl4_dead_read_ok, hl4_dead_read_err = pcall(function() return hl4_fresh_pos_ref.y end)
    hl4_e_ref = nil
    hl4_fresh_pos_ref = nil
  )LUA"),
        "post-Update liveness and destroyed borrow checks execute");
  CheckEq(lua["hl4_alive_before"].get<bool>(), true, "entity:is_alive() true while alive");
  CheckEq(lua["hl4_alive_after"].get<bool>(), false, "entity:is_alive() false after blam");
  Check(std::abs(lua["hl4_pos_after_unrelated"].get<float>() - 11.0F) < 1e-4F,
        "unrelated entity spawn causes zero false positives on live component borrow");
  CheckEq(lua["hl4_bad_sprite_ok"].get<bool>(), false, "non-table sprite component rejected");
  Check(lua["hl4_bad_sprite_err"].get<std::string>().find("sprite: expected table") != std::string::npos,
        "non-table component error names expected table");
  CheckEq(lua["hl4_scalar_ok"].get<bool>(), true,
          "scalar-accepting components (rotation, name, ui_clip, ui_nine_slice) pass");
  CheckEq(lua["hl4_clip_enabled"].get<bool>(), true, "scalar ui_clip = true sets enabled");
  Check(std::abs(lua["hl4_slice_left"].get<float>() - 8.0F) < 1e-4F, "scalar ui_nine_slice = 8 sets border");
  Check(std::abs(lua["hl4_fresh_x"].get<float>() - 11.0F) < 1e-4F, "re-fetched component borrow reads cleanly");
#ifndef OCTARINE_SHIPPED
  CheckEq(lua["hl4_stale_read_ok"].get<bool>(), false, "relocated component borrow raises luaL_error");
  Check(lua["hl4_stale_read_err"].get<std::string>().find("Stale borrowed component") != std::string::npos,
        "relocated component borrow error message is descriptive");
  CheckEq(lua["hl4_dead_read_ok"].get<bool>(), false, "destroyed entity component borrow raises luaL_error");
#endif
  reg->ValidateInvariants();
}

void TestInlineBorrowGuardSemantics(sol::state& lua, Game& game) {
  std::cout << "[Lua: inline borrow guard (zero weak tables, write/remove/cross-scene/wrong-registry)]\n";
  auto* reg = game.GetRegistry();

#ifndef OCTARINE_SHIPPED
  // Confirm zero legacy weak-key ephemeron tables exist in LUA_REGISTRYINDEX.
  lua_State* L = lua.lua_state();
  for (const char* legacyKey :
       {"__octarine_borrow_epoch", "__octarine_borrow_entity", "__octarine_borrow_ptr", "__octarine_borrow_reg"}) {
    lua_getfield(L, LUA_REGISTRYINDEX, legacyKey);
    const bool isNil = lua_isnil(L, -1);
    lua_pop(L, 1);
    Check(isNil, std::string("legacy weak-key table absent from LUA_REGISTRYINDEX: ") + legacyKey);
  }
#endif

  // Read/write through live borrow, write-after-relocation rejection, remove rejection, and cross-scene
  // ClearUserEntities.
  Check(RunLua(lua, R"LUA(
    local e1 = load_entity({ name = "borrow_rw", components = { transform = { position = { x = 3, y = 4 } } } })
    local pos1 = registry.try_get_position(e1)
    pos1.x = 77
    pos1.y = 88
    bg_rw_x = pos1.x
    bg_rw_y = pos1.y

    -- Relocate via add_rotation: both read and write on stale borrow must fail in non-shipped builds.
    registry.add_rotation(e1, 30)
    bg_reloc_write_ok, bg_reloc_write_err = pcall(function() pos1.x = 99 end)

    -- Re-fetch then remove_position: read must fail in non-shipped builds.
    local pos1_fresh = registry.try_get_position(e1)
    bg_removed = registry.remove_position(e1)
    bg_remove_read_ok, bg_remove_read_err = pcall(function() return pos1_fresh.x end)

    -- Cross-scene entity kept alive for ClearUserEntities test below.
    bg_scene_ent = load_entity({ name = "borrow_scene", components = { transform = { position = { x = 5, y = 6 } } } })
    bg_scene_pos = registry.try_get_position(bg_scene_ent)
  )LUA"),
        "inline borrow read/write/relocation/removal checks execute");

  Check(std::abs(lua["bg_rw_x"].get<float>() - 77.0F) < 1e-4F, "live borrowed write updates x");
  Check(std::abs(lua["bg_rw_y"].get<float>() - 88.0F) < 1e-4F, "live borrowed write updates y");
  CheckEq(lua["bg_removed"].get<bool>(), true, "remove_position succeeds");

  // Simulate scene unload via ClearUserEntities and immediately spawn a replacement entity in the recycled slot.
  reg->ClearUserEntities();
  Check(RunLua(lua, R"LUA(
    local replacement = load_entity({ name = "borrow_replacement", components = { transform = { position = { x = 9, y = 10 } } } })
    bg_replacement_alive = registry.is_alive(replacement)
    bg_scene_stale_ok, bg_scene_stale_err = pcall(function() return bg_scene_pos.x end)
    bg_scene_ent = nil
    bg_scene_pos = nil
    blam(replacement)
  )LUA"),
        "cross-scene ClearUserEntities stale borrow check executes");
  reg->Update(0.016F);

  CheckEq(lua["bg_replacement_alive"].get<bool>(), true, "replacement entity alive after ClearUserEntities");

#ifndef OCTARINE_SHIPPED
  CheckEq(lua["bg_reloc_write_ok"].get<bool>(), false, "relocated component write raises luaL_error");
  Check(lua["bg_reloc_write_err"].get<std::string>().find("Stale borrowed component 'position'") != std::string::npos,
        "relocated component write error message is descriptive");
  CheckEq(lua["bg_remove_read_ok"].get<bool>(), false, "removed component borrow raises luaL_error");
  Check(lua["bg_remove_read_err"].get<std::string>().find("Stale borrowed component 'position'") != std::string::npos,
        "removed component borrow error message is descriptive");
  CheckEq(lua["bg_scene_stale_ok"].get<bool>(), false, "cross-scene ClearUserEntities invalidates prior borrow");
  Check(lua["bg_scene_stale_err"].get<std::string>().find("Stale borrowed component 'position'") != std::string::npos,
        "cross-scene borrow error message is descriptive");
#endif
  // Verify registry.is_alive fallback path handles const Entity* (std::cref) for live entities.
  {
    const Entity liveConstEnt = reg->CreateEntity();
    lua["bg_live_const_ref"] = std::cref(liveConstEnt);
    Check(RunLua(lua, "bg_live_const_ref_alive = registry.is_alive(bg_live_const_ref)"),
          "registry.is_alive accepts live const Entity* via fallback");
    CheckEq(lua["bg_live_const_ref_alive"].get<bool>(), true, "registry.is_alive returns true for live const Entity*");
    lua["bg_live_const_ref"] = sol::lua_nil;
    reg->BlamEntity(liveConstEnt);
    reg->Update(0.016F);
  }
  reg->ValidateInvariants();
}

void TestInlineBorrowGuardIsolation(sol::state& lua) {
  std::cout << "[Lua: inline borrow guard non-borrowed pointer and wrong-registry isolation]\n";

  // Non-borrowed raw sol2 pointer userdata shares the guarded T* metatable and must remain readable cleanly.
  PositionComponent standalonePos{glm::vec2(12.5F, 34.5F)};
  lua["bg_unborrowed_pos"] = &standalonePos;
  Check(RunLua(lua, R"LUA(
    bg_unborrowed_x = bg_unborrowed_pos.x
    bg_unborrowed_pos.y = 56.5
    bg_unborrowed_pos = nil
  )LUA"),
        "non-borrowed PositionComponent* userdata works cleanly through guarded metatable");
  Check(std::abs(lua["bg_unborrowed_x"].get<float>() - 12.5F) < 1e-4F, "non-borrowed userdata read succeeds");
  Check(std::abs(standalonePos.value.y - 56.5F) < 1e-4F, "non-borrowed userdata write succeeds");

  // Wrong-registry isolation: two separate registries bound into two Lua tables in the same Lua state.
  Registry regA;
  Registry regB;
  sol::table tblA = lua.create_table();
  sol::table tblB = lua.create_table();
  const auto* posEntry = LuaComponentRegistry::find("position");
  Check(posEntry != nullptr, "LuaComponentRegistry::find('position') succeeds");
  if (posEntry == nullptr) {
    return;
  }
  posEntry->bindRegistryAccessors(tblA, &regA);
  posEntry->bindRegistryAccessors(tblB, &regB);
  lua["bg_reg_a"] = tblA;
  lua["bg_reg_b"] = tblB;

  const Entity entA = regA.CreateEntityWithBundle(PositionComponent{glm::vec2(101.0F, 202.0F)});
  const Entity entB = regB.CreateEntityWithBundle(PositionComponent{glm::vec2(303.0F, 404.0F)});
  lua["bg_ent_a"] = entA;
  lua["bg_ent_b"] = entB;

  Check(RunLua(lua, R"LUA(
    bg_pos_a = bg_reg_a.try_get_position(bg_ent_a)
    bg_pos_a_initial = bg_pos_a.x
  )LUA"),
        "borrow from regA succeeds");

  // Mutate regB only; borrow from regA must stay valid.
  regB.BlamEntity(entB);
  regB.Update(0.016F);
  Check(RunLua(lua, "bg_pos_a_after_b = bg_pos_a.x"), "mutating regB does not invalidate regA borrow");

  // Destroy entA in regA; borrow from regA must invalidate even though regB is untouched.
  regA.BlamEntity(entA);
  regA.Update(0.016F);
  Check(RunLua(lua, R"LUA(
    bg_pos_a_after_a_ok, bg_pos_a_after_a_err = pcall(function() return bg_pos_a.x end)
    bg_pos_a = nil
    bg_reg_a = nil
    bg_reg_b = nil
    bg_ent_a = nil
    bg_ent_b = nil
  )LUA"),
        "destroying entA in regA triggers check on regA borrow");

  Check(std::abs(lua["bg_pos_a_initial"].get<float>() - 101.0F) < 1e-4F, "regA borrow initial read matches");
  Check(std::abs(lua["bg_pos_a_after_b"].get<float>() - 101.0F) < 1e-4F, "regA borrow unaffected by regB mutation");
#ifndef OCTARINE_SHIPPED
  CheckEq(lua["bg_pos_a_after_a_ok"].get<bool>(), false, "regA borrow invalidated when entA destroyed in regA");
  Check(lua["bg_pos_a_after_a_err"].get<std::string>().find("Stale borrowed component 'position'") != std::string::npos,
        "regA borrow error names component");

  // Re-registering the usertype after a prior borrow must re-guard __index/__newindex on both
  // existing and newly borrowed userdata.
  const Entity entRebind = regA.CreateEntityWithBundle(PositionComponent{glm::vec2(77.0F, 88.0F)});
  lua["bg_reg_a"] = tblA;
  lua["bg_ent_rebind"] = entRebind;
  Check(RunLua(lua, "bg_pos_pre_rebind = bg_reg_a.try_get_position(bg_ent_rebind)"),
        "borrow before bindUsertype re-registration succeeds");
  posEntry->bindUsertype(lua);
  Check(RunLua(lua, "bg_pos_post_rebind = bg_reg_a.try_get_position(bg_ent_rebind)"),
        "borrow after bindUsertype re-registration succeeds");
  regA.BlamEntity(entRebind);
  regA.Update(0.016F);
  Check(RunLua(lua, R"LUA(
    bg_rebind_pre_ok, bg_rebind_pre_err = pcall(function() return bg_pos_pre_rebind.x end)
    bg_rebind_post_ok, bg_rebind_post_err = pcall(function() return bg_pos_post_rebind.x end)
    bg_pos_pre_rebind = nil
    bg_pos_post_rebind = nil
    bg_reg_a = nil
    bg_ent_rebind = nil
  )LUA"),
        "stale borrow checks execute cleanly after bindUsertype re-registration");
  CheckEq(lua["bg_rebind_pre_ok"].get<bool>(), false,
          "pre-rebind borrow remains guarded after bindUsertype re-registration");
  CheckEq(lua["bg_rebind_post_ok"].get<bool>(), false,
          "post-rebind borrow remains guarded after bindUsertype re-registration");
#endif

  // Verify registry.is_alive fallback path handles const Entity* (std::cref) cleanly.
  const Entity entConstRef = regA.CreateEntity();
  lua["bg_const_entity_ref"] = std::cref(entConstRef);
  lua["bg_alive_tbl"] = tblA;
  // Bind entity module table into a scratch table or check via global registry if bound.
  if (lua["registry"].valid() && lua["registry"]["is_alive"].valid()) {
    Check(RunLua(lua, "bg_const_ref_alive = registry.is_alive(bg_const_entity_ref)"),
          "registry.is_alive handles const Entity* fallback without throwing");
    CheckEq(lua["bg_const_ref_alive"].get<bool>(), false,
            "registry.is_alive returns false for foreign-registry const Entity*");
  }
  lua["bg_const_entity_ref"] = sol::lua_nil;
  lua["bg_alive_tbl"] = sol::lua_nil;

  regA.ValidateInvariants();
  regB.ValidateInvariants();
}

}  // namespace

OCTARINE_TEST_SUITE(LuaModulesTest) {
  Logger::Init();

  // Set isolated temporary save directory for tests and restore env var on exit
  struct ScopedSavePathEnv {
    std::optional<std::string> prevVal;
    explicit ScopedSavePathEnv(const std::string& val) : prevVal(octarine::GetEnvOpt("OCTARINE_SAVE_PATH")) {
#if defined(_WIN32)
      _putenv_s("OCTARINE_SAVE_PATH", val.c_str());
#else
      setenv("OCTARINE_SAVE_PATH", val.c_str(), 1);
#endif
    }
    ~ScopedSavePathEnv() {
#if defined(_WIN32)
      _putenv_s("OCTARINE_SAVE_PATH", prevVal.has_value() ? prevVal->c_str() : "");
#else
      if (prevVal.has_value()) {
        setenv("OCTARINE_SAVE_PATH", prevVal->c_str(), 1);
      } else {
        unsetenv("OCTARINE_SAVE_PATH");
      }
#endif
    }
    ScopedSavePathEnv(const ScopedSavePathEnv&) = delete;
    ScopedSavePathEnv& operator=(const ScopedSavePathEnv&) = delete;
  };

  const std::string testSaveDir = (std::filesystem::temp_directory_path() / "octarine_test_save").string();
  std::filesystem::remove_all(testSaveDir);
  std::filesystem::create_directories(testSaveDir);
  ScopedSavePathEnv scopedSavePath(testSaveDir);

  Game game;
  game.GetRegistry()->Set<GameConfig>(GameConfig{});
  sol::state& lua = game.GetLua();
  lua.open_libraries(sol::lib::base, sol::lib::math, sol::lib::io, sol::lib::string, sol::lib::table);

  RegisterAllLuaBindings();
  ScriptSystem scriptSystem;
  scriptSystem.CreateLuaBindings(lua);
  RegisterAllLuaModules(lua, game);

  TestLogModule(lua);
  TestStorageModule(lua);
  TestStorageSandboxing(lua);
  TestStorageEnvelopeAndHardening(lua, std::filesystem::path(testSaveDir));
  TestCppLuaSaveInteropAndDefaults(lua, game, std::filesystem::path(testSaveDir));
  TestGameModule(lua, game);
  TestIoModule(lua);
  TestEntityAndUiHelpers(lua, game);
  TestPlatformAndUrlValidation(lua, game);
  TestHotReloadTrackerBindings(lua, game);
  TestAudioGainRegistryBindings(lua, game);
  TestSandboxedIoDofileImportTagsAndXy(lua, game);
  TestLuaExceptionHandlerAndTraceback();
  TestRenderTargetSizeLayerYSortAndVerifyFailed(lua, game);
  TestDottedImportAndHotReload(lua, game);
  TestLuaSingletonBinder(lua, game);
  TestSafeEcsAccessAndFromLua(lua, game);
  TestInlineBorrowGuardSemantics(lua, game);
  TestInlineBorrowGuardIsolation(lua);

  std::filesystem::remove_all(testSaveDir);
  return octarine::test::ReportSummary("OctarineLuaModulesTest");
}
