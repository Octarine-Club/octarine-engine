#include <SDL3/SDL_main.h>

#include <optional>
#include <string>

#include "Engine/GameModuleHooks.h"
#include "Game/EngineOptions.h"
#include "Game/Game.h"
#include "General/Logger.h"

namespace {
struct StartupCliArgs {
  std::string gamePath{};
  std::string startupMode{};
  std::string scriptsDir{};
  bool useManifest = false;
  bool headless = false;
  bool devMode = false;
  bool quitOnError = false;
  int devListenPort = 0;  // 0 = disabled; >0 = bind on that TCP port
  std::optional<RendererBackend> rendererBackendOverride{};
  Game::UiPreviewCliOptions uiPreviewOpts{};
};

bool TryParseRendererCliFlag(const std::string& currentArg, const int argc, char* argv[], int& idx,
                             std::optional<RendererBackend>& outOverride, bool& outError) {
  outError = false;
  if (currentArg != "--renderer" && !currentArg.starts_with("--renderer=")) {
    return false;
  }
  std::string backendVal;
  if (currentArg == "--renderer") {
    if (idx + 1 < argc) {
      backendVal = argv[++idx];
    } else {
      Logger::Error("Error: --renderer flag requires a backend argument (gpu|standard|software).");
      outError = true;
      return true;
    }
  } else {
    backendVal = currentArg.substr(std::string("--renderer=").size());
  }
  if (const auto parsed = ParseRendererBackend(backendVal)) {
    outOverride = *parsed;
    Logger::Info("Renderer backend override set to: " + std::string(RendererBackendToString(*parsed)));
  } else {
    Logger::Error("Error: unknown --renderer backend '" + backendVal + "' (expected gpu|standard|software).");
    outError = true;
  }
  return true;
}

bool TryConsumeValueFlag(const std::string& currentArg, const int argc, char* argv[], int& idx, StartupCliArgs& out,
                         bool& outError) {
  outError = false;
  if (currentArg == "-m" || currentArg == "--startup-mode") {
    if (idx + 1 >= argc) {
      Logger::Error("Error: " + currentArg + " flag requires a mode argument.");
      outError = true;
      return true;
    }
    out.startupMode = argv[++idx];
    Logger::Info("Startup mode set to: " + out.startupMode);
    return true;
  }
  if (currentArg == "--project-root") {
    if (idx + 1 >= argc) {
      Logger::Error("Error: --project-root flag requires a path argument.");
      outError = true;
      return true;
    }
    out.gamePath = argv[++idx];
    Logger::Info("Game path set to: " + out.gamePath);
    return true;
  }
  if (currentArg == "--scripts-dir") {
    if (idx + 1 >= argc) {
      Logger::Error("Error: --scripts-dir flag requires a directory argument.");
      outError = true;
      return true;
    }
    out.scriptsDir = argv[++idx];
    Logger::Info("Scripts override dir set to: " + out.scriptsDir);
    return true;
  }
  return false;
}

bool TryConsumeBoolFlag(const std::string& currentArg, StartupCliArgs& out) {
  if (currentArg == "--headless") {
    out.headless = true;
    Logger::Info("Headless mode enabled (--headless).");
    return true;
  }
  if (currentArg == "--quit-on-error") {
    out.quitOnError = true;
    Logger::Info("Fail-fast Lua error mode enabled (--quit-on-error).");
    return true;
  }
  if (currentArg == "--dev" || currentArg == "-dev") {
#ifdef OCTARINE_SHIPPED
    Logger::Warn("--dev is disabled in shipped builds; ignoring.");
#else
    out.devMode = true;
    Logger::Info("Developer mode enabled (--dev).");
#endif
    return true;
  }
  if (currentArg == "--use-manifest") {
    // Dev override: force the manifest-load branch from a non-shipped binary (a shipped build
    // uses it unconditionally). Lets the asset_manifest.lua path be exercised without packaging.
    out.useManifest = true;
    Logger::Info("Asset manifest loading forced ON (--use-manifest).");
    return true;
  }
  return false;
}

bool TryConsumeDevListenFlag(const std::string& currentArg, const int argc, char* argv[], int& idx, StartupCliArgs& out,
                             bool& outError) {
  outError = false;
  if (currentArg != "--dev-listen") return false;
#ifdef OCTARINE_SHIPPED
  (void)argv;
  (void)out;
  Logger::Warn("--dev-listen is stripped from shipped builds; ignoring.");
  if (idx + 1 < argc) ++idx;  // consume the port argument so it does not parse as gamePath
  return true;
#else
  if (idx + 1 >= argc) {
    Logger::Error("Error: --dev-listen flag requires a port argument.");
    outError = true;
    return true;
  }
  try {
    out.devListenPort = std::stoi(argv[++idx]);
  } catch (const std::exception&) {
    Logger::Error("Error: --dev-listen requires an integer port (got '" + std::string(argv[idx]) + "').");
    outError = true;
    return true;
  }
  if (out.devListenPort <= 0 || out.devListenPort > 65535) {
    Logger::Error("Error: --dev-listen port out of range (got " + std::to_string(out.devListenPort) + ").");
    outError = true;
    return true;
  }
  Logger::Info("Dev-listen requested on port " + std::to_string(out.devListenPort) + ".");
  return true;
#endif
}

bool ParseSingleCliArg(const int argc, char* argv[], int& idx, StartupCliArgs& out) {
  const std::string currentArg = argv[idx];
  bool consumedNext = false;
  bool parseErr = false;
  const bool hasNext = (idx + 1 < argc);
  if (Game::TryConsumeUiPreviewFlag(currentArg, hasNext ? argv[idx + 1] : "", hasNext, out.uiPreviewOpts, consumedNext,
                                    parseErr)) {
    if (consumedNext) ++idx;
    return !parseErr;
  }
  if (TryParseRendererCliFlag(currentArg, argc, argv, idx, out.rendererBackendOverride, parseErr) ||
      TryConsumeValueFlag(currentArg, argc, argv, idx, out, parseErr) ||
      TryConsumeDevListenFlag(currentArg, argc, argv, idx, out, parseErr)) {
    return !parseErr;
  }
  if (TryConsumeBoolFlag(currentArg, out)) return true;
  if (currentArg.starts_with("-")) {
    Logger::Warn("Unknown command-line argument: " + currentArg);
  } else {
    out.gamePath = currentArg;
    Logger::Info("Game path set to: " + out.gamePath);
  }
  return true;
}

bool ParseStartupCliArgs(const int argc, char* argv[], StartupCliArgs& out) {
  for (int i = 1; i < argc; ++i) {
    if (!ParseSingleCliArg(argc, argv, i, out)) return false;
  }
  return true;
}
}  // namespace

