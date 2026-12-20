#!/usr/bin/env python3
"""Zero-dependency CLI tool for inspecting, verifying, unpacking, packing, and editing Octarine OCSV (.sav) files."""

from __future__ import annotations

import argparse
from datetime import datetime, timezone
import hmac
import json
import math
import os
from pathlib import Path
import secrets
import struct
import sys
import zlib
from typing import Any

MAGIC = b"OCSV"
ENVELOPE_VERSION = 1
HEADER_STRUCT = struct.Struct("<4sHHIQ5I16s")
HEADER_SIZE = 56
TRAILER_SIZE = 16
MIN_FILE_SIZE = HEADER_SIZE + TRAILER_SIZE

FLAG_COMPRESSED = 0x0001
FLAG_KEYED_MAC = 0x0002
FLAG_HAS_META = 0x0004
FLAG_ENCRYPTED = 0x0008
KNOWN_FLAGS_MASK = 0x000F

DEFAULT_MAX_PAYLOAD_BYTES = 32 * 1024 * 1024
DEFAULT_MAX_META_BYTES = 16 * 1024

MASK64 = 0xFFFFFFFFFFFFFFFF
MASK32 = 0xFFFFFFFF
FNV1A_OFFSET_BASIS_64 = 0xCBF29CE484222325
FNV1A_PRIME_64 = 0x100000001B3


def fnv1a64(data: bytes, basis: int = FNV1A_OFFSET_BASIS_64) -> int:
    h = basis & MASK64
    for b in data:
        h ^= b
        h = (h * FNV1A_PRIME_64) & MASK64
    return h


def _rotl32(v: int, bits: int) -> int:
    return ((v << bits) | (v >> (32 - bits))) & MASK32


def _quarter_round(x: list[int], a: int, b: int, c: int, d: int) -> None:
    x[a] = (x[a] + x[b]) & MASK32
    x[d] = _rotl32(x[d] ^ x[a], 16)
    x[c] = (x[c] + x[d]) & MASK32
    x[b] = _rotl32(x[b] ^ x[c], 12)
    x[a] = (x[a] + x[b]) & MASK32
    x[d] = _rotl32(x[d] ^ x[a], 8)
    x[c] = (x[c] + x[d]) & MASK32
    x[b] = _rotl32(x[b] ^ x[c], 7)


def _chacha20_block(key_words: tuple[int, ...], nonce_words: tuple[int, ...], counter: int) -> bytes:
    state = [
        0x61707865,
        0x3320646E,
        0x79622D32,
        0x6B206574,
        *key_words,
        counter & MASK32,
        *nonce_words,
    ]
    w = list(state)
    for _ in range(10):
        _quarter_round(w, 0, 4, 8, 12)
        _quarter_round(w, 1, 5, 9, 13)
        _quarter_round(w, 2, 6, 10, 14)
        _quarter_round(w, 3, 7, 11, 15)
        _quarter_round(w, 0, 5, 10, 15)
        _quarter_round(w, 1, 6, 11, 12)
        _quarter_round(w, 2, 7, 8, 13)
        _quarter_round(w, 3, 4, 9, 14)
    words = [(w[i] + state[i]) & MASK32 for i in range(16)]
    return struct.pack("<16I", *words)


def chacha20_crypt(key: bytes, nonce: bytes, initial_counter: int, data: bytes, byte_offset: int = 0) -> bytes:
    key_words = struct.unpack("<8I", key)
    nonce_words = struct.unpack("<3I", nonce)
    block_idx = byte_offset // 64
    block_off = byte_offset % 64
    out = bytearray(len(data))
    pos = 0
    while pos < len(data):
        block = _chacha20_block(key_words, nonce_words, (initial_counter + block_idx) & MASK32)
        take = min(len(data) - pos, 64 - block_off)
        for i in range(take):
            out[pos + i] = data[pos + i] ^ block[block_off + i]
        pos += take
        block_off = 0
        block_idx += 1
    return bytes(out)


def derive_key256(seed: str) -> bytes:
    seed_bytes = b"OctarineEngine::DefaultPackageSecretSalt" if seed == "" else seed.encode("utf-8")
    h1 = fnv1a64(seed_bytes, 0xCBF29CE484222325)
    h2 = fnv1a64(seed_bytes, 0x811C9DC5)
    h3 = fnv1a64(seed_bytes, h1 ^ 0xA5A5A5A5A5A5A5A5)
    h4 = fnv1a64(seed_bytes, h2 ^ 0x5A5A5A5A5A5A5A5A)
    key = struct.pack("<4Q", h1, h2, h3, h4)
    mix_nonce = bytes([0x4F, 0x63, 0x74, 0x61, 0x72, 0x69, 0x6E, 0x65, 0x50, 0x61, 0x6B, 0x32])
    return chacha20_crypt(key, mix_nonce, 0, key)


