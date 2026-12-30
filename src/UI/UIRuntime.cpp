#include "UI/UIRuntime.h"

#include <SDL3/SDL.h>
#include <SDL3_ttf/SDL_ttf.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cmath>
#include <filesystem>
#include <iterator>
#include <sstream>
#include <unordered_set>
#include <utility>

#include "AssetManager/AssetManager.h"
#include "AssetManager/AssetPak.h"
#include "Components/CapsulePrimitiveComponent.h"
#include "Components/NameComponent.h"
#include "Components/SpriteComponent.h"
#include "Components/SquarePrimitiveComponent.h"
#include "Components/TextLabelComponent.h"
#include "Components/UIAnchorComponent.h"
#include "Components/UIButtonComponent.h"
#include "Components/UICanvasComponent.h"
#include "Components/UIClipComponent.h"
#include "Components/UIDropdownComponent.h"
#include "Components/UIFlexComponent.h"
#include "Components/UIFocusComponent.h"
#include "Components/UILayoutBoxComponent.h"
#include "Components/UINineSliceComponent.h"
#include "Components/UIOverlayPortalComponent.h"
#include "Components/UIRectComponent.h"
#include "Components/UIScrollComponent.h"
#include "Components/UIStyleStateComponent.h"
#include "Components/UITextInputComponent.h"
#include "Components/UITooltipComponent.h"
#include "Components/UIZIndexComponent.h"
#include "Components/ViewportInfo.h"
#include "ECS/Registry.h"
#include "Game/EngineContext.h"
#include "Game/GameConfig.h"
#include "General/Logger.h"
#include "General/Utf8Path.h"
#include "Lua/Bindings/TextLabelComponentLuaBinding.h"
#include "Lua/LuaSchemaRegistry.h"
#include "Renderer/SpriteRenderCache.h"
#include "Systems/UIButtonSystem.h"
#ifndef OCTARINE_SHIPPED
#include "UI/OxmlContract.h"
#endif

namespace {

namespace fs = std::filesystem;

std::string_view TrimSv(std::string_view sv) {
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front())) != 0) {
    sv.remove_prefix(1);
  }
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back())) != 0) {
    sv.remove_suffix(1);
  }
  return sv;
}

bool ParseBoolStr(std::string_view sv, bool fallback = false) {
  const std::string_view t = TrimSv(sv);
  if (t == "true" || t == "1" || t == "yes") return true;
  if (t == "false" || t == "0" || t == "no") return false;
  return fallback;
}

bool IsSimpleDotPath(std::string_view sv) {
  for (const char c : sv) {
    const auto uc = static_cast<unsigned char>(c);
    if (std::isalnum(uc) == 0 && c != '_' && c != '.') {
      return false;
    }
  }
  return !sv.empty();
}

sol::object GetPathValue(const sol::table& root, std::string_view path) {
  if (!root.valid()) return sol::lua_nil;
  sol::object current = root;
  std::size_t start = 0;
  while (start <= path.size() && current.is<sol::table>()) {
    const std::size_t dot = path.find('.', start);
    const std::string_view key =
        path.substr(start, dot == std::string_view::npos ? std::string_view::npos : dot - start);
    sol::table tbl = current.as<sol::table>();
    current = tbl.get<sol::object>(key);
    if (dot == std::string_view::npos) break;
    start = dot + 1;
  }
  return current;
}

void SetPathValue(sol::table& root, std::string_view path, const sol::object& value) {
  if (!root.valid() || path.empty()) return;
  sol::table current = root;
  std::size_t start = 0;
  while (start <= path.size()) {
    const std::size_t dot = path.find('.', start);
    if (dot == std::string_view::npos) {
      const std::string finalKey(path.substr(start));
      current[finalKey] = value;
      return;
    }
    const std::string segment(path.substr(start, dot - start));
    sol::object nextObj = current.get<sol::object>(segment);
    if (!nextObj.is<sol::table>()) {
      sol::state_view luaView(root.lua_state());
      sol::table created = luaView.create_table();
      current[segment] = created;
      nextObj = current.get<sol::object>(segment);
      if (!nextObj.is<sol::table>()) {
        return;
      }
    }
    current = nextObj.as<sol::table>();
    start = dot + 1;
  }
}

void CopyQuotedLiteral(std::string_view expr, std::size_t& i, std::string& out) {
  const char quote = expr[i];
  out.push_back(quote);
  ++i;
  while (i < expr.size()) {
    const char c = expr[i];
    out.push_back(c);
    if (c == '\\' && i + 1 < expr.size()) {
      out.push_back(expr[++i]);
    } else if (c == quote) {
      break;
    }
    ++i;
  }
}

std::string NormalizeLuaExpr(std::string_view expr) {
  std::string out;
  out.reserve(expr.size() + 4);
  for (std::size_t i = 0; i < expr.size(); ++i) {
    const char c = expr[i];
    if (c == '\'' || c == '"') {
      CopyQuotedLiteral(expr, i, out);
    } else if (c == '!' && (i + 1 >= expr.size() || expr[i + 1] != '=')) {
      out += "not ";
    } else if (i + 1 < expr.size() && c == '!' && expr[i + 1] == '=') {
      out += "~=";
      ++i;
    } else if (i + 1 < expr.size() && c == '&' && expr[i + 1] == '&') {
      out += " and ";
      ++i;
    } else if (i + 1 < expr.size() && c == '|' && expr[i + 1] == '|') {
      out += " or ";
      ++i;
    } else {
      out.push_back(c);
    }
  }
  return out;
}

bool IsIdentStart(const char c) {
  const auto uc = static_cast<unsigned char>(c);
  return std::isalpha(uc) != 0 || c == '_';
}

bool IsIdentCont(const char c) {
  const auto uc = static_cast<unsigned char>(c);
  return std::isalnum(uc) != 0 || c == '_';
}

bool IsLuaExprKeyword(std::string_view tok) {
  return tok == "and" || tok == "or" || tok == "not" || tok == "true" || tok == "false" || tok == "nil";
}

void SkipQuotedSpan(std::string_view expr, std::size_t& i) {
  const char quote = expr[i++];
  while (i < expr.size()) {
    if (expr[i] == '\\' && i + 1 < expr.size()) {
      i += 2;
      continue;
    }
    if (expr[i] == quote) break;
    ++i;
  }
}

void ExtractExprIdentifiers(std::string_view expr, std::unordered_set<std::string>& out) {
  for (std::size_t i = 0; i < expr.size(); ++i) {
    const char c = expr[i];
    if (c == '\'' || c == '"') {
      SkipQuotedSpan(expr, i);
      continue;
    }
    if (!IsIdentStart(c)) continue;
    const std::size_t start = i;
    while (i + 1 < expr.size() && IsIdentCont(expr[i + 1])) {
      ++i;
    }
    const std::string_view tok = expr.substr(start, i - start + 1);
    if (!IsLuaExprKeyword(tok)) {
      out.emplace(tok);
    }
  }
}

void ExtractInterpolatedIdentifiers(std::string_view raw, std::unordered_set<std::string>& out) {
  std::size_t i = 0;
  while (i < raw.size()) {
    const std::size_t open = raw.find('{', i);
    if (open == std::string_view::npos) break;
    const std::size_t close = raw.find('}', open + 1);
    if (close == std::string_view::npos) break;
    ExtractExprIdentifiers(raw.substr(open + 1, close - open - 1), out);
    i = close + 1;
  }
}

std::string LastDotPathSegment(std::string_view path) {
  const std::size_t dot = path.rfind('.');
  return std::string(dot == std::string_view::npos ? path : path.substr(dot + 1));
}

constexpr const char* kUiExprStateRegKey = "__octarine_ui_expr_state";
constexpr const char* kMountedViewsRegKey = "__octarine_mounted_views";
constexpr std::size_t kMaxCachedUiExpressions = 4096;

sol::table GetOrInitUiExprState(sol::state& lua) {
  sol::table reg = lua.registry();
  sol::object existing = reg.raw_get<sol::object>(kUiExprStateRegKey);
  if (existing.is<sol::table>()) {
    return existing.as<sol::table>();
  }

  sol::table state = lua.create_table();
  sol::table cache = lua.create_table();
  sol::table env = lua.create_table();
  sol::table meta = lua.create_table();
  meta.set_function("__index",
                    [state](const sol::table&, const std::string& key, const sol::this_state s) -> sol::object {
                      const sol::object activeScope = state.raw_get<sol::object>("scope");
                      if (activeScope.is<sol::table>()) {
                        const sol::object v = activeScope.as<sol::table>().get<sol::object>(key);
                        if (v.valid() && v != sol::lua_nil) return v;
                      }
                      sol::state_view sv(s);
                      return sv.globals().get<sol::object>(key);
                    });
  env[sol::metatable_key] = meta;
  state.raw_set("cache", cache);
  state.raw_set("env", env);
  state.raw_set("count", 0);
  reg.raw_set(kUiExprStateRegKey, state);
  return state;
}

sol::object CompileOrGetCachedUiExpr(sol::state& lua, sol::table& state, std::string_view trimmed) {
  sol::table cache = state.raw_get<sol::table>("cache");
  if (trimmed.find_first_of("!&|") == std::string_view::npos) {
    sol::object fastCached = cache.raw_get<sol::object>(trimmed);
    if (fastCached.valid() && fastCached != sol::lua_nil) {
      return fastCached;
    }
  }
  const std::string normExpr = NormalizeLuaExpr(trimmed);
  sol::object cached = cache.raw_get<sol::object>(normExpr);
  if (cached.valid() && cached != sol::lua_nil) {
    return cached;
  }

  const int count = state.raw_get_or("count", 0);
  if (std::cmp_greater_equal(count, kMaxCachedUiExpressions)) {
    cache = lua.create_table();
    state.raw_set("cache", cache);
    state.raw_set("count", 0);
  }

  lua_State* L = lua.lua_state();
  const std::string code = "return (" + normExpr + ")";
  if (luaL_loadbufferx(L, code.data(), code.size(), "=oxml_expr", "t") != LUA_OK) {
    lua_pop(L, 1);
    cache.raw_set(normExpr, false);
    state.raw_set("count", state.raw_get_or("count", 0) + 1);
    return sol::make_object(lua, false);
  }

  sol::table env = state.raw_get<sol::table>("env");
  env.push(L);
  lua_setupvalue(L, -2, 1);
  sol::protected_function fn(L, -1);
  lua_pop(L, 1);

  sol::object fnObj = sol::make_object(lua, fn);
  cache.raw_set(normExpr, fnObj);
  state.raw_set("count", state.raw_get_or("count", 0) + 1);
  return fnObj;
}

sol::object EvalBindingExpr(sol::state& lua, std::string_view rawExpr, const sol::table& scope) {
  const std::string_view trimmed = TrimSv(rawExpr);
  if (trimmed.empty()) return sol::lua_nil;
  if (IsSimpleDotPath(trimmed)) {
    return GetPathValue(scope, trimmed);
  }

  sol::table state = GetOrInitUiExprState(lua);
  const sol::object fnObj = CompileOrGetCachedUiExpr(lua, state, trimmed);
  if (!fnObj.is<sol::protected_function>()) {
    return sol::lua_nil;
  }

  const sol::object prevScope = state.raw_get<sol::object>("scope");
  state.raw_set("scope", scope);
  const sol::protected_function fn = fnObj.as<sol::protected_function>();
  const sol::protected_function_result res = fn();
  state.raw_set("scope", prevScope);

  if (!res.valid() || res.return_count() == 0) {
    return sol::lua_nil;
  }
  return res.get<sol::object>();
}

void AppendObjectAsString(const sol::object& obj, std::string& out) {
  if (!obj.valid() || obj == sol::lua_nil) return;
  if (obj.is<std::string>()) {
    out.append(obj.as<std::string_view>());
    return;
  }
  if (obj.is<bool>()) {
    out.append(obj.as<bool>() ? "true" : "false");
    return;
  }
  if (obj.is<double>()) {
    const double d = obj.as<double>();
    if (std::floor(d) == d && std::abs(d) < 1e12) {
      std::array<char, 32> buf{};
      const auto intVal = static_cast<long long>(d);
      const auto [ptr, ec] = std::to_chars(buf.data(), buf.data() + buf.size(), intVal);
      if (ec == std::errc{}) {
        out.append(buf.data(), static_cast<std::size_t>(ptr - buf.data()));
        return;
      }
    }
    std::ostringstream oss;
    oss << d;
    out.append(oss.str());
  }
}

std::string ObjectToString(const sol::object& obj) {
  std::string out;
  AppendObjectAsString(obj, out);
  return out;
}

bool ObjectToBool(const sol::object& obj) {
  if (!obj.valid() || obj == sol::lua_nil) return false;
  if (obj.is<bool>()) return obj.as<bool>();
  if (obj.is<double>()) return obj.as<double>() != 0.0;
  if (obj.is<std::string>()) {
    const std::string_view s = obj.as<std::string_view>();
    return !s.empty() && s != "false" && s != "0";
  }
  return true;
}

float ObjectToFloat(const sol::object& obj, float fallback = 0.0f) {
  if (!obj.valid() || obj == sol::lua_nil) return fallback;
  if (obj.is<double>()) return static_cast<float>(obj.as<double>());
  if (obj.is<std::string>()) {
    float v = fallback;
    OssParser::ParseFloat(obj.as<std::string_view>(), v);
    return v;
  }
  return fallback;
}

void EvalInterpolatedStringInto(sol::state& lua, std::string_view raw, const sol::table& scope, std::string& out) {
  out.clear();
  if (out.capacity() < raw.size()) {
    out.reserve(raw.size());
  }
  std::size_t i = 0;
  while (i < raw.size()) {
    const std::size_t open = raw.find('{', i);
    if (open == std::string_view::npos) {
      out.append(raw.substr(i));
      break;
    }
    const std::size_t close = raw.find('}', open + 1);
    if (close == std::string_view::npos) {
      out.append(raw.substr(i));
      break;
    }
    out.append(raw.substr(i, open - i));
    const std::string_view expr = raw.substr(open + 1, close - open - 1);
    AppendObjectAsString(EvalBindingExpr(lua, expr, scope), out);
    i = close + 1;
  }
}

std::string EvalInterpolatedString(sol::state& lua, std::string_view raw, const sol::table& scope) {
  std::string out;
  EvalInterpolatedStringInto(lua, raw, scope, out);
  return out;
}

FlexAlign ParseFlexAlignStr(std::string_view sv, FlexAlign fallback = FlexAlign::Start) {
  const std::string_view s = TrimSv(sv);
  if (s == "center") return FlexAlign::Center;
  if (s == "end" || s == "flex-end") return FlexAlign::End;
  if (s == "stretch") return FlexAlign::Stretch;
  if (s == "space-between" || s == "space_between") return FlexAlign::SpaceBetween;
  if (s == "space-around" || s == "space_around") return FlexAlign::SpaceAround;
  if (s == "start" || s == "flex-start") return FlexAlign::Start;
  return fallback;
}

FlexDirection ParseFlexDirStr(std::string_view sv, FlexDirection fallback = FlexDirection::Column) {
  const std::string_view s = TrimSv(sv);
  if (s == "row") return FlexDirection::Row;
  if (s == "column" || s == "col") return FlexDirection::Column;
  return fallback;
}

void ApplyDimensionProp(const std::map<std::string, std::string>& props, const std::string& key, float& outVal,
                        UIUnit& outUnit) {
  const auto it = props.find(key);
  if (it != props.end()) {
    OssParser::ParseDimension(it->second, outVal, outUnit);
  }
}

void ApplyFloatProp(const std::map<std::string, std::string>& props, const std::string& key, float& target) {
  const auto it = props.find(key);
  if (it != props.end()) {
    OssParser::ParseFloat(it->second, target);
  }
}

UILayoutBoxComponent BuildLayoutBoxFromStyle(const std::map<std::string, std::string>& props) {
  UILayoutBoxComponent box;
  ApplyDimensionProp(props, "width", box.width, box.widthUnit);
  ApplyDimensionProp(props, "height", box.height, box.heightUnit);
  ApplyDimensionProp(props, "min-width", box.minWidth, box.minWidthUnit);
  ApplyDimensionProp(props, "min-height", box.minHeight, box.minHeightUnit);
  ApplyDimensionProp(props, "max-width", box.maxWidth, box.maxWidthUnit);
  ApplyDimensionProp(props, "max-height", box.maxHeight, box.maxHeightUnit);

  if (const auto it = props.find("margin"); it != props.end()) {
    OssParser::ParseEdges(it->second, box.marginTop, box.marginRight, box.marginBottom, box.marginLeft);
  }
  ApplyFloatProp(props, "margin-top", box.marginTop);
  ApplyFloatProp(props, "margin-right", box.marginRight);
  ApplyFloatProp(props, "margin-bottom", box.marginBottom);
  ApplyFloatProp(props, "margin-left", box.marginLeft);

  if (const auto it = props.find("flex-grow"); it != props.end()) {
    float grow = 0.0f;
    if (OssParser::ParseFloat(it->second, grow) && grow > 0.0f) {
      if (box.widthUnit == UIUnit::Auto) {
        box.SetWidthFr(grow);
      }
      if (box.heightUnit == UIUnit::Auto) {
        box.SetHeightFr(grow);
      }
    }
  }
  return box;
}

void ApplyFirstMatchingFloatProp(const std::map<std::string, std::string>& props,
                                 std::initializer_list<const char*> keys, float& target) {
  for (const char* key : keys) {
    if (const auto it = props.find(key); it != props.end()) {
      OssParser::ParseFloat(it->second, target);
      return;
    }
  }
}

void ApplyFlexWrapAndColumnsProps(const std::map<std::string, std::string>& props, UIFlexComponent& flex) {
  float colsF = 0.0f;
  ApplyFirstMatchingFloatProp(props, {"columns", "grid-columns"}, colsF);
  if (colsF > 0.0f) {
    flex.columns = static_cast<std::uint16_t>(colsF);
    flex.wrap = true;
  }
  if (const auto it = props.find("flex-wrap"); it != props.end()) {
    const std::string_view fw = TrimSv(it->second);
    flex.wrap = (fw == "wrap" || ParseBoolStr(fw, flex.wrap));
  } else if (const auto wIt = props.find("wrap"); wIt != props.end()) {
    const std::string_view wv = TrimSv(wIt->second);
    if (wv == "wrap" || wv == "nowrap" || wv == "true" || wv == "false") {
      flex.wrap = (wv == "wrap" || wv == "true");
    }
  }
}

UIFlexComponent BuildFlexFromStyle(const std::map<std::string, std::string>& props, FlexDirection defaultDir,
                                   bool isGrid = false) {
  UIFlexComponent flex;
  flex.direction = defaultDir;
  flex.wrap = isGrid;
  if (const auto it = props.find("flex-direction"); it != props.end()) {
    flex.direction = ParseFlexDirStr(it->second, defaultDir);
  } else if (const auto dirIt = props.find("direction"); dirIt != props.end()) {
    flex.direction = ParseFlexDirStr(dirIt->second, defaultDir);
  }

  ApplyFirstMatchingFloatProp(props, {"gap", "spacing"}, flex.gap);
  ApplyFirstMatchingFloatProp(props, {"cross-gap", "row-gap", "column-gap"}, flex.crossGap);
  ApplyFlexWrapAndColumnsProps(props, flex);

  if (const auto it = props.find("padding"); it != props.end()) {
    OssParser::ParseEdges(it->second, flex.paddingTop, flex.paddingRight, flex.paddingBottom, flex.paddingLeft);
  }
  ApplyFloatProp(props, "padding-top", flex.paddingTop);
  ApplyFloatProp(props, "padding-right", flex.paddingRight);
  ApplyFloatProp(props, "padding-bottom", flex.paddingBottom);
  ApplyFloatProp(props, "padding-left", flex.paddingLeft);

  if (const auto it = props.find("align-items"); it != props.end()) {
    flex.align = ParseFlexAlignStr(it->second, flex.align);
  } else if (const auto alIt = props.find("align"); alIt != props.end()) {
    flex.align = ParseFlexAlignStr(alIt->second, flex.align);
  }

  if (const auto it = props.find("justify-content"); it != props.end()) {
    flex.justify = ParseFlexAlignStr(it->second, flex.justify);
  } else if (const auto jIt = props.find("justify"); jIt != props.end()) {
    flex.justify = ParseFlexAlignStr(jIt->second, flex.justify);
  }
  return flex;
}

bool ExtractBgColor(const std::map<std::string, std::string>& props, octarine::Color& outColor) {
  for (const char* key : {"background-color", "bg-color", "background"}) {
    if (const auto it = props.find(key); it != props.end()) {
      if (OssParser::ParseColor(it->second, outColor)) return true;
    }
  }
  return false;
}

bool ExtractTextColor(const std::map<std::string, std::string>& props, octarine::Color& outColor) {
  for (const char* key : {"text-color", "color"}) {
    if (const auto it = props.find(key); it != props.end()) {
      if (OssParser::ParseColor(it->second, outColor)) return true;
    }
  }
  return false;
}

void SetEntityChecked(Registry* reg, Entity entity, bool checked) {
  if (!reg->IsAlive(entity)) return;
  if (!reg->HasComponent<UIFocusComponent>(entity)) {
    reg->AddComponent(entity, UIFocusComponent{});
  }
  reg->GetComponent<UIFocusComponent>(entity).isChecked = checked;
}

bool IsEntityChecked(Registry* reg, Entity entity) {
  if (!reg->IsAlive(entity) || !reg->HasComponent<UIFocusComponent>(entity)) return false;
  return reg->GetComponent<UIFocusComponent>(entity).isChecked;
}

void SetEntityDisabled(Registry* reg, Entity entity, bool disabled) {
  if (!reg->IsAlive(entity)) return;
  if (!reg->HasComponent<UIFocusComponent>(entity)) {
    reg->AddComponent(entity, UIFocusComponent{});
  }
  auto& foc = reg->GetComponent<UIFocusComponent>(entity);
  foc.isDisabled = disabled;
  if (disabled) {
    foc.isFocused = false;
  }
  if (reg->HasComponent<UIButtonComponent>(entity)) {
    auto& btn = reg->GetComponent<UIButtonComponent>(entity);
    btn.isActive = !disabled && !foc.isInert;
    if (!btn.isActive) {
      btn.isHovered = false;
      btn.isPressed = false;
    }
  }
}

bool IsEntityDisabled(Registry* reg, Entity entity) {
  if (!reg->IsAlive(entity)) return false;
  if (reg->HasComponent<UIFocusComponent>(entity)) {
    return reg->GetComponent<UIFocusComponent>(entity).isDisabled;
  }
  if (reg->HasComponent<UIButtonComponent>(entity)) {
    return !reg->GetComponent<UIButtonComponent>(entity).isActive;
  }
  return false;
}

void SetEntityInert(Registry* reg, Entity entity, bool inert, bool forceFocusComponent = false) {
  if (!reg || !reg->IsAlive(entity)) return;
  const bool hasButton = reg->HasComponent<UIButtonComponent>(entity);
  const bool hasFocus = reg->HasComponent<UIFocusComponent>(entity);
  if (!hasButton && !hasFocus && !forceFocusComponent) return;
  if (!hasFocus) {
    UIFocusComponent foc{};
    foc.isFocusable = hasButton;
    reg->AddComponent(entity, foc);
  }
  auto& foc = reg->GetComponent<UIFocusComponent>(entity);
  foc.isInert = inert;
  if (inert) {
    foc.isFocused = false;
  }
  if (hasButton) {
    auto& btn = reg->GetComponent<UIButtonComponent>(entity);
    btn.isActive = !inert && !foc.isDisabled;
    if (inert) {
      btn.isHovered = false;
      btn.isPressed = false;
    }
  }
}

bool IsEntityInert(Registry* reg, Entity entity) {
  if (!reg || !reg->IsAlive(entity)) return false;
  std::optional<Entity> curr = entity;
  while (curr.has_value() && reg->IsAlive(*curr)) {
    if (reg->HasComponent<UIFocusComponent>(*curr) && reg->GetComponent<UIFocusComponent>(*curr).isInert) {
      return true;
    }
    curr = reg->GetParent(*curr);
  }
  return false;
}

void SetSubtreeInert(Registry* reg, Entity root, bool inert) {
  if (!reg || !reg->IsAlive(root)) return;
  std::vector<Entity> stack{root};
  while (!stack.empty()) {
    const Entity curr = stack.back();
    stack.pop_back();
    if (!reg->IsAlive(curr)) continue;
    SetEntityInert(reg, curr, inert, curr == root);
    reg->ForEachChild(curr, [&stack](const Entity child) { stack.push_back(child); });
  }
}

bool ParsePointerEventsBlocks(std::string_view raw) {
  const std::string_view v = TrimSv(raw);
  return v == "stop" || v == "block" || v == "all";
}

struct RadioGroupState {
  std::string bindPath{};
  std::string onChangeMethod{};
  std::string currentValue{};
  std::vector<std::pair<Entity, std::string>> buttons{};
};

struct SliderState {
  Entity entity{};
  float minVal = 0.0f;
  float maxVal = 1.0f;
  float step = 0.0f;
  float value = 0.0f;
  std::string bindPath{};
  std::string onChangeMethod{};
  std::vector<sol::protected_function> changeListeners{};
};

struct TransparentStringHash {
  using is_transparent = void;
  std::size_t operator()(const std::string_view sv) const noexcept { return std::hash<std::string_view>{}(sv); }
};

struct DirtyKeyBuffer {
  std::vector<std::string> storage{};
  std::size_t count = 0;

  void Reset() noexcept { count = 0; }
  [[nodiscard]] bool Empty() const noexcept { return count == 0; }
  [[nodiscard]] std::size_t Size() const noexcept { return count; }
  [[nodiscard]] std::string_view At(const std::size_t i) const noexcept { return storage[i]; }

  [[nodiscard]] bool Contains(const std::string_view key) const noexcept {
    for (std::size_t i = 0; i < count; ++i) {
      if (storage[i] == key) return true;
    }
    return false;
  }

  bool Add(const std::string_view key) {
    if (key.empty() || Contains(key)) return false;
    if (count < storage.size()) {
      storage[count].assign(key);
    } else {
      storage.emplace_back(key);
    }
    ++count;
    return true;
  }

  void ReleaseStorage() {
    storage.clear();
    storage.shrink_to_fit();
    count = 0;
  }
};

struct RefreshEntry {
  std::unordered_set<std::string> pendingDeps{};
  std::string producesKey{};
  std::function<void()> simpleFn{};
  std::function<void(DirtyKeyBuffer*)> dirtyFn{};
};

struct RefreshEntryList {
  std::vector<RefreshEntry> entries{};
  std::unordered_map<std::string, std::vector<std::size_t>, TransparentStringHash, std::equal_to<>> depIndex{};
  std::vector<std::size_t> wildcardIndices{};
  std::vector<RefreshEntry> pendingAdded{};
  std::vector<std::vector<RefreshEntry>> retiredBatches{};
  std::vector<std::size_t> candidateScratch{};
  std::vector<std::uint64_t> runStampScratch{};
  std::uint64_t mutationGeneration = 0;
  std::uint64_t currentRunStamp = 0;
  std::uint32_t dispatchDepth = 0;

  void Add(RefreshEntry entry) {
    if (dispatchDepth > 0) {
      pendingAdded.push_back(std::move(entry));
      ++mutationGeneration;
      return;
    }
    IndexAndAppend(std::move(entry));
    ++mutationGeneration;
  }

  void Clear() {
    if (dispatchDepth > 0) {
      if (!entries.empty()) {
        retiredBatches.push_back(std::move(entries));
      }
      entries.clear();
      pendingAdded.clear();
    } else {
      entries.clear();
      pendingAdded.clear();
      retiredBatches.clear();
    }
    depIndex.clear();
    wildcardIndices.clear();
    ++mutationGeneration;
  }

  void EndDispatchScopeNoThrow() noexcept {
    if (dispatchDepth == 0) return;
    --dispatchDepth;
    if (dispatchDepth == 0) {
      retiredBatches.clear();
    }
  }

  void FlushPendingAdded() {
    if (dispatchDepth > 0 || pendingAdded.empty()) return;
    auto added = std::move(pendingAdded);
    pendingAdded.clear();
    for (auto& e : added) {
      IndexAndAppend(std::move(e));
    }
    ++mutationGeneration;
  }

  void ClearImmediateNoThrow() noexcept {
    entries.clear();
    pendingAdded.clear();
    retiredBatches.clear();
    depIndex.clear();
    wildcardIndices.clear();
    candidateScratch.clear();
    runStampScratch.clear();
    ++mutationGeneration;
  }

  void ResetAllAndReleaseScratch() {
    Clear();
    candidateScratch.clear();
    runStampScratch.clear();
  }

 private:
  void IndexAndAppend(RefreshEntry entry) {
    const std::size_t idx = entries.size();
    if (entry.pendingDeps.empty()) {
      wildcardIndices.push_back(idx);
    } else {
      for (const std::string& dep : entry.pendingDeps) {
        depIndex[dep].push_back(idx);
      }
      entry.pendingDeps.clear();
    }
    entries.push_back(std::move(entry));
  }
};

struct RefreshDispatchGuard {
  RefreshEntryList& list;
  explicit RefreshDispatchGuard(RefreshEntryList& l) noexcept : list(l) { ++list.dispatchDepth; }
  ~RefreshDispatchGuard() noexcept { list.EndDispatchScopeNoThrow(); }
  RefreshDispatchGuard(const RefreshDispatchGuard&) = delete;
  RefreshDispatchGuard& operator=(const RefreshDispatchGuard&) = delete;
  RefreshDispatchGuard(RefreshDispatchGuard&&) = delete;
  RefreshDispatchGuard& operator=(RefreshDispatchGuard&&) = delete;
};

bool MatchesAnyDirtyKey(const std::vector<std::string>& deps, const DirtyKeyBuffer& dirtyKeys) {
  for (std::size_t i = 0; i < dirtyKeys.Size(); ++i) {
    const std::string_view key = dirtyKeys.At(i);
    for (const std::string& dep : deps) {
      if (dep == key) return true;
    }
  }
  return false;
}

const std::shared_ptr<const OssStylesheet>& EmptyStylesheet() {
  static const auto kEmpty = std::make_shared<const OssStylesheet>();
  return kEmpty;
}

