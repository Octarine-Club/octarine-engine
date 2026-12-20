# Save System (`SaveStore`, `storage.*`, `OCSV v1`, & `save_tool.py`)

Octarine Engine provides a C++-first, format-agnostic, crash-safe save system built on `OCSV v1` envelopes, durable atomic file writes, rolling multi-generation backups, and selective corrupt-file quarantine. Pure-C++ games and native modules can persist any custom save format (binary structs, JSON, Protobuf, etc.) through `octarine::SaveStore`, while Lua scripts use `storage.*` as a thin adapter sharing the same `SaveStore` policies and guarantees.

---

## 1. Architecture Overview

Save persistence spans four layered components across `octarine_core` and `octarine_lua`:

1. **Format-Agnostic Save Store ([`SaveStore`](../src/General/SaveStore.h)) & Binary Archive ([`BinaryArchive`](../src/General/BinaryArchive.h)) (`octarine_core`):** Synchronous, stateless `const` save manager owning raw sandboxed I/O, `OCSV v1` save/read/peek/list/copy/remove, backup-fallback candidate loops (including inside custom decoders), selective quarantine, and `SaveSerializer<T>` / `SaveCodec` C++20 typed APIs. Ships with header-only `BinaryWriter` / `BinaryReader` helpers for custom binary formats.
2. **Binary Save Envelope ([`SaveEnvelope`](../src/General/SaveEnvelope.h)) (`octarine_core`):** Wraps arbitrary payload and optional uncompressed metadata bytes in a 56-byte little-endian `OCSV v1` header, zlib-compressed payload, dual CRC32 checksums, and a 16-byte keyed MAC128 trailer (`ComputeKeyedMac128` using `OCTARINE_PACKAGE_KEY` or a per-call key).
3. **Durable Sandboxed I/O ([`file_sandbox`](../src/General/FileSandbox.h)) (`octarine_core`):** Resolves paths strictly beneath the per-game save root (`SDL_GetPrefPath`, overridable via `OCTARINE_SAVE_PATH`), writes via sibling `.tmp` + OS durability flush (`fsync` / `_commit`) + atomic rename, rotates single (`.bak`) or multi-generation (`.bak1..bakN`) backups non-destructively, and quarantines unreadable files to `.corrupt.<timestamp>`.
4. **Lua Codec ([`LuaTableSaveCodec`](../src/Lua/LuaTableSaveCodec.h)), Thin Lua Adapter ([`StorageModuleLuaBinding`](../src/Lua/Modules/StorageModuleLuaBinding.cpp)), & CLI ([`scripts/save_tool.py`](../scripts/save_tool.py)):** Implements zero-VM canonical Lua table serialization (`LuaTableSerializer`) with an optional hardened VM fallback (`storage.read_table`), wires `storage.*` onto the live `SaveStore` singleton (inheriting C++ `SaveStoreDefaults`), and provides offline inspection/editing for both Lua and `--format raw` binary saves.

---

## 2. Quick-Start Walkthrough in C++ (`octarine::SaveStore`)

`Game::Initialize` installs `octarine::SaveStore` as a `Registry` singleton and publishes it on `EngineContext::saveStore` before `game_module::InstallSingletons` runs.

### Step 1: Configure Store Defaults (Optional)

```cpp
// In game_module::InstallSingletons(Registry& registry):
#include "Crypto/KeyDerivation.h"
#include "General/SaveStore.h"

void game_module::InstallSingletons(Registry& registry) {
  auto& saves = registry.Get<octarine::SaveStore>();
  saves.Defaults().maxBackups = 3;
  saves.Defaults().requireSignature = true;
  saves.Defaults().key = octarine::crypto::DeriveKey256("my-game-save-salt");
}
```

Any option omitted from subsequent C++ calls or Lua `storage.write_save` / `read_save` / `peek_save_meta` calls inherits `saves.Defaults()`, while explicit per-call options override them.

### Step 2: Specialize `octarine::SaveSerializer<T>` (with Schema Migrations)