def compute_keyed_mac128(key: bytes, salt: bytes, data: bytes) -> bytes:
    k0, k1 = struct.unpack("<2Q", key[:16])
    s0, s1 = struct.unpack("<2Q", salt[:16])
    size = len(data)
    lane0 = fnv1a64(data, FNV1A_OFFSET_BASIS_64 ^ k0 ^ s0)
    lane1 = fnv1a64(data, ((FNV1A_OFFSET_BASIS_64 ^ k1 ^ s1) + size) & MASK64)
    mac = struct.pack("<2Q", lane0, lane1)
    fold = (lane1 ^ (lane1 >> 32)) & MASK32
    mac_nonce = struct.pack("<QI", lane0, fold)
    return chacha20_crypt(key, mac_nonce, 0x7FFFFFFF, mac)


class LuaBytes(bytes):
    """Preserves raw non-UTF-8 Lua string bytes while keeping UTF-8 decode support for JSON."""

    def to_text(self) -> str:
        return self.decode("utf-8", errors="replace")


class LuaBool:
    """Distinct wrapper for Lua boolean table keys so True/False never collide with 1/0 in Python dicts."""

    __slots__ = ("value",)

    def __init__(self, value: bool) -> None:
        self.value = bool(value)

    def __eq__(self, other: object) -> bool:
        return isinstance(other, LuaBool) and self.value == other.value

    def __hash__(self) -> int:
        return hash(("LuaBool", self.value))

    def __repr__(self) -> str:
        return f"LuaBool({self.value!r})"