const std::shared_ptr<const std::vector<std::string>>& EmptyAssetIdList() {
  static const auto kEmpty = std::make_shared<const std::vector<std::string>>();
  return kEmpty;
}

struct RepeaterRecord {
  Entity parentEntity{};
  OxmlNode itemTemplate{};
  OxmlEachClause clause{};
  std::vector<std::string> listDeps{};
  std::vector<Entity> spawnedEntities{};
  RefreshEntryList itemRefreshList{};
};

struct ChildOrderSlot {
  std::weak_ptr<RepeaterRecord> repeater{};
  Entity staticChild{};
  bool isRepeater{false};
};

sol::object LookupKeyInTable(const sol::table& tbl, const std::string_view key) {
  if (!tbl.valid()) return sol::lua_nil;
  sol::object v = tbl.get<sol::object>(key);
  return (v.valid() && v != sol::lua_nil) ? v : sol::object(sol::lua_nil);
}

struct UIViewInstance;

void LogIfLuaError(const sol::protected_function_result& res, const char* context) {
  if (!res.valid()) {
    const sol::error err = res;
    Logger::ErrorLua(std::string(context) + ": " + err.what());
  }
}

std::uint64_t RunFullRefreshEntries(const UIViewInstance& view, RefreshEntryList& list);
std::uint64_t RunIndexedRefreshEntries(const UIViewInstance& view, RefreshEntryList& list, DirtyKeyBuffer* dirtyKeys);

void PinMountedView(sol::state* lua, uint64_t viewId, const std::shared_ptr<UIViewInstance>& view);
void UnpinMountedView(sol::state* lua, uint64_t viewId);

struct UIViewInstance : std::enable_shared_from_this<UIViewInstance> {
  static constexpr std::uint32_t kMaxReentrantRefreshPasses = 16;

  UIRuntime* runtime{nullptr};
  uint64_t viewId{0};
  Entity rootEntity{};
  sol::table context{};
  sol::table params{};
  sol::table controller{};
  sol::table refsTable{};
  sol::table viewTable{};
  sol::table paramOverrides{};
  std::shared_ptr<const OssStylesheet> stylesheet{EmptyStylesheet()};
  std::vector<std::string> extraStyleSources{};
  std::unordered_map<std::string, std::shared_ptr<const OxmlDocument>> importedUses{};
#ifndef OCTARINE_SHIPPED
  std::shared_ptr<const OxmlDocument> document{};
#endif
  RefreshEntryList refreshList_{};
  RefreshEntryList* activeRefreshSink{nullptr};
  DirtyKeyBuffer dirtyKeyScratch_{};
  std::vector<std::string> pendingReentrantKeys_{};
  std::string evalTextScratch_{};
  std::vector<std::function<void()>> unmountFns{};
  std::unordered_map<EntityID, std::shared_ptr<SliderState>> sliders{};
  std::unordered_map<EntityID, std::vector<sol::protected_function>> changeCallbacks{};
  std::unordered_map<EntityID, std::vector<sol::protected_function>> submitCallbacks{};
  std::unordered_map<EntityID, std::vector<ChildOrderSlot>> parentChildSlots{};
  std::vector<Entity> inertSubtreeRoots{};
  std::vector<std::string> acquiredAssetIds{};
  bool isMounted = true;
  bool isBuildingTree = false;
  bool isRefreshing = false;
  bool pendingFullRefresh = false;
  bool isInert = false;

  [[nodiscard]] bool IsActiveOrBuilding() const { return isMounted && (isBuildingTree || IsCurrentlyMounted()); }

  struct BuildingTreeGuard {
    UIViewInstance& view;
    explicit BuildingTreeGuard(UIViewInstance& v) : view(v) { view.isBuildingTree = true; }
    ~BuildingTreeGuard() { view.isBuildingTree = false; }
    BuildingTreeGuard(const BuildingTreeGuard&) = delete;
    BuildingTreeGuard& operator=(const BuildingTreeGuard&) = delete;
    BuildingTreeGuard(BuildingTreeGuard&&) = delete;
    BuildingTreeGuard& operator=(BuildingTreeGuard&&) = delete;
  };

  void SetInert(const bool inert) {
    isInert = inert;
    if (!IsCurrentlyMounted()) return;
    SetSubtreeInert(runtime->GetRegistry(), rootEntity, inert);
    if (!inert) {
      for (const Entity subRoot : inertSubtreeRoots) {
        if (runtime->GetRegistry()->IsAlive(subRoot)) {
          SetSubtreeInert(runtime->GetRegistry(), subRoot, true);
        }
      }
    }
  }

  // Mutates inertSubtreeRoots; clang-tidy false-positives when macOS SDK headers fail to parse std::vector<Entity>.
  // NOLINTNEXTLINE(readability-make-member-function-const)
  void SetRefSubtreeInert(const Entity entity, const bool inert) {
    std::erase(inertSubtreeRoots, entity);
    if (inert) {
      inertSubtreeRoots.push_back(entity);
    }
    if (!IsCurrentlyMounted()) return;
    SetSubtreeInert(runtime->GetRegistry(), entity, inert || isInert);
  }

  void AddRefreshFn(std::function<void()> fn, std::unordered_set<std::string> deps = {}, std::string producesKey = {}) {
    auto& target = (activeRefreshSink != nullptr) ? *activeRefreshSink : refreshList_;
    target.Add(RefreshEntry{
        .pendingDeps = std::move(deps),
        .producesKey = std::move(producesKey),
        .simpleFn = std::move(fn),
        .dirtyFn = {},
    });
  }

  void AddRefreshEntry(RefreshEntry entry) {
    auto& target = (activeRefreshSink != nullptr) ? *activeRefreshSink : refreshList_;
    target.Add(std::move(entry));
  }

  [[nodiscard]] sol::table MakeScope(const sol::table& localVars = sol::lua_nil) const {
    sol::state& lua = *runtime->GetLua();
    sol::table scope = lua.create_table();
    sol::table meta = lua.create_table();
    const std::weak_ptr<const UIViewInstance> weakSelf = weak_from_this();
    meta.set_function("__index", [weakSelf, localVars](const sol::table&, const std::string_view key) -> sol::object {
      if (const sol::object v = LookupKeyInTable(localVars, key); v != sol::lua_nil) return v;
      const auto self = weakSelf.lock();
      if (!self) return sol::lua_nil;
      if (const sol::object v = LookupKeyInTable(self->context, key); v != sol::lua_nil) return v;
      return LookupKeyInTable(self->params, key);
    });
    scope[sol::metatable_key] = meta;
    return scope;
  }

  void InvokeController(const std::string& methodName, const sol::object& arg1 = sol::lua_nil) {
    if (methodName.empty() || !controller.valid()) return;
    std::string resolvedMethod = methodName;
    const size_t paren = resolvedMethod.find('(');
    if (paren != std::string::npos) {
      resolvedMethod = resolvedMethod.substr(0, paren);
    }
    sol::object fnObj = controller.get<sol::object>(resolvedMethod);
    if (!fnObj.is<sol::protected_function>()) {
      fnObj = controller.get<sol::object>(methodName);
    }
    if (!fnObj.is<sol::protected_function>()) return;
    sol::protected_function fn = fnObj.as<sol::protected_function>();
    const auto res = arg1.valid() && arg1 != sol::lua_nil ? fn(controller, arg1, viewTable) : fn(controller, viewTable);
    if (!res.valid()) {
      const sol::error err = res;
      Logger::Error("UI controller '" + resolvedMethod + "' error: " + err.what());
    }
  }

  [[nodiscard]] bool IsCurrentlyMounted() const {
    if (!isMounted || runtime == nullptr) return false;
    const Registry* reg = runtime->GetRegistry();
    return reg != nullptr && reg->IsAlive(rootEntity);
  }

  void SyncInertAfterRefresh() {
    if (!IsCurrentlyMounted()) return;
    if (isInert) {
      SetSubtreeInert(runtime->GetRegistry(), rootEntity, true);
    } else if (!inertSubtreeRoots.empty()) {
      Registry* reg = runtime->GetRegistry();
      std::erase_if(inertSubtreeRoots, [reg](const Entity e) { return !reg->IsAlive(e); });
      for (const Entity subRoot : inertSubtreeRoots) {
        SetSubtreeInert(reg, subRoot, true);
      }
    }
  }

  void QueueReentrantRefreshKey(const std::string_view changedKey) {
    if (changedKey.empty()) {
      pendingFullRefresh = true;
      return;
    }
    if (pendingFullRefresh || pendingReentrantKeys_.size() >= kMaxReentrantRefreshPasses) {
      return;
    }
    if (std::ranges::find(pendingReentrantKeys_, changedKey) == pendingReentrantKeys_.end()) {
      pendingReentrantKeys_.emplace_back(changedKey);
    }
  }

  void ExecuteSingleRefreshPass(const std::string_view changedKey) {
    std::uint64_t evaluated = 0;
    const bool isFull = changedKey.empty();
    if (isFull) {
      evaluated = RunFullRefreshEntries(*this, refreshList_);
    } else {
      dirtyKeyScratch_.Reset();
      dirtyKeyScratch_.Add(changedKey);
      evaluated = RunIndexedRefreshEntries(*this, refreshList_, &dirtyKeyScratch_);
    }
    if (runtime != nullptr) {
      runtime->RecordReactiveRefresh(isFull, evaluated);
    }
  }

  void DrainPendingReentrantRefreshes() {
    std::uint32_t passes = 0;
    while (IsCurrentlyMounted() && passes < kMaxReentrantRefreshPasses) {
      if (pendingFullRefresh) {
        pendingFullRefresh = false;
        pendingReentrantKeys_.clear();
        ExecuteSingleRefreshPass({});
        ++passes;
        continue;
      }
      if (pendingReentrantKeys_.empty()) {
        break;
      }
      std::string nextKey = std::move(pendingReentrantKeys_.front());
      pendingReentrantKeys_.erase(pendingReentrantKeys_.begin());
      ExecuteSingleRefreshPass(nextKey);
      ++passes;
    }
    pendingFullRefresh = false;
    pendingReentrantKeys_.clear();
  }

  void RefreshKey(const std::string_view changedKey) {
    if (!IsCurrentlyMounted()) {
      isMounted = false;
      return;
    }
    if (isRefreshing) {
      QueueReentrantRefreshKey(changedKey);
      return;
    }

    const auto self = shared_from_this();
    isRefreshing = true;
    struct RefreshScopeGuard {
      UIViewInstance& view;
      explicit RefreshScopeGuard(UIViewInstance& v) noexcept : view(v) {}
      ~RefreshScopeGuard() noexcept {
        view.isRefreshing = false;
        view.pendingFullRefresh = false;
        view.pendingReentrantKeys_.clear();
        if (!view.isMounted && view.refreshList_.dispatchDepth == 0) {
          view.refreshList_.ClearImmediateNoThrow();
        }
      }
      RefreshScopeGuard(const RefreshScopeGuard&) = delete;
      RefreshScopeGuard& operator=(const RefreshScopeGuard&) = delete;
      RefreshScopeGuard(RefreshScopeGuard&&) = delete;
      RefreshScopeGuard& operator=(RefreshScopeGuard&&) = delete;
    } guard(*this);

    ExecuteSingleRefreshPass(changedKey);
    if (pendingFullRefresh || !pendingReentrantKeys_.empty()) {
      DrainPendingReentrantRefreshes();
    }
    SyncInertAfterRefresh();
  }

  void Refresh() { RefreshKey(""); }

  static void BlurDetachedTextInput(Registry* reg) {
    if (auto* uiButtons = reg->TryGet<UIButtonSystem>()) {
      if (!uiButtons->HasActiveTextInput() && uiButtons->IsPlatformTextInputActive()) {
        uiButtons->BlurTextInput();
      }
    }
  }

  void Unmount() {
    if (!isMounted) return;
    const auto self = shared_from_this();
    isMounted = false;
    InvokeController("on_unmount");
    for (auto& fn : unmountFns) {
      fn();
    }
    unmountFns.clear();
    refreshList_.ResetAllAndReleaseScratch();
    dirtyKeyScratch_.ReleaseStorage();
    pendingReentrantKeys_.clear();
    pendingFullRefresh = false;
    evalTextScratch_.clear();
    sliders.clear();
    changeCallbacks.clear();
    submitCallbacks.clear();
    parentChildSlots.clear();
    inertSubtreeRoots.clear();
    if (runtime != nullptr && !acquiredAssetIds.empty()) {
      if (AssetManager* am = runtime->GetAssetManager()) {
        am->ReleaseAll(acquiredAssetIds);
      }
      acquiredAssetIds.clear();
    }
    Registry* reg = runtime != nullptr ? runtime->GetRegistry() : nullptr;
    if (reg != nullptr) {
      if (reg->IsAlive(rootEntity)) {
        reg->BlamEntity(rootEntity);
      }
      BlurDetachedTextInput(reg);
    }
    if (runtime != nullptr) {
      UnpinMountedView(runtime->GetLua(), viewId);
    }
    context = sol::lua_nil;
    params = sol::lua_nil;
    controller = sol::lua_nil;
    refsTable = sol::lua_nil;
    viewTable = sol::lua_nil;
    paramOverrides = sol::lua_nil;
  }
};

void CollectCandidatesForMultiDirtyKeys(const RefreshEntryList& list, const DirtyKeyBuffer& dirtyKeys,
                                        std::vector<std::size_t>& outCandidates) {
  outCandidates.assign(list.wildcardIndices.begin(), list.wildcardIndices.end());
  for (std::size_t i = 0; i < dirtyKeys.Size(); ++i) {
    const auto it = list.depIndex.find(dirtyKeys.At(i));
    if (it != list.depIndex.end()) {
      outCandidates.insert(outCandidates.end(), it->second.begin(), it->second.end());
    }
  }
  if (outCandidates.size() > 1) {
    std::ranges::sort(outCandidates);
    outCandidates.erase(std::ranges::unique(outCandidates).begin(), outCandidates.end());
  }
}

void CollectCandidatesForDirtyKeys(const RefreshEntryList& list, const DirtyKeyBuffer& dirtyKeys,
                                   std::vector<std::size_t>& outCandidates) {
  outCandidates.clear();
  if (dirtyKeys.Size() == 1) {
    const auto it = list.depIndex.find(dirtyKeys.At(0));
    const bool hasDep = (it != list.depIndex.end() && !it->second.empty());
    const bool hasWild = !list.wildcardIndices.empty();
    if (!hasDep && !hasWild) return;
    if (hasDep && !hasWild) {
      outCandidates.assign(it->second.begin(), it->second.end());
      return;
    }
    if (!hasDep) {
      outCandidates.assign(list.wildcardIndices.begin(), list.wildcardIndices.end());
      return;
    }
    outCandidates.reserve(it->second.size() + list.wildcardIndices.size());
    std::set_union(it->second.begin(), it->second.end(), list.wildcardIndices.begin(), list.wildcardIndices.end(),
                   std::back_inserter(outCandidates));
    return;
  }
  CollectCandidatesForMultiDirtyKeys(list, dirtyKeys, outCandidates);
}

void AppendProducedKeyCandidates(const RefreshEntryList& list, const std::string_view producedKey,
                                 const std::uint64_t stamp, std::vector<std::size_t>& candidates,
                                 const std::size_t tailStart) {
  const auto it = list.depIndex.find(producedKey);
  if (it == list.depIndex.end() || it->second.empty()) return;
  bool addedAny = false;
  for (const std::size_t depIdx : it->second) {
    if (depIdx < list.runStampScratch.size() && list.runStampScratch[depIdx] != stamp) {
      candidates.push_back(depIdx);
      addedAny = true;
    }
  }
  if (addedAny && tailStart < candidates.size()) {
    auto tailBegin = candidates.begin() + static_cast<std::ptrdiff_t>(tailStart);
    std::sort(tailBegin, candidates.end());
    candidates.erase(std::unique(tailBegin, candidates.end()), candidates.end());
  }
}

void InvokeRefreshEntry(const RefreshEntry& entry, DirtyKeyBuffer* dirtyKeys) {
  if (entry.dirtyFn) {
    entry.dirtyFn(dirtyKeys);
  } else if (entry.simpleFn) {
    entry.simpleFn();
  }
}

std::uint64_t RunFullRefreshEntries(const UIViewInstance& view, RefreshEntryList& list) {
  list.FlushPendingAdded();
  std::uint64_t evaluated = 0;
  {
    const RefreshDispatchGuard guard(list);
    const std::uint64_t startGen = list.mutationGeneration;
    const std::size_t count = list.entries.size();
    for (std::size_t i = 0; i < count; ++i) {
      if (!view.IsActiveOrBuilding() || list.mutationGeneration != startGen) {
        break;
      }
      InvokeRefreshEntry(list.entries[i], nullptr);
      ++evaluated;
    }
  }
  list.FlushPendingAdded();
  return evaluated;
}

bool CanContinueRefreshDispatch(const UIViewInstance& view, const RefreshEntryList& list,
                                const std::uint64_t startGen) {
  return view.IsActiveOrBuilding() && list.mutationGeneration == startGen;
}

std::uint64_t ExecuteCandidateBatch(const UIViewInstance& view, RefreshEntryList& list, DirtyKeyBuffer* dirtyKeys,
                                    std::vector<std::size_t>& candidates) {
  const RefreshDispatchGuard guard(list);
  const std::uint64_t startGen = list.mutationGeneration;
  if (list.runStampScratch.size() < list.entries.size()) {
    list.runStampScratch.resize(list.entries.size(), 0);
  }
  const std::uint64_t stamp = ++list.currentRunStamp;

  std::uint64_t evaluated = 0;
  for (std::size_t pos = 0; pos < candidates.size(); ++pos) {
    if (!CanContinueRefreshDispatch(view, list, startGen)) {
      return evaluated;
    }
    const std::size_t idx = candidates[pos];
    if (idx >= list.entries.size() || list.runStampScratch[idx] == stamp) {
      continue;
    }
    list.runStampScratch[idx] = stamp;

    const RefreshEntry& entry = list.entries[idx];
    InvokeRefreshEntry(entry, dirtyKeys);
    ++evaluated;

    if (!CanContinueRefreshDispatch(view, list, startGen)) {
      return evaluated;
    }
    if (!entry.producesKey.empty() && dirtyKeys->Add(entry.producesKey)) {
      AppendProducedKeyCandidates(list, entry.producesKey, stamp, candidates, pos + 1);
    }
  }
  return evaluated;
}

std::uint64_t RunIndexedRefreshEntries(const UIViewInstance& view, RefreshEntryList& list, DirtyKeyBuffer* dirtyKeys) {
  if (dirtyKeys == nullptr) {
    return RunFullRefreshEntries(view, list);
  }
  list.FlushPendingAdded();
  if (list.entries.empty()) {
    return 0;
  }

  std::vector<std::size_t> localCandidates;
  std::vector<std::size_t>& candidates = (list.dispatchDepth == 0) ? list.candidateScratch : localCandidates;
  CollectCandidatesForDirtyKeys(list, *dirtyKeys, candidates);
  if (candidates.empty()) {
    return 0;
  }

  const std::uint64_t evaluated = ExecuteCandidateBatch(view, list, dirtyKeys, candidates);
  list.FlushPendingAdded();
  return evaluated;
}

std::shared_ptr<UIViewInstance> LockActiveView(const std::weak_ptr<UIViewInstance>& weakView) {
  auto v = weakView.lock();
  if (!v || !v->IsActiveOrBuilding()) return nullptr;
  return v;
}

std::shared_ptr<UIViewInstance> LockMountedView(const std::weak_ptr<UIViewInstance>& weakView) {
  auto v = weakView.lock();
  if (!v || !v->IsCurrentlyMounted()) return nullptr;
  return v;
}

void PinMountedView(sol::state* lua, const uint64_t viewId, const std::shared_ptr<UIViewInstance>& view) {
  if (lua == nullptr || viewId == 0) return;
  sol::table reg = lua->registry();
  sol::object tblObj = reg.raw_get<sol::object>(kMountedViewsRegKey);
  sol::table tbl = tblObj.is<sol::table>() ? tblObj.as<sol::table>() : lua->create_table();
  if (!tblObj.is<sol::table>()) {
    reg.raw_set(kMountedViewsRegKey, tbl);
  }
  tbl.raw_set(viewId, view);
}

void UnpinMountedView(sol::state* lua, const uint64_t viewId) {
  if (lua == nullptr || viewId == 0) return;
  sol::table reg = lua->registry();
  sol::object tblObj = reg.raw_get<sol::object>(kMountedViewsRegKey);
  if (tblObj.is<sol::table>()) {
    tblObj.as<sol::table>().raw_set(viewId, sol::lua_nil);
  }
}

constexpr const char* kStyleAttrs[] = {
    "width",
    "height",
    "min-width",
    "min-height",
    "max-width",
    "max-height",
    "padding",
    "padding-top",
    "padding-right",
    "padding-bottom",
    "padding-left",
    "margin",
    "margin-top",
    "margin-right",
    "margin-bottom",
    "margin-left",
    "gap",
    "spacing",
    "cross-gap",
    "row-gap",
    "column-gap",
    "columns",
    "grid-columns",
    "flex-wrap",
    "direction",
    "flex-direction",
    "align",
    "align-items",
    "justify",
    "justify-content",
    "background-color",
    "bg-color",
    "background",
    "border-color",
    "border-width",
    "text-color",
    "color",
    "fill-color",
    "track-color",
    "font",
    "slice",
    "overflow",
    "clip",
    "flex-grow",
    "text-align",
    "wrap",
    "text-wrap",
    "white-space",
    "wrap-width",
    "sound-hover",
    "sound-click",
    "sound-press",
    "sound-focus",
    "shadow-color",
    "shadow-offset",
    "outline",
    "outline-color",
    "outline-width",
    "outline-thickness",
    "text-outline",
    "text-outline-color",
    "text-outline-width",
    "pointer-events",
    "material-id",
    "material",
    "text-material-id",
};

std::uint8_t ParseMaterialIdAttr(std::string_view raw) noexcept {
  const std::string_view trimmed = TrimSv(raw);
  if (trimmed.empty() || trimmed == "nil" || trimmed == "false" || trimmed == "none") {
    return 0;
  }
  float parsed = 0.0f;
  if (!OssParser::ParseFloat(trimmed, parsed)) {
    return 0;
  }
  return static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(parsed)), 0, 255));
}

bool HasMaterialStyleSetting(const OxmlNode& node, const OssResolvedStyle& resolved, const char* keyA,
                             const char* keyB = nullptr) {
  return resolved.Has(keyA) || node.HasAttr(keyA) || (keyB != nullptr && (resolved.Has(keyB) || node.HasAttr(keyB)));
}

std::string ResolveMaterialStyleAttr(const OxmlNode& node, const OssResolvedStyle& resolved, const char* keyA,
                                     const char* keyB = nullptr) {
  if (resolved.Has(keyA)) return resolved.Get(keyA);
  if (keyB != nullptr && resolved.Has(keyB)) return resolved.Get(keyB);
  if (node.HasAttr(keyA)) return node.GetAttr(keyA);
  return keyB != nullptr ? node.GetAttr(keyB) : std::string{};
}

void ApplySurfaceMaterialId(Registry* r, Entity entity, const OxmlNode& node, const std::uint8_t matId) {
  if (r->HasComponent<SpriteComponent>(entity)) {
    r->GetComponent<SpriteComponent>(entity).materialId = matId;
  }
  if (r->HasComponent<SquarePrimitiveComponent>(entity)) {
    r->GetComponent<SquarePrimitiveComponent>(entity).materialId = matId;
  }
  if (node.tag == "Label" && r->HasComponent<TextLabelComponent>(entity)) {
    r->GetComponent<TextLabelComponent>(entity).materialId = matId;
  }
}

void ApplyResolvedMaterialId(Registry* r, Entity entity, const OxmlNode& node, const OssResolvedStyle& resolved) {
  if (r == nullptr || !r->IsAlive(entity)) return;
  if (HasMaterialStyleSetting(node, resolved, "material-id", "material")) {
    const std::uint8_t matId = ParseMaterialIdAttr(ResolveMaterialStyleAttr(node, resolved, "material-id", "material"));
    ApplySurfaceMaterialId(r, entity, node, matId);
  }
  if (HasMaterialStyleSetting(node, resolved, "text-material-id") && r->HasComponent<TextLabelComponent>(entity)) {
    const std::string rawTextMat = ResolveMaterialStyleAttr(node, resolved, "text-material-id");
    r->GetComponent<TextLabelComponent>(entity).materialId = ParseMaterialIdAttr(rawTextMat);
  }
}

std::vector<std::string> ResolveNodeClasses(const OxmlNode& node, const sol::table& scope, sol::state& lua) {
  const std::string rawClass = node.GetAttr("class");
  const std::string evalClass =
      OxmlParser::ContainsBinding(rawClass) ? EvalInterpolatedString(lua, rawClass, scope) : rawClass;
  return OssParser::SplitClassList(evalClass);
}

bool HasDynamicStyleOrClassBinding(const OxmlNode& node) {
  if (OxmlParser::ContainsBinding(node.GetAttr("class")) || OxmlParser::ContainsBinding(node.GetAttr("style"))) {
    return true;
  }
  return std::ranges::any_of(kStyleAttrs, [&node](const char* key) {
    const auto it = node.attributes.find(key);
    return it != node.attributes.end() && OxmlParser::ContainsBinding(it->second);
  });
}

std::map<std::string, std::string> CollectInlineStyleProps(const OxmlNode& node, const sol::table& scope,
                                                           sol::state& lua) {
  std::map<std::string, std::string> props;
  if (node.HasAttr("style")) {
    const std::string rawStyle = node.GetAttr("style");
    const std::string evalStyle =
        OxmlParser::ContainsBinding(rawStyle) ? EvalInterpolatedString(lua, rawStyle, scope) : rawStyle;
    props = OssParser::ParseInlineStyle(evalStyle);
  }
  for (const char* key : kStyleAttrs) {
    const auto it = node.attributes.find(key);
    if (it == node.attributes.end()) continue;
    if (OxmlParser::ContainsBinding(it->second)) {
      props[key] = EvalInterpolatedString(lua, it->second, scope);
    } else {
      props[key] = it->second;
    }
  }
  return props;
}

void AttachCommonComponents(Registry* reg, Entity entity, const OxmlNode& node, const OssResolvedStyle& resolved) {
  UIRectComponent rect{};
  rect.blocksPointer = ParsePointerEventsBlocks(node.GetAttr("pointer-events", resolved.Get("pointer-events")));
  reg->AddComponent(entity, rect);
  UILayoutBoxComponent box = BuildLayoutBoxFromStyle(resolved.base);
  if (node.tag == "Canvas" && !resolved.Has("width") && !node.HasAttr("width")) {
    box.SetWidthPercent(100.0f);
  }
  if (node.tag == "Canvas" && !resolved.Has("height") && !node.HasAttr("height")) {
    box.SetHeightPercent(100.0f);
  }
  reg->AddComponent(entity, box);

  if (node.HasAttr("id")) {
    reg->AddComponent(entity, NameComponent(node.GetAttr("id")));
  }
  if (resolved.Has("z-index") || node.HasAttr("z-index")) {
    float zf = 0.0f;
    if (OssParser::ParseFloat(resolved.Get("z-index", node.GetAttr("z-index")), zf)) {
      reg->AddComponent(entity, UIZIndexComponent{static_cast<int>(zf)});
    }
  }
  if (resolved.HasPseudoStates()) {
    reg->AddComponent(entity, resolved.BuildStyleStateComponent());
  }
}

void AttachVisualBackground(Registry* reg, Entity entity, const OxmlNode& node, const OssResolvedStyle& resolved) {
  octarine::Color bg{0, 0, 0, 0};
  const bool hasBg = ExtractBgColor(resolved.base, bg);
  octarine::Color border{0, 0, 0, 0};
  const bool hasBorder = OssParser::ParseColor(resolved.Get("border-color"), border);
  float borderWidth = 0.0f;
  OssParser::ParseFloat(resolved.Get("border-width"), borderWidth);

  if (hasBg || hasBorder || borderWidth > 0.0f || resolved.HasPseudoStates()) {
    SquarePrimitiveComponent sq;
    sq.color = hasBg ? bg : octarine::Color{0, 0, 0, 0};
    sq.borderColor = hasBorder ? border : sq.color;
    sq.borderThickness = borderWidth;
    reg->AddComponent(entity, sq);
  }

  std::string spriteId = node.GetAttr("sprite", resolved.Get("sprite"));
  if (spriteId.empty() && node.tag == "Image") {
    spriteId = node.GetAttr("src");
  }
  if (!spriteId.empty() && !OxmlParser::ContainsBinding(spriteId)) {
    SpriteComponent sp(spriteId, 0.0f, 0.0f, 0, true);
    reg->AddComponent(entity, sp);
  }
  const std::string sliceStr = node.GetAttr("slice", resolved.Get("slice"));
  if (!sliceStr.empty()) {
    UINineSliceComponent ns;
    if (OssParser::ParseSlice4(sliceStr, ns.left, ns.top, ns.right, ns.bottom)) {
      reg->AddComponent(entity, ns);
    }
  }
}

void ConfigureLabelWrapping(const OxmlNode& node, const OssResolvedStyle& resolved, TextLabelComponent& lbl) {
  const std::string wrapStr = node.GetAttr("wrap", resolved.Get("wrap", resolved.Get("text-wrap")));
  const std::string wsStr = resolved.Get("white-space");
  const std::string wrapWStr = node.GetAttr("wrap-width", resolved.Get("wrap-width"));

  if (wrapStr == "false" || wrapStr == "0" || wrapStr == "nowrap" || wsStr == "nowrap") {
    lbl.wrapToRect = false;
    lbl.wrapWidth = 0;
    return;
  }

  float explicitWrapPx = 0.0f;
  if (!wrapWStr.empty() && OssParser::ParseFloat(wrapWStr, explicitWrapPx) && explicitWrapPx > 0.0f) {
    lbl.wrapWidth = static_cast<int>(explicitWrapPx);
    lbl.wrapToRect = true;
    return;
  }
  if (!wrapStr.empty() && OssParser::ParseFloat(wrapStr, explicitWrapPx) && explicitWrapPx > 0.0f && wrapStr != "1") {
    lbl.wrapWidth = static_cast<int>(explicitWrapPx);
    lbl.wrapToRect = true;
    return;
  }
  if (ParseBoolStr(wrapStr, false) || wrapStr == "wrap" || wsStr == "normal" || wsStr == "pre-wrap") {
    lbl.wrapToRect = true;
  }
  if (node.tag == "Label") {
    float maxVal = 0.0f;
    UIUnit maxUnit = UIUnit::Auto;
    if (OssParser::ParseDimension(resolved.Get("max-width"), maxVal, maxUnit) && maxUnit == UIUnit::Px &&
        maxVal > 0.0f) {
      lbl.wrapToRect = true;
      if (lbl.wrapWidth <= 0) lbl.wrapWidth = static_cast<int>(maxVal);
    }
  }
}

