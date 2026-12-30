# Shaders and Materials

Octarine Engine integrates with SDL 3.4's `SDL_GPURenderer` (`"gpu"`) and `SDL_GPURenderState` pipeline to support custom fragment shaders, multi-sampler material bindings, 256-byte `std140` uniform buffers, reflection-driven named parameters, per-layer material inheritance, fullscreen post-processing passes, offline multi-language compilation (Slang, GLSL, HLSL), and dev-time shader hot reload - while keeping all existing 2D sprite, UI, and tilemap APIs 100% backward-compatible.

---

## 1. Overview & Renderer Backend Selection

By default (`RendererBackend=gpu`), Octarine initializes an SDL 3.4 GPU-backed 2D renderer (`SDL_GPU_RENDERER`) with SPIR-V, DXIL, and Metal Shading Language (MSL) shader support enabled. When running headless or on a machine where no GPU driver is available, the engine automatically falls back through a three-tier chain:

1. **Tier 1 (`gpu` / `AutoGpu`):** Creates an `SDL_GPU_RENDERER` backed by an `SDL_GPUDevice` (Metal on macOS, Vulkan/D3D12 on Windows, Vulkan on Linux) and logs `SDL GPU renderer initialized (driver: <name>)`.
2. **Tier 2 (`standard` / `Standard`):** Falls back to SDL's default 2D accelerated renderer (`metal`, `direct3d11`, `opengl`) without `SDL_GPUDevice`.
3. **Tier 3 (`software` / `Software`):** Falls back to SDL's CPU software renderer (`"software"`).

### Configuring the Renderer Backend

Precedence order (highest to lowest):

1. **CLI flag:**
   - `--renderer=gpu` (or `--renderer gpu`; aliases: `auto`, `auto_gpu`, `sdl_gpu`)
   - `--renderer=standard` (aliases: `default`, `legacy`, `accelerated`)
   - `--renderer=software` (alias: `sw`)
2. **Environment variables:**
   - `OCTARINE_RENDERER_BACKEND=gpu|standard|software`
   - `OCTARINE_GPU_RENDERER=1|true` (selects `gpu`) or `OCTARINE_GPU_RENDERER=0|false` (selects `standard`)
3. **`config.ini` key:**
   ```ini
   RendererBackend=gpu              # 'gpu' (default), 'auto', 'standard', or 'software'
   ```

### Headless & Non-GPU Fallback Safety

All shader and material APIs (`MaterialRegistry` in C++ and `materials.*` in Lua) are opt-in and safe to call when running headless (`--headless`, `OCTARINE_HEADLESS=1`, `-m bake`) or under `--renderer=standard` / `--renderer=software`:

- `materials.is_supported()` returns `true` only when backed by a live `SDL_GPUDevice` in a non-headless, non-bake session.
- In headless or non-GPU fallback mode, `materials.load_shader` probes shader file existence via `AssetManager` and returns a non-zero stub handle, `materials.create` allocates valid material IDs (`1..255`), uniform and reflected parameter updates write into the inline CPU buffer, and `BindMaterial` / `ResetMaterial` safely no-op.
- Material ID `0` always selects SDL's standard built-in 2D rendering pipeline.

---

## 2. Quick-Start Walkthrough in Lua

When a shader has a companion `.shader.json` reflection sidecar (emitted automatically by `octarine-shaderc`), `materials.load_shader` auto-populates sampler counts, uniform buffer counts, and entrypoints, and you can bind textures and uniforms by name:

```lua
-- 1. Load a fragment shader (auto-reads palette_flash.shader.json and resolves the active backend binary)
local sh_pal = materials.load_shader("palette_flash", "shaders/palette_flash")

-- 2. Create a pooled material slot (returns an integer material_id in 1..255)
--    Bind extra samplers and reflected uniform fields by name
local mat_hit_flash = materials.create(sh_pal, {
    textures = {
        u_palette_lut = "lut_undead",
    },
    params = {
        u_flash_color_amt = { 1.0, 0.9, 0.2, 0.75 }, -- RGB + flashMix
        u_lut_params      = { 0.5, 1.0, 0.001, 0.0 }, -- lutRowV, lutBlend, alphaCutoff, pad0
    },
})

-- Update reflected parameters at runtime (positional args avoid temporary tables in hot loops)
materials.set_param(mat_hit_flash, "u_flash_color_amt", 1.0, 0.95, 0.4, 0.9)
materials.set_param_texture(mat_hit_flash, "u_palette_lut", "lut_undead", "nearest")

-- 3. Assign the material to a sprite at spawn time or dynamically at runtime
local enemy = load_entity({
    components = {
        transform = { position = { x = 240, y = 160 } },
        sprite = {
            texture_asset_id = "skeleton_idle",
            width = 16,
            height = 16,
            layer = 2,
            material_id = mat_hit_flash,
        },
    },
})

-- Switch material at runtime with zero Lua table allocation (0 = restore default pipeline)
set_sprite_material(enemy, 0)

-- 4. Apply a default material to an entire render layer (entities with material_id == 0 inherit it)
materials.set_layer_material(2, mat_hit_flash)

-- 5. Or apply a material as a fullscreen post-process pass when compositing the scene texture
local sh_outline = materials.load_shader("pixel_outline", "shaders/pixel_outline")
local mat_post = materials.create(sh_outline, {
    params = {
        u_outline_color = { 1.0, 0.15, 0.1, 1.0 },
        u_texel_params  = { 1.0 / 640.0, 1.0 / 360.0, 1.0, 0.15 },
    },
})
materials.set_post_process(mat_post) -- final composite (covers world + HUD)

-- 6. Split world-only post-process & scaled selective bloom before HUD layers (> max_layer)
--    scale is clamped to [0.125, 1.0] (default 0.5). Set fuse_with_world_post = true to sample the
--    bloom target directly in the world post-process shader at extra slot `world_post_bloom_slot`
--    (default 0, skipping the standalone composite pass).
materials.set_world_post_process(mat_world_atmo, 97)
materials.set_bloom({
    extract = mat_extract, blur_h = mat_blur_h, blur_v = mat_blur_v, composite = mat_comp,
    max_layer = 97, scale = 0.5, enabled = true,
    fuse_with_world_post = false, world_post_bloom_slot = 0,
})
materials.set_bloom_enabled(true)

-- 7. Text, UI (.oxml/.oss), and Tilemap material bindings
set_text_material(title_ent, mat_shimmer)
tilemap.set_ysort_material(mat_prop_sway)
tilemap.set_layer_material("Ground_Base", mat_ground)
-- In .oxml/.oss: <Button material-id="{card_mat}" text-material-id="{label_mat}" />
```