class LuaTableParser:
    def __init__(self, text: str, *, max_depth: int = 64) -> None:
        self.src = text
        self.pos = 0
        self.length = len(text)
        self.max_depth = max_depth

    def _skip_ws_and_comments(self) -> None:
        while self.pos < self.length:
            ch = self.src[self.pos]
            if ch in (" ", "\t", "\r", "\n"):
                self.pos += 1
            elif self.src.startswith("--", self.pos):
                if self.src.startswith("--[[", self.pos):
                    end = self.src.find("]]", self.pos + 4)
                    self.pos = self.length if end < 0 else end + 2
                else:
                    end = self.src.find("\n", self.pos + 2)
                    self.pos = self.length if end < 0 else end + 1
            else:
                break

    def _peek(self) -> str:
        return self.src[self.pos] if self.pos < self.length else ""

    def _is_kw_ahead(self, kw: str) -> bool:
        n = len(kw)
        if not self.src.startswith(kw, self.pos):
            return False
        nxt_idx = self.pos + n
        return not (nxt_idx < self.length and (self.src[nxt_idx].isalnum() or self.src[nxt_idx] == "_"))

    def _match_kw(self, kw: str) -> bool:
        if not self._is_kw_ahead(kw):
            return False
        self.pos += len(kw)
        return True

    def _parse_string_bytes(self) -> str | LuaBytes:
        quote = self.src[self.pos]
        self.pos += 1
        buf = bytearray()
        simple = {
            "n": 10,
            "r": 13,
            "t": 9,
            "\\": 92,
            '"': 34,
            "'": 39,
            "a": 7,
            "b": 8,
            "f": 12,
            "v": 11,
        }
        while self.pos < self.length:
            ch = self.src[self.pos]
            self.pos += 1
            if ch == quote:
                raw = bytes(buf)
                try:
                    return raw.decode("utf-8")
                except UnicodeDecodeError:
                    return LuaBytes(raw)
            if ch == "\\":
                if self.pos >= self.length:
                    raise ValueError(f"Unterminated string escape at offset {self.pos}")
                esc = self.src[self.pos]
                self.pos += 1
                if esc in simple:
                    buf.append(simple[esc])
                elif esc == "x":
                    if self.pos + 2 > self.length:
                        raise ValueError(f"Invalid \\x escape at offset {self.pos}")
                    hx = self.src[self.pos : self.pos + 2]
                    if not all(c in "0123456789abcdefABCDEF" for c in hx):
                        raise ValueError(f"Invalid \\x escape '{hx}' at offset {self.pos}")
                    buf.append(int(hx, 16))
                    self.pos += 2
                elif esc.isdigit():
                    digits = esc
                    for _ in range(2):
                        if self.pos < self.length and self.src[self.pos].isdigit():
                            digits += self.src[self.pos]
                            self.pos += 1
                        else:
                            break
                    val = int(digits)
                    if val > 255:
                        raise ValueError(f"Decimal escape > 255 at offset {self.pos}")
                    buf.append(val)
                elif esc == "\n":
                    buf.append(10)
                elif esc == "\r":
                    if self._peek() == "\n":
                        self.pos += 1
                    buf.append(10)
                elif esc == "z":
                    while self.pos < self.length and self.src[self.pos] in (" ", "\t", "\r", "\n"):
                        self.pos += 1
                else:
                    raise ValueError(f"Unsupported string escape \\{esc} at offset {self.pos}")
            else:
                buf.extend(ch.encode("utf-8", errors="surrogateescape"))
        raise ValueError("Unterminated string literal")

    def _try_special_float(self) -> float | None:
        saved = self.pos
        neg = self._peek() == "-"
        if neg:
            self.pos += 1
        if self._peek() not in ("0", "1"):
            self.pos = saved
            return None
        numer = self._peek()
        self.pos += 1
        if neg and numer != "1":
            self.pos = saved
            return None
        while self.pos < self.length and self.src[self.pos] in (" ", "\t"):
            self.pos += 1
        if self._peek() != "/":
            self.pos = saved
            return None
        self.pos += 1
        while self.pos < self.length and self.src[self.pos] in (" ", "\t"):
            self.pos += 1
        if self._peek() != "0":
            self.pos = saved
            return None
        self.pos += 1
        nxt = self._peek()
        if nxt and (nxt.isalnum() or nxt in ("_", ".")):
            self.pos = saved
            return None
        if numer == "0":
            return float("nan")
        return float("-inf") if neg else float("inf")

    def _parse_number(self) -> int | float:
        spec = self._try_special_float()
        if spec is not None:
            return spec
        start = self.pos
        if self._peek() in ("+", "-"):
            self.pos += 1
        is_hex = self.src.startswith(("0x", "0X"), self.pos)
        if is_hex:
            self.pos += 2
            while self.pos < self.length and self.src[self.pos] in "0123456789abcdefABCDEF":
                self.pos += 1
            if self._peek() == ".":
                self.pos += 1
                while self.pos < self.length and self.src[self.pos] in "0123456789abcdefABCDEF":
                    self.pos += 1
            if self._peek() in ("p", "P"):
                self.pos += 1
                if self._peek() in ("+", "-"):
                    self.pos += 1
                while self.pos < self.length and self.src[self.pos].isdigit():
                    self.pos += 1
            token = self.src[start : self.pos]
            if "." in token or "p" in token.lower():
                return float.fromhex(token)
            return int(token, 16)

        while self.pos < self.length and self.src[self.pos].isdigit():
            self.pos += 1
        is_float = False
        if self._peek() == ".":
            is_float = True
            self.pos += 1
            while self.pos < self.length and self.src[self.pos].isdigit():
                self.pos += 1
        if self._peek() in ("e", "E"):
            is_float = True
            self.pos += 1
            if self._peek() in ("+", "-"):
                self.pos += 1
            while self.pos < self.length and self.src[self.pos].isdigit():
                self.pos += 1
        token = self.src[start : self.pos]
        if not token or token in ("+", "-", "."):
            raise ValueError(f"Invalid number literal at offset {start}")
        if is_float:
            return float(token)
        try:
            return int(token, 10)
        except ValueError:
            return float(token)

    def _parse_table(self, depth: int = 0) -> dict[Any, Any]:
        if depth > self.max_depth:
            raise ValueError(f"Table nesting exceeds {self.max_depth} levels")
        if self._peek() != "{":
            raise ValueError(f"Expected '{{' at offset {self.pos}")
        self.pos += 1
        tbl: dict[Any, Any] = {}
        next_array_idx = 1
        while True:
            self._skip_ws_and_comments()
            if self._peek() == "}":
                self.pos += 1
                return tbl
            if self.pos >= self.length:
                raise ValueError("Unterminated table literal")

            if self._peek() == "[":
                self.pos += 1
                self._skip_ws_and_comments()
                key = self._parse_value(depth + 1)
                if key is None:
                    raise ValueError("Table key cannot be nil")
                if not isinstance(key, (int, float, bool, str, LuaBytes)):
                    raise ValueError(f"Unsupported table key type: {type(key).__name__}")
                if isinstance(key, float) and math.isnan(key):
                    raise ValueError("Table key cannot be NaN")
                if isinstance(key, bool):
                    key = LuaBool(key)
                self._skip_ws_and_comments()
                if self._peek() != "]":
                    raise ValueError(f"Expected ']' at offset {self.pos}")
                self.pos += 1
                self._skip_ws_and_comments()
                if self._peek() != "=":
                    raise ValueError(f"Expected '=' at offset {self.pos}")
                self.pos += 1
                val = self._parse_value(depth + 1)
                if val is not None:
                    tbl[key] = val
            elif (self._peek().isalpha() or self._peek() == "_") and not (
                self._is_kw_ahead("true")
                or self._is_kw_ahead("false")
                or self._is_kw_ahead("nil")
            ):
                ident_start = self.pos
                while self.pos < self.length and (self.src[self.pos].isalnum() or self.src[self.pos] == "_"):
                    self.pos += 1
                key = self.src[ident_start : self.pos]
                self._skip_ws_and_comments()
                if self._peek() != "=":
                    raise ValueError(f"Unexpected bare identifier '{key}' at offset {ident_start}")
                self.pos += 1
                val = self._parse_value(depth + 1)
                if val is not None:
                    tbl[key] = val
            else:
                val = self._parse_value(depth + 1)
                if val is not None:
                    tbl[next_array_idx] = val
                next_array_idx += 1

            self._skip_ws_and_comments()
            if self._peek() in (",", ";"):
                self.pos += 1
            elif self._peek() != "}":
                raise ValueError(f"Expected ',' or '}}' at offset {self.pos}")

    def _parse_value(self, depth: int = 0) -> Any:
        self._skip_ws_and_comments()
        ch = self._peek()
        if ch == "{":
            return self._parse_table(depth)
        if ch in ('"', "'"):
            return self._parse_string_bytes()
        if self._match_kw("true"):
            return True
        if self._match_kw("false"):
            return False
        if self._match_kw("nil"):
            return None
        if ch in ("-", "+", ".") or ch.isdigit():
            return self._parse_number()
        raise ValueError(f"Unexpected token at offset {self.pos}: {self.src[self.pos : self.pos + 24]!r}")

    def parse(self) -> dict[Any, Any]:
        self._skip_ws_and_comments()
        self._match_kw("return")
        self._skip_ws_and_comments()
        result = self._parse_table()
        self._skip_ws_and_comments()
        if self._peek() == ";":
            self.pos += 1
            self._skip_ws_and_comments()
        if self.pos != self.length:
            raise ValueError(f"Unexpected trailing content at offset {self.pos}")
        return result


