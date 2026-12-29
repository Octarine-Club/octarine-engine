#include "Lua/LuaTableSerializer.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <unordered_set>
#include <utility>
#include <vector>

#include "General/LuaEscape.h"

namespace {

// Deep saves are fine; anything past this is almost certainly a cycle the visited-set missed
// (e.g. through metatables) or runaway generated data.
constexpr int kMaxDepth = 64;

// Format a Lua number preserving the integer/float subtype split. Detected via lua_isinteger on
// the actual stack value - sol's is<int64_t> conversion rules vary with safety config, the VM's
// answer doesn't. Non-finite floats have no Lua literal, so emit constant expressions that need
// no environment.
std::string NumberToLua(const sol::object& obj) {
  lua_State* state = obj.lua_state();
  obj.push(state);
  const bool isInteger = lua_isinteger(state, -1) != 0;
  const lua_Integer intValue = isInteger ? lua_tointeger(state, -1) : 0;
  const lua_Number numValue = isInteger ? 0 : lua_tonumber(state, -1);
  lua_pop(state, 1);

  if (isInteger) {
    return std::to_string(static_cast<long long>(intValue));
  }
  // Classify non-finite values via the IEEE-754 bit pattern, not std::isinf/isnan - the release
  // build compiles with -ffast-math, under which those predicates may constant-fold to false and
  // let "inf"/"nan" (not valid Lua) leak into the output.
  const auto value = static_cast<double>(numValue);
  uint64_t bits = 0;
  static_assert(sizeof(bits) == sizeof(value));
  std::memcpy(&bits, &value, sizeof(bits));
  constexpr uint64_t kExponentMask = 0x7ff0000000000000ULL;
  constexpr uint64_t kMantissaMask = 0x000fffffffffffffULL;
  constexpr unsigned int kSignBitShift = 63U;
  if ((bits & kExponentMask) == kExponentMask) {
    if ((bits & kMantissaMask) != 0) return "0/0";         // NaN
    return (bits >> kSignBitShift) != 0 ? "-1/0" : "1/0";  // +/- infinity
  }
  constexpr int kBufSize = 32;  // %.17g worst case is 24 chars + nul
  char buf[kBufSize];
  std::snprintf(buf, sizeof(buf), "%.17g", value);
  return buf;
}

std::string KeyToLua(const sol::object& key, std::string* error) {
  switch (key.get_type()) {
    case sol::type::number:
      return "[" + NumberToLua(key) + "]";
    case sol::type::string:
      return "[\"" + EscapeLua(key.as<std::string>()) + "\"]";
    case sol::type::boolean:
      return key.as<bool>() ? "[true]" : "[false]";
    default:
      *error = "unsupported key type: " + std::string(sol::type_name(key.lua_state(), key.get_type()));
      return {};
  }
}

struct OrderedNumberKey {
  double asDouble{0.0};
  lua_Integer asInt{0};
  bool isInt{false};
  sol::object key;
};

OrderedNumberKey MakeOrderedNumberKey(const sol::object& key) {
  lua_State* L = key.lua_state();
  key.push(L);
  const bool isInt = lua_isinteger(L, -1) != 0;
  const lua_Integer intVal = isInt ? lua_tointeger(L, -1) : 0;
  const auto dblVal = static_cast<double>(lua_tonumber(L, -1));
  lua_pop(L, 1);
  return OrderedNumberKey{dblVal, intVal, isInt, key};
}

// Gather the table's keys in deterministic emission order: numbers ascending, then strings
// lexicographic, then false, true. pairs() order is unspecified, and write_table output should
// diff cleanly in git. Returns false (with *error set) on an unsupported key type.
bool CollectOrderedKeys(const sol::table& table, std::vector<sol::object>& orderedKeys, std::string* error) {
  std::vector<OrderedNumberKey> numberKeys;
  std::vector<std::pair<std::string, sol::object>> stringKeys;
  std::vector<sol::object> boolKeys;
  for (const auto& [key, unused] : table) {
    switch (key.get_type()) {
      case sol::type::number:
        numberKeys.push_back(MakeOrderedNumberKey(key));
        break;
      case sol::type::string:
        stringKeys.emplace_back(key.as<std::string>(), key);
        break;
      case sol::type::boolean:
        boolKeys.push_back(key);
        break;
      default:
        KeyToLua(key, error);  // sets *error
        return false;
    }
  }
  std::sort(numberKeys.begin(), numberKeys.end(), [](const OrderedNumberKey& a, const OrderedNumberKey& b) {
    if (a.asDouble != b.asDouble) return a.asDouble < b.asDouble;
    if (a.isInt != b.isInt) return a.isInt;
    return a.asInt < b.asInt;
  });
  std::sort(stringKeys.begin(), stringKeys.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  std::sort(boolKeys.begin(), boolKeys.end(),
            [](const sol::object& a, const sol::object& b) { return !a.as<bool>() && b.as<bool>(); });

  orderedKeys.reserve(numberKeys.size() + stringKeys.size() + boolKeys.size());
  for (auto& item : numberKeys) orderedKeys.push_back(std::move(item.key));
  for (auto& [unused, key] : stringKeys) orderedKeys.push_back(std::move(key));
  for (auto& key : boolKeys) orderedKeys.push_back(std::move(key));
  return true;
}

bool SerializeValue(const sol::object& value, std::string& out, std::string* error, int depth,
                    std::unordered_set<const void*>& visited);

// Mutually recursive with SerializeValue by design - tables nest. Bounded by kMaxDepth and the
// visited set, so the recursion cannot run away.
// NOLINTNEXTLINE(misc-no-recursion)
bool SerializeTable(const sol::table& table, std::string& out, std::string* error, const int depth,
                    std::unordered_set<const void*>& visited) {
  if (depth > kMaxDepth) {
    *error = "table nesting exceeds " + std::to_string(kMaxDepth) + " levels";
    return false;
  }
  if (!visited.insert(table.pointer()).second) {
    *error = "cyclic table reference";
    return false;
  }

  std::vector<sol::object> orderedKeys;
  if (!CollectOrderedKeys(table, orderedKeys, error)) return false;

  const std::string indent(static_cast<size_t>(depth + 1) * 2, ' ');
  out += '{';
  bool first = true;
  for (const auto& key : orderedKeys) {
    const std::string keyText = KeyToLua(key, error);
    if (keyText.empty()) return false;
    out += first ? "\n" : ",\n";
    first = false;
    out += indent;
    out += keyText;
    out += " = ";
    if (!SerializeValue(table.get<sol::object>(key), out, error, depth + 1, visited)) return false;
  }
  if (!first) {
    out += '\n';
    out += std::string(static_cast<size_t>(depth) * 2, ' ');
  }
  out += '}';

  visited.erase(table.pointer());
  return true;
}

// NOLINTNEXTLINE(misc-no-recursion) - see SerializeTable.
bool SerializeValue(const sol::object& value, std::string& out, std::string* error, const int depth,
                    std::unordered_set<const void*>& visited) {
  switch (value.get_type()) {
    case sol::type::table:
      return SerializeTable(value.as<sol::table>(), out, error, depth, visited);
    case sol::type::string:
      out += "\"" + EscapeLua(value.as<std::string>()) + "\"";
      return true;
    case sol::type::number:
      out += NumberToLua(value);
      return true;
    case sol::type::boolean:
      out += value.as<bool>() ? "true" : "false";
      return true;
    default:
      *error = "unsupported value type: " + std::string(sol::type_name(value.lua_state(), value.get_type()));
      return false;
  }
}

bool IsIdentChar(char c) noexcept {
  const auto uc = static_cast<unsigned char>(c);
  return std::isalnum(uc) != 0 || c == '_';
}

bool IsHexDigit(char c) noexcept { return std::isxdigit(static_cast<unsigned char>(c)) != 0; }

unsigned int HexVal(char c) noexcept {
  if (c >= '0' && c <= '9') return static_cast<unsigned int>(c - '0');
  if (c >= 'a' && c <= 'f') return 10U + static_cast<unsigned int>(c - 'a');
  return 10U + static_cast<unsigned int>(c - 'A');
}

void PushIeeeDouble(lua_State* L, uint64_t bits) noexcept {
  double value = 0.0;
  std::memcpy(&value, &bits, sizeof(value));
  lua_pushnumber(L, static_cast<lua_Number>(value));
}

bool IsTopLuaNumberNan(lua_State* L) noexcept {
  if (lua_isinteger(L, -1) != 0) return false;
  const auto value = static_cast<double>(lua_tonumber(L, -1));
  uint64_t bits = 0;
  std::memcpy(&bits, &value, sizeof(bits));
  constexpr uint64_t kExponentMask = 0x7ff0000000000000ULL;
  constexpr uint64_t kMantissaMask = 0x000fffffffffffffULL;
  return (bits & kExponentMask) == kExponentMask && (bits & kMantissaMask) != 0;
}

class CanonicalLuaParser {
 public:
  CanonicalLuaParser(lua_State* L, std::string_view src, lua_table_serializer::DeserializeLimits limits,
                     std::string* error)
      : L_(L), src_(src), limits_(limits), error_(error) {}

  bool ParseRoot() {
    SkipWs();
    if (MatchKeyword("return")) {
      SkipWs();
    }
    if (!PeekIs('{')) {
      return Fail("expected '{' at start of table");
    }
    if (!ParseTableAndPush(0)) {
      return false;
    }
    SkipWs();
    if (pos_ < src_.size() && src_[pos_] == ';') {
      ++pos_;
      SkipWs();
    }
    if (pos_ != src_.size()) {
      return Fail("unexpected trailing content after table");
    }
    return true;
  }

 private:
  bool Fail(const std::string& msg) {
    if (error_ != nullptr && error_->empty()) {
      *error_ = msg + " at offset " + std::to_string(pos_);
    }
    return false;
  }

  void SkipWs() noexcept {
    while (pos_ < src_.size()) {
      const char c = src_[pos_];
      if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
        ++pos_;
      } else {
        break;
      }
    }
  }

  [[nodiscard]] bool PeekIs(char ch) const noexcept { return pos_ < src_.size() && src_[pos_] == ch; }

  bool ConsumeChar(char expected, const char* msg) {
    if (!PeekIs(expected)) return Fail(msg);
    ++pos_;
    return true;
  }

  bool MatchKeyword(std::string_view kw) noexcept {
    if (pos_ > src_.size() || src_.size() - pos_ < kw.size()) return false;
    if (std::string_view(src_.data() + pos_, kw.size()) != kw) return false;
    if (pos_ + kw.size() < src_.size() && IsIdentChar(src_[pos_ + kw.size()])) return false;
    pos_ += kw.size();
    return true;
  }

  bool CountNode() {
    ++nodes_;
    if (nodes_ > limits_.maxNodes) {
      return Fail("table node count exceeds limit");
    }
    return true;
  }

  bool ParseSimpleEscape(char esc, std::string& out) {
    switch (esc) {
      case 'n':
        out.push_back('\n');
        return true;
      case 'r':
        out.push_back('\r');
        return true;
      case 't':
        out.push_back('\t');
        return true;
      case '\\':
        out.push_back('\\');
        return true;
      case '"':
        out.push_back('"');
        return true;
      case '\'':
        out.push_back('\'');
        return true;
      case 'a':
        out.push_back('\a');
        return true;
      case 'b':
        out.push_back('\b');
        return true;
      case 'f':
        out.push_back('\f');
        return true;
      case 'v':
        out.push_back('\v');
        return true;
      default:
        return false;
    }
  }

  bool ParseHexEscape(std::string& out) {
    if (pos_ + 2 > src_.size() || !IsHexDigit(src_[pos_]) || !IsHexDigit(src_[pos_ + 1])) {
      return Fail("invalid \\x escape sequence");
    }
    const unsigned int byteVal = (HexVal(src_[pos_]) << 4U) | HexVal(src_[pos_ + 1]);
    out.push_back(static_cast<char>(static_cast<unsigned char>(byteVal)));
    pos_ += 2;
    return true;
  }

  bool ParseDecimalEscape(char firstDigit, std::string& out) {
    int val = firstDigit - '0';
    for (int i = 0; i < 2 && pos_ < src_.size(); ++i) {
      const char d = src_[pos_];
      if (d < '0' || d > '9') break;
      val = val * 10 + (d - '0');
      ++pos_;
    }
    if (val > 255) return Fail("decimal escape out of byte range");
    out.push_back(static_cast<char>(static_cast<unsigned char>(val)));
    return true;
  }

  bool ParseEscapeSequence(std::string& out) {
    if (pos_ >= src_.size()) return Fail("unterminated string escape");
    const char esc = src_[pos_++];
    if (ParseSimpleEscape(esc, out)) return true;
    if (esc == 'x') return ParseHexEscape(out);
    if (esc >= '0' && esc <= '9') return ParseDecimalEscape(esc, out);
    if (esc == '\n') {
      out.push_back('\n');
      return true;
    }
    if (esc == '\r') {
      if (PeekIs('\n')) ++pos_;
      out.push_back('\n');
      return true;
    }
    if (esc == 'z') {
      SkipWs();
      return true;
    }
    return Fail("unsupported escape sequence");
  }

  bool ParseQuotedString(std::string& out) {
    if (!ConsumeChar('"', "expected opening quote")) return false;
    out.clear();
    while (pos_ < src_.size()) {
      const char c = src_[pos_++];
      if (c == '"') return true;
      if (c == '\\') {
        if (!ParseEscapeSequence(out)) return false;
      } else {
        out.push_back(c);
      }
    }
    return Fail("unterminated string literal");
  }

  void SkipHorizWs() noexcept {
    while (pos_ < src_.size() && (src_[pos_] == ' ' || src_[pos_] == '\t')) {
      ++pos_;
    }
  }

  bool TryParseSpecialFloat(bool& outIsNan) noexcept {
    outIsNan = false;
    const std::size_t saved = pos_;
    const bool neg = PeekIs('-');
    if (neg) ++pos_;
    if (pos_ >= src_.size() || (src_[pos_] != '0' && src_[pos_] != '1')) {
      pos_ = saved;
      return false;
    }
    const char numer = src_[pos_++];
    if (neg && numer != '1') {
      pos_ = saved;
      return false;
    }
    SkipHorizWs();
    if (!PeekIs('/')) {
      pos_ = saved;
      return false;
    }
    ++pos_;
    SkipHorizWs();
    if (!PeekIs('0')) {
      pos_ = saved;
      return false;
    }
    ++pos_;
    if (pos_ < src_.size() && (IsIdentChar(src_[pos_]) || src_[pos_] == '.')) {
      pos_ = saved;
      return false;
    }
    if (numer == '0') {
      outIsNan = true;
      PushIeeeDouble(L_, 0x7ff8000000000000ULL);
    } else {
      PushIeeeDouble(L_, neg ? 0xfff0000000000000ULL : 0x7ff0000000000000ULL);
    }
    return true;
  }

  static bool IsDigitForBase(char c, bool isHex) noexcept { return isHex ? IsHexDigit(c) : (c >= '0' && c <= '9'); }

  bool ScanDigits(std::size_t& cur, bool isHex) const noexcept {
    bool found = false;
    while (cur < src_.size() && IsDigitForBase(src_[cur], isHex)) {
      found = true;
      ++cur;
    }
    return found;
  }

  bool ScanExponent(std::size_t& cur, bool isHex) const noexcept {
    if (cur >= src_.size()) return true;
    const char expMarker = src_[cur];
    const bool matches = isHex ? (expMarker == 'p' || expMarker == 'P') : (expMarker == 'e' || expMarker == 'E');
    if (!matches) return true;
    ++cur;
    if (cur < src_.size() && (src_[cur] == '+' || src_[cur] == '-')) ++cur;
    return ScanDigits(cur, false);
  }

  [[nodiscard]] std::size_t ScanNumberLiteral() const noexcept {
    std::size_t cur = pos_;
    if (cur < src_.size() && (src_[cur] == '-' || src_[cur] == '+')) ++cur;
    if (cur >= src_.size()) return 0;

    const bool isHex = (cur + 1 < src_.size() && src_[cur] == '0' && (src_[cur + 1] == 'x' || src_[cur + 1] == 'X'));
    if (isHex) cur += 2;

    bool hasDigit = ScanDigits(cur, isHex);
    if (cur < src_.size() && src_[cur] == '.') {
      ++cur;
      hasDigit = ScanDigits(cur, isHex) || hasDigit;
    }
    if (!hasDigit || !ScanExponent(cur, isHex)) return 0;
    if (cur < src_.size() && IsIdentChar(src_[cur])) return 0;
    return cur - pos_;
  }

  bool ParseNumberAndPush(bool& outIsNan) {
    if (TryParseSpecialFloat(outIsNan)) return true;

    const std::size_t len = ScanNumberLiteral();
    if (len == 0) return Fail("invalid number literal");

    std::size_t converted = 0;
    if (len < 64) {
      std::array<char, 64> buf{};
      std::memcpy(buf.data(), src_.data() + pos_, len);
      buf[len] = '\0';
      converted = lua_stringtonumber(L_, buf.data());
    } else {
      const std::string token(src_.substr(pos_, len));
      converted = lua_stringtonumber(L_, token.c_str());
    }
    if (converted != len + 1) return Fail("invalid number literal");
    pos_ += len;
    outIsNan = IsTopLuaNumberNan(L_);
    return true;
  }

  bool ParseKeyAndPush() {
    if (!ConsumeChar('[', "expected '[' for table key")) return false;
    SkipWs();
    if (PeekIs('"')) {
      std::string keyStr;
      if (!ParseQuotedString(keyStr)) return false;
      lua_pushlstring(L_, keyStr.data(), keyStr.size());
    } else if (MatchKeyword("true")) {
      lua_pushboolean(L_, 1);
    } else if (MatchKeyword("false")) {
      lua_pushboolean(L_, 0);
    } else {
      bool isNan = false;
      if (!ParseNumberAndPush(isNan)) return false;
      if (isNan) {
        lua_pop(L_, 1);
        return Fail("table key cannot be NaN");
      }
    }
    SkipWs();
    return ConsumeChar(']', "expected ']' after table key");
  }

  // NOLINTNEXTLINE(misc-no-recursion)
  bool ParseValueAndPush(int depth) {
    SkipWs();
    if (pos_ >= src_.size()) return Fail("unexpected end of input");
    if (PeekIs('{')) return ParseTableAndPush(depth + 1);
    if (PeekIs('"')) {
      std::string valStr;
      if (!ParseQuotedString(valStr)) return false;
      lua_pushlstring(L_, valStr.data(), valStr.size());
      return true;
    }
    if (MatchKeyword("true")) {
      lua_pushboolean(L_, 1);
      return true;
    }
    if (MatchKeyword("false")) {
      lua_pushboolean(L_, 0);
      return true;
    }
    const char c = src_[pos_];
    if (c == '-' || c == '+' || c == '.' || (c >= '0' && c <= '9')) {
      bool unusedNan = false;
      return ParseNumberAndPush(unusedNan);
    }
    return Fail("unsupported or non-data token in value");
  }

  bool ConsumeSeparatorOrEnd(bool& outDone) {
    SkipWs();
    if (PeekIs('}')) {
      ++pos_;
      outDone = true;
      return true;
    }
    if (PeekIs(',') || PeekIs(';')) {
      ++pos_;
      outDone = false;
      return true;
    }
    return Fail("expected ',' or '}' after table entry");
  }

  // NOLINTNEXTLINE(misc-no-recursion)
  bool ParseTableEntry(int tableIdx, int depth) {
    if (!ParseKeyAndPush()) return false;
    SkipWs();
    if (!ConsumeChar('=', "expected '=' after key")) return false;
    if (!ParseValueAndPush(depth)) return false;
    if (!CountNode()) return false;
    lua_rawset(L_, tableIdx);
    return true;
  }

  // NOLINTNEXTLINE(misc-no-recursion)
  bool ParseTableAndPush(int depth) {
    if (depth > limits_.maxDepth) {
      return Fail("table nesting exceeds " + std::to_string(limits_.maxDepth) + " levels");
    }
    if (!CountNode()) return false;
    if (!ConsumeChar('{', "expected '{'")) return false;
    if (lua_checkstack(L_, 6) == 0) {
      return Fail("Lua stack overflow");
    }

    lua_newtable(L_);
    const int tableIdx = lua_gettop(L_);

    while (true) {
      SkipWs();
      if (PeekIs('}')) {
        ++pos_;
        return true;
      }
      if (!ParseTableEntry(tableIdx, depth)) return false;
      bool done = false;
      if (!ConsumeSeparatorOrEnd(done)) return false;
      if (done) return true;
    }
  }

  lua_State* L_;
  std::string_view src_;
  std::size_t pos_{0};
  std::size_t nodes_{0};
  lua_table_serializer::DeserializeLimits limits_;
  std::string* error_;
};

}  // namespace

namespace lua_table_serializer {

bool Serialize(const sol::table& table, std::string& out, std::string* error) {
  std::string localError;
  if (error == nullptr) error = &localError;
  std::unordered_set<const void*> visited;
  return SerializeTable(table, out, error, 0, visited);
}

bool Deserialize(const sol::state_view& lua, std::string_view text, sol::table& outTable, std::string* error,
                 DeserializeLimits limits) {
  std::string localError;
  std::string* errOut = (error != nullptr) ? error : &localError;
  errOut->clear();

  if (text.size() > limits.maxBytes) {
    *errOut = "serialized table exceeds max byte limit";
    return false;
  }

  lua_State* L = lua.lua_state();
  const int initialTop = lua_gettop(L);
  CanonicalLuaParser parser(L, text, limits, errOut);
  if (!parser.ParseRoot()) {
    lua_settop(L, initialTop);
    return false;
  }
  outTable = sol::table(L, -1);
  lua_pop(L, 1);
  return true;
}

}  // namespace lua_table_serializer
