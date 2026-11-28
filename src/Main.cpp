#include <SDL3/SDL_main.h>

#include <optional>
#include <string>

#include "Game/EngineOptions.h"
#include "Game/Game.h"
#include "General/Logger.h"

namespace {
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
}  // namespace

// <SDL3/SDL_main.h> renames this main to SDL_main and supplies the real platform entry point. On
// desktop that wrapper is a thin shim; on Android it is what SDLActivity calls into via JNI (the
// activity dlopens libmain.so and invokes "SDL_main"), so the include is required for the mobile build
// and harmless on desktop.
// Sequential CLI flag dispatch table for engine startup options.
// NOLINTNEXTLINE(readability-function-cognitive-complexity,readability-function-size)
int main(const int argc, char* argv[]) {
  Logger::Init();

  std::string gamePath;
  std::string startupMode;
  std::string scriptsDir;
  bool useManifest = false;
  bool headless = false;
  bool devMode = false;
  bool quitOnError = false;
  int devListenPort = 0;  // 0 = disabled; >0 = bind on that TCP port
  std::optional<RendererBackend> rendererBackendOverride{};
  Game::UiPreviewCliOptions uiPreviewOpts{};

  // Parse command-line arguments
  for (int i = 1; i < argc; ++i) {
    std::string currentArg = argv[i];

    bool consumedNext = false;
    bool previewParseErr = false;
    const bool hasNext = (i + 1 < argc);
    if (Game::TryConsumeUiPreviewFlag(currentArg, hasNext ? argv[i + 1] : "", hasNext, uiPreviewOpts, consumedNext,
                                      previewParseErr)) {
      if (consumedNext) ++i;
      if (previewParseErr) return 1;
      continue;
    }

    bool rendererParseErr = false;
    if (TryParseRendererCliFlag(currentArg, argc, argv, i, rendererBackendOverride, rendererParseErr)) {
      if (rendererParseErr) return 1;
      continue;
    }

    if (currentArg == "-m" || currentArg == "--startup-mode") {
      if (i + 1 < argc) {
        startupMode = argv[++i];
        Logger::Info("Startup mode set to: " + startupMode);
      } else {
        Logger::Error("Error: " + currentArg + " flag requires a mode argument.");
        return 1;
      }
    } else if (currentArg == "--project-root") {
      if (i + 1 < argc) {
        gamePath = argv[++i];
        Logger::Info("Game path set to: " + gamePath);
      } else {
        Logger::Error("Error: --project-root flag requires a path argument.");
        return 1;
      }
    } else if (currentArg == "--headless") {
      headless = true;
      Logger::Info("Headless mode enabled (--headless).");
    } else if (currentArg == "--quit-on-error") {
      quitOnError = true;
      Logger::Info("Fail-fast Lua error mode enabled (--quit-on-error).");
    } else if (currentArg == "--dev" || currentArg == "-dev") {
#ifdef OCTARINE_SHIPPED
      Logger::Warn("--dev is disabled in shipped builds; ignoring.");
#else
      devMode = true;
      Logger::Info("Developer mode enabled (--dev).");
#endif
    } else if (currentArg == "--scripts-dir") {
      if (i + 1 < argc) {
        scriptsDir = argv[++i];
        Logger::Info("Scripts override dir set to: " + scriptsDir);
      } else {
        Logger::Error("Error: --scripts-dir flag requires a directory argument.");
        return 1;
      }
    } else if (currentArg == "--use-manifest") {
      // Dev override: force the manifest-load branch from a non-shipped binary (a shipped build
      // uses it unconditionally). Lets the asset_manifest.lua path be exercised without packaging.
      useManifest = true;
      Logger::Info("Asset manifest loading forced ON (--use-manifest).");
    } else if (currentArg == "--dev-listen") {
#ifdef OCTARINE_SHIPPED
      Logger::Warn("--dev-listen is stripped from shipped builds; ignoring.");
      if (i + 1 < argc) ++i;  // consume the port argument so it does not parse as gamePath
#else
      if (i + 1 < argc) {
        try {
          devListenPort = std::stoi(argv[++i]);
        } catch (const std::exception&) {
          Logger::Error("Error: --dev-listen requires an integer port (got '" + std::string(argv[i]) + "').");
          return 1;
        }
        if (devListenPort <= 0 || devListenPort > 65535) {
          Logger::Error("Error: --dev-listen port out of range (got " + std::to_string(devListenPort) + ").");
          return 1;
        }
        Logger::Info("Dev-listen requested on port " + std::to_string(devListenPort) + ".");
      } else {
        Logger::Error("Error: --dev-listen flag requires a port argument.");
        return 1;
      }
#endif
    } else if (currentArg.starts_with("-")) {
      Logger::Warn("Unknown command-line argument: " + currentArg);
    } else {
      gamePath = currentArg;
      Logger::Info("Game path set to: " + gamePath);
    }
  }

  // Bake is headless and needs no Game instance, window, or loop — run it and exit with a status
  // a CI gate can read (0 = manifest written, 1 = config/catalog/write failure).
  if (startupMode == "bake") {
    return Game::Bake(gamePath, scriptsDir) ? 0 : 1;
  }

#ifdef OCTARINE_SHIPPED
  // Shipped runtime locks the game path to the bundle/executable root (SDL_GetBasePath).
  // Positional paths, script overrides, and custom startup modes are ignored so shipped builds
  // cannot be pointed at arbitrary external project folders.
  if (!gamePath.empty() || !scriptsDir.empty() || !startupMode.empty()) {
    Logger::Warn("Custom project paths are disabled in shipped builds; defaulting to executable directory.");
    gamePath.clear();
    scriptsDir.clear();
    startupMode.clear();
  }
  useManifest = true;
#endif

#ifndef OCTARINE_SHIPPED
  if (startupMode.empty() && uiPreviewOpts.HasAnyTrigger()) {
    startupMode = "ui-preview";
  }
#endif

  Game game{};
  game.SetStartupMode(startupMode);
  game.SetUseManifest(useManifest);
  game.SetHeadless(headless);
  if (rendererBackendOverride.has_value()) {
    game.SetRendererBackendOverride(*rendererBackendOverride);
  }
  game.SetDevMode(devMode);
  game.SetQuitOnError(quitOnError);
#ifndef OCTARINE_SHIPPED
  game.SetDevListen(devListenPort);
  game.SetUiPreviewOptions(uiPreviewOpts);
#else
  (void)devListenPort;
#endif

  const bool initOk = game.Initialize(gamePath);
  if (initOk) {
    game.Run();
  }
  const bool runOk = initOk && !game.HasFatalError();
  game.Destroy();

  return runOk ? 0 : 1;
}