def parse_lua_table(text: str) -> dict[Any, Any]:
    return LuaTableParser(text).parse()


def escape_lua_bytes(raw: bytes) -> bytes:
    out = bytearray()
    for b in raw:
        if b == 92:
            out.extend(b"\\\\")
        elif b == 34:
            out.extend(b'\\"')
        elif b < 0x20 or b == 0x7F:
            out.extend(f"\\x{b:02x}".encode("ascii"))
        else:
            out.append(b)
    return bytes(out)


def _format_lua_number(val: int | float) -> bytes:
    if isinstance(val, int) and not isinstance(val, bool):
        return str(val).encode("ascii")
    fval = float(val)
    if math.isnan(fval):
        return b"0/0"
    if math.isinf(fval):
        return b"-1/0" if fval < 0 else b"1/0"
    return f"{fval:.17g}".encode("ascii")


def _format_lua_string(val: str | LuaBytes) -> bytes:
    raw = bytes(val) if isinstance(val, LuaBytes) else val.encode("utf-8")
    return b'"' + escape_lua_bytes(raw) + b'"'


def _ordered_lua_keys(tbl: dict[Any, Any]) -> list[Any]:
    num_keys: list[tuple[float, bool, int, Any]] = []
    str_keys: list[tuple[str, Any]] = []
    bool_keys: list[Any] = []
    for k in tbl:
        if isinstance(k, (bool, LuaBool)):
            bool_keys.append(k)
        elif isinstance(k, int):
            num_keys.append((float(k), False, k, k))
        elif isinstance(k, float):
            num_keys.append((k, True, 0, k))
        elif isinstance(k, (str, LuaBytes)):
            s = k.to_text() if isinstance(k, LuaBytes) else k
            str_keys.append((s, k))
        else:
            raise ValueError(f"Unsupported Lua key type: {type(k).__name__}")
    num_keys.sort(key=lambda item: (item[0], item[1], item[2]))
    str_keys.sort(key=lambda pair: pair[0])
    bool_keys.sort(key=lambda b: 1 if (b.value if isinstance(b, LuaBool) else b) else 0)
    return [item[3] for item in num_keys] + [k for _, k in str_keys] + bool_keys


def serialize_lua_value(val: Any, depth: int = 0) -> bytes:
    if isinstance(val, bool):
        return b"true" if val else b"false"
    if isinstance(val, (int, float)):
        return _format_lua_number(val)
    if isinstance(val, (str, LuaBytes)):
        return _format_lua_string(val)
    if isinstance(val, list):
        tbl = {i + 1: item for i, item in enumerate(val) if item is not None}
        return serialize_lua_value(tbl, depth)
    if isinstance(val, dict):
        if depth > 64:
            raise ValueError("Table nesting exceeds 64 levels")
        filtered = {k: v for k, v in val.items() if v is not None}
        keys = _ordered_lua_keys(filtered)
        if not keys:
            return b"{}"
        indent = b"  " * (depth + 1)
        lines: list[bytes] = [b"{"]
        for idx, k in enumerate(keys):
            if isinstance(k, LuaBool):
                k_txt = b"[true]" if k.value else b"[false]"
            elif isinstance(k, bool):
                k_txt = b"[true]" if k else b"[false]"
            elif isinstance(k, (int, float)):
                k_txt = b"[" + _format_lua_number(k) + b"]"
            else:
                k_txt = b"[" + _format_lua_string(k) + b"]"
            v_txt = serialize_lua_value(filtered[k], depth + 1)
            suffix = b"," if idx + 1 < len(keys) else b""
            lines.append(indent + k_txt + b" = " + v_txt + suffix)
        lines.append((b"  " * depth) + b"}")
        return b"\n".join(lines)
    raise ValueError(f"Unsupported value type for Lua serialization: {type(val).__name__}")


def serialize_lua_document(tbl: dict[Any, Any]) -> bytes:
    return b"return " + serialize_lua_value(tbl, 0) + b"\n"


def lua_to_json_obj(val: Any) -> Any:
    if isinstance(val, LuaBytes):
        return val.to_text()
    if isinstance(val, dict):
        if not val:
            return {}
        int_keys = [
            k
            for k in val
            if isinstance(k, int) and not isinstance(k, bool) and k >= 1
        ]
        if len(int_keys) == len(val) and len(int_keys) > 0:
            max_k = max(int_keys)
            if max_k == len(val) and all(i in val for i in range(1, max_k + 1)):
                return [lua_to_json_obj(val[i]) for i in range(1, max_k + 1)]
        out: dict[str, Any] = {}
        for k in _ordered_lua_keys(val):
            if isinstance(k, LuaBool):
                ks = "true" if k.value else "false"
            elif isinstance(k, bool):
                ks = "true" if k else "false"
            elif isinstance(k, LuaBytes):
                ks = k.to_text()
            else:
                ks = str(k)
            out[ks] = lua_to_json_obj(val[k])
        return out
    if isinstance(val, list):
        return [lua_to_json_obj(item) for item in val]
    return val