> [!TIP]
> For shaders without a `.shader.json` sidecar (or when you prefer raw byte offsets), `materials.load_shader(id, { path = ..., samplers = 2, uniform_buffers = 1 })`, `materials.set_texture(mat, extra_slot, tex_id, scale_mode)`, and `materials.set_uniform_vec4(mat, offset, ...)` remain fully supported.

---

## 3. Authoring Shaders, Offline Pipeline, Toolchain & Hot Reload

### 3.1. SDL3 GPU 2D Fragment Shader ABI

When `SDL_SetGPURenderState` is active on a textured draw (`SDL_RenderGeometry` or `SDL_RenderTexture`), SDL pairs your custom fragment shader with its built-in 2D textured vertex shader (`VERT_SHADER_TRI_TEXTURE`).

#### Fragment Inputs and Output

| Stage Interface | Slang (`import octarine.render2d`) | GLSL 450 (`.frag.glsl` -> `.frag.spv`) | Metal Shading Language (`.frag.msl`) | HLSL / DXIL (`.frag.dxil`) | Description |
|---|---|---|---|---|---|
| Input 0 (`v_color`) | `FragmentInput.color` (`COLOR0`) | `layout(location = 0) in vec4 v_color;` | `float4 v_color [[user(locn0)]];` | `float4 color : COLOR0;` | Interpolated vertex color multiplied by `color_mod` / `alpha`. |
| Input 1 (`v_uv`) | `FragmentInput.uv` (`TEXCOORD0`) | `layout(location = 1) in vec2 v_uv;` | `float2 v_uv [[user(locn1)]];` | `float2 uv : TEXCOORD0;` | Normalized texture coordinates `[0..1]`. |
| Output 0 (`o_color`) | `float4 main(...) : SV_Target0` | `layout(location = 0) out vec4 o_color;` | `float4 o_color [[color(0)]];` | `float4 ... : SV_Target0` | Output RGBA color written to the active render target. |

#### Texture Sampler Slots & The `num_samplers = 1 + K` Rule

SDL3's GPU 2D renderer always binds the draw call's primary texture (the sprite texture, glyph atlas, or off-screen `scene_texture_`) to fragment sampler slot `0`. Extra textures bound on a material via `materials.set_param_texture(mat, "u_name", tex_id)` or `materials.set_texture(mat, extra_slot, tex_id)` (`extra_slot` in `0..3`) are bound starting at fragment sampler slot `1` (`1 + extra_slot`).

| Resource | Slang | SPIR-V / GLSL (Vulkan) | MSL (Metal) | HLSL / DXIL (D3D12) |
|---|---|---|---|---|
| Primary Sprite / Target Texture (Slot `0`) | `u_sprite_tex` (from `octarine.render2d`) | `layout(set = 2, binding = 0) uniform sampler2D` | `[[texture(0)]]`, `[[sampler(0)]]` | `register(t0, space2)`, `register(s0, space2)` |
| Extra Material Texture `i` (`i = 0..3`, Slot `1 + i`) | `[[vk::binding(1 + i, 2)]] Sampler2D` | `layout(set = 2, binding = 1 + i) uniform sampler2D` | `[[texture(1 + i)]]`, `[[sampler(1 + i)]]` | `register(t{1+i}, space2)`, `register(s{1+i}, space2)` |
| Fragment Uniform Buffer `0` | `[[vk::binding(0, 3)]] cbuffer Block` | `layout(std140, set = 3, binding = 0) uniform Block` | `constant Block& u [[buffer(0)]]` | `cbuffer Block : register(b0, space3)` |

> [!IMPORTANT]
> When not using a `.shader.json` sidecar, `samplers` (`numSamplers`) passed to `materials.load_shader` (or `MaterialRegistry::LoadShader`) must equal the **total** number of fragment samplers declared by the shader (`1` primary texture + `K` extra material textures):
> - Primary sprite texture only (`K = 0`): `samplers = 1` (default).
> - Primary sprite texture + 1 extra LUT texture (`K = 1`): `samplers = 2`.
> - Maximum extra samplers per material: `K <= 4` (`MaterialRegistry::kMaxExtraSamplers = 4`, total `samplers <= 5`).

#### Fragment Uniform Buffer Slot 0 & Strict `std140` Rules

When a custom `SDL_GPURenderState` is active, SDL skips its internal color-scale uniform push and gives fragment uniform buffer slot `0` entirely to the material:

- Each material owns a 256-byte inline uniform buffer (`MaterialRegistry::kMaxUniformBytes = 256`, enough for sixteen `vec4` / `float4` rows or four `mat4`s; 64 KB total across 256 pooled slots).
- `octarine-shaderc` validates uniform blocks via `SPIRV-Reflect` for strict cross-API `std140` parity:
  - **Allowed field types:** `float`, `vec2`, `vec4`, `int`, `ivec2`, `ivec4`, `uint`, `uvec2`, `uvec4`, `mat4`.
  - **Rejected field types:** `vec3`, `ivec3`, `uvec3`, and `bool` are rejected at compile time to prevent SPIR-V / MSL / DXIL packing mismatches. Pack 3-component colors into `vec4` (`float4`) or explicit scalars instead.
  - **Alignment & boundary checks:** Natural alignment is enforced (`4`B for scalars, `8`B for 2-component vectors, `16`B for 4-component vectors and `mat4`), and fields `<= 16` bytes must not cross a 16-byte `std140` boundary.
- Raw offset setters enforce natural alignment within the 256-byte buffer:
  - `set_uniform_float`: 4-byte aligned `byteOffset` (`0..252`).
  - `set_uniform_vec2`: 8-byte aligned `byteOffset` (`0..248`).
  - `set_uniform_vec4`: 16-byte aligned `byteOffset` (`0..240`, multiples of 16).
- In Lua `materials.set_uniform*`, passing a small integer `slot_or_offset` in `0..3` is treated as a `vec4` row index (`0 -> 0`, `1 -> 16`, `2 -> 32`, `3 -> 48`), while values `>= 4` are treated as exact byte offsets (`4, 8, 12, 16, ..., 252`). In C++ (`MaterialRegistry::SetUniform*`), `byteOffset` is always an exact byte offset.

