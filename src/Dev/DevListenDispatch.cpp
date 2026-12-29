#include "Dev/DevListenDispatch.h"

#ifndef OCTARINE_SHIPPED

#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sol/sol.hpp>
#include <sstream>
#include <string>
#include <vector>

#include "AssetManager/AssetManager.h"
#include "ECS/Registry.h"
#include "ECS/StateInspector.h"
#include "Engine/SceneLoader.h"
#include "Game/EngineContext.h"
#include "Game/Game.h"
#include "General/FileSandbox.h"
#include "General/Logger.h"
#include "General/Utf8Path.h"
#include "Lua/HotReload/ScriptHotReload.h"

namespace octarine::dev {
namespace {

// reply convention for the mutating ops: byte[0] = 1 ok / 0 error, remainder = utf8 message.
std::string OkReply(const std::string& message = {}) { return std::string(1, '\1') + message; }
std::string ErrReply(const std::string& message) { return std::string(1, '\0') + message; }

// Parses a push body: u32 LE path_len | path[path_len] | bytes[rest]. Returns false on truncation.
bool ParsePushBody(const std::vector<char>& body, std::string& path, const char*& bytes, std::size_t& bytes_len) {
  if (body.size() < sizeof(std::uint32_t)) return false;
  std::uint32_t path_len = 0;
  std::memcpy(&path_len, body.data(), sizeof(path_len));
  const std::size_t header = sizeof(path_len) + static_cast<std::size_t>(path_len);
  if (header > body.size()) return false;
  path.assign(body.data() + sizeof(path_len), path_len);
  bytes = body.data() + header;
  bytes_len = body.size() - header;
  return true;
}

// Writes `bytes` to <project-root>/<relPath>, creating parent dirs. Resolves the root off the
// AssetManager base path (the project dir passed on the command line). Returns the absolute path
// written, or empty on failure.
std::string WriteProjectFile(Registry& registry, const std::string& relPath, const char* bytes, std::size_t len) {
  const auto* assets = registry.TryGet<AssetManager>();
  if (assets == nullptr || assets->GetBasePath().empty()) {
    Logger::Error("DevListenServer: no project base path configured for write");
    return {};
  }
  std::string abs = file_sandbox::Resolve(assets->GetBasePath(), relPath);
  if (abs.empty()) {
    Logger::Error("DevListenServer: rejected out-of-sandbox path: " + relPath);
    return {};
  }
  const std::filesystem::path absPath = octarine::Utf8Path(abs);
  std::error_code ec;
  if (absPath.has_parent_path()) {
    std::filesystem::create_directories(absPath.parent_path(), ec);
    if (ec) {
      Logger::Error("DevListenServer: failed to create parent directory: " + abs);
      return {};
    }
  }
  std::ofstream out(absPath, std::ios::binary | std::ios::trunc);
  if (!out) {
    Logger::Error("DevListenServer: failed to open for write: " + abs);
    return {};
  }
  if (len > 0) out.write(bytes, static_cast<std::streamsize>(len));
  if (!out) {
    Logger::Error("DevListenServer: write failed: " + abs);
    return {};
  }
  return abs;
}

// Renders the first return value of an eval as text for the reply. Primitive types only; nil /
// tables / userdata / functions render empty (callers that need richer output can
// `return tostring(x)` in the snippet itself). The ok byte already signals success, so empty is
// fine. Uses is<T>() rather than the sol::type enum on purpose: `nil` is a macro on some platforms
// (Objective-C on macOS), so `sol::type::nil` fails to compile there.
std::string StringifyLuaResult(const sol::protected_function_result& r) {
  if (r.return_count() < 1) return {};
  const sol::object first = r.get<sol::object>(0);
  if (first.is<std::string>()) return first.as<std::string>();
  if (first.is<bool>()) return first.as<bool>() ? "true" : "false";
  if (first.is<double>()) return std::to_string(first.as<double>());
  return {};
}

void HandleEvalLua(sol::state& lua, const std::vector<char>& body, std::string& reply_body) {
  const std::string src(body.data(), body.size());
  const sol::protected_function_result r = lua.safe_script(src, sol::script_pass_on_error);
  if (r.valid()) {
    reply_body = OkReply(StringifyLuaResult(r));
  } else {
    const sol::error err = r;
    reply_body = ErrReply(err.what());
  }
}

void HandleReloadScene(Registry& registry, std::string& reply_body) {
  auto* loader = registry.TryGet<SceneLoader*>();
  if (loader == nullptr || *loader == nullptr) {
    reply_body = ErrReply("no scene loader");
    return;
  }
  (*loader)->ReloadScene();
  reply_body = OkReply();
}

void HandlePushScript(Registry& registry, sol::state& lua, const std::vector<char>& body, std::string& reply_body) {
  std::string path;
  const char* bytes = nullptr;
  std::size_t len = 0;
  if (!ParsePushBody(body, path, bytes, len)) {
    reply_body = ErrReply("malformed push body");
    return;
  }
  const std::string abs = WriteProjectFile(registry, path, bytes, len);
  if (abs.empty()) {
    reply_body = ErrReply("write failed: " + path);
    return;
  }
  // Force a reload so the new source is live this frame rather than waiting on the mtime poll.
  if (auto* hot = registry.TryGet<ScriptHotReload>()) {
    hot->ForceReloadAll(registry, lua);
  }
  if (auto* moduleTracker = registry.TryGet<octarine::LuaScriptHotReloadTracker>()) {
    moduleTracker->NotifyFileChanged(sol::state_view(lua.lua_state()), abs);
  }
  reply_body = OkReply(path);
}

void HandlePushAsset(Registry& registry, const std::vector<char>& body, std::string& reply_body) {
  std::string path;
  const char* bytes = nullptr;
  std::size_t len = 0;
  if (!ParsePushBody(body, path, bytes, len)) {
    reply_body = ErrReply("malformed push body");
    return;
  }
  const std::string abs = WriteProjectFile(registry, path, bytes, len);
  if (abs.empty()) {
    reply_body = ErrReply("write failed: " + path);
    return;
  }
  auto& engine = registry.Get<EngineContext>();
  registry.Get<AssetManager>().ReloadByPath(abs, engine.sdlRenderer, engine.mixer);
  reply_body = OkReply(path);
}

constexpr std::string_view kHashPrefix = "hash:";
constexpr std::string_view kEntityPrefix = "entity:";
constexpr std::string_view kQueryPrefix = "query:";
constexpr int kDecimalRadix = 10;

void ParseStepBody(const std::vector<char>& body, uint32_t& ticks, float& dt) {
  if (body.empty()) {
    return;
  }
  if (body.size() >= sizeof(uint32_t) && (body[0] < '0' || body[0] > '9')) {
    std::memcpy(&ticks, body.data(), sizeof(ticks));
    if (body.size() >= sizeof(uint32_t) + sizeof(float)) {
      std::memcpy(&dt, body.data() + sizeof(uint32_t), sizeof(dt));
    }
    return;
  }
  const std::string str(body.data(), body.size());
  std::istringstream iss(str);
  if (!(iss >> ticks)) ticks = 1;
  if (!(iss >> dt)) dt = Game::kDefaultStepDeltaTime;
}

void HandleStep(Game* game, const std::vector<char>& body, std::string& reply_body) {
  if (game == nullptr) {
    reply_body = ErrReply("no game instance");
    return;
  }
  uint32_t ticks = 1;
  float dt = Game::kDefaultStepDeltaTime;
  ParseStepBody(body, ticks, dt);
  game->StepTicks(ticks, dt);
  reply_body = OkReply();
}

void HandlePause(Game* game, const std::vector<char>& body, std::string& reply_body) {
  if (game == nullptr) {
    reply_body = ErrReply("no game instance");
    return;
  }
  if (!body.empty()) {
    bool pause = (body[0] == '1' || body[0] == '\1' || body[0] == 't');
    game->SetPaused(pause);
  }
  reply_body = OkReply(game->IsPaused() ? "true" : "false");
}

std::string HandleInspectHash(const Registry& registry, std::string_view cmd) {
  float scale = inspect::kDefaultFloatPrecision;
  if (cmd.starts_with(kHashPrefix)) {
    const std::string scaleStr(cmd.substr(kHashPrefix.size()));
    scale = std::strtof(scaleStr.c_str(), nullptr);
    constexpr float kMaxInspectFloatPrecision = 1.0e6f;
    if (!std::isfinite(scale) || scale <= 0.0f || scale > kMaxInspectFloatPrecision) {
      scale = inspect::kDefaultFloatPrecision;
    }
  }
  const uint64_t hash = inspect::StateInspector::ComputeStateHash(registry, scale);
  return OkReply(std::to_string(hash));
}

std::string HandleInspectEntity(const Registry& registry, std::string_view cmd) {
  const std::string idStr(cmd.substr(kEntityPrefix.size()));
  const auto id = static_cast<Entity>(std::strtoull(idStr.c_str(), nullptr, kDecimalRadix));
  return OkReply(inspect::StateInspector::DumpEntity(registry, id));
}

std::string HandleInspectQuery(const Registry& registry, std::string_view cmd) {
  const std::string q(cmd.substr(kQueryPrefix.size()));
  std::vector<std::string> names;
  std::istringstream iss(q);
  std::string item;
  while (std::getline(iss, item, ',')) {
    if (!item.empty()) names.push_back(item);
  }
  return OkReply(inspect::StateInspector::QueryComponents(registry, names));
}

void HandleInspect(Game* game, Registry& registry, const std::vector<char>& body, std::string& reply_body) {
  std::string cmd(body.data(), body.size());
  while (!cmd.empty() && (cmd.back() == '\n' || cmd.back() == '\r' || cmd.back() == ' ')) {
    cmd.pop_back();
  }
  const uint64_t currentTick = (game != nullptr) ? game->CurrentTick() : 0;
  if (cmd.empty() || cmd == "summary") {
    reply_body = OkReply(inspect::StateInspector::DumpSummary(registry, currentTick));
  } else if (cmd == "entities") {
    reply_body = OkReply(inspect::StateInspector::DumpEntities(registry));
  } else if (cmd == "hash" || cmd.starts_with(kHashPrefix)) {
    reply_body = HandleInspectHash(registry, cmd);
  } else if (cmd.starts_with(kEntityPrefix)) {
    reply_body = HandleInspectEntity(registry, cmd);
  } else if (cmd.starts_with(kQueryPrefix)) {
    reply_body = HandleInspectQuery(registry, cmd);
  } else {
    reply_body = ErrReply("unknown inspect mode: " + cmd);
  }
}

void HandleCapture(Game* game, const std::vector<char>& body, std::string& reply_body) {
  if (game == nullptr) {
    reply_body = ErrReply("no game instance");
    return;
  }
  std::string path(body.data(), body.size());
  while (!path.empty() && (path.back() == '\n' || path.back() == '\r' || path.back() == ' ')) {
    path.pop_back();
  }
  if (path.empty()) {
    reply_body = ErrReply("capture requires output path");
    return;
  }
  if (game->CaptureFrameToFile(path)) {
    reply_body = OkReply(path);
  } else {
    reply_body = ErrReply("capture failed for: " + path);
  }
}

}  // namespace

CommandHandler MakeEngineCommandHandler(Registry& registry, sol::state& lua, Game* game) {
  Registry* reg = &registry;
  sol::state* lua_ptr = &lua;
  Game* game_ptr = game;
  return [reg, lua_ptr, game_ptr](OpCode op, const std::vector<char>& body, std::uint32_t& reply_op,
                                  std::string& reply_body) {
    reply_op = static_cast<std::uint32_t>(op);
    switch (op) {
      case OpCode::EvalLua:
        HandleEvalLua(*lua_ptr, body, reply_body);
        return;
      case OpCode::ReloadScene:
        HandleReloadScene(*reg, reply_body);
        return;
      case OpCode::PushScript:
        HandlePushScript(*reg, *lua_ptr, body, reply_body);
        return;
      case OpCode::PushAsset:
        HandlePushAsset(*reg, body, reply_body);
        return;
      case OpCode::Step:
        HandleStep(game_ptr, body, reply_body);
        return;
      case OpCode::Pause:
        HandlePause(game_ptr, body, reply_body);
        return;
      case OpCode::Inspect:
        HandleInspect(game_ptr, *reg, body, reply_body);
        return;
      case OpCode::Capture:
        HandleCapture(game_ptr, body, reply_body);
        return;
      default:
        reply_op = kErrorReplyOp;
        reply_body.clear();
        return;
    }
  };
}

}  // namespace octarine::dev

#endif  // !OCTARINE_SHIPPED