def resolve_key_bytes(cli_key: str | None) -> bytes:
    seed = cli_key if cli_key is not None else os.environ.get("OCTARINE_PACKAGE_KEY", "")
    return derive_key256(seed)


def unpack_envelope(file_bytes: bytes, key: bytes, *, verify_mac: bool = True) -> dict[str, Any]:
    if len(file_bytes) < MIN_FILE_SIZE:
        raise ValueError(f"File too short ({len(file_bytes)} bytes, minimum {MIN_FILE_SIZE})")
    (
        magic,
        env_ver,
        flags,
        schema_ver,
        timestamp_utc,
        uncompressed_size,
        compressed_size,
        meta_size,
        meta_crc32,
        payload_crc32,
        salt,
    ) = HEADER_STRUCT.unpack_from(file_bytes, 0)
    if magic != MAGIC:
        raise ValueError(f"Invalid magic {magic!r} (expected b'OCSV')")
    if env_ver != ENVELOPE_VERSION:
        raise ValueError(f"Unsupported envelope_version {env_ver}")
    if (flags & ~KNOWN_FLAGS_MASK) != 0:
        raise ValueError(f"Unsupported flags 0x{flags:04x}")
    if (flags & FLAG_ENCRYPTED) != 0:
        raise ValueError("Encrypted OCSV envelopes are not supported")
    if meta_size > DEFAULT_MAX_META_BYTES:
        raise ValueError(f"meta_size {meta_size} exceeds {DEFAULT_MAX_META_BYTES}")
    if (flags & FLAG_HAS_META) == 0 and meta_size != 0:
        raise ValueError("Metadata bytes present without FLAG_HAS_META")
    if uncompressed_size > DEFAULT_MAX_PAYLOAD_BYTES:
        raise ValueError(f"uncompressed_size {uncompressed_size} exceeds {DEFAULT_MAX_PAYLOAD_BYTES}")
    expected_total = MIN_FILE_SIZE + meta_size + compressed_size
    if expected_total != len(file_bytes):
        raise ValueError(f"File size mismatch: expected {expected_total}, got {len(file_bytes)}")

    is_signed = (flags & FLAG_KEYED_MAC) != 0
    actual_mac = file_bytes[-TRAILER_SIZE:]
    expected_mac = compute_keyed_mac128(key, salt, file_bytes[:-TRAILER_SIZE]) if is_signed else b"\x00" * TRAILER_SIZE
    mac_valid = hmac.compare_digest(actual_mac, expected_mac) if is_signed else True
    if verify_mac and is_signed and not mac_valid:
        raise ValueError("Keyed MAC128 verification failed (wrong --key or tampered file)")

    meta_start = HEADER_SIZE
    meta_end = meta_start + meta_size
    meta_bytes = file_bytes[meta_start:meta_end]
    actual_meta_crc = (zlib.crc32(meta_bytes) & MASK32) if meta_size > 0 else 0
    meta_crc_valid = actual_meta_crc == meta_crc32
    if not meta_crc_valid:
        raise ValueError(f"Metadata CRC32 mismatch (expected 0x{meta_crc32:08x}, got 0x{actual_meta_crc:08x})")

    stored_payload = file_bytes[meta_end : meta_end + compressed_size]
    actual_payload_crc = (zlib.crc32(stored_payload) & MASK32) if compressed_size > 0 else 0
    payload_crc_valid = actual_payload_crc == payload_crc32
    if not payload_crc_valid:
        raise ValueError(f"Payload CRC32 mismatch (expected 0x{payload_crc32:08x}, got 0x{actual_payload_crc:08x})")

    is_compressed = (flags & FLAG_COMPRESSED) != 0
    if is_compressed:
        decomp = zlib.decompressobj()
        payload_bytes = decomp.decompress(stored_payload, max(1, uncompressed_size + 1))
        if not decomp.eof or decomp.unconsumed_tail or decomp.unused_data:
            raise ValueError(f"Compressed payload invalid or exceeds header uncompressed_size {uncompressed_size}")
        tail = decomp.flush()
        if tail:
            payload_bytes += tail
    else:
        if compressed_size != uncompressed_size:
            raise ValueError(f"Uncompressed size mismatch: {compressed_size} != {uncompressed_size}")
        payload_bytes = stored_payload
    if len(payload_bytes) != uncompressed_size:
        raise ValueError(f"Decompressed size {len(payload_bytes)} != header uncompressed_size {uncompressed_size}")

    return {
        "envelope_version": env_ver,
        "flags": flags,
        "compressed": is_compressed,
        "signed": is_signed,
        "has_meta": (flags & FLAG_HAS_META) != 0,
        "schema_version": schema_ver,
        "timestamp_utc": timestamp_utc,
        "uncompressed_size": uncompressed_size,
        "compressed_size": compressed_size,
        "meta_size": meta_size,
        "meta_crc32": meta_crc32,
        "payload_crc32": payload_crc32,
        "salt": salt,
        "mac": actual_mac,
        "mac_valid": mac_valid,
        "meta_crc_valid": meta_crc_valid,
        "payload_crc_valid": payload_crc_valid,
        "meta_bytes": meta_bytes,
        "payload_bytes": payload_bytes,
    }