#### Entrypoints (`main0` vs. `main`)

- SPIR-V (`.spv`), DXIL (`.dxil`), and WGSL (`.wgsl`) shaders use entrypoint `"main"`.
- Metal Shading Language (`.msl` / `.metallib`) shaders reserve `main` in C++/MSL and use entrypoint `"main0"` (the default output of `shadercross` / `spirv-cross --msl`).
- When `entrypoint` is omitted, `MaterialRegistry` reads it from `.shader.json` if present, otherwise selects `"main0"` for `.msl`/`.metallib` and `"main"` for `.spv`/`.dxil`.

---

### 3.2. Multi-Language Authoring Tiers

`octarine-shaderc` compiles fragment shaders from any of three authoring tiers into canonical SPIR-V, validates the SDL3 ABI and `std140` layout with vendored `SPIRV-Reflect` (and `spirv-val` when available), transpiles to target backends via `shadercross`, and emits a `.shader.json` reflection sidecar:

1. **Slang (recommended default - `.slang`, `.frag.slang`):**
   Pure Slang with full `slangd` LSP support (zero custom DSL or preprocessor macros). Import [`octarine.render2d`](../shaders/lib/octarine/render2d.slang), which provides `FragmentInput`, `u_sprite_tex`, `sampleSprite(uv)`, `luminance(rgb)`, `applyHitFlash(baseRgb, flashRgb, amount)`, `samplePaletteLut(lutTex, indexU, rowV)`, and `computePixelOutlineMask(uv, stepUv, eightWay, alphaThreshold)`:

   ```hlsl
   import octarine.render2d;

   [[vk::binding(0, 3)]]
   cbuffer TintBlock {
       float4 u_tint; // rgb = tint color, a = mix amount [0..1]
   };

   [shader("fragment")]
   float4 main(FragmentInput input) : SV_Target0 {
       float4 texel = sampleSprite(input.uv) * input.color;
       float3 rgb = lerp(texel.rgb, u_tint.rgb, saturate(u_tint.a));
       return float4(rgb, texel.a);
   }
   ```

2. **GLSL 450 (`.frag.glsl`, `.glsl`, `.frag`) & HLSL SM 6.0 (`.hlsl`, `.frag.hlsl`):**
   - GLSL shaders may optionally `#include "octarine_sdl3.glsl"` ([`shaders/lib/octarine_sdl3.glsl`](../shaders/lib/octarine_sdl3.glsl)) for `v_color`, `v_uv`, `o_color`, `u_sprite_tex`, `OCTARINE_EXTRA_SAMPLER(slot, name)`, `OCTARINE_UNIFORMS(Block)`, and `oct_sample_sprite` / `oct_luminance` / `oct_apply_hit_flash`.
   - HLSL shaders may optionally `#include "octarine_sdl3.hlsl"` ([`shaders/lib/octarine_sdl3.hlsl`](../shaders/lib/octarine_sdl3.hlsl)) for `FragmentInput`, `u_sprite_tex`, `u_sprite_sampler`, and `oct_*` helpers. HLSL compiles via `shadercross` (or `dxc` fallback).
   - Pre-compiled `.spv` inputs are also accepted for reflection and cross-compilation.

3. **Platform Overrides & Manual Manifests:**
   - **Paired override:** Place `<stem>.override.{msl,dxil,spv,wgsl}` beside your source shader. `octarine-shaderc` copies the override verbatim for that target (recording `"override": true` in `.shader.json`) while still transpiling all other targets.
   - **Standalone manual shader:** Author native backend binaries alongside a handwritten `<stem>.shader.json` and validate the manifest schema and alignment rules with `octarine-shaderc --validate-meta <path>.shader.json`.

---

### 3.3. Installing the Prebuilt Shader Toolchain & CI Setup

Engine and game developers do not need to build `slangc`, `shadercross`, `glslc`, or `spirv-val` from source. Install the self-contained prebuilt bundle from GitHub Releases in one command:

```bash
# macOS / Linux (installs into ~/.cache/octarine/shader-tools)
./scripts/install-shader-tools.sh

# Verify all required CLIs are discoverable
./scripts/install-shader-tools.sh --check
```

```powershell
# Windows (installs into %USERPROFILE%\.cache\octarine\shader-tools)
.\scripts\install-shader-tools.ps1
.\scripts\install-shader-tools.ps1 -Check
```

The bundle contains `octarine-shaderc`, `slangc`, `shadercross`, `glslc`, `spirv-val`, and optional `slangd` (plus required shared libraries). Options include `--version=latest|vX.Y.Z`, `--dest=<dir>`, `--repo=owner/name`, and `--from-upstream` (to fetch Slang directly when installing Vulkan SDK / `SDL_shadercross` manually).

**Automatic discovery (zero shell config required):** CMake (`OctarineShaders.cmake`), `octarine-shaderc`, and `ShaderHotReload` automatically search in order:
1. `OCTARINE_SHADERC_EXE` (CMake) / `OCTARINE_SHADERC` (env)
2. `OCTARINE_SHADER_TOOLS_DIR/bin` (and `OCTARINE_SHADER_TOOLS_DIR`)
3. `~/.cache/octarine/shader-tools/bin` (`%USERPROFILE%\.cache\octarine\shader-tools\bin` on Windows)
4. Local build output (`build/tools/octarine-shaderc/bin`) or `OCTARINE_SDK_DIR/bin`

**GitHub Actions CI:** Use the reusable composite action [`.github/actions/setup-shader-tools/action.yml`](../.github/actions/setup-shader-tools/action.yml) in engine or game workflows:

```yaml
- uses: Octarine-Club/octarine-engine/.github/actions/setup-shader-tools@v0.4.0
  with:
    version: latest   # or pinned release tag
    required: 'true'
```

This caches the platform bundle, adds `bin/` to `PATH`, and exports `OCTARINE_SHADER_TOOLS_DIR`, `OCTARINE_SHADERC`, and the `shaderc` step output.

---

### 3.4. `octarine-shaderc` CLI & CMake `octarine_compile_shaders`

[`tools/octarine-shaderc/`](../tools/octarine-shaderc/) is a standalone host-only CLI with zero compiler libraries linked into shipping engine binaries.

#### CLI Usage

```bash
octarine-shaderc [options] <input>
```