void ApplyLabelShadowEffects(const OssResolvedStyle& resolved, TextLabelComponent& lbl) {
  lbl.shadowColor = octarine::Color{0, 0, 0, 200};
  lbl.shadowOffset = glm::vec2{0.0f, 0.0f};

  const std::string shadowColStr = resolved.Get("shadow-color");
  if (!shadowColStr.empty()) {
    octarine::Color sc{0, 0, 0, 200};
    if (OssParser::ParseColor(shadowColStr, sc)) {
      lbl.shadowColor = sc;
    }
  }
  const std::string shadowOffStr = resolved.Get("shadow-offset");
  if (!shadowOffStr.empty()) {
    float offX = 0.0f;
    float offY = 0.0f;
    float unusedB = 0.0f;
    float unusedL = 0.0f;
    if (OssParser::ParseEdges(shadowOffStr, offX, offY, unusedB, unusedL)) {
      lbl.shadowOffset = glm::vec2(offX, offY);
    }
  }
}

void ApplyOutlineWidthToken(const std::string& outWidthStr, TextLabelComponent& lbl) {
  if (outWidthStr == "false" || outWidthStr == "0" || outWidthStr == "none") {
    lbl.outlineWidth = 0.0f;
    return;
  }
  if (outWidthStr == "true") {
    lbl.outlineWidth = 1.0f;
    return;
  }
  float ow = 0.0f;
  if (OssParser::ParseFloat(outWidthStr, ow)) {
    lbl.outlineWidth = std::max(0.0f, ow);
    return;
  }
  octarine::Color oc{0, 0, 0, 255};
  if (OssParser::ParseColor(outWidthStr, oc)) {
    lbl.outlineColor = oc;
    lbl.outlineWidth = oc.a > 0 ? 1.0f : 0.0f;
  }
}

void ApplyLabelOutlineEffects(const OssResolvedStyle& resolved, TextLabelComponent& lbl) {
  lbl.outlineColor = octarine::Color{0, 0, 0, 255};
  lbl.outlineWidth = 0.0f;

  const std::string outColStr = resolved.Get("outline-color", resolved.Get("text-outline-color"));
  bool hasOutlineColor = false;
  if (!outColStr.empty()) {
    octarine::Color oc{0, 0, 0, 255};
    if (OssParser::ParseColor(outColStr, oc)) {
      lbl.outlineColor = oc;
      hasOutlineColor = (oc.a > 0);
    }
  }

  std::string outWidthStr =
      resolved.Get("outline-width", resolved.Get("outline-thickness", resolved.Get("text-outline-width")));
  if (outWidthStr.empty()) {
    outWidthStr = resolved.Get("outline", resolved.Get("text-outline"));
  }
  if (!outWidthStr.empty()) {
    ApplyOutlineWidthToken(outWidthStr, lbl);
  } else if (hasOutlineColor) {
    lbl.outlineWidth = 1.0f;
  }
}

void ConfigureLabelEffects(const OssResolvedStyle& resolved, TextLabelComponent& lbl) {
  ApplyLabelShadowEffects(resolved, lbl);
  ApplyLabelOutlineEffects(resolved, lbl);
}

void ConfigureLabelEntity(Registry* reg, Entity entity, const OxmlNode& node, const OssResolvedStyle& resolved,
                          const sol::table& scope, sol::state& lua) {
  const std::string rawText = node.GetAttr("text");
  const std::string initialText =
      OxmlParser::ContainsBinding(rawText) ? EvalInterpolatedString(lua, rawText, scope) : rawText;
  const std::string fontId = node.GetAttr("font", resolved.Get("font", "default-16"));
  octarine::Color textColor{255, 255, 255, 255};
  ExtractTextColor(resolved.base, textColor);

  const bool centered = (node.tag == "Button" || resolved.Get("text-align") == "center");
  const TextAlign hAlign = centered ? TextAlign::Center : TextAlign::Start;
  const TextAlign vAlign = centered ? TextAlign::Center : TextAlign::Start;
  TextLabelComponent lbl({0.0f, 0.0f}, 0, initialText, fontId, textColor, true, hAlign, vAlign);
  ConfigureLabelWrapping(node, resolved, lbl);
  ConfigureLabelEffects(resolved, lbl);
  reg->AddComponent(entity, lbl);
}

std::string StripStyleQuotes(std::string_view raw) {
  std::string_view v = TrimSv(raw);
  if (v.size() >= 2 && ((v.front() == '"' && v.back() == '"') || (v.front() == '\'' && v.back() == '\''))) {
    v = TrimSv(v.substr(1, v.size() - 2));
  }
  return std::string(v);
}

std::string LookupStyleProp(const std::map<std::string, std::string>& props, const std::string& key) {
  const auto it = props.find(key);
  return it != props.end() ? StripStyleQuotes(it->second) : "";
}

void ApplyButtonSounds(const OxmlNode& node, const OssResolvedStyle& resolved, UIButtonComponent& btn) {
  std::string hover = StripStyleQuotes(node.GetAttr("sound-hover", resolved.Get("sound-hover")));
  if (hover.empty()) hover = LookupStyleProp(resolved.hover, "sound-hover");
  if (hover.empty()) hover = LookupStyleProp(resolved.hover, "sound");
  if (hover == "none") hover.clear();

  std::string click = StripStyleQuotes(node.GetAttr(
      "sound-click", node.GetAttr("sound-press", resolved.Get("sound-click", resolved.Get("sound-press")))));
  if (click.empty()) click = LookupStyleProp(resolved.press, "sound-click");
  if (click.empty()) click = LookupStyleProp(resolved.press, "sound-press");
  if (click.empty()) click = LookupStyleProp(resolved.press, "sound");
  if (click == "none") click.clear();

  std::string focus = StripStyleQuotes(node.GetAttr("sound-focus", resolved.Get("sound-focus")));
  if (focus.empty()) focus = LookupStyleProp(resolved.focus, "sound-focus");
  if (focus.empty()) focus = LookupStyleProp(resolved.focus, "sound");
  if (focus == "none") focus.clear();

  btn.hoverSound = std::move(hover);
  btn.clickSound = std::move(click);
  btn.focusSound = std::move(focus);
}

void ApplyButtonInputAttrs(const OxmlNode& node, UIButtonComponent& btn) {
  btn.key = node.GetAttr("key");
  btn.controllerButton = node.GetAttr("gamepad", node.GetAttr("gamepad-button", node.GetAttr("controller-button")));
  btn.action = node.GetAttr("action");
}

sol::protected_function MakeControllerItemCallback(const std::shared_ptr<UIViewInstance>& view,
                                                   const std::string& methodName, const sol::table& scope,
                                                   sol::state& lua) {
  if (methodName.empty()) return sol::lua_nil;
  std::weak_ptr<UIViewInstance> weakView = view;
  return lua
      .create_table_with("fn",
                         [weakView, methodName = methodName, scope = scope]() {
                           if (auto v = weakView.lock()) {
                             sol::object itemArg = LookupKeyInTable(scope, "item");
                             if (itemArg == sol::lua_nil) {
                               itemArg = LookupKeyInTable(scope, "__item");
                             }
                             v->InvokeController(methodName, itemArg);
                           }
                         })
      .get<sol::protected_function>("fn");
}

void ApplyButtonFocusAttr(const std::shared_ptr<UIViewInstance>& view, const OxmlNode& node, UIButtonComponent& btn,
                          const sol::table& scope, sol::state& lua) {
  if (node.HasAttr("on-focus")) {
    btn.focusFunction = MakeControllerItemCallback(view, node.GetAttr("on-focus"), scope, lua);
  }
}

bool IsFocusableEntity(Registry* r, const Entity entity) {
  if (!r || !r->IsAlive(entity) || !r->HasComponent<UIFocusComponent>(entity)) return false;
  if (r->HasComponent<UIRectComponent>(entity) && !r->GetComponent<UIRectComponent>(entity).visible) return false;
  const auto& foc = r->GetComponent<UIFocusComponent>(entity);
  return foc.isFocusable && !foc.isDisabled && !foc.isInert;
}

bool SubtreeHasFocus(Registry* r, const Entity root) {
  if (!r || !r->IsAlive(root)) return false;
  std::vector<Entity> stack{root};
  while (!stack.empty()) {
    const Entity cur = stack.back();
    stack.pop_back();
    if (!r->IsAlive(cur)) continue;
    if (r->HasComponent<UIFocusComponent>(cur) && r->GetComponent<UIFocusComponent>(cur).isFocused) {
      return true;
    }
    const auto& children = r->GetChildren(cur);
    stack.insert(stack.end(), children.begin(), children.end());
  }
  return false;
}

// Depth-first tree scan bounded by UI hierarchy depth.
// NOLINTNEXTLINE(misc-no-recursion)
std::optional<Entity> FindFirstFocusableInSubtree(Registry* r, const Entity root) {
  if (!r || !r->IsAlive(root)) return std::nullopt;
  if (r->HasComponent<UIRectComponent>(root) && !r->GetComponent<UIRectComponent>(root).visible) {
    return std::nullopt;
  }
  if (IsFocusableEntity(r, root)) return root;
  for (const Entity child : r->GetChildren(root)) {
    if (const auto found = FindFirstFocusableInSubtree(r, child)) {
      return found;
    }
  }
  return std::nullopt;
}

void FocusEntitySafe(Registry* r, const Entity target, const bool fireFocusCallback = true) {
  if (!r || !r->IsAlive(target)) return;
  if (auto* btnSys = r->TryGet<UIButtonSystem>()) {
    btnSys->SetFocus(target, fireFocusCallback);
  } else if (r->HasComponent<UIFocusComponent>(target)) {
    auto q = r->CreateQuery<UIFocusComponent>();
    q->Update();
    q->ForEach([target](const Entity e, UIFocusComponent& foc) {
      foc.isFocused = (e == target && foc.isFocusable && !foc.isDisabled && !foc.isInert);
    });
  }
}

void ConfigureInteractiveFocus(Registry* reg, Entity entity, const OxmlNode& node, const OssResolvedStyle& resolved) {
  UIFocusComponent focus;
  if (reg->HasComponent<UIFocusComponent>(entity)) {
    focus = reg->GetComponent<UIFocusComponent>(entity);
  }
  focus.isFocusable = ParseBoolStr(node.GetAttr("focusable", resolved.Get("focusable", "true")), true);
  if (node.HasAttr("tab-index")) {
    float ti = 0.0f;
    if (OssParser::ParseFloat(node.GetAttr("tab-index"), ti)) {
      focus.tabIndex = static_cast<int>(ti);
    }
  }
  reg->AddComponent(entity, focus);
}

void ConfigureButtonEntity(const std::shared_ptr<UIViewInstance>& view, Entity entity, const OxmlNode& node,
                           const OssResolvedStyle& resolved, const sol::table& scope) {
  Registry* reg = view->runtime->GetRegistry();
  sol::state& lua = *view->runtime->GetLua();

  octarine::Color bg{42, 34, 62, 255};
  ExtractBgColor(resolved.base, bg);
  octarine::Color border{90, 75, 130, 255};
  OssParser::ParseColor(resolved.Get("border-color"), border);
  float bw = 1.0f;
  OssParser::ParseFloat(resolved.Get("border-width", "1"), bw);
  if (!reg->HasComponent<SquarePrimitiveComponent>(entity)) {
    SquarePrimitiveComponent sq;
    sq.color = bg;
    sq.borderColor = border;
    sq.borderThickness = bw;
    reg->AddComponent(entity, sq);
  } else {
    auto& sq = reg->GetComponent<SquarePrimitiveComponent>(entity);
    if (sq.color.a == 0 && sq.borderThickness <= 0.0f) {
      sq.color = bg;
      sq.borderColor = border;
      sq.borderThickness = bw;
    }
  }
  if (node.HasAttr("text") || !node.innerText.empty()) {
    ConfigureLabelEntity(reg, entity, node, resolved, scope, lua);
  }

  const bool isDisabled = ParseBoolStr(node.GetAttr("disabled", resolved.Get("disabled", "false")), false);
  UIButtonComponent btn;
  btn.isActive = !isDisabled;
  ApplyButtonInputAttrs(node, btn);
  btn.clickFunction = MakeControllerItemCallback(view, node.GetAttr("on-click"), scope, lua);
  ApplyButtonFocusAttr(view, node, btn, scope, lua);

  ApplyButtonSounds(node, resolved, btn);
  reg->AddComponent(entity, btn);
  ConfigureInteractiveFocus(reg, entity, node, resolved);
  SetEntityDisabled(reg, entity, isDisabled);
}

void ConfigureProgressBarEntity(Registry* reg, Entity entity, const OxmlNode& node, const OssResolvedStyle& resolved,
                                const sol::table& scope, sol::state& lua) {
  octarine::Color fillColor{6, 214, 160, 255};
  const std::string rawFillColor =
      node.GetAttr("fill-color", resolved.Get("fill-color", node.GetAttr("color", resolved.Get("color"))));
  if (!OssParser::ParseColor(rawFillColor, fillColor)) {
    ExtractBgColor(resolved.base, fillColor);
  }
  octarine::Color trackColor{25, 22, 36, 220};
  OssParser::ParseColor(node.GetAttr("track-color", resolved.Get("track-color")), trackColor);
  octarine::Color borderColor{80, 75, 105, 255};
  OssParser::ParseColor(resolved.Get("border-color"), borderColor);
  float borderWidth = 1.0f;
  OssParser::ParseFloat(resolved.Get("border-width", "1"), borderWidth);

  float val = 1.0f;
  const std::string rawVal = node.GetAttr("value", "1.0");
  std::string expr;
  if (OxmlParser::IsPureBinding(rawVal, expr)) {
    val = ObjectToFloat(EvalBindingExpr(lua, expr, scope), 0.0f);
  } else {
    OssParser::ParseFloat(rawVal, val);
  }
  val = std::clamp(val, 0.0f, 1.0f);

  SquarePrimitiveComponent sq;
  sq.color = fillColor;
  sq.trackColor = trackColor;
  sq.borderColor = borderColor;
  sq.borderThickness = borderWidth;
  sq.fillRatio = val;
  reg->AddComponent(entity, sq);

  if (node.HasAttr("text")) {
    ConfigureLabelEntity(reg, entity, node, resolved, scope, lua);
    reg->GetComponent<TextLabelComponent>(entity).hAlign = TextAlign::Center;
    reg->GetComponent<TextLabelComponent>(entity).vAlign = TextAlign::Center;
  }
}

void EnsureDefaultCheckedStyle(Registry* reg, Entity entity) {
  if (!reg->HasComponent<UIStyleStateComponent>(entity)) {
    reg->AddComponent(entity, UIStyleStateComponent{});
  }
  auto& st = reg->GetComponent<UIStyleStateComponent>(entity);
  if (!st.checked.HasBg()) {
    st.checked.SetBg(octarine::Color{255, 209, 102, 255});
  }
  if (!st.checked.HasBorder()) {
    st.checked.SetBorder(octarine::Color{255, 235, 150, 255});
  }
}

void EnsureToggleBaseVisuals(Registry* reg, Entity entity, const OxmlNode& node, const OssResolvedStyle& resolved,
                             const sol::table& scope, sol::state& lua) {
  octarine::Color bg{38, 32, 54, 255};
  ExtractBgColor(resolved.base, bg);
  octarine::Color border{100, 90, 140, 255};
  OssParser::ParseColor(resolved.Get("border-color"), border);
  if (!reg->HasComponent<SquarePrimitiveComponent>(entity)) {
    SquarePrimitiveComponent sq;
    sq.color = bg;
    sq.borderColor = border;
    sq.borderThickness = 1.0f;
    reg->AddComponent(entity, sq);
  } else {
    auto& sq = reg->GetComponent<SquarePrimitiveComponent>(entity);
    if (sq.color.a == 0 && sq.borderThickness <= 0.0f) {
      sq.color = bg;
      sq.borderColor = border;
      sq.borderThickness = 1.0f;
    }
  }
  if (node.HasAttr("text") || !node.innerText.empty()) {
    ConfigureLabelEntity(reg, entity, node, resolved, scope, lua);
  }
  EnsureDefaultCheckedStyle(reg, entity);
  ConfigureInteractiveFocus(reg, entity, node, resolved);
}

bool ResolveInitialToggleChecked(const std::shared_ptr<UIViewInstance>& view, const OxmlNode& node,
                                 const std::string& bindPath, const sol::table& scope, sol::state& lua) {
  if (!bindPath.empty() && view->context.valid()) {
    return ObjectToBool(GetPathValue(view->context, bindPath));
  }
  if (!node.HasAttr("checked")) {
    return false;
  }
  const std::string rawChk = node.GetAttr("checked");
  std::string expr;
  if (OxmlParser::IsPureBinding(rawChk, expr)) {
    return ObjectToBool(EvalBindingExpr(lua, expr, scope));
  }
  return ParseBoolStr(rawChk, false);
}

void HandleToggleClick(const std::shared_ptr<UIViewInstance>& v, Entity entity, const std::string& bindPath,
                       const std::string& onChangeMethod) {
  Registry* r = v->runtime->GetRegistry();
  if (!r->IsAlive(entity)) return;
  const bool nextChecked = !IsEntityChecked(r, entity);
  SetEntityChecked(r, entity, nextChecked);
  sol::object valObj = sol::make_object(*v->runtime->GetLua(), nextChecked);
  if (!bindPath.empty() && v->context.valid()) {
    SetPathValue(v->context, bindPath, valObj);
    v->RefreshKey(LastDotPathSegment(bindPath));
  }
  v->InvokeController(onChangeMethod, valObj);
  if (!v->IsCurrentlyMounted()) return;
  if (const auto it = v->changeCallbacks.find(entity.id); it != v->changeCallbacks.end()) {
    const auto cbs = it->second;
    for (const auto& cb : cbs) {
      if (!v->IsCurrentlyMounted()) break;
      LogIfLuaError(cb(nextChecked), "UI toggle on-change");
    }
  }
}

void ConfigureToggleEntity(const std::shared_ptr<UIViewInstance>& view, Entity entity, const OxmlNode& node,
                           const OssResolvedStyle& resolved, const sol::table& scope) {
  Registry* reg = view->runtime->GetRegistry();
  sol::state& lua = *view->runtime->GetLua();
  EnsureToggleBaseVisuals(reg, entity, node, resolved, scope, lua);

  const bool isDisabled = ParseBoolStr(node.GetAttr("disabled", resolved.Get("disabled", "false")), false);
  const std::string bindPath = node.GetAttr("bind-value");
  const std::string onChangeMethod = node.GetAttr("on-change");
  SetEntityChecked(reg, entity, ResolveInitialToggleChecked(view, node, bindPath, scope, lua));

  UIButtonComponent btn;
  btn.isActive = !isDisabled;
  ApplyButtonInputAttrs(node, btn);
  std::weak_ptr<UIViewInstance> weakView = view;
  btn.clickFunction = lua.create_table_with("fn",
                                            [weakView, entity, bindPath = bindPath, onChangeMethod = onChangeMethod]() {
                                              if (auto v = weakView.lock()) {
                                                HandleToggleClick(v, entity, bindPath, onChangeMethod);
                                              }
                                            })
                          .get<sol::protected_function>("fn");

  ApplyButtonSounds(node, resolved, btn);
  ApplyButtonFocusAttr(view, node, btn, scope, lua);
  reg->AddComponent(entity, btn);
  SetEntityDisabled(reg, entity, isDisabled);

  if (!bindPath.empty()) {
    std::unordered_set<std::string> deps;
    ExtractExprIdentifiers(bindPath, deps);
    view->AddRefreshFn(
        [weakView, entity, bindPath = bindPath]() {
          auto v = LockActiveView(weakView);
          if (!v || !v->context.valid()) return;
          SetEntityChecked(v->runtime->GetRegistry(), entity, ObjectToBool(GetPathValue(v->context, bindPath)));
        },
        std::move(deps));
  }
}

void HandleRadioButtonClick(const std::shared_ptr<UIViewInstance>& v, Entity entity, const std::string& optionValue,
                            const std::shared_ptr<RadioGroupState>& radioGroup, const std::string& onClickMethod) {
  Registry* r = v->runtime->GetRegistry();
  sol::object valObj = sol::make_object(*v->runtime->GetLua(), optionValue);

  if (radioGroup != nullptr) {
    radioGroup->currentValue = optionValue;
    for (const auto& [btnEnt, btnVal] : radioGroup->buttons) {
      SetEntityChecked(r, btnEnt, btnEnt.id == entity.id);
    }
    if (!radioGroup->bindPath.empty() && v->context.valid()) {
      SetPathValue(v->context, radioGroup->bindPath, valObj);
      v->RefreshKey(LastDotPathSegment(radioGroup->bindPath));
    }
    v->InvokeController(radioGroup->onChangeMethod, valObj);
  } else {
    SetEntityChecked(r, entity, true);
  }

  v->InvokeController(onClickMethod, valObj);
  if (!v->IsCurrentlyMounted()) return;
  if (const auto it = v->changeCallbacks.find(entity.id); it != v->changeCallbacks.end()) {
    const auto cbs = it->second;
    for (const auto& cb : cbs) {
      if (!v->IsCurrentlyMounted()) break;
      LogIfLuaError(cb(optionValue), "UI radio on-change");
    }
  }
}

void ConfigureRadioButtonEntity(const std::shared_ptr<UIViewInstance>& view, Entity entity, const OxmlNode& node,
                                const OssResolvedStyle& resolved, const sol::table& scope,
                                const std::shared_ptr<RadioGroupState>& radioGroup) {
  Registry* reg = view->runtime->GetRegistry();
  sol::state& lua = *view->runtime->GetLua();
  EnsureToggleBaseVisuals(reg, entity, node, resolved, scope, lua);

  const std::string optionValue = node.GetAttr("value", node.GetAttr("text"));
  const bool isDisabled = ParseBoolStr(node.GetAttr("disabled", resolved.Get("disabled", "false")), false);
  const bool initialChecked = (radioGroup != nullptr && radioGroup->currentValue == optionValue) ||
                              ParseBoolStr(node.GetAttr("checked"), false);
  SetEntityChecked(reg, entity, initialChecked);

  if (radioGroup != nullptr) {
    radioGroup->buttons.emplace_back(entity, optionValue);
  }

  const std::string onClickMethod = node.GetAttr("on-click");
  UIButtonComponent btn;
  btn.isActive = !isDisabled;
  ApplyButtonInputAttrs(node, btn);
  std::weak_ptr<UIViewInstance> weakView = view;
  btn.clickFunction =
      lua.create_table_with(
             "fn",
             [weakView, entity, optionValue = optionValue, radioGroup = radioGroup, onClickMethod = onClickMethod]() {
               if (auto v = weakView.lock()) {
                 HandleRadioButtonClick(v, entity, optionValue, radioGroup, onClickMethod);
               }
             })
          .get<sol::protected_function>("fn");

  ApplyButtonSounds(node, resolved, btn);
  ApplyButtonFocusAttr(view, node, btn, scope, lua);
  reg->AddComponent(entity, btn);
  SetEntityDisabled(reg, entity, isDisabled);
}

void UpdateSliderVisuals(Registry* reg, const SliderState& st) {
  if (!reg->IsAlive(st.entity) || !reg->HasComponent<SquarePrimitiveComponent>(st.entity)) return;
  const float span = std::max(0.0001f, st.maxVal - st.minVal);
  const float norm = std::clamp((st.value - st.minVal) / span, 0.0f, 1.0f);
  reg->GetComponent<SquarePrimitiveComponent>(st.entity).fillRatio = norm;
}

void SetSliderValue(const std::shared_ptr<UIViewInstance>& view, const std::shared_ptr<SliderState>& st, float newVal,
                    bool notify) {
  if (st->step > 0.0f) {
    newVal = st->minVal + std::round((newVal - st->minVal) / st->step) * st->step;
  }
  st->value = std::clamp(newVal, st->minVal, st->maxVal);
  UpdateSliderVisuals(view->runtime->GetRegistry(), *st);
  if (!notify) return;

  sol::object valObj = sol::make_object(*view->runtime->GetLua(), st->value);
  if (!st->bindPath.empty() && view->context.valid()) {
    SetPathValue(view->context, st->bindPath, valObj);
    view->RefreshKey(LastDotPathSegment(st->bindPath));
  }
  view->InvokeController(st->onChangeMethod, valObj);
  if (!view->IsCurrentlyMounted()) return;
  const auto listeners = st->changeListeners;
  for (const auto& cb : listeners) {
    if (!view->IsCurrentlyMounted()) break;
    LogIfLuaError(cb(st->value), "UI slider on-change");
  }
}

float ResolveInitialSliderValue(const std::shared_ptr<UIViewInstance>& view, const OxmlNode& node,
                                const SliderState& st, const sol::table& scope, sol::state& lua) {
  float val = st.minVal;
  if (!st.bindPath.empty() && view->context.valid()) {
    val = ObjectToFloat(GetPathValue(view->context, st.bindPath), st.minVal);
  } else if (node.HasAttr("value")) {
    const std::string rawVal = node.GetAttr("value");
    std::string expr;
    if (OxmlParser::IsPureBinding(rawVal, expr)) {
      val = ObjectToFloat(EvalBindingExpr(lua, expr, scope), st.minVal);
    } else {
      OssParser::ParseFloat(rawVal, val);
    }
  }
  return std::clamp(val, st.minVal, st.maxVal);
}

void HandleSliderClick(const std::shared_ptr<UIViewInstance>& v, const std::shared_ptr<SliderState>& st) {
  Registry* r = v->runtime->GetRegistry();
  if (!r->IsAlive(st->entity) || !r->HasComponent<UIRectComponent>(st->entity)) return;
  const auto& rect = r->GetComponent<UIRectComponent>(st->entity);
  float mx = 0.0f;
  float my = 0.0f;
  SDL_GetMouseState(&mx, &my);
  const auto* viewport = r->TryGet<ViewportInfo>();
  const auto* config = r->TryGet<GameConfig>();
  if (viewport != nullptr && config != nullptr) {
    const glm::vec2 transformed = viewport->TransformCoordinates(mx, my, config->windowWidth, config->windowHeight);
    mx = transformed.x;
    my = transformed.y;
  }
  const float w = rect.Width();
  float nextVal = st->value;
  if (w > 0.0f && mx >= rect.left && mx <= rect.right && my >= rect.top && my <= rect.bottom) {
    const float t = std::clamp((mx - rect.left) / w, 0.0f, 1.0f);
    nextVal = st->minVal + t * (st->maxVal - st->minVal);
  } else {
    const float stepAmt = st->step > 0.0f ? st->step : (st->maxVal - st->minVal) * 0.1f;
    nextVal = (st->value + stepAmt > st->maxVal) ? st->minVal : (st->value + stepAmt);
  }
  SetSliderValue(v, st, nextVal, true);
}

void ConfigureSliderEntity(const std::shared_ptr<UIViewInstance>& view, Entity entity, const OxmlNode& node,
                           const OssResolvedStyle& resolved, const sol::table& scope) {
  Registry* reg = view->runtime->GetRegistry();
  sol::state& lua = *view->runtime->GetLua();

  auto st = std::make_shared<SliderState>();
  st->entity = entity;
  OssParser::ParseFloat(node.GetAttr("min", "0"), st->minVal);
  OssParser::ParseFloat(node.GetAttr("max", "1"), st->maxVal);
  OssParser::ParseFloat(node.GetAttr("step", "0"), st->step);
  st->bindPath = node.GetAttr("bind-value");
  st->onChangeMethod = node.GetAttr("on-change");
  st->value = ResolveInitialSliderValue(view, node, *st, scope, lua);

  octarine::Color fillColor{255, 209, 102, 255};
  if (!OssParser::ParseColor(node.GetAttr("color", resolved.Get("color")), fillColor)) {
    ExtractBgColor(resolved.base, fillColor);
  }
  octarine::Color trackColor{25, 22, 36, 220};
  OssParser::ParseColor(node.GetAttr("track-color", resolved.Get("track-color")), trackColor);
  octarine::Color borderColor{90, 80, 120, 255};
  OssParser::ParseColor(resolved.Get("border-color"), borderColor);

  SquarePrimitiveComponent sq;
  sq.color = fillColor;
  sq.trackColor = trackColor;
  sq.borderColor = borderColor;
  sq.borderThickness = 1.0f;
  reg->AddComponent(entity, sq);
  UpdateSliderVisuals(reg, *st);

  view->sliders[entity.id] = st;

  const bool isDisabled = ParseBoolStr(node.GetAttr("disabled", resolved.Get("disabled", "false")), false);
  UIButtonComponent btn;
  btn.isActive = !isDisabled;
  std::weak_ptr<UIViewInstance> weakView = view;
  btn.clickFunction = lua.create_table_with("fn",
                                            [weakView, st]() {
                                              if (auto v = weakView.lock()) {
                                                HandleSliderClick(v, st);
                                              }
                                            })
                          .get<sol::protected_function>("fn");
  btn.stepFunction = lua.create_table_with("fn",
                                           [weakView, st](const float dir) {
                                             if (auto v = weakView.lock()) {
                                               const float stepAmt =
                                                   st->step > 0.0f ? st->step : (st->maxVal - st->minVal) * 0.05f;
                                               SetSliderValue(v, st, st->value + dir * stepAmt, true);
                                             }
                                           })
                         .get<sol::protected_function>("fn");

  ApplyButtonInputAttrs(node, btn);
  ApplyButtonSounds(node, resolved, btn);
  ApplyButtonFocusAttr(view, node, btn, scope, lua);
  reg->AddComponent(entity, btn);
  ConfigureInteractiveFocus(reg, entity, node, resolved);
  SetEntityDisabled(reg, entity, isDisabled);

  if (!st->bindPath.empty()) {
    std::unordered_set<std::string> deps;
    ExtractExprIdentifiers(st->bindPath, deps);
    view->AddRefreshFn(
        [weakView, st]() {
          auto v = LockActiveView(weakView);
          if (!v || !v->context.valid()) return;
          const float boundVal = ObjectToFloat(GetPathValue(v->context, st->bindPath), st->value);
          SetSliderValue(v, st, boundVal, false);
        },
        std::move(deps));
  }
}