def pack_envelope(
    payload_bytes: bytes,
    meta_bytes: bytes,
    key: bytes,
    *,
    compress: bool = True,
    sign: bool = True,
    schema_version: int = 0,
    timestamp_utc: int | None = None,
) -> bytes:
    if len(payload_bytes) > DEFAULT_MAX_PAYLOAD_BYTES:
        raise ValueError("Payload exceeds 32 MiB limit")
    if len(meta_bytes) > DEFAULT_MAX_META_BYTES:
        raise ValueError("Metadata exceeds 16 KiB limit")

    stored_payload = zlib.compress(payload_bytes, 6) if compress else payload_bytes
    flags = 0
    if compress:
        flags |= FLAG_COMPRESSED
    if sign:
        flags |= FLAG_KEYED_MAC
    if meta_bytes:
        flags |= FLAG_HAS_META

    ts = int(datetime.now(timezone.utc).timestamp()) if timestamp_utc is None else int(timestamp_utc)
    salt = secrets.token_bytes(16) if sign else (b"\x00" * 16)
    meta_crc = (zlib.crc32(meta_bytes) & MASK32) if meta_bytes else 0
    payload_crc = (zlib.crc32(stored_payload) & MASK32) if stored_payload else 0

    header = HEADER_STRUCT.pack(
        MAGIC,
        ENVELOPE_VERSION,
        flags,
        schema_version & MASK32,
        ts & MASK64,
        len(payload_bytes) & MASK32,
        len(stored_payload) & MASK32,
        len(meta_bytes) & MASK32,
        meta_crc,
        payload_crc,
        salt,
    )
    body = header + meta_bytes + stored_payload
    trailer = compute_keyed_mac128(key, salt, body) if sign else (b"\x00" * TRAILER_SIZE)
    return body + trailer


def write_atomic(path: Path, data: bytes) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(path.name + ".tmp")
    with open(tmp, "wb") as f:
        f.write(data)
        f.flush()
        os.fsync(f.fileno())
    os.replace(tmp, path)


def _decode_for_read(file_path: Path, cli_key: str | None, *, strict_mac: bool) -> dict[str, Any]:
    raw = file_path.read_bytes()
    key = resolve_key_bytes(cli_key)
    info = unpack_envelope(raw, key, verify_mac=False)
    if info["signed"] and not info["mac_valid"]:
        if strict_mac:
            raise ValueError("Keyed MAC128 verification failed (wrong --key or tampered file)")
        print(
            "Warning: MAC128 verification failed (wrong --key or tampered file); decoding unencrypted payload anyway",
            file=sys.stderr,
        )
    return info


def cmd_inspect(args: argparse.Namespace) -> int:
    info = _decode_for_read(Path(args.file), args.key, strict_mac=False)
    ts = info["timestamp_utc"]
    try:
        ts_iso = datetime.fromtimestamp(ts, tz=timezone.utc).isoformat()
    except (OverflowError, OSError, ValueError):
        ts_iso = "out-of-range"
    ratio = (info["compressed_size"] / info["uncompressed_size"] * 100.0) if info["uncompressed_size"] > 0 else 100.0
    mac_status = "UNSIGNED" if not info["signed"] else ("VALID" if info["mac_valid"] else "INVALID (key mismatch or tampered)")
    print(f"File:              {args.file}")
    print(f"Envelope Version:  {info['envelope_version']}")
    print(f"Flags:             0x{info['flags']:04x} (compressed={info['compressed']}, signed={info['signed']}, has_meta={info['has_meta']})")
    print(f"Schema Version:    {info['schema_version']}")
    print(f"Timestamp (UTC):   {ts} ({ts_iso})")
    print(f"Payload Size:      {info['compressed_size']} / {info['uncompressed_size']} bytes ({ratio:.1f}%)")
    print(f"Meta Size:         {info['meta_size']} bytes")
    print(f"Meta CRC32:        0x{info['meta_crc32']:08x} ({'OK' if info['meta_crc_valid'] else 'MISMATCH'})")
    print(f"Payload CRC32:     0x{info['payload_crc32']:08x} ({'OK' if info['payload_crc_valid'] else 'MISMATCH'})")
    print(f"Salt:              {info['salt'].hex()}")
    print(f"MAC128:            {info['mac'].hex()} [{mac_status}]")
    if info["meta_bytes"]:
        try:
            meta_tbl = parse_lua_table(info["meta_bytes"].decode("utf-8", errors="surrogateescape"))
            print("Meta:")
            print(json.dumps(lua_to_json_obj(meta_tbl), indent=2, ensure_ascii=False))
        except Exception:
            raw_meta = info["meta_bytes"]
            preview = raw_meta[:32].hex() + ("..." if len(raw_meta) > 32 else "")
            print(f"Meta:              (raw binary, {len(raw_meta)} bytes, head={preview})")
    else:
        print("Meta:              (none)")
    return 0