| Flag | Description |
|---|---|
| `--out-dir <dir>` | Output directory for compiled `.frag.<target>` binaries and `<stem>.shader.json`. |
| `--name <stem>` | Logical shader name (defaults to input filename stem). |
| `--targets <list>` | Comma-separated backend list: `spv,msl,dxil,wgsl` (default: `spv,msl,dxil`). |
| `-I <dir>` | Include / Slang module search path (repeatable). |
| `--depfile <path>` | Emit Makefile-style dependency file for Ninja/Make incremental rebuilds. |
| `--source-root <dir>` | Store `source` in `.shader.json` relative to `<dir>` for portable manifests. |
| `--merge-backends` | Preserve existing backend entries in `.shader.json` when compiling a subset of targets. |
| `--in-place` | Emit compiled outputs beside the input shader file. |
| `--validate-meta` | Validate a standalone manual `.shader.json` without SPIR-V input. |
| `--tool-dir <dir>` | Extra directory searched first for `slangc`/`glslc`/`dxc`/`shadercross`/`spirv-val`. |
| `--skip-validate` | Skip `spirv-val` (still runs `SPIRV-Reflect` ABI and `std140` checks). |

#### CMake Integration (`cmake/OctarineShaders.cmake`)

Include [`cmake/OctarineShaders.cmake`](../cmake/OctarineShaders.cmake) in your game's `CMakeLists.txt` to compile shaders with `DEPFILE` incremental rebuilds and per-platform backend defaults:

```cmake
include(OctarineShaders)

octarine_compile_shaders(
    TARGET my_game_shaders
    SOURCES
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/shaders/hit_flash.slang"
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/shaders/custom.shader.json"
    OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated_shaders"
    TARGETS spv msl dxil
    INCLUDE_DIRS "${OCTARINE_ENGINE_DIR}/shaders/lib"
)
```

- Pass `IN_PLACE` instead of `OUTPUT_DIR` to write outputs beside each source file.
- When `TARGETS` is omitted, `octarine_default_shader_targets` picks the active platform target (`APPLE -> msl`, `WIN32 -> dxil;spv`, `ANDROID` / Linux `-> spv`, `EMSCRIPTEN -> wgsl`).
- When `octarine-shaderc` is not installed, `octarine_compile_shaders` logs a status message and creates a no-op target so builds seamlessly reuse pre-committed binaries (set `-DOCTARINE_SHADERS_STRICT=ON` in CI to fail configure if `octarine-shaderc` is missing).

---

### 3.5. Asset Naming, `.shader.json`, Bake Pruning, and `.octpak` Packaging

Given a shader path stem such as `"shaders/palette_flash"`, `MaterialRegistry` loads `<stem>.shader.json` (if present), queries `SDL_GetGPUShaderFormats` on the active GPU device, and resolves backend binaries in priority order:

1. Metal (`.frag.msl`, `.msl`, `.frag.metallib`, `.metallib`)
2. Vulkan SPIR-V (`.frag.spv`, `.spv`)
3. D3D12 DXIL (`.frag.dxil`, `.dxil`)

> [!NOTE]
> SDL3's Metal GPU backend on macOS compiles `.frag.msl` source files in-process at runtime via `[MTLDevice newLibraryWithSource:...]`, so macOS development and verification require zero external Xcode `metallib` tools.

#### `AssetCatalog`, Bake Target Pruning, and `asset_bundle.pak`

- `AssetCatalog` classifies `.spv`, `.msl`, `.dxil`, `.metallib`, `.wgsl`, and `.shader.json` files as `AssetType::Shader` (`"shader"`).
- To prevent multi-backend companion files (`palette_flash.frag.msl`, `palette_flash.frag.spv`, `palette_flash.frag.dxil`, `palette_flash.shader.json`) from colliding on filename stem, `AssetType::Shader` entries are keyed in `AssetCatalog` by their full filename (`path.filename().string()`, or `meta.id` if overridden via a `.meta` sidecar).
- During `OctarineEngine <project> -m bake`, set `OCTARINE_SHADER_TARGETS` (comma- or semicolon-separated, e.g. `OCTARINE_SHADER_TARGETS=msl` on macOS or `OCTARINE_SHADER_TARGETS=dxil,spv` on Windows) to prune unused backend binaries from `asset_manifest.lua` and `asset_bundle.pak` while always retaining `.shader.json` manifests.

---

### 3.6. Live Shader Hot Reload (Dev Builds Only)

In non-shipped builds (`!OCTARINE_SHIPPED`), [`ShaderHotReload`](../src/Engine/ShaderHotReload.h) is polled automatically from `FrameLoop::PollHotReload` whenever hot reload is enabled:

- Watches both **source shaders** (`.slang`, `.glsl`, `.frag`, `.hlsl`) and **compiled artifacts** (`.shader.json`, `.frag.*`) for every loaded shader in `MaterialRegistry`.
- When a source file changes on disk, `ShaderHotReload` asynchronously spawns `octarine-shaderc` via `SDL_CreateProcessWithProperties`, targeting **only the active GPU backend** (`msl`, `dxil`, `wgsl`, or `spv`) for fast sub-second iteration.
- If `octarine-shaderc` is not installed, `ShaderHotReload` logs a one-time warning and continues watching compiled artifacts so external rebuilds still hot-reload cleanly.
- On completion, `MaterialRegistry::ReloadShader` swaps the `SDL_GPUShader*` and `ShaderReflection` **only if compilation and GPU creation succeed** (failed edits keep the previous working shader live). Matching uniform fields are preserved by `(name, type)` across all active materials, and their `SDL_GPURenderState` is marked dirty for lazy rebuild on the next draw.
- You can also trigger a manual reload from Lua via `materials.reload_shader(shader_id_or_handle)` (returns `false` in `OCTARINE_SHIPPED` builds).
- `ShaderHotReload` compiles out to a zero-cost stub under `-DOCTARINE_SHIPPED=ON`.

---

## 4. Built-In Reference Shaders

Two production-ready reference shaders live under [`shaders/`](../shaders/) with canonical Slang sources (`.slang`), Vulkan GLSL 450 (`.frag.glsl`), Metal Shading Language (`.frag.msl`), and reflection manifests (`.shader.json`).

### 4.1. `palette_flash` (`shaders/palette_flash.{slang,frag.glsl,frag.msl,shader.json}`)