void SetEntityVisibility(Registry* r, Entity entity, bool vis) {
  if (!r->IsAlive(entity)) return;
  if (r->HasComponent<UIRectComponent>(entity)) {
    r->GetComponent<UIRectComponent>(entity).visible = vis;
  }
  if (r->HasComponent<UILayoutBoxComponent>(entity)) {
    r->GetComponent<UILayoutBoxComponent>(entity).visible = vis;
  }
}

void EnsureDefaultWidgetBackground(Registry* reg, const Entity entity, const octarine::Color bg,
                                   const octarine::Color border) {
  if (reg->HasComponent<SquarePrimitiveComponent>(entity) || reg->HasComponent<SpriteComponent>(entity)) return;
  SquarePrimitiveComponent sq;
  sq.color = bg;
  sq.borderColor = border;
  sq.borderThickness = 1.0f;
  reg->AddComponent(entity, sq);
}

void SyncTextInputLabelVisual(Registry* reg, const Entity entity, const UITextInputComponent& ti) {
  if (!reg || !reg->IsAlive(entity)) return;
  const Entity lblEnt =
      (ti.textEntity.GetId() != static_cast<std::uint32_t>(-1) && reg->IsAlive(ti.textEntity)) ? ti.textEntity : entity;
  if (!reg->IsAlive(lblEnt) || !reg->HasComponent<TextLabelComponent>(lblEnt)) return;
  auto& lbl = reg->GetComponent<TextLabelComponent>(lblEnt);
  UITextInputDisplay display = ti.FormatDisplay();
  lbl.text = std::move(display.text);
  lbl.color = display.color;
}

void ApplyTooltipPortalDefaults(Registry* reg, const Entity portalEnt, const Entity anchorEnt,
                                const OssResolvedStyle& resolved) {
  UIOverlayPortalComponent portal;
  portal.anchorEntity = anchorEnt;
  portal.anchorMode = UIOverlayAnchorMode::NearPointerOrAnchor;
  portal.overlayLayer = UIOverlayPortalComponent::kDefaultTooltipLayer;
  portal.offsetX = 12.0f;
  portal.offsetY = 16.0f;
  portal.active = false;
  if (reg->HasComponent<UIOverlayPortalComponent>(portalEnt)) {
    reg->GetComponent<UIOverlayPortalComponent>(portalEnt) = portal;
  } else {
    reg->AddComponent(portalEnt, portal);
  }
  if (!reg->HasComponent<UIFlexComponent>(portalEnt)) {
    UIFlexComponent flex = BuildFlexFromStyle(resolved.base, FlexDirection::Column, false);
    if (flex.paddingLeft == 0.0f && flex.paddingRight == 0.0f) {
      flex.paddingLeft = 8.0f;
      flex.paddingRight = 8.0f;
    }
    if (flex.paddingTop == 0.0f && flex.paddingBottom == 0.0f) {
      flex.paddingTop = 5.0f;
      flex.paddingBottom = 5.0f;
    }
    reg->AddComponent(portalEnt, flex);
  }
  EnsureDefaultWidgetBackground(reg, portalEnt, octarine::Color{20, 18, 28, 240}, octarine::Color{110, 98, 140, 255});
}

void AttachTooltipAttribute(const std::shared_ptr<UIViewInstance>& view, const Entity targetEntity,
                            const OxmlNode& node, const sol::table& scope) {
  if (!node.HasAttr("tooltip")) return;
  Registry* reg = view->runtime->GetRegistry();
  sol::state& lua = *view->runtime->GetLua();

  const std::string rawTip = node.GetAttr("tooltip");
  const std::string evalTip = EvalInterpolatedString(lua, rawTip, scope);
  float delay = 0.35f;
  OssParser::ParseFloat(node.GetAttr("tooltip-delay", "0.35"), delay);

  const Entity portalEnt = reg->CreateEntity();
  reg->SetParent(portalEnt, targetEntity);
  const OssResolvedStyle tipStyle = view->stylesheet->Resolve("Tooltip", {}, "", {});
  reg->AddComponent(portalEnt, UIRectComponent{});
  reg->AddComponent(portalEnt, UILayoutBoxComponent{});
  const OxmlNode emptyNode{};
  AttachVisualBackground(reg, portalEnt, emptyNode, tipStyle);
  ApplyTooltipPortalDefaults(reg, portalEnt, targetEntity, tipStyle);

  const Entity labelEnt = reg->CreateEntity();
  reg->SetParent(labelEnt, portalEnt);
  reg->AddComponent(labelEnt, UIRectComponent{});
  reg->AddComponent(labelEnt, UILayoutBoxComponent{});
  TextLabelComponent lbl;
  lbl.text = evalTip;
  lbl.fontId = tipStyle.Get("font", "default");
  lbl.color = octarine::Color{240, 238, 248, 255};
  OssParser::ParseColor(tipStyle.Get("color", tipStyle.Get("text-color")), lbl.color);
  reg->AddComponent(labelEnt, lbl);

  UITooltipComponent tip;
  tip.portalEntity = portalEnt;
  tip.labelEntity = labelEnt;
  tip.text = evalTip;
  tip.delaySeconds = std::max(0.0f, delay);
  tip.showOnFocus = ParseBoolStr(node.GetAttr("tooltip-on-focus", "true"), true);
  reg->AddComponent(targetEntity, tip);

  if (OxmlParser::ContainsBinding(rawTip)) {
    std::unordered_set<std::string> deps;
    ExtractInterpolatedIdentifiers(rawTip, deps);
    std::weak_ptr<UIViewInstance> weakView = view;
    view->AddRefreshFn(
        [weakView, targetEntity, labelEnt, rawTip = rawTip, scope = scope]() {
          auto v = LockActiveView(weakView);
          if (!v) return;
          Registry* r = v->runtime->GetRegistry();
          const std::string next = EvalInterpolatedString(*v->runtime->GetLua(), rawTip, scope);
          if (r->IsAlive(targetEntity) && r->HasComponent<UITooltipComponent>(targetEntity)) {
            r->GetComponent<UITooltipComponent>(targetEntity).text = next;
          }
          if (r->IsAlive(labelEnt) && r->HasComponent<TextLabelComponent>(labelEnt)) {
            r->GetComponent<TextLabelComponent>(labelEnt).text = next;
          }
        },
        std::move(deps));
  }
}

void ConfigureTooltipEntity(const std::shared_ptr<UIViewInstance>& view, const Entity entity,
                            const std::optional<Entity>& parent, const OxmlNode& node, const OssResolvedStyle& resolved,
                            const sol::table& scope) {
  Registry* reg = view->runtime->GetRegistry();
  sol::state& lua = *view->runtime->GetLua();
  const Entity anchorEnt = parent.value_or(Entity{static_cast<EcsId>(-1)});

  AttachVisualBackground(reg, entity, node, resolved);
  ApplyTooltipPortalDefaults(reg, entity, anchorEnt, resolved);

  Entity labelEnt{static_cast<EcsId>(-1)};
  const std::string rawText = node.HasAttr("text") ? node.GetAttr("text") : node.innerText;
  const std::string evalText = EvalInterpolatedString(lua, rawText, scope);
  if (!evalText.empty() && node.children.empty()) {
    labelEnt = reg->CreateEntity();
    reg->SetParent(labelEnt, entity);
    reg->AddComponent(labelEnt, UIRectComponent{});
    reg->AddComponent(labelEnt, UILayoutBoxComponent{});
    TextLabelComponent lbl;
    lbl.text = evalText;
    lbl.fontId = resolved.Get("font", "default");
    lbl.color = octarine::Color{240, 238, 248, 255};
    OssParser::ParseColor(resolved.Get("color", resolved.Get("text-color")), lbl.color);
    reg->AddComponent(labelEnt, lbl);
  }

  float delay = 0.35f;
  OssParser::ParseFloat(node.GetAttr("delay", "0.35"), delay);
  const Entity hostEnt = parent.value_or(entity);
  UITooltipComponent tip;
  tip.portalEntity = entity;
  tip.labelEntity = labelEnt;
  tip.text = evalText;
  tip.delaySeconds = std::max(0.0f, delay);
  tip.showOnFocus = ParseBoolStr(node.GetAttr("show-on-focus", "true"), true);
  if (reg->HasComponent<UITooltipComponent>(hostEnt)) {
    reg->GetComponent<UITooltipComponent>(hostEnt) = std::move(tip);
  } else {
    reg->AddComponent(hostEnt, std::move(tip));
  }
}

void ApplyDefaultPadding(UIFlexComponent& flex, const float horiz, const float vert) {
  if (flex.paddingLeft == 0.0f) flex.paddingLeft = horiz;
  if (flex.paddingRight == 0.0f) flex.paddingRight = horiz;
  if (flex.paddingTop == 0.0f) flex.paddingTop = vert;
  if (flex.paddingBottom == 0.0f) flex.paddingBottom = vert;
}

std::pair<std::string, std::string> ParseLuaDropdownOptionEntry(const sol::object& entry) {
  if (entry.is<sol::table>()) {
    const sol::table et = entry.as<sol::table>();
    std::string val = ObjectToString(et.get<sol::object>("value"));
    std::string lbl = ObjectToString(et.get<sol::object>("label"));
    if (lbl.empty()) lbl = ObjectToString(et.get<sol::object>("text"));
    if (lbl.empty()) lbl = val;
    if (val.empty()) val = lbl;
    return {std::move(val), std::move(lbl)};
  }
  if (entry.valid() && entry != sol::lua_nil) {
    std::string s = ObjectToString(entry);
    return {s, s};
  }
  return {};
}

void AppendDropdownOptionsFromLuaTable(const sol::table& tbl, std::vector<std::pair<std::string, std::string>>& out) {
  const std::size_t n = tbl.size();
  for (std::size_t i = 1; i <= n; ++i) {
    auto spec = ParseLuaDropdownOptionEntry(tbl.get<sol::object>(i));
    if (!spec.first.empty() || !spec.second.empty()) {
      out.push_back(std::move(spec));
    }
  }
}

void AppendDropdownOptionsFromCsv(const std::string& rawOpts, std::vector<std::pair<std::string, std::string>>& out) {
  std::size_t start = 0;
  while (start < rawOpts.size()) {
    std::size_t comma = rawOpts.find(',', start);
    if (comma == std::string::npos) comma = rawOpts.size();
    const std::string item(TrimSv(std::string_view(rawOpts).substr(start, comma - start)));
    if (!item.empty()) out.emplace_back(item, item);
    start = comma + 1;
  }
}

void AppendDropdownOptionChildren(const OxmlNode& node, const sol::table& scope, sol::state& lua,
                                  std::vector<std::pair<std::string, std::string>>& out) {
  for (const auto& child : node.children) {
    if (child.tag != "Option") continue;
    const std::string rawLabel = child.HasAttr("text") ? child.GetAttr("text") : std::string(TrimSv(child.innerText));
    const std::string rawVal = child.HasAttr("value") ? child.GetAttr("value") : rawLabel;
    std::string label = EvalInterpolatedString(lua, rawLabel, scope);
    std::string val = EvalInterpolatedString(lua, rawVal, scope);
    if (label.empty()) label = val;
    if (val.empty()) val = label;
    out.emplace_back(std::move(val), std::move(label));
  }
}

std::vector<std::pair<std::string, std::string>> CollectDropdownOptionSpecs(const OxmlNode& node,
                                                                            const sol::table& scope, sol::state& lua) {
  std::vector<std::pair<std::string, std::string>> out;
  AppendDropdownOptionChildren(node, scope, lua, out);
  if (!out.empty() || !node.HasAttr("options")) return out;

  const std::string rawOpts = node.GetAttr("options");
  std::string pureExpr;
  if (OxmlParser::IsPureBinding(rawOpts, pureExpr)) {
    const sol::object obj = EvalBindingExpr(lua, pureExpr, scope);
    if (obj.is<sol::table>()) {
      AppendDropdownOptionsFromLuaTable(obj.as<sol::table>(), out);
    }
    return out;
  }
  AppendDropdownOptionsFromCsv(rawOpts, out);
  return out;
}

Entity CreateDropdownOptionEntity(const std::shared_ptr<UIViewInstance>& view, const Entity dropdownEntity,
                                  const Entity menuEntity, const OssResolvedStyle& itemStyle, const int optIndex,
                                  const std::string& label, const bool isSelected) {
  Registry* reg = view->runtime->GetRegistry();
  sol::state& lua = *view->runtime->GetLua();
  const Entity itemEnt = reg->CreateEntity();
  reg->SetParent(itemEnt, menuEntity);
  reg->AddComponent(itemEnt, UIRectComponent{});
  UILayoutBoxComponent box;
  box.widthUnit = UIUnit::Percent;
  box.width = 100.0f;
  box.minHeightUnit = UIUnit::Px;
  box.minHeight = 26.0f;
  reg->AddComponent(itemEnt, box);
  UIFlexComponent flex = BuildFlexFromStyle(itemStyle.base, FlexDirection::Row, false);
  ApplyDefaultPadding(flex, 8.0f, 4.0f);
  reg->AddComponent(itemEnt, flex);
  EnsureDefaultWidgetBackground(reg, itemEnt, octarine::Color{32, 30, 44, 245}, octarine::Color{68, 64, 92, 180});

  TextLabelComponent lbl;
  lbl.text = label;
  lbl.fontId = itemStyle.Get("font", "default");
  lbl.color = octarine::Color{235, 235, 245, 255};
  OssParser::ParseColor(itemStyle.Get("color", itemStyle.Get("text-color")), lbl.color);
  reg->AddComponent(itemEnt, lbl);

  std::weak_ptr<UIViewInstance> weakView = view;
  UIButtonComponent btn;
  btn.isActive = true;
  btn.clickFunction =
      lua.create_table_with("fn",
                            [weakView, dropdownEntity, optIndex]() {
                              auto v = weakView.lock();
                              if (!v) return;
                              if (auto* uiButtons = v->runtime->GetRegistry()->TryGet<UIButtonSystem>()) {
                                uiButtons->SelectDropdownOption(dropdownEntity, optIndex);
                              }
                            })
          .get<sol::protected_function>("fn");
  reg->AddComponent(itemEnt, btn);

  UIFocusComponent foc;
  foc.isFocusable = true;
  foc.isChecked = isSelected;
  reg->AddComponent(itemEnt, foc);
  return itemEnt;
}

void RebuildDropdownOptionEntities(const std::shared_ptr<UIViewInstance>& view, const Entity dropdownEntity,
                                   const std::vector<std::pair<std::string, std::string>>& specs,
                                   const std::string& currentValue) {
  Registry* reg = view->runtime->GetRegistry();
  if (!reg->IsAlive(dropdownEntity) || !reg->HasComponent<UIDropdownComponent>(dropdownEntity)) return;
  auto& dd = reg->GetComponent<UIDropdownComponent>(dropdownEntity);

  for (const auto& opt : dd.options) {
    if (reg->IsAlive(opt.itemEntity)) reg->BlamEntity(opt.itemEntity);
  }
  dd.options.clear();
  dd.selectedIndex = -1;

  const OssResolvedStyle itemStyle = view->stylesheet->Resolve("Option", {}, "", {});
  for (std::size_t i = 0; i < specs.size(); ++i) {
    const auto& [val, label] = specs[i];
    const int optIndex = static_cast<int>(i);
    const Entity itemEnt = CreateDropdownOptionEntity(view, dropdownEntity, dd.menuEntity, itemStyle, optIndex, label,
                                                      val == currentValue);
    if (val == currentValue && dd.selectedIndex < 0) {
      dd.selectedIndex = optIndex;
    }
    dd.options.push_back(UIDropdownOption{val, label, itemEnt});
  }

  if (dd.selectedIndex < 0 && !dd.options.empty() && currentValue.empty() && dd.placeholder.empty()) {
    dd.selectedIndex = 0;
  }
  if (reg->IsAlive(dd.labelEntity) && reg->HasComponent<TextLabelComponent>(dd.labelEntity)) {
    reg->GetComponent<TextLabelComponent>(dd.labelEntity).text =
        (dd.selectedIndex >= 0) ? dd.SelectedLabel() : dd.placeholder;
  }
}

void SyncDropdownValueFromString(Registry* reg, const Entity dropdownEntity, const std::string& val) {
  if (!reg->IsAlive(dropdownEntity) || !reg->HasComponent<UIDropdownComponent>(dropdownEntity)) return;
  auto& dd = reg->GetComponent<UIDropdownComponent>(dropdownEntity);
  int matched = -1;
  for (std::size_t i = 0; i < dd.options.size(); ++i) {
    const bool isMatch = (dd.options[i].value == val);
    if (isMatch && matched < 0) matched = static_cast<int>(i);
    if (reg->IsAlive(dd.options[i].itemEntity) && reg->HasComponent<UIFocusComponent>(dd.options[i].itemEntity)) {
      reg->GetComponent<UIFocusComponent>(dd.options[i].itemEntity).isChecked = isMatch;
    }
  }
  dd.selectedIndex = matched;
  if (reg->IsAlive(dd.labelEntity) && reg->HasComponent<TextLabelComponent>(dd.labelEntity)) {
    reg->GetComponent<TextLabelComponent>(dd.labelEntity).text = (matched >= 0) ? dd.SelectedLabel() : dd.placeholder;
  }
}

void DispatchEntityStringCallbacks(const std::shared_ptr<UIViewInstance>& v,
                                   const std::unordered_map<EcsId, std::vector<sol::protected_function>>& map,
                                   const Entity entity, const std::string& val, const char* errLabel) {
  if (!v->IsCurrentlyMounted()) return;
  const auto it = map.find(entity.id);
  if (it == map.end()) return;
  const auto cbs = it->second;
  for (const auto& cb : cbs) {
    if (!v->IsCurrentlyMounted()) break;
    LogIfLuaError(cb(val), errLabel);
  }
}

Entity CreateDropdownMenuPortalEntity(const std::shared_ptr<UIViewInstance>& view, const Entity dropdownEntity) {
  Registry* reg = view->runtime->GetRegistry();
  const Entity menuEnt = reg->CreateEntity();
  reg->SetParent(menuEnt, dropdownEntity);
  UIRectComponent menuRect;
  menuRect.blocksPointer = true;
  reg->AddComponent(menuEnt, menuRect);
  UILayoutBoxComponent menuBox;
  menuBox.maxHeightUnit = UIUnit::Px;
  menuBox.maxHeight = 260.0f;
  reg->AddComponent(menuEnt, menuBox);

  const OssResolvedStyle menuStyle = view->stylesheet->Resolve("DropdownMenu", {}, "", {});
  UIFlexComponent menuFlex = BuildFlexFromStyle(menuStyle.base, FlexDirection::Column, false);
  ApplyDefaultPadding(menuFlex, 4.0f, 4.0f);
  if (menuFlex.gap == 0.0f) menuFlex.gap = 2.0f;
  reg->AddComponent(menuEnt, menuFlex);
  reg->AddComponent(menuEnt, UIScrollComponent{});
  reg->AddComponent(menuEnt, UIClipComponent{});
  EnsureDefaultWidgetBackground(reg, menuEnt, octarine::Color{22, 20, 32, 248}, octarine::Color{110, 98, 145, 255});

  UIOverlayPortalComponent portal;
  portal.anchorEntity = dropdownEntity;
  portal.anchorMode = UIOverlayAnchorMode::BelowOrAbove;
  portal.matchAnchorWidth = true;
  portal.overlayLayer = UIOverlayPortalComponent::kDefaultDropdownLayer;
  portal.offsetY = 2.0f;
  portal.active = false;
  reg->AddComponent(menuEnt, portal);
  return menuEnt;
}

void ToggleDropdownOpenState(const std::shared_ptr<UIViewInstance>& v, const Entity entity) {
  Registry* r = v->runtime->GetRegistry();
  auto* uiButtons = r->TryGet<UIButtonSystem>();
  if (!uiButtons || !r->IsAlive(entity) || !r->HasComponent<UIDropdownComponent>(entity)) {
    return;
  }
  if (r->GetComponent<UIDropdownComponent>(entity).isOpen) {
    uiButtons->CloseDropdown(entity, true);
  } else {
    uiButtons->OpenDropdown(entity);
  }
}

std::string ResolveInitialBoundString(const std::shared_ptr<UIViewInstance>& view, const OxmlNode& node,
                                      const sol::table& scope, const std::string& bindPath) {
  if (!bindPath.empty() && view->context.valid()) {
    return ObjectToString(GetPathValue(view->context, bindPath));
  }
  if (node.HasAttr("value")) {
    return EvalInterpolatedString(*view->runtime->GetLua(), node.GetAttr("value"), scope);
  }
  return "";
}

void RefreshDropdownOptionsFromBinding(const std::shared_ptr<UIViewInstance>& v, const Entity entity,
                                       const std::string& optionsExpr, const std::string& bindPath,
                                       const sol::table& scope) {
  Registry* r = v->runtime->GetRegistry();
  sol::state& st = *v->runtime->GetLua();
  const sol::object obj = EvalBindingExpr(st, optionsExpr, scope);
  if (!obj.is<sol::table>()) return;
  std::vector<std::pair<std::string, std::string>> specs;
  AppendDropdownOptionsFromLuaTable(obj.as<sol::table>(), specs);
  std::string curVal;
  if (!bindPath.empty() && v->context.valid()) {
    curVal = ObjectToString(GetPathValue(v->context, bindPath));
  } else if (r->IsAlive(entity) && r->HasComponent<UIDropdownComponent>(entity)) {
    curVal = r->GetComponent<UIDropdownComponent>(entity).SelectedValue();
  }
  RebuildDropdownOptionEntities(v, entity, specs, curVal);
}

void RegisterDropdownReactiveBindings(const std::shared_ptr<UIViewInstance>& view, const Entity entity,
                                      const OxmlNode& node, const sol::table& scope, const std::string& bindPath) {
  std::weak_ptr<UIViewInstance> weakView = view;
  if (!bindPath.empty()) {
    std::unordered_set<std::string> deps;
    ExtractExprIdentifiers(bindPath, deps);
    view->AddRefreshFn(
        [weakView, entity, bindPath = bindPath]() {
          auto v = LockActiveView(weakView);
          if (!v || !v->context.valid()) return;
          SyncDropdownValueFromString(v->runtime->GetRegistry(), entity,
                                      ObjectToString(GetPathValue(v->context, bindPath)));
        },
        std::move(deps));
  }
  std::string optionsExpr;
  if (node.HasAttr("options") && OxmlParser::IsPureBinding(node.GetAttr("options"), optionsExpr)) {
    std::unordered_set<std::string> optDeps;
    ExtractExprIdentifiers(optionsExpr, optDeps);
    view->AddRefreshFn(
        [weakView, entity, optionsExpr = std::move(optionsExpr), bindPath = bindPath, scope = scope]() {
          if (auto v = LockActiveView(weakView)) {
            RefreshDropdownOptionsFromBinding(v, entity, optionsExpr, bindPath, scope);
          }
        },
        std::move(optDeps));
  }
}

void ConfigureDropdownEntity(const std::shared_ptr<UIViewInstance>& view, const Entity entity, const OxmlNode& node,
                             const OssResolvedStyle& resolved, const sol::table& scope) {
  Registry* reg = view->runtime->GetRegistry();
  sol::state& lua = *view->runtime->GetLua();

  AttachVisualBackground(reg, entity, node, resolved);
  EnsureDefaultWidgetBackground(reg, entity, octarine::Color{30, 28, 42, 235}, octarine::Color{96, 88, 128, 255});
  UIFlexComponent triggerFlex = BuildFlexFromStyle(resolved.base, FlexDirection::Row, false);
  ApplyDefaultPadding(triggerFlex, 8.0f, 5.0f);
  reg->AddComponent(entity, triggerFlex);

  const Entity labelEnt = reg->CreateEntity();
  reg->SetParent(labelEnt, entity);
  reg->AddComponent(labelEnt, UIRectComponent{});
  reg->AddComponent(labelEnt, UILayoutBoxComponent{});
  TextLabelComponent lbl;
  lbl.fontId = resolved.Get("font", "default");
  lbl.color = octarine::Color{240, 238, 248, 255};
  OssParser::ParseColor(resolved.Get("color", resolved.Get("text-color")), lbl.color);
  reg->AddComponent(labelEnt, lbl);

  const Entity menuEnt = CreateDropdownMenuPortalEntity(view, entity);
  const std::string bindPath = node.GetAttr("bind-value");
  const std::string onChangeMethod = node.GetAttr("on-change");
  const std::string initialVal = ResolveInitialBoundString(view, node, scope, bindPath);

  UIDropdownComponent dd;
  dd.menuEntity = menuEnt;
  dd.labelEntity = labelEnt;
  dd.placeholder = EvalInterpolatedString(lua, node.GetAttr("placeholder", "Select..."), scope);
  std::weak_ptr<UIViewInstance> weakView = view;
  dd.onSelectCallback =
      lua.create_table_with(
             "fn",
             [weakView, entity, bindPath = bindPath, onChangeMethod = onChangeMethod](int, const std::string& val) {
               auto v = weakView.lock();
               if (!v) return;
               sol::object valObj = sol::make_object(*v->runtime->GetLua(), val);
               if (!bindPath.empty() && v->context.valid()) {
                 SetPathValue(v->context, bindPath, valObj);
                 v->RefreshKey(LastDotPathSegment(bindPath));
               }
               v->InvokeController(onChangeMethod, valObj);
               DispatchEntityStringCallbacks(v, v->changeCallbacks, entity, val, "UI dropdown on-change");
             })
          .get<sol::protected_function>("fn");
  reg->AddComponent(entity, std::move(dd));

  RebuildDropdownOptionEntities(view, entity, CollectDropdownOptionSpecs(node, scope, lua), initialVal);

  const bool isDisabled = ParseBoolStr(node.GetAttr("disabled", resolved.Get("disabled", "false")), false);
  UIButtonComponent btn;
  btn.isActive = !isDisabled;
  ApplyButtonInputAttrs(node, btn);
  ApplyButtonSounds(node, resolved, btn);
  ApplyButtonFocusAttr(view, node, btn, scope, lua);
  btn.clickFunction = lua.create_table_with("fn",
                                            [weakView, entity]() {
                                              if (auto v = weakView.lock()) ToggleDropdownOpenState(v, entity);
                                            })
                          .get<sol::protected_function>("fn");
  reg->AddComponent(entity, btn);
  ConfigureInteractiveFocus(reg, entity, node, resolved);
  SetEntityDisabled(reg, entity, isDisabled);
  RegisterDropdownReactiveBindings(view, entity, node, scope, bindPath);
}

void ApplyTextInputValue(Registry* reg, const Entity entity, UITextInputComponent& ti, std::string next) {
  if (ti.maxLength > 0 && octarine::utf8::CountCodepoints(next) > ti.maxLength) {
    next = octarine::utf8::TruncateToCodepoints(next, ti.maxLength);
  }
  if (ti.value != next) {
    ti.value = std::move(next);
    ti.caretBytePos = ti.value.size();
    ti.ClearSelection();
    SyncTextInputLabelVisual(reg, entity, ti);
  }
}

void AttachTextInputCallbacks(const std::shared_ptr<UIViewInstance>& view, const Entity entity,
                              const std::string& bindPath, const std::string& onChangeMethod,
                              const std::string& onSubmitMethod, UITextInputComponent& ti) {
  sol::state& lua = *view->runtime->GetLua();
  std::weak_ptr<UIViewInstance> weakView = view;
  std::function<void(const std::string&)> onChangeFn = [weakView, entity, bindPath = bindPath,
                                                        onChangeMethod = onChangeMethod](const std::string& val) {
    auto v = weakView.lock();
    if (!v) return;
    sol::object valObj = sol::make_object(*v->runtime->GetLua(), val);
    if (!bindPath.empty() && v->context.valid()) {
      SetPathValue(v->context, bindPath, valObj);
      v->RefreshKey(LastDotPathSegment(bindPath));
    }
    v->InvokeController(onChangeMethod, valObj);
    DispatchEntityStringCallbacks(v, v->changeCallbacks, entity, val, "UI text input on-change");
  };
  std::function<void(const std::string&)> onSubmitFn = [weakView, entity,
                                                        onSubmitMethod = onSubmitMethod](const std::string& val) {
    auto v = weakView.lock();
    if (!v) return;
    sol::object valObj = sol::make_object(*v->runtime->GetLua(), val);
    v->InvokeController(onSubmitMethod, valObj);
    DispatchEntityStringCallbacks(v, v->submitCallbacks, entity, val, "UI text input on-submit");
  };
  ti.onChangeCallback = lua.create_table_with("fn", std::move(onChangeFn)).get<sol::protected_function>("fn");
  ti.onSubmitCallback = lua.create_table_with("fn", std::move(onSubmitFn)).get<sol::protected_function>("fn");
}

