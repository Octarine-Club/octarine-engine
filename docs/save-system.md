# Save System (`storage.*`, `OCSV v1`, & `save_tool.py`)

Octarine Engine provides a crash-safe, tamper-detecting binary save system (`OCSV v1`) backed by durable atomic file writes, rolling multi-generation backups, selective corrupt-file quarantine, a zero-VM canonical Lua table deserializer, and a zero-dependency offline CLI (`scripts/save_tool.py`).

---

## 1. Architecture Overview

Save persistence spans four components across `octarine_core` and `octarine_lua`:

1. **Binary Save Envelope ([`SaveEnvelope`](../src/General/SaveEnvelope.h)):** Wraps serialized Lua payload and optional uncompressed metadata in a 56-byte little-endian `OCSV v1` header, zlib-compressed payload, dual CRC32 checksums, and a 16-byte keyed MAC128 trailer (`ComputeKeyedMac128` using `OCTARINE_PACKAGE_KEY` or a per-call key).
2. **Durable Sandboxed I/O ([`file_sandbox`](../src/General/FileSandbox.h)):** Resolves paths strictly beneath the per-game save root (`SDL_GetPrefPath`, overridable via `OCTARINE_SAVE_PATH`), writes via sibling `.tmp` + OS durability flush (`fsync` / `_commit`) + atomic rename, rotates single (`.bak`) or multi-generation (`.bak1..bakN`) backups without evicting old generations before the new copy is durable, and quarantines unreadable files to `.corrupt.<timestamp>`.
3. **Zero-VM Pure-Data Deserializer ([`lua_table_serializer`](../src/Lua/LuaTableSerializer.h)):** Parses canonical `LuaTableSerializer` output directly into a `sol::table` via recursive descent without compiling or executing any Lua bytecode. The hardened VM fallback used by `storage.read_table` enforces text-only loading, an empty environment, suppressed string metatables, a 64 MiB allocator cap, and a 2M instruction limit.
4. **Lua API ([`StorageModuleLuaBinding`](../src/Lua/Modules/StorageModuleLuaBinding.cpp)) & CLI ([`scripts/save_tool.py`](../scripts/save_tool.py)):** Exposes `storage.write_save`, `storage.read_save`, `storage.peek_save_meta`, `storage.list_saves`, `storage.copy_save`, and `storage.remove_save` to Lua, plus offline inspection/editing tools for developers.

---

## 2. Quick-Start Walkthrough in Lua