Performs 2D palette LUT remapping (using the primary sprite's red channel `texel.r` as the horizontal U coordinate into an extra palette LUT texture at `lutRowV`) combined with a damage/hit-flash color mix and alpha cutoff discard.

- **Samplers (`samplers = 2`):**
  - Binding `0` (`primary`): `u_sprite_tex` (primary sprite texture, bound automatically by SDL).
  - Binding `1` (`extra_slot = 0` / `texture_0`): `u_palette_lut` (extra palette LUT texture).
- **Uniform Buffer Slot 0 (`PaletteFlashBlock`, 32 bytes / 2 `vec4` rows):**

| Byte Offset | Lua Row / Offset | Field Name (`vec4`) | Component | Description |
|---|---|---|---|---|
| `0..15` | `0` | `u_flash_color_amt` | `.rgb` (`x, y, z`) | Hit-flash RGB color (`0.0..1.0`). |
| | | | `.a` (`w`) | Hit-flash mix amount (`0.0` = no flash, `1.0` = solid flash color). |
| `16..31` | `16` (or slot `1`) | `u_lut_params` | `.x` | `lutRowV`: normalized V coordinate (`0.0..1.0`) selecting the palette row in `u_palette_lut`. |
| | | | `.y` | `lutBlend`: blend factor between original `texel.rgb` (`0.0`) and `lut_rgb` (`1.0`). |
| | | | `.z` | `alphaCutoff`: fragments with `texel.a <= alphaCutoff` are discarded to `vec4(0.0)`. |
| | | | `.w` | `pad0`: reserved padding (`0.0`). |

#### Copy-Pasteable Lua Example (`palette_flash`)

```lua
local sh_pal = materials.load_shader("palette_flash", "shaders/palette_flash")

-- Create base palette material (no flash) and a cloned hit-flash material
local mat_undead_base = materials.create(sh_pal, {
    textures = { u_palette_lut = "lut_undead" },
    params = {
        u_flash_color_amt = { 1.0, 1.0, 1.0, 0.0 },   -- 0% flash mix
        u_lut_params      = { 0.25, 1.0, 0.001, 0.0 }, -- row V=0.25, 100% LUT blend
    },
})

local mat_undead_flash = materials.clone(mat_undead_base)
materials.set_param(mat_undead_flash, "u_flash_color_amt", 1.0, 0.95, 0.8, 0.85) -- 85% warm white flash

set_sprite_material(skeleton_entity, mat_undead_flash)
```

---

### 4.2. `pixel_outline` (`shaders/pixel_outline.{slang,frag.glsl,frag.msl,shader.json}`)

Draws a 1-texel 4-way or 8-way outer pixel outline around transparent sprite boundaries (`center.a < 0.05` with neighbor `n_alpha >= 0.05`) plus an optional inner tint/glow over opaque interior pixels.

- **Samplers (`samplers = 1`):**
  - Binding `0` (`primary`): `u_sprite_tex` (primary sprite texture).
- **Uniform Buffer Slot 0 (`PixelOutlineBlock`, 32 bytes / 2 `vec4` rows):**

| Byte Offset | Lua Row / Offset | Field Name (`vec4`) | Component | Description |
|---|---|---|---|---|
| `0..15` | `0` | `u_outline_color` | `.rgb` (`x, y, z`) | Outline and inner-glow RGB color (`0.0..1.0`). |
| | | | `.a` (`w`) | Outline alpha multiplier (`0.0..1.0`). |
| `16..31` | `16` (or slot `1`) | `u_texel_params` | `.x` | `step_uv.x`: horizontal texel step (`1.0 / texture_width_px`). |
| | | | `.y` | `step_uv.y`: vertical texel step (`1.0 / texture_height_px`). |
| | | | `.z` | `eightWay`: `> 0.5` enables 8-neighbor diagonal outline sampling; `<= 0.5` uses 4-neighbor cardinal sampling. |
| | | | `.w` | `innerGlow`: interior tint mix factor (`0.0..1.0`). |

#### Copy-Pasteable Lua Example (`pixel_outline`)

```lua
local sh_out = materials.load_shader("pixel_outline", "shaders/pixel_outline")

local tex_w, tex_h = 32.0, 32.0
local mat_elite_outline = materials.create(sh_out, {
    params = {
        u_outline_color = { 1.0, 0.15, 0.1, 1.0 },                 -- crimson outline RGBA
        u_texel_params  = { 1.0 / tex_w, 1.0 / tex_h, 1.0, 0.15 }, -- 8-way outline + 15% inner glow
    },
})

set_sprite_material(elite_entity, mat_elite_outline)
```

---

## 5. Complete API Reference

### 5.1. Lua 5.5 API (`materials.*` and Sprite Helpers)

All material lifecycle, reflection, and uniform functions live on the global `materials` table installed by [`MaterialsModuleLuaBinding`](../src/Lua/Modules/MaterialsModuleLuaBinding.cpp).

#### Lifecycle & Query Functions

| Function | Returns | Description |
|---|---|---|
| `materials.is_supported()` | `boolean` | Returns `true` when the active `SDL_Renderer` is backed by an `SDL_GPUDevice` and the engine is not in headless or bake mode. |
| `materials.load_shader(shader_id, path_or_opts?, extra_opts?)` | `integer` | Loads (or returns an already-loaded) fragment shader by `shader_id` (`ShaderHandle`, `0` on failure). `path_or_opts` may be a path stem string (defaults to `shader_id`) or an options table `{ path?, samplers?, uniform_buffers?, entrypoint? }` (aliases `num_samplers`, `num_uniform_buffers`). When a `.shader.json` sidecar exists, omitted counts and entrypoint are auto-populated from reflection. |
| `materials.reload_shader(shader_id_or_handle)` | `boolean` | Dev-only: reloads a previously loaded shader and its `.shader.json` from disk, preserving matching `(name, type)` uniform fields on active materials. Always returns `false` in `OCTARINE_SHIPPED` builds. |
| `materials.create(shader_id_or_handle, opts?)` | `integer` | Allocates a material slot in `1..255` (`0` on capacity exhaustion or unknown shader). `shader_id_or_handle` must reference a shader registered via `materials.load_shader`. Optional `opts` supports reflection-driven `{ textures = { sampler_name = "asset_id", ... }, params = { field_name = val_or_table, ... } }` as well as raw slot keys `{ texture_0..3 = "asset_id", scale_mode_0..3 = "nearest"|"linear" }`. |
| `materials.clone(source_material_id)` | `integer` | Allocates a new material slot (`1..255`) copying the shader handle, extra sampler bindings, and uniform buffer bytes from `source_material_id` (`0` on failure). |
| `materials.destroy(material_id)` | `boolean` | Releases GPU render state and frees `material_id` (`1..255`) for reuse. If `material_id` was active or set as post-process, resets it to `0`. Returns `false` for `0` or already-destroyed slots. |
| `materials.clear()` | `nil` | Destroys all custom materials (`1..255`), resets post-process material to `0`, and resets all render layer default materials (`0..2047`) to `0`. Automatically called during scene unloads. |

#### Reflection-Driven Named Parameter Functions

Requires a `.shader.json` sidecar on the material's shader. Unknown names or type mismatches return `false` and log a once-per-`(shaderId, name)` throttled warning.

| Function | Returns | Description |
|---|---|---|
| `materials.set_param(material_id, name, val_or_x, y?, z?, w?)` | `boolean` | Type-checked setter by reflected uniform field name. Supports scalar (`float`/`int`/`uint`), 2- or 4-component positional args (`vec2`/`ivec2`/`uvec2`/`vec4`/`ivec4`/`uvec4`), or a Lua array table `{ ... }` (including 16-element tables for `mat4`). |
| `materials.set_param_texture(material_id, name, texture_asset_id, scale_mode?)` | `boolean` | Binds `texture_asset_id` to an extra sampler looked up by reflected sampler `name`. `scale_mode` is `"nearest"` (default) or `"linear"`. Pass `""` to deactivate. |

#### Raw Texture & Zero-Allocation Uniform Functions

| Function | Returns | Description |
|---|---|---|
| `materials.set_texture(material_id, slot_index, texture_asset_id, scale_mode?)` | `boolean` | Binds `texture_asset_id` to extra sampler `slot_index` (`0..3`, mapping to shader sampler binding `1..4`). `scale_mode` is `"nearest"` (default) or `"linear"`. Pass `""` to deactivate a slot. |
| `materials.set_uniform_float(material_id, slot_or_offset, v0)` | `boolean` | Writes 1 `float` (4 bytes) into uniform buffer slot 0. `slot_or_offset` in `0..3` maps to byte offset `slot * 16`; values `>= 4` are exact 4-byte-aligned byte offsets (`4..252`). |
| `materials.set_uniform_vec2(material_id, slot_or_offset, x, y)` | `boolean` | Writes 2 `float`s (8 bytes) into uniform buffer slot 0. Requires an 8-byte-aligned effective byte offset (`0..248`, or row index `0..3`). |
| `materials.set_uniform_vec4(material_id, slot_or_offset, x, y, z, w)` | `boolean` | Writes 4 `float`s (16 bytes) into uniform buffer slot 0. Requires a 16-byte-aligned effective byte offset (`0..240` in steps of 16, or row index `0..3`). |
| `materials.set_uniform(material_id, slot_or_offset, x, y?, z?, w?)` | `boolean` | Convenience dispatcher: calls `set_uniform_vec4` when `z` or `w` is provided, `set_uniform_vec2` when `y` is provided, or `set_uniform_float` when only `x` is provided. |
| `materials.set_uniform_block(material_id, f0, f1, ...)` | `boolean` | Writes up to 64 positional `float` arguments (up to 256 bytes) starting at byte offset `0` in a single call. |

#### Layer, Post-Process, and Entity Assignment

| Function / Property | Returns | Description |
|---|---|---|
| `materials.set_layer_material(layer, material_id)` | `nil` | Sets the default material ID (`0..255`, clamped) for render queue `layer` (`0..2047`). Commands submitted on `layer` with `materialId == 0` inherit this material. |
| `materials.get_layer_material(layer)` | `integer` | Returns the default material ID configured for `layer` (`0` if unset). |
| `materials.set_post_process(material_id)` | `nil` | Sets the fullscreen post-process material ID (`0..255`, `0` = disabled) applied when `Renderer::CompositeSceneToWindow` blits `scene_texture_` to the window backbuffer (and during `Renderer::CaptureScene`). |
| `materials.get_post_process()` | `integer` | Returns the active fullscreen post-process material ID (`0` if disabled). |
| `sprite = { ..., material_id = id }` | - | Spawn-time field on the `sprite` component table (`0..255`, default `0`). |
| `registry.get_sprite(entity).material_id` | `integer` | Read/write property on `sprite_component` usertype (clamped to `0..255`). |
| `set_sprite_material(entity, material_id)` | `nil` | Fast global helper in `EntityModuleLuaBinding` that sets `SpriteComponent::materialId` (clamped to `0..255`). |
| `get_sprite_material(entity)` | `integer` | Fast global helper that returns `SpriteComponent::materialId` (`0` if missing). |
| `square`/`circle`/`line`/`triangle`/`capsule = { ..., material_id = id }` | - | Spawn-time field on any primitive component table (`0..255`, default `0`). |
| `registry.get_<primitive>(entity).material_id` | `integer` | Read/write property on primitive component usertypes (`square`, `circle`, `line`, `triangle`, `capsule`, clamped to `0..255`). |
| `set_primitive_material(entity, material_id)` | `nil` | Fast global helper in `EntityModuleLuaBinding` that sets `materialId` on any attached primitive component (clamped to `0..255`). |
| `get_primitive_material(entity)` | `integer` | Fast global helper that returns `materialId` from the entity's primitive component (`0` if missing). |

---

### 5.2. C++ API Reference

#### `MaterialRegistry` ([`src/Renderer/MaterialRegistry.h`](../src/Renderer/MaterialRegistry.h)) & `ShaderReflection` ([`src/Renderer/ShaderReflection.h`](../src/Renderer/ShaderReflection.h))

Installed as a `Registry` singleton (`registry.Get<MaterialRegistry>()`) and exposed on `EngineContext::materials` and `Renderer::RenderPassContext::materials`:

```cpp
#include "Renderer/MaterialRegistry.h"

auto& matReg = registry.Get<MaterialRegistry>();
if (matReg.IsGpuSupported()) {
  // Auto-reads shaders/palette_flash.shader.json for sampler/UBO counts and field layout
  const MaterialRegistry::ShaderHandle sh = matReg.LoadShader("palette_flash", "shaders/palette_flash");
  const MaterialRegistry::MaterialId mat = matReg.CreateMaterial(sh);
  matReg.SetParamTexture(mat, "u_palette_lut", "lut_undead", SDL_SCALEMODE_NEAREST);
  matReg.SetParamVec4(mat, "u_flash_color_amt", 1.0f, 0.9f, 0.2f, 0.75f);
  matReg.SetParamVec4(mat, "u_lut_params", 0.5f, 1.0f, 0.001f, 0.0f);
}
```

Key C++ methods on `MaterialRegistry`:
- **Device & Lifecycle:** `IsGpuSupported()`, `GpuDevice()`, `Init(renderer, assets)`, `Shutdown()`, `DestroyAll()`, `ClearMaterials()`
- **Shader Loading, Reflection & Reload:**
  - `ShaderHandle LoadShader(const std::string& shaderId, const ShaderLoadOptions& opts)` (`numSamplers` and `numUniformBuffers` are `std::optional<std::uint32_t>`, auto-filled from `.shader.json` when unset)
  - `ShaderHandle LoadShader(const std::string& shaderId, const std::string& path)`
  - `ShaderHandle FindShader(const std::string& shaderId) const noexcept`
  - `const ShaderReflection* GetShaderReflection(ShaderHandle shader) const noexcept`
  - `const ShaderReflection* GetMaterialReflection(MaterialId id) const noexcept`
  - `std::size_t GetShaderCount() const noexcept`
  - `std::optional<ShaderWatchInfo> GetShaderWatchInfo(ShaderHandle shader) const`
  - `bool ReloadShader(ShaderHandle shader)` / `bool ReloadShader(const std::string& shaderId)`
- **Material Pool & Post-Process:**
  - `MaterialId CreateMaterial(ShaderHandle shader)` / `MaterialId CreateMaterial(const std::string& shaderId)`
  - `MaterialId CloneMaterial(MaterialId sourceId)` / `bool DestroyMaterial(MaterialId id) noexcept`
  - `bool IsValidMaterial(MaterialId id) const noexcept` / `ShaderHandle GetMaterialShader(MaterialId id) const noexcept`
  - `void SetPostProcessMaterial(MaterialId id) noexcept` / `MaterialId GetPostProcessMaterial() const noexcept`
- **Reflection-Driven Named Setters (type-checked, throttled mismatch warnings):**
  - `SetParamFloat`, `SetParamVec2`, `SetParamVec4`
  - `SetParamInt`, `SetParamIVec2`, `SetParamIVec4`
  - `SetParamUint`, `SetParamUVec2`, `SetParamUVec4`
  - `SetParamMat4(id, name, const float* m16)`
  - `SetParamTexture(id, name, textureAssetId, scaleMode = SDL_SCALEMODE_NEAREST)`
- **Raw Slot / Byte-Offset Setters (`kMaxUniformBytes = 256`):**
  - `SetMaterialTexture(id, extraSlotIndex, textureAssetId, scaleMode = SDL_SCALEMODE_NEAREST)`
  - `SetUniformFloat`, `SetUniformVec2`, `SetUniformVec4`, `SetUniformBytes`, `GetUniformBytes`
- **Render Binding:** `BindMaterial(SDL_Renderer* renderer, MaterialId id)` / `ResetMaterial(SDL_Renderer* renderer) noexcept`

#### `Renderer::ApplyFullscreenPass`, `RenderPassContext`, and `GameModuleHooks`

Native C++ game modules (`octarine_game_module`) can register post-scene render passes that run at the end of `Renderer::DrawQueue` while `scene_texture_` is bound, using `game_module::SetRenderPassHook` in [`src/Engine/GameModuleHooks.h`](../src/Engine/GameModuleHooks.h) and `Renderer::ApplyFullscreenPass` in [`src/Renderer/Renderer.h`](../src/Renderer/Renderer.h):

```cpp
#include "Engine/GameModuleHooks.h"
#include "Renderer/MaterialRegistry.h"
#include "Renderer/Renderer.h"

void RegisterCustomPasses(Registry& /*registry*/, Renderer& renderer) {
  renderer.AddPostScenePass([&renderer](const Renderer::RenderPassContext& ctx) {
    if (ctx.materials == nullptr || !ctx.materials->IsGpuSupported()) {
      return;
    }
    // Ping-pongs scene_texture_ through post_scene_texture_ with materialId applied
    const MaterialRegistry::MaterialId bloomMat = /* ... */;
    renderer.ApplyFullscreenPass(ctx.sdlRenderer, bloomMat);
  });
}

// Inside game_module::InstallSingletons or module startup:
game_module::SetRenderPassHook(&RegisterCustomPasses);
```

#### `TilemapSystem::SetYSortMaterial` and `TileLayerMesh::materialId`

- `TilemapSystem::SetYSortMaterial(std::uint8_t materialId)` / `GetYSortMaterial()` ([`src/Systems/TilemapSystem.h`](../src/Systems/TilemapSystem.h)) assigns a material ID to all Y-sorted tilemap prop/tile sprites emitted by `TilemapSystem`.
- Static chunk meshes (`octarine::tilemap::TileLayerMesh` in [`src/Tilemap/ChunkTemplate.h`](../src/Tilemap/ChunkTemplate.h)) carry `std::uint8_t materialId = 0;` which is forwarded to `RenderQueue::EmplaceTileChunk`.

---

## 6. Performance, Batching, and ImGui Safety

### Why Material IDs Are Pooled Instead of Per-Entity Lua Tables

In bullet-heaven scenes with 5,000 to 16,000+ active sprites, allocating or reading per-entity uniform tables in Lua every frame causes generational GC spikes and forces `SDL_SetGPURenderStateFragmentUniforms` to flush the GPU command batch on every entity. Octarine avoids both pitfalls:

1. **Shared Material Pool (`1..255`):** Games pre-allocate shared materials (for example, `mat_enemy_normal`, `mat_enemy_hit_flash`, `mat_elite_outline`) and assign `sprite.material_id` (`uint8_t`). Updating a material's uniform buffer once per frame updates every entity sharing that material ID with zero per-entity overhead.
2. **Per-Instance Variation via `color_mod` (`v_color`):** `SpriteComponent::colorMod` (`alpha` and RGB tint) is baked directly into `SDL_Vertex::color` and passed to the fragment shader as `v_color` without splitting `SDL_RenderGeometry` batches.
3. **Lazy Hot-Reload Rebuilds:** `MaterialRegistry::BindMaterial` tracks `AssetManager::TextureGeneration()` and only rebuilds `SDL_GPURenderState` when a bound extra texture is modified or hot-reloaded on disk.

### `RenderKey` 64-Bit Sort Key Layout & `mat_switches`

`RenderQueue::Sort()` performs a comparison-free 8-pass LSB radix sort over `RenderKey::sortKey` ([`src/Renderer/RenderKey.h`](../src/Renderer/RenderKey.h)):

| Bits | Width | Field | Ordering Role |
|---|---|---|---|
| `63..48` | 16 bits | `layer` | Outer render layer (`0..65535`). |
| `47..31` | 17 bits | `depthBand` | Biased Y-sort band (`+-1M` world pixels at 16 px default bands). |
| `30..23` | 8 bits | `materialId` | Clusters all draws sharing a material (`0..255`) within each `(layer, depthBand)`. |
| `22..19` | 4 bits | `type` | `RenderableType` (`SPRITE`, `TILE_CHUNK`, primitives, `TEXT`). |
| `18..16` | 3 bits | `blendMode` | Clusters same-blend runs (`Blend`, `Add`, `Mod`, `None`). |
| `15..0` | 16 bits | `batchKey` hash | Clusters same-texture (`SDL_Texture*`) runs within `(layer, depthBand, materialId, type, blendMode)`. |

`AnalyzeRenderQueue` ([`src/Renderer/RenderQueueStats.h`](../src/Renderer/RenderQueueStats.h)) and the `OctarineBenchmarks` suite (`Sys/RenderQueue/MaterialBatching`) report `materialSwitches` (`mat_switches` counter) alongside `draw_batches` and `tex_switches`. At 16,384 sprites across 4 alternating materials, radix sorting coalesces all 16,384 sprites into exactly 4 `SDL_RenderGeometry` batches with 3 material switches and zero heap allocations.

### `ImGui_ImplSDLRenderer3` Safety

`ImGui_ImplSDLRenderer3` renders debug overlays using standard `SDL_RenderGeometryRaw` calls on the same `SDL_Renderer*` created by `SDL_GPU_RENDERER`, but does not reset custom GPU render states on its own. Octarine enforces three automatic state resets every frame:

1. `Renderer::DrawQueue` calls `material_registry_->ResetMaterial(renderer)` (`SDL_SetGPURenderState(renderer, nullptr)`) immediately after flushing the final scene batch and again after running any `post_scene_passes_`.
2. `Renderer::CompositeSceneToWindow` resets `SDL_GPURenderState` to `nullptr` immediately after blitting `scene_texture_` with a post-process material.
3. `RenderDebugGUISystem::Render` defensively calls `SDL_SetGPURenderState(renderer, nullptr)` immediately before `ImGui_ImplSDLRenderer3_RenderDrawData`.

---

## 7. Troubleshooting & Visual Verification

### Troubleshooting Common Issues

- **`materials.create("my_shader")` returns `0`:**
  `CreateMaterial(const std::string&)` looks up an already-loaded shader via `FindShader(shaderId)` and does not auto-load unknown shader IDs. Call `materials.load_shader("my_shader", ...)` first and check that its returned handle is `> 0`.
- **`SDL_CreateGPUShader failed` or black/missing extra texture in shader:**
  Verify that `samplers` (`numSamplers`) equals `1 + K` (1 primary texture at binding 0 plus `K` extra material textures at bindings `1..K`). When a `.shader.json` sidecar is present, omit `samplers` so `MaterialRegistry` fills it automatically from reflection.
- **`set_uniform_vec2` or `set_uniform_vec4` returns `false`:**
  Check byte offset alignment and the 256-byte buffer limit (`kMaxUniformBytes = 256`). `set_uniform_vec2` requires an 8-byte aligned offset (`0..248`, or row index `0..3`), and `set_uniform_vec4` requires a 16-byte aligned offset (`0..240` in steps of 16, or row index `0..3`).
- **`materials.set_param` / `set_param_texture` returns `false` with a throttled warning:**
  Ensure the shader was loaded with a valid `.shader.json` sidecar, the field/sampler name matches the reflected identifier exactly, and the value's component count/type matches the reflected `ShaderUniformType`.
- **`octarine-shaderc` rejects a uniform field (`vec3`, `ivec3`, `uvec3`, `bool`):**
  3-component vectors and `bool` have divergent padding rules across SPIR-V, MSL, and DXIL. Replace them with `vec4`/`float4` (packing an extra parameter or `0.0` padding in `.w`) or explicit scalars.
- **Hot reload skips source recompilation or `octarine_compile_shaders` is a no-op:**
  Run `./scripts/install-shader-tools.sh --check` (or `.\scripts\install-shader-tools.ps1 -Check`) to verify `octarine-shaderc`, `slangc`, `shadercross`, `glslc`, and `spirv-val` are installed under `~/.cache/octarine/shader-tools` or `OCTARINE_SHADER_TOOLS_DIR`.
- **`materials.is_supported()` returns `false`:**
  Check startup logs for `Renderer backend override set to: standard` or `Headless mode enabled`. Ensure you are not passing `--headless`, `--renderer=standard`, `--renderer=software`, or `OCTARINE_GPU_RENDERER=0`.

### Visual Verification & Test Commands

Verify the offline shader toolchain bundle:

```bash
./scripts/install-shader-tools.sh --check
```

Run the shader runtime and offline pipeline unit/integration tests (`MaterialRegistry` lifecycle, 255-slot pool exhaustion/reuse, 256-byte `std140` alignment, `.shader.json` reflection & `SetParam*`, `octarine-shaderc` compilation/overrides, software fallback safety, `RenderKey` material sorting, and Lua `materials.*` round-trips):

```bash
ctest --test-dir build/player-debug -R "GpuRenderStateTest|ShaderPipelineTest" --output-on-failure
```

Run the 16,384-sprite material batching and radix sort benchmarks:

```bash
./build/player-release/bin/release/OctarineBenchmarks --benchmark_filter="BatchCoalescing|MaterialBatching|RenderQueueSort"
```

Visually inspect the GPU renderer backend and live shader compilation against the standard 2D fallback using `--dev-listen`:

```bash
# Launch with the SDL 3.4 GPU renderer backend (default)
./build/player-debug/bin/debug/OctarineEngine <project-dir> --renderer=gpu --dev-listen 47120

# Compare against the standard 2D renderer fallback (all shader/material calls safely no-op)
./build/player-debug/bin/debug/OctarineEngine <project-dir> --renderer=standard --dev-listen 47120
```