void ConfigureTextInputEntity(const std::shared_ptr<UIViewInstance>& view, const Entity entity, const OxmlNode& node,
                              const OssResolvedStyle& resolved, const sol::table& scope) {
  Registry* reg = view->runtime->GetRegistry();
  sol::state& lua = *view->runtime->GetLua();

  AttachVisualBackground(reg, entity, node, resolved);
  EnsureDefaultWidgetBackground(reg, entity, octarine::Color{24, 22, 34, 240}, octarine::Color{96, 88, 128, 255});
  UIFlexComponent flex = BuildFlexFromStyle(resolved.base, FlexDirection::Row, false);
  ApplyDefaultPadding(flex, 8.0f, 5.0f);
  flex.align = FlexAlign::Center;
  reg->AddComponent(entity, flex);

  const Entity textEnt = reg->CreateEntity();
  reg->SetParent(textEnt, entity);
  reg->AddComponent(textEnt, UIRectComponent{});
  reg->AddComponent(textEnt, UILayoutBoxComponent{});
  TextLabelComponent lbl;
  lbl.fontId = resolved.Get("font", "default");
  lbl.color = octarine::Color{240, 240, 248, 255};
  OssParser::ParseColor(resolved.Get("color", resolved.Get("text-color")), lbl.color);
  reg->AddComponent(textEnt, lbl);

  const std::string bindPath = node.GetAttr("bind-value");
  UITextInputComponent ti;
  ti.textEntity = textEnt;
  ti.placeholder = EvalInterpolatedString(lua, node.GetAttr("placeholder"), scope);
  ti.isReadOnly = ParseBoolStr(node.GetAttr("readonly", "false"), false);
  ti.isPassword = ParseBoolStr(node.GetAttr("password", "false"), false);
  ti.textColor = lbl.color;
  OssParser::ParseColor(resolved.Get("placeholder-color"), ti.placeholderColor);
  float maxLenF = 0.0f;
  if (node.HasAttr("max-length") && OssParser::ParseFloat(node.GetAttr("max-length"), maxLenF) && maxLenF > 0.0f) {
    ti.maxLength = static_cast<std::size_t>(maxLenF);
  }
  ti.value = ResolveInitialBoundString(view, node, scope, bindPath);
  if (ti.maxLength > 0 && octarine::utf8::CountCodepoints(ti.value) > ti.maxLength) {
    ti.value = octarine::utf8::TruncateToCodepoints(ti.value, ti.maxLength);
  }
  ti.caretBytePos = ti.value.size();
  ti.selectionAnchorBytePos = ti.caretBytePos;

  AttachTextInputCallbacks(view, entity, bindPath, node.GetAttr("on-change"), node.GetAttr("on-submit"), ti);
  reg->AddComponent(entity, std::move(ti));
  SyncTextInputLabelVisual(reg, entity, reg->GetComponent<UITextInputComponent>(entity));

  const bool isDisabled = ParseBoolStr(node.GetAttr("disabled", resolved.Get("disabled", "false")), false);
  UIButtonComponent btn;
  btn.isActive = !isDisabled;
  ApplyButtonInputAttrs(node, btn);
  ApplyButtonSounds(node, resolved, btn);
  ApplyButtonFocusAttr(view, node, btn, scope, lua);
  reg->AddComponent(entity, btn);
  ConfigureInteractiveFocus(reg, entity, node, resolved);
  SetEntityDisabled(reg, entity, isDisabled);

  if (!bindPath.empty()) {
    std::weak_ptr<UIViewInstance> weakView = view;
    std::unordered_set<std::string> deps;
    ExtractExprIdentifiers(bindPath, deps);
    view->AddRefreshFn(
        [weakView, entity, bindPath = bindPath]() {
          auto v = LockActiveView(weakView);
          if (!v || !v->context.valid()) return;
          Registry* r = v->runtime->GetRegistry();
          if (!r->IsAlive(entity) || !r->HasComponent<UITextInputComponent>(entity)) return;
          ApplyTextInputValue(r, entity, r->GetComponent<UITextInputComponent>(entity),
                              ObjectToString(GetPathValue(v->context, bindPath)));
        },
        std::move(deps));
  }
}

bool IsEntityVisible(Registry* r, Entity entity) {
  if (!r->IsAlive(entity) || !r->HasComponent<UIRectComponent>(entity)) return false;
  return r->GetComponent<UIRectComponent>(entity).visible;
}

std::string UnwrapBindingOrRaw(std::string rawAttr) {
  std::string unwrapped;
  if (OxmlParser::IsPureBinding(rawAttr, unwrapped)) {
    return unwrapped;
  }
  return rawAttr;
}

void BindVisibilityAttribute(const std::shared_ptr<UIViewInstance>& view, Entity entity, const std::string& rawAttr,
                             const sol::table& scope) {
  std::string expr = UnwrapBindingOrRaw(rawAttr);
  std::unordered_set<std::string> deps;
  ExtractExprIdentifiers(expr, deps);
  std::weak_ptr<UIViewInstance> weakView = view;
  auto applyVis = [weakView, entity, expr = std::move(expr), scope = scope]() {
    auto v = LockActiveView(weakView);
    if (!v) return;
    const bool vis = ObjectToBool(EvalBindingExpr(*v->runtime->GetLua(), expr, scope));
    SetEntityVisibility(v->runtime->GetRegistry(), entity, vis);
  };
  applyVis();
  view->AddRefreshFn(std::move(applyVis), std::move(deps));
}

void BindDisabledAttribute(const std::shared_ptr<UIViewInstance>& view, Entity entity, const std::string& rawAttr,
                           const sol::table& scope) {
  std::string expr = UnwrapBindingOrRaw(rawAttr);
  std::unordered_set<std::string> deps;
  ExtractExprIdentifiers(expr, deps);
  std::weak_ptr<UIViewInstance> weakView = view;
  auto applyDis = [weakView, entity, expr = std::move(expr), scope = scope]() {
    auto v = LockActiveView(weakView);
    if (!v) return;
    const bool dis = ObjectToBool(EvalBindingExpr(*v->runtime->GetLua(), expr, scope));
    SetEntityDisabled(v->runtime->GetRegistry(), entity, dis);
  };
  applyDis();
  view->AddRefreshFn(std::move(applyDis), std::move(deps));
}

OxmlNode ShallowCopyNode(const OxmlNode& node) {
  OxmlNode copy;
  copy.tag = node.tag;
  copy.attributes = node.attributes;
  copy.innerText = node.innerText;
  copy.line = node.line;
  return copy;
}

void BindSpriteAttribute(const std::shared_ptr<UIViewInstance>& view, Entity entity, const OxmlNode& node,
                         const std::string& rawSprite, const sol::table& scope) {
  std::unordered_set<std::string> deps;
  ExtractInterpolatedIdentifiers(rawSprite, deps);
  std::weak_ptr<UIViewInstance> weakView = view;
  OxmlNode shallowNode = ShallowCopyNode(node);
  auto applySprite = [weakView, entity, shallowNode = std::move(shallowNode), rawSprite = rawSprite, scope = scope]() {
    auto v = LockActiveView(weakView);
    if (!v) return;
    Registry* r = v->runtime->GetRegistry();
    if (!r->IsAlive(entity)) return;
    const std::string resolvedId = EvalInterpolatedString(*v->runtime->GetLua(), rawSprite, scope);
    if (r->HasComponent<SpriteComponent>(entity)) {
      auto& sp = r->GetComponent<SpriteComponent>(entity);
      if (sp.assetId != resolvedId) {
        sp.assetId = resolvedId;
        if (auto* spriteCache = r->TryGet<SpriteRenderCache>()) {
          spriteCache->Forget(entity);
        }
      }
    } else if (!resolvedId.empty()) {
      r->AddComponent(entity, SpriteComponent(resolvedId, 0.0f, 0.0f, 0, true));
      const auto classes = ResolveNodeClasses(shallowNode, scope, *v->runtime->GetLua());
      const auto inlineProps = CollectInlineStyleProps(shallowNode, scope, *v->runtime->GetLua());
      const OssResolvedStyle resolved =
          v->stylesheet->Resolve(shallowNode.tag, classes, shallowNode.GetAttr("id"), inlineProps);
      ApplyResolvedMaterialId(r, entity, shallowNode, resolved);
    }
  };
  applySprite();
  view->AddRefreshFn(std::move(applySprite), std::move(deps));
}

void ApplyResolvedBoxAndFlexUpdate(Registry* r, Entity entity, const OxmlNode& node, const OssResolvedStyle& resolved) {
  if (r->HasComponent<UIRectComponent>(entity)) {
    r->GetComponent<UIRectComponent>(entity).blocksPointer =
        ParsePointerEventsBlocks(node.GetAttr("pointer-events", resolved.Get("pointer-events")));
  }
  if (r->HasComponent<UILayoutBoxComponent>(entity)) {
    const bool prevVis = r->GetComponent<UILayoutBoxComponent>(entity).visible;
    UILayoutBoxComponent box = BuildLayoutBoxFromStyle(resolved.base);
    if (node.tag == "Canvas" && !resolved.Has("width") && !node.HasAttr("width")) {
      box.SetWidthPercent(100.0f);
    }
    if (node.tag == "Canvas" && !resolved.Has("height") && !node.HasAttr("height")) {
      box.SetHeightPercent(100.0f);
    }
    box.visible = prevVis;
    r->GetComponent<UILayoutBoxComponent>(entity) = box;
  }
  if (r->HasComponent<UIFlexComponent>(entity)) {
    const bool isGrid = (node.tag == "Grid");
    const FlexDirection defaultDir = (node.tag == "Row" || isGrid) ? FlexDirection::Row : FlexDirection::Column;
    r->GetComponent<UIFlexComponent>(entity) = BuildFlexFromStyle(resolved.base, defaultDir, isGrid);
  }
}

void ApplyProgressBarSquareUpdate(SquarePrimitiveComponent& sq, const OssResolvedStyle& resolved) {
  const std::string rawColor = resolved.Has("fill-color") ? resolved.Get("fill-color") : resolved.Get("color");
  if (!OssParser::ParseColor(rawColor, sq.color)) {
    ExtractBgColor(resolved.base, sq.color);
  }
  OssParser::ParseColor(resolved.Get("track-color"), sq.trackColor);
  OssParser::ParseColor(resolved.Get("border-color"), sq.borderColor);
  OssParser::ParseFloat(resolved.Get("border-width", "1"), sq.borderThickness);
}

void ApplyResolvedSquareUpdate(Registry* r, Entity entity, const OxmlNode& node, const OssResolvedStyle& resolved) {
  if (node.tag == "ProgressBar" && r->HasComponent<SquarePrimitiveComponent>(entity)) {
    ApplyProgressBarSquareUpdate(r->GetComponent<SquarePrimitiveComponent>(entity), resolved);
    return;
  }

  octarine::Color bg{0, 0, 0, 0};
  const bool hasBg = ExtractBgColor(resolved.base, bg);
  octarine::Color border{0, 0, 0, 0};
  const bool hasBorder = OssParser::ParseColor(resolved.Get("border-color"), border);
  float borderWidth = 0.0f;
  const bool hasBw = OssParser::ParseFloat(resolved.Get("border-width"), borderWidth);

  if (r->HasComponent<SquarePrimitiveComponent>(entity)) {
    auto& sq = r->GetComponent<SquarePrimitiveComponent>(entity);
    if (hasBg) sq.color = bg;
    if (hasBorder) sq.borderColor = border;
    if (hasBw) sq.borderThickness = borderWidth;
  } else if (hasBg || hasBorder || borderWidth > 0.0f) {
    SquarePrimitiveComponent sq;
    sq.color = hasBg ? bg : octarine::Color{0, 0, 0, 0};
    sq.borderColor = hasBorder ? border : sq.color;
    sq.borderThickness = borderWidth;
    r->AddComponent(entity, sq);
  }
}

void ApplyResolvedVisualUpdate(Registry* r, Entity entity, const OxmlNode& node, const OssResolvedStyle& resolved) {
  ApplyResolvedSquareUpdate(r, entity, node, resolved);
  if (r->HasComponent<TextLabelComponent>(entity)) {
    auto& lbl = r->GetComponent<TextLabelComponent>(entity);
    ExtractTextColor(resolved.base, lbl.color);
    if (resolved.Has("font")) {
      lbl.fontId = resolved.Get("font", lbl.fontId);
    }
    ConfigureLabelWrapping(node, resolved, lbl);
    ConfigureLabelEffects(resolved, lbl);
  }
  if (resolved.HasPseudoStates()) {
    if (r->HasComponent<UIStyleStateComponent>(entity)) {
      r->GetComponent<UIStyleStateComponent>(entity) = resolved.BuildStyleStateComponent();
    } else {
      r->AddComponent(entity, resolved.BuildStyleStateComponent());
    }
  }
  ApplyResolvedMaterialId(r, entity, node, resolved);
}

std::unordered_set<std::string> CollectDynamicStyleDeps(const OxmlNode& node) {
  std::unordered_set<std::string> deps;
  ExtractInterpolatedIdentifiers(node.GetAttr("class"), deps);
  ExtractInterpolatedIdentifiers(node.GetAttr("style"), deps);
  for (const char* key : kStyleAttrs) {
    const auto it = node.attributes.find(key);
    if (it != node.attributes.end() && OxmlParser::ContainsBinding(it->second)) {
      ExtractInterpolatedIdentifiers(it->second, deps);
    }
  }
  return deps;
}

void BindDynamicStyleAttributes(const std::shared_ptr<UIViewInstance>& view, Entity entity, const OxmlNode& node,
                                const sol::table& scope) {
  if (!HasDynamicStyleOrClassBinding(node)) return;
  std::unordered_set<std::string> deps = CollectDynamicStyleDeps(node);
  std::weak_ptr<UIViewInstance> weakView = view;
  view->AddRefreshFn(
      [weakView, entity, node = node, scope = scope]() {
        auto v = LockActiveView(weakView);
        if (!v) return;
        Registry* r = v->runtime->GetRegistry();
        if (!r->IsAlive(entity)) return;
        sol::state& l = *v->runtime->GetLua();
        const auto classes = ResolveNodeClasses(node, scope, l);
        const auto inlineProps = CollectInlineStyleProps(node, scope, l);
        const OssResolvedStyle resolved = v->stylesheet->Resolve(node.tag, classes, node.GetAttr("id"), inlineProps);
        ApplyResolvedBoxAndFlexUpdate(r, entity, node, resolved);
        ApplyResolvedVisualUpdate(r, entity, node, resolved);
      },
      std::move(deps));
}

void BindTextAttribute(const std::shared_ptr<UIViewInstance>& view, Entity entity, const OxmlNode& node,
                       const sol::table& scope) {
  if (!node.HasAttr("text") || !OxmlParser::ContainsBinding(node.GetAttr("text"))) {
    return;
  }
  std::string rawText = node.GetAttr("text");
  std::unordered_set<std::string> deps;
  ExtractInterpolatedIdentifiers(rawText, deps);
  std::weak_ptr<UIViewInstance> weakView = view;
  view->AddRefreshFn(
      [weakView, entity, rawText = std::move(rawText), scope = scope]() {
        auto v = LockActiveView(weakView);
        if (!v) return;
        Registry* r = v->runtime->GetRegistry();
        if (!r->IsAlive(entity) || !r->HasComponent<TextLabelComponent>(entity)) return;
        EvalInterpolatedStringInto(*v->runtime->GetLua(), rawText, scope, v->evalTextScratch_);
        if (!r->IsAlive(entity) || !r->HasComponent<TextLabelComponent>(entity)) return;
        auto& lblText = r->GetComponent<TextLabelComponent>(entity).text;
        if (lblText != v->evalTextScratch_) {
          lblText.assign(v->evalTextScratch_);
        }
      },
      std::move(deps));
}

void BindProgressValueAttribute(const std::shared_ptr<UIViewInstance>& view, Entity entity, const OxmlNode& node,
                                const sol::table& scope) {
  if (node.tag != "ProgressBar" || !node.HasAttr("value") || !OxmlParser::ContainsBinding(node.GetAttr("value"))) {
    return;
  }
  std::string valExpr = UnwrapBindingOrRaw(node.GetAttr("value"));
  std::unordered_set<std::string> deps;
  ExtractExprIdentifiers(valExpr, deps);
  std::weak_ptr<UIViewInstance> weakView = view;
  view->AddRefreshFn(
      [weakView, entity, valExpr = std::move(valExpr), scope = scope]() {
        auto v = LockActiveView(weakView);
        if (!v) return;
        Registry* r = v->runtime->GetRegistry();
        if (!r->IsAlive(entity) || !r->HasComponent<SquarePrimitiveComponent>(entity)) return;
        const float p =
            std::clamp(ObjectToFloat(EvalBindingExpr(*v->runtime->GetLua(), valExpr, scope), 0.0f), 0.0f, 1.0f);
        r->GetComponent<SquarePrimitiveComponent>(entity).fillRatio = p;
      },
      std::move(deps));
}

void RegisterAttributeBindings(const std::shared_ptr<UIViewInstance>& view, Entity entity, const OxmlNode& node,
                               const sol::table& scope) {
  if (node.HasAttr("if")) {
    BindVisibilityAttribute(view, entity, node.GetAttr("if"), scope);
  }
  if (node.HasAttr("visible")) {
    const std::string rawVis = node.GetAttr("visible");
    if (OxmlParser::ContainsBinding(rawVis)) {
      BindVisibilityAttribute(view, entity, rawVis, scope);
    } else {
      SetEntityVisibility(view->runtime->GetRegistry(), entity, ParseBoolStr(rawVis, true));
    }
  }
  BindTextAttribute(view, entity, node, scope);
  BindProgressValueAttribute(view, entity, node, scope);
  if (node.HasAttr("disabled") && OxmlParser::ContainsBinding(node.GetAttr("disabled"))) {
    BindDisabledAttribute(view, entity, node.GetAttr("disabled"), scope);
  }
  const std::string spriteBindingAttr =
      (node.HasAttr("sprite") && OxmlParser::ContainsBinding(node.GetAttr("sprite")))
          ? node.GetAttr("sprite")
          : ((node.tag == "Image" && node.HasAttr("src") && OxmlParser::ContainsBinding(node.GetAttr("src")))
                 ? node.GetAttr("src")
                 : std::string());
  if (!spriteBindingAttr.empty()) {
    BindSpriteAttribute(view, entity, node, spriteBindingAttr, scope);
  }
  BindDynamicStyleAttributes(view, entity, node, scope);
}

void AttachRefTextMethods(sol::table& h, const std::weak_ptr<UIViewInstance>& weakView, Entity entity) {
  h.set_function("set_text", [weakView, entity](const sol::table&, const std::string& text) {
    auto v = weakView.lock();
    if (!v) return;
    Registry* r = v->runtime->GetRegistry();
    if (r->IsAlive(entity) && r->HasComponent<TextLabelComponent>(entity)) {
      r->GetComponent<TextLabelComponent>(entity).text = text;
    }
  });

  h.set_function("get_text", [weakView, entity](const sol::table&) -> std::string {
    auto v = weakView.lock();
    if (!v) return "";
    Registry* r = v->runtime->GetRegistry();
    if (r->IsAlive(entity) && r->HasComponent<TextLabelComponent>(entity)) {
      return r->GetComponent<TextLabelComponent>(entity).text;
    }
    return "";
  });

  h.set_function("set_outline", [weakView, entity](const sol::table&, const sol::object& colorOrWidth,
                                                   const sol::optional<float>& maybeWidth) {
    auto v = weakView.lock();
    if (!v) return;
    Registry* r = v->runtime->GetRegistry();
    if (!r->IsAlive(entity) || !r->HasComponent<TextLabelComponent>(entity)) return;
    LuaBinding<TextLabelComponent>::ApplyOutline(r->GetComponent<TextLabelComponent>(entity), colorOrWidth, maybeWidth);
  });
}

void SetRefEntityValue(const std::shared_ptr<UIViewInstance>& v, const Entity entity, const sol::object& valObj) {
  Registry* r = v->runtime->GetRegistry();
  if (r->IsAlive(entity) && r->HasComponent<UIDropdownComponent>(entity)) {
    SyncDropdownValueFromString(r, entity, ObjectToString(valObj));
    return;
  }
  if (r->IsAlive(entity) && r->HasComponent<UITextInputComponent>(entity)) {
    ApplyTextInputValue(r, entity, r->GetComponent<UITextInputComponent>(entity), ObjectToString(valObj));
    return;
  }
  const float val = ObjectToFloat(valObj, 0.0f);
  if (const auto sIt = v->sliders.find(entity.id); sIt != v->sliders.end()) {
    SetSliderValue(v, sIt->second, val, false);
    return;
  }
  if (r->IsAlive(entity) && r->HasComponent<SquarePrimitiveComponent>(entity)) {
    r->GetComponent<SquarePrimitiveComponent>(entity).fillRatio = std::clamp(val, 0.0f, 1.0f);
  }
}

sol::object GetRefEntityValue(const std::shared_ptr<UIViewInstance>& v, const Entity entity) {
  sol::state& lua = *v->runtime->GetLua();
  Registry* r = v->runtime->GetRegistry();
  if (r->IsAlive(entity) && r->HasComponent<UIDropdownComponent>(entity)) {
    return sol::make_object(lua, r->GetComponent<UIDropdownComponent>(entity).SelectedValue());
  }
  if (r->IsAlive(entity) && r->HasComponent<UITextInputComponent>(entity)) {
    return sol::make_object(lua, r->GetComponent<UITextInputComponent>(entity).value);
  }
  if (const auto sIt = v->sliders.find(entity.id); sIt != v->sliders.end()) {
    return sol::make_object(lua, sIt->second->value);
  }
  if (r->IsAlive(entity) && r->HasComponent<SquarePrimitiveComponent>(entity)) {
    return sol::make_object(lua, r->GetComponent<SquarePrimitiveComponent>(entity).fillRatio);
  }
  return sol::make_object(lua, 0.0f);
}

void AttachRefValueMethods(sol::table& h, const std::weak_ptr<UIViewInstance>& weakView, Entity entity) {
  h.set_function("set_value", [weakView, entity](const sol::table&, const sol::object& valObj) {
    if (auto v = weakView.lock()) SetRefEntityValue(v, entity, valObj);
  });

  h.set_function("get_value", [weakView, entity](const sol::table&) -> sol::object {
    if (auto v = weakView.lock()) return GetRefEntityValue(v, entity);
    return sol::lua_nil;
  });
}

void AttachRefStateSetters(sol::table& h, const std::weak_ptr<UIViewInstance>& weakView, Entity entity) {
  h.set_function("set_checked", [weakView, entity](const sol::table&, const bool checked) {
    if (auto v = weakView.lock()) SetEntityChecked(v->runtime->GetRegistry(), entity, checked);
  });
  h.set_function("set_visible", [weakView, entity](const sol::table&, const bool visible) {
    if (auto v = weakView.lock()) SetEntityVisibility(v->runtime->GetRegistry(), entity, visible);
  });
  h.set_function("set_disabled", [weakView, entity](const sol::table&, const bool disabled) {
    if (auto v = weakView.lock()) SetEntityDisabled(v->runtime->GetRegistry(), entity, disabled);
  });
  h.set_function("set_inert", [weakView, entity](const sol::table&, const bool inert) {
    if (auto v = weakView.lock()) v->SetRefSubtreeInert(entity, inert);
  });
}

void AttachRefStateGetters(sol::table& h, const std::weak_ptr<UIViewInstance>& weakView, Entity entity) {
  h.set_function("is_checked", [weakView, entity](const sol::table&) -> bool {
    auto v = weakView.lock();
    return v ? IsEntityChecked(v->runtime->GetRegistry(), entity) : false;
  });
  h.set_function("is_visible", [weakView, entity](const sol::table&) -> bool {
    auto v = weakView.lock();
    return v ? IsEntityVisible(v->runtime->GetRegistry(), entity) : false;
  });
  h.set_function("is_disabled", [weakView, entity](const sol::table&) -> bool {
    auto v = weakView.lock();
    return v ? IsEntityDisabled(v->runtime->GetRegistry(), entity) : false;
  });
  h.set_function("is_inert", [weakView, entity](const sol::table&) -> bool {
    auto v = weakView.lock();
    return v ? IsEntityInert(v->runtime->GetRegistry(), entity) : false;
  });
}

void AttachRefStateMethods(sol::table& h, const std::weak_ptr<UIViewInstance>& weakView, Entity entity) {
  AttachRefStateSetters(h, weakView, entity);
  AttachRefStateGetters(h, weakView, entity);
}

void RegisterRefEventHandler(const std::shared_ptr<UIViewInstance>& v, Entity entity, const std::string& eventName,
                             const sol::protected_function& fn) {
  Registry* r = v->runtime->GetRegistry();
  if (!r->IsAlive(entity)) return;
  if (eventName == "click" && r->HasComponent<UIButtonComponent>(entity)) {
    auto& btn = r->GetComponent<UIButtonComponent>(entity);
    const sol::protected_function prev = btn.clickFunction;
    std::weak_ptr<UIViewInstance> weakView = v;
    btn.clickFunction =
        v->runtime->GetLua()
            ->create_table_with("fn",
                                [weakView, prev, fn](sol::variadic_args va) {
                                  if (prev.valid()) {
                                    LogIfLuaError(prev(sol::as_args(va)), "UI ref previous click handler");
                                  }
                                  if (!LockMountedView(weakView)) return;
                                  LogIfLuaError(fn(sol::as_args(va)), "UI ref click handler");
                                })
            .get<sol::protected_function>("fn");
  } else if (eventName == "change") {
    if (const auto sIt = v->sliders.find(entity.id); sIt != v->sliders.end()) {
      sIt->second->changeListeners.push_back(fn);
    } else {
      v->changeCallbacks[entity.id].push_back(fn);
    }
  } else if (eventName == "submit") {
    v->submitCallbacks[entity.id].push_back(fn);
  }
}

sol::table CreateRefHandle(const std::shared_ptr<UIViewInstance>& view, Entity entity) {
  sol::state& lua = *view->runtime->GetLua();
  sol::table h = lua.create_table();
  h.set("entity", entity);
  std::weak_ptr<UIViewInstance> weakView = view;

  AttachRefTextMethods(h, weakView, entity);
  AttachRefValueMethods(h, weakView, entity);
  AttachRefStateMethods(h, weakView, entity);

  h.set_function(
      "on", [weakView, entity](const sol::table&, const std::string& eventName, const sol::protected_function& fn) {
        auto v = weakView.lock();
        if (!v || !fn.valid()) return;
        RegisterRefEventHandler(v, entity, eventName, fn);
      });

  return h;
}

struct SlotProjection {
  const std::vector<OxmlNode>* nodes{nullptr};
  sol::table callerScope{};
};

// Forward declaration for recursive node instantiation.
Entity InstantiateNode(const std::shared_ptr<UIViewInstance>& view, const OxmlNode& node, std::optional<Entity> parent,
                       const sol::table& scope, const SlotProjection* slotProjection,
                       const std::shared_ptr<RadioGroupState>& activeRadioGroup);

void EraseSubtreeChildOrderSlots(Registry* r, UIViewInstance& v, const Entity root) {
  std::vector<Entity> stack{root};
  while (!stack.empty()) {
    const Entity cur = stack.back();
    stack.pop_back();
    v.parentChildSlots.erase(cur.id);
    if (r->IsAlive(cur)) {
      r->ForEachChild(cur, [&stack](const Entity child) { stack.push_back(child); });
    }
  }
}

void ClearRepeaterSpawnedItems(const std::shared_ptr<UIViewInstance>& v, const std::shared_ptr<RepeaterRecord>& rec) {
  Registry* r = v->runtime->GetRegistry();
  for (const Entity e : rec->spawnedEntities) {
    EraseSubtreeChildOrderSlots(r, *v, e);
    if (r->IsAlive(e)) {
      r->BlamEntity(e);
    }
  }
  rec->spawnedEntities.clear();
  rec->itemRefreshList.Clear();
  std::erase_if(v->sliders, [r](const auto& kv) { return !r->IsAlive(kv.second->entity); });
  std::erase_if(v->changeCallbacks, [r](const auto& kv) { return !r->IsAlive(Entity(kv.first)); });
}

void SyncParentChildOrder(Registry* r, const UIViewInstance& v, const Entity parentEntity) {
  const auto it = v.parentChildSlots.find(parentEntity.id);
  if (it == v.parentChildSlots.end()) return;
  std::vector<Entity> desiredOrder;
  for (const auto& slot : it->second) {
    if (!slot.isRepeater) {
      if (r->IsAlive(slot.staticChild)) desiredOrder.push_back(slot.staticChild);
      continue;
    }
    const auto locked = slot.repeater.lock();
    if (!locked) continue;
    for (const Entity spawned : locked->spawnedEntities) {
      if (r->IsAlive(spawned)) desiredOrder.push_back(spawned);
    }
  }
  r->ReorderChildren(parentEntity, desiredOrder);
}

std::optional<std::size_t> FindFocusedRepeaterIndex(Registry* r, const std::vector<Entity>& spawned) {
  for (std::size_t i = 0; i < spawned.size(); ++i) {
    if (SubtreeHasFocus(r, spawned[i])) return i;
  }
  return std::nullopt;
}

void FinalizeRepeaterItems(Registry* r, const std::shared_ptr<UIViewInstance>& v,
                           const std::shared_ptr<RepeaterRecord>& rec,
                           const std::optional<std::size_t> prevFocusedIdx) {
  RunFullRefreshEntries(*v, rec->itemRefreshList);
  if (!v->IsActiveOrBuilding()) return;
  if (v->isInert || IsEntityInert(r, rec->parentEntity)) {
    for (const Entity e : rec->spawnedEntities) {
      SetSubtreeInert(r, e, true);
    }
  }
  if (!prevFocusedIdx.has_value() || rec->spawnedEntities.empty()) return;
  const std::size_t idx = std::min(*prevFocusedIdx, rec->spawnedEntities.size() - 1);
  if (const auto focusTarget = FindFirstFocusableInSubtree(r, rec->spawnedEntities[idx])) {
    // Suppress on-focus while restoring repeater selection so reactive rebuilds cannot re-trigger loops.
    FocusEntitySafe(r, *focusTarget, false);
  }
}