```lua
-- 1. Save a slot with schema version, rolling backups, and lightweight UI metadata
local ok, err = storage.write_save("slots/slot_1.sav", {
    player = { hp = 85, level = 7, pos = { x = 412, y = 188 } },
    inventory = { "lantern", "compass" },
    gold = 1250,
}, {
    compress = true,         -- default: true (zlib level 6)
    sign = true,             -- default: true (keyed MAC128)
    backup = true,           -- default: true
    max_backups = 3,         -- default: 1 (1 -> .bak, >1 -> .bak1..bakN)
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

## 3. Lua API Reference (`storage.*`)

All paths are relative to the per-game save root (`SDL_GetPrefPath` / `OCTARINE_SAVE_PATH`). Absolute paths, `..` directory traversal, and embedded NUL bytes are rejected.

### High-Level Save APIs

| Function | Return Value | Description |
|---|---|---|
| `storage.write_save(rel_path, data, opts?)` | `boolean, string?` | Serializes `data` (and optional `opts.meta`), packs into `OCSV v1`, and writes atomically with backup rotation. |
| `storage.read_save(rel_path, opts?)` | `table?, table` | Loads and verifies an `OCSV v1` save (falling back to `.bak`/`.bak1..bakN` when enabled). Returns `(data, info)` on success or `(nil, err)` on failure. |
| `storage.peek_save_meta(rel_path, opts?)` | `table?, table` | Reads only the 56-byte header and metadata prefix (plus total file size check) without reading or decompressing the payload. |
| `storage.list_saves(dir_rel?, opts?)` | `table[]` | Lists `.sav` save files in `dir_rel` (default: save root), skipping `.corrupt.*` and backup sidecars. |
| `storage.copy_save(src_rel, dst_rel)` | `boolean, string?` | Copies a save file (up to 64 MiB) atomically into `dst_rel` with a single backup of any overwritten destination. |
| `storage.remove_save(rel_path)` | `boolean` | Removes the primary save, `.tmp` staging files, and all `.bak` / `.bakN` sidecars while preserving `.corrupt.*` evidence. |

### `storage.write_save` Options (`opts`)

| Key | Type | Default | Description |
|---|---|---|---|
| `compress` | `boolean` | `true` | Compress payload with zlib (level 6). |
| `sign` | `boolean` | `true` | Append a 16-byte keyed MAC128 trailer over header + meta + payload. |
| `backup` | `boolean` | `true` | Rotate the previous save into a backup sidecar before overwriting. |
| `max_backups` | `integer` | `1` | Backup count clamped to `0..64` (`1` uses `.bak`; `2..64` uses `.bak1..bakN`). Ignored when `backup = false`. |
| `schema_version` | `integer` | `0` | Game-defined schema version (`uint32`) stored in the header for migrations. |
| `timestamp_utc` | `integer` | current UTC | Explicit Unix timestamp in seconds (useful for deterministic tests). |
| `key` | `string` | active package key | Custom signing key seed (expanded via `DeriveKey256`). Defaults to `OCTARINE_PACKAGE_KEY`. |
| `meta` | `table` | `nil` | Optional lightweight Lua table stored uncompressed right after the header for fast slot previews. |

### `storage.read_save` Options (`opts`)

| Key | Type | Default | Description |
|---|---|---|---|
| `use_backup` | `boolean` | `true` | Try `.bak` and `.bak1..bakN` (newest first) if the primary file is missing or fails validation. |
| `require_signature` | `boolean` | `false` | Reject unsigned envelopes (`tampered`). |
| `key` | `string` | active package key | Custom verification key seed matching `write_save`. |
| `max_bytes` | `integer` | `33554432` (32 MiB) | Maximum uncompressed payload bytes allowed (clamped to `1..256 MiB`); propagated to both `SaveEnvelope::Unpack` and `Deserialize`. |
| `quarantine_on_corrupt` | `boolean` | `false` | When all candidates fail, move candidates that failed with corruption/format errors (or `tampered` when no custom `key` was supplied) to `<path>.corrupt.<timestamp>`. |
| `quiet` | `boolean` | `false` | Log failures at `Warn` level instead of `Error` (useful for expected-failure probes or tests). |

**Success `info` table:** `ok = true`, `path`, `loaded_path`, `schema_version`, `envelope_version`, `timestamp_utc`, `compressed`, `signed`, `recovered_from_backup`, optional `meta`, and (when recovered from backup) `primary_error` / `primary_error_message`.

**Failure `err` table:** `ok = false`, `code`, `message`, `path`, optional `attempted` (array of `{ path, code, message }`), and optional `quarantined` (array of relative paths moved to `.corrupt.*`).

**Error `code` values:**
- `not_found`: neither primary nor any backup exists.
- `invalid_path`: path failed sandbox validation.
- `invalid_format`: missing/invalid `OCSV` magic or file shorter than 72 bytes.
- `unsupported_version`: unknown envelope version or unsupported flags (including reserved encrypted flag).
- `tampered`: keyed MAC128 verification failed (wrong key or modified bytes) or unsigned file rejected under `require_signature = true`.
- `corrupt`: file size mismatch, CRC32 mismatch, or malformed serialized Lua payload.
- `decompression_failed`: corrupt zlib stream, trailing bytes after zlib stream, or decompressed size mismatch (zip-bomb guard).
- `too_large`: file, metadata, or uncompressed payload exceeds configured limits.
- `timeout`: `storage.read_table` VM fallback exceeded the 2M instruction limit.
- `io_error`: filesystem stat/open/read error or target is a directory.

### `storage.peek_save_meta` & `storage.list_saves` Details

- `storage.peek_save_meta(rel_path, { max_meta_bytes = 16384 })`: validates `OCSV` magic, envelope version, metadata size limit, metadata CRC32, and total file size against the header (`56 + meta_size + compressed_size + 16`), then deserializes `meta`. Returns `(meta_table, info)` where `info` includes `ok`, `path`, `has_meta`, `schema_version`, `envelope_version`, `timestamp_utc`, `compressed`, `signed`, `uncompressed_size`, and `compressed_size`.
  > [!NOTE]
  > `peek_save_meta` intentionally reads only the file prefix for fast slot-list rendering and does **not** verify the trailing 16-byte MAC128 or payload CRC32. Always treat peeked metadata as display-only and rely on `storage.read_save` for full integrity verification.
- `storage.list_saves(dir_rel?, { peek_meta = false, sort_by = "name_asc" })`: `sort_by` accepts `"name_asc"` (default) or `"timestamp_desc"`. Each returned row contains `{ name, path, valid, size_bytes, timestamp_utc, schema_version, error?, meta? }`.

### Low-Level & Legacy Helpers

| Function | Description |
|---|---|
| `storage.write(rel_path, contents) -> bool` | Atomic durable write of raw string bytes (`WriteFileAtomic`). |
| `storage.read(rel_path) -> string?` | Read raw file bytes, or `nil` if missing. |
| `storage.write_table(rel_path, tbl) -> bool` | Deterministically serialize a Lua table (`return { ... }`) and write atomically. |
| `storage.read_table(rel_path) -> table?` | Capped (`32 MiB`) load via zero-VM `Deserialize`, falling back to the hardened Lua sandbox for non-canonical hand-edited tables. |
| `storage.exists(rel_path) -> bool` | Check whether a sandboxed path exists. |
| `storage.remove(rel_path) -> bool` | Delete a single file (does not remove backups or sidecars). |
| `storage.list(rel_path?) -> string[]` | Sorted list of filenames under the save root or subdirectory. |

---

## 4. Binary Envelope Format (`OCSV v1`)

All multi-byte integers are little-endian. Minimum valid file size is `72` bytes (`56`-byte header + `16`-byte trailer).

```text
+-------------------------------------------------------------------+
| Header (56 bytes, little-endian)                                  |
+-------------------------------------------------------------------+
| Metadata block (meta_size bytes, uncompressed canonical Lua)      |
+-------------------------------------------------------------------+
| Payload block (compressed_size bytes, zlib level 6 or raw Lua)    |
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