```cpp
#include "General/BinaryArchive.h"
#include "General/SaveStore.h"

struct PlayerSlotMeta {
  std::string zoneName{};
  std::uint32_t level{1};
};

struct PlayerSaveData {
  std::string heroName{};
  glm::vec2 position{0.0F, 0.0F};
  std::vector<std::string> inventory{};
  std::uint32_t stamina{100};  // Added in schema v2
};

template <>
struct octarine::SaveSerializer<PlayerSlotMeta> {
  static bool Encode(const PlayerSlotMeta& v, std::string& outBytes, std::string* /*err*/) {
    outBytes.clear();
    octarine::BinaryWriter w(outBytes);
    if (!w.WriteString(v.zoneName)) return false;
    w.WriteU32(v.level);
    return true;
  }

  static bool Decode(std::string_view bytes, std::uint32_t /*schemaVersion*/, PlayerSlotMeta& out,
                     std::string* err) {
    octarine::BinaryReader r(bytes);
    if (!r.ReadString(out.zoneName, 4096) || !r.ReadU32(out.level) || !r.AtEnd()) {
      if (err != nullptr) *err = "corrupt PlayerSlotMeta";
      return false;
    }
    return true;
  }
};

template <>
struct octarine::SaveSerializer<PlayerSaveData> {
  // Optional min bound (rejects obsolete saves as UnsupportedVersion) & current version
  // (auto-fills WriteSaveTyped schemaVersion and ReadSaveTyped maxSchemaVersion).
  // Read bound precedence: SaveReadOptions > Codec bounds > SaveStoreDefaults.
  static constexpr std::uint32_t kMinSchemaVersion = 1;
  static constexpr std::uint32_t kSchemaVersion = 2;

  static bool Encode(const PlayerSaveData& v, std::string& outBytes, std::string* /*err*/) {
    outBytes.clear();
    octarine::BinaryWriter w(outBytes);
    if (!w.WriteString(v.heroName)) return false;
    w.WriteVec2(v.position);
    if (!w.WriteVector(v.inventory, [](octarine::BinaryWriter& bw, const std::string& s) {
          return bw.WriteString(s);
        })) {
      return false;
    }
    w.WriteU32(v.stamina);
    return true;
  }

  static bool Decode(std::string_view bytes, std::uint32_t schemaVersion, PlayerSaveData& out,
                     std::string* err) {
    octarine::BinaryReader r(bytes);
    if (!r.ReadString(out.heroName, 4096) || !r.ReadVec2(out.position) ||
        !r.ReadVector(out.inventory, [](octarine::BinaryReader& br, std::string& s) {
          return br.ReadString(s, 1024);
        })) {
      if (err != nullptr) *err = "truncated PlayerSaveData";
      return false;
    }
    // Migrate v1 saves cleanly using OCSV's header schemaVersion
    if (schemaVersion <= 1U) {
      out.stamina = 100U;
    } else if (!r.ReadU32(out.stamina)) {
      if (err != nullptr) *err = "missing stamina field";
      return false;
    }
    return r.AtEnd();
  }
};
```

### Step 3: Save, Peek, List, & Load in C++

```cpp
// Inside an ECS system or game service:
const auto* store = registry.Get<EngineContext>().saveStore;

// 1. Write typed payload + lightweight metadata (auto-fills schema_version = 2)
const auto writeRes = store->WriteSaveTyped("slots/slot_1.csav", playerData, slotMeta);
if (!writeRes) {
  Logger::Error("Save failed: " + writeRes.errorMessage);
}

// 2. Populate slot-picker UI from prefix metadata without decompressing full saves
for (const auto& entry : store->ListSaves("slots", {
         .peekMeta = true,
         .sortOrder = octarine::SaveSortOrder::TimestampDesc,
         .extensions = {".csav"},
     })) {
  if (entry.valid) {
    const auto meta = store->PeekSaveMetaTyped<PlayerSlotMeta>(entry.path);
    // Render meta.meta->zoneName, entry.timestampUtc, etc.
  }
}

// 3. Load typed payload + metadata (decode errors trigger .bak fallback & selective quarantine)
const auto loaded = store->ReadSaveTyped<PlayerSaveData, PlayerSlotMeta>(
    "slots/slot_1.csav", {.quarantineOnCorrupt = true});
if (loaded) {
  if (loaded.recoveredFromBackup) {
    Logger::Warn("Recovered slot from backup: " + loaded.loadedPath);
  }
  // Use loaded.payload and *loaded.meta
}
```

