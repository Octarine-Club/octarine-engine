#include <cmath>
#include <cstdint>
#include <limits>
#include <sol/sol.hpp>
#include <string>
#include <string_view>

#include "Lua/LuaTableSerializer.h"
#include "TestHarness.h"

using octarine::test::Check;
using octarine::test::CheckEq;

namespace {

void TestBasicSerialization() {
  sol::state lua;
  lua.open_libraries(sol::lib::base, sol::lib::table, sol::lib::math);

  lua.script(R"LUA(
    t = {
      score = 100,
      pi = 3.14159,
      is_valid = true,
      name = "Octarine",
      nested = { a = 1, b = 2 }
    }
  )LUA");

  sol::table t = lua["t"];
  std::string out = "return ";
  std::string err;
  bool ok = lua_table_serializer::Serialize(t, out, &err);
  Check(ok, "Basic table serialization succeeds");
  Check(err.empty(), "No error on basic serialization");

  // Load back and assert values
  sol::load_result chunk = lua.load(out);
  Check(chunk.valid(), "Serialized string loads valid Lua chunk");
  sol::table loaded = chunk();
  CheckEq(loaded["score"].get<int>(), 100, "Loaded score matches");
  CheckEq(loaded["name"].get<std::string>(), "Octarine", "Loaded name matches");
  CheckEq(loaded["is_valid"].get<bool>(), true, "Loaded boolean matches");
  CheckEq(loaded["nested"]["a"].get<int>(), 1, "Loaded nested value matches");
}

void TestCycleDetection() {
  sol::state lua;
  lua.open_libraries(sol::lib::base, sol::lib::table);

  // Self cycle
  lua.script(R"LUA(
    t_self = { x = 1 }
    t_self.loop = t_self
  )LUA");

  sol::table tSelf = lua["t_self"];
  std::string out;
  std::string err;
  bool okSelf = lua_table_serializer::Serialize(tSelf, out, &err);
  Check(!okSelf, "Self-referential table rejected");
  Check(err.find("cyclic") != std::string::npos, "Error reports cyclic reference on self loop");

  // Mutual cycle: a -> b -> a
  lua.script(R"LUA(
    t_a = { val = "A" }
    t_b = { val = "B" }
    t_a.b = t_b
    t_b.a = t_a
  )LUA");

  sol::table tA = lua["t_a"];
  out.clear();
  err.clear();
  bool okMutual = lua_table_serializer::Serialize(tA, out, &err);
  Check(!okMutual, "Mutual cycle table rejected");
  Check(err.find("cyclic") != std::string::npos, "Error reports cyclic reference on mutual loop");
}

void TestMaxDepthLimit() {
  sol::state lua;
  lua.open_libraries(sol::lib::base, sol::lib::table);

  // Create table nested 70 levels deep (> kMaxDepth 64)
  lua.script(R"LUA(
    root = {}
    curr = root
    for i = 1, 70 do
      curr.child = {}
      curr = curr.child
    end
  )LUA");

  sol::table root = lua["root"];
  std::string out;
  std::string err;
  bool ok = lua_table_serializer::Serialize(root, out, &err);
  Check(!ok, "Nesting deeper than kMaxDepth rejected");
  Check(err.find("nesting exceeds") != std::string::npos, "Error reports table nesting exceeds limit");
}

void TestSpecialFloats() {
  sol::state lua;
  lua.open_libraries(sol::lib::base, sol::lib::table, sol::lib::math);

  lua.script(R"LUA(
    t_floats = {
      pos_inf = 1/0,
      neg_inf = -1/0,
      nan_val = 0/0
    }
  )LUA");

  sol::table tFloats = lua["t_floats"];
  std::string out = "return ";
  std::string err;
  bool ok = lua_table_serializer::Serialize(tFloats, out, &err);
  Check(ok, "Serialization of non-finite floats succeeds");

  // Verify non-finite representation uses pure arithmetic literals
  Check(out.find("1/0") != std::string::npos, "Emits 1/0 for +inf");
  Check(out.find("-1/0") != std::string::npos, "Emits -1/0 for -inf");
  Check(out.find("0/0") != std::string::npos, "Emits 0/0 for nan");

  sol::load_result chunk = lua.load(out);
  Check(chunk.valid(), "Serialized non-finite floats reload as valid Lua chunk");
  sol::table loaded = chunk();
  Check(std::isinf(loaded["pos_inf"].get<double>()) && loaded["pos_inf"].get<double>() > 0, "+inf preserved");
  Check(std::isinf(loaded["neg_inf"].get<double>()) && loaded["neg_inf"].get<double>() < 0, "-inf preserved");
  Check(std::isnan(loaded["nan_val"].get<double>()), "NaN preserved");
}

void TestStringAndBinaryEscapes() {
  sol::state lua;
  lua.open_libraries(sol::lib::base, sol::lib::table);

  lua.script(R"LUA(
    t_escapes = {
      multiline = "line1\nline2\r\nline3\tquoted: \"hello\"",
      special_chars = "\\backslashes\\ and \000 embedded zero",
      utf8_str = "Octarine 🚀 🎮 👾"
    }
  )LUA");

  sol::table t = lua["t_escapes"];
  std::string out = "return ";
  std::string err;
  bool ok = lua_table_serializer::Serialize(t, out, &err);
  Check(ok, "Serialization of escaped strings succeeds");

  sol::load_result chunk = lua.load(out);
  Check(chunk.valid(), "Serialized escaped strings reload cleanly");
  sol::table loaded = chunk();
  CheckEq(loaded["multiline"].get<std::string>(), t["multiline"].get<std::string>(), "Multiline text round-trips");
  CheckEq(loaded["utf8_str"].get<std::string>(), "Octarine 🚀 🎮 👾", "UTF-8 emoji round-trips");
}

void TestDeterministicKeyOrder() {
  sol::state lua;
  lua.open_libraries(sol::lib::base, sol::lib::table);

  // Insert in arbitrary order
  lua.script(R"LUA(
    t_order = {
      zebra = 1,
      apple = 2,
      [10] = "ten",
      [2] = "two",
      [1] = "one",
      mango = 3
    }
  )LUA");

  sol::table t = lua["t_order"];
  std::string out;
  std::string err;
  bool ok = lua_table_serializer::Serialize(t, out, &err);
  Check(ok, "Serialization for deterministic ordering succeeds");

  // Numbers must precede strings: [1], [2], [10] then ["apple"], ["mango"], ["zebra"]
  const size_t pos1 = out.find("[1]");
  const size_t pos2 = out.find("[2]");
  const size_t pos10 = out.find("[10]");
  const size_t posApple = out.find("[\"apple\"]");
  const size_t posMango = out.find("[\"mango\"]");
  const size_t posZebra = out.find("[\"zebra\"]");

  Check(pos1 < pos2, "[1] precedes [2]");
  Check(pos2 < pos10, "[2] precedes [10]");
  Check(pos10 < posApple, R"([10] precedes ["apple"])");
  Check(posApple < posMango, R"(["apple"] precedes ["mango"])");
  Check(posMango < posZebra, R"(["mango"] precedes ["zebra"])");
}

void TestUnsupportedTypes() {
  sol::state lua;
  lua.open_libraries(sol::lib::base, sol::lib::table);

  lua.script(R"LUA(
    t_func = {
      action = function() return 42 end
    }
  )LUA");

  sol::table tFunc = lua["t_func"];
  std::string out;
  std::string err;
  bool ok = lua_table_serializer::Serialize(tFunc, out, &err);
  Check(!ok, "Table containing function rejected");
  Check(err.find("unsupported") != std::string::npos, "Error reports unsupported function value");
}

void TestPureDataDeserializeRoundtrip() {
  sol::state lua;
  lua.open_libraries(sol::lib::base, sol::lib::table, sol::lib::math);

  lua.script(R"LUA(
    src = {
      int_val = 42,
      neg_int = -9000000000,
      flt_val = 3.25,
      pos_inf = 1/0,
      neg_inf = -1/0,
      nan_val = 0/0,
      flag = true,
      empty_tbl = {},
      bin_val = "abc\000def\n\x01\x7f",
      ["with\nnewline\0zero"] = "Octarine 🚀",
      [true] = "yes",
      [false] = "no",
      [1] = "first",
      [2] = "second"
    }
  )LUA");

  sol::table src = lua["src"];
  std::string out = "return ";
  std::string err;
  Check(lua_table_serializer::Serialize(src, out, &err), "Serialize complex table for Deserialize");

  sol::table dst;
  Check(lua_table_serializer::Deserialize(lua, out, dst, &err), "Pure-data Deserialize succeeds");
  CheckEq(dst["int_val"].get<int64_t>(), static_cast<int64_t>(42), "Integer value round-trips");
  CheckEq(dst["neg_int"].get<int64_t>(), static_cast<int64_t>(-9000000000LL), "64-bit negative integer round-trips");
  Check(std::abs(dst["flt_val"].get<double>() - 3.25) < 1e-9, "Float value round-trips");

  // Verify lua_isinteger subtype preservation
  lua_State* L = lua.lua_state();
  dst["int_val"].push(L);
  Check(lua_isinteger(L, -1) != 0, "Deserialize preserves integer subtype");
  lua_pop(L, 1);
  dst["flt_val"].push(L);
  Check(lua_isinteger(L, -1) == 0, "Deserialize preserves float subtype");
  lua_pop(L, 1);

  Check(std::isinf(dst["pos_inf"].get<double>()) && dst["pos_inf"].get<double>() > 0, "Deserialize +inf");
  Check(std::isinf(dst["neg_inf"].get<double>()) && dst["neg_inf"].get<double>() < 0, "Deserialize -inf");
  Check(std::isnan(dst["nan_val"].get<double>()), "Deserialize NaN");
  CheckEq(dst["flag"].get<bool>(), true, "Deserialize boolean");
  CheckEq(dst["empty_tbl"].get<sol::table>().size(), static_cast<std::size_t>(0), "Deserialize empty table");
  CheckEq(dst[true].get<std::string>(), std::string("yes"), "Deserialize true key");
  CheckEq(dst[false].get<std::string>(), std::string("no"), "Deserialize false key");
  CheckEq(dst[1].get<std::string>(), std::string("first"), "Deserialize integer key 1");

  const std::string expectedBinVal("abc\0def\n\x01\x7f", 10);
  CheckEq(dst["bin_val"].get<std::string>(), expectedBinVal, "Deserialize embedded NUL & hex-escaped value");

  const std::string binKey("with\nnewline\0zero", 17);
  dst.push(L);
  lua_pushlstring(L, binKey.data(), binKey.size());
  lua_rawget(L, -2);
  std::size_t keyValLen = 0;
  const char* keyValPtr = lua_tolstring(L, -1, &keyValLen);
  const std::string keyVal = keyValPtr != nullptr ? std::string(keyValPtr, keyValLen) : std::string{};
  lua_pop(L, 2);
  CheckEq(keyVal, std::string("Octarine 🚀"), "Deserialize embedded NUL key & UTF-8 value");

  // Bare table without `return` prefix also accepted
  sol::table bareDst;
  Check(lua_table_serializer::Deserialize(lua, "{ [\"k\"] = 7 }", bareDst, &err), "Deserialize accepts bare table");
  CheckEq(bareDst["k"].get<int>(), 7, "Bare table key parsed");
}

void TestPureDataDeserializeRejectsMaliciousAndLimits() {
  sol::state lua;  // Intentionally no libraries loaded: zero VM execution
  sol::table dst;
  std::string err;

  const lua_State* L = lua.lua_state();
  const int topBefore = lua_gettop(const_cast<lua_State*>(L));

  Check(!lua_table_serializer::Deserialize(lua, "while true do end", dst, &err), "Rejects infinite loop");
  Check(!lua_table_serializer::Deserialize(lua, R"(return { ["x"] = ("a"):rep(10^9) })", dst, &err),
        "Rejects string.rep OOM expression");
  Check(!lua_table_serializer::Deserialize(lua, R"(return { ["x"] = (function() return 1 end)() })", dst, &err),
        "Rejects function call expression");
  Check(!lua_table_serializer::Deserialize(lua, "return { [0/0] = 1 }", dst, &err), "Rejects NaN table key");
  Check(!lua_table_serializer::Deserialize(lua, R"(return { ["a"] = 1 } extra)", dst, &err), "Rejects trailing tokens");
  Check(!lua_table_serializer::Deserialize(lua, std::string_view("return { [1] = 1 }\0evil", 23), dst, &err),
        "Rejects trailing NUL bytes");
  Check(!lua_table_serializer::Deserialize(lua, R"(return { ["a"] = "unterminated)", dst, &err),
        "Rejects unterminated string");

  // Depth limit
  std::string deep = "return ";
  for (int i = 0; i < 70; ++i) deep += "{ [1] = ";
  deep += '1';
  for (int i = 0; i < 70; ++i) deep += " }";
  Check(!lua_table_serializer::Deserialize(lua, deep, dst, &err), "Rejects depth > 64");

  // + sign, INT64 bounds, and > 2^53 deterministic key ordering
  {
    sol::table numDst;
    Check(lua_table_serializer::Deserialize(
              lua, R"(return { ["pos"] = +42, ["min_i64"] = -9223372036854775808, ["max_i64"] = 9223372036854775807 })",
              numDst, &err),
          "Deserialize accepts + prefix and INT64_MIN/INT64_MAX");
    CheckEq(numDst["pos"].get<int>(), 42, "+42 parsed");
    CheckEq(numDst["min_i64"].get<int64_t>(), std::numeric_limits<int64_t>::min(), "INT64_MIN preserved");
    CheckEq(numDst["max_i64"].get<int64_t>(), std::numeric_limits<int64_t>::max(), "INT64_MAX preserved");

    lua.script(R"LUA(
      big_keys = { [9007199254740993] = "b", [9007199254740992] = "a" }
    )LUA");
    std::string bigOut = "return ";
    Check(lua_table_serializer::Serialize(lua["big_keys"], bigOut, &err), "Serialize >2^53 integer keys");
    const size_t posA = bigOut.find("9007199254740992");
    const size_t posB = bigOut.find("9007199254740993");
    Check(posA != std::string::npos && posB != std::string::npos && posA < posB,
          "64-bit integer keys >2^53 sort deterministically");
  }

  // Custom node & byte limits
  lua_table_serializer::DeserializeLimits smallNodes;
  smallNodes.maxNodes = 3;
  Check(!lua_table_serializer::Deserialize(lua, "return { [1]=1, [2]=2, [3]=3, [4]=4 }", dst, &err, smallNodes),
        "Rejects node count exceeding maxNodes");

  lua_table_serializer::DeserializeLimits smallBytes;
  smallBytes.maxBytes = 10;
  Check(!lua_table_serializer::Deserialize(lua, "return { [\"abc\"] = 123 }", dst, &err, smallBytes),
        "Rejects input exceeding maxBytes");

  CheckEq(lua_gettop(const_cast<lua_State*>(L)), topBefore, "Lua stack cleanly restored after rejections");
}

void TestPureDataDeserializeEscapes() {
  sol::state lua;
  sol::table dst;
  std::string err;

  const std::string validEscapes =
      "return { [\"s\"] = \"\\n\\r\\t\\\\\\\"\\'\\a\\b\\f\\v\\065\\x42\\\n\\\r\n\\z   end\" }";
  Check(lua_table_serializer::Deserialize(lua, validEscapes, dst, &err),
        "Deserialize handles all simple, decimal, hex, newline, and \\z escapes");
  const std::string expected = std::string("\n\r\t\\\"'\a\b\f\vAB\n\nend");
  CheckEq(dst["s"].get<std::string>(), expected, "Escaped string matches expected bytes");

  Check(!lua_table_serializer::Deserialize(lua, R"(return { ["s"] = "\xZZ" })", dst, &err),
        "Rejects invalid hex escape");
  Check(!lua_table_serializer::Deserialize(lua, R"(return { ["s"] = "\256" })", dst, &err),
        "Rejects out-of-range decimal escape");
  Check(!lua_table_serializer::Deserialize(lua, R"(return { ["s"] = "\q" })", dst, &err),
        "Rejects unsupported escape sequence");
}

}  // namespace

OCTARINE_TEST_SUITE(LuaTableSerializerTest) {
  TestBasicSerialization();
  TestCycleDetection();
  TestMaxDepthLimit();
  TestSpecialFloats();
  TestStringAndBinaryEscapes();
  TestDeterministicKeyOrder();
  TestUnsupportedTypes();
  TestPureDataDeserializeRoundtrip();
  TestPureDataDeserializeRejectsMaliciousAndLimits();
  TestPureDataDeserializeEscapes();
  return octarine::test::ReportSummary("OctarineLuaTableSerializerTest");
}
