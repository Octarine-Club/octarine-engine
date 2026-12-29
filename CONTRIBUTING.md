# Contributing to Octarine Engine

Thanks for considering a contribution. This document covers the conventions
the project follows so reviews stay focused on the change itself rather than
on hygiene. If anything here is unclear or out of date, open an issue.

## Quick reference

- New to the codebase? Start with [`docs/QUICKSTART.md`](docs/QUICKSTART.md).
- Architectural background: [`docs/ecs-architecture.md`](docs/ecs-architecture.md),
  [`docs/lua-scripting.md`](docs/lua-scripting.md).
- Commenting standards: [`docs/commenting-guide.md`](docs/commenting-guide.md).
- Shipping artifacts: [`docs/device-builds.md`](docs/device-builds.md).

### Verification & Layer Summary

| Check | Command |
|---|---|
| Configure & Build | `cmake --preset player-debug -DOCTARINE_ENABLE_TESTS=ON && cmake --build --preset player-debug` |
| Run All Tests | `SDL_VIDEODRIVER=dummy ctest --test-dir build/player-debug --output-on-failure` |
| Fast / Full / PR Gate | `scripts/octarine-verify.sh --fast` (or `--full` / `--pr`) |
| Format Check | `scripts/octarine-verify.sh --format-only` |
| Whole-Tree Lint Ratchet | `scripts/run-clang-tidy.sh --build-dir build/lint` |
| Changed-Lines Lint | `scripts/lint-diff.sh` |
| Architecture & Catalogs | `python3 scripts/check_architecture.py && python3 scripts/gen_api_catalogs.py --check` |
| Diff Coverage (`>= 80%`) | `SDL_VIDEODRIVER=dummy ./scripts/coverage.sh --diff origin/main --threshold 80.0 --exclude-pattern "src/Debug/Panels"` |

Static library dependencies flow strictly upward (`src/`-rooted includes only, no `../`):
`octarine_core -> octarine_assets -> octarine_renderer -> octarine_systems -> octarine_lua -> octarine_engine`.

## Workflow

1. **Branch off `main`.** Feature branches live as long as they need to. Pull
   `main` before opening a PR so your diff is current.
2. **One concern per PR.** A bug fix, a feature, or a refactor — not all
   three. Bundled PRs slow reviews and bury regressions.
3. **Push the branch to `origin`, open a PR.** CI runs on every push and PR;
   land green or explain why.

Pull requests target `main`. Releases are cut by tagging `v*` on `main`; see
[`docs/device-builds.md`](docs/device-builds.md) § CI for what tag pushes
trigger.

## Building and testing

Build with CMake presets:

```bash
cmake --preset player-debug
cmake --build --preset player-debug
```

Engine tests are gated behind `OCTARINE_ENABLE_TESTS=ON`:

```bash
cmake --preset player-debug -DOCTARINE_ENABLE_TESTS=ON
cmake --build --preset player-debug
ctest --test-dir build/player-debug --output-on-failure
```

The test suite in `tests/` (`tests/CMakeLists.txt`; list all targets with `ctest --test-dir build/player-debug -N`) includes:

- **`LuaApiSmokeTest`** — replays `Game::Setup`'s Lua-binding sequence
  headlessly, asserts every component / module / system surface is reachable
  from Lua, and re-emits the EmmyLua stub at `generated/lua_api.smoke.lua`. CI fails on
  drift; regenerate catalogs with `LuaApiSmokeTest` and
  `python3 scripts/gen_api_catalogs.py` whenever a binding changes.
- **`AssetPipelineTest`** — exercises `.meta` sidecar parsing, catalog build,
  manifest round-trip, and validation against a fixture asset tree.

Run the local verification wrapper (`scripts/octarine-verify.sh --fast`, or `--full` for C++20 modules/sanitizers), architecture checks (`python3 scripts/check_architecture.py`), and catalog drift check (`python3 scripts/gen_api_catalogs.py --check`) before pushing. CI also runs an ASan+UBSan leg (`-DOCTARINE_SANITIZE=asan`) and a Clang diff-coverage gate (`>= 80%` on modified lines under `src/`, excluding `src/Debug/Panels`).

## Coding standards

### Format

`.clang-format` is foundational. Run it before committing — most editors do
this on save with the right config.

**Pinned version.** clang-format output differs between major versions, so CI
pins an exact one (`CLANG_FORMAT_VERSION` in `.github/workflows/build.yml`).
Match it locally — the simplest way is the pip wheel:

```
pipx install clang-format==18.1.8      # then: cmake --build <preset> --target format
```

**CI behavior.** Two jobs back this up:

- `lint (clang-format)` (in build.yml) — blocking gate; fails a PR whose changed
  files aren't formatted with the pinned version.
- `autoformat` (autoformat.yml) — for same-repo PRs, formats the changed files
  and pushes a fixup commit back to your branch automatically, so the gate goes
  green on its own. Fork PRs aren't auto-pushed; format locally instead.

> Maintainer setup: the auto-push uses a fine-grained PAT secret
> `AUTOFORMAT_PAT` (repo scope, `contents: write`). Without it the job still runs
> but its fixup commit won't re-trigger the required checks.

**Pre-commit hook (optional, recommended).** To catch formatting before it leaves
your machine — and skip the CI fixup round-trip — enable the tracked hook once per
clone:

```bash
git config core.hooksPath scripts/hooks
```

`scripts/hooks/pre-commit` runs clang-format (`--dry-run --Werror`) over your staged
`src/`/`tests/` C/C++ files using the same filter as the CI gate, and blocks the
commit on violations. Bypass a single commit with `git commit --no-verify`. It
prefers `clang-format-18` and falls back to `clang-format` with a version warning.
(Setting `core.hooksPath` points git at `scripts/hooks` for all hooks, so move any
existing local hooks there if you rely on them.)

### Lint

`.clang-tidy` enforces a curated check set. Two thresholds worth knowing:

- **Function length:** 120 lines.
- **Cognitive complexity:** 15 per function.

If you trip either, the right fix is almost always to extract a helper.
Suppressing with `// NOLINT` is reserved for genuinely unavoidable cases —
add a one-line comment justifying it.

**Local vs CI: whole-tree ratchet and changed-lines gate.** `.clang-tidy` locks
its 4-wave ratchet (`bugprone-*`, `performance-*`, `modernize-*`,
`cppcoreguidelines-*`, `misc-*`, and selected `readability-*` checks) into
`WarningsAsErrors`, enforced across the entire `src/` and `tests/` tree on every
PR and push to `main` via `scripts/run-clang-tidy.sh`. Remaining advisory checks
outside `WarningsAsErrors` (such as cognitive complexity, function size, and
`cert-*`) stay non-fatal on untouched legacy code while CI promotes every
diagnostic to an **error over your PR's changed lines** (via `clang-tidy-diff`).

To get CI's exact verdicts before you push:

```bash
cmake --preset lint -DOCTARINE_ENABLE_LINTING=OFF -DOCTARINE_ENABLE_TESTS=ON
scripts/run-clang-tidy.sh --build-dir build/lint         # whole-tree WarningsAsErrors ratchet
scripts/lint-diff.sh origin/main build/lint              # all checks (incl. advisory) on changed lines
```

Both scripts mirror the CI gates. On Linux, match CI's pinned major version with
`apt install clang-18 clang-tidy-18` (both scripts prefer LLVM 18 on Linux and
Homebrew LLVM on macOS, falling back to `PATH` with a warning).

### Includes

Includes under `src/` are **src-rooted**, never parent-relative. `src/` is on every
target's include path (via `cmake/octarine_library.cmake`), so spell a header by its
path from `src/`:

```cpp
#include "EventBus/EventBus.h"      // Good: src-rooted
#include "../EventBus/EventBus.h"   // Avoid: parent-relative (rejected by CI)
```

Parent-relative paths break when a file moves and let the same header be spelled two
ways across the tree. The `lint` job (and `scripts/hooks/pre-commit`) fail on any
`#include "../...` under `src/`. Third-party/system includes (`<SDL3/SDL.h>`,
`"imgui.h"`) are unaffected.

### Naming

Match the surrounding code:

| Surface | Convention |
|---------|-----------|
| Class / struct / enum | `PascalCase` (`HealthComponent`) |
| Function / method | `PascalCase` (`CreateEntity`, `Update`) |
| Member variable | `snake_case_` (trailing underscore, e.g. `delta_time_`) |
| Local / parameter | `camelCase` (`deltaTime`, `entityLocation`) |
| Constant / `constexpr` | `kPascalCase` (`kDefaultWindowWidth`) |

(`.clang-tidy` configures `FunctionCase: camelBack`, but the codebase uses `PascalCase` for functions
and nothing enforces that key — follow the code.) If you find a genuine stylistic disagreement, raise
it in a separate PR rather than reformatting on the side of a feature.