### Advanced C++ Codecs & Hybrid C++/Lua Interop

- **Explicit Stateful Codecs (`SaveCodec<C, T>`):** Pass any object with `Encode(const T&, std::string&, std::string*)` and `Decode(std::string_view, std::uint32_t, T&, std::string*)` to `WriteSaveWithCodec`, `ReadSaveWithCodec`, and `PeekSaveMetaWithCodec`.
- **Byte-Level / Callback API:** Use `SaveStore::WriteSave`, `ReadSave`, `ReadSaveWithDecoder`, `PeekSaveMeta`, `ListSaves`, `CopySave`, `RemoveSave`, and raw sandboxed helpers (`WriteRaw`, `ReadRaw`, `Exists`, `RemoveRaw`, `ListEntries`). Setting `SaveReadOptions::allowRawFallback = true` (when `requireSignature = false`) enables custom legacy/non-OCSV byte formats.
- **Hybrid C++/Lua Saves (`LuaTableSaveCodec`):** Include `"Lua/LuaTableSaveCodec.h"` (in `octarine_lua`) to read or write canonical Lua-table `.sav` files from C++ via `store->WriteSaveWithCodec` / `ReadSaveWithCodec` with full compatibility with Lua's `storage.write_save` / `read_save`.

---

## 3. Quick-Start Walkthrough in Lua (`storage.*`)

```lua
-- 1. Save a slot with schema version, rolling backups, and lightweight UI metadata
local ok, err = storage.write_save("slots/slot_1.sav", {
    player = { hp = 85, level = 7, pos = { x = 412, y = 188 } },
    inventory = { "lantern", "compass" },
    gold = 1250,
}, {
    compress = true,         -- default: inherits SaveStoreDefaults (true)
    sign = true,             -- default: inherits SaveStoreDefaults (true)
    backup = true,           -- default: inherits SaveStoreDefaults (true)
    max_backups = 3,         -- default: inherits SaveStoreDefaults (1 -> .bak, >1 -> .bak1..bakN)
    schema_version = 2,      -- game-defined schema version (uint32)
    meta = {
        slot_name = "Act II - Dockyard",
        level = 7,
        gold = 1250,
    },
})
if not ok then
    log_e("Save failed: " .. tostring(err))
end

-- 2. Populate a save-slot picker without decompressing full payloads
local slots = storage.list_saves("slots", {
    peek_meta = true,
    sort_by = "timestamp_desc",
})
for _, entry in ipairs(slots) do
    if entry.valid and entry.meta then
        log_i(entry.name .. ": " .. tostring(entry.meta.slot_name))
    end
end

-- 3. Load a save with automatic backup fallback and quarantine of corrupt files
local data, info = storage.read_save("slots/slot_1.sav", {
    use_backup = true,
    quarantine_on_corrupt = true,
})
if not data then
    log_e("Load failed (" .. info.code .. "): " .. info.message)
else
    if info.recovered_from_backup then
        log_w("Recovered slot from backup (" .. tostring(info.loaded_path) .. ")")
    end
    if info.schema_version < 2 then
        -- Run your game's schema migration here
    end
end
```

---

## 4. Lua API Reference (`storage.*`)

All paths are relative to the per-game save root (`SDL_GetPrefPath` / `OCTARINE_SAVE_PATH`). Absolute paths, `..` directory traversal, and embedded NUL bytes are rejected.

### High-Level Save APIs

| Function | Return Value | Description |
|---|---|---|
| `storage.write_save(rel_path, data, opts?)` | `boolean, string?` | Serializes `data` (and optional `opts.meta`), packs into `OCSV v1`, and writes atomically with backup rotation. |
| `storage.read_save(rel_path, opts?)` | `table?, table` | Loads and verifies an `OCSV v1` save (falling back to `.bak`/`.bak1..bakN` when enabled). Returns `(data, info)` on success or `(nil, err)` on failure. |
| `storage.peek_save_meta(rel_path, opts?)` | `table?, table` | Reads only the 56-byte header and metadata prefix (plus total file size check) without reading or decompressing the payload. |
| `storage.list_saves(dir_rel?, opts?)` | `table[]` | Lists `.sav` save files in `dir_rel` (default: save root), skipping `.corrupt.*` and backup sidecars. |
| `storage.copy_save(src_rel, dst_rel)` | `boolean, string?` | Copies a save file (up to 64 MiB) atomically into `dst_rel` with backup rotation on overwritten destinations. |
| `storage.remove_save(rel_path)` | `boolean` | Removes the primary save, `.tmp` staging files, and all `.bak` / `.bakN` sidecars while preserving `.corrupt.*` evidence. |

