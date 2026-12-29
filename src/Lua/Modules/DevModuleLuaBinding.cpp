#include "Lua/Modules/DevModuleLuaBinding.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <optional>
#include <sol/sol.hpp>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>

#include "Debug/DebugMenuRegistry.h"
#include "ECS/Registry.h"
#include "General/Logger.h"
#include "Lua/LuaBindingContext.h"
#include "Lua/LuaSafeNumbers.h"
#include "Lua/LuaSchemaRegistry.h"
#ifndef OCTARINE_SHIPPED
#include "AssetManager/AssetManager.h"
#include "Components/CameraComponents.h"
#include "Game/EngineContext.h"
#include "Game/GameConfig.h"
#include "General/Color.h"
#include "General/FileSandbox.h"
#include "General/Utf8Path.h"
#include "Renderer/MaterialRegistry.h"
#include "Renderer/RenderQueue.h"
#include "Renderer/Renderer.h"
#include "Systems/Particles/ParticleWorld.h"
#include "Systems/Particles/ParticleWorldRender.h"
#include "Systems/Particles/ParticleWorldSim.h"
#include "UI/UIPreviewer.h"
#include "UI/UIRuntime.h"
#endif

namespace {

using octarine::debug::DebugMenuRegistry;
using octarine::debug::DebugPanelDescriptor;
using octarine::lua_schema::LuaSchemaRegistry;

DebugMenuRegistry* GetDebugRegistry(LuaBindingContext& ctx) {
  auto* reg = ctx.GetRegistry();
  if (reg == nullptr) return nullptr;
  if (reg->TryGet<DebugMenuRegistry>() == nullptr) {
    reg->Set<DebugMenuRegistry>(DebugMenuRegistry());
  }
  return reg->TryGet<DebugMenuRegistry>();
}

void BindPanelFunctions(sol::table& dev, LuaBindingContext& ctx) {
  LuaSchemaRegistry::SetFunction(
      dev, "dev", "register_panel", [&ctx](const std::string& id, const sol::object& optsOrFn) {
        auto* debugReg = GetDebugRegistry(ctx);
        if (!debugReg) return;

        DebugPanelDescriptor desc;
        desc.id = id;
        desc.category = "Game";
        desc.title = id;
        desc.isLuaOwned = true;
        desc.autoWindow = true;

        sol::protected_function drawFn;
        if (optsOrFn.is<sol::protected_function>()) {
          drawFn = optsOrFn.as<sol::protected_function>();
        } else if (optsOrFn.is<sol::table>()) {
          sol::table opts = optsOrFn.as<sol::table>();
          desc.title = opts.get_or("title", id);
          desc.category = opts.get_or("category", std::string("Game"));
          desc.shortcut = opts.get_or("shortcut", std::string{});
          desc.autoWindow = opts.get_or("auto_window", true);
          drawFn = opts.get<sol::protected_function>("draw");
        }

        if (drawFn.valid()) {
          desc.drawCallback = [drawFn](Registry&) {
            auto res = drawFn();
            if (!res.valid()) {
              const sol::error err = res;
              Logger::ErrorLua("dev.register_panel error in '" + std::string(err.what()) + "'");
            }
          };
        }

        debugReg->RegisterPanel(std::move(desc));
      });

  LuaSchemaRegistry::SetFunction(dev, "dev", "unregister_panel", [&ctx](const std::string& id) -> bool {
    auto* debugReg = GetDebugRegistry(ctx);
    return debugReg != nullptr && debugReg->UnregisterPanel(id);
  });

  LuaSchemaRegistry::SetFunction(dev, "dev", "is_panel_open", [&ctx](const std::string& id) -> bool {
    auto* debugReg = GetDebugRegistry(ctx);
    return debugReg != nullptr && debugReg->IsPanelOpen(id);
  });

  LuaSchemaRegistry::SetFunction(dev, "dev", "set_panel_open", [&ctx](const std::string& id, bool open) {
    if (auto* debugReg = GetDebugRegistry(ctx)) {
      debugReg->SetPanelOpen(id, open);
    }
  });
}

void BindActionAndToggleFunctions(sol::table& dev, LuaBindingContext& ctx) {
  LuaSchemaRegistry::SetFunction(dev, "dev", "register_action",
                                 [&ctx](const std::string& menuPath, const sol::protected_function& actionFn,
                                        const sol::optional<std::string>& shortcut) {
                                   auto* debugReg = GetDebugRegistry(ctx);
                                   if (!debugReg || !actionFn.valid()) return;

                                   debugReg->RegisterAction(
                                       menuPath,
                                       [actionFn](Registry&) {
                                         auto res = actionFn();
                                         if (!res.valid()) {
                                           const auto err = res.get<sol::error>();
                                           Logger::ErrorLua("dev.register_action error: " + std::string(err.what()));
                                         }
                                       },
                                       shortcut.value_or(""), /*isLuaOwned=*/true);
                                 });

  LuaSchemaRegistry::SetFunction(
      dev, "dev", "register_toggle",
      [&ctx](const std::string& menuPath, const sol::protected_function& getter, const sol::protected_function& setter,
             const sol::optional<std::string>& shortcut) {
        auto* debugReg = GetDebugRegistry(ctx);
        if (!debugReg || !getter.valid() || !setter.valid()) return;

        debugReg->RegisterToggle(
            menuPath,
            [getter]() -> bool {
              auto res = getter();
              return res.valid() && res.get_type() == sol::type::boolean && res.get<bool>();
            },
            [setter](bool enabled) {
              auto res = setter(enabled);
              if (!res.valid()) {
                const auto err = res.get<sol::error>();
                Logger::ErrorLua("dev.register_toggle error: " + std::string(err.what()));
              }
            },
            /*isLuaOwned=*/true, shortcut.value_or(""));
      });
}

std::string FormatWatchValue(const sol::protected_function& valueFn) {
  auto res = valueFn();
  if (!res.valid()) return "<err>";
  if (res.return_count() == 0) return {};
  const sol::object obj = res.get<sol::object>();
  if (obj.is<std::string>()) return obj.as<std::string>();
  sol::state_view sv(obj.lua_state());
  auto tostring = sv["tostring"].get<sol::protected_function>();
  if (tostring.valid()) {
    auto strRes = tostring(obj);
    if (strRes.valid() && strRes.get_type() == sol::type::string) {
      return strRes.get<std::string>();
    }
  }
  return {};
}

void BindWatchFunctions(sol::table& dev, LuaBindingContext& ctx) {
  LuaSchemaRegistry::SetFunction(dev, "dev", "watch",
                                 [&ctx](const std::string& label, const sol::protected_function& valueFn) {
                                   auto* debugReg = GetDebugRegistry(ctx);
                                   if (!debugReg || !valueFn.valid()) return;

                                   debugReg->RegisterWatch(
                                       label, [valueFn]() -> std::string { return FormatWatchValue(valueFn); },
                                       /*isLuaOwned=*/true);
                                 });

  LuaSchemaRegistry::SetFunction(dev, "dev", "unwatch", [&ctx](const std::string& label) -> bool {
    auto* debugReg = GetDebugRegistry(ctx);
    return debugReg != nullptr && debugReg->UnregisterWatch(label);
  });
}

void BindEntitySelectionFunctions(sol::table& dev, LuaBindingContext& ctx) {
  LuaSchemaRegistry::SetFunction(dev, "dev", "select_entity", [&ctx](sol::optional<Entity> entity) {
    if (auto* debugReg = GetDebugRegistry(ctx)) {
      debugReg->SelectEntity(entity.value_or(Entity{}));
    }
  });

  LuaSchemaRegistry::SetFunction(dev, "dev", "get_selected_entity", [&ctx]() -> sol::optional<Entity> {
    auto* debugReg = GetDebugRegistry(ctx);
    if (debugReg == nullptr) return sol::nullopt;
    const Entity ent = debugReg->GetSelectedEntity();
    auto* reg = ctx.GetRegistry();
    if (reg != nullptr && reg->IsAlive(ent)) return ent;
    return sol::nullopt;
  });

  LuaSchemaRegistry::SetFunction(dev, "dev", "clear", [&ctx]() {
    if (auto* debugReg = GetDebugRegistry(ctx)) {
      debugReg->ClearLuaOwned();
    }
  });
}

#ifndef OCTARINE_SHIPPED
UIPreviewer* GetOrCreateUIPreviewer(LuaBindingContext& ctx) {
  auto* reg = ctx.GetRegistry();
  if (reg == nullptr) return nullptr;
  auto* previewer = reg->TryGet<UIPreviewer>();
  if (previewer == nullptr) {
    previewer = &reg->Set<UIPreviewer>(UIPreviewer(reg));
  } else {
    previewer->SetRegistry(reg);
  }
  if (!previewer->HasCaptureCallback()) {
    previewer->SetCaptureCallback([&ctx](const std::string& path) { return ctx.CaptureFrameToFile(path); });
  }
  return previewer;
}

sol::table MakeAuditIssueTable(sol::state_view lua, const UILayoutIssue& issue) {
  sol::table row = lua.create_table();
  row.set("code", issue.code);
  row.set("severity", issue.severity);
  row.set("entity", issue.entity);
  row.set("label", issue.label);
  row.set("message", issue.message);
  sol::table rect = lua.create_table();
  rect.set("left", issue.rect.left);
  rect.set("top", issue.rect.top);
  rect.set("right", issue.rect.right);
  rect.set("bottom", issue.rect.bottom);
  row.set("rect", rect);
  return row;
}

sol::table MakeCatalogViewTable(sol::state_view lua, const PreviewCatalogEntry& view) {
  sol::table row = lua.create_table();
  row.set("id", view.id);
  row.set("path", view.displayPath);
  return row;
}

void BindUIPreviewMountFunctions(sol::table& dev, LuaBindingContext& ctx) {
  LuaSchemaRegistry::SetFunction(dev, "dev", "preview_ui",
                                 [&ctx](const std::string& pathOrId, const sol::optional<sol::table>& opts) -> bool {
                                   auto* previewer = GetOrCreateUIPreviewer(ctx);
                                   return previewer != nullptr && previewer->MountPreview(pathOrId, opts);
                                 });

  LuaSchemaRegistry::SetFunction(dev, "dev", "preview_inline_ui",
                                 [&ctx](const std::string& xml, const sol::optional<std::string>& oss) -> bool {
                                   auto* previewer = GetOrCreateUIPreviewer(ctx);
                                   return previewer != nullptr && previewer->MountInlineXml(xml, oss.value_or(""));
                                 });

  LuaSchemaRegistry::SetFunction(dev, "dev", "unmount_preview_ui", [&ctx]() {
    if (auto* reg = ctx.GetRegistry()) {
      if (auto* previewer = reg->TryGet<UIPreviewer>()) {
        previewer->UnmountPreview();
      }
    }
  });

  LuaSchemaRegistry::SetFunction(dev, "dev", "reload_preview_ui", [&ctx]() -> bool {
    auto* previewer = GetOrCreateUIPreviewer(ctx);
    return previewer != nullptr && previewer->ReloadActivePreview();
  });
}

void BindUIPreviewAuditFunctions(sol::table& dev, LuaBindingContext& ctx) {
  LuaSchemaRegistry::SetFunction(dev, "dev", "audit_ui", [&ctx](const sol::this_state s) -> sol::table {
    sol::state_view lua(s);
    sol::table arr = lua.create_table();
    auto* previewer = GetOrCreateUIPreviewer(ctx);
    if (previewer == nullptr) return arr;
    const auto issues = previewer->AuditLayout();
    for (std::size_t i = 0; i < issues.size(); ++i) {
      arr.set(i + 1, MakeAuditIssueTable(lua, issues[i]));
    }
    return arr;
  });

  LuaSchemaRegistry::SetFunction(dev, "dev", "audit_ui_json", [&ctx]() -> std::string {
    auto* previewer = GetOrCreateUIPreviewer(ctx);
    return previewer != nullptr ? previewer->AuditLayoutJson() : "{}";
  });

  LuaSchemaRegistry::SetFunction(dev, "dev", "list_ui_views", [&ctx](const sol::this_state s) -> sol::table {
    sol::state_view lua(s);
    sol::table arr = lua.create_table();
    auto* previewer = GetOrCreateUIPreviewer(ctx);
    if (previewer == nullptr) return arr;
    previewer->RefreshCatalogViews();
    const auto& views = previewer->CatalogViews();
    for (std::size_t i = 0; i < views.size(); ++i) {
      arr.set(i + 1, MakeCatalogViewTable(lua, views[i]));
    }
    return arr;
  });
}

void AppendContractParamsToLua(sol::state_view lua, sol::table& out, const std::vector<MockParamEntry>& params) {
  sol::table tbl = lua.create_table();
  for (std::size_t i = 0; i < params.size(); ++i) {
    sol::table row = lua.create_table();
    row.set("name", params[i].name);
    row.set("default", params[i].defaultValue);
    row.set("current", params[i].currentValue);
    row.set("overridden", params[i].isOverridden);
    tbl.set(i + 1, row);
  }
  out.set("params", tbl);
}

void AppendContractVarsToLua(sol::state_view lua, sol::table& out, const OxmlContract& contract,
                             const std::vector<MockFieldEntry>& fields, const bool staticUnmounted = false) {
  sol::table tbl = lua.create_table();
  for (std::size_t i = 0; i < contract.fields.size(); ++i) {
    const auto& f = contract.fields[i];
    const bool isUnset = staticUnmounted ? true : UIPreviewer::IsContractFieldUnset(f, fields);
    sol::table row = lua.create_table();
    row.set("path", f.path);
    row.set("type", ContractFieldTypeName(f.inferredType));
    row.set("conditional_only", f.conditionalOnly);
    row.set("two_way", f.isTwoWay);
    row.set("unset", isUnset);
    tbl.set(i + 1, row);
  }
  out.set("vars", tbl);
}

void AppendContractCallbacksToLua(sol::state_view lua, sol::table& out, const std::vector<MockCallbackEntry>& cbs) {
  sol::table tbl = lua.create_table();
  for (std::size_t i = 0; i < cbs.size(); ++i) {
    sol::table row = lua.create_table();
    row.set("name", cbs[i].name);
    row.set("attr", cbs[i].sourceAttr);
    row.set("raw", cbs[i].rawExpr);
    row.set("bound", cbs[i].hasControllerHandler);
    tbl.set(i + 1, row);
  }
  out.set("callbacks", tbl);
}

sol::table InspectStaticOxmlContractToLua(sol::state_view lua, UIRuntime* uiRuntime, const std::string& pathOrId) {
  sol::table out = lua.create_table();
  if (uiRuntime == nullptr) return out;
  const auto text = (!pathOrId.empty() && pathOrId.front() == '<') ? std::optional<std::string>(pathOrId)
                                                                   : uiRuntime->ReadTextAsset(pathOrId);
  if (!text.has_value()) return out;
  const OxmlParseResult parsed = OxmlParser::Parse(*text);
  if (!parsed.ok) return out;

  auto resolveUse = [uiRuntime](const std::string& src) -> std::optional<OxmlDocument> {
    const auto uTxt =
        (!src.empty() && src.front() == '<') ? std::optional<std::string>(src) : uiRuntime->ReadTextAsset(src);
    if (!uTxt.has_value()) return std::nullopt;
    const OxmlParseResult uParsed = OxmlParser::Parse(*uTxt);
    return uParsed.ok ? std::optional<OxmlDocument>(uParsed.document) : std::nullopt;
  };
  const OxmlContract contract = InspectOxmlContract(parsed.document, {}, resolveUse);
  std::vector<MockParamEntry> params;
  params.reserve(contract.params.size());
  for (const auto& p : contract.params) {
    params.push_back({p.name, p.defaultValue, p.defaultValue, false});
  }
  std::vector<MockCallbackEntry> cbs;
  cbs.reserve(contract.callbacks.size());
  for (const auto& cb : contract.callbacks) {
    cbs.push_back({cb.name, cb.sourceAttr, cb.rawExpr, false});
  }
  out.set("active", false);
  out.set("source", pathOrId);
  AppendContractParamsToLua(lua, out, params);
  AppendContractVarsToLua(lua, out, contract, {}, /*staticUnmounted=*/true);
  AppendContractCallbacksToLua(lua, out, cbs);
  out.set("refs", contract.refs);
  out.set("slots", contract.slots);
  return out;
}

sol::table InspectActiveContractToLua(sol::state_view lua, LuaBindingContext& ctx) {
  sol::table out = lua.create_table();
  auto* previewer = GetOrCreateUIPreviewer(ctx);
  if (previewer == nullptr) return out;
  out.set("active", previewer->IsActive());
  out.set("mock_path", previewer->ActiveMockPath());
  out.set("mock_modified", previewer->IsMockModified());
  out.set("last_mock_error", previewer->LastMockError());
  AppendContractParamsToLua(lua, out, previewer->CollectMockParams());
  AppendContractVarsToLua(lua, out, previewer->ActiveContract(), previewer->CollectMockFields());
  AppendContractCallbacksToLua(lua, out, previewer->CollectMockCallbacks());
  out.set("refs", previewer->ActiveContract().refs);
  out.set("slots", previewer->ActiveContract().slots);
  return out;
}

bool SetUiMockParamFromLua(LuaBindingContext& ctx, const std::string& name, const sol::object& value) {
  auto* previewer = GetOrCreateUIPreviewer(ctx);
  if (previewer == nullptr) return false;
  std::string strVal;
  if (value.is<std::string>()) {
    strVal = value.as<std::string>();
  } else if (value.is<bool>()) {
    strVal = value.as<bool>() ? "true" : "false";
  } else if (value.is<double>()) {
    std::ostringstream oss;
    oss << value.as<double>();
    strVal = oss.str();
  } else {
    return false;
  }
  return previewer->SetMockParam(name, strVal);
}

void BindUIPreviewContractFunctions(sol::table& dev, LuaBindingContext& ctx) {
  LuaSchemaRegistry::SetFunction(
      dev, "dev", "inspect_ui_contract",
      [&ctx](const sol::optional<std::string>& pathOrId, const sol::this_state s) -> sol::table {
        sol::state_view lua(s);
        if (pathOrId.has_value() && !pathOrId->empty()) {
          auto* reg = ctx.GetRegistry();
          auto* uiRuntime = reg != nullptr ? reg->TryGet<UIRuntime>() : nullptr;
          return InspectStaticOxmlContractToLua(lua, uiRuntime, *pathOrId);
        }
        return InspectActiveContractToLua(lua, ctx);
      });

  LuaSchemaRegistry::SetFunction(
      dev, "dev", "inspect_ui_contract_json", [&ctx](const sol::optional<std::string>& pathOrId) -> std::string {
        auto* previewer = GetOrCreateUIPreviewer(ctx);
        return previewer != nullptr ? previewer->InspectContractJson(pathOrId.value_or("")) : "{}";
      });
}

void BindUIPreviewMockFunctions(sol::table& dev, LuaBindingContext& ctx) {
  BindUIPreviewContractFunctions(dev, ctx);

  LuaSchemaRegistry::SetFunction(dev, "dev", "set_ui_mock_field",
                                 [&ctx](const std::string& path, const sol::object& value) -> bool {
                                   auto* previewer = GetOrCreateUIPreviewer(ctx);
                                   return previewer != nullptr && previewer->SetMockFieldObject(path, value);
                                 });

  LuaSchemaRegistry::SetFunction(dev, "dev", "resize_ui_mock_array",
                                 [&ctx](const std::string& path, const int newLen) -> bool {
                                   auto* previewer = GetOrCreateUIPreviewer(ctx);
                                   return previewer != nullptr && previewer->ResizeMockArray(path, newLen);
                                 });

  LuaSchemaRegistry::SetFunction(dev, "dev", "set_ui_param",
                                 [&ctx](const std::string& name, const sol::object& value) -> bool {
                                   return SetUiMockParamFromLua(ctx, name, value);
                                 });

  LuaSchemaRegistry::SetFunction(dev, "dev", "load_ui_mock", [&ctx](const std::string& path) -> bool {
    auto* previewer = GetOrCreateUIPreviewer(ctx);
    return previewer != nullptr && previewer->LoadMockScript(path);
  });

  LuaSchemaRegistry::SetFunction(
      dev, "dev", "save_ui_mock",
      [&ctx](const sol::optional<std::string>& path, const sol::optional<bool>& force) -> bool {
        auto* previewer = GetOrCreateUIPreviewer(ctx);
        return previewer != nullptr && previewer->SaveMockSidecar(path.value_or(""), force.value_or(false));
      });

  LuaSchemaRegistry::SetFunction(dev, "dev", "export_ui_mock_lua", [&ctx]() -> std::string {
    auto* previewer = GetOrCreateUIPreviewer(ctx);
    return previewer != nullptr ? previewer->ExportMockLuaScript() : "";
  });

  LuaSchemaRegistry::SetFunction(dev, "dev", "seed_ui_mock", [&ctx](const sol::optional<std::string>& path) -> bool {
    auto* previewer = GetOrCreateUIPreviewer(ctx);
    if (previewer == nullptr) return false;
    return path.has_value() ? previewer->SeedSingleContractField(*path) : previewer->SeedMissingContractFields();
  });
}

void BindUIPreviewViewportFunctions(sol::table& dev, LuaBindingContext& ctx) {
  LuaSchemaRegistry::SetFunction(dev, "dev", "set_ui_viewport", [&ctx](const int width, const int height) -> bool {
    auto* previewer = GetOrCreateUIPreviewer(ctx);
    if (previewer == nullptr) return false;
    previewer->SetSimulatedViewport(width, height);
    return true;
  });

  LuaSchemaRegistry::SetFunction(dev, "dev", "get_ui_viewport_json", [&ctx]() -> std::string {
    auto* previewer = GetOrCreateUIPreviewer(ctx);
    return previewer != nullptr ? previewer->ViewportInfoJson() : "{}";
  });

  LuaSchemaRegistry::SetFunction(dev, "dev", "set_ui_safe_area_guides", [&ctx](const bool enabled) -> bool {
    auto* previewer = GetOrCreateUIPreviewer(ctx);
    if (previewer == nullptr) return false;
    previewer->SetShowSafeAreaGuides(enabled);
    return true;
  });

  LuaSchemaRegistry::SetFunction(dev, "dev", "set_ui_integer_zoom", [&ctx](const bool enabled) -> bool {
    auto* previewer = GetOrCreateUIPreviewer(ctx);
    if (previewer == nullptr) return false;
    previewer->SetIntegerZoomSimulation(enabled);
    return true;
  });
}

void BindUIPreviewPresetFunctions(sol::table& dev, LuaBindingContext& ctx) {
  LuaSchemaRegistry::SetFunction(dev, "dev", "list_ui_presets_json", [&ctx]() -> std::string {
    auto* previewer = GetOrCreateUIPreviewer(ctx);
    return previewer != nullptr ? previewer->ListPresetsJson() : "{}";
  });

  LuaSchemaRegistry::SetFunction(dev, "dev", "select_ui_preset", [&ctx](const std::string& name) -> bool {
    auto* previewer = GetOrCreateUIPreviewer(ctx);
    return previewer != nullptr && previewer->SelectMockPreset(name);
  });

  LuaSchemaRegistry::SetFunction(
      dev, "dev", "save_ui_preset",
      [&ctx](const std::string& name, const sol::optional<bool>& setDefault, const sol::optional<bool>& force) -> bool {
        auto* previewer = GetOrCreateUIPreviewer(ctx);
        return previewer != nullptr &&
               previewer->SaveMockPreset(name, setDefault.value_or(false), force.value_or(false));
      });

  LuaSchemaRegistry::SetFunction(
      dev, "dev", "delete_ui_preset", [&ctx](const std::string& name, const sol::optional<bool>& force) -> bool {
        auto* previewer = GetOrCreateUIPreviewer(ctx);
        return previewer != nullptr && previewer->DeleteMockPreset(name, force.value_or(false));
      });

  LuaSchemaRegistry::SetFunction(dev, "dev", "apply_ui_stress_preset", [&ctx](const std::string& kind) -> bool {
    auto* previewer = GetOrCreateUIPreviewer(ctx);
    return previewer != nullptr && previewer->ApplyStressPreset(kind);
  });

  LuaSchemaRegistry::SetFunction(dev, "dev", "run_ui_matrix_json",
                                 [&ctx](const std::string& outDir, const sol::optional<std::string>& resolutionsCsv,
                                        const sol::optional<std::string>& presetsCsv) -> std::string {
                                   auto* previewer = GetOrCreateUIPreviewer(ctx);
                                   if (previewer == nullptr) return "{}";
                                   return previewer->RunPreviewMatrixJson(outDir, resolutionsCsv.value_or(""),
                                                                          presetsCsv.value_or(""));
                                 });
}

void BindUIPreviewFunctions(sol::table& dev, LuaBindingContext& ctx) {
  BindUIPreviewMountFunctions(dev, ctx);
  BindUIPreviewAuditFunctions(dev, ctx);
  BindUIPreviewMockFunctions(dev, ctx);
  BindUIPreviewViewportFunctions(dev, ctx);
  BindUIPreviewPresetFunctions(dev, ctx);
}

constexpr int kDefaultPreviewFrames = 30;
constexpr int kMaxPreviewFrames = 36000;
constexpr float kDefaultPreviewDt = 1.0F / 60.0F;
constexpr float kMinPreviewDt = 1e-4F;
constexpr float kDefaultPreviewCenterX = 640.0F;
constexpr float kDefaultPreviewCenterY = 360.0F;
constexpr std::uint32_t kPreviewWorldBlocks = 64U;
constexpr std::uint32_t kPreviewWorldHeightBlocks = 16U;
constexpr std::size_t kPreviewQueueCapacity = 1024U;

struct ParticlePreviewOptions {
  std::string outputPath{};
  octarine::particles::AttractorDesc attractor{};
  SDL_FColor tint{1.0F, 1.0F, 1.0F, 1.0F};
  std::optional<std::uint32_t> seed{};
  std::optional<float> budgetScale{};
  float x = kDefaultPreviewCenterX;
  float y = kDefaultPreviewCenterY;
  float dt = kDefaultPreviewDt;
  float radiusOverride = -1.0F;
  float intensity = 1.0F;
  float scale = 1.0F;
  float speedScale = 1.0F;
  float dirRad = 0.0F;
  int frames = kDefaultPreviewFrames;
  std::optional<std::uint8_t> qualityTier{};
  std::optional<bool> reducedFlash{};
  std::optional<std::uint8_t> layerMask{};
  bool hasAttractor = false;
};

struct ParticlePreviewResult {
  std::string outputPath{};
  std::string error{};
  std::uint32_t peakActive = 0U;
  std::uint32_t batches = 0U;
  std::uint32_t vertices = 0U;
  int framesStepped = 0;
  bool ok = false;
};

[[nodiscard]] AssetManager* TryGetPreviewAssets(Registry& reg) noexcept {
  if (auto* assets = reg.TryGet<AssetManager>()) {
    return assets;
  }
  if (const auto* ectx = reg.TryGet<EngineContext>()) {
    return ectx->assets;
  }
  return nullptr;
}

[[nodiscard]] MaterialRegistry* TryGetPreviewMaterials(Registry& reg) noexcept {
  if (auto* materials = reg.TryGet<MaterialRegistry>()) {
    return materials;
  }
  if (const auto* ectx = reg.TryGet<EngineContext>()) {
    return ectx->materials;
  }
  return nullptr;
}

void ResolveDefaultPreviewCenter(const Registry& reg, float& outX, float& outY) noexcept {
  outX = kDefaultPreviewCenterX;
  outY = kDefaultPreviewCenterY;
  if (const auto* cam = reg.TryGet<CameraComponent>()) {
    if (cam->viewport.w > 0.0F && cam->viewport.h > 0.0F) {
      outX = cam->viewport.x + (cam->viewport.w * 0.5F);
      outY = cam->viewport.y + (cam->viewport.h * 0.5F);
      return;
    }
  }
  if (const auto* cfg = reg.TryGet<GameConfig>()) {
    if (cfg->windowWidth > 0 && cfg->windowHeight > 0) {
      outX = static_cast<float>(cfg->windowWidth) * 0.5F;
      outY = static_cast<float>(cfg->windowHeight) * 0.5F;
    }
  }
}

[[nodiscard]] octarine::particles::EffectId ResolvePreviewEffectId(const octarine::particles::ParticleWorld& world,
                                                                   const sol::object& nameOrId) noexcept {
  if (nameOrId.get_type() == sol::type::string) {
    return world.Effects().FindEffect(nameOrId.as<std::string_view>());
  }
  if (nameOrId.get_type() == sol::type::number) {
    const double v = nameOrId.as<double>();
    if (std::isfinite(v) && v >= 1.0 && v <= static_cast<double>(std::numeric_limits<std::uint32_t>::max())) {
      return octarine::particles::EffectId{static_cast<std::uint32_t>(v)};
    }
  }
  return octarine::particles::EffectId{};
}

[[nodiscard]] SDL_FColor ParsePreviewTint(const sol::object& obj, const SDL_FColor fallback) noexcept {
  if (obj.is<octarine::Color>()) {
    const auto c = obj.as<octarine::Color>();
    constexpr float kInv255 = 1.0F / 255.0F;
    return SDL_FColor{static_cast<float>(c.r) * kInv255, static_cast<float>(c.g) * kInv255,
                      static_cast<float>(c.b) * kInv255, static_cast<float>(c.a) * kInv255};
  }
  if (obj.get_type() != sol::type::table) {
    return fallback;
  }
  const sol::table t = obj.as<sol::table>();
  const bool isArray = t[1].valid() && t[2].valid() && t[3].valid();
  float r = isArray ? t[1].get_or(fallback.r) : t["r"].get_or(fallback.r);
  float g = isArray ? t[2].get_or(fallback.g) : t["g"].get_or(fallback.g);
  float b = isArray ? t[3].get_or(fallback.b) : t["b"].get_or(fallback.b);
  float a = isArray ? t[4].get_or(1.0F) : t["a"].get_or(1.0F);
  if (r > 1.0F || g > 1.0F || b > 1.0F || a > 1.0F) {
    constexpr float kInv255 = 1.0F / 255.0F;
    r *= kInv255;
    g *= kInv255;
    b *= kInv255;
    a *= kInv255;
  }
  return SDL_FColor{std::clamp(r, 0.0F, 1.0F), std::clamp(g, 0.0F, 1.0F), std::clamp(b, 0.0F, 1.0F),
                    std::clamp(a, 0.0F, 1.0F)};
}

[[nodiscard]] float ParsePreviewDir(const sol::object& obj, const float fallback) noexcept {
  if (obj.get_type() == sol::type::number) {
    const float v = obj.as<float>();
    return std::isfinite(v) ? v : fallback;
  }
  if (obj.get_type() == sol::type::table) {
    const sol::table t = obj.as<sol::table>();
    const float dx = t["x"].valid() ? t["x"].get_or(0.0F) : t[1].get_or(0.0F);
    const float dy = t["y"].valid() ? t["y"].get_or(0.0F) : t[2].get_or(0.0F);
    if (std::isfinite(dx) && std::isfinite(dy) && (dx != 0.0F || dy != 0.0F)) {
      return std::atan2(dy, dx);
    }
  }
  return fallback;
}

[[nodiscard]] float SanitizePreviewFloat(const float v, const float fallback) noexcept {
  return std::isfinite(v) ? v : fallback;
}

[[nodiscard]] octarine::particles::AttractorDesc ParsePreviewAttractor(const sol::table& tbl, const float defaultX,
                                                                       const float defaultY) {
  octarine::particles::AttractorDesc desc{};
  desc.x = SanitizePreviewFloat(tbl["x"].get_or(defaultX), defaultX);
  desc.y = SanitizePreviewFloat(tbl["y"].get_or(defaultY), defaultY);
  desc.strength = SanitizePreviewFloat(tbl["strength"].get_or(200.0F), 200.0F);
  desc.radius = SanitizePreviewFloat(tbl["radius"].get_or(200.0F), 200.0F);
  desc.tangentStrength = SanitizePreviewFloat(tbl["tangent_strength"].get_or(0.0F), 0.0F);
  desc.killRadius = std::max(0.0F, SanitizePreviewFloat(tbl["kill_radius"].get_or(0.0F), 0.0F));
  desc.channelMask = tbl["channel_mask"].get_or(0xFFFFFFFFU);
  desc.enabled = tbl["enabled"].get_or(true);
  return desc;
}

void ParsePreviewBurstOpts(const sol::table& burstTbl, ParticlePreviewOptions& out) {
  if (const sol::optional<float> rad = burstTbl["radius"]; rad.has_value() && std::isfinite(*rad)) {
    out.radiusOverride = *rad;
  } else if (const sol::optional<float> radOv = burstTbl["radius_override"];
             radOv.has_value() && std::isfinite(*radOv)) {
    out.radiusOverride = *radOv;
  }
  out.intensity = std::max(0.0F, SanitizePreviewFloat(burstTbl["intensity"].get_or(out.intensity), out.intensity));
  out.scale = std::max(0.01F, SanitizePreviewFloat(burstTbl["scale"].get_or(out.scale), out.scale));
  out.speedScale = std::max(0.0F, SanitizePreviewFloat(burstTbl["speed_scale"].get_or(out.speedScale), out.speedScale));

  if (const sol::object dirObj = burstTbl.get<sol::object>("dir");
      dirObj.valid() && dirObj.get_type() != sol::type::lua_nil) {
    out.dirRad = ParsePreviewDir(dirObj, out.dirRad);
  } else if (const sol::optional<float> ang = burstTbl["angle"]; ang.has_value() && std::isfinite(*ang)) {
    out.dirRad = *ang;
  }
  if (const sol::object tintObj = burstTbl.get<sol::object>("tint");
      tintObj.valid() && tintObj.get_type() != sol::type::lua_nil) {
    out.tint = ParsePreviewTint(tintObj, out.tint);
  }
  if (const auto mask = octarine::lua_safe::ReadOptIntegral<int>(burstTbl, "layer_mask"); mask.has_value()) {
    out.layerMask = static_cast<std::uint8_t>(std::clamp(*mask, 0, 255));
  }
  if (const sol::optional<sol::table> attrTbl = burstTbl["attractor"]; attrTbl.has_value()) {
    out.attractor = ParsePreviewAttractor(*attrTbl, out.x, out.y);
    out.hasAttractor = true;
  }
}

void ParsePreviewTimingAndPolicies(const sol::table& opts, ParticlePreviewOptions& out) {
  if (const sol::optional<float> dtOpt = opts["dt"]; dtOpt.has_value() && std::isfinite(*dtOpt) && *dtOpt > 0.0F) {
    out.dt = std::max(kMinPreviewDt, *dtOpt);
  }
  if (const auto framesOpt = octarine::lua_safe::ReadOptIntegral<int>(opts, "frames"); framesOpt.has_value()) {
    out.frames = std::clamp(*framesOpt, 0, kMaxPreviewFrames);
  } else if (const sol::optional<float> durOpt = opts["duration"];
             durOpt.has_value() && std::isfinite(*durOpt) && *durOpt >= 0.0F) {
    const double rawFrames = static_cast<double>(*durOpt) / static_cast<double>(out.dt);
    const double clampedFrames = std::clamp(rawFrames, 0.0, static_cast<double>(kMaxPreviewFrames));
    out.frames = static_cast<int>(std::lround(clampedFrames));
  }
  if (const sol::optional<double> seedOpt = opts["seed"];
      seedOpt.has_value() && std::isfinite(*seedOpt) && *seedOpt >= 0.0) {
    const double clamped = std::min(*seedOpt, static_cast<double>(std::numeric_limits<std::uint32_t>::max()));
    out.seed = static_cast<std::uint32_t>(clamped);
  }
  if (const sol::optional<bool> rfOpt = opts["reduced_flash"]; rfOpt.has_value()) {
    out.reducedFlash = *rfOpt;
  }
  if (const auto qtOpt = octarine::lua_safe::ReadOptIntegral<int>(opts, "quality_tier"); qtOpt.has_value()) {
    out.qualityTier = static_cast<std::uint8_t>(std::clamp(*qtOpt, 0, 3));
  }
  if (const sol::optional<float> bsOpt = opts["budget_scale"]; bsOpt.has_value() && std::isfinite(*bsOpt)) {
    out.budgetScale = *bsOpt;
  }
}

[[nodiscard]] ParticlePreviewOptions ParseParticlePreviewOptions(const Registry& reg,
                                                                 const sol::optional<sol::table>& optsOpt) {
  ParticlePreviewOptions out{};
  ResolveDefaultPreviewCenter(reg, out.x, out.y);
  if (!optsOpt.has_value()) {
    return out;
  }
  const sol::table& opts = *optsOpt;
  out.x = SanitizePreviewFloat(opts["x"].get_or(out.x), out.x);
  out.y = SanitizePreviewFloat(opts["y"].get_or(out.y), out.y);
  out.outputPath = opts["output_path"].get_or(std::string{});
  ParsePreviewTimingAndPolicies(opts, out);
  if (const sol::optional<sol::table> burstTbl = opts["burst_opts"]; burstTbl.has_value()) {
    ParsePreviewBurstOpts(*burstTbl, out);
  }
  return out;
}

void ApplyPreviewEffectOverrides(octarine::particles::ParticleEffectDef& def, const ParticlePreviewOptions& opts) {
  for (std::uint32_t i = 0U; i < def.layerCount; ++i) {
    auto& layer = def.layers[i];
    if (opts.layerMask.has_value() && (((*opts.layerMask >> i) & 1U) == 0U)) {
      layer.enabled = false;
    }
    if (opts.speedScale != 1.0F) {
      layer.speed.min *= opts.speedScale;
      layer.speed.max *= opts.speedScale;
    }
  }
}

[[nodiscard]] bool CapturePreviewQueueToFile(SDL_Renderer* sdlRenderer, Registry& reg, RenderQueue& queue,
                                             const std::string& outputPath, std::string& outError) {
  int width = static_cast<int>(kDefaultPreviewCenterX * 2.0F);
  int height = static_cast<int>(kDefaultPreviewCenterY * 2.0F);
  if (const auto* cfg = reg.TryGet<GameConfig>()) {
    if (cfg->windowWidth > 0 && cfg->windowHeight > 0) {
      width = cfg->windowWidth;
      height = cfg->windowHeight;
    }
  }

  std::error_code ec;
  const std::filesystem::path targetPath = octarine::Utf8Path(outputPath);
  if (targetPath.has_parent_path()) {
    std::filesystem::create_directories(targetPath.parent_path(), ec);
  }

  SDL_Texture* prevTarget = SDL_GetRenderTarget(sdlRenderer);
  float prevScaleX = 1.0F;
  float prevScaleY = 1.0F;
  SDL_GetRenderScale(sdlRenderer, &prevScaleX, &prevScaleY);

  Renderer previewRenderer;
  previewRenderer.SetMaterialRegistry(TryGetPreviewMaterials(reg));
  const bool sceneCreated = previewRenderer.CreateScene(sdlRenderer, width, height);
  bool saved = false;
  if (sceneCreated) {
    previewRenderer.BeginScene(sdlRenderer);
    queue.Sort();
    previewRenderer.DrawQueue(queue, sdlRenderer);
    saved = previewRenderer.CaptureScene(sdlRenderer, outputPath);
    previewRenderer.DestroyScene();
  } else {
    outError = "failed to allocate preview render target";
  }

  SDL_SetRenderTarget(sdlRenderer, prevTarget);
  SDL_SetRenderScale(sdlRenderer, prevScaleX, prevScaleY);
  if (sceneCreated && !saved) {
    outError = "failed to capture preview image";
  }
  return saved;
}

[[nodiscard]] bool HasPreviewPathTraversal(const std::filesystem::path& p) {
  return std::ranges::any_of(p, [](const std::filesystem::path& part) { return part == ".."; });
}

[[nodiscard]] std::string ResolvePreviewSandboxRoot(LuaBindingContext& ctx, Registry& reg) {
  if (const auto* assets = TryGetPreviewAssets(reg); assets != nullptr && !assets->GetBasePath().empty()) {
    return assets->GetBasePath();
  }
  if (const auto* cfg = reg.TryGet<GameConfig>();
      cfg != nullptr && cfg->HasLoadedConfig() && !cfg->GetAssetPath().empty()) {
    return cfg->GetAssetPath();
  }
  if (const std::string proj = ctx.GetProjectPath(); !proj.empty()) {
    return proj;
  }
  return ctx.GetSaveDataPath();
}

[[nodiscard]] std::string ResolveSafePreviewOutputPath(LuaBindingContext& ctx, Registry& reg,
                                                       const std::string& rawOutputPath, std::string& outError) {
  if (rawOutputPath.find('\0') != std::string::npos) {
    outError = "invalid output_path";
    return {};
  }
  const std::filesystem::path inputPath = octarine::Utf8Path(rawOutputPath);
  const std::string root = ResolvePreviewSandboxRoot(ctx, reg);
  if (root.empty()) {
    if (inputPath.is_absolute() || inputPath.has_root_path() || inputPath.has_root_name() ||
        HasPreviewPathTraversal(inputPath)) {
      outError = "output_path rejected: absolute or traversal path outside sandbox";
      return {};
    }
    return octarine::PathToUtf8(inputPath.lexically_normal());
  }
  if (inputPath.is_absolute()) {
    const std::filesystem::path normRoot = octarine::Utf8Path(root).lexically_normal();
    const std::filesystem::path normTarget = inputPath.lexically_normal();
    const std::filesystem::path rel = normTarget.lexically_relative(normRoot);
    if (rel.empty() || HasPreviewPathTraversal(rel)) {
      outError = "output_path rejected: path escapes project sandbox";
      return {};
    }
    return octarine::PathToUtf8(normTarget);
  }
  const std::string resolved = file_sandbox::Resolve(root, rawOutputPath);
  if (resolved.empty()) {
    outError = "output_path rejected: path traversal outside sandbox";
  }
  return resolved;
}

struct ScopedPreviewMaterials {
  MaterialRegistry* registry = nullptr;
  std::vector<MaterialRegistry::MaterialId> created{};