def cmd_verify(args: argparse.Namespace) -> int:
    raw = Path(args.file).read_bytes()
    key = resolve_key_bytes(args.key)
    info = unpack_envelope(raw, key, verify_mac=True)
    if args.require_signed and not info["signed"]:
        raise ValueError("File is unsigned (--require-signed set)")
    if not args.raw:
        parse_lua_table(info["payload_bytes"].decode("utf-8", errors="surrogateescape"))
        if info["meta_bytes"]:
            parse_lua_table(info["meta_bytes"].decode("utf-8", errors="surrogateescape"))
    print(f"OK: {args.file} (schema v{info['schema_version']}, {info['compressed_size']} -> {info['uncompressed_size']} bytes, signed={info['signed']})")
    return 0


def cmd_unpack(args: argparse.Namespace) -> int:
    info = _decode_for_read(Path(args.file), args.key, strict_mac=not args.ignore_mac)
    if args.output:
        write_atomic(Path(args.output), info["payload_bytes"])
    else:
        sys.stdout.buffer.write(info["payload_bytes"])
    return 0


def cmd_to_json(args: argparse.Namespace) -> int:
    info = _decode_for_read(Path(args.file), args.key, strict_mac=args.strict)
    tbl = parse_lua_table(info["payload_bytes"].decode("utf-8", errors="surrogateescape"))
    rendered = json.dumps(lua_to_json_obj(tbl), indent=2, ensure_ascii=False) + "\n"
    if args.output:
        write_atomic(Path(args.output), rendered.encode("utf-8"))
    else:
        sys.stdout.write(rendered)
    return 0


def cmd_pack(args: argparse.Namespace) -> int:
    in_path = Path(args.input)
    fmt = args.format
    if fmt is None:
        fmt = "json" if in_path.suffix.lower() == ".json" else "lua"
    if fmt == "raw":
        payload_bytes = in_path.read_bytes()
    elif fmt == "json":
        raw_text = in_path.read_text(encoding="utf-8", errors="surrogateescape")
        obj = json.loads(raw_text)
        if not isinstance(obj, dict):
            raise ValueError("Top-level JSON value must be an object")
        payload_bytes = serialize_lua_document(obj)
    else:
        raw_text = in_path.read_text(encoding="utf-8", errors="surrogateescape")
        tbl = parse_lua_table(raw_text)
        payload_bytes = serialize_lua_document(tbl)

    meta_bytes = b""
    if args.meta_json and args.meta_file:
        raise ValueError("--meta-json and --meta-file are mutually exclusive")
    if args.meta_json:
        meta_obj = json.loads(args.meta_json)
        if not isinstance(meta_obj, dict):
            raise ValueError("--meta-json must be a JSON object")
        meta_bytes = serialize_lua_document(meta_obj)
    elif args.meta_file:
        meta_bytes = Path(args.meta_file).read_bytes()

    key = resolve_key_bytes(args.key)
    packed = pack_envelope(
        payload_bytes,
        meta_bytes,
        key,
        compress=not args.no_compress,
        sign=not args.unsigned,
        schema_version=args.schema_version,
    )
    write_atomic(Path(args.output), packed)
    return 0


def _resolve_dotted_target(root: dict[Any, Any], dotted_key: str) -> tuple[dict[Any, Any], Any]:
    parts = dotted_key.split(".")
    cur: Any = root
    for seg in parts[:-1]:
        if not isinstance(cur, dict):
            raise KeyError(f"Cannot traverse non-table at '{seg}'")
        if seg in cur:
            cur = cur[seg]
        elif seg.isdigit() and int(seg) in cur:
            cur = cur[int(seg)]
        else:
            raise KeyError(f"Key not found: '{dotted_key}' (missing '{seg}')")
    if not isinstance(cur, dict):
        raise KeyError(f"Parent of '{parts[-1]}' is not a table")
    return cur, parts[-1]


def cmd_get(args: argparse.Namespace) -> int:
    info = _decode_for_read(Path(args.file), args.key, strict_mac=args.strict)
    tbl = parse_lua_table(info["payload_bytes"].decode("utf-8", errors="surrogateescape"))
    parent, leaf = _resolve_dotted_target(tbl, args.dotted_key)
    if leaf in parent:
        val = parent[leaf]
    elif leaf.isdigit() and int(leaf) in parent:
        val = parent[int(leaf)]
    else:
        raise KeyError(f"Key not found: '{args.dotted_key}'")
    print(json.dumps(lua_to_json_obj(val), indent=2, ensure_ascii=False))
    return 0