### `storage.write_save` Options (`opts`)

Omitted fields inherit `registry.Get<octarine::SaveStore>().Defaults()`.

| Key | Type | Default | Description |
|---|---|---|---|
| `compress` | `boolean` | `true` | Compress payload with zlib (level 6). |
| `sign` | `boolean` | `true` | Append a 16-byte keyed MAC128 trailer over header + meta + payload. |
| `backup` | `boolean` | `true` | Rotate the previous save into a backup sidecar before overwriting. |
| `max_backups` | `integer` | `1` | Backup count clamped to `0..64` (`1` uses `.bak`; `2..64` uses `.bak1..bakN`). Ignored when `backup = false`. |
| `schema_version` | `integer` | `0` | Game-defined schema version (`uint32`) stored in the header for migrations. |
| `timestamp_utc` | `integer` | current UTC | Explicit Unix timestamp in seconds (useful for deterministic tests). |
| `key` | `string` | store/package key | Custom signing key seed (expanded via `DeriveKey256`). Defaults to `SaveStoreDefaults::key` or `OCTARINE_PACKAGE_KEY`. |
| `meta` | `table` | `nil` | Optional lightweight Lua table stored uncompressed right after the header for fast slot previews. |

### `storage.read_save` Options (`opts`)

| Key | Type | Default | Description |
|---|---|---|---|
| `use_backup` | `boolean` | `true` | Try `.bak` and `.bak1..bakN` (newest first) if the primary file is missing or fails validation. |
| `require_signature` | `boolean` | `false` | Reject unsigned envelopes (`tampered`). Inherits `SaveStoreDefaults::requireSignature` when omitted. |
| `key` | `string` | store/package key | Custom verification key seed matching `write_save`. |
| `max_bytes` | `integer` | `33554432` (32 MiB) | Maximum uncompressed payload bytes allowed (clamped to `1..256 MiB`); propagated to both `SaveEnvelope::Unpack` and `Deserialize`. |
| `min_schema_version` | `integer` | `nil` | Minimum `schema_version` accepted (`UnsupportedVersion` if lower; inherits `SaveStoreDefaults::minSchemaVersion` when omitted). |
| `max_schema_version` | `integer` | `nil` | Maximum `schema_version` accepted (`UnsupportedVersion` if higher; inherits `SaveStoreDefaults::maxSchemaVersion` when omitted). |
| `allow_backup_on_unsupported_version` | `boolean` | `false` | Allow falling back to `.bak`/`.bak1..N` if the primary save fails with `unsupported_version` (default `false` prevents silently rolling back newer saves). |
| `quarantine_on_corrupt` | `boolean` | `false` | When all candidates fail, move candidates that failed with corruption/format errors (or `tampered` when no custom `key` override was supplied) to `<path>.corrupt.<timestamp>`. |
| `quiet` | `boolean` | `false` | Log failures at `Warn` level instead of `Error` (useful for expected-failure probes or tests). |

**Success `info` table:** `ok = true`, `path`, `loaded_path`, `schema_version`, `envelope_version`, `timestamp_utc`, `compressed`, `signed`, `recovered_from_backup`, optional `meta`, and (when recovered from backup) `primary_error` / `primary_error_message`.

**Failure `err` table:** `ok = false`, `code`, `message`, `path`, optional `attempted` (array of `{ path, code, message }`), and optional `quarantined` (array of relative paths moved to `.corrupt.*`).