// <SDL3/SDL_main.h> renames this main to SDL_main and supplies the real platform entry point. On
// desktop that wrapper is a thin shim; on Android it is what SDLActivity calls into via JNI (the
// activity dlopens libmain.so and invokes "SDL_main"), so the include is required for the mobile build
// and harmless on desktop.
int main(const int argc, char* argv[]) {
  Logger::Init();

  StartupCliArgs cli{};
  if (!ParseStartupCliArgs(argc, argv, cli)) {
    return 1;
  }

  if (!game_module::InvokeOnPreInit(cli.headless, cli.startupMode == "bake")) {
    return 0;
  }

  // Bake is headless and needs no Game instance, window, or loop - run it and exit with a status
  // a CI gate can read (0 = manifest written, 1 = config/catalog/write failure).
  if (cli.startupMode == "bake") {
    return Game::Bake(cli.gamePath, cli.scriptsDir) ? 0 : 1;
  }

#ifdef OCTARINE_SHIPPED
  // Shipped runtime locks the game path to the bundle/executable root (SDL_GetBasePath).
  // Positional paths, script overrides, and custom startup modes are ignored so shipped builds
  // cannot be pointed at arbitrary external project folders.
  if (!cli.gamePath.empty() || !cli.scriptsDir.empty() || !cli.startupMode.empty()) {
    Logger::Warn("Custom project paths are disabled in shipped builds; defaulting to executable directory.");
    cli.gamePath.clear();
    cli.scriptsDir.clear();
    cli.startupMode.clear();
  }
  cli.useManifest = true;
#endif

#ifndef OCTARINE_SHIPPED
  if (cli.startupMode.empty() && cli.uiPreviewOpts.HasAnyTrigger()) {
    cli.startupMode = "ui-preview";
  }
#endif

  Game game{};
  game.SetStartupMode(cli.startupMode);
  game.SetUseManifest(cli.useManifest);
  game.SetHeadless(cli.headless);
  if (cli.rendererBackendOverride.has_value()) {
    game.SetRendererBackendOverride(*cli.rendererBackendOverride);
  }
  game.SetDevMode(cli.devMode);
  game.SetQuitOnError(cli.quitOnError);
#ifndef OCTARINE_SHIPPED
  game.SetDevListen(cli.devListenPort);
  game.SetUiPreviewOptions(cli.uiPreviewOpts);
#endif

  const bool initOk = game.Initialize(cli.gamePath);
  if (initOk) {
    game.Run();
  }
  const bool runOk = initOk && !game.HasFatalError();
  game.Destroy();

  return runOk ? 0 : 1;
}