// Repeater rebuild instantiates child OXML trees which may contain nested repeaters.
// NOLINTNEXTLINE(misc-no-recursion)
void RebuildRepeaterItems(const std::shared_ptr<UIViewInstance>& v, const std::shared_ptr<RepeaterRecord>& rec,
                          const sol::table& scope, const SlotProjection* projPtr,
                          const std::shared_ptr<RadioGroupState>& activeRadioGroup) {
  Registry* r = v->runtime->GetRegistry();
  if (!r->IsAlive(rec->parentEntity)) return;

  const std::optional<std::size_t> prevFocusedIdx = FindFocusedRepeaterIndex(r, rec->spawnedEntities);
  ClearRepeaterSpawnedItems(v, rec);

  sol::state& lua = *v->runtime->GetLua();
  const sol::object listObj = EvalBindingExpr(lua, rec->clause.listExpr, scope);
  if (!listObj.is<sol::table>()) return;

  auto* prevSink = v->activeRefreshSink;
  v->activeRefreshSink = &rec->itemRefreshList;
  const sol::table listTbl = listObj.as<sol::table>();
  const std::size_t len = listTbl.size();
  for (std::size_t idx = 1; idx <= len; ++idx) {
    sol::object itemVal = listTbl.get<sol::object>(idx);
    if (!itemVal.valid() || itemVal == sol::lua_nil) continue;
    sol::table itemVars = lua.create_table();
    itemVars.set(rec->clause.itemVar, itemVal);
    itemVars.set("__item", itemVal);
    if (!rec->clause.indexVar.empty()) {
      itemVars.set(rec->clause.indexVar, static_cast<int>(idx));
    }
    sol::table childScope = v->MakeScope(itemVars);
    const Entity spawned =
        InstantiateNode(v, rec->itemTemplate, rec->parentEntity, childScope, projPtr, activeRadioGroup);
    rec->spawnedEntities.push_back(spawned);
  }
  v->activeRefreshSink = prevSink;
  FinalizeRepeaterItems(r, v, rec, prevFocusedIdx);
  SyncParentChildOrder(r, *v, rec->parentEntity);
}

// Repeater mounting delegates to RebuildRepeaterItems which recursively instantiates child nodes.
// NOLINTNEXTLINE(misc-no-recursion)
void MountRepeaterNode(const std::shared_ptr<UIViewInstance>& view, const OxmlNode& node, Entity parentEntity,
                       const sol::table& scope, const SlotProjection* slotProjection,
                       const std::shared_ptr<RadioGroupState>& activeRadioGroup) {
  const OxmlEachClause clause = OxmlParser::ParseEachClause(node.GetAttr("each"));
  if (!clause.valid) {
    Logger::Error("OXML: invalid each clause '" + node.GetAttr("each") + "'");
    return;
  }

  OxmlNode cleanTemplate = node;
  cleanTemplate.attributes.erase("each");
  cleanTemplate.attributes.erase("item-key");

  auto rec = std::make_shared<RepeaterRecord>();
  rec->parentEntity = parentEntity;
  rec->itemTemplate = std::move(cleanTemplate);
  rec->clause = clause;
  std::unordered_set<std::string> extractedListDeps;
  ExtractExprIdentifiers(clause.listExpr, extractedListDeps);
  rec->listDeps.assign(extractedListDeps.begin(), extractedListDeps.end());
  view->parentChildSlots[parentEntity.id].push_back(ChildOrderSlot{.repeater = rec, .isRepeater = true});

  std::weak_ptr<UIViewInstance> weakView = view;
  std::vector<OxmlNode> savedSlots = (slotProjection != nullptr && slotProjection->nodes != nullptr)
                                         ? *slotProjection->nodes
                                         : std::vector<OxmlNode>{};
  sol::table savedCallerScope = slotProjection != nullptr ? slotProjection->callerScope : sol::table{};

  // Repeater refresh callback invokes RebuildRepeaterItems which traverses child OXML subtrees.
  // NOLINTNEXTLINE(misc-no-recursion)
  auto rebuild = [weakView, rec, scope = scope, savedSlots = std::move(savedSlots),
                  savedCallerScope = std::move(savedCallerScope), activeRadioGroup = activeRadioGroup]() {
    auto v = LockActiveView(weakView);
    if (!v) return;
    const SlotProjection savedProj{&savedSlots, savedCallerScope};
    const SlotProjection* projPtr = savedSlots.empty() && !savedCallerScope.valid() ? nullptr : &savedProj;
    RebuildRepeaterItems(v, rec, scope, projPtr, activeRadioGroup);
  };

  rebuild();
  view->AddRefreshEntry(RefreshEntry{
      .pendingDeps = {},
      .producesKey = {},
      .simpleFn = {},
      // NOLINTNEXTLINE(misc-no-recursion)
      .dirtyFn =
          [weakView, rec, rebuild = std::move(rebuild)](DirtyKeyBuffer* dirtyKeys) {
            auto v = LockActiveView(weakView);
            if (!v) return;
            if (dirtyKeys == nullptr || rec->listDeps.empty() || MatchesAnyDirtyKey(rec->listDeps, *dirtyKeys)) {
              rebuild();
            } else {
              RunIndexedRefreshEntries(*v, rec->itemRefreshList, dirtyKeys);
            }
          },
  });
}

bool IsReservedCallSiteAttr(const std::string& key) {
  return key == "if" || key == "visible" || key == "ref" || key == "slot";
}

sol::object EvalBoundAttrValue(sol::state& lua, const std::string& rawVal, const sol::table& scope) {
  std::string pureExpr;
  if (OxmlParser::IsPureBinding(rawVal, pureExpr)) {
    return EvalBindingExpr(lua, pureExpr, scope);
  }
  return sol::make_object(lua, EvalInterpolatedString(lua, rawVal, scope));
}

void ApplyCompositeNodeBindings(const std::shared_ptr<UIViewInstance>& view, Entity rootEnt, const OxmlNode& node,
                                const sol::table& scope) {
  if (node.HasAttr("ref")) {
    view->refsTable.set(node.GetAttr("ref"), CreateRefHandle(view, rootEnt));
  }
  if (node.HasAttr("if")) {
    BindVisibilityAttribute(view, rootEnt, node.GetAttr("if"), scope);
  }
  if (node.HasAttr("visible")) {
    const std::string rawVis = node.GetAttr("visible");
    if (OxmlParser::ContainsBinding(rawVis)) {
      BindVisibilityAttribute(view, rootEnt, rawVis, scope);
    } else {
      SetEntityVisibility(view->runtime->GetRegistry(), rootEnt, ParseBoolStr(rawVis, true));
    }
  }
}

// Imported <Use> components instantiate a child OXML subtree via InstantiateNode.
// NOLINTNEXTLINE(misc-no-recursion)
Entity InstantiateImportedUse(const std::shared_ptr<UIViewInstance>& view, const OxmlNode& node,
                              const OxmlDocument& importedDoc, std::optional<Entity> parent, const sol::table& scope,
                              const std::shared_ptr<RadioGroupState>& activeRadioGroup) {
  sol::state& lua = *view->runtime->GetLua();
  sol::table paramVars = lua.create_table();
  for (const auto& p : importedDoc.params) {
    paramVars[p.name] = p.defaultValue;
  }
  std::weak_ptr<UIViewInstance> weakView = view;
  for (const auto& [k, rawVal] : node.attributes) {
    if (IsReservedCallSiteAttr(k)) continue;
    if (OxmlParser::ContainsBinding(rawVal)) {
      paramVars[k] = EvalBoundAttrValue(lua, rawVal, scope);
      std::string valStr = rawVal;
      std::unordered_set<std::string> deps;
      ExtractInterpolatedIdentifiers(valStr, deps);
      view->AddRefreshFn(
          [weakView, paramVars, key = k, valStr = std::move(valStr), scope = scope]() mutable {
            auto v = LockActiveView(weakView);
            if (!v) return;
            paramVars[key] = EvalBoundAttrValue(*v->runtime->GetLua(), valStr, scope);
          },
          std::move(deps), k);
    } else {
      paramVars[k] = rawVal;
    }
  }
  sol::table templateScope = view->MakeScope(paramVars);
  Entity rootEnt{};
  if (importedDoc.roots.empty()) {
    rootEnt = view->runtime->GetRegistry()->CreateEntity();
  } else {
    const SlotProjection proj{&node.children, scope};
    rootEnt = InstantiateNode(view, importedDoc.roots.front(), parent, templateScope, &proj, activeRadioGroup);
  }
  ApplyCompositeNodeBindings(view, rootEnt, node, scope);
  return rootEnt;
}

void BindCustomWidgetAttributes(const std::shared_ptr<UIViewInstance>& view, const OxmlNode& node,
                                const sol::table& descriptor, const sol::table& scope, sol::table& props,
                                const sol::table& instanceCtx) {
  sol::state& lua = *view->runtime->GetLua();
  if (const sol::optional<sol::table> defaults = descriptor["props"]; defaults) {
    for (const auto& [k, v] : *defaults) {
      props[k] = v;
    }
  }
  const sol::optional<sol::protected_function> onPropChanged = descriptor["on_prop_changed"];
  std::weak_ptr<UIViewInstance> weakView = view;

  for (const auto& [k, rawVal] : node.attributes) {
    if (IsReservedCallSiteAttr(k)) continue;
    if (!OxmlParser::ContainsBinding(rawVal)) {
      props[k] = rawVal;
      continue;
    }
    props[k] = EvalBoundAttrValue(lua, rawVal, scope);
    std::string valStr = rawVal;
    std::unordered_set<std::string> deps;
    ExtractInterpolatedIdentifiers(valStr, deps);
    view->AddRefreshFn(
        [weakView, instanceCtx = instanceCtx, props = props, key = k, valStr = std::move(valStr), scope = scope,
         onPropChanged = onPropChanged]() mutable {
          auto v = LockActiveView(weakView);
          if (!v) return;
          sol::object nextVal = EvalBoundAttrValue(*v->runtime->GetLua(), valStr, scope);
          props[key] = nextVal;
          if (onPropChanged.has_value()) {
            LogIfLuaError((*onPropChanged)(instanceCtx, key, nextVal), "UI custom widget on_prop_changed");
          }
        },
        std::move(deps), k);
  }
}

// Custom Lua widgets instantiate their template or fallback panel through InstantiateNode.
// NOLINTNEXTLINE(misc-no-recursion)
Entity InstantiateCustomLuaWidget(const std::shared_ptr<UIViewInstance>& view, const OxmlNode& node,
                                  const sol::table& descriptor, std::optional<Entity> parent, const sol::table& scope,
                                  const std::shared_ptr<RadioGroupState>& activeRadioGroup) {
  sol::state& lua = *view->runtime->GetLua();
  sol::table props = lua.create_table();
  sol::table instanceCtx = lua.create_table();
  BindCustomWidgetAttributes(view, node, descriptor, scope, props, instanceCtx);

  Entity rootEnt{};
  bool createdFromTemplate = false;
  if (const sol::optional<std::string> tplStr = descriptor["template"]; tplStr && !tplStr->empty()) {
    const auto parsed = view->runtime->LoadCachedInlineOxml(*tplStr);
    if (parsed.ok && parsed.document && !parsed.document->roots.empty()) {
      sol::table tplScope = view->MakeScope(props);
      const SlotProjection proj{&node.children, scope};
      rootEnt = InstantiateNode(view, parsed.document->roots.front(), parent, tplScope, &proj, activeRadioGroup);
      createdFromTemplate = true;
    }
  }
  if (!createdFromTemplate) {
    OxmlNode panelNode = node;
    panelNode.tag = "Panel";
    rootEnt = InstantiateNode(view, panelNode, parent, scope, nullptr, activeRadioGroup);
  }
  ApplyCompositeNodeBindings(view, rootEnt, node, scope);

  instanceCtx.set("entity", rootEnt);
  instanceCtx.set("props", props);
  instanceCtx.set("refs", view->refsTable);
  instanceCtx.set("view", view->viewTable);

  if (const sol::optional<sol::protected_function> onMount = descriptor["on_mount"]; onMount) {
    LogIfLuaError((*onMount)(instanceCtx), "UI custom widget on_mount");
  }
  if (const sol::optional<sol::protected_function> onUnmount = descriptor["on_unmount"]; onUnmount) {
    const sol::protected_function& cb = *onUnmount;
    view->unmountFns.emplace_back(
        [cb, instanceCtx]() { LogIfLuaError(cb(instanceCtx), "UI custom widget on_unmount"); });
  }
  return rootEnt;
}

bool IsContainerTag(const std::string& tag) {
  return tag == "Canvas" || tag == "Panel" || tag == "Box" || tag == "Row" || tag == "Column" || tag == "Grid" ||
         tag == "ScrollView" || tag == "RadioGroup";
}

std::string ResolveInitialRadioValue(const std::shared_ptr<UIViewInstance>& view, const OxmlNode& node,
                                     const std::string& bindPath, const sol::table& scope, sol::state& lua) {
  if (!bindPath.empty() && view->context.valid()) {
    return ObjectToString(GetPathValue(view->context, bindPath));
  }
  if (node.HasAttr("value")) {
    return EvalInterpolatedString(lua, node.GetAttr("value"), scope);
  }
  return "";
}

std::shared_ptr<RadioGroupState> CreateRadioGroupState(const std::shared_ptr<UIViewInstance>& view,
                                                       const OxmlNode& node, const sol::table& scope, sol::state& lua) {
  auto rg = std::make_shared<RadioGroupState>();
  rg->bindPath = node.GetAttr("bind-value");
  rg->onChangeMethod = node.GetAttr("on-change");
  rg->currentValue = ResolveInitialRadioValue(view, node, rg->bindPath, scope, lua);
  if (!rg->bindPath.empty()) {
    std::unordered_set<std::string> deps;
    ExtractExprIdentifiers(rg->bindPath, deps);
    std::weak_ptr<UIViewInstance> weakView = view;
    view->AddRefreshFn(
        [weakView, rg]() {
          auto v = LockActiveView(weakView);
          if (!v || !v->context.valid()) return;
          Registry* r = v->runtime->GetRegistry();
          rg->currentValue = ObjectToString(GetPathValue(v->context, rg->bindPath));
          if (!v->IsActiveOrBuilding()) return;
          for (const auto& [btnEnt, btnVal] : rg->buttons) {
            SetEntityChecked(r, btnEnt, btnVal == rg->currentValue);
          }
        },
        std::move(deps));
  }
  return rg;
}

void ConfigureContainerEntity(const std::shared_ptr<UIViewInstance>& view, Entity entity, const OxmlNode& node,
                              const OssResolvedStyle& resolved, const sol::table& scope,
                              std::shared_ptr<RadioGroupState>& currentRadioGroup) {
  Registry* reg = view->runtime->GetRegistry();
  sol::state& lua = *view->runtime->GetLua();
  const bool isGrid = (node.tag == "Grid");
  const FlexDirection defaultDir = (node.tag == "Row" || isGrid) ? FlexDirection::Row : FlexDirection::Column;
  reg->AddComponent(entity, BuildFlexFromStyle(resolved.base, defaultDir, isGrid));
  AttachVisualBackground(reg, entity, node, resolved);
  if (node.tag == "ScrollView") {
    UIScrollComponent scroll;
    OssParser::ParseFloat(node.GetAttr("wheel-step", "36"), scroll.wheelStep);
    reg->AddComponent(entity, scroll);
  }
  const bool shouldClip = (node.tag == "ScrollView") ||
                          ParseBoolStr(node.GetAttr("clip", resolved.Get("clip", "false"))) ||
                          resolved.Get("overflow") == "hidden";
  if (shouldClip) {
    reg->AddComponent(entity, UIClipComponent{});
  }
  if (node.tag == "RadioGroup") {
    currentRadioGroup = CreateRadioGroupState(view, node, scope, lua);
  }
  if (node.HasAttr("on-click") || node.HasAttr("on-focus")) {
    const bool isDisabled = ParseBoolStr(node.GetAttr("disabled", resolved.Get("disabled", "false")), false);
    UIButtonComponent btn;
    btn.isActive = !isDisabled;
    ApplyButtonInputAttrs(node, btn);
    if (node.HasAttr("on-click")) {
      btn.clickFunction = MakeControllerItemCallback(view, node.GetAttr("on-click"), scope, lua);
    }
    ApplyButtonFocusAttr(view, node, btn, scope, lua);
    ApplyButtonSounds(node, resolved, btn);
    reg->AddComponent(entity, btn);
    ConfigureInteractiveFocus(reg, entity, node, resolved);
    SetEntityDisabled(reg, entity, isDisabled);
  }
}

void ConfigureWidgetByTag(const std::shared_ptr<UIViewInstance>& view, Entity entity,
                          const std::optional<Entity>& parent, const OxmlNode& node, const OssResolvedStyle& resolved,
                          const sol::table& scope, std::shared_ptr<RadioGroupState>& currentRadioGroup) {
  Registry* reg = view->runtime->GetRegistry();
  sol::state& lua = *view->runtime->GetLua();
  if (IsContainerTag(node.tag)) {
    ConfigureContainerEntity(view, entity, node, resolved, scope, currentRadioGroup);
  } else if (node.tag == "Label") {
    ConfigureLabelEntity(reg, entity, node, resolved, scope, lua);
  } else if (node.tag == "Image") {
    AttachVisualBackground(reg, entity, node, resolved);
  } else if (node.tag == "Button") {
    AttachVisualBackground(reg, entity, node, resolved);
    ConfigureButtonEntity(view, entity, node, resolved, scope);
  } else if (node.tag == "ProgressBar") {
    ConfigureProgressBarEntity(reg, entity, node, resolved, scope, lua);
  } else if (node.tag == "Toggle") {
    AttachVisualBackground(reg, entity, node, resolved);
    ConfigureToggleEntity(view, entity, node, resolved, scope);
  } else if (node.tag == "RadioButton") {
    AttachVisualBackground(reg, entity, node, resolved);
    ConfigureRadioButtonEntity(view, entity, node, resolved, scope, currentRadioGroup);
  } else if (node.tag == "Slider") {
    ConfigureSliderEntity(view, entity, node, resolved, scope);
  } else if (node.tag == "Tooltip") {
    ConfigureTooltipEntity(view, entity, parent, node, resolved, scope);
  } else if (node.tag == "Dropdown" || node.tag == "Select") {
    ConfigureDropdownEntity(view, entity, node, resolved, scope);
  } else if (node.tag == "TextInput") {
    ConfigureTextInputEntity(view, entity, node, resolved, scope);
  }
}

// Dispatches child node instantiation to repeater or single-node tree traversal.
// NOLINTNEXTLINE(misc-no-recursion)
void InstantiateSingleOrRepeater(const std::shared_ptr<UIViewInstance>& view, const OxmlNode& child,
                                 Entity parentEntity, const sol::table& scope, const SlotProjection* slotProjection,
                                 const std::shared_ptr<RadioGroupState>& currentRadioGroup) {
  if (child.HasAttr("each")) {
    MountRepeaterNode(view, child, parentEntity, scope, slotProjection, currentRadioGroup);
    return;
  }
  const Entity spawned = InstantiateNode(view, child, parentEntity, scope, slotProjection, currentRadioGroup);
  if (view->runtime->GetRegistry()->IsAlive(spawned)) {
    view->parentChildSlots[parentEntity.id].push_back(ChildOrderSlot{.staticChild = spawned});
  }
}

// Projects caller slot children or default fallback children into the parent entity hierarchy.
// NOLINTNEXTLINE(misc-no-recursion)
void InstantiateSlotProjection(const std::shared_ptr<UIViewInstance>& view, const OxmlNode& slotNode,
                               Entity parentEntity, const sol::table& templateScope,
                               const SlotProjection* slotProjection,
                               const std::shared_ptr<RadioGroupState>& currentRadioGroup) {
  const std::string slotName = slotNode.GetAttr("name");
  bool matchedAny = false;
  if (slotProjection != nullptr && slotProjection->nodes != nullptr) {
    const sol::table& effScope = slotProjection->callerScope.valid() ? slotProjection->callerScope : templateScope;
    for (const auto& candidate : *slotProjection->nodes) {
      if (candidate.GetAttr("slot") == slotName) {
        InstantiateSingleOrRepeater(view, candidate, parentEntity, effScope, nullptr, currentRadioGroup);
        matchedAny = true;
      }
    }
  }
  if (!matchedAny) {
    for (const auto& fallbackChild : slotNode.children) {
      InstantiateSingleOrRepeater(view, fallbackChild, parentEntity, templateScope, slotProjection, currentRadioGroup);
    }
  }
}

void AttachCanvasIfRoot(Registry* reg, const Entity entity, const OxmlNode& node, const bool hasParent) {
  if (node.tag != "Canvas" && hasParent) return;
  UICanvasComponent canvas(true, 0.0f, 0.0f, 0);
  if (node.HasAttr("base-layer")) {
    float bl = 0.0f;
    if (OssParser::ParseFloat(node.GetAttr("base-layer"), bl)) canvas.baseLayer = static_cast<int>(bl);
  }
  reg->AddComponent(entity, canvas);
}

// NOLINTNEXTLINE(misc-no-recursion)
void InstantiateChildNodes(const std::shared_ptr<UIViewInstance>& view, const OxmlNode& node, const Entity entity,
                           const sol::table& scope, const SlotProjection* slotProjection,
                           const std::shared_ptr<RadioGroupState>& currentRadioGroup) {
  const bool isDropdown = (node.tag == "Dropdown" || node.tag == "Select");
  for (const auto& child : node.children) {
    if (isDropdown && child.tag == "Option") {
      continue;
    }
    if (child.tag == "Slot") {
      InstantiateSlotProjection(view, child, entity, scope, slotProjection, currentRadioGroup);
      continue;
    }
    InstantiateSingleOrRepeater(view, child, entity, scope, slotProjection, currentRadioGroup);
  }
}

// Recursively instantiates an OXML element and its child hierarchy into ECS entities.
// NOLINTNEXTLINE(misc-no-recursion)
Entity InstantiateNode(const std::shared_ptr<UIViewInstance>& view, const OxmlNode& node, std::optional<Entity> parent,
                       const sol::table& scope, const SlotProjection* slotProjection,
                       const std::shared_ptr<RadioGroupState>& activeRadioGroup) {
  Registry* reg = view->runtime->GetRegistry();
  sol::state& lua = *view->runtime->GetLua();

  if (const auto useIt = view->importedUses.find(node.tag);
      useIt != view->importedUses.end() && useIt->second != nullptr) {
    return InstantiateImportedUse(view, node, *useIt->second, parent, scope, activeRadioGroup);
  }
  if (const sol::table* customDesc = view->runtime->FindCustomWidget(node.tag); customDesc != nullptr) {
    return InstantiateCustomLuaWidget(view, node, *customDesc, parent, scope, activeRadioGroup);
  }

  const Entity entity = reg->CreateEntity();
  if (parent.has_value()) {
    reg->SetParent(entity, *parent);
  }

  const auto classes = ResolveNodeClasses(node, scope, lua);
  const auto inlineProps = CollectInlineStyleProps(node, scope, lua);
  const OssResolvedStyle resolved = view->stylesheet->Resolve(node.tag, classes, node.GetAttr("id"), inlineProps);

  AttachCanvasIfRoot(reg, entity, node, parent.has_value());
  AttachCommonComponents(reg, entity, node, resolved);

  std::shared_ptr<RadioGroupState> currentRadioGroup = activeRadioGroup;
  ConfigureWidgetByTag(view, entity, parent, node, resolved, scope, currentRadioGroup);
  if (node.tag != "Tooltip" && node.HasAttr("tooltip")) {
    AttachTooltipAttribute(view, entity, node, scope);
  }
  ApplyResolvedMaterialId(reg, entity, node, resolved);

  if (node.HasAttr("ref")) {
    view->refsTable.set(node.GetAttr("ref"), CreateRefHandle(view, entity));
  }

  RegisterAttributeBindings(view, entity, node, scope);
  InstantiateChildNodes(view, node, entity, scope, slotProjection, currentRadioGroup);

  return entity;
}

bool IsTableObservable(const sol::table& tbl) { return tbl.valid() && tbl.get_or("__is_observable", false); }

void SubscribeObservableTable(sol::table& obsTbl, const std::function<void(std::string_view)>& fn) {
  sol::protected_function subFn = obsTbl.get<sol::protected_function>("__subscribe");
  if (subFn.valid()) {
    LogIfLuaError(subFn(obsTbl, fn), "UI observable __subscribe");
  }
}

void AppendUniqueStr(std::vector<std::string>& out, const std::string& val) {
  if (!val.empty() && std::ranges::find(out, val) == out.end()) {
    out.push_back(val);
  }
}

struct LoadedViewResources {
  std::shared_ptr<const OssStylesheet> stylesheet{EmptyStylesheet()};
  std::shared_ptr<const std::vector<std::string>> styleStaticAssetIds{EmptyAssetIdList()};
  std::unordered_map<std::string, std::shared_ptr<const OxmlDocument>> uses{};
  std::vector<std::shared_ptr<const std::vector<std::string>>> useStaticAssetIds{};
  std::vector<std::string> watchedPaths{};
  std::string errorFile{};
  std::string error{};
  int errorLine = 0;
  bool ok = true;

  void RecordError(std::string file, int line, std::string msg) {
    if (!ok) return;
    ok = false;
    errorFile = std::move(file);
    errorLine = line;
    error = std::move(msg);
  }
};

void LoadDeclaredStylesForView(UIRuntime* runtime, const OxmlDocument& doc,
                               std::vector<UIRuntime::CachedOssLoadResult>& outParts, LoadedViewResources& out,
                               const bool bypassCache) {
  for (const auto& styleImp : doc.styles) {
    auto loaded = runtime->LoadCachedOssFile(styleImp.src, bypassCache);
    AppendUniqueStr(out.watchedPaths, loaded.resolvedPath);
    if (loaded.missing) {
      const std::string msg = "missing stylesheet '" + styleImp.src + "'";
      Logger::Error("ui.mount: " + msg);
      out.RecordError(styleImp.src, styleImp.line, msg);
      continue;
    }
    if (loaded.ok && loaded.stylesheet != nullptr) {
      outParts.push_back(std::move(loaded));
    } else {
      const std::string msg = "OSS parse error in '" + styleImp.src + "': " + loaded.error;
      Logger::Error("ui.mount: " + msg);
      out.RecordError(styleImp.src, loaded.errorLine, loaded.error);
    }
  }
}

void LoadExtraOptionStylesFromSources(UIRuntime* runtime, const std::vector<std::string>& extraStyles,
                                      std::vector<UIRuntime::CachedOssLoadResult>& outParts, LoadedViewResources& out,
                                      const bool bypassCache) {
  for (const std::string& s : extraStyles) {
    const bool isInline = (s.find('{') != std::string::npos);
    auto loaded = isInline ? runtime->LoadCachedInlineOss(s) : runtime->LoadCachedOssFile(s, bypassCache);
    AppendUniqueStr(out.watchedPaths, loaded.resolvedPath);
    if (loaded.missing) continue;
    if (loaded.ok && loaded.stylesheet != nullptr) {
      outParts.push_back(std::move(loaded));
    } else {
      out.RecordError(isInline ? "<inline-oss>" : s, loaded.errorLine, loaded.error);
    }
  }
}

std::vector<std::string> ExtractExtraStyleSources(const sol::optional<sol::table>& opts) {
  std::vector<std::string> sources;
  if (!opts.has_value()) return sources;
  const sol::optional<sol::table> extraStyles = (*opts)["styles"];
  if (!extraStyles) return sources;
  for (const auto& [_, val] : *extraStyles) {
    if (val.is<std::string>()) {
      sources.push_back(val.as<std::string>());
    }
  }
  return sources;
}

void LoadUsesForView(UIRuntime* runtime, const OxmlDocument& doc, LoadedViewResources& out, const bool bypassCache) {
  for (const auto& useImp : doc.uses) {
    const bool isInline = (!useImp.src.empty() && useImp.src.front() == '<');
    auto loaded =
        isInline ? runtime->LoadCachedInlineOxml(useImp.src) : runtime->LoadCachedOxmlFile(useImp.src, bypassCache);
    AppendUniqueStr(out.watchedPaths, loaded.resolvedPath);
    if (loaded.missing) {
      const std::string msg = "missing <Use src='" + useImp.src + "'>";
      Logger::Error("ui.mount: " + msg);
      out.RecordError(useImp.src, useImp.line, msg);
      continue;
    }
    if (loaded.ok && loaded.document != nullptr) {
      out.uses[useImp.name] = std::move(loaded.document);
      if (loaded.staticAssetIds != nullptr && !loaded.staticAssetIds->empty()) {
        out.useStaticAssetIds.push_back(std::move(loaded.staticAssetIds));
      }
    } else {
      const std::string msg = "failed to parse <Use src='" + useImp.src + "'>: " + loaded.error;
      Logger::Error("ui.mount: " + msg);
      out.RecordError(useImp.src, loaded.errorLine, loaded.error);
    }
  }
}

LoadedViewResources LoadResourcesForDocument(UIRuntime* runtime, const OxmlDocument& doc,
                                             const std::vector<std::string>& extraStyles,
                                             const std::string& resolvedMainPath, const bool bypassCache = false) {
  LoadedViewResources res;
  AppendUniqueStr(res.watchedPaths, resolvedMainPath);
  std::vector<UIRuntime::CachedOssLoadResult> styleParts;
  styleParts.reserve(doc.styles.size() + extraStyles.size());
  LoadDeclaredStylesForView(runtime, doc, styleParts, res, bypassCache);
  LoadExtraOptionStylesFromSources(runtime, extraStyles, styleParts, res, bypassCache);
  auto [mergedSheet, mergedAssetIds] = runtime->ResolveMergedStylesheet(styleParts);
  res.stylesheet = std::move(mergedSheet);
  res.styleStaticAssetIds = std::move(mergedAssetIds);
  LoadUsesForView(runtime, doc, res, bypassCache);
  return res;
}

void CollectStaticRefsFromDoc(const OxmlDocument& doc, std::vector<std::string>& outIds) {
  const OxmlAssetRefs refs = OxmlParser::CollectStaticAssetRefs(doc);
  for (const auto& id : refs.spriteIds) AppendUniqueStr(outIds, id);
  for (const auto& id : refs.fontIds) AppendUniqueStr(outIds, id);
  for (const auto& id : refs.audioIds) AppendUniqueStr(outIds, id);
}

void CollectStaticRefsFromStylesheet(const OssStylesheet& sheet, std::vector<std::string>& outIds) {
  static constexpr const char* kAssetPropKeys[] = {
      "font", "sprite", "icon", "sound-hover", "sound-click", "sound-press", "sound-focus", "sound",
  };
  for (const auto& rule : sheet.rules) {
    for (const char* key : kAssetPropKeys) {
      const auto it = rule.properties.find(key);
      if (it == rule.properties.end()) continue;
      const std::string resolved = StripStyleQuotes(sheet.ResolveVariables(it->second));
      if (!resolved.empty() && !OxmlParser::ContainsBinding(resolved)) {
        AppendUniqueStr(outIds, resolved);
      }
    }
  }
}