**Error `code` values (`octarine::SaveErrorCode`):**
- `not_found`: neither primary nor any backup exists.
- `invalid_path`: path failed sandbox validation.
- `invalid_format`: missing/invalid `OCSV` magic or file shorter than 72 bytes.
- `unsupported_version`: unknown envelope version, unsupported flags (including reserved encrypted flag), or `schema_version` outside `[min_schema_version, max_schema_version]`. Primary `unsupported_version` stops backup fallback unless `allow_backup_on_unsupported_version` is enabled, and never quarantines.
- `tampered`: keyed MAC128 verification failed (wrong key or modified bytes) or unsigned file rejected under `require_signature = true`.
- `corrupt`: file size mismatch, CRC32 mismatch, or malformed serialized payload.
- `decompression_failed`: corrupt zlib stream, trailing bytes after zlib stream, or decompressed size mismatch (zip-bomb guard).
- `too_large`: file, metadata, or uncompressed payload exceeds configured limits.
- `timeout`: `storage.read_table` VM fallback exceeded the 2M instruction limit.
- `io_error`: filesystem stat/open/read error or target is a directory.

### `storage.peek_save_meta` & `storage.list_saves` Details

- `storage.peek_save_meta(rel_path, { max_meta_bytes = 16384 })`: validates `OCSV` magic, envelope version, metadata size limit, metadata CRC32, and total file size against the header (`56 + meta_size + compressed_size + 16`), then deserializes `meta`. Returns `(meta_table, info)` where `info` includes `ok`, `path`, `has_meta`, `schema_version`, `envelope_version`, `timestamp_utc`, `compressed`, `signed`, `uncompressed_size`, and `compressed_size`.
  > [!NOTE]
  > `peek_save_meta` intentionally reads only the file prefix for fast slot-list rendering and does **not** verify the trailing 16-byte MAC128 or payload CRC32. Always treat peeked metadata as display-only and rely on `storage.read_save` for full integrity verification.
- `storage.list_saves(dir_rel?, { peek_meta = false, sort_by = "name_asc" })`: `sort_by` accepts `"name_asc"` (default) or `"timestamp_desc"`. Each returned row contains `{ name, path, valid, size_bytes, timestamp_utc, schema_version, error?, meta? }`.

### Low-Level Helpers

| Function | Description |
|---|---|
| `storage.write(rel_path, contents) -> bool` | Atomic durable write of raw string bytes (`SaveStore::WriteRaw`). |
| `storage.read(rel_path) -> string?` | Read raw file bytes (`SaveStore::ReadRaw`), or `nil` if missing. |
| `storage.write_table(rel_path, tbl) -> bool` | Deterministically serialize a Lua table (`return { ... }`) and write atomically. |
| `storage.read_table(rel_path) -> table?` | Capped (`32 MiB`) load via zero-VM `Deserialize`, falling back to the hardened Lua sandbox for non-canonical hand-edited tables. |
| `storage.exists(rel_path) -> bool` | Check whether a sandboxed path exists. |
| `storage.remove(rel_path) -> bool` | Delete a single file (does not remove backups or sidecars). |
| `storage.list(rel_path?) -> string[]` | Sorted list of filenames under the save root or subdirectory. |

---

## 5. Binary Envelope Format (`OCSV v1`)

All multi-byte integers are little-endian. Minimum valid file size is `72` bytes (`56`-byte header + `16`-byte trailer). The envelope is completely format-neutral: payload and metadata blocks store arbitrary opaque bytes defined by the caller or codec.

```text
+-------------------------------------------------------------------+
| Header (56 bytes, little-endian)                                  |
+-------------------------------------------------------------------+
| Metadata block (meta_size bytes, uncompressed opaque/Lua bytes)   |
+-------------------------------------------------------------------+
| Payload block (compressed_size bytes, zlib level 6 or raw bytes)  |
+-------------------------------------------------------------------+
| Trailer (16 bytes: keyed MAC128 over bytes [0 .. end - 16], or 0) |
+-------------------------------------------------------------------+
```

### Header Layout (56 Bytes)

