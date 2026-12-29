#include "Lua/Particles/ParticlePresetLoader.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <iomanip>
#include <limits>
#include <locale>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "AssetManager/AssetManager.h"
#include "AssetManager/AssetPak.h"
#include "AssetManager/SdlFileReader.h"
#include "General/BlendMode.h"
#include "General/FileSandbox.h"
#include "General/Logger.h"
#include "General/LuaEscape.h"
#include "General/Utf8Path.h"
#include "Systems/Particles/ParticleWorld.h"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

namespace octarine::particles {

namespace {

constexpr float kFloatEps = 1e-6F;
constexpr std::string_view kParticlesLuaSuffix = ".particles.lua";
constexpr std::size_t kSandboxMaxMemoryBytes = std::size_t{8} * std::size_t{1024} * std::size_t{1024};
constexpr int kSandboxMaxInstructions = 200000;

struct SandboxMemoryBudget {
  std::size_t usedBytes = 0U;
  std::size_t maxBytes = kSandboxMaxMemoryBytes;
};

void* SandboxBoundedAlloc(void* ud, void* ptr, const std::size_t osize, const std::size_t nsize) noexcept {
  auto* budget = static_cast<SandboxMemoryBudget*>(ud);
  const std::size_t oldBytes = (ptr != nullptr) ? osize : 0U;
  if (nsize == 0U) {
    if (budget != nullptr) {
      budget->usedBytes = (budget->usedBytes >= oldBytes) ? (budget->usedBytes - oldBytes) : 0U;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-no-malloc) -- Lua lua_Alloc C callback requires raw free
    std::free(ptr);
    return nullptr;
  }
  const std::size_t nextBytes =
      (budget != nullptr && budget->usedBytes >= oldBytes) ? ((budget->usedBytes - oldBytes) + nsize) : nsize;
  if (budget != nullptr && nextBytes > budget->maxBytes) {
    return nullptr;
  }
  // NOLINTNEXTLINE(cppcoreguidelines-no-malloc) -- Lua lua_Alloc C callback requires raw realloc
  void* result = std::realloc(ptr, nsize);
  if (budget != nullptr && result != nullptr) {
    budget->usedBytes = nextBytes;
  }
  return result;
}

void SandboxInstructionHook(lua_State* L, lua_Debug* /*ar*/) {
  luaL_error(L, "particle preset exceeded sandbox instruction limit");
}

struct LuaStateCloser {
  void operator()(lua_State* L) const noexcept {
    if (L != nullptr) {
      lua_close(L);
    }
  }
};
using UniqueLuaState = std::unique_ptr<lua_State, LuaStateCloser>;

// Member order guarantees state is closed before budget is destroyed.
struct SandboxedLuaVm {
  std::unique_ptr<SandboxMemoryBudget> budget{};
  UniqueLuaState state{};
};

// Ordered largest-alignment first (ParticleEffectDef is alignas(64)) to eliminate padding.
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324)  // Structure padded due to alignas(64) member ParticleEffectDef.
#endif
struct ParsedEffect {
  ParticleEffectDef hot{};
  std::string name{};
  EffectAuthoringData cold{};
};
#ifdef _MSC_VER
#pragma warning(pop)
#endif

using FieldList = std::vector<std::pair<std::string, std::string>>;

[[nodiscard]] bool ApproxEqual(const float a, const float b) noexcept { return std::abs(a - b) <= kFloatEps; }

[[nodiscard]] bool ApproxEqual(const FloatRange a, const FloatRange b) noexcept {
  return ApproxEqual(a.min, b.min) && ApproxEqual(a.max, b.max);
}

[[nodiscard]] std::string MakeError(const std::string_view ctx, const std::string_view msg) {
  if (ctx.empty()) {
    return std::string(msg);
  }
  return std::string(ctx) + ": " + std::string(msg);
}

[[nodiscard]] std::size_t CountTableEntries(const sol::table& tbl) noexcept {
  std::size_t count = 0U;
  for (const auto& kv : tbl) {
    static_cast<void>(kv);
    ++count;
  }
  return count;
}

[[nodiscard]] bool IsKnownSingleEffectKey(const std::string_view key) noexcept {
  static constexpr std::array<std::string_view, 63> kKeys = {
      "align_to_velocity",
      "ang_vel",
      "angle",
      "angle_rad",
      "aspect_ratio",
      "attractor_mask",
      "blend_mode",
      "burst",
      "burst_count",
      "clock",
      "color",
      "color_gradient",
      "color_interp",
      "drag",
      "duration",
      "emission_rate",
      "emit_outward",
      "enabled",
      "fixed",
      "flipbook",
      "flipbook_cols",
      "flipbook_fps",
      "flipbook_loop",
      "flipbook_random_start",
      "flipbook_rows",
      "gravity",
      "height_2_5d",
      "initial_rot",
      "is_fixed",
      "layer",
      "layers",
      "lifetime",
      "looping",
      "material",
      "material_id",
      "max_particles",
      "max_stretch",
      "min_stretch",
      "mute",
      "name",
      "quality_min_tier",
      "rate",
      "reduced_flash",
      "render_mode",
      "rot",
      "rot_curve",
      "rot_interp",
      "shader_speed_ref",
      "shape",
      "size",
      "size_curve",
      "size_interp",
      "snap_to_pixel",
      "solo",
      "speed",
      "speed_curve",
      "speed_interp",
      "start_delay",
      "stretch_scale",
      "texture",
      "texture_asset_id",
      "version",
      "vertex_color_mode",
  };
  return std::ranges::find(kKeys, key) != kKeys.end();
}

[[nodiscard]] std::string DeriveEffectNameFromPath(const std::string_view sourceName,
                                                   const std::string_view sourcePath) {
  std::string_view raw = !sourceName.empty() ? sourceName : sourcePath;
  const std::size_t slashPos = raw.find_last_of("/\\");
  if (slashPos != std::string_view::npos) {
    raw.remove_prefix(slashPos + 1U);
  }
  if (raw.ends_with(kParticlesLuaSuffix)) {
    raw.remove_suffix(kParticlesLuaSuffix.size());
  } else if (raw.ends_with(".lua")) {
    raw.remove_suffix(4U);
  }
  return raw.empty() ? std::string("unnamed") : std::string(raw);
}

[[nodiscard]] bool HasParentTraversal(const std::filesystem::path& p) {
  return std::ranges::any_of(p, [](const std::filesystem::path& part) { return part == ".."; });
}

[[nodiscard]] std::string NormalizePakRelativePath(const std::string_view rawPath) {
  std::string s(rawPath);
  std::ranges::replace(s, '\\', '/');
  while (s.starts_with("./")) {
    s.erase(0U, 2U);
  }
  while (!s.empty() && s.back() == '/') {
    s.pop_back();
  }
  return s;
}

[[nodiscard]] std::string ResolvePresetPathUnderBase(const std::string& basePath, const std::string& raw,
                                                     const std::filesystem::path& inputPath) {
  if (!inputPath.is_absolute()) {
    return file_sandbox::Resolve(basePath, raw);
  }
  const std::filesystem::path normBase = octarine::Utf8Path(basePath).lexically_normal();
  const std::filesystem::path normTarget = inputPath.lexically_normal();
  const std::filesystem::path rel = normTarget.lexically_relative(normBase);
  if (rel.empty() || HasParentTraversal(rel)) {
    return {};
  }
  return octarine::PathToUtf8(normTarget);
}

[[nodiscard]] std::string ResolvePresetPath(const AssetManager* assets, const std::string_view relOrAbsPath) {
  if (relOrAbsPath.empty() || relOrAbsPath.find('\0') != std::string_view::npos) {
    return {};
  }
  std::string raw(relOrAbsPath);
  const std::filesystem::path inputPath = octarine::Utf8Path(raw);

  if (assets != nullptr && !assets->GetBasePath().empty()) {
    return ResolvePresetPathUnderBase(assets->GetBasePath(), raw, inputPath);
  }
  if (assets != nullptr && assets->GetAssetPak() != nullptr) {
    return (inputPath.is_absolute() || inputPath.has_root_path() || inputPath.has_root_name() ||
            HasParentTraversal(inputPath))
               ? std::string{}
               : NormalizePakRelativePath(raw);
  }
  return HasParentTraversal(inputPath) ? std::string{} : raw;
}

// --- Primitive readers ---

[[nodiscard]] bool TryReadFloat(const sol::object& obj, float& out, std::string& err, const std::string_view field) {
  if (obj.get_type() != sol::type::number) {
    err = MakeError(field, "expected number");
    return false;
  }
  const double v = obj.as<double>();
  if (!std::isfinite(v) || std::abs(v) > static_cast<double>(std::numeric_limits<float>::max())) {
    err = MakeError(field, "expected finite float");
    return false;
  }
  out = static_cast<float>(v);
  return true;
}

[[nodiscard]] bool TryReadNonNegFloat(const sol::object& obj, float& out, std::string& err,
                                      const std::string_view field) {
  if (!TryReadFloat(obj, out, err, field)) {
    return false;
  }
  if (out < 0.0F) {
    err = MakeError(field, "expected value >= 0");
    return false;
  }
  return true;
}

[[nodiscard]] bool TryReadUnitFloat(const sol::object& obj, float& out, std::string& err,
                                    const std::string_view field) {
  if (!TryReadNonNegFloat(obj, out, err, field)) {
    return false;
  }
  if (out > 1.0F) {
    err = MakeError(field, "expected value in [0, 1]");
    return false;
  }
  return true;
}

[[nodiscard]] bool TryReadPositiveFloat(const sol::object& obj, float& out, std::string& err,
                                        const std::string_view field) {
  if (!TryReadFloat(obj, out, err, field)) {
    return false;
  }
  if (out <= 0.0F) {
    err = MakeError(field, "expected value > 0");
    return false;
  }
  return true;
}

[[nodiscard]] bool TryReadBool(const sol::object& obj, bool& out, std::string& err, const std::string_view field) {
  if (obj.get_type() != sol::type::boolean) {
    err = MakeError(field, "expected boolean");
    return false;
  }
  out = obj.as<bool>();
  return true;
}

[[nodiscard]] bool TryReadString(const sol::object& obj, std::string& out, std::string& err,
                                 const std::string_view field) {
  if (obj.get_type() != sol::type::string) {
    err = MakeError(field, "expected string");
    return false;
  }
  out = obj.as<std::string>();
  return true;
}

[[nodiscard]] bool TryReadInt32(const sol::object& obj, std::int32_t& out, std::string& err,
                                const std::string_view field) {
  if (obj.get_type() != sol::type::number) {
    err = MakeError(field, "expected integer");
    return false;
  }
  const double v = obj.as<double>();
  if (!std::isfinite(v) || std::floor(v) != v || v < static_cast<double>(std::numeric_limits<std::int32_t>::min()) ||
      v > static_cast<double>(std::numeric_limits<std::int32_t>::max())) {
    err = MakeError(field, "expected 32-bit integer");
    return false;
  }
  out = static_cast<std::int32_t>(v);
  return true;
}

[[nodiscard]] bool TryReadUint32(const sol::object& obj, std::uint32_t& out, const std::uint32_t maxVal,
                                 std::string& err, const std::string_view field) {
  if (obj.get_type() != sol::type::number) {
    err = MakeError(field, "expected non-negative integer");
    return false;
  }
  const double v = obj.as<double>();
  if (!std::isfinite(v) || std::floor(v) != v || v < 0.0 || v > static_cast<double>(maxVal)) {
    err = MakeError(field, "integer out of range");
    return false;
  }
  out = static_cast<std::uint32_t>(v);
  return true;
}

[[nodiscard]] bool TryReadFlipbookDim(const sol::object& obj, std::uint8_t& out, std::string& err,
                                      const std::string_view field) {
  std::uint32_t v = 1U;
  if (!TryReadUint32(obj, v, kMaxFlipbookFrames, err, field)) {
    return false;
  }
  if (v == 0U) {
    err = MakeError(field, "expected >= 1");
    return false;
  }
  out = static_cast<std::uint8_t>(v);
  return true;
}

[[nodiscard]] bool TryReadRangeFromTable(const sol::table& tbl, float& lo, float& hi, std::string& err,
                                         const std::string_view field) {
  const std::size_t count = CountTableEntries(tbl);
  const sol::object first = tbl.get<sol::object>(1);
  const sol::object second = tbl.get<sol::object>(2);
  if (count == 2U && first.valid() && second.valid()) {
    return TryReadFloat(first, lo, err, field) && TryReadFloat(second, hi, err, field);
  }
  if (count == 1U && first.valid()) {
    if (!TryReadFloat(first, lo, err, field)) {
      return false;
    }
    hi = lo;
    return true;
  }
  if (count == 2U && tbl["min"].valid() && tbl["max"].valid()) {
    return TryReadFloat(tbl.get<sol::object>("min"), lo, err, field) &&
           TryReadFloat(tbl.get<sol::object>("max"), hi, err, field);
  }
  err = MakeError(field, "expected number or { min, max } table");
  return false;
}

[[nodiscard]] bool ValidateRangeBounds(const float lo, const float hi, const bool requireNonNeg,
                                       const bool requirePositive, std::string& err, const std::string_view field) {
  if (requirePositive && (lo <= 0.0F || hi <= 0.0F)) {
    err = MakeError(field, "expected positive range values");
    return false;
  }
  if (requireNonNeg && (lo < 0.0F || hi < 0.0F)) {
    err = MakeError(field, "expected non-negative range values");
    return false;
  }
  if (hi < lo) {
    err = MakeError(field, "range max must be >= min");
    return false;
  }
  return true;
}

[[nodiscard]] bool TryReadFloatRange(const sol::object& obj, FloatRange& out, const bool requireNonNeg,
                                     const bool requirePositive, std::string& err, const std::string_view field) {
  float lo = 0.0F;
  float hi = 0.0F;
  if (obj.get_type() == sol::type::number) {
    if (!TryReadFloat(obj, lo, err, field)) {
      return false;
    }
    hi = lo;
  } else if (obj.get_type() == sol::type::table) {
    if (!TryReadRangeFromTable(obj.as<sol::table>(), lo, hi, err, field)) {
      return false;
    }
  } else {
    err = MakeError(field, "expected number or { min, max } table");
    return false;
  }
  if (!ValidateRangeBounds(lo, hi, requireNonNeg, requirePositive, err, field)) {
    return false;
  }
  out = FloatRange{lo, hi};
  return true;
}

[[nodiscard]] bool TryReadColorChannels(const sol::table& tbl, const std::size_t entryCount, SDL_FColor& out,
                                        std::string& err, const std::string_view field) {
  if (entryCount != 3U && entryCount != 4U) {
    err = MakeError(field, "expected color table with 3 or 4 numeric channels");
    return false;
  }
  if (tbl[1].valid() && tbl[2].valid() && tbl[3].valid()) {
    return TryReadUnitFloat(tbl.get<sol::object>(1), out.r, err, field) &&
           TryReadUnitFloat(tbl.get<sol::object>(2), out.g, err, field) &&
           TryReadUnitFloat(tbl.get<sol::object>(3), out.b, err, field) &&
           (entryCount == 3U || TryReadUnitFloat(tbl.get<sol::object>(4), out.a, err, field));
  }
  if (tbl["r"].valid() && tbl["g"].valid() && tbl["b"].valid()) {
    return TryReadUnitFloat(tbl.get<sol::object>("r"), out.r, err, field) &&
           TryReadUnitFloat(tbl.get<sol::object>("g"), out.g, err, field) &&
           TryReadUnitFloat(tbl.get<sol::object>("b"), out.b, err, field) &&
           (entryCount == 3U || TryReadUnitFloat(tbl.get<sol::object>("a"), out.a, err, field));
  }
  err = MakeError(field, "expected color table with 3 or 4 numeric channels");
  return false;
}

[[nodiscard]] bool TryReadColor4(const sol::object& obj, SDL_FColor& out, std::string& err,
                                 const std::string_view field) {
  if (obj.get_type() != sol::type::table) {
    err = MakeError(field, "expected color table { r, g, b[, a] }");
    return false;
  }
  const sol::table tbl = obj.as<sol::table>();
  out = SDL_FColor{1.0F, 1.0F, 1.0F, 1.0F};
  return TryReadColorChannels(tbl, CountTableEntries(tbl), out, err, field);
}

// --- Strict enum parsers ---

[[nodiscard]] bool TryParseBlendModeStrict(const std::string_view s, BlendMode& out, std::string& err,
                                           const std::string_view field) {
  if (s == "none") {
    out = BlendMode::None;
    return true;
  }
  if (s == "blend") {
    out = BlendMode::Blend;
    return true;
  }
  if (s == "add") {
    out = BlendMode::Add;
    return true;
  }
  if (s == "mod") {
    out = BlendMode::Mod;
    return true;
  }
  if (s == "mul") {
    out = BlendMode::Mul;
    return true;
  }
  if (s == "blend_premultiplied" || s == "premultiplied") {
    out = BlendMode::BlendPremultiplied;
    return true;
  }
  err = MakeError(field, "invalid blend_mode '" + std::string(s) + "'");
  return false;
}

[[nodiscard]] bool TryParseShapeTypeStrict(const std::string_view s, EmitShapeType& out, std::string& err) {
  if (s == "point") {
    out = EmitShapeType::Point;
    return true;
  }
  if (s == "circle") {
    out = EmitShapeType::Circle;
    return true;
  }
  if (s == "ring") {
    out = EmitShapeType::Ring;
    return true;
  }
  if (s == "box") {
    out = EmitShapeType::Box;
    return true;
  }
  if (s == "line") {
    out = EmitShapeType::Line;
    return true;
  }
  if (s == "cone") {
    out = EmitShapeType::Cone;
    return true;
  }
  err = "shape.type: invalid shape type '" + std::string(s) + "'";
  return false;
}

[[nodiscard]] bool TryParseRenderModeStrict(const std::string_view s, ParticleRenderMode& out, std::string& err) {
  if (s == "quad") {
    out = ParticleRenderMode::Quad;
    return true;
  }
  if (s == "sprite") {
    out = ParticleRenderMode::Sprite;
    return true;
  }
  if (s == "stretched") {
    out = ParticleRenderMode::Stretched;
    return true;
  }
  if (s == "ring") {
    out = ParticleRenderMode::Ring;
    return true;
  }
  err = "render_mode: invalid render_mode '" + std::string(s) + "'";
  return false;
}

[[nodiscard]] bool TryParseVertexColorModeStrict(const std::string_view s, VertexColorMode& out, std::string& err) {
  if (s == "rgba") {
    out = VertexColorMode::Rgba;
    return true;
  }
  if (s == "shader_data") {
    out = VertexColorMode::ShaderData;
    return true;
  }
  err = "vertex_color_mode: invalid mode '" + std::string(s) + "'";
  return false;
}

[[nodiscard]] bool TryParseCurveInterpStrict(const std::string_view s, CurveInterp& out, std::string& err,
                                             const std::string_view field) {
  if (s == "linear") {
    out = CurveInterp::Linear;
    return true;
  }
  if (s == "step") {
    out = CurveInterp::Step;
    return true;
  }
  err = MakeError(field, "invalid interpolation '" + std::string(s) + "'");
  return false;
}

[[nodiscard]] bool TryParseClockStrict(const std::string_view s, EmitterClock& out, std::string& err) {
  if (s == "sim") {
    out = EmitterClock::Sim;
    return true;
  }
  if (s == "unscaled") {
    out = EmitterClock::Unscaled;
    return true;
  }
  err = "clock: invalid clock '" + std::string(s) + "'";
  return false;
}

[[nodiscard]] bool ValidateSequenceTable(const sol::table& tbl, std::size_t& outLen, std::string& err,
                                         const std::string_view field) {
  std::size_t count = 0U;
  for (const auto& [k, v] : tbl) {
    static_cast<void>(v);
    if (k.get_type() != sol::type::number) {
      err = MakeError(field, "expected array sequence");
      return false;
    }
    const double d = k.as<double>();
    if (!std::isfinite(d) || std::floor(d) != d || d < 1.0) {
      err = MakeError(field, "expected 1-based array sequence");
      return false;
    }
    ++count;
  }
  for (std::size_t i = 1U; i <= count; ++i) {
    if (!tbl[i].valid()) {
      err = MakeError(field, "sequence has missing indices");
      return false;
    }
  }
  outLen = count;
  return true;
}

// --- Table-driven sub-table parsers ---

using ShapeFieldFn = bool (*)(const sol::object&, EmitterLayerDef&, std::string&);
using HeightFieldFn = bool (*)(const sol::object&, EmitterLayerDef&, bool&, std::string&);
using ReducedFlashFn = bool (*)(const sol::object&, EmitterLayerDef&, std::string&);
using FlipbookFieldFn = bool (*)(const sol::object&, EmitterLayerDef&, std::string&);
using LayerFieldFn = bool (*)(const sol::object&, EmitterLayerDef&, LayerAuthoringData&, std::string&);

[[nodiscard]] const std::unordered_map<std::string_view, ShapeFieldFn>& ShapeFieldParsers() {
  static const std::unordered_map<std::string_view, ShapeFieldFn> kMap = {
      {"type",
       [](const sol::object& v, EmitterLayerDef& l, std::string& e) {
         std::string s;
         return TryReadString(v, s, e, "shape.type") && TryParseShapeTypeStrict(s, l.shapeType, e);
       }},
      {"radius", [](const sol::object& v, EmitterLayerDef& l,
                    std::string& e) { return TryReadNonNegFloat(v, l.shapeRadius, e, "shape.radius"); }},
      {"inner_radius",
       [](const sol::object& v, EmitterLayerDef& l, std::string& e) {
         return TryReadNonNegFloat(v, l.shapeInnerRadius, e, "shape.inner_radius");
       }},
      {"width", [](const sol::object& v, EmitterLayerDef& l,
                   std::string& e) { return TryReadNonNegFloat(v, l.shapeWidth, e, "shape.width"); }},
      {"height", [](const sol::object& v, EmitterLayerDef& l,
                    std::string& e) { return TryReadNonNegFloat(v, l.shapeHeight, e, "shape.height"); }},
      {"angle_spread",
       [](const sol::object& v, EmitterLayerDef& l, std::string& e) {
         return TryReadNonNegFloat(v, l.shapeAngleSpread, e, "shape.angle_spread");
       }},
      {"emit_outward", [](const sol::object& v, EmitterLayerDef& l,
                          std::string& e) { return TryReadBool(v, l.emitOutward, e, "shape.emit_outward"); }},
  };
  return kMap;
}

[[nodiscard]] bool ParseShapeField(const sol::object& obj, EmitterLayerDef& layer, std::string& err) {
  if (obj.get_type() == sol::type::string) {
    return TryParseShapeTypeStrict(obj.as<std::string_view>(), layer.shapeType, err);
  }
  if (obj.get_type() != sol::type::table) {
    err = "shape: expected string or table";
    return false;
  }
  const auto& parsers = ShapeFieldParsers();
  for (const auto& [k, v] : obj.as<sol::table>()) {
    if (k.get_type() != sol::type::string) {
      err = "shape: expected string keys";
      return false;
    }
    const auto key = k.as<std::string_view>();
    const auto it = parsers.find(key);
    if (it == parsers.end()) {
      err = MakeError("shape", "unknown key '" + std::string(key) + "'");
      return false;
    }
    if (!it->second(v, layer, err)) {
      return false;
    }
  }
  if (layer.shapeInnerRadius > layer.shapeRadius && layer.shapeRadius > 0.0F) {
    err = "shape.inner_radius: must be <= shape.radius";
    return false;
  }
  return true;
}

[[nodiscard]] bool ParseGravityField(const sol::object& obj, EmitterLayerDef& layer, std::string& err) {
  if (obj.get_type() != sol::type::table) {
    err = "gravity: expected { gx, gy } table";
    return false;
  }
  const sol::table tbl = obj.as<sol::table>();
  const std::size_t count = CountTableEntries(tbl);
  if (count == 2U && tbl[1].valid() && tbl[2].valid()) {
    return TryReadFloat(tbl.get<sol::object>(1), layer.gravityX, err, "gravity[1]") &&
           TryReadFloat(tbl.get<sol::object>(2), layer.gravityY, err, "gravity[2]");
  }
  if (count == 2U && tbl["x"].valid() && tbl["y"].valid()) {
    return TryReadFloat(tbl.get<sol::object>("x"), layer.gravityX, err, "gravity.x") &&
           TryReadFloat(tbl.get<sol::object>("y"), layer.gravityY, err, "gravity.y");
  }
  err = "gravity: expected { gx, gy } or { x = gx, y = gy }";
  return false;
}

[[nodiscard]] const std::unordered_map<std::string_view, HeightFieldFn>& HeightFieldParsers() {
  static const std::unordered_map<std::string_view, HeightFieldFn> kMap = {
      {"enabled", [](const sol::object& v, EmitterLayerDef&, bool& en,
                     std::string& e) { return TryReadBool(v, en, e, "height_2_5d.enabled"); }},
      {"z", [](const sol::object& v, EmitterLayerDef& l, bool&,
               std::string& e) { return TryReadFloatRange(v, l.initialZ, true, false, e, "height_2_5d.z"); }},
      {"vz", [](const sol::object& v, EmitterLayerDef& l, bool&,
                std::string& e) { return TryReadFloatRange(v, l.initialVz, false, false, e, "height_2_5d.vz"); }},
      {"gravity_z", [](const sol::object& v, EmitterLayerDef& l, bool&,
                       std::string& e) { return TryReadFloat(v, l.gravityZ, e, "height_2_5d.gravity_z"); }},
      {"restitution",
       [](const sol::object& v, EmitterLayerDef& l, bool&, std::string& e) {
         return TryReadNonNegFloat(v, l.restitution, e, "height_2_5d.restitution");
       }},
      {"ground_friction",
       [](const sol::object& v, EmitterLayerDef& l, bool&, std::string& e) {
         return TryReadNonNegFloat(v, l.groundFriction, e, "height_2_5d.ground_friction");
       }},
      {"z_scale", [](const sol::object& v, EmitterLayerDef& l, bool&,
                     std::string& e) { return TryReadNonNegFloat(v, l.zScale, e, "height_2_5d.z_scale"); }},
      {"shadow", [](const sol::object& v, EmitterLayerDef& l, bool&,
                    std::string& e) { return TryReadBool(v, l.drawShadow, e, "height_2_5d.shadow"); }},
      {"draw_shadow", [](const sol::object& v, EmitterLayerDef& l, bool&,
                         std::string& e) { return TryReadBool(v, l.drawShadow, e, "height_2_5d.draw_shadow"); }},
      {"shadow_alpha",
       [](const sol::object& v, EmitterLayerDef& l, bool&, std::string& e) {
         return TryReadUnitFloat(v, l.shadowAlpha, e, "height_2_5d.shadow_alpha");
       }},
      {"shadow_scale",
       [](const sol::object& v, EmitterLayerDef& l, bool&, std::string& e) {
         return TryReadNonNegFloat(v, l.shadowScale, e, "height_2_5d.shadow_scale");
       }},
      {"shadow_layer",
       [](const sol::object& v, EmitterLayerDef& l, bool&, std::string& e) {
         std::int32_t val = -1;
         if (!TryReadInt32(v, val, e, "height_2_5d.shadow_layer")) {
           return false;
         }
         if (val < -1) {
           e = MakeError("height_2_5d.shadow_layer", "expected integer >= -1");
           return false;
         }
         l.shadowLayer = val;
         return true;
       }},
  };
  return kMap;
}

[[nodiscard]] bool ParseHeight25D(const sol::object& obj, EmitterLayerDef& layer, std::string& err) {
  if (obj.get_type() != sol::type::table) {
    err = "height_2_5d: expected table";
    return false;
  }
  bool enabled = true;
  const auto& parsers = HeightFieldParsers();
  for (const auto& [k, v] : obj.as<sol::table>()) {
    if (k.get_type() != sol::type::string) {
      err = "height_2_5d: expected string keys";
      return false;
    }
    const auto key = k.as<std::string_view>();
    const auto it = parsers.find(key);
    if (it == parsers.end()) {
      err = MakeError("height_2_5d", "unknown key '" + std::string(key) + "'");
      return false;
    }
    if (!it->second(v, layer, enabled, err)) {
      return false;
    }
  }
  layer.hasHeight = enabled;
  return true;
}

[[nodiscard]] const std::unordered_map<std::string_view, ReducedFlashFn>& ReducedFlashParsers() {
  static const std::unordered_map<std::string_view, ReducedFlashFn> kMap = {
      {"count_scale",
       [](const sol::object& v, EmitterLayerDef& l, std::string& e) {
         return TryReadNonNegFloat(v, l.reducedFlash.countScale, e, "reduced_flash.count_scale");
       }},
      {"alpha_scale",
       [](const sol::object& v, EmitterLayerDef& l, std::string& e) {
         return TryReadUnitFloat(v, l.reducedFlash.alphaScale, e, "reduced_flash.alpha_scale");
       }},
      {"size_scale",
       [](const sol::object& v, EmitterLayerDef& l, std::string& e) {
         return TryReadNonNegFloat(v, l.reducedFlash.sizeScale, e, "reduced_flash.size_scale");
       }},
      {"blend_mode",
       [](const sol::object& v, EmitterLayerDef& l, std::string& e) {
         std::string s;
         if (!TryReadString(v, s, e, "reduced_flash.blend_mode") ||
             !TryParseBlendModeStrict(s, l.reducedFlash.blendOverride, e, "reduced_flash.blend_mode")) {
           return false;
         }
         l.reducedFlash.hasBlendOverride = true;
         return true;
       }},
      {"disable_layer",
       [](const sol::object& v, EmitterLayerDef& l, std::string& e) {
         return TryReadBool(v, l.reducedFlash.disableLayer, e, "reduced_flash.disable_layer");
       }},
  };
  return kMap;
}

[[nodiscard]] bool ParseReducedFlash(const sol::object& obj, EmitterLayerDef& layer, std::string& err) {
  if (obj.get_type() != sol::type::table) {
    err = "reduced_flash: expected table";
    return false;
  }
  const auto& parsers = ReducedFlashParsers();
  for (const auto& [k, v] : obj.as<sol::table>()) {
    if (k.get_type() != sol::type::string) {
      err = "reduced_flash: expected string keys";
      return false;
    }
    const auto key = k.as<std::string_view>();
    const auto it = parsers.find(key);
    if (it == parsers.end()) {
      err = MakeError("reduced_flash", "unknown key '" + std::string(key) + "'");
      return false;
    }
    if (!it->second(v, layer, err)) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] const std::unordered_map<std::string_view, FlipbookFieldFn>& FlipbookFieldParsers() {
  static const std::unordered_map<std::string_view, FlipbookFieldFn> kMap = {
      {"cols", [](const sol::object& v, EmitterLayerDef& l,
                  std::string& e) { return TryReadFlipbookDim(v, l.flipbookCols, e, "flipbook.cols"); }},
      {"rows", [](const sol::object& v, EmitterLayerDef& l,
                  std::string& e) { return TryReadFlipbookDim(v, l.flipbookRows, e, "flipbook.rows"); }},
      {"fps", [](const sol::object& v, EmitterLayerDef& l,
                 std::string& e) { return TryReadNonNegFloat(v, l.flipbookFps, e, "flipbook.fps"); }},
      {"loop", [](const sol::object& v, EmitterLayerDef& l,
                  std::string& e) { return TryReadBool(v, l.flipbookLoop, e, "flipbook.loop"); }},
      {"random_start",
       [](const sol::object& v, EmitterLayerDef& l, std::string& e) {
         return TryReadBool(v, l.flipbookRandomStart, e, "flipbook.random_start");
       }},
  };
  return kMap;
}

[[nodiscard]] bool ParseFlipbookTable(const sol::object& obj, EmitterLayerDef& layer, std::string& err) {
  if (obj.get_type() != sol::type::table) {
    err = "flipbook: expected table";
    return false;
  }
  const auto& parsers = FlipbookFieldParsers();
  for (const auto& [k, v] : obj.as<sol::table>()) {
    if (k.get_type() != sol::type::string) {
      err = "flipbook: expected string keys";
      return false;
    }
    const auto key = k.as<std::string_view>();
    const auto it = parsers.find(key);
    if (it == parsers.end()) {
      err = MakeError("flipbook", "unknown key '" + std::string(key) + "'");
      return false;
    }
    if (!it->second(v, layer, err)) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] bool ParseSingleFloatKeyframe(const sol::object& entry, float& prevT, FloatKeyframe& outKf,
                                            std::string& err, const std::string_view field) {
  if (entry.get_type() != sol::type::table) {
    err = MakeError(field, "keyframe must be { t, value } table");
    return false;
  }
  const sol::table kf = entry.as<sol::table>();
  std::size_t kfLen = 0U;
  if (!ValidateSequenceTable(kf, kfLen, err, field) || kfLen != 2U) {
    err = MakeError(field, "keyframe must contain exactly 2 elements { t, value }");
    return false;
  }
  float t = 0.0F;
  float val = 0.0F;
  if (!TryReadUnitFloat(kf.get<sol::object>(1), t, err, field) ||
      !TryReadFloat(kf.get<sol::object>(2), val, err, field)) {
    return false;
  }
  if (prevT >= 0.0F && t < prevT) {
    err = MakeError(field, "keyframes must have monotonic non-decreasing t");
    return false;
  }
  prevT = t;
  outKf = FloatKeyframe{t, val};
  return true;
}

[[nodiscard]] bool ParseFloatCurve(const sol::object& obj, std::vector<FloatKeyframe>& out, std::string& err,
                                   const std::string_view field) {
  if (obj.get_type() != sol::type::table) {
    err = MakeError(field, "expected array of { t, value } keyframes");
    return false;
  }
  const sol::table tbl = obj.as<sol::table>();
  std::size_t len = 0U;
  if (!ValidateSequenceTable(tbl, len, err, field)) {
    return false;
  }
  out.clear();
  out.reserve(len);
  float prevT = -1.0F;
  for (std::size_t i = 1U; i <= len; ++i) {
    FloatKeyframe kf{};
    if (!ParseSingleFloatKeyframe(tbl.get<sol::object>(i), prevT, kf, err, field)) {
      return false;
    }
    out.push_back(kf);
  }
  return true;
}

[[nodiscard]] bool ParseSingleColorStop(const sol::object& entry, float& prevT, ColorKeyframe& outStop,
                                        std::string& err) {
  if (entry.get_type() != sol::type::table) {
    err = "color_gradient: stop must be { t, color } table";
    return false;
  }
  const sol::table stop = entry.as<sol::table>();
  std::size_t stopLen = 0U;
  if (!ValidateSequenceTable(stop, stopLen, err, "color_gradient") || stopLen != 2U) {
    err = "color_gradient: stop must contain exactly 2 elements { t, color }";
    return false;
  }
  float t = 0.0F;
  SDL_FColor color{1.0F, 1.0F, 1.0F, 1.0F};
  if (!TryReadUnitFloat(stop.get<sol::object>(1), t, err, "color_gradient.t") ||
      !TryReadColor4(stop.get<sol::object>(2), color, err, "color_gradient.color")) {
    return false;
  }
  if (prevT >= 0.0F && t < prevT) {
    err = "color_gradient: stops must have monotonic non-decreasing t";
    return false;
  }
  prevT = t;
  outStop = ColorKeyframe{t, color};
  return true;
}

[[nodiscard]] bool ParseColorGradient(const sol::object& obj, std::vector<ColorKeyframe>& out, std::string& err) {
  if (obj.get_type() != sol::type::table) {
    err = "color_gradient: expected array of { t, { r, g, b, a } } stops";
    return false;
  }
  const sol::table tbl = obj.as<sol::table>();
  std::size_t len = 0U;
  if (!ValidateSequenceTable(tbl, len, err, "color_gradient")) {
    return false;
  }
  out.clear();
  out.reserve(len);
  float prevT = -1.0F;
  for (std::size_t i = 1U; i <= len; ++i) {
    ColorKeyframe stop{};
    if (!ParseSingleColorStop(tbl.get<sol::object>(i), prevT, stop, err)) {
      return false;
    }
    out.push_back(stop);
  }
  return true;
}

void RegisterEmissionAndShapeParsers(std::unordered_map<std::string_view, LayerFieldFn>& m) {
  m["name"] = [](const sol::object& v, EmitterLayerDef&, LayerAuthoringData& a, std::string& e) {
    return TryReadString(v, a.name, e, "name");
  };
  m["enabled"] = [](const sol::object& v, EmitterLayerDef& l, LayerAuthoringData&, std::string& e) {
    return TryReadBool(v, l.enabled, e, "enabled");
  };
  m["solo"] = [](const sol::object& v, EmitterLayerDef&, LayerAuthoringData& a, std::string& e) {
    return TryReadBool(v, a.solo, e, "solo");
  };
  m["mute"] = [](const sol::object& v, EmitterLayerDef&, LayerAuthoringData& a, std::string& e) {
    return TryReadBool(v, a.mute, e, "mute");
  };
  m["quality_min_tier"] = [](const sol::object& v, EmitterLayerDef& l, LayerAuthoringData&, std::string& e) {
    std::uint32_t tier = 0U;
    if (!TryReadUint32(v, tier, 3U, e, "quality_min_tier")) return false;
    l.qualityMinTier = static_cast<std::uint8_t>(tier);
    return true;
  };
  auto burstFn = [](const sol::object& v, EmitterLayerDef& l, LayerAuthoringData&, std::string& e) {
    return TryReadUint32(v, l.burstCount, std::numeric_limits<std::uint32_t>::max(), e, "burst_count");
  };
  m["burst_count"] = burstFn;
  m["burst"] = burstFn;
  auto rateFn = [](const sol::object& v, EmitterLayerDef& l, LayerAuthoringData&, std::string& e) {
    return TryReadNonNegFloat(v, l.emissionRate, e, "emission_rate");
  };
  m["emission_rate"] = rateFn;
  m["rate"] = rateFn;
  m["start_delay"] = [](const sol::object& v, EmitterLayerDef& l, LayerAuthoringData&, std::string& e) {
    return TryReadNonNegFloat(v, l.startDelay, e, "start_delay");
  };
  m["duration"] = [](const sol::object& v, EmitterLayerDef& l, LayerAuthoringData&, std::string& e) {
    return TryReadNonNegFloat(v, l.duration, e, "duration");
  };
  m["looping"] = [](const sol::object& v, EmitterLayerDef& l, LayerAuthoringData&, std::string& e) {
    return TryReadBool(v, l.looping, e, "looping");
  };
  m["max_particles"] = [](const sol::object& v, EmitterLayerDef& l, LayerAuthoringData&, std::string& e) {
    return TryReadUint32(v, l.maxParticles, std::numeric_limits<std::uint32_t>::max(), e, "max_particles");
  };
  m["lifetime"] = [](const sol::object& v, EmitterLayerDef& l, LayerAuthoringData&, std::string& e) {
    return TryReadFloatRange(v, l.lifetime, false, true, e, "lifetime");
  };
  m["size"] = [](const sol::object& v, EmitterLayerDef& l, LayerAuthoringData&, std::string& e) {
    return TryReadFloatRange(v, l.size, true, false, e, "size");
  };
  m["aspect_ratio"] = [](const sol::object& v, EmitterLayerDef& l, LayerAuthoringData&, std::string& e) {
    return TryReadPositiveFloat(v, l.aspectRatio, e, "aspect_ratio");
  };
  m["shape"] = [](const sol::object& v, EmitterLayerDef& l, LayerAuthoringData&, std::string& e) {
    return ParseShapeField(v, l, e);
  };
  m["emit_outward"] = [](const sol::object& v, EmitterLayerDef& l, LayerAuthoringData&, std::string& e) {
    return TryReadBool(v, l.emitOutward, e, "emit_outward");
  };
}

void RegisterMotionAndCurveParsers(std::unordered_map<std::string_view, LayerFieldFn>& m) {
  m["speed"] = [](const sol::object& v, EmitterLayerDef& l, LayerAuthoringData&, std::string& e) {
    return TryReadFloatRange(v, l.speed, false, false, e, "speed");
  };
  auto angleFn = [](const sol::object& v, EmitterLayerDef& l, LayerAuthoringData&, std::string& e) {
    return TryReadFloatRange(v, l.angleRad, false, false, e, "angle");
  };
  m["angle"] = angleFn;
  m["angle_rad"] = angleFn;
  auto initRotFn = [](const sol::object& v, EmitterLayerDef& l, LayerAuthoringData&, std::string& e) {
    return TryReadFloatRange(v, l.initialRot, false, false, e, "initial_rot");
  };
  m["initial_rot"] = initRotFn;
  m["rot"] = initRotFn;
  m["ang_vel"] = [](const sol::object& v, EmitterLayerDef& l, LayerAuthoringData&, std::string& e) {
    return TryReadFloatRange(v, l.angVel, false, false, e, "ang_vel");
  };
  m["align_to_velocity"] = [](const sol::object& v, EmitterLayerDef& l, LayerAuthoringData&, std::string& e) {
    return TryReadBool(v, l.alignToVelocity, e, "align_to_velocity");
  };
  m["gravity"] = [](const sol::object& v, EmitterLayerDef& l, LayerAuthoringData&, std::string& e) {
    return ParseGravityField(v, l, e);
  };
  m["drag"] = [](const sol::object& v, EmitterLayerDef& l, LayerAuthoringData&, std::string& e) {
    return TryReadNonNegFloat(v, l.drag, e, "drag");
  };
  m["attractor_mask"] = [](const sol::object& v, EmitterLayerDef& l, LayerAuthoringData&, std::string& e) {
    return TryReadUint32(v, l.attractorMask, std::numeric_limits<std::uint32_t>::max(), e, "attractor_mask");
  };
  m["height_2_5d"] = [](const sol::object& v, EmitterLayerDef& l, LayerAuthoringData&, std::string& e) {
    return ParseHeight25D(v, l, e);
  };
  m["size_curve"] = [](const sol::object& v, EmitterLayerDef&, LayerAuthoringData& a, std::string& e) {
    return ParseFloatCurve(v, a.sizeCurve, e, "size_curve");
  };
  m["speed_curve"] = [](const sol::object& v, EmitterLayerDef&, LayerAuthoringData& a, std::string& e) {
    return ParseFloatCurve(v, a.speedCurve, e, "speed_curve");
  };
  m["rot_curve"] = [](const sol::object& v, EmitterLayerDef&, LayerAuthoringData& a, std::string& e) {
    return ParseFloatCurve(v, a.rotCurve, e, "rot_curve");
  };
  m["color_gradient"] = [](const sol::object& v, EmitterLayerDef&, LayerAuthoringData& a, std::string& e) {
    return ParseColorGradient(v, a.colorGradient, e);
  };
  m["color"] = [](const sol::object& v, EmitterLayerDef&, LayerAuthoringData& a, std::string& e) {
    SDL_FColor c{1.0F, 1.0F, 1.0F, 1.0F};
    if (!TryReadColor4(v, c, e, "color")) return false;
    if (a.colorGradient.empty()) a.colorGradient.push_back(ColorKeyframe{0.0F, c});
    return true;
  };
  m["size_interp"] = [](const sol::object& v, EmitterLayerDef&, LayerAuthoringData& a, std::string& e) {
    std::string s;
    return TryReadString(v, s, e, "size_interp") && TryParseCurveInterpStrict(s, a.sizeInterp, e, "size_interp");
  };
  m["speed_interp"] = [](const sol::object& v, EmitterLayerDef&, LayerAuthoringData& a, std::string& e) {
    std::string s;
    return TryReadString(v, s, e, "speed_interp") && TryParseCurveInterpStrict(s, a.speedInterp, e, "speed_interp");
  };
  m["rot_interp"] = [](const sol::object& v, EmitterLayerDef&, LayerAuthoringData& a, std::string& e) {
    std::string s;
    return TryReadString(v, s, e, "rot_interp") && TryParseCurveInterpStrict(s, a.rotInterp, e, "rot_interp");
  };
  m["color_interp"] = [](const sol::object& v, EmitterLayerDef&, LayerAuthoringData& a, std::string& e) {
    std::string s;
    return TryReadString(v, s, e, "color_interp") && TryParseCurveInterpStrict(s, a.colorInterp, e, "color_interp");
  };
}

void RegisterRenderAndFlipbookParsers(std::unordered_map<std::string_view, LayerFieldFn>& m) {
  m["render_mode"] = [](const sol::object& v, EmitterLayerDef& l, LayerAuthoringData&, std::string& e) {
    std::string s;
    return TryReadString(v, s, e, "render_mode") && TryParseRenderModeStrict(s, l.renderMode, e);
  };
  m["blend_mode"] = [](const sol::object& v, EmitterLayerDef& l, LayerAuthoringData&, std::string& e) {
    std::string s;
    return TryReadString(v, s, e, "blend_mode") && TryParseBlendModeStrict(s, l.blendMode, e, "blend_mode");
  };
  m["vertex_color_mode"] = [](const sol::object& v, EmitterLayerDef& l, LayerAuthoringData&, std::string& e) {
    std::string s;
    return TryReadString(v, s, e, "vertex_color_mode") && TryParseVertexColorModeStrict(s, l.vertexColorMode, e);
  };
  m["layer"] = [](const sol::object& v, EmitterLayerDef& l, LayerAuthoringData&, std::string& e) {
    return TryReadInt32(v, l.layer, e, "layer");
  };
  auto texFn = [](const sol::object& v, EmitterLayerDef&, LayerAuthoringData& a, std::string& e) {
    return TryReadString(v, a.textureAssetId, e, "texture");
  };
  m["texture"] = texFn;
  m["texture_asset_id"] = texFn;
  m["material"] = [](const sol::object& v, EmitterLayerDef&, LayerAuthoringData& a, std::string& e) {
    return TryReadString(v, a.materialName, e, "material");
  };
  m["material_id"] = [](const sol::object& v, EmitterLayerDef& l, LayerAuthoringData&, std::string& e) {
    std::uint32_t mid = 0U;
    if (!TryReadUint32(v, mid, 255U, e, "material_id")) return false;
    l.materialId = static_cast<std::uint8_t>(mid);
    return true;
  };
  m["stretch_scale"] = [](const sol::object& v, EmitterLayerDef& l, LayerAuthoringData&, std::string& e) {
    return TryReadNonNegFloat(v, l.stretchScale, e, "stretch_scale");
  };
  m["min_stretch"] = [](const sol::object& v, EmitterLayerDef& l, LayerAuthoringData&, std::string& e) {
    return TryReadNonNegFloat(v, l.minStretch, e, "min_stretch");
  };
  m["max_stretch"] = [](const sol::object& v, EmitterLayerDef& l, LayerAuthoringData&, std::string& e) {
    return TryReadNonNegFloat(v, l.maxStretch, e, "max_stretch");
  };
  m["shader_speed_ref"] = [](const sol::object& v, EmitterLayerDef& l, LayerAuthoringData&, std::string& e) {
    return TryReadPositiveFloat(v, l.shaderSpeedRef, e, "shader_speed_ref");
  };
  auto fixedFn = [](const sol::object& v, EmitterLayerDef& l, LayerAuthoringData&, std::string& e) {
    return TryReadBool(v, l.isFixed, e, "is_fixed");
  };
  m["is_fixed"] = fixedFn;
  m["fixed"] = fixedFn;
  m["snap_to_pixel"] = [](const sol::object& v, EmitterLayerDef& l, LayerAuthoringData&, std::string& e) {
    return TryReadBool(v, l.snapToPixel, e, "snap_to_pixel");
  };
  m["reduced_flash"] = [](const sol::object& v, EmitterLayerDef& l, LayerAuthoringData&, std::string& e) {
    return ParseReducedFlash(v, l, e);
  };
  m["flipbook"] = [](const sol::object& v, EmitterLayerDef& l, LayerAuthoringData&, std::string& e) {
    return ParseFlipbookTable(v, l, e);
  };
  m["flipbook_cols"] = [](const sol::object& v, EmitterLayerDef& l, LayerAuthoringData&, std::string& e) {
    return TryReadFlipbookDim(v, l.flipbookCols, e, "flipbook_cols");
  };
  m["flipbook_rows"] = [](const sol::object& v, EmitterLayerDef& l, LayerAuthoringData&, std::string& e) {
    return TryReadFlipbookDim(v, l.flipbookRows, e, "flipbook_rows");
  };
  m["flipbook_fps"] = [](const sol::object& v, EmitterLayerDef& l, LayerAuthoringData&, std::string& e) {
    return TryReadNonNegFloat(v, l.flipbookFps, e, "flipbook_fps");
  };
  m["flipbook_loop"] = [](const sol::object& v, EmitterLayerDef& l, LayerAuthoringData&, std::string& e) {
    return TryReadBool(v, l.flipbookLoop, e, "flipbook_loop");
  };
  m["flipbook_random_start"] = [](const sol::object& v, EmitterLayerDef& l, LayerAuthoringData&, std::string& e) {
    return TryReadBool(v, l.flipbookRandomStart, e, "flipbook_random_start");
  };
}

[[nodiscard]] const std::unordered_map<std::string_view, LayerFieldFn>& LayerFieldParsers() {
  static const std::unordered_map<std::string_view, LayerFieldFn> kMap = [] {
    std::unordered_map<std::string_view, LayerFieldFn> m;
    RegisterEmissionAndShapeParsers(m);
    RegisterMotionAndCurveParsers(m);
    RegisterRenderAndFlipbookParsers(m);
    return m;
  }();
  return kMap;
}

[[nodiscard]] bool ParseLayerKey(const std::string_view key, const sol::object& val, EmitterLayerDef& layer,
                                 LayerAuthoringData& auth, std::string& err) {
  const auto& parsers = LayerFieldParsers();
  const auto it = parsers.find(key);
  if (it == parsers.end()) {
    err = "unknown particle layer key '" + std::string(key) + "'";
    return false;
  }
  return it->second(val, layer, auth, err);
}

[[nodiscard]] bool ParseLayerTable(const sol::table& tbl, EmitterLayerDef& outLayer, LayerAuthoringData& outAuth,
                                   std::string& err) {
  outLayer = EmitterLayerDef::MakeDefault();
  outAuth = LayerAuthoringData{};
  for (const auto& [k, v] : tbl) {
    if (k.get_type() != sol::type::string) {
      err = "layer table keys must be strings";
      return false;
    }
    if (!ParseLayerKey(k.as<std::string_view>(), v, outLayer, outAuth, err)) {
      return false;
    }
  }
  if (outLayer.maxStretch < outLayer.minStretch) {
    err = "max_stretch: must be >= min_stretch";
    return false;
  }
  return true;
}

[[nodiscard]] bool ParseEffectHeaderKey(const std::string_view key, const sol::object& val, ParticleEffectDef& hot,
                                        std::string& err) {
  if (key == "version") {
    std::uint32_t ver = 1U;
    if (!TryReadUint32(val, ver, 1U, err, "version")) {
      return false;
    }
    if (ver != 1U) {
      err = "version: only version 1 is supported";
      return false;
    }
    return true;
  }
  if (key == "clock") {
    std::string s;
    return TryReadString(val, s, err, "clock") && TryParseClockStrict(s, hot.clock, err);
  }
  return false;
}

[[nodiscard]] bool ParseLayeredEffectHeaders(const sol::table& tbl, ParticleEffectDef& hot, std::string& err) {
  for (const auto& [k, v] : tbl) {
    if (k.get_type() != sol::type::string) {
      err = "effect table keys must be strings";
      return false;
    }
    const std::string_view key = k.as<std::string_view>();
    if (key == "layers") {
      continue;
    }
    if (key == "name") {
      std::string ignoredName;
      if (!TryReadString(v, ignoredName, err, "name")) {
        return false;
      }
      continue;
    }
    if (key != "version" && key != "clock") {
      err = "unknown effect key '" + std::string(key) + "'";
      return false;
    }
    if (!ParseEffectHeaderKey(key, v, hot, err)) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] bool ParseLayeredEffect(const sol::table& tbl, ParticleEffectDef& hot, EffectAuthoringData& cold,
                                      std::string& err) {
  if (!ParseLayeredEffectHeaders(tbl, hot, err)) {
    return false;
  }
  const sol::object layersObj = tbl.get<sol::object>("layers");
  if (layersObj.get_type() != sol::type::table) {
    err = "layers: expected array of layer tables";
    return false;
  }
  const sol::table layersTbl = layersObj.as<sol::table>();
  std::size_t layerLen = 0U;
  if (!ValidateSequenceTable(layersTbl, layerLen, err, "layers")) {
    return false;
  }
  if (layerLen == 0U || layerLen > kMaxLayersPerEffect) {
    err = "layers: expected between 1 and 8 layers";
    return false;
  }

  hot.layerCount = static_cast<std::uint32_t>(layerLen);
  cold.layers.resize(layerLen);
  for (std::size_t i = 0U; i < layerLen; ++i) {
    const sol::object entry = layersTbl.get<sol::object>(i + 1U);
    if (entry.get_type() != sol::type::table) {
      err = "layers[" + std::to_string(i + 1U) + "]: expected table";
      return false;
    }
    std::string layerErr;
    if (!ParseLayerTable(entry.as<sol::table>(), hot.layers[i], cold.layers[i], layerErr)) {
      err = "layers[" + std::to_string(i + 1U) + "]." + layerErr;
      return false;
    }
  }
  return true;
}

[[nodiscard]] bool ParseFlatEffect(const sol::table& tbl, ParticleEffectDef& hot, EffectAuthoringData& cold,
                                   std::string& err) {
  hot.layerCount = 1U;
  hot.layers[0] = EmitterLayerDef::MakeDefault();
  cold.layers.resize(1U);
  cold.layers[0] = LayerAuthoringData{};

  for (const auto& [k, v] : tbl) {
    if (k.get_type() != sol::type::string) {
      err = "effect table keys must be strings";
      return false;
    }
    const std::string_view key = k.as<std::string_view>();
    if (key == "version" || key == "clock") {
      if (!ParseEffectHeaderKey(key, v, hot, err)) return false;
      continue;
    }
    if (!ParseLayerKey(key, v, hot.layers[0], cold.layers[0], err)) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] bool ParseEffectTable(const std::string_view name, const sol::table& tbl,
                                    const std::string_view sourcePath, const bool sceneScoped, ParsedEffect& out,
                                    std::string& err) {
  out = ParsedEffect{};
  out.name = std::string(name);
  out.hot = ParticleEffectDef::MakeDefault();
  out.hot.sceneScoped = sceneScoped;
  out.cold = EffectAuthoringData{};
  out.cold.name = out.name;
  out.cold.sourcePath = std::string(sourcePath);

  const sol::object layersObj = tbl.get<sol::object>("layers");
  if (layersObj.valid() && layersObj.get_type() != sol::type::lua_nil) {
    return ParseLayeredEffect(tbl, out.hot, out.cold, err);
  }
  return ParseFlatEffect(tbl, out.hot, out.cold, err);
}

[[nodiscard]] bool IsTableValuedSingleEffectKey(const std::string_view key) noexcept {
  static constexpr std::array<std::string_view, 18> kTableKeys = {
      "ang_vel", "angle",       "angle_rad",   "color",  "color_gradient", "flipbook",
      "gravity", "height_2_5d", "initial_rot", "layers", "lifetime",       "reduced_flash",
      "rot",     "rot_curve",   "shape",       "size",   "size_curve",     "speed",
  };
  return std::ranges::find(kTableKeys, key) != kTableKeys.end() || key == "speed_curve";
}

[[nodiscard]] bool LooksLikeNestedEffectDefinition(const sol::table& sub) {
  if (const sol::object layersObj = sub.get<sol::object>("layers"); layersObj.get_type() == sol::type::table) {
    return true;
  }
  if (const sol::object verObj = sub.get<sol::object>("version"); verObj.get_type() == sol::type::number) {
    return true;
  }
  if (const sol::object clkObj = sub.get<sol::object>("clock"); clkObj.get_type() == sol::type::string) {
    return true;
  }
  return sub["burst_count"].get_type() == sol::type::number || sub["emission_rate"].get_type() == sol::type::number ||
         sub["lifetime"].valid();
}

enum class RootKeyMatch : std::uint8_t { None, TableField, DefinitiveSingle };

[[nodiscard]] RootKeyMatch ClassifySingleEffectKey(const std::string_view key, const sol::object& v) {
  if (!IsKnownSingleEffectKey(key)) {
    return RootKeyMatch::None;
  }
  if (v.get_type() != sol::type::table) {
    return RootKeyMatch::DefinitiveSingle;
  }
  const sol::table sub = v.as<sol::table>();
  if (key == "layers") {
    return (sub[1].get_type() == sol::type::table && !LooksLikeNestedEffectDefinition(sub))
               ? RootKeyMatch::DefinitiveSingle
               : RootKeyMatch::None;
  }
  return (IsTableValuedSingleEffectKey(key) && !LooksLikeNestedEffectDefinition(sub)) ? RootKeyMatch::TableField
                                                                                      : RootKeyMatch::None;
}

[[nodiscard]] bool IsSingleEffectRoot(const sol::table& root) {
  bool sawAny = false;
  bool hasTableSingleKey = false;
  for (const auto& [k, v] : root) {
    sawAny = true;
    if (k.get_type() != sol::type::string) {
      continue;
    }
    const RootKeyMatch match = ClassifySingleEffectKey(k.as<std::string_view>(), v);
    if (match == RootKeyMatch::DefinitiveSingle) {
      return true;
    }
    if (match == RootKeyMatch::TableField) {
      hasTableSingleKey = true;
    }
  }
  return sawAny && hasTableSingleKey;
}

[[nodiscard]] bool RunSandboxedChunk(const std::string_view sourceName, const std::string_view text,
                                     SandboxedLuaVm& outVm, sol::table& outRoot, std::string& outError) {
  SandboxedLuaVm vm{};
  vm.budget = std::make_unique<SandboxMemoryBudget>();
  vm.state.reset(lua_newstate(SandboxBoundedAlloc, vm.budget.get(), luaL_makeseed(nullptr)));
  if (!vm.state) {
    outError = "failed to allocate sandboxed Lua state";
    return false;
  }
  lua_State* L = vm.state.get();
  lua_sethook(L, SandboxInstructionHook, LUA_MASKCOUNT, kSandboxMaxInstructions);

  const std::string chunkName = sourceName.empty() ? "=@particles.lua" : ("@" + std::string(sourceName));
  if (luaL_loadbufferx(L, text.data(), text.size(), chunkName.c_str(), "t") != LUA_OK) {
    const char* msg = lua_tostring(L, -1);
    outError = (msg != nullptr) ? msg : "failed to load particle preset buffer";
    return false;
  }

  // Strictly empty _ENV: zero globals, zero io/os/require/print/math/string.
  lua_newtable(L);
  lua_setupvalue(L, -2, 1);

  if (lua_pcall(L, 0, 1, 0) != LUA_OK) {
    const char* msg = lua_tostring(L, -1);
    outError = (msg != nullptr) ? msg : "runtime error evaluating particle preset";
    return false;
  }
  if (!lua_istable(L, -1)) {
    outError = "particle preset chunk must return a Lua table";
    return false;
  }

  outRoot = sol::stack::get<sol::table>(L, -1);
  outVm = std::move(vm);
  return true;
}

[[nodiscard]] std::string FormatEffectParseError(const std::string_view name, const std::string_view detail) {
  std::string msg("effect '");
  msg.append(name);
  msg.append("': ");
  msg.append(detail);
  return msg;
}

[[nodiscard]] bool CollectMultiEffects(const sol::table& root, const std::string_view sourcePath,
                                       const bool sceneScoped, std::vector<ParsedEffect>& outEffects,
                                       std::string& outError) {
  std::vector<std::pair<std::string, sol::table>> namedEntries;
  for (const auto& [k, v] : root) {
    if (k.get_type() != sol::type::string) {
      outError = "top-level effect map keys must be non-empty strings";
      return false;
    }
    const std::string name = k.as<std::string>();
    if (name.empty()) {
      outError = "top-level effect name cannot be empty";
      return false;
    }
    if (v.get_type() != sol::type::table) {
      outError = FormatEffectParseError(name, "expected definition table");
      return false;
    }
    namedEntries.emplace_back(name, v.as<sol::table>());
  }
  std::ranges::sort(namedEntries, [](const auto& a, const auto& b) { return a.first < b.first; });

  outEffects.reserve(namedEntries.size());
  for (const auto& [name, defTbl] : namedEntries) {
    ParsedEffect parsed{};
    std::string effectErr;
    if (!ParseEffectTable(name, defTbl, sourcePath, sceneScoped, parsed, effectErr)) {
      outError = FormatEffectParseError(name, effectErr);
      return false;
    }
    outEffects.push_back(std::move(parsed));
  }
  return true;
}

// --- Deterministic Canonical Serializer ---

[[nodiscard]] bool IsLuaKeyword(const std::string_view s) noexcept {
  static constexpr std::array<std::string_view, 22> kKeywords = {
      "and", "break", "do",  "else", "elseif", "end",    "false",  "for",  "function", "goto",  "if",
      "in",  "local", "nil", "not",  "or",     "repeat", "return", "then", "true",     "until", "while",
  };
  return std::ranges::find(kKeywords, s) != kKeywords.end();
}

[[nodiscard]] bool IsAsciiAlpha(const char ch) noexcept { return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z'); }

[[nodiscard]] bool IsAsciiDigit(const char ch) noexcept { return ch >= '0' && ch <= '9'; }

[[nodiscard]] bool IsValidLuaIdentifier(const std::string_view s) noexcept {
  if (s.empty() || IsLuaKeyword(s)) {
    return false;
  }
  if (!IsAsciiAlpha(s[0]) && s[0] != '_') {
    return false;
  }
  return std::ranges::all_of(s,
                             [](const char ch) noexcept { return IsAsciiAlpha(ch) || IsAsciiDigit(ch) || ch == '_'; });
}

[[nodiscard]] std::string FormatLuaKey(const std::string_view key) {
  if (IsValidLuaIdentifier(key)) {
    return std::string(key);
  }
  return "[\"" + EscapeLua(std::string(key)) + "\"]";
}

[[nodiscard]] std::string FormatLuaString(const std::string_view val) {
  return "\"" + EscapeLua(std::string(val)) + "\"";
}

[[nodiscard]] std::string FormatFloat(const float v) {
  if (!std::isfinite(v) || v == 0.0F) {
    return "0";
  }
  auto formatWithPrec = [](const float val, const int prec) {
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss << std::setprecision(prec) << static_cast<double>(val);
    return oss.str();
  };
  std::string text = formatWithPrec(v, 7);
  std::istringstream iss(text);
  iss.imbue(std::locale::classic());
  float parsed = 0.0F;
  if (!(iss >> parsed) || parsed != v) {
    text = formatWithPrec(v, 9);
  }
  return (text == "-0") ? std::string("0") : text;
}

[[nodiscard]] std::string FormatRange(const FloatRange r) {
  return "{ " + FormatFloat(r.min) + ", " + FormatFloat(r.max) + " }";
}

[[nodiscard]] std::string FormatColor(const SDL_FColor c) {
  return "{ " + FormatFloat(c.r) + ", " + FormatFloat(c.g) + ", " + FormatFloat(c.b) + ", " + FormatFloat(c.a) + " }";
}

[[nodiscard]] std::string FormatInlineTable(FieldList fields, const std::size_t indentSpaces) {
  if (fields.empty()) {
    return "{}";
  }
  std::ranges::sort(fields, [](const auto& a, const auto& b) { return a.first < b.first; });
  const std::string innerPad(indentSpaces + 2U, ' ');
  const std::string closePad(indentSpaces, ' ');
  std::ostringstream out;
  out << "{\n";
  for (const auto& [k, v] : fields) {
    out << innerPad << FormatLuaKey(k) << " = " << v << ",\n";
  }
  out << closePad << "}";
  return out.str();
}

void AppendBoolIfChanged(FieldList& fields, const char* key, const bool val, const bool defVal) {
  if (val != defVal) fields.emplace_back(key, val ? "true" : "false");
}

void AppendFloatIfChanged(FieldList& fields, const char* key, const float val, const float defVal) {
  if (!ApproxEqual(val, defVal)) fields.emplace_back(key, FormatFloat(val));
}

void AppendRangeIfChanged(FieldList& fields, const char* key, const FloatRange val, const FloatRange defVal) {
  if (!ApproxEqual(val, defVal)) fields.emplace_back(key, FormatRange(val));
}

void AppendUintIfChanged(FieldList& fields, const char* key, const std::uint32_t val, const std::uint32_t defVal) {
  if (val != defVal) fields.emplace_back(key, std::to_string(val));
}

void AppendStringIfNonEmpty(FieldList& fields, const char* key, const std::string_view val) {
  if (!val.empty()) fields.emplace_back(key, FormatLuaString(val));
}

void AppendInterpIfChanged(FieldList& fields, const char* key, const CurveInterp interp) {
  if (interp != CurveInterp::Linear) fields.emplace_back(key, FormatLuaString(ToString(interp)));
}

[[nodiscard]] std::optional<std::string> SerializeShape(const EmitterLayerDef& layer, const EmitterLayerDef& def,
                                                        const std::size_t indentSpaces) {
  FieldList fields;
  if (layer.shapeType != def.shapeType) fields.emplace_back("type", FormatLuaString(ToString(layer.shapeType)));
  AppendFloatIfChanged(fields, "radius", layer.shapeRadius, def.shapeRadius);
  AppendFloatIfChanged(fields, "inner_radius", layer.shapeInnerRadius, def.shapeInnerRadius);
  AppendFloatIfChanged(fields, "width", layer.shapeWidth, def.shapeWidth);
  AppendFloatIfChanged(fields, "height", layer.shapeHeight, def.shapeHeight);
  AppendFloatIfChanged(fields, "angle_spread", layer.shapeAngleSpread, def.shapeAngleSpread);
  if (fields.empty()) {
    return std::nullopt;
  }
  return FormatInlineTable(std::move(fields), indentSpaces);
}

[[nodiscard]] std::optional<std::string> SerializeHeight25D(const EmitterLayerDef& layer, const EmitterLayerDef& def,
                                                            const std::size_t indentSpaces) {
  if (!layer.hasHeight) {
    return std::nullopt;
  }
  FieldList fields;
  AppendRangeIfChanged(fields, "z", layer.initialZ, def.initialZ);
  AppendRangeIfChanged(fields, "vz", layer.initialVz, def.initialVz);
  AppendFloatIfChanged(fields, "gravity_z", layer.gravityZ, def.gravityZ);
  AppendFloatIfChanged(fields, "restitution", layer.restitution, def.restitution);
  AppendFloatIfChanged(fields, "ground_friction", layer.groundFriction, def.groundFriction);
  AppendFloatIfChanged(fields, "z_scale", layer.zScale, def.zScale);
  AppendBoolIfChanged(fields, "shadow", layer.drawShadow, def.drawShadow);
  AppendFloatIfChanged(fields, "shadow_alpha", layer.shadowAlpha, def.shadowAlpha);
  AppendFloatIfChanged(fields, "shadow_scale", layer.shadowScale, def.shadowScale);
  if (layer.shadowLayer != def.shadowLayer) {
    fields.emplace_back("shadow_layer", std::to_string(layer.shadowLayer));
  }
  return FormatInlineTable(std::move(fields), indentSpaces);
}

[[nodiscard]] std::optional<std::string> SerializeReducedFlash(const EmitterLayerDef& layer, const EmitterLayerDef& def,
                                                               const std::size_t indentSpaces) {
  FieldList fields;
  const ReducedFlashPolicy& rf = layer.reducedFlash;
  const ReducedFlashPolicy& drf = def.reducedFlash;
  AppendFloatIfChanged(fields, "count_scale", rf.countScale, drf.countScale);
  AppendFloatIfChanged(fields, "alpha_scale", rf.alphaScale, drf.alphaScale);
  AppendFloatIfChanged(fields, "size_scale", rf.sizeScale, drf.sizeScale);
  if (rf.hasBlendOverride) fields.emplace_back("blend_mode", FormatLuaString(octarine::ToString(rf.blendOverride)));
  AppendBoolIfChanged(fields, "disable_layer", rf.disableLayer, drf.disableLayer);
  if (fields.empty()) {
    return std::nullopt;
  }
  return FormatInlineTable(std::move(fields), indentSpaces);
}

[[nodiscard]] std::string SerializeFloatCurve(const std::vector<FloatKeyframe>& keys) {
  std::ostringstream out;
  out << "{ ";
  for (std::size_t i = 0U; i < keys.size(); ++i) {
    if (i > 0U) out << ", ";
    out << "{ " << FormatFloat(keys[i].t) << ", " << FormatFloat(keys[i].value) << " }";
  }
  out << " }";
  return out.str();
}

[[nodiscard]] std::string SerializeColorGradient(const std::vector<ColorKeyframe>& keys,
                                                 const std::size_t indentSpaces) {
  const std::string innerPad(indentSpaces + 2U, ' ');
  const std::string closePad(indentSpaces, ' ');
  std::ostringstream out;
  out << "{\n";
  for (const ColorKeyframe& stop : keys) {
    out << innerPad << "{ " << FormatFloat(stop.t) << ", " << FormatColor(stop.color) << " },\n";
  }
  out << closePad << "}";
  return out.str();
}

void AppendEmissionAndMotionFields(const EmitterLayerDef& layer, const EmitterLayerDef& def, FieldList& fields,
                                   const std::size_t fieldIndent) {
  AppendBoolIfChanged(fields, "enabled", layer.enabled, def.enabled);
  AppendUintIfChanged(fields, "quality_min_tier", layer.qualityMinTier, def.qualityMinTier);
  AppendUintIfChanged(fields, "burst_count", layer.burstCount, def.burstCount);
  AppendFloatIfChanged(fields, "emission_rate", layer.emissionRate, def.emissionRate);
  AppendFloatIfChanged(fields, "start_delay", layer.startDelay, def.startDelay);
  AppendFloatIfChanged(fields, "duration", layer.duration, def.duration);
  AppendBoolIfChanged(fields, "looping", layer.looping, def.looping);
  AppendUintIfChanged(fields, "max_particles", layer.maxParticles, def.maxParticles);
  AppendRangeIfChanged(fields, "lifetime", layer.lifetime, def.lifetime);
  AppendRangeIfChanged(fields, "size", layer.size, def.size);
  AppendFloatIfChanged(fields, "aspect_ratio", layer.aspectRatio, def.aspectRatio);
  AppendBoolIfChanged(fields, "emit_outward", layer.emitOutward, def.emitOutward);
  if (auto shapeStr = SerializeShape(layer, def, fieldIndent); shapeStr.has_value()) {
    fields.emplace_back("shape", std::move(*shapeStr));
  }
  AppendRangeIfChanged(fields, "speed", layer.speed, def.speed);
  AppendRangeIfChanged(fields, "angle", layer.angleRad, def.angleRad);
  AppendRangeIfChanged(fields, "initial_rot", layer.initialRot, def.initialRot);
  AppendRangeIfChanged(fields, "ang_vel", layer.angVel, def.angVel);
  AppendBoolIfChanged(fields, "align_to_velocity", layer.alignToVelocity, def.alignToVelocity);
  if (!ApproxEqual(layer.gravityX, def.gravityX) || !ApproxEqual(layer.gravityY, def.gravityY)) {
    fields.emplace_back("gravity", "{ " + FormatFloat(layer.gravityX) + ", " + FormatFloat(layer.gravityY) + " }");
  }
  AppendFloatIfChanged(fields, "drag", layer.drag, def.drag);
  AppendUintIfChanged(fields, "attractor_mask", layer.attractorMask, def.attractorMask);
  if (auto hStr = SerializeHeight25D(layer, def, fieldIndent); hStr.has_value()) {
    fields.emplace_back("height_2_5d", std::move(*hStr));
  }
}

void AppendRenderAndFlipbookFields(const EmitterLayerDef& layer, const EmitterLayerDef& def, FieldList& fields,
                                   const std::size_t fieldIndent) {
  if (layer.renderMode != def.renderMode)
    fields.emplace_back("render_mode", FormatLuaString(ToString(layer.renderMode)));
  if (layer.blendMode != def.blendMode) {
    fields.emplace_back("blend_mode", FormatLuaString(octarine::ToString(layer.blendMode)));
  }
  if (layer.vertexColorMode != def.vertexColorMode) {
    fields.emplace_back("vertex_color_mode", FormatLuaString(ToString(layer.vertexColorMode)));
  }
  if (layer.layer != def.layer) fields.emplace_back("layer", std::to_string(layer.layer));
  AppendFloatIfChanged(fields, "stretch_scale", layer.stretchScale, def.stretchScale);
  AppendFloatIfChanged(fields, "min_stretch", layer.minStretch, def.minStretch);
  AppendFloatIfChanged(fields, "max_stretch", layer.maxStretch, def.maxStretch);
  AppendFloatIfChanged(fields, "shader_speed_ref", layer.shaderSpeedRef, def.shaderSpeedRef);
  AppendBoolIfChanged(fields, "is_fixed", layer.isFixed, def.isFixed);
  AppendBoolIfChanged(fields, "snap_to_pixel", layer.snapToPixel, def.snapToPixel);
  AppendUintIfChanged(fields, "flipbook_cols", layer.flipbookCols, def.flipbookCols);
  AppendUintIfChanged(fields, "flipbook_rows", layer.flipbookRows, def.flipbookRows);
  AppendFloatIfChanged(fields, "flipbook_fps", layer.flipbookFps, def.flipbookFps);
  AppendBoolIfChanged(fields, "flipbook_loop", layer.flipbookLoop, def.flipbookLoop);
  AppendBoolIfChanged(fields, "flipbook_random_start", layer.flipbookRandomStart, def.flipbookRandomStart);
  if (auto rfStr = SerializeReducedFlash(layer, def, fieldIndent); rfStr.has_value()) {
    fields.emplace_back("reduced_flash", std::move(*rfStr));
  }
}

void AppendAuthoringFields(const EmitterLayerDef& layer, const LayerAuthoringData* auth, const EmitterLayerDef& def,
                           FieldList& fields, const std::size_t fieldIndent) {
  const bool hasMatName = (auth != nullptr && !auth->materialName.empty());
  if (!hasMatName) {
    AppendUintIfChanged(fields, "material_id", layer.materialId, def.materialId);
  }
  if (auth == nullptr) {
    return;
  }
  AppendStringIfNonEmpty(fields, "name", auth->name);
  AppendStringIfNonEmpty(fields, "texture", auth->textureAssetId);
  AppendStringIfNonEmpty(fields, "material", auth->materialName);
  if (!auth->sizeCurve.empty()) fields.emplace_back("size_curve", SerializeFloatCurve(auth->sizeCurve));
  AppendInterpIfChanged(fields, "size_interp", auth->sizeInterp);
  if (!auth->speedCurve.empty()) fields.emplace_back("speed_curve", SerializeFloatCurve(auth->speedCurve));
  AppendInterpIfChanged(fields, "speed_interp", auth->speedInterp);
  if (!auth->rotCurve.empty()) fields.emplace_back("rot_curve", SerializeFloatCurve(auth->rotCurve));
  AppendInterpIfChanged(fields, "rot_interp", auth->rotInterp);
  if (!auth->colorGradient.empty()) {
    fields.emplace_back("color_gradient", SerializeColorGradient(auth->colorGradient, fieldIndent));
  }
  AppendInterpIfChanged(fields, "color_interp", auth->colorInterp);
  AppendBoolIfChanged(fields, "solo", auth->solo, false);
  AppendBoolIfChanged(fields, "mute", auth->mute, false);
}

[[nodiscard]] std::string SerializeLayer(const EmitterLayerDef& layer, const LayerAuthoringData* auth,
                                         const std::size_t indentSpaces) {
  const EmitterLayerDef def = EmitterLayerDef::MakeDefault();
  FieldList fields;
  const std::size_t fieldIndent = indentSpaces + 2U;
  AppendEmissionAndMotionFields(layer, def, fields, fieldIndent);
  AppendRenderAndFlipbookFields(layer, def, fields, fieldIndent);
  AppendAuthoringFields(layer, auth, def, fields, fieldIndent);
  return FormatInlineTable(std::move(fields), indentSpaces);
}

void SerializeSingleEffectBody(std::ostringstream& out, const ParticleEffectDef& eff, const EffectAuthoringData* auth) {
  if (eff.clock != EmitterClock::Sim) {
    out << "    clock = " << FormatLuaString(ToString(eff.clock)) << ",\n";
  }
  out << "    layers = {\n";
  for (std::uint32_t i = 0U; i < eff.layerCount; ++i) {
    const LayerAuthoringData* la = (auth != nullptr && i < auth->layers.size()) ? &auth->layers[i] : nullptr;
    out << "      " << SerializeLayer(eff.layers[i], la, 6U) << ",\n";
  }
  out << "    },\n";
}

}  // namespace

LoadPresetsResult LoadPresetsFromBuffer(ParticleWorld& world, const std::string_view sourceName,
                                        const std::string_view text, const std::string_view sourcePath,
                                        const bool sceneScoped) {
  LoadPresetsResult result{};
  SandboxedLuaVm vm;
  sol::table root;
  std::string err;
  if (!RunSandboxedChunk(sourceName, text, vm, root, err)) {
    result.error = err;
    Logger::ErrorLua("ParticlePresetLoader (" + std::string(sourceName) + "): " + err);
    return result;
  }

  std::vector<ParsedEffect> parsedEffects;
  if (IsSingleEffectRoot(root)) {
    std::string effectName = DeriveEffectNameFromPath(sourceName, sourcePath);
    if (const sol::object nameObj = root.get<sol::object>("name"); nameObj.get_type() == sol::type::string) {
      const std::string explicitName = nameObj.as<std::string>();
      if (!explicitName.empty()) {
        effectName = explicitName;
      }
    }
    ParsedEffect single{};
    if (!ParseEffectTable(effectName, root, sourcePath, sceneScoped, single, err)) {
      result.error = err;
      Logger::ErrorLua("ParticlePresetLoader (" + std::string(sourceName) + "): " + err);
      return result;
    }
    parsedEffects.push_back(std::move(single));
  } else {
    if (!CollectMultiEffects(root, sourcePath, sceneScoped, parsedEffects, err)) {
      result.error = err;
      Logger::ErrorLua("ParticlePresetLoader (" + std::string(sourceName) + "): " + err);
      return result;
    }
  }

  result.effectIds.reserve(parsedEffects.size());
  for (const ParsedEffect& eff : parsedEffects) {
    const EffectId id = world.Effects().UpsertEffect(eff.name, eff.hot, eff.cold);
    if (id.IsValid()) {
      result.effectIds.push_back(id);
    }
  }
  result.loadedCount = static_cast<std::uint32_t>(result.effectIds.size());
  result.ok = true;
  return result;
}

LoadPresetsResult LoadPresetsFromFile(ParticleWorld& world, const AssetManager* assets,
                                      const std::string_view relOrAbsPath, const bool sceneScoped) {
  LoadPresetsResult result{};
  const std::string resolvedPath = ResolvePresetPath(assets, relOrAbsPath);
  if (resolvedPath.empty()) {
    result.error = "Invalid or rejected particle preset path: " + std::string(relOrAbsPath);
    Logger::ErrorLua("ParticlePresetLoader: " + result.error);
    return result;
  }

  const auto bytes = ReadFileViaSDL(resolvedPath, assets);
  if (!bytes.has_value()) {
    result.error = "Failed to read particle preset file: " + resolvedPath;
    Logger::ErrorLua("ParticlePresetLoader: " + result.error);
    return result;
  }

  return LoadPresetsFromBuffer(world, relOrAbsPath, *bytes, resolvedPath, sceneScoped);
}

namespace {

[[nodiscard]] bool CollectPakPresetFiles(const AssetManager* assets, const std::string_view dirPath,
                                         std::vector<std::string>& outFiles) {
  if (assets == nullptr || assets->GetAssetPak() == nullptr || !assets->GetAssetPak()->IsOpen()) {
    return false;
  }
  const auto indexBytes = ReadFileViaSDL(std::string(kParticlePresetsIndexFilename), assets);
  if (!indexBytes.has_value()) {
    return false;
  }
  const std::string prefix = NormalizePakRelativePath(dirPath);
  const std::string prefixSlash = (prefix.empty() || prefix == ".") ? std::string{} : (prefix + "/");
  std::istringstream stream(*indexBytes);
  std::string line;
  while (std::getline(stream, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    const std::string norm = NormalizePakRelativePath(line);
    if (!norm.ends_with(kParticlesLuaSuffix)) {
      continue;
    }
    if (prefixSlash.empty() || norm.starts_with(prefixSlash)) {
      outFiles.push_back(norm);
    }
  }
  std::ranges::sort(outFiles);
  return true;
}

[[nodiscard]] LoadPresetsResult LoadPresetFileList(ParticleWorld& world, const AssetManager* assets,
                                                   const std::vector<std::string>& files, const bool sceneScoped) {
  LoadPresetsResult result{};
  bool allOk = true;
  for (const std::string& filePath : files) {
    LoadPresetsResult fileRes = LoadPresetsFromFile(world, assets, filePath, sceneScoped);
    if (!fileRes.ok) {
      allOk = false;
      if (result.error.empty()) {
        result.error = fileRes.error;
      }
      continue;
    }
    result.loadedCount += fileRes.loadedCount;
    result.effectIds.insert(result.effectIds.end(), fileRes.effectIds.begin(), fileRes.effectIds.end());
  }
  result.ok = allOk;
  return result;
}

}  // namespace

LoadPresetsResult LoadPresetsFromDir(ParticleWorld& world, const AssetManager* assets, const std::string_view dirPath,
                                     const bool sceneScoped) {
  LoadPresetsResult result{};
  const std::string resolvedDir = ResolvePresetPath(assets, dirPath);
  if (resolvedDir.empty()) {
    result.error = "Invalid or rejected particle preset directory: " + std::string(dirPath);
    Logger::ErrorLua("ParticlePresetLoader: " + result.error);
    return result;
  }

  std::vector<std::string> pakFiles;
  if (CollectPakPresetFiles(assets, dirPath, pakFiles)) {
    return LoadPresetFileList(world, assets, pakFiles, sceneScoped);
  }

  std::error_code ec;
  const std::filesystem::path dirFsPath = octarine::Utf8Path(resolvedDir);
  if (!std::filesystem::is_directory(dirFsPath, ec)) {
    result.error = "Particle preset directory not found: " + resolvedDir;
    Logger::ErrorLua("ParticlePresetLoader: " + result.error);
    return result;
  }

  std::vector<std::string> files;
  for (auto it = std::filesystem::recursive_directory_iterator(
           dirFsPath, std::filesystem::directory_options::skip_permission_denied, ec);
       it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
    if (ec) {
      ec.clear();
      continue;
    }
    if (!it->is_regular_file(ec)) {
      continue;
    }
    const std::string filename = octarine::PathToUtf8(it->path().filename());
    if (filename.ends_with(kParticlesLuaSuffix)) {
      files.push_back(octarine::PathToUtf8(it->path()));
    }
  }
  std::ranges::sort(files);
  return LoadPresetFileList(world, assets, files, sceneScoped);
}

EffectId DefineEffectFromLuaTable(ParticleWorld& world, const std::string_view name, const sol::table& defTable,
                                  const bool sceneScoped, std::string* outError) {
  if (name.empty()) {
    const std::string msg = "effect name cannot be empty";
    if (outError != nullptr) *outError = msg;
    Logger::ErrorLua("particles.define: " + msg);
    return EffectId{};
  }
  ParsedEffect parsed{};
  std::string err;
  if (!ParseEffectTable(name, defTable, {}, sceneScoped, parsed, err)) {
    if (outError != nullptr) *outError = err;
    Logger::ErrorLua("particles.define ('" + std::string(name) + "'): " + err);
    return EffectId{};
  }
  return world.Effects().UpsertEffect(parsed.name, parsed.hot, parsed.cold);
}

std::string SerializeEffectsToLua(const ParticleEffectRegistry& registry, const std::vector<EffectId>& ids) {
  std::vector<std::pair<std::string, EffectId>> ordered;
  std::set<std::uint32_t> seen;
  ordered.reserve(ids.size());
  for (const EffectId id : ids) {
    if (!id.IsValid() || !seen.insert(id.value).second) {
      continue;
    }
    const ParticleEffectDef* eff = registry.GetEffect(id);
    if (eff == nullptr || eff->layerCount == 0U) {
      continue;
    }
    const std::string_view name = registry.EffectName(id);
    if (name.empty()) {
      continue;
    }
    ordered.emplace_back(std::string(name), id);
  }
  if (ordered.empty()) {
    return "return {}\n";
  }
  std::ranges::sort(ordered, [](const auto& a, const auto& b) { return a.first < b.first; });

  std::ostringstream out;
  out << "return {\n";
  for (const auto& [name, id] : ordered) {
    const ParticleEffectDef* eff = registry.GetEffect(id);
    const EffectAuthoringData* auth = registry.GetAuthoring(id);
    out << "  " << FormatLuaKey(name) << " = {\n";
    SerializeSingleEffectBody(out, *eff, auth);
    out << "  },\n";
  }
  out << "}\n";
  return out.str();
}

std::string SerializeEffectToLua(const ParticleEffectRegistry& registry, const EffectId id) {
  return SerializeEffectsToLua(registry, {id});
}

}  // namespace octarine::particles