### Comments

Code should be self-documenting first. Write comments to explain *why*, non-obvious invariants,
domain math, or thread safety — never merely restate what the code already expresses. Keep comments
concise and pragmatic; avoid multi-paragraph essays and never reference pull requests, sprint milestones,
or temporary documents.

See [`docs/commenting-guide.md`](docs/commenting-guide.md) for full principles and examples.

### Registering a new `.cpp`

The engine is split into per-layer static libraries, so every new `.cpp` under
`src/` must be added to the matching layer's source list in `src/CMakeLists.txt`
(`octarine_core`, `_assets`, `_renderer`, `_lua`, `_systems`, or
`_engine`) — not the root `CMakeLists.txt`. Header-only additions don't need
this. Forgetting it means your file compiles locally but fails CI on the
player-debug leg.

### File organization

- New components: `src/Components/<Name>Component.h`. POD struct, no
  behavior beyond own-field methods (see [Lua scripting:
  adding component methods](docs/lua-scripting.md#8-adding-component-methods)).
- New systems: `src/Systems/<Name>System.{h,cpp}`. Register simulation systems in
  `src/Engine/SimulationSystems.cpp` with `registry.Order(...).After(...)` (or in
  `Game::Setup` for core engine subsystems) and register new `.cpp` files in `src/CMakeLists.txt`.
- New Lua component bindings: `src/Lua/Bindings/<X>ComponentLuaBinding.h` +
  register `LuaComponentRegistry::registerComponent<X>()` in the appropriate
  split TU (`RegisterTransformCoreBindings.cpp`, `RegisterRenderBindings.cpp`,
  `RegisterPhysicsAudioScriptBindings.cpp`, or `RegisterUIBindings.cpp`), then
  regenerate catalogs (`LuaApiSmokeTest` + `python3 scripts/gen_api_catalogs.py`).
- New Lua module (free-function globals): `src/Lua/Modules/<X>ModuleLuaBinding.{h,cpp}` +
  one line in `RegisterAllModules.cpp` + add the `.cpp` to the `octarine_lua` list in
  `src/CMakeLists.txt` + regenerate catalogs.
- New events: `src/Events/<X>Event.h`. Emit via `EmitEvent<X>`; retain the
  `[[nodiscard]] SubscriptionHandle` returned by `SubscribeEvent` in the
  consuming system.

## Commit messages

Plain capitalized summary. No conventional-commit prefixes (`feat:`, `fix:`,
`chore:` etc.). Keep the subject under ~70 characters; use the body for
context if "why" isn't obvious from the diff.

Good:

```
Pack textures into bake-time atlases

Atlas packing happens during the bake step rather than at first-use so
shipping builds don't pay the cost on cold launch. Bin packer is from
stb_rect_pack; metadata is emitted alongside asset_manifest.lua.
```

Avoid:

- `feat: add atlas packing` — no conventional-commit prefix.
- `Implement atlas packing logic for textures` — verbose subject, no body.
- `Co-Authored-By:` trailers — do not add co-authorship trailers to commit messages.

## Documentation

Tracked docs live under `docs/` (plus `README.md` and this file at the repo
root, and `android/README.md` for the Android host app). Core rules for
tracked docs and source comments:

- **No references to untracked design plans or external ticket paths.** Plans rot,
  get renamed, or get archived — links to them go stale immediately. Inline the
  rationale instead ("parked on defer/ios pending an Apple Developer account").
- **No references to local-only scratchpads or configuration files.** Keep documentation
  focused strictly on the engine source, architecture, and runtime.

If you add a doc, cross-link it from
[`docs/QUICKSTART.md`](docs/QUICKSTART.md) § Deeper reading so it isn't
orphaned.

## Reporting bugs and proposing features

Open a GitHub issue. For bugs, include:

- The preset you built with (`player-debug`, `ship-release`, …).
- OS + compiler version.
- Repro steps. Minimal `game.lua` snippet if it's reproducible in script.
- Logs from the run's stdout/stderr (or `adb logcat -s Octarine OctarineLua`
  on Android).

For feature proposals, describe the problem before the solution — the
solution space is often wider than it looks.

## License

Octarine Engine is released under the [MIT License](LICENSE). By submitting a
contribution (pull request, patch, or any other form), you agree that your
contribution is licensed under the same MIT License that covers the project,
and that you have the right to license it under those terms. This keeps the
project unambiguously MIT-licensed for everyone downstream — no separate CLA
to sign.