| Offset | Size | Field | Description |
|---:|---:|---|---|
| `0` | `4` | `magic` | ASCII `"OCSV"` (`0x4F 0x43 0x53 0x56`) |
| `4` | `2` | `envelope_version` | Format version (`1`) |
| `6` | `2` | `flags` | Bitmask: `0x0001` compressed, `0x0002` keyed MAC128, `0x0004` has_meta, `0x0008` encrypted (reserved, rejected in v1) |
| `8` | `4` | `schema_version` | Game-defined schema version (`uint32`) |
| `12` | `8` | `timestamp_utc` | UTC Unix epoch seconds (`uint64`) |
| `20` | `4` | `uncompressed_size` | Exact uncompressed payload byte count (`uint32`, default max `32 MiB`) |
| `24` | `4` | `compressed_size` | Stored payload byte count (`uint32`; equals `uncompressed_size` when uncompressed) |
| `28` | `4` | `meta_size` | Uncompressed metadata byte count (`uint32`, default max `16 KiB`) |
| `32` | `4` | `meta_crc32` | zlib CRC32 of metadata bytes (`0` when `meta_size == 0`) |
| `36` | `4` | `payload_crc32` | zlib CRC32 of stored payload bytes (`0` when `compressed_size == 0`) |
| `40` | `16` | `salt` | Per-save 16-byte random salt mixed into `ComputeKeyedMac128` (`0` when unsigned) |

---

## 6. Durability, Backups, Quarantine, & Deserialization Hardening

