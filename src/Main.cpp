#include <SDL3/SDL_main.h>

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <optional>
#include <string>
#include <string_view>

#include "Engine/EngineRuntime.h"
#include "Engine/GameModuleHooks.h"
#include "Game/EngineOptions.h"
#include "Game/Game.h"
#include "General/Logger.h"
#include "General/TraceRecorder.h"

namespace {
struct StartupCliArgs {
  std::string gamePath{};
  std::string startupMode{};
  std::string scriptsDir{};
  std::string traceOutPath{};
  bool useManifest = false;
  bool headless = false;
  bool devMode = false;
  bool quitOnError = false;
  bool logFile = false;
  bool allowMultipleInstances = false;
  bool enableCrashHandler = false;
  bool noErrorDialog = false;
  int devListenPort = 0;  // 0 = disabled; >0 = bind on that TCP port
#ifndef OCTARINE_SHIPPED
  int gpuOffscreenWidth = 0;
  int gpuOffscreenHeight = 0;
  bool gpuOffscreen = false;
#endif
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
    outOverride = parsed;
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
  if (currentArg == "--trace-out") {
#ifdef OCTARINE_SHIPPED
    (void)argv;
    (void)out;
    Logger::Warn("--trace-out is stripped from shipped builds; ignoring.");
    if (idx + 1 < argc) ++idx;
    return true;
#else
    if (idx + 1 >= argc) {
      Logger::Error("Error: --trace-out flag requires an output path argument.");
      outError = true;
      return true;
    }
    out.traceOutPath = argv[++idx];
    Logger::Info("Trace output path set to: " + out.traceOutPath);
    return true;
#endif
  }
  return false;
}

bool TryConsumeBoolFlag(const std::string& currentArg, StartupCliArgs& out) {
  if (currentArg == "--headless") {
    out.headless = true;
    Logger::Info("Headless mode enabled (--headless).");
    return true;
  }
  if (currentArg == "--gpu-offscreen") {
#ifdef OCTARINE_SHIPPED
    Logger::Warn("--gpu-offscreen is stripped from shipped builds; ignoring.");
#else
    out.gpuOffscreen = true;
    Logger::Info("Offscreen hardware GPU mode enabled (--gpu-offscreen).");
#endif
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
  if (currentArg == "--log-file") {
    out.logFile = true;
    return true;
  }
  if (currentArg == "--allow-multiple-instances") {
    out.allowMultipleInstances = true;
    return true;
  }
  if (currentArg == "--enable-crash-handler") {
    out.enableCrashHandler = true;
    return true;
  }
  if (currentArg == "--no-error-dialog") {
    out.noErrorDialog = true;
    return true;
  }
  return false;
}

bool TryConsumeGpuSizeFlag(const std::string& currentArg, const int argc, char* argv[], int& idx, StartupCliArgs& out,
                           bool& outError) {
  outError = false;
  if (currentArg != "--gpu-size" && !currentArg.starts_with("--gpu-size=")) {
    return false;
  }
#ifdef OCTARINE_SHIPPED
  (void)argv;
  (void)out;
  Logger::Warn("--gpu-size is stripped from shipped builds; ignoring.");
  if (currentArg == "--gpu-size" && idx + 1 < argc) ++idx;
  return true;
#else
  std::string sizeVal;
  if (currentArg == "--gpu-size") {
    if (idx + 1 >= argc) {
      Logger::Error("Error: --gpu-size flag requires a <Width>x<Height> argument (e.g. 1280x800).");
      outError = true;
      return true;
    }
    sizeVal = argv[++idx];
  } else {
    sizeVal = currentArg.substr(std::string("--gpu-size=").size());
  }
  int parsedW = 0;
  int parsedH = 0;
  if (!EngineRuntime::ParseGpuOffscreenSize(sizeVal, parsedW, parsedH)) {
    Logger::Error("Error: --gpu-size requires positive <Width>x<Height> up to " +
                  std::to_string(EngineRuntime::kMaxOffscreenGpuDim) + " (got '" + sizeVal + "').");
    outError = true;
    return true;
  }
  out.gpuOffscreenWidth = parsedW;
  out.gpuOffscreenHeight = parsedH;
  Logger::Info("Offscreen GPU size set to: " + std::to_string(parsedW) + "x" + std::to_string(parsedH));
  return true;
#endif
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
      TryConsumeGpuSizeFlag(currentArg, argc, argv, idx, out, parseErr) ||
      TryConsumeDevListenFlag(currentArg, argc, argv, idx, out, parseErr)) {
    return !parseErr;
  }
  if (TryConsumeBoolFlag(currentArg, out)) return true;
  if (currentArg.starts_with('-')) {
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

std::string ReadEnvVar(const char* name) {
#ifdef _MSC_VER
  char* env = nullptr;
  size_t len = 0;
  const bool found = _dupenv_s(&env, &len, name) == 0 && env != nullptr;
  std::string val = found ? std::string(env) : std::string();
  free(env);
  return val;
#else
  const char* env = std::getenv(name);
  return env != nullptr ? std::string(env) : std::string();
#endif
}

bool HasNonEmptyEnv(const char* name) { return !ReadEnvVar(name).empty(); }

bool ShouldShowErrorDialog(const StartupCliArgs& cli) {
#ifndef OCTARINE_SHIPPED
  if (cli.gpuOffscreen) {
    return false;
  }
#endif
  if (cli.headless || cli.startupMode == "bake" || cli.uiPreviewOpts.HasAnyTrigger() || cli.noErrorDialog) {
    return false;
  }
  const std::string headlessEnv = ReadEnvVar("OCTARINE_HEADLESS");
  if (headlessEnv == "1" || headlessEnv == "true") {
    return false;
  }
  if (ReadEnvVar("SDL_VIDEODRIVER") == "dummy") {
    return false;
  }
  if (HasNonEmptyEnv("CI") || HasNonEmptyEnv("GITHUB_ACTIONS")) {
    return false;
  }
  return true;
}

std::string FormatFatalDialogBody(const std::string& detail, const std::string& logPath) {
  std::string body = detail.empty() ? "The application encountered a fatal startup error and must close." : detail;
  if (!logPath.empty()) {
    body += "\n\nLog file:\n" + logPath;
  }
  return body;
}
void ApplyCliOptionsToGame(Game& game, const StartupCliArgs& cli) {
  game.SetStartupMode(cli.startupMode);
  game.SetUseManifest(cli.useManifest);
  game.SetHeadless(cli.headless);
  if (cli.rendererBackendOverride.has_value()) {
    game.SetRendererBackendOverride(*cli.rendererBackendOverride);
  }
  game.SetDevMode(cli.devMode);
  game.SetQuitOnError(cli.quitOnError);
  game.SetLogFileEnabled(cli.logFile);
  game.SetAllowMultipleInstances(cli.allowMultipleInstances);
  game.SetCrashHandlerEnabled(cli.enableCrashHandler);
#ifndef OCTARINE_SHIPPED
  game.SetDevListen(cli.devListenPort);
  game.SetGpuOffscreen(cli.gpuOffscreen, cli.gpuOffscreenWidth, cli.gpuOffscreenHeight);
  game.SetUiPreviewOptions(cli.uiPreviewOpts);
#endif
}

int FinalizeMainExit(const StartupCliArgs& cli, const bool alreadyRunning, const bool runOk,
                     const std::string& fatalTitle, const std::string& fatalDetail, const std::string& logPath) {
  if (alreadyRunning) {
    if (ShouldShowErrorDialog(cli)) {
      SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_INFORMATION, "Already Running",
                               "Another instance of this application is already running.", nullptr);
    }
    Logger::Flush();
    Logger::Shutdown();
    return 0;
  }

  if (!runOk && ShouldShowErrorDialog(cli)) {
    const std::string body = FormatFatalDialogBody(fatalDetail, logPath);
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, fatalTitle.c_str(), body.c_str(), nullptr);
  }

  Logger::Flush();
  Logger::Shutdown();
  return runOk ? 0 : 1;
}

int RunMain(const int argc, char* argv[]) {
  Logger::Init();

  StartupCliArgs cli{};
  if (!ParseStartupCliArgs(argc, argv, cli)) {
    Logger::Flush();
    Logger::Shutdown();
    return 1;
  }

  if (!game_module::InvokeOnPreInit(cli.headless, cli.startupMode == "bake")) {
    Logger::Flush();
    Logger::Shutdown();
    return 0;
  }

  // Bake is headless and needs no Game instance, window, or loop - run it and exit with a status
  // a CI gate can read (0 = manifest written, 1 = config/catalog/write failure).
  if (cli.startupMode == "bake") {
    const int rc = Game::Bake(cli.gamePath, cli.scriptsDir) ? 0 : 1;
    Logger::Flush();
    Logger::Shutdown();
    return rc;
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

#if defined(OCTARINE_PROFILING) && !defined(OCTARINE_SHIPPED)
  if (cli.traceOutPath.empty()) {
    cli.traceOutPath = ReadEnvVar("OCTARINE_TRACE_OUT");
  }
  if (!cli.traceOutPath.empty()) {
    OCT_TRACE_BEGIN_SESSION();
    OCT_TRACE_SET_THREAD_NAME("Main");
  }
#elif !defined(OCTARINE_SHIPPED)
  if (!cli.traceOutPath.empty()) {
    Logger::Warn("--trace-out requires a profiling build (OCTARINE_ENABLE_PROFILING=ON); ignoring.");
  }
#endif

  Game game{};
  ApplyCliOptionsToGame(game, cli);

  const bool initOk = game.Initialize(cli.gamePath);
  if (initOk) {
    game.Run();
  }
  const bool alreadyRunning = game.ExitedForAlreadyRunning();
  const bool runOk = initOk && !game.HasFatalError();
  const std::string fatalTitle = game.FatalErrorTitle().empty() ? "Startup Error" : game.FatalErrorTitle();
  const std::string fatalDetail = game.FatalErrorDetail();
  const std::string logPath = Logger::GetLogFilePath();
  game.Destroy();

#ifdef OCTARINE_PROFILING
  if (!cli.traceOutPath.empty()) {
    OCT_TRACE_END_SESSION();
    if (OCT_TRACE_DUMP_JSON(cli.traceOutPath)) {
      Logger::Info("TraceRecorder: wrote Chrome Trace JSON to " + cli.traceOutPath);
    } else {
      Logger::Warn("TraceRecorder: failed to write Chrome Trace JSON to " + cli.traceOutPath);
    }
  }
#endif

  return FinalizeMainExit(cli, alreadyRunning, runOk, fatalTitle, fatalDetail, logPath);
}

void TryLogFatalAndShutdown(const char* detail) noexcept {
  try {
    Logger::Error(detail != nullptr ? std::string(detail) : std::string("Fatal unhandled exception."));
    Logger::Flush();
    Logger::Shutdown();
  } catch (...) {
    std::fputs("Warning: failed to flush logger after fatal exception.\n", stderr);
  }
}
}  // namespace

// <SDL3/SDL_main.h> renames this main to SDL_main and supplies the real platform entry point. On
// desktop that wrapper is a thin shim; on Android it is what SDLActivity calls into via JNI (the
// activity dlopens libmain.so and invokes "SDL_main"), so the include is required for the mobile build
// and harmless on desktop.
int main(const int argc, char* argv[]) {
  try {
    return RunMain(argc, argv);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "Fatal unhandled exception: %s\n", e.what());
    TryLogFatalAndShutdown(e.what());
    return 1;
  } catch (...) {
    std::fprintf(stderr, "Fatal unhandled non-standard exception.\n");
    TryLogFatalAndShutdown("Fatal unhandled non-standard exception.");
    return 1;
  }
}