  ScopedPreviewMaterials() = default;
  ScopedPreviewMaterials(const ScopedPreviewMaterials&) = delete;
  ScopedPreviewMaterials& operator=(const ScopedPreviewMaterials&) = delete;
  ScopedPreviewMaterials(ScopedPreviewMaterials&&) = delete;
  ScopedPreviewMaterials& operator=(ScopedPreviewMaterials&&) = delete;

  ~ScopedPreviewMaterials() {
    if (registry == nullptr) {
      return;
    }
    for (const auto id : created) {
      static_cast<void>(registry->DestroyMaterial(id));
    }
  }
};

void ResolvePreviewLayerMaterials(octarine::particles::ParticleEffectDef& def,
                                  const octarine::particles::EffectAuthoringData* auth, MaterialRegistry* materials,
                                  ScopedPreviewMaterials& tempMaterials) {
  if (materials == nullptr) {
    return;
  }
  tempMaterials.registry = materials;
  for (std::uint32_t i = 0U; i < def.layerCount; ++i) {
    auto& layer = def.layers[i];
    // Preserve already-valid live MaterialId (and its configured uniforms) without allocating a slot.
    if (layer.materialId != 0U && materials->IsValidMaterial(layer.materialId)) {
      continue;
    }
    layer.materialId = 0U;
    if (auth == nullptr || i >= auth->layers.size() || auth->layers[i].materialName.empty()) {
      continue;
    }
    const auto shader = materials->FindShader(auth->layers[i].materialName);
    if (shader == 0U) {
      continue;
    }
    const MaterialRegistry::MaterialId tmpId = materials->CreateMaterial(shader);
    if (tmpId != 0U) {
      layer.materialId = tmpId;
      tempMaterials.created.push_back(tmpId);
    }
  }
}

[[nodiscard]] octarine::particles::EffectId SeedPreviewWorld(octarine::particles::ParticleWorld& previewWorld,
                                                             const octarine::particles::ParticleWorld& liveWorld,
                                                             const octarine::particles::EffectId srcId,
                                                             const octarine::particles::ParticleEffectDef& srcDef,
                                                             const ParticlePreviewOptions& opts, Registry& reg,
                                                             ScopedPreviewMaterials& tempMaterials) {
  previewWorld.SetReducedFlash(opts.reducedFlash.value_or(liveWorld.ReducedFlash()));
  previewWorld.SetQualityTier(opts.qualityTier.value_or(liveWorld.QualityTier()));
  previewWorld.SetBudgetScale(opts.budgetScale.value_or(liveWorld.BudgetScale()));
  previewWorld.SetSeed(opts.seed.value_or(liveWorld.RngState()));

  octarine::particles::ParticleEffectDef copiedDef = srcDef;
  for (std::uint32_t i = 0U; i < copiedDef.layerCount; ++i) {
    copiedDef.layers[i].textureSlot = 0U;
  }

  const auto* srcAuth = liveWorld.Effects().GetAuthoring(srcId);
  const octarine::particles::EffectId previewId =
      (srcAuth != nullptr) ? previewWorld.Effects().UpsertEffect(srcAuth->name, copiedDef, *srcAuth)
                           : previewWorld.Effects().UpsertEffect("preview_effect", copiedDef);

  previewWorld.RefreshTextures(TryGetPreviewAssets(reg));

  if (auto* mutableDef = previewWorld.Effects().GetEffectMutable(previewId)) {
    ResolvePreviewLayerMaterials(*mutableDef, srcAuth, TryGetPreviewMaterials(reg), tempMaterials);
    ApplyPreviewEffectOverrides(*mutableDef, opts);
  }
  return previewId;
}

void RenderAndCountPreviewBatches(octarine::particles::ParticleWorld& previewWorld, Registry& reg,
                                  RenderQueue& previewQueue, ParticlePreviewResult& result) {
  const MaterialRegistry* materials = TryGetPreviewMaterials(reg);
  const bool rendererIsGpu = (materials != nullptr) && materials->IsGpuSupported();
  octarine::particles::RenderParticleWorld(previewWorld, reg, previewQueue, rendererIsGpu);

  std::uint32_t batches = 0U;
  std::uint32_t vertices = 0U;
  for (const RenderKey& key : previewQueue) {
    if (key.type == PARTICLE_BATCH) {
      ++batches;
      vertices += static_cast<std::uint32_t>(std::max(0, key.payload.particleBatch.vertexCount));
    }
  }
  result.batches = batches;
  result.vertices = vertices;
}

void MaybeCapturePreviewImage(LuaBindingContext& ctx, Registry& reg, RenderQueue& previewQueue,
                              const std::string& outputPath, ParticlePreviewResult& result) {
  if (outputPath.empty()) {
    return;
  }
  const std::string safeOutputPath = ResolveSafePreviewOutputPath(ctx, reg, outputPath, result.error);
  if (safeOutputPath.empty()) {
    result.ok = false;
    return;
  }
  SDL_Renderer* sdlRenderer = ctx.GetRenderer();
  if (sdlRenderer == nullptr) {
    return;
  }
  if (CapturePreviewQueueToFile(sdlRenderer, reg, previewQueue, safeOutputPath, result.error)) {
    result.outputPath = safeOutputPath;
  } else {
    result.ok = false;
  }
}

[[nodiscard]] ParticlePreviewResult ExecuteParticlePreview(LuaBindingContext& ctx, const sol::object& nameOrId,
                                                           const sol::optional<sol::table>& optsOpt) {
  ParticlePreviewResult result{};
  Registry* reg = ctx.GetRegistry();
  if (reg == nullptr) {
    result.error = "registry unavailable";
    return result;
  }
  const auto* liveWorld = reg->TryGet<octarine::particles::ParticleWorld>();
  if (liveWorld == nullptr) {
    result.error = "particle world unavailable";
    return result;
  }
  const octarine::particles::EffectId srcId = ResolvePreviewEffectId(*liveWorld, nameOrId);
  const octarine::particles::ParticleEffectDef* srcDef = liveWorld->Effects().GetEffect(srcId);
  if (srcDef == nullptr) {
    result.error = "particle effect not found";
    return result;
  }

  const ParticlePreviewOptions opts = ParseParticlePreviewOptions(*reg, optsOpt);
  octarine::particles::ParticleWorld previewWorld(kPreviewWorldBlocks, kPreviewWorldHeightBlocks);
  ScopedPreviewMaterials tempMaterials{};
  const octarine::particles::EffectId previewId =
      SeedPreviewWorld(previewWorld, *liveWorld, srcId, *srcDef, opts, *reg, tempMaterials);

  octarine::particles::SpawnParams sp{};
  sp.x = opts.x;
  sp.y = opts.y;
  sp.rotation = opts.dirRad;
  sp.scale = opts.scale;
  sp.intensity = opts.intensity;
  sp.radiusOverride = opts.radiusOverride;
  sp.tint = opts.tint;
  sp.autoBurst = true;
  sp.studioPreview = true;
  const octarine::particles::ParticleHandle handle = previewWorld.Spawn(previewId, sp);
  if (opts.hasAttractor) {
    const octarine::particles::AttractorHandle attr = previewWorld.AddAttractor(opts.attractor);
    previewWorld.SetAttractor(handle, attr);
  }

  std::uint32_t peakActive = previewWorld.ActiveParticleCount();
  for (int frame = 0; frame < opts.frames; ++frame) {
    octarine::particles::StepWithClocks(previewWorld, opts.dt, opts.dt, nullptr);
    peakActive = std::max(peakActive, previewWorld.ActiveParticleCount());
  }

  RenderQueue previewQueue(kPreviewQueueCapacity);
  RenderAndCountPreviewBatches(previewWorld, *reg, previewQueue, result);

  result.framesStepped = opts.frames;
  result.peakActive = peakActive;
  result.ok = true;
  MaybeCapturePreviewImage(ctx, *reg, previewQueue, opts.outputPath, result);
  return result;
}

[[nodiscard]] sol::table MakeParticlePreviewResultTable(sol::state_view lua, const ParticlePreviewResult& res) {
  sol::table tbl = lua.create_table();
  tbl.set("ok", res.ok);
  tbl.set("frames_stepped", res.framesStepped);
  tbl.set("peak_active", res.peakActive);
  tbl.set("batches", res.batches);
  tbl.set("vertices", res.vertices);
  tbl.set("output_path", res.outputPath);
  tbl.set("error", res.error);
  return tbl;
}

void BindParticlePreviewFunctions(sol::table& dev, LuaBindingContext& ctx) {
  LuaSchemaRegistry::SetFunction(dev, "dev", "preview_particle",
                                 [&ctx](const sol::object& nameOrId, const sol::optional<sol::table>& opts,
                                        const sol::this_state s) -> sol::table {
                                   return MakeParticlePreviewResultTable(sol::state_view(s),
                                                                         ExecuteParticlePreview(ctx, nameOrId, opts));
                                 });
}
#endif

}  // namespace

void LuaModuleBinding<DevModule>::install(sol::state& lua, LuaBindingContext& ctx) {
  sol::table dev = lua.create_named_table("dev");
  BindPanelFunctions(dev, ctx);
  BindActionAndToggleFunctions(dev, ctx);
  BindWatchFunctions(dev, ctx);
  BindEntitySelectionFunctions(dev, ctx);
#ifndef OCTARINE_SHIPPED
  BindUIPreviewFunctions(dev, ctx);
  BindParticlePreviewFunctions(dev, ctx);
#endif
}