- **Atomic Writes & Parent-Dir `fsync`:** Every `SaveStore::WriteRaw`, `SaveStore::WriteSave`, and `SaveStore::CopySave` writes to `<path>.tmp`, flushes file bytes to OS storage (`fsync` on POSIX, `_commit` on Windows), closes the descriptor, atomically renames `<path>.tmp` into place, and runs a best-effort POSIX parent-directory `fsync` (also performed after quarantine and backup promotion).
- **Streamed Durable Backups & Copies:** `CopyFileAtomicWithBackup`, `RotateSingleBackup`, and `RotateMultiBackups` stream files in fixed `64 KiB` stack chunks instead of buffering entire saves in RAM. When `maxBackups > 1`, `RotateMultiBackups` stages and `fsync`s `<path>.bak1.tmp` **before** deleting `.bakN` or shifting `.bak1..bak(N-1)`. A disk-full or I/O failure leaves all existing backup generations intact. Switching between `maxBackups = 1` (`.bak`) and `maxBackups > 1` (`.bak1..bakN`) automatically migrates and prunes stale generations.
- **Selective Quarantine:** Setting `quarantineOnCorrupt = true` (`quarantine_on_corrupt = true`) moves candidates that failed with corruption/format errors (`Corrupt`, `InvalidFormat`, `DecompressionFailed`) or default-key `Tampered` errors (when no explicit per-call `key` override was passed) to `<path>.corrupt.<unix_ts>` (adding `.1`, `.2`, ... on same-second collisions). Saves failing under an explicit `key` override, `UnsupportedVersion` (newer build's save), `TooLarge`, or `IoError` are never quarantined.
- **Zero-VM Fast Path:** `lua_table_serializer::Deserialize` parses canonical Lua table saves directly through the Lua C API with zero bytecode compilation, enforcing `maxDepth = 64`, `maxNodes = 1,000,000`, and `maxBytes`.
- **Hardened Fallback Sandbox:** When `storage.read_table` (or `LuaTableSaveCodec` with `allowSandboxFallback = true`) encounters hand-edited non-canonical Lua, it loads strictly with `sol::load_mode::text`, binds a fresh empty environment, temporarily clears the global string metatable, and scopes a 64 MiB `lua_Alloc` ceiling and a 2,000,000-instruction `lua_sethook` timeout around protected compilation and execution.

---

## 7. Offline Save Inspection & Editing CLI (`scripts/save_tool.py`)

`scripts/save_tool.py` is a zero-dependency Python 3 tool implementing the exact same `OCSV v1` envelope and ChaCha20/FNV-1a `ComputeKeyedMac128` as `octarine_core`. It uses `--key <seed>`, falling back to `OCTARINE_PACKAGE_KEY`, or the engine's dev default key.

```bash
# Inspect header fields, CRC/MAC status, and embedded metadata (auto-handles raw binary meta)
python3 scripts/save_tool.py inspect path/to/slot_1.sav --key "$OCTARINE_PACKAGE_KEY"

# Strictly verify MAC128, CRCs, zlib stream, and Lua table syntax (CI / QA)
python3 scripts/save_tool.py verify path/to/slot_1.sav --require-signed --key "$OCTARINE_PACKAGE_KEY"

# Strictly verify an OCSV envelope wrapping a custom C++/binary payload (skips Lua syntax check)
python3 scripts/save_tool.py verify path/to/slot_1.csav --raw --require-signed --key "$OCTARINE_PACKAGE_KEY"

# Pack a custom binary/raw file and optional raw metadata file into a signed OCSV file
python3 scripts/save_tool.py pack player.bin -o slot_1.csav --format raw --meta-file meta.bin --schema-version 2

# Unpack lossless raw payload bytes (Lua table or raw binary) to stdout or -o file
python3 scripts/save_tool.py unpack path/to/slot_1.sav -o slot_1.lua

# Convert Lua-table payload to formatted JSON
python3 scripts/save_tool.py to-json path/to/slot_1.sav -o slot_1.json

# Read or patch a dotted key path inside a Lua-table save and re-sign
python3 scripts/save_tool.py get path/to/slot_1.sav player.hp
python3 scripts/save_tool.py set path/to/slot_1.sav gold 9999 --key "$OCTARINE_PACKAGE_KEY"

# Pack a .lua or .json file into a signed OCSV .sav file
python3 scripts/save_tool.py pack slot_1.json -o slot_1.sav \
  --schema-version 2 \
  --meta-json '{"slot_name":"Act II","gold":9999}' \
  --key "$OCTARINE_PACKAGE_KEY"
```

---

## 8. C++ API Surface & Unit Tests

- [`src/General/SaveStore.h`](../src/General/SaveStore.h) (`octarine_core`): `octarine::SaveStore`, `SaveStoreDefaults`, `SaveSerializer<T>`, `SaveCodec`, `SaveErrorCode`, and typed/raw save methods.
- [`src/General/BinaryArchive.h`](../src/General/BinaryArchive.h) (`octarine_core`): `octarine::BinaryWriter` and `octarine::BinaryReader` (LE scalars, IEEE-754 floats, `glm::vec2/3/4`, bounded strings/vectors).
- [`src/General/SaveEnvelope.h`](../src/General/SaveEnvelope.h) (`octarine_core`): `octarine::SaveEnvelope::Pack`, `Unpack`, `PeekMeta`.
- [`src/General/FileSandbox.h`](../src/General/FileSandbox.h) (`octarine_core`): `file_sandbox::Resolve`, `WriteFileAtomic`, `WriteFileAtomicWithBackup`, `CopyFileAtomicWithBackup`, `GetBackupPaths`, `QuarantineCorruptFile`, `RemoveWithSidecars`.
- [`src/Lua/LuaTableSaveCodec.h`](../src/Lua/LuaTableSaveCodec.h) & [`src/Lua/LuaTableSerializer.h`](../src/Lua/LuaTableSerializer.h) (`octarine_lua`): `octarine::LuaTableSaveCodec`, `lua_table_serializer::Serialize`, `Deserialize`.

Unit tests: [`tests/SaveStoreTest.cpp`](../tests/SaveStoreTest.cpp), [`tests/SaveEnvelopeTest.cpp`](../tests/SaveEnvelopeTest.cpp), [`tests/FileSandboxTest.cpp`](../tests/FileSandboxTest.cpp), [`tests/LuaTableSerializerTest.cpp`](../tests/LuaTableSerializerTest.cpp), and [`tests/LuaModulesTest.cpp`](../tests/LuaModulesTest.cpp).

---

## 9. Related Documentation

- [`docs/lua-scripting.md`](lua-scripting.md): Full Lua 5.5 scripting reference (`storage.*` and `settings.*`).
- [`docs/security.md`](security.md): Package encryption (`OCPK`), `OCTARINE_PACKAGE_KEY`, and save/runtime hardening.
- [`docs/dev-tools.md`](dev-tools.md): Developer workflow, overlays, and offline tooling.
- [`docs/making-games.md`](making-games.md): Native C++ game modules (`OCTARINE_GAME_MODULE_DIR`) and `EngineContext`.