## 5. Durability, Backups, Quarantine, & Deserialization Hardening

- **Atomic Writes:** Every `storage.write`, `storage.write_table`, `storage.write_save`, and `storage.copy_save` writes to `<path>.tmp`, flushes to OS storage (`fsync` on POSIX, `_commit` on Windows), closes the file descriptor, and atomically renames `<path>.tmp` into place.
- **Non-Destructive Backup Rotation:** When `max_backups > 1`, `RotateMultiBackups` copies and fsyncs the current save to `<path>.bak1.tmp` **before** deleting `.bakN` or shifting `.bak1..bak(N-1)`. A disk-full or I/O failure leaves all existing backup generations intact. Switching between `max_backups = 1` (`.bak`) and `max_backups > 1` (`.bak1..bakN`) automatically migrates and prunes stale generations.
- **Selective Quarantine:** Setting `quarantine_on_corrupt = true` on `storage.read_save` moves candidates that failed with corruption/format errors (`corrupt`, `invalid_format`, `decompression_failed`) or built-in-key `tampered` errors (when no explicit `key` option was passed) to `<path>.corrupt.<unix_ts>` (adding `.1`, `.2`, ... on same-second collisions). Saves failing under an explicit `key` override, `unsupported_version` (newer build's save), `too_large`, or `io_error` are never quarantined.
- **Zero-VM Fast Path:** `lua_table_serializer::Deserialize` parses `LuaTableSerializer`'s canonical grammar (`return { [key] = val, ... }`, strings with `\xNN`/`\ddd`/standard escapes, 64-bit integers, IEEE-754 floats including `1/0`, `-1/0`, `0/0`, booleans, nested tables) directly through the Lua C API with zero bytecode compilation, enforcing `maxDepth = 64`, `maxNodes = 1,000,000`, and `maxBytes`.
- **Hardened Fallback Sandbox:** When `storage.read_table` encounters hand-edited non-canonical Lua (such as expressions or positional elements), it loads strictly with `sol::load_mode::text` (blocking binary bytecode), binds a fresh empty environment, temporarily clears the global string metatable (blocking `("a"):rep(1e9)`), and scopes a 64 MiB `lua_Alloc` ceiling and a 2,000,000-instruction `lua_sethook` timeout around protected compilation and execution.

---

## 6. Offline Save Inspection & Editing CLI (`scripts/save_tool.py`)

`scripts/save_tool.py` is a zero-dependency Python 3 tool implementing the exact same `OCSV v1` envelope, ChaCha20/FNV-1a `ComputeKeyedMac128`, and canonical Lua table serializer as the C++ engine. It uses `--key <seed>`, falling back to `OCTARINE_PACKAGE_KEY`, or the engine's dev default key.

```bash
# Inspect header fields, CRC/MAC status, and embedded metadata
python3 scripts/save_tool.py inspect path/to/slot_1.sav --key "$OCTARINE_PACKAGE_KEY"

# Strictly verify MAC128, CRCs, zlib stream, and Lua table syntax (CI / QA)
python3 scripts/save_tool.py verify path/to/slot_1.sav --require-signed --key "$OCTARINE_PACKAGE_KEY"

# Unpack lossless canonical Lua source (to stdout or -o file.lua)
python3 scripts/save_tool.py unpack path/to/slot_1.sav -o slot_1.lua

# Convert payload to formatted JSON
python3 scripts/save_tool.py to-json path/to/slot_1.sav -o slot_1.json

# Read a single dotted key path as JSON (supports string and integer table keys)
python3 scripts/save_tool.py get path/to/slot_1.sav player.hp

# Patch a key in-place (or to -o out.sav) and re-sign; syncs matching top-level meta key
python3 scripts/save_tool.py set path/to/slot_1.sav gold 9999 --key "$OCTARINE_PACKAGE_KEY"

# Pack a .lua or .json file into a signed OCSV .sav file
python3 scripts/save_tool.py pack slot_1.json -o slot_1.sav \
  --schema-version 2 \
  --meta-json '{"slot_name":"Act II","gold":9999}' \
  --key "$OCTARINE_PACKAGE_KEY"
```

---

## 7. C++ API Surface (`octarine_core` & `octarine_lua`)

Native game modules (`OCTARINE_GAME_MODULE_DIR`) can call the underlying C++ utilities directly:

- [`src/General/SaveEnvelope.h`](../src/General/SaveEnvelope.h) (`octarine_core`): `octarine::SaveEnvelope::Pack`, `Unpack`, `PeekMeta`, and `SaveEnvelopeErrorToString`.
- [`src/General/FileSandbox.h`](../src/General/FileSandbox.h) (`octarine_core`): `file_sandbox::Resolve`, `WriteFileAtomic`, `WriteFileAtomicWithBackup`, `GetBackupPaths`, `QuarantineCorruptFile`, and `RemoveWithSidecars`.
- [`src/Lua/LuaTableSerializer.h`](../src/Lua/LuaTableSerializer.h) (`octarine_lua`): `lua_table_serializer::Serialize` and `Deserialize` (`DeserializeLimits`).

Unit test coverage lives in [`tests/SaveEnvelopeTest.cpp`](../tests/SaveEnvelopeTest.cpp), [`tests/FileSandboxTest.cpp`](../tests/FileSandboxTest.cpp), [`tests/LuaTableSerializerTest.cpp`](../tests/LuaTableSerializerTest.cpp), and [`tests/LuaModulesTest.cpp`](../tests/LuaModulesTest.cpp).

---

## 8. Related Documentation

- [`docs/lua-scripting.md`](lua-scripting.md): Full Lua 5.5 scripting reference (`storage.*` and `settings.*`).
- [`docs/security.md`](security.md): Package encryption (`OCPK`), `OCTARINE_PACKAGE_KEY`, and save/runtime hardening.
- [`docs/dev-tools.md`](dev-tools.md): Developer workflow, overlays, and offline tooling.