std::shared_ptr<const std::vector<std::string>> BuildDocStaticAssetIds(const OxmlDocument& doc) {
  auto ids = std::make_shared<std::vector<std::string>>();
  CollectStaticRefsFromDoc(doc, *ids);
  if (ids->empty()) return EmptyAssetIdList();
  return ids;
}

std::shared_ptr<const std::vector<std::string>> BuildStylesheetStaticAssetIds(const OssStylesheet& sheet) {
  auto ids = std::make_shared<std::vector<std::string>>();
  CollectStaticRefsFromStylesheet(sheet, *ids);
  if (ids->empty()) return EmptyAssetIdList();
  return ids;
}

bool CanAcquireAssetType(AssetType type, SDL_Renderer* renderer, MIX_Mixer* mixer) {
  switch (type) {
    case AssetType::Texture:
      return renderer != nullptr;
    case AssetType::Font:
      return TTF_WasInit() > 0;
    case AssetType::Audio:
      return mixer != nullptr;
    default:
      return false;
  }
}

void AppendUniqueAssetIds(const std::shared_ptr<const std::vector<std::string>>& ids,
                          std::vector<std::string>& candidates) {
  if (!ids) return;
  for (const std::string& id : *ids) {
    AppendUniqueStr(candidates, id);
  }
}

std::vector<std::string> AcquireViewCatalogAssets(
    UIRuntime* runtime, const std::shared_ptr<const std::vector<std::string>>& docAssetIds,
    const std::shared_ptr<const std::vector<std::string>>& styleAssetIds,
    const std::vector<std::shared_ptr<const std::vector<std::string>>>& useAssetIds) {
  std::vector<std::string> acquired;
  AssetManager* am = runtime != nullptr ? runtime->GetAssetManager() : nullptr;
  if (am == nullptr) return acquired;

  std::vector<std::string> candidates;
  AppendUniqueAssetIds(docAssetIds, candidates);
  for (const auto& ids : useAssetIds) {
    AppendUniqueAssetIds(ids, candidates);
  }
  AppendUniqueAssetIds(styleAssetIds, candidates);
  if (candidates.empty()) return acquired;

  Registry* reg = runtime->GetRegistry();
  const auto* ctx = reg != nullptr ? reg->TryGet<EngineContext>() : nullptr;
  SDL_Renderer* renderer = ctx != nullptr ? ctx->sdlRenderer : nullptr;
  MIX_Mixer* mixer = ctx != nullptr ? ctx->mixer : nullptr;

  for (const auto& id : candidates) {
    const CatalogEntry* entry = am->GetCatalog().Find(id);
    if (entry == nullptr || !CanAcquireAssetType(entry->type, renderer, mixer)) continue;
    if (am->Acquire(id, renderer, mixer)) {
      acquired.push_back(id);
    }
  }
  return acquired;
}

void SeedParamsFromDocument(const std::shared_ptr<UIViewInstance>& view, const OxmlDocument& doc, sol::state& lua) {
  view->params = lua.create_table();
  for (const auto& p : doc.params) {
    view->params[p.name] = p.defaultValue;
  }
  if (view->paramOverrides.valid()) {
    for (const auto& [k, v] : view->paramOverrides) view->params[k] = v;
  }
}

void SyncRecordWatchTimes(std::vector<std::string>& destFiles,
                          std::unordered_map<std::string, fs::file_time_type>& destTimes,
                          std::vector<std::string> newFiles) {
  destFiles = std::move(newFiles);
  destTimes.clear();
  std::error_code ec;
  for (const auto& f : destFiles) {
    if (fs::exists(f, ec)) {
      destTimes[f] = fs::last_write_time(f, ec);
    }
  }
}

void MergeNewWatchPaths(std::vector<std::string>& destFiles,
                        std::unordered_map<std::string, fs::file_time_type>& destTimes,
                        const std::vector<std::string>& discoveredFiles) {
  std::error_code ec;
  for (const auto& f : discoveredFiles) {
    AppendUniqueStr(destFiles, f);
    if (destTimes.find(f) == destTimes.end() && fs::exists(f, ec)) {
      destTimes[f] = fs::last_write_time(f, ec);
    }
  }
}

void ApplyMountOptions(const sol::optional<sol::table>& opts, const std::shared_ptr<UIViewInstance>& view,
                       std::optional<Entity>& parentEntity) {
  if (!opts.has_value()) return;
  const sol::table& o = *opts;
  if (const sol::optional<Entity> p = o["parent"]; p) parentEntity = *p;
  if (const sol::optional<sol::table> ctx = o["context"]; ctx) view->context = *ctx;
  if (const sol::optional<sol::table> ctrl = o["controller"]; ctrl) view->controller = *ctrl;
  if (const sol::optional<sol::table> prm = o["params"]; prm) {
    view->paramOverrides = *prm;
  }
}

void BindViewContextObservable(const std::weak_ptr<UIViewInstance>& weakView) {
  auto v = weakView.lock();
  if (!v || !IsTableObservable(v->context)) return;
  SubscribeObservableTable(v->context, [weakView](const std::string_view changedKey) {
    if (auto locked = weakView.lock()) {
      locked->RefreshKey(changedKey);
    }
  });
}

void BindMountViewContextMethods(sol::table& vt, const std::weak_ptr<UIViewInstance>& weakView) {
  vt.set_function("refresh", [weakView](const sol::table&) {
    if (auto v = weakView.lock()) v->Refresh();
  });
  vt.set_function("set_context", [weakView](const sol::table&, const sol::table& newCtx) {
    if (auto v = weakView.lock()) {
      v->context = newCtx;
      BindViewContextObservable(weakView);
      v->Refresh();
    }
  });
  vt.set_function("get_context", [weakView](const sol::table&) -> sol::object {
    const auto v = weakView.lock();
    return v ? sol::object(v->context) : sol::object(sol::lua_nil);
  });
}

void BindMountViewVisibilityAndFocusMethods(sol::table& vt, const std::weak_ptr<UIViewInstance>& weakView) {
  vt.set_function("show", [weakView](const sol::table&) {
    if (auto v = weakView.lock()) SetEntityVisibility(v->runtime->GetRegistry(), v->rootEntity, true);
  });
  vt.set_function("hide", [weakView](const sol::table&) {
    if (auto v = weakView.lock()) SetEntityVisibility(v->runtime->GetRegistry(), v->rootEntity, false);
  });
  vt.set_function("set_inert", [weakView](const sol::table&, const bool inert) {
    if (auto v = weakView.lock()) v->SetInert(inert);
  });
  vt.set_function("is_inert", [weakView](const sol::table&) -> bool {
    const auto v = weakView.lock();
    return v ? v->isInert : false;
  });
  vt.set_function("focus_first", [weakView](const sol::table&) -> sol::optional<Entity> {
    const auto v = weakView.lock();
    if (!v || !v->IsCurrentlyMounted()) return sol::nullopt;
    Registry* r = v->runtime->GetRegistry();
    if (const auto target = FindFirstFocusableInSubtree(r, v->rootEntity)) {
      FocusEntitySafe(r, *target);
      return *target;
    }
    return sol::nullopt;
  });
}

void PopulateMountViewTable(const std::shared_ptr<UIViewInstance>& view) {
  const std::weak_ptr<UIViewInstance> weakView = view;
  BindViewContextObservable(weakView);

  sol::table vt = view->viewTable;
  vt.set("root", view->rootEntity);
  vt.set("refs", view->refsTable);
  BindMountViewContextMethods(vt, weakView);
  BindMountViewVisibilityAndFocusMethods(vt, weakView);
  vt.set_function("is_mounted", [weakView](const sol::table&) -> bool {
    const auto v = weakView.lock();
    return v ? v->IsCurrentlyMounted() : false;
  });
  vt.set_function("unmount", [weakView](const sol::table&) {
    if (auto v = weakView.lock()) v->Unmount();
  });
  vt.set_function("destroy", [weakView](const sol::table&) {
    if (auto v = weakView.lock()) v->Unmount();
  });
}

void RebuildViewTreeForReload(UIRuntime* runtime, const std::shared_ptr<UIViewInstance>& v,
                              const std::shared_ptr<const OxmlDocument>& doc,
                              const std::shared_ptr<const std::vector<std::string>>& docAssetIds,
                              LoadedViewResources& resources, const std::optional<Entity>& savedParent) {
  std::vector<std::string> newlyAcquired =
      AcquireViewCatalogAssets(runtime, docAssetIds, resources.styleStaticAssetIds, resources.useStaticAssetIds);
  std::vector<std::string> prevAcquired = std::move(v->acquiredAssetIds);

  Registry* reg = runtime->GetRegistry();
  if (reg != nullptr && reg->IsAlive(v->rootEntity)) {
    reg->BlamEntity(v->rootEntity);
  }
  v->refreshList_.Clear();
  v->unmountFns.clear();
  v->sliders.clear();
  v->changeCallbacks.clear();
  v->parentChildSlots.clear();
  v->inertSubtreeRoots.clear();
  v->stylesheet = std::move(resources.stylesheet);
  v->importedUses = std::move(resources.uses);
#ifndef OCTARINE_SHIPPED
  v->document = doc;
#endif
  v->acquiredAssetIds = std::move(newlyAcquired);
  if (AssetManager* am = runtime->GetAssetManager(); am != nullptr && !prevAcquired.empty()) {
    am->ReleaseAll(prevAcquired);
  }

  SeedParamsFromDocument(v, *doc, *runtime->GetLua());
  const sol::table reloadedScope = v->MakeScope();
  {
    const UIViewInstance::BuildingTreeGuard guard(*v);
    v->rootEntity = InstantiateNode(v, doc->roots.front(), savedParent, reloadedScope, nullptr, nullptr);
  }
  v->viewTable.set("root", v->rootEntity);
  v->Refresh();
}

bool ReloadMountedView(UIRuntime* runtime, const std::shared_ptr<UIViewInstance>& v, const std::string& sourceStr,
                       const std::optional<Entity>& savedParent, std::vector<std::string>* watchedFilesOut = nullptr,
                       std::unordered_map<std::string, fs::file_time_type>* lastWriteTimesOut = nullptr,
                       const bool forceReload = false) {
  if (v == nullptr || !v->IsCurrentlyMounted()) return false;
  const auto reParsed = runtime->LoadCachedOxmlFile(sourceStr, forceReload);
  if (reParsed.missing) {
    const std::string err = "failed to read OXML asset '" + sourceStr + "'";
    Logger::Error("UIRuntime: hot-reload " + err);
    runtime->RecordDiagnosticsError(sourceStr, 0, err);
    return false;
  }
  if (!reParsed.ok || !reParsed.document || reParsed.document->roots.empty()) {
    const std::string err = reParsed.error.empty() ? "OXML document contains no root elements" : reParsed.error;
    Logger::Error("UIRuntime: hot-reload OXML parse error: " + err);
    runtime->RecordDiagnosticsError(reParsed.resolvedPath.empty() ? sourceStr : reParsed.resolvedPath,
                                    reParsed.errorLine, err);
    return false;
  }

  LoadedViewResources resources =
      LoadResourcesForDocument(runtime, *reParsed.document, v->extraStyleSources, reParsed.resolvedPath, forceReload);
  if (!resources.ok) {
    if (watchedFilesOut != nullptr && lastWriteTimesOut != nullptr) {
      MergeNewWatchPaths(*watchedFilesOut, *lastWriteTimesOut, resources.watchedPaths);
    }
    runtime->RecordDiagnosticsError(resources.errorFile, resources.errorLine, resources.error);
    return false;
  }

  RebuildViewTreeForReload(runtime, v, reParsed.document, reParsed.staticAssetIds, resources, savedParent);

  if (watchedFilesOut != nullptr && lastWriteTimesOut != nullptr) {
    SyncRecordWatchTimes(*watchedFilesOut, *lastWriteTimesOut, resources.watchedPaths);
  }
  runtime->RecordDiagnosticsSuccess(std::move(resources.watchedPaths), /*isReload=*/true);
  return true;
}

constexpr std::size_t kMaxFileDocumentCacheEntries = 256;
constexpr std::size_t kMaxInlineDocumentCacheEntries = 256;
constexpr std::size_t kMaxMergedStylesheetCacheEntries = 128;

std::uint64_t Fnv1a64(const std::string_view data) noexcept {
  std::uint64_t hash = 14695981039346656037ULL;
  for (const char c : data) {
    hash ^= static_cast<std::uint8_t>(c);
    hash *= 1099511628211ULL;
  }
  return hash;
}

std::uint64_t HashGenerationList(const std::vector<std::uint64_t>& gens) noexcept {
  std::uint64_t hash = 14695981039346656037ULL;
  for (const std::uint64_t g : gens) {
    hash ^= g;
    hash *= 1099511628211ULL;
  }
  return hash;
}

template <typename MapT>
void EvictOldestCacheEntry(MapT& cache, const std::size_t maxEntries) {
  if (cache.size() < maxEntries || cache.empty()) return;
  auto oldest = cache.begin();
  for (auto it = std::next(cache.begin()); it != cache.end(); ++it) {
    if (it->second.lastUsedTick < oldest->second.lastUsedTick) {
      oldest = it;
    }
  }
  cache.erase(oldest);
}

std::string ResolveTextAssetFullPath(const AssetManager& am, const std::string& pathOrId) {
  if (const CatalogEntry* entry = am.GetCatalog().Find(pathOrId); entry != nullptr) {
    return entry->fullPath;
  }
  const std::string filename = octarine::PathToUtf8(octarine::Utf8Path(pathOrId).filename());
  if (const CatalogEntry* byFile = am.GetCatalog().Find(filename); byFile != nullptr) {
    return byFile->fullPath;
  }
  return am.GetFullPath(pathOrId);
}

std::optional<std::string> ResolveAssetPakEntryKey(const AssetManager& am, const std::string& fullPath) {
  const AssetPak* pak = am.GetAssetPak();
  if (pak == nullptr || !pak->IsOpen()) return std::nullopt;
  if (pak->Contains(fullPath)) return fullPath;

  const fs::path normFullPath = octarine::Utf8Path(fullPath).lexically_normal();
  std::string normFullStr = octarine::PathToGenericUtf8(normFullPath);
  if (normFullStr != fullPath && pak->Contains(normFullStr)) {
    return normFullStr;
  }

  const std::string basePathStr = am.GetBasePath();
  if (basePathStr.empty()) return std::nullopt;
  fs::path normBase = octarine::Utf8Path(basePathStr).lexically_normal();
  while (normBase.filename().empty() && normBase.has_parent_path() && normBase != normBase.root_path()) {
    normBase = normBase.parent_path();
  }
  const fs::path rel = normFullPath.lexically_relative(normBase);
  if (!rel.empty() && rel != "." && *rel.begin() != "..") {
    std::string relStr = octarine::PathToGenericUtf8(rel);
    if (pak->Contains(relStr)) return relStr;
  }
  return std::nullopt;
}

std::optional<std::string> ReadTextFromOpenAssetIO(const AssetManager& am, const std::string& fullPath) {
  SDL_IOStream* io = am.OpenAssetIO(fullPath);
  if (io == nullptr) return std::nullopt;
  std::size_t size = 0;
  void* data = SDL_LoadFile_IO(io, &size, true);
  if (data == nullptr) return std::nullopt;
  std::string text(static_cast<const char*>(data), size);
  SDL_free(data);
  return text;
}

struct ProbedAssetSource {
  std::string fullPath{};
  std::string cacheKey{};
  fs::file_time_type mtime{};
  std::uintmax_t fileSize = 0;
  const AssetPak* pak = nullptr;
  bool resolved = false;
  bool blockedByShippedPak = false;
  bool isPak = false;
  bool hasValidStamp = false;
};

ProbedAssetSource ProbeAssetSource(const AssetManager& am, const std::string& pathOrId) {
  ProbedAssetSource probed;
  probed.fullPath = ResolveTextAssetFullPath(am, pathOrId);
  if (probed.fullPath.empty()) return probed;
  probed.resolved = true;

  if (const AssetPak* pak = am.GetAssetPak(); pak != nullptr && pak->IsOpen()) {
    if (const auto pakKey = ResolveAssetPakEntryKey(am, probed.fullPath); pakKey.has_value()) {
      probed.isPak = true;
      probed.pak = pak;
      probed.cacheKey = "pak:" + *pakKey;
      probed.hasValidStamp = true;
      return probed;
    }
#if defined(OCTARINE_SHIPPED) && !defined(OCTARINE_ALLOW_LOOSE_ASSETS)
    probed.blockedByShippedPak = true;
    return probed;
#endif
  }

  std::error_code canonEc;
  const fs::path inputPath = octarine::Utf8Path(probed.fullPath);
  fs::path canonical = fs::weakly_canonical(inputPath, canonEc);
  if (canonEc) {
    canonical = inputPath.lexically_normal();
  }
  probed.cacheKey = "file:" + octarine::PathToGenericUtf8(canonical);

  std::error_code mtimeEc;
  std::error_code sizeEc;
  const auto mtime = fs::last_write_time(canonical, mtimeEc);
  const auto sz = fs::file_size(canonical, sizeEc);
  if (!mtimeEc && !sizeEc) {
    probed.mtime = mtime;
    probed.fileSize = sz;
    probed.hasValidStamp = true;
  }
  return probed;
}

}  // namespace

UIRuntime::UIRuntime(sol::state* lua, Registry* registry, AssetManager* assetManager)
    : lua_(lua), registry_(registry), asset_manager_(assetManager) {}

AssetManager* UIRuntime::GetAssetManager() const {
  if (asset_manager_ != nullptr) return asset_manager_;
  if (registry_ != nullptr) return registry_->TryGet<AssetManager>();
  return nullptr;
}

void UIRuntime::ClearDocumentCaches() {
  oxml_file_cache_.clear();
  oxml_inline_cache_.clear();
  oss_file_cache_.clear();
  oss_inline_cache_.clear();
  merged_oss_cache_.clear();
}

UIDocumentCacheStats UIRuntime::GetDocumentCacheStats() const noexcept {
  UIDocumentCacheStats stats = doc_cache_stats_;
  stats.oxmlEntryCount = oxml_file_cache_.size() + oxml_inline_cache_.size();
  stats.ossEntryCount = oss_file_cache_.size() + oss_inline_cache_.size();
  return stats;
}

void UIRuntime::RecordReactiveRefresh(const bool isFullRefresh, const std::uint64_t entriesEvaluated) noexcept {
  if (isFullRefresh) {
    ++refresh_stats_.fullRefreshCalls;
  } else {
    ++refresh_stats_.keyedRefreshCalls;
  }
  refresh_stats_.entriesEvaluated += entriesEvaluated;
}

UIRuntime::CachedFileStamp UIRuntime::MakeFileStamp(const AssetPak* pak, const std::filesystem::file_time_type mtime,
                                                    const std::uintmax_t fileSize) noexcept {
  if (pak != nullptr) {
    return CachedFileStamp::ForPak(pak, pak->OpenGeneration(), pak->MappedSize(), pak->Size(), pak->Version(),
                                   pak->IsEncrypted());
  }
  return CachedFileStamp::ForLooseFile(mtime, fileSize);
}

UIRuntime::CachedOxmlLoadResult UIRuntime::LoadCachedOxmlFile(const std::string& pathOrId, const bool bypassCache) {
  CachedOxmlLoadResult res;
  AssetManager* am = GetAssetManager();
  if (am == nullptr) {
    res.missing = true;
    return res;
  }

  const ProbedAssetSource probed = ProbeAssetSource(*am, pathOrId);
  res.resolvedPath = probed.fullPath;
  if (!probed.resolved || probed.blockedByShippedPak) {
    res.missing = true;
    return res;
  }

  CachedFileStamp stamp{};
  if (probed.hasValidStamp) {
    stamp = MakeFileStamp(probed.pak, probed.mtime, probed.fileSize);
    if (const auto it = oxml_file_cache_.find(probed.cacheKey);
        !bypassCache && it != oxml_file_cache_.end() && it->second.stamp == stamp) {
      it->second.lastUsedTick = ++cache_tick_;
      ++doc_cache_stats_.oxmlHits;
      res.ok = true;
      res.document = it->second.document;
      res.staticAssetIds = it->second.staticAssetIds;
      res.generation = it->second.generation;
      return res;
    }
  } else {
    oxml_file_cache_.erase(probed.cacheKey);
  }

  ++doc_cache_stats_.oxmlMisses;
  const auto text = ReadTextFromOpenAssetIO(*am, probed.fullPath);
  if (!text.has_value()) {
    oxml_file_cache_.erase(probed.cacheKey);
    res.missing = true;
    return res;
  }

  OxmlParseResult parsed = OxmlParser::Parse(*text);
  if (!parsed.ok) {
    oxml_file_cache_.erase(probed.cacheKey);
    res.error = std::move(parsed.error);
    res.errorLine = parsed.errorLine;
    return res;
  }

  auto docPtr = std::make_shared<const OxmlDocument>(std::move(parsed.document));
  auto assetIds = BuildDocStaticAssetIds(*docPtr);
  const std::uint64_t gen = ++cache_generation_;
  if (probed.hasValidStamp) {
    if (!oxml_file_cache_.contains(probed.cacheKey)) {
      EvictOldestCacheEntry(oxml_file_cache_, kMaxFileDocumentCacheEntries);
    }
    oxml_file_cache_[probed.cacheKey] = CachedOxmlFileEntry{
        .stamp = stamp,
        .document = docPtr,
        .staticAssetIds = assetIds,
        .generation = gen,
        .lastUsedTick = ++cache_tick_,
    };
  }
  res.ok = true;
  res.document = std::move(docPtr);
  res.staticAssetIds = std::move(assetIds);
  res.generation = gen;
  return res;
}

UIRuntime::CachedOxmlLoadResult UIRuntime::LoadCachedInlineOxml(const std::string_view xmlText) {
  CachedOxmlLoadResult res;
  const std::uint64_t hash = Fnv1a64(xmlText);
  if (const auto it = oxml_inline_cache_.find(hash);
      it != oxml_inline_cache_.end() && it->second.sourceText == xmlText) {
    it->second.lastUsedTick = ++cache_tick_;
    ++doc_cache_stats_.oxmlHits;
    res.ok = true;
    res.document = it->second.document;
    res.staticAssetIds = it->second.staticAssetIds;
    res.generation = it->second.generation;
    return res;
  }

  ++doc_cache_stats_.oxmlMisses;
  OxmlParseResult parsed = OxmlParser::Parse(xmlText);
  if (!parsed.ok) {
    res.error = std::move(parsed.error);
    res.errorLine = parsed.errorLine;
    return res;
  }

  auto docPtr = std::make_shared<const OxmlDocument>(std::move(parsed.document));
  auto assetIds = BuildDocStaticAssetIds(*docPtr);
  const std::uint64_t gen = ++cache_generation_;
  if (!oxml_inline_cache_.contains(hash)) {
    EvictOldestCacheEntry(oxml_inline_cache_, kMaxInlineDocumentCacheEntries);
  }
  oxml_inline_cache_[hash] = CachedInlineOxmlEntry{
      .sourceText = std::string(xmlText),
      .document = docPtr,
      .staticAssetIds = assetIds,
      .generation = gen,
      .lastUsedTick = ++cache_tick_,
  };
  res.ok = true;
  res.document = std::move(docPtr);
  res.staticAssetIds = std::move(assetIds);
  res.generation = gen;
  return res;
}

UIRuntime::CachedOssLoadResult UIRuntime::LoadCachedOssFile(const std::string& pathOrId, const bool bypassCache) {
  CachedOssLoadResult res;
  AssetManager* am = GetAssetManager();
  if (am == nullptr) {
    res.missing = true;
    return res;
  }

  const ProbedAssetSource probed = ProbeAssetSource(*am, pathOrId);
  res.resolvedPath = probed.fullPath;
  if (!probed.resolved || probed.blockedByShippedPak) {
    res.missing = true;
    return res;
  }

  CachedFileStamp stamp{};
  if (probed.hasValidStamp) {
    stamp = MakeFileStamp(probed.pak, probed.mtime, probed.fileSize);
    if (const auto it = oss_file_cache_.find(probed.cacheKey);
        !bypassCache && it != oss_file_cache_.end() && it->second.stamp == stamp) {
      it->second.lastUsedTick = ++cache_tick_;
      ++doc_cache_stats_.ossHits;
      res.ok = true;
      res.stylesheet = it->second.stylesheet;
      res.staticAssetIds = it->second.staticAssetIds;
      res.generation = it->second.generation;
      return res;
    }
  } else {
    oss_file_cache_.erase(probed.cacheKey);
  }

  ++doc_cache_stats_.ossMisses;
  const auto text = ReadTextFromOpenAssetIO(*am, probed.fullPath);
  if (!text.has_value()) {
    oss_file_cache_.erase(probed.cacheKey);
    res.missing = true;
    return res;
  }

  OssParseResult parsed = OssParser::Parse(*text);
  if (!parsed.ok) {
    oss_file_cache_.erase(probed.cacheKey);
    res.error = std::move(parsed.error);
    res.errorLine = parsed.errorLine;
    return res;
  }

  auto sheetPtr = std::make_shared<const OssStylesheet>(std::move(parsed.stylesheet));
  auto assetIds = BuildStylesheetStaticAssetIds(*sheetPtr);
  const std::uint64_t gen = ++cache_generation_;
  if (probed.hasValidStamp) {
    if (!oss_file_cache_.contains(probed.cacheKey)) {
      EvictOldestCacheEntry(oss_file_cache_, kMaxFileDocumentCacheEntries);
    }
    oss_file_cache_[probed.cacheKey] = CachedOssFileEntry{
        .stamp = stamp,
        .stylesheet = sheetPtr,
        .staticAssetIds = assetIds,
        .generation = gen,
        .lastUsedTick = ++cache_tick_,
    };
  }
  res.ok = true;
  res.stylesheet = std::move(sheetPtr);
  res.staticAssetIds = std::move(assetIds);
  res.generation = gen;
  return res;
}

UIRuntime::CachedOssLoadResult UIRuntime::LoadCachedInlineOss(const std::string_view ossText) {
  CachedOssLoadResult res;
  const std::uint64_t hash = Fnv1a64(ossText);
  if (const auto it = oss_inline_cache_.find(hash); it != oss_inline_cache_.end() && it->second.sourceText == ossText) {
    it->second.lastUsedTick = ++cache_tick_;
    ++doc_cache_stats_.ossHits;
    res.ok = true;
    res.stylesheet = it->second.stylesheet;
    res.staticAssetIds = it->second.staticAssetIds;
    res.generation = it->second.generation;
    return res;
  }

  ++doc_cache_stats_.ossMisses;
  OssParseResult parsed = OssParser::Parse(ossText);
  if (!parsed.ok) {
    res.error = std::move(parsed.error);
    res.errorLine = parsed.errorLine;
    return res;
  }

  auto sheetPtr = std::make_shared<const OssStylesheet>(std::move(parsed.stylesheet));
  auto assetIds = BuildStylesheetStaticAssetIds(*sheetPtr);
  const std::uint64_t gen = ++cache_generation_;
  if (!oss_inline_cache_.contains(hash)) {
    EvictOldestCacheEntry(oss_inline_cache_, kMaxInlineDocumentCacheEntries);
  }
  oss_inline_cache_[hash] = CachedInlineOssEntry{
      .sourceText = std::string(ossText),
      .stylesheet = sheetPtr,
      .staticAssetIds = assetIds,
      .generation = gen,
      .lastUsedTick = ++cache_tick_,
  };
  res.ok = true;
  res.stylesheet = std::move(sheetPtr);
  res.staticAssetIds = std::move(assetIds);
  res.generation = gen;
  return res;
}

std::pair<std::shared_ptr<const OssStylesheet>, std::shared_ptr<const std::vector<std::string>>>
UIRuntime::ResolveMergedStylesheet(const std::vector<CachedOssLoadResult>& parts) {
  if (parts.empty()) {
    return {EmptyStylesheet(), EmptyAssetIdList()};
  }
  if (parts.size() == 1) {
    return {parts.front().stylesheet ? parts.front().stylesheet : EmptyStylesheet(),
            parts.front().staticAssetIds ? parts.front().staticAssetIds : EmptyAssetIdList()};
  }

  std::vector<std::uint64_t> gens;
  gens.reserve(parts.size());
  for (const auto& part : parts) {
    gens.push_back(part.generation);
  }
  const std::uint64_t keyHash = HashGenerationList(gens);
  if (const auto it = merged_oss_cache_.find(keyHash);
      it != merged_oss_cache_.end() && it->second.componentGenerations == gens) {
    it->second.lastUsedTick = ++cache_tick_;
    return {it->second.stylesheet, it->second.staticAssetIds};
  }

  auto merged = std::make_shared<OssStylesheet>();
  for (const auto& part : parts) {
    if (part.stylesheet != nullptr) {
      merged->MergeFrom(*part.stylesheet);
    }
  }
  auto assetIds = BuildStylesheetStaticAssetIds(*merged);
  std::shared_ptr<const OssStylesheet> constMerged = std::move(merged);
  if (!merged_oss_cache_.contains(keyHash)) {
    EvictOldestCacheEntry(merged_oss_cache_, kMaxMergedStylesheetCacheEntries);
  }
  merged_oss_cache_[keyHash] = CachedMergedOssEntry{
      .componentGenerations = std::move(gens),
      .stylesheet = constMerged,
      .staticAssetIds = assetIds,
      .lastUsedTick = ++cache_tick_,
  };
  return {std::move(constMerged), std::move(assetIds)};
}

void UIRuntime::InstallLuaFunctions(sol::table& uiTable) {
  using octarine::lua_schema::LuaSchemaRegistry;
  LuaSchemaRegistry::SetFunction(
      uiTable, "ui", "mount",
      [this](const sol::object& source, const sol::optional<sol::table>& opts) { return Mount(source, opts); });

  LuaSchemaRegistry::SetFunction(uiTable, "ui", "observable",
                                 [this](const sol::optional<sol::table>& raw, const sol::this_state s) {
                                   sol::state_view sv(s);
                                   sol::table base = raw.value_or(sv.create_table());
                                   return CreateObservable(base);
                                 });

  LuaSchemaRegistry::SetFunction(
      uiTable, "ui", "register_widget",
      [this](const std::string& name, const sol::table& descriptor) { RegisterWidget(name, descriptor); });

  LuaSchemaRegistry::SetFunction(uiTable, "ui", "debug_draw", [this](const sol::optional<bool>& enabled) -> bool {
    if (registry_ == nullptr) return false;
    auto* cfg = registry_->TryGet<UIDebugConfig>();
    if (cfg == nullptr) {
      cfg = &registry_->Set<UIDebugConfig>(UIDebugConfig{});
    }
    cfg->enabled = enabled.has_value() ? *enabled : !cfg->enabled;
    return cfg->enabled;
  });
}