def cmd_set(args: argparse.Namespace) -> int:
    in_path = Path(args.file)
    info = _decode_for_read(in_path, args.key, strict_mac=not args.ignore_mac)
    tbl = parse_lua_table(info["payload_bytes"].decode("utf-8", errors="surrogateescape"))
    new_val = json.loads(args.json_value)

    parent, leaf = _resolve_dotted_target(tbl, args.dotted_key)
    target_key: Any = int(leaf) if (leaf.isdigit() and int(leaf) in parent) else leaf
    if new_val is None:
        parent.pop(target_key, None)
    else:
        parent[target_key] = new_val

    meta_bytes = info["meta_bytes"]
    if meta_bytes and "." not in args.dotted_key:
        meta_tbl = parse_lua_table(meta_bytes.decode("utf-8", errors="surrogateescape"))
        if target_key in meta_tbl:
            if new_val is None:
                meta_tbl.pop(target_key, None)
                meta_bytes = serialize_lua_document(meta_tbl)
            elif not isinstance(new_val, (dict, list)):
                meta_tbl[target_key] = new_val
                meta_bytes = serialize_lua_document(meta_tbl)

    payload_bytes = serialize_lua_document(tbl)
    key = resolve_key_bytes(args.key)
    packed = pack_envelope(
        payload_bytes,
        meta_bytes,
        key,
        compress=info["compressed"],
        sign=info["signed"] and not args.unsigned,
        schema_version=info["schema_version"],
    )
    out_path = Path(args.output) if args.output else in_path
    write_atomic(out_path, packed)
    return 0


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description="Inspect, verify, unpack, pack, and edit Octarine OCSV (.sav) files")
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_inspect = sub.add_parser("inspect", help="Print OCSV header, CRC/MAC status, and embedded metadata")
    p_inspect.add_argument("file", help="Path to .sav file")
    p_inspect.add_argument("--key", default=None, help="Signing key seed (defaults to OCTARINE_PACKAGE_KEY or dev key)")
    p_inspect.set_defaults(func=cmd_inspect)

    p_verify = sub.add_parser("verify", help="Strictly verify OCSV envelope, MAC, CRCs, zlib, and (unless --raw) Lua syntax")
    p_verify.add_argument("file", help="Path to .sav file")
    p_verify.add_argument("--key", default=None, help="Signing key seed")
    p_verify.add_argument("--require-signed", action="store_true", help="Fail if file is unsigned")
    p_verify.add_argument("--raw", action="store_true", help="Skip Lua table syntax parsing (for custom C++/binary payloads)")
    p_verify.set_defaults(func=cmd_verify)

    p_unpack = sub.add_parser("unpack", help="Verify envelope and output lossless raw Lua table")
    p_unpack.add_argument("file", help="Path to .sav file")
    p_unpack.add_argument("-o", "--output", default=None, help="Output .lua file path (defaults to stdout)")
    p_unpack.add_argument("--key", default=None, help="Signing key seed")
    p_unpack.add_argument("--ignore-mac", action="store_true", help="Allow unpacking even if MAC verification fails")
    p_unpack.set_defaults(func=cmd_unpack)

    p_json = sub.add_parser("to-json", help="Decode OCSV payload to pretty-printed JSON")
    p_json.add_argument("file", help="Path to .sav file")
    p_json.add_argument("-o", "--output", default=None, help="Output .json file path (defaults to stdout)")
    p_json.add_argument("--key", default=None, help="Signing key seed")
    p_json.add_argument("--strict", action="store_true", help="Fail if MAC verification fails")
    p_json.set_defaults(func=cmd_to_json)

    p_pack = sub.add_parser("pack", help="Pack and sign a .lua, .json, or raw binary file into an OCSV .sav file")
    p_pack.add_argument("input", help="Input .lua, .json, or raw file path")
    p_pack.add_argument("-o", "--output", required=True, help="Output .sav path")
    p_pack.add_argument("--format", choices=["lua", "json", "raw"], default=None, help="Override input format detection")
    p_pack.add_argument("--no-compress", action="store_true", help="Store payload uncompressed")
    p_pack.add_argument("--unsigned", action="store_true", help="Do not sign with keyed MAC128")
    p_pack.add_argument("--key", default=None, help="Signing key seed")
    p_pack.add_argument("--schema-version", type=int, default=0, help="Game schema version integer")
    p_pack.add_argument("--meta-json", default=None, help="Optional JSON object string for embedded metadata")
    p_pack.add_argument("--meta-file", default=None, help="Optional raw file path for embedded metadata")
    p_pack.set_defaults(func=cmd_pack)

    p_get = sub.add_parser("get", help="Print a dotted key value (e.g. stats.runs_won) as JSON")
    p_get.add_argument("file", help="Path to .sav file")
    p_get.add_argument("dotted_key", help="Dotted key path (e.g. bone or stats.runs_won)")
    p_get.add_argument("--key", default=None, help="Signing key seed")
    p_get.add_argument("--strict", action="store_true", help="Fail if MAC verification fails")
    p_get.set_defaults(func=cmd_get)

    p_set = sub.add_parser("set", help="Update a dotted key with a JSON value and re-pack/re-sign")
    p_set.add_argument("file", help="Path to .sav file")
    p_set.add_argument("dotted_key", help="Dotted key path (e.g. bone or stats.runs_won)")
    p_set.add_argument("json_value", help="JSON value (e.g. 500, true, '\"pale_lantern\"')")
    p_set.add_argument("-o", "--output", default=None, help="Optional output path (defaults to in-place)")
    p_set.add_argument("--key", default=None, help="Signing key seed")
    p_set.add_argument("--ignore-mac", action="store_true", help="Allow editing even if existing MAC verification fails")
    p_set.add_argument("--unsigned", action="store_true", help="Write unsigned output")
    p_set.set_defaults(func=cmd_set)

    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        return int(args.func(args))
    except Exception as exc:
        print(f"Error: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