// Out-parameter populates the resolved disk path when the asset exists on disk.
// NOLINTNEXTLINE(readability-non-const-parameter)
std::optional<std::string> UIRuntime::ReadTextAsset(const std::string& pathOrId, std::string* outResolvedPath) const {
  AssetManager* am = GetAssetManager();
  if (am == nullptr) return std::nullopt;
  const std::string fullPath = ResolveTextAssetFullPath(*am, pathOrId);
  if (fullPath.empty()) return std::nullopt;
  if (outResolvedPath != nullptr) {
    *outResolvedPath = fullPath;
  }
  return ReadTextFromOpenAssetIO(*am, fullPath);
}

const sol::table* UIRuntime::FindCustomWidget(const std::string& name) const {
  const auto it = custom_widgets_.find(name);
  return it != custom_widgets_.end() ? &it->second : nullptr;
}

void UIRuntime::RegisterWidget(const std::string& name, const sol::table& descriptor) {
  if (name.empty() || !descriptor.valid()) {
    Logger::Error("ui.register_widget: invalid name or descriptor");
    return;
  }
  custom_widgets_[name] = descriptor;
}

namespace {
constexpr std::size_t kMaxReentrantNotifyKeys = 16;

struct ActiveNotifyFrame {
  std::vector<std::string> pendingKeys{};
  const void* listenersPtr = nullptr;
  std::uint64_t waveId = 0;
  std::size_t queuedTotal = 0;
};

void DispatchListenerList(const sol::table& listeners, const std::string_view key) {
  const std::size_t n = listeners.size();
  for (std::size_t i = 1; i <= n; ++i) {
    sol::object fnObj = listeners.get<sol::object>(i);
    if (fnObj.is<sol::protected_function>()) {
      LogIfLuaError(fnObj.as<sol::protected_function>()(key), "UI observable listener");
    }
  }
}

void EnqueueReentrantNotifyKey(ActiveNotifyFrame& frame, const std::string_view key) {
  if (frame.queuedTotal >= kMaxReentrantNotifyKeys) return;
  if (std::ranges::find(frame.pendingKeys, key) != frame.pendingKeys.end()) return;
  frame.pendingKeys.emplace_back(key);
  ++frame.queuedTotal;
}

void NotifyObservableListeners(const sol::table& listeners, const std::string_view key, const bool isForward = false) {
  static thread_local std::vector<ActiveNotifyFrame> activeNotifies;
  static thread_local std::uint64_t nextWaveId = 0;
  static thread_local std::uint64_t currentWaveId = 0;

  const void* ptr = listeners.pointer();
  if (ptr == nullptr) return;

  const std::uint64_t prevWaveId = currentWaveId;
  const std::uint64_t effectiveWaveId = isForward ? currentWaveId : ++nextWaveId;

  for (auto& frame : activeNotifies) {
    if (frame.listenersPtr == ptr) {
      if (!isForward || frame.waveId != effectiveWaveId) {
        EnqueueReentrantNotifyKey(frame, key);
      }
      return;
    }
  }

  currentWaveId = effectiveWaveId;
  const std::size_t frameIdx = activeNotifies.size();
  activeNotifies.push_back(ActiveNotifyFrame{.pendingKeys = {}, .listenersPtr = ptr, .waveId = effectiveWaveId});
  struct Guard {
    std::vector<ActiveNotifyFrame>& frames;
    std::uint64_t& waveRef;
    std::uint64_t savedWave;
    Guard(std::vector<ActiveNotifyFrame>& f, std::uint64_t& w, const std::uint64_t saved)
        : frames(f), waveRef(w), savedWave(saved) {}
    ~Guard() {
      frames.pop_back();
      waveRef = savedWave;
    }
    Guard(const Guard&) = delete;
    Guard& operator=(const Guard&) = delete;
    Guard(Guard&&) = delete;
    Guard& operator=(Guard&&) = delete;
  } guard(activeNotifies, currentWaveId, prevWaveId);

  DispatchListenerList(listeners, key);
  while (frameIdx < activeNotifies.size() && !activeNotifies[frameIdx].pendingKeys.empty()) {
    std::string nextKey = std::move(activeNotifies[frameIdx].pendingKeys.front());
    activeNotifies[frameIdx].pendingKeys.erase(activeNotifies[frameIdx].pendingKeys.begin());
    currentWaveId = ++nextWaveId;
    activeNotifies[frameIdx].waveId = currentWaveId;
    DispatchListenerList(listeners, nextKey);
  }
}

void ForwardChildObservable(sol::table& childObs, const sol::table& listeners) {
  const sol::object childListeners = childObs.raw_get<sol::object>("__listeners");
  if (childListeners.is<sol::table>() && childListeners.as<sol::table>().pointer() == listeners.pointer()) {
    return;
  }
  sol::object sinksObj = childObs.raw_get<sol::object>("__forward_sinks");
  sol::table sinks;
  if (sinksObj.is<sol::table>()) {
    sinks = sinksObj.as<sol::table>();
  } else {
    sol::state_view luaView(childObs.lua_state());
    sinks = luaView.create_table();
    sol::table weakMeta = luaView.create_table_with("__mode", "k");
    sinks[sol::metatable_key] = weakMeta;
    childObs.raw_set("__forward_sinks", sinks);
  }
  const sol::object already = sinks.get<sol::object>(listeners);
  if (already.valid() && already != sol::lua_nil) return;
  sinks.set(listeners, true);
  SubscribeObservableTable(childObs, [listeners](const std::string_view subKey) {
    NotifyObservableListeners(listeners, subKey, /*isForward=*/true);
  });
}

sol::table CreateObservableWithVisited(UIRuntime* runtime, const sol::table& rawTable,
                                       std::unordered_set<const void*>& visited);

// Wraps nested child tables recursively in observables so deep mutations propagate to parent listeners.
// NOLINTNEXTLINE(misc-no-recursion)
void AssignObservableBackingField(UIRuntime* runtime, sol::table& backing, const sol::object& key,
                                  const sol::object& val, const sol::table& listeners,
                                  std::unordered_set<const void*>& visited) {
  if (val.is<sol::table>()) {
    sol::table tbl = val.as<sol::table>();
    if (IsTableObservable(tbl)) {
      ForwardChildObservable(tbl, listeners);
      backing[key] = tbl;
    } else if (visited.contains(tbl.pointer())) {
      backing[key] = tbl;
    } else {
      sol::table childObs = CreateObservableWithVisited(runtime, tbl, visited);
      ForwardChildObservable(childObs, listeners);
      backing[key] = childObs;
    }
  } else {
    backing[key] = val;
  }
}

// NOLINTNEXTLINE(misc-no-recursion)
sol::table CreateObservableWithVisited(UIRuntime* runtime, const sol::table& rawTable,
                                       std::unordered_set<const void*>& visited) {
  if (IsTableObservable(rawTable) || !visited.insert(rawTable.pointer()).second) {
    return rawTable;
  }

  sol::state* luaPtr = runtime->GetLua();
  sol::table listeners = luaPtr->create_table();
  sol::table backing = luaPtr->create_table();

  for (const auto& [k, v] : rawTable) {
    AssignObservableBackingField(runtime, backing, k, v, listeners, visited);
  }
  visited.erase(rawTable.pointer());

  sol::table proxy = luaPtr->create_table();
  proxy.set("__is_observable", true);
  proxy.set("__raw", backing);
  proxy.set("__listeners", listeners);
  sol::table sinks = luaPtr->create_table();
  sinks[sol::metatable_key] = luaPtr->create_table_with("__mode", "k");
  proxy.set("__forward_sinks", sinks);
  proxy.set_function("__subscribe", [listeners](const sol::table&, const sol::protected_function& fn) mutable {
    listeners[listeners.size() + 1] = fn;
  });

  sol::table meta = luaPtr->create_table();
  meta.set_function("__index", [backing](const sol::table&, const sol::object& key) -> sol::object {
    return backing.get<sol::object>(key);
  });
  meta.set_function("__newindex", [runtime, backing, listeners](const sol::table&, const sol::object& key,
                                                                const sol::object& val) mutable {
    if (backing[key] == val && !val.is<sol::table>()) return;
    if (val.is<sol::table>()) {
      std::unordered_set<const void*> localVisited;
      AssignObservableBackingField(runtime, backing, key, val, listeners, localVisited);
    } else {
      backing[key] = val;
    }
    const std::string_view keySv = key.is<std::string>() ? key.as<std::string_view>() : std::string_view{};
    NotifyObservableListeners(listeners, keySv, /*isForward=*/false);
  });
  meta.set_function("__len", [backing](const sol::table&) -> std::size_t { return backing.size(); });

  proxy[sol::metatable_key] = meta;
  return proxy;
}
}  // namespace

// Observable tables wrap nested child tables recursively so deep mutations propagate to parent listeners.
// NOLINTNEXTLINE(misc-no-recursion)
sol::table UIRuntime::CreateObservable(const sol::table& rawTable) {
  std::unordered_set<const void*> visited;
  return CreateObservableWithVisited(this, rawTable, visited);
}

namespace {
UIRuntime::CachedOxmlLoadResult LoadOxmlMountDocument(UIRuntime& runtime, const std::string& sourceStr,
                                                      bool& isInlineXml) {
  const std::string_view trimmed = TrimSv(sourceStr);
  isInlineXml = (!trimmed.empty() && trimmed.front() == '<');
  if (isInlineXml) {
    return runtime.LoadCachedInlineOxml(sourceStr);
  }
  auto loaded = runtime.LoadCachedOxmlFile(sourceStr);
  if (loaded.missing) {
    const std::string err = "failed to load OXML asset '" + sourceStr + "'";
    Logger::Error("ui.mount: " + err);
    runtime.RecordDiagnosticsError(sourceStr, 0, err);
  }
  return loaded;
}

#ifndef OCTARINE_SHIPPED
std::optional<OxmlDocument> ResolveUseDocForContract(UIRuntime& runtime, const std::string& src) {
  const bool isInline = (!src.empty() && src.front() == '<');
  const auto loaded = isInline ? runtime.LoadCachedInlineOxml(src) : runtime.LoadCachedOxmlFile(src);
  if (!loaded.ok || !loaded.document) return std::nullopt;
  return *loaded.document;
}
#endif
}  // namespace

#ifndef OCTARINE_SHIPPED
namespace {
bool ApplyMountedViewParamOverride(sol::state* lua, const std::shared_ptr<UIViewInstance>& v, const std::string& name,
                                   const std::string& value) {
  if (!v || !v->IsCurrentlyMounted() || lua == nullptr) return false;
  if (!v->paramOverrides.valid()) v->paramOverrides = lua->create_table();
  v->paramOverrides.set(name, value);
  if (!v->params.valid()) v->params = lua->create_table();
  v->params.set(name, value);
  v->Refresh();
  return true;
}
}  // namespace

void UIRuntime::WireMountedViewPreviewCallbacks(MountedViewRecord& rec, const std::shared_ptr<void>& viewErased) {
  const std::weak_ptr<UIViewInstance> weakView = std::static_pointer_cast<UIViewInstance>(viewErased);
  rec.inspectContractFn = [this, weakView](OxmlContract& outContract) -> bool {
    const auto v = weakView.lock();
    if (!v || !v->IsCurrentlyMounted() || !v->document) return false;
    std::unordered_map<std::string, OxmlDocument> usesCopy;
    usesCopy.reserve(v->importedUses.size());
    for (const auto& [name, docPtr] : v->importedUses) {
      if (docPtr != nullptr) {
        usesCopy.emplace(name, *docPtr);
      }
    }
    auto resolveUse = [this](const std::string& src) { return ResolveUseDocForContract(*this, src); };
    outContract = InspectOxmlContract(*v->document, usesCopy, resolveUse);
    return true;
  };
  rec.setParamFn = [this, weakView](const std::string& name, const std::string& value) -> bool {
    return ApplyMountedViewParamOverride(lua_, weakView.lock(), name, value);
  };
  rec.getParamsFn = [weakView]() -> sol::object {
    const auto v = weakView.lock();
    if (!v || !v->IsCurrentlyMounted() || !v->params.valid()) return sol::lua_nil;
    return v->params;
  };
  rec.invokeControllerFn = [weakView](const std::string& methodName) -> bool {
    const auto v = weakView.lock();
    if (!v || !v->IsCurrentlyMounted() || methodName.empty()) return false;
    v->InvokeController(methodName);
    return true;
  };
}
#endif

void UIRuntime::WireMountedViewLifecycleCallbacks(MountedViewRecord& rec, const std::shared_ptr<void>& viewErased,
                                                  const std::string& sourceStr,
                                                  const std::optional<Entity>& parentEntity) {
  const std::weak_ptr<UIViewInstance> weakView = std::static_pointer_cast<UIViewInstance>(viewErased);
  rec.isMountedFn = [weakView]() {
    const auto v = weakView.lock();
    return v != nullptr && v->IsCurrentlyMounted();
  };
  rec.rootEntityFn = [weakView]() {
    const auto v = weakView.lock();
    return v != nullptr ? v->rootEntity : Entity{};
  };
  rec.isInertFn = [weakView]() {
    const auto v = weakView.lock();
    return v != nullptr && v->isInert;
  };
  rec.setInertFn = [weakView](const bool inert) {
    if (const auto v = weakView.lock()) v->SetInert(inert);
  };
  rec.unmountFn = [weakView]() {
    if (const auto v = weakView.lock()) v->Unmount();
  };
  rec.reloadFn = [this, weakView, sourceStr = sourceStr, parentEntity](const std::shared_ptr<MountedViewRecord>& r,
                                                                       const bool forceReload) {
    return ::ReloadMountedView(this, weakView.lock(), sourceStr, parentEntity, r ? &r->watchedFiles : nullptr,
                               r ? &r->lastWriteTimes : nullptr, forceReload);
  };
}

sol::object UIRuntime::Mount(const sol::object& sourceObj, const sol::optional<sol::table>& opts) {
  if (!sourceObj.is<std::string>()) {
    Logger::Error("ui.mount: source must be a .oxml path/id or XML string");
    return sol::lua_nil;
  }

  const std::string sourceStr = sourceObj.as<std::string>();
  bool isInlineXml = false;
  const CachedOxmlLoadResult parsed = LoadOxmlMountDocument(*this, sourceStr, isInlineXml);
  if (parsed.missing) {
    return sol::lua_nil;
  }
  if (!parsed.ok || !parsed.document || parsed.document->roots.empty()) {
    const std::string err = parsed.error.empty() ? "OXML document contains no root elements" : parsed.error;
    Logger::Error("ui.mount: OXML parse error at line " + std::to_string(parsed.errorLine) + ": " + err);
    RecordDiagnosticsError(isInlineXml ? "<inline>" : (parsed.resolvedPath.empty() ? sourceStr : parsed.resolvedPath),
                           parsed.errorLine, err);
    return sol::lua_nil;
  }

  std::vector<std::string> extraStyleSources = ExtractExtraStyleSources(opts);
  LoadedViewResources resources =
      LoadResourcesForDocument(this, *parsed.document, extraStyleSources, parsed.resolvedPath);

  auto view = std::make_shared<UIViewInstance>();
  view->runtime = this;
  view->refsTable = lua_->create_table();
  view->viewTable = lua_->create_table();
  view->extraStyleSources = std::move(extraStyleSources);

  std::optional<Entity> parentEntity;
  ApplyMountOptions(opts, view, parentEntity);
  SeedParamsFromDocument(view, *parsed.document, *lua_);
  view->stylesheet = std::move(resources.stylesheet);
  view->importedUses = std::move(resources.uses);
#ifndef OCTARINE_SHIPPED
  view->document = parsed.document;
#endif
  view->acquiredAssetIds =
      AcquireViewCatalogAssets(this, parsed.staticAssetIds, resources.styleStaticAssetIds, resources.useStaticAssetIds);

  const sol::table rootScope = view->MakeScope();
  {
    const UIViewInstance::BuildingTreeGuard guard(*view);
    view->rootEntity = InstantiateNode(view, parsed.document->roots.front(), parentEntity, rootScope, nullptr, nullptr);
  }
  PopulateMountViewTable(view);
  sol::table resultTable = view->viewTable;

  view->viewId = RegisterMountedViewWatch(sourceStr, resources.watchedPaths, view, parentEntity);
  PinMountedView(lua_, view->viewId, view);
  view->InvokeController("on_mount");

  if (resources.ok) {
    RecordDiagnosticsSuccess(std::move(resources.watchedPaths), /*isReload=*/false);
  } else {
    RecordDiagnosticsError(resources.errorFile, resources.errorLine, resources.error);
  }

  return resultTable;
}

uint64_t UIRuntime::RegisterMountedViewWatch(const std::string& sourceStr, std::vector<std::string> watchedPaths,
                                             const std::shared_ptr<void>& viewErased,
                                             const std::optional<Entity>& parentEntity) {
  std::erase_if(mounted_views_, [](const auto& r) {
    if (!r || !r->isMountedFn || !r->isMountedFn()) {
      if (r && r->unmountFn) r->unmountFn();
      return true;
    }
    return false;
  });
  auto rec = std::make_shared<MountedViewRecord>();
  rec->id = next_view_id_++;
  rec->sourcePath = sourceStr;
  SyncRecordWatchTimes(rec->watchedFiles, rec->lastWriteTimes, std::move(watchedPaths));

  WireMountedViewLifecycleCallbacks(*rec, viewErased, sourceStr, parentEntity);
#ifndef OCTARINE_SHIPPED
  WireMountedViewPreviewCallbacks(*rec, viewErased);
#endif
  const uint64_t id = rec->id;
  mounted_views_.push_back(std::move(rec));
  return id;
}

namespace {
bool HasWatchedViewFilesChanged(const std::vector<std::string>& watchedFiles,
                                std::unordered_map<std::string, fs::file_time_type>& lastWriteTimes) {
  bool changed = false;
  std::error_code ec;
  for (const auto& file : watchedFiles) {
    if (!fs::exists(file, ec)) continue;
    const auto mtime = fs::last_write_time(file, ec);
    if (ec) continue;
    if (const auto it = lastWriteTimes.find(file); it == lastWriteTimes.end() || it->second != mtime) {
      lastWriteTimes[file] = mtime;
      changed = true;
    }
  }
  return changed;
}
}  // namespace

void UIRuntime::PollHotReload(const float deltaTime, const float pollIntervalSeconds) {
  if (pollIntervalSeconds > 0.0f) {
    hot_reload_accum_ += deltaTime;
    if (hot_reload_accum_ < pollIntervalSeconds) {
      return;
    }
    hot_reload_accum_ = 0.0f;
  }
  std::erase_if(mounted_views_, [](const auto& r) {
    if (!r || !r->isMountedFn || !r->isMountedFn()) {
      if (r && r->unmountFn) r->unmountFn();
      return true;
    }
    return false;
  });
  const auto snapshot = mounted_views_;
  for (const auto& rec : snapshot) {
    if (!rec->watchedFiles.empty() && HasWatchedViewFilesChanged(rec->watchedFiles, rec->lastWriteTimes) &&
        rec->reloadFn) {
      Logger::Info("UIRuntime: hot-reloading UI view '" + rec->sourcePath + "'");
      rec->reloadFn(rec, /*forceReload=*/false);
    }
  }
}

std::vector<UIRuntime::MountedViewDebugInfo> UIRuntime::GetMountedViewsDebugInfo() const {
  std::vector<MountedViewDebugInfo> list;
  list.reserve(mounted_views_.size());
  for (const auto& rec : mounted_views_) {
    if (!rec) continue;
    list.push_back({
        .id = rec->id,
        .sourcePath = rec->sourcePath,
        .watchedFiles = rec->watchedFiles,
        .isMounted = rec->isMountedFn ? rec->isMountedFn() : false,
    });
  }
  return list;
}

std::optional<uint64_t> UIRuntime::FindViewIdByRoot(const Entity rootEntity) const {
  if (registry_ == nullptr || !registry_->IsAlive(rootEntity)) return std::nullopt;
  for (const auto& rec : mounted_views_) {
    if (!rec || !rec->isMountedFn || !rec->isMountedFn()) continue;
    if (rec->rootEntityFn && rec->rootEntityFn().id == rootEntity.id) {
      return rec->id;
    }
  }
  return std::nullopt;
}

bool UIRuntime::IsViewMounted(const uint64_t id) const {
  if (id == 0) return false;
  for (const auto& rec : mounted_views_) {
    if (rec && rec->id == id) {
      return rec->isMountedFn && rec->isMountedFn();
    }
  }
  return false;
}

Entity UIRuntime::GetViewRoot(const uint64_t id) const {
  if (id == 0) return {};
  for (const auto& rec : mounted_views_) {
    if (rec && rec->id == id && rec->isMountedFn && rec->isMountedFn() && rec->rootEntityFn) {
      return rec->rootEntityFn();
    }
  }
  return {};
}

void UIRuntime::UnmountView(const uint64_t id) {
  if (id == 0) return;
  for (const auto& rec : mounted_views_) {
    if (rec && rec->id == id && rec->unmountFn) {
      rec->unmountFn();
      break;
    }
  }
  std::erase_if(mounted_views_, [id](const auto& r) {
    if (!r || r->id == id || !r->isMountedFn || !r->isMountedFn()) {
      if (r && r->id != id && r->unmountFn) r->unmountFn();
      return true;
    }
    return false;
  });
}

void UIRuntime::UnmountAllViews() {
  const auto snapshot = std::move(mounted_views_);
  mounted_views_.clear();
  for (const auto& rec : snapshot) {
    if (rec && rec->unmountFn) {
      rec->unmountFn();
    }
  }
  if (lua_ != nullptr) {
    sol::table reg = lua_->registry();
    sol::object tblObj = reg.raw_get<sol::object>(kMountedViewsRegKey);
    if (tblObj.is<sol::table>()) {
      tblObj.as<sol::table>().clear();
    }
  }
}

void UIRuntime::ClearCustomWidgets() { custom_widgets_.clear(); }

std::vector<std::pair<uint64_t, bool>> UIRuntime::SetNonPreviewViewsInert(const uint64_t previewViewId,
                                                                          const bool inert) {
  std::vector<std::pair<uint64_t, bool>> prevStates;
  for (const auto& rec : mounted_views_) {
    if (!rec || rec->id == previewViewId || !rec->isMountedFn || !rec->isMountedFn()) continue;
    const bool wasInert = rec->isInertFn ? rec->isInertFn() : false;
    prevStates.emplace_back(rec->id, wasInert);
    if (rec->setInertFn) {
      rec->setInertFn(inert);
    }
  }
  return prevStates;
}

void UIRuntime::RestoreViewsInert(const std::vector<std::pair<uint64_t, bool>>& prevStates) {
  for (const auto& [viewId, wasInert] : prevStates) {
    const auto it =
        std::ranges::find_if(mounted_views_, [viewId](const auto& rec) { return rec && rec->id == viewId; });
    if (it != mounted_views_.end() && *it && (*it)->isMountedFn && (*it)->isMountedFn() && (*it)->setInertFn) {
      (*it)->setInertFn(wasInert);
    }
  }
}

void UIRuntime::RecordDiagnosticsError(std::string file, const int line, std::string error) {
  diagnostics_.lastParseOk = false;
  diagnostics_.lastErrorFile = std::move(file);
  diagnostics_.lastErrorLine = line;
  diagnostics_.lastError = std::move(error);
}

void UIRuntime::RecordDiagnosticsSuccess(std::vector<std::string> watchedFiles, const bool isReload) {
  diagnostics_.lastParseOk = true;
  diagnostics_.lastError.clear();
  diagnostics_.lastErrorFile.clear();
  diagnostics_.lastErrorLine = 0;
  diagnostics_.watchedFiles = std::move(watchedFiles);
  if (isReload) {
    ++diagnostics_.reloadCount;
  }
}

bool UIRuntime::ReloadMountedView(const uint64_t id) {
  const auto it =
      std::ranges::find_if(mounted_views_, [id](const auto& rec) { return rec && rec->id == id && rec->reloadFn; });
  if (it == mounted_views_.end()) return false;
  return (*it)->reloadFn(*it, /*forceReload=*/true);
}

void UIRuntime::ReloadAllMountedViews() {
  const auto snapshot = mounted_views_;
  for (const auto& rec : snapshot) {
    if (rec && rec->reloadFn) {
      rec->reloadFn(rec, /*forceReload=*/true);
    }
  }
}

#ifndef OCTARINE_SHIPPED
bool UIRuntime::InspectMountedViewContract(const uint64_t id, OxmlContract& outContract) const {
  if (id == 0) return false;
  for (const auto& rec : mounted_views_) {
    if (rec && rec->id == id && rec->inspectContractFn) {
      return rec->inspectContractFn(outContract);
    }
  }
  return false;
}

bool UIRuntime::SetMountedViewParam(const uint64_t id, const std::string& name, const std::string& value) {
  if (id == 0 || name.empty()) return false;
  for (const auto& rec : mounted_views_) {
    if (rec && rec->id == id && rec->setParamFn) {
      return rec->setParamFn(name, value);
    }
  }
  return false;
}

sol::object UIRuntime::GetMountedViewParams(const uint64_t id) const {
  if (id == 0) return sol::lua_nil;
  for (const auto& rec : mounted_views_) {
    if (rec && rec->id == id && rec->getParamsFn) {
      return rec->getParamsFn();
    }
  }
  return sol::lua_nil;
}

bool UIRuntime::InvokeMountedViewController(const uint64_t id, const std::string& methodName) {
  if (id == 0 || methodName.empty()) return false;
  for (const auto& rec : mounted_views_) {
    if (rec && rec->id == id && rec->invokeControllerFn) {
      return rec->invokeControllerFn(methodName);
    }
  }
  return false;
}
#endif

namespace {
bool IsUiRefResolvable(const AssetManager& assetManager, const std::string& refPathOrId) {
  if (refPathOrId.empty() || refPathOrId.front() == '<' || refPathOrId.find('{') != std::string::npos) {
    return true;
  }
  if (assetManager.GetCatalog().Contains(refPathOrId)) return true;
  const std::string filename = fs::path(refPathOrId).filename().string();
  if (!filename.empty() && assetManager.GetCatalog().Contains(filename)) return true;
  const std::string fullPath = assetManager.GetFullPath(refPathOrId);
  std::error_code ec;
  return !fullPath.empty() && fs::exists(fullPath, ec);
}

int LogOxmlRefFailure(const std::string& id, std::string_view kind, const std::string& ref) {
  std::string msg = "Bake UI validation: OXML '";
  msg.append(id).append("' references ").append(kind).append(" '").append(ref).push_back('\'');
  Logger::Error(msg);
  return 1;
}

int CheckOxmlFileListRefs(const AssetManager& assetManager, const std::string& id,
                          const std::vector<std::string>& sources, std::string_view kind) {
  int failures = 0;
  for (const auto& src : sources) {
    if (!IsUiRefResolvable(assetManager, src)) {
      failures += LogOxmlRefFailure(id, kind, src);
    }
  }
  return failures;
}

int CheckOxmlCatalogListRefs(const AssetManager& assetManager, const std::string& id,
                             const std::vector<std::string>& ids, std::string_view kind,
                             std::string_view allowedDefault = "") {
  int failures = 0;
  for (const auto& assetId : ids) {
    if (assetId != allowedDefault && !assetManager.GetCatalog().Contains(assetId)) {
      failures += LogOxmlRefFailure(id, kind, assetId);
    }
  }
  return failures;
}

int CheckOxmlAssetRefs(const AssetManager& assetManager, const std::string& id, const OxmlAssetRefs& refs) {
  int failures = 0;
  failures += CheckOxmlFileListRefs(assetManager, id, refs.styleSources, "missing stylesheet");
  failures += CheckOxmlFileListRefs(assetManager, id, refs.useSources, "missing <Use> asset");
  failures += CheckOxmlCatalogListRefs(assetManager, id, refs.spriteIds, "unknown sprite");
  failures += CheckOxmlCatalogListRefs(assetManager, id, refs.fontIds, "unknown font", "default-16");
  failures += CheckOxmlCatalogListRefs(assetManager, id, refs.audioIds, "unknown audio");
  return failures;
}
}  // namespace

int UIRuntime::ValidateCatalogUI(const AssetManager& assetManager) {
  int failures = 0;
  for (const auto& [id, entry] : assetManager.GetCatalog().Entries()) {
    if (entry.type != AssetType::UIView && entry.type != AssetType::UIStyle) continue;
    SDL_IOStream* io = assetManager.OpenAssetIO(entry.fullPath);
    if (io == nullptr) {
      Logger::Error("Bake UI validation: failed to open '" + entry.fullPath + "'");
      ++failures;
      continue;
    }
    std::size_t sz = 0;
    void* data = SDL_LoadFile_IO(io, &sz, true);
    if (data == nullptr) {
      Logger::Error("Bake UI validation: failed to read '" + entry.fullPath + "'");
      ++failures;
      continue;
    }
    std::string content(static_cast<const char*>(data), sz);
    SDL_free(data);

    if (entry.type == AssetType::UIStyle) {
      const OssParseResult res = OssParser::Parse(content);
      if (!res.ok) {
        Logger::Error("Bake UI validation: OSS syntax error in '" + id + "': " + res.error);
        ++failures;
      }
      continue;
    }

    const OxmlParseResult res = OxmlParser::Parse(content);
    if (!res.ok) {
      Logger::Error("Bake UI validation: OXML syntax error in '" + id + "' (line " + std::to_string(res.errorLine) +
                    "): " + res.error);
      ++failures;
      continue;
    }
    failures += CheckOxmlAssetRefs(assetManager, id, OxmlParser::CollectStaticAssetRefs(res.document));
  }
  return failures;
}
