# Shaders and Materials

Octarine Engine integrates with SDL 3.4's `SDL_GPURenderer` (`"gpu"`) and `SDL_GPURenderState` pipeline to support custom fragment shaders, multi-sampler material bindings, 16-byte aligned uniform buffers, per-layer material inheritance, and fullscreen post-processing passes while keeping all existing 2D sprite, UI, and tilemap APIs 100% backward-compatible.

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
- In headless or non-GPU fallback mode, `materials.load_shader` probes shader file existence via `AssetManager` and returns a non-zero stub handle, `materials.create` allocates valid material IDs (`1..255`), uniform updates write into the inline CPU buffer, and `BindMaterial` / `ResetMaterial` safely no-op.
- Material ID `0` always selects SDL's standard built-in 2D rendering pipeline.

---

## 2. Quick-Start Walkthrough in Lua

```lua
-- 1. Load a fragment shader (stem resolves to .frag.msl / .frag.spv / .frag.dxil per backend)
--    samplers = 1 (primary sprite texture) + 1 (extra LUT texture) = 2 total samplers
local sh_pal = materials.load_shader("palette_flash", {
    path = "shaders/palette_flash",
    samplers = 2,
    uniform_buffers = 1,
})

-- 2. Create a pooled material slot (returns an integer material_id in 1..255)
--    texture_0 binds to extra sampler slot 0 (shader sampler binding 1)
local mat_hit_flash = materials.create(sh_pal, {
    texture_0 = "lut_undead",
    scale_mode_0 = "nearest",
})

-- 3. Populate fragment uniform buffer slot 0 (std140 16-byte vec4 rows)
--    Row 0 (byte offset 0):  u_flash_color_amt = (R, G, B, flashMix)
--    Row 1 (byte offset 16): u_lut_params      = (lutRowV, lutBlend, alphaCutoff, pad0)
materials.set_uniform_vec4(mat_hit_flash, 0,  1.0, 0.9, 0.2, 0.75)
materials.set_uniform_vec4(mat_hit_flash, 16, 0.5, 1.0, 0.001, 0.0)

-- 4. Assign the material to a sprite at spawn time or dynamically at runtime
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

-- 5. Apply a default material to an entire render layer (entities with material_id == 0 inherit it)
materials.set_layer_material(2, mat_hit_flash)

-- 6. Or apply a material as a fullscreen post-process pass when compositing the scene texture
local sh_outline = materials.load_shader("pixel_outline", "shaders/pixel_outline")
local mat_post = materials.create(sh_outline)
materials.set_uniform_vec4(mat_post, 0,  1.0, 0.15, 0.1, 1.0)
materials.set_uniform_vec4(mat_post, 16, 1.0 / 640.0, 1.0 / 360.0, 1.0, 0.15)
materials.set_post_process(mat_post) -- pass 0 to disable
```

---

## 3. Authoring Custom Fragment Shaders for SDL3's GPU 2D Renderer

When `SDL_SetGPURenderState` is active on a textured draw (`SDL_RenderGeometry` or `SDL_RenderTexture`), SDL pairs your custom fragment shader with its built-in 2D textured vertex shader (`VERT_SHADER_TRI_TEXTURE`).

### Fragment Inputs and Output

| Stage Interface | GLSL 450 (`.frag.glsl` -> `.frag.spv`) | Metal Shading Language (`.frag.msl`) | HLSL / DXIL (`.frag.dxil`) | Description |
|---|---|---|---|---|
| Input 0 (`v_color`) | `layout(location = 0) in vec4 v_color;` | `float4 v_color [[user(locn0)]];` | `float4 v_color : COLOR0;` | Interpolated vertex color multiplied by `color_mod` / `alpha`. |
| Input 1 (`v_uv`) | `layout(location = 1) in vec2 v_uv;` | `float2 v_uv [[user(locn1)]];` | `float2 v_uv : TEXCOORD0;` | Normalized texture coordinates `[0..1]`. |
| Output 0 (`o_color`) | `layout(location = 0) out vec4 o_color;` | `float4 o_color [[color(0)]];` | `float4 o_color : SV_Target0;` | Output RGBA color written to the active render target. |

### Texture Sampler Slots & The `num_samplers = 1 + K` Rule

SDL3's GPU 2D renderer always binds the draw call's primary texture (the sprite texture, glyph atlas, or off-screen `scene_texture_`) to fragment sampler slot `0`. Extra textures bound on a material via `materials.set_texture(mat_id, extra_slot, tex_id)` (`extra_slot` in `0..3`) are bound starting at fragment sampler slot `1` (`1 + extra_slot`).

| Resource | SPIR-V (Vulkan) | MSL (Metal) | DXIL (D3D12) |
|---|---|---|---|
| Primary Sprite / Target Texture (Slot `0`) | `layout(set = 2, binding = 0) uniform sampler2D` | `[[texture(0)]]`, `[[sampler(0)]]` | `register(t0, space2)`, `register(s0, space2)` |
| Extra Material Texture `i` (`i = 0..3`, Slot `1 + i`) | `layout(set = 2, binding = 1 + i) uniform sampler2D` | `[[texture(1 + i)]]`, `[[sampler(1 + i)]]` | `register(t{1+i}, space2)`, `register(s{1+i}, space2)` |
| Fragment Uniform Buffer `0` | `layout(std140, set = 3, binding = 0) uniform Block` | `constant Block& u [[buffer(0)]]` | `cbuffer Block : register(b0, space3)` |

> [!IMPORTANT]
> When calling `materials.load_shader` (or `MaterialRegistry::LoadShader`), `samplers` (`numSamplers`) must equal the **total** number of fragment samplers declared by the shader (`1` primary texture + `K` extra material textures):
> - Primary sprite texture only (`K = 0`): `samplers = 1` (default).
> - Primary sprite texture + 1 extra LUT texture (`K = 1`): `samplers = 2`.
> - Maximum extra samplers per material: `K <= 4` (`MaterialRegistry::kMaxExtraSamplers = 4`, total `samplers <= 5`).

### Fragment Uniform Buffer Slot 0 & `std140` Alignment

When a custom `SDL_GPURenderState` is active, SDL skips its internal color-scale uniform push and gives fragment uniform buffer slot `0` entirely to the material:

- Each material owns a 64-byte inline uniform buffer (`MaterialRegistry::kMaxUniformBytes = 64`, enough for four `vec4` / `float4` rows or one `mat4`).
- Uniform blocks must obey `std140` / 16-byte alignment rules: pack parameters into `vec4` (`float4`) rows at byte offsets `0`, `16`, `32`, and `48` (avoid bare `vec3` fields).
- Sub-row scalar and pair writes enforce natural alignment:
  - `set_uniform_float`: 4-byte aligned `byteOffset` (`0, 4, 8, 12, ...`).
  - `set_uniform_vec2`: 8-byte aligned `byteOffset` (`0, 8, 16, 24, ...`).
  - `set_uniform_vec4`: 16-byte aligned `byteOffset` (`0, 16, 32, 48`).
- In the Lua `materials.set_uniform*` bindings, passing a small integer `slot_or_offset` in `0..3` is treated as a `vec4` row index (`0 -> 0`, `1 -> 16`, `2 -> 32`, `3 -> 48`), while values `>= 4` are treated as exact byte offsets (`4, 8, 12, 16, 20, ...`). In C++ (`MaterialRegistry::SetUniform*`), `byteOffset` is always an exact byte offset.

### Entrypoints (`main0` vs. `main`)

- SPIR-V (`.spv`) and DXIL (`.dxil`) shaders use entrypoint `"main"`.
- Metal Shading Language (`.msl` / `.metallib`) shaders reserve `main` in C++/MSL and use entrypoint `"main0"` (the default output of `spirv-cross --msl`).
- When `entrypoint` is omitted (empty), `MaterialRegistry` automatically selects `"main0"` for `.msl`/`.metallib` and `"main"` for `.spv`/`.dxil`.

### Asset Naming, CMake Compilation, and `.octpak` Packaging

Given a shader path stem such as `"shaders/palette_flash"`, `MaterialRegistry` queries `SDL_GetGPUShaderFormats` on the active GPU device and probes candidate extensions in priority order:

1. Metal (`.frag.msl`, `.msl`, `.frag.metallib`, `.metallib`)
2. Vulkan SPIR-V (`.frag.spv`, `.spv`)
3. D3D12 DXIL (`.frag.dxil`, `.dxil`)

> [!NOTE]
> SDL3's Metal GPU backend on macOS compiles `.frag.msl` source files in-process at runtime via `[MTLDevice newLibraryWithSource:...]`, so macOS development and verification require zero external Xcode `metallib` tools.

#### CMake `octarine_compile_shader` Helper

[`CMakeLists.txt`](../CMakeLists.txt) defines `octarine_compile_shader(<SHADER_STEM>)` and the custom target `octarine_shaders`:

- When `glslc` (from `shaderc`) is installed on the host, CMake compiles `shaders/<stem>.frag.glsl` into `shaders/<stem>.frag.spv` (`glslc -fshader-stage=frag -O`).
- When `spirv-cross` is also installed, CMake transpiles `shaders/<stem>.frag.spv` into `shaders/<stem>.frag.msl` (`spirv-cross --msl --msl-version 20100`).
- When `glslc` or `spirv-cross` is absent on the host, the build cleanly falls back to the pre-committed `.frag.msl` reference shaders under [`shaders/`](../shaders/).

#### `AssetCatalog` and `asset_bundle.pak` Packaging

`AssetCatalog` classifies `.spv`, `.msl`, `.dxil`, and `.metallib` files as `AssetType::Shader` (`"shader"`). To prevent multi-backend companion files (`palette_flash.frag.msl`, `palette_flash.frag.spv`, `palette_flash.frag.dxil`) from colliding on filename stem, `AssetType::Shader` entries are keyed in `AssetCatalog` by their full filename (`path.filename().string()`, or `meta.id` if overridden via a `.meta` sidecar). During `OctarineEngine <project> -m bake` and CPack packaging, all discovered shader binaries are emitted into `asset_manifest.lua`, packed and encrypted into `asset_bundle.pak`, and streamed at runtime via `AssetManager::OpenAssetIO`.

---

## 4. Built-In Reference Shaders

Two production-ready reference shaders live under [`shaders/`](../shaders/) in both Vulkan GLSL 450 (`.frag.glsl`) and Metal Shading Language (`.frag.msl`).

### 4.1. `palette_flash` (`shaders/palette_flash.frag.{glsl,msl}`)

Performs 2D palette LUT remapping (using the primary sprite's red channel `texel.r` as the horizontal U coordinate into an extra palette LUT texture at `lutRowV`) combined with a damage/hit-flash color mix and alpha cutoff discard.

- **Samplers (`samplers = 2`):**
  - Binding `0`: `u_sprite_tex` (primary sprite texture, bound automatically by SDL).
  - Binding `1` (`extraSlotIndex = 0` / `texture_0`): `u_palette_lut` (extra palette LUT texture).
- **Uniform Buffer Slot 0 (`PaletteFlashBlock`, 32 bytes / 2 `vec4` rows):**

| Byte Offset | Lua Row / Offset | GLSL Field | Component | Description |
|---|---|---|---|---|
| `0..15` | `0` | `vec4 u_flash_color_amt` | `.rgb` (`x, y, z`) | Hit-flash RGB color (`0.0..1.0`). |
| | | | `.a` (`w`) | Hit-flash mix amount (`0.0` = no flash, `1.0` = solid flash color). |
| `16..31` | `16` (or slot `1`) | `vec4 u_lut_params` | `.x` | `lutRowV`: normalized V coordinate (`0.0..1.0`) selecting the palette row in `u_palette_lut`. |
| | | | `.y` | `lutBlend`: blend factor between original `texel.rgb` (`0.0`) and `lut_rgb` (`1.0`). |
| | | | `.z` | `alphaCutoff`: fragments with `texel.a <= alphaCutoff` are discarded to `vec4(0.0)`. |
| | | | `.w` | `pad0`: reserved padding (`0.0`). |

#### Copy-Pasteable Lua Example (`palette_flash`)

```lua
local sh_pal = materials.load_shader("palette_flash", {
    path = "shaders/palette_flash",
    samplers = 2,
    uniform_buffers = 1,
})

-- Create base palette material (no flash) and a cloned hit-flash material
local mat_undead_base = materials.create(sh_pal, {
    texture_0 = "lut_undead",
    scale_mode_0 = "nearest",
})
materials.set_uniform_vec4(mat_undead_base, 0,  1.0, 1.0, 1.0, 0.0)   -- 0% flash mix
materials.set_uniform_vec4(mat_undead_base, 16, 0.25, 1.0, 0.001, 0.0) -- row V=0.25, 100% LUT blend

local mat_undead_flash = materials.clone(mat_undead_base)
materials.set_uniform_vec4(mat_undead_flash, 0, 1.0, 0.95, 0.8, 0.85) -- 85% warm white flash

set_sprite_material(skeleton_entity, mat_undead_flash)
```

---

### 4.2. `pixel_outline` (`shaders/pixel_outline.frag.{glsl,msl}`)

Draws a 1-texel 4-way or 8-way outer pixel outline around transparent sprite boundaries (`center.a < 0.05` with neighbor `n_alpha >= 0.05`) plus an optional inner tint/glow over opaque interior pixels.

- **Samplers (`samplers = 1`):**
  - Binding `0`: `u_sprite_tex` (primary sprite texture).
- **Uniform Buffer Slot 0 (`PixelOutlineBlock`, 32 bytes / 2 `vec4` rows):**

| Byte Offset | Lua Row / Offset | GLSL Field | Component | Description |
|---|---|---|---|---|
| `0..15` | `0` | `vec4 u_outline_color` | `.rgb` (`x, y, z`) | Outline and inner-glow RGB color (`0.0..1.0`). |
| | | | `.a` (`w`) | Outline alpha multiplier (`0.0..1.0`). |
| `16..31` | `16` (or slot `1`) | `vec4 u_texel_params` | `.x` | `step_uv.x`: horizontal texel step (`1.0 / texture_width_px`). |
| | | | `.y` | `step_uv.y`: vertical texel step (`1.0 / texture_height_px`). |
| | | | `.z` | `eightWay`: `> 0.5` enables 8-neighbor diagonal outline sampling; `<= 0.5` uses 4-neighbor cardinal sampling. |
| | | | `.w` | `innerGlow`: interior tint mix factor (`0.0..1.0`). |

#### Copy-Pasteable Lua Example (`pixel_outline`)

```lua
local sh_out = materials.load_shader("pixel_outline", {
    path = "shaders/pixel_outline",
    samplers = 1,
    uniform_buffers = 1,
})

local mat_elite_outline = materials.create(sh_out)
local tex_w, tex_h = 32.0, 32.0
materials.set_uniform_vec4(mat_elite_outline, 0,  1.0, 0.15, 0.1, 1.0)                 -- crimson outline RGBA
materials.set_uniform_vec4(mat_elite_outline, 16, 1.0 / tex_w, 1.0 / tex_h, 1.0, 0.15) -- 8-way outline + 15% inner glow

set_sprite_material(elite_entity, mat_elite_outline)
```

---

## 5. Complete API Reference

### 5.1. Lua 5.5 API (`materials.*` and Sprite Helpers)

All material lifecycle and uniform functions live on the global `materials` table installed by [`MaterialsModuleLuaBinding`](../src/Lua/Modules/MaterialsModuleLuaBinding.cpp).

#### Lifecycle & Query Functions

| Function | Returns | Description |
|---|---|---|
| `materials.is_supported()` | `boolean` | Returns `true` when the active `SDL_Renderer` is backed by an `SDL_GPUDevice` and the engine is not in headless or bake mode. |
| `materials.load_shader(shader_id, path_or_opts?, extra_opts?)` | `integer` | Loads (or returns an already-loaded) fragment shader by `shader_id` (`ShaderHandle`, `0` on failure). `path_or_opts` may be a path stem string (defaults to `shader_id`, or `"shaders/" .. shader_id` if empty) or an options table `{ path = "...", samplers = 1, uniform_buffers = 1, entrypoint = "" }` (aliases `num_samplers`, `num_uniform_buffers` also accepted). |
| `materials.create(shader_id_or_handle, opts?)` | `integer` | Allocates a material slot in `1..255` (`0` on capacity exhaustion or unknown shader). Note: `shader_id_or_handle` must reference a shader previously registered via `materials.load_shader`. Optional `opts` table binds initial extra textures: `{ texture_0 = "asset_id", scale_mode_0 = "nearest"|"linear", ... }` for slots `0..3`. |
| `materials.clone(source_material_id)` | `integer` | Allocates a new material slot (`1..255`) copying the shader handle, extra sampler bindings, and uniform buffer bytes from `source_material_id` (`0` on failure). |
| `materials.destroy(material_id)` | `boolean` | Releases GPU render state and frees `material_id` (`1..255`) for reuse. If `material_id` was active or set as post-process, resets it to `0`. Returns `false` for `0` or already-destroyed slots. |
| `materials.clear()` | `nil` | Destroys all custom materials (`1..255`), resets post-process material to `0`, and resets all render layer default materials (`0..2047`) to `0`. Automatically called during scene unloads. |

#### Texture & Zero-Allocation Uniform Functions

| Function | Returns | Description |
|---|---|---|
| `materials.set_texture(material_id, slot_index, texture_asset_id, scale_mode?)` | `boolean` | Binds `texture_asset_id` to extra sampler `slot_index` (`0..3`, mapping to shader sampler binding `1..4`). `scale_mode` is `"nearest"` (default) or `"linear"`. Pass `""` to deactivate a slot. |
| `materials.set_uniform_float(material_id, slot_or_offset, v0)` | `boolean` | Writes 1 `float` (4 bytes) into uniform buffer slot 0. `slot_or_offset` in `0..3` maps to byte offset `slot * 16`; values `>= 4` are exact 4-byte-aligned byte offsets (`0..60`). |
| `materials.set_uniform_vec2(material_id, slot_or_offset, x, y)` | `boolean` | Writes 2 `float`s (8 bytes) into uniform buffer slot 0. Requires an 8-byte-aligned effective byte offset (`0..56`, or row index `0..3`). |
| `materials.set_uniform_vec4(material_id, slot_or_offset, x, y, z, w)` | `boolean` | Writes 4 `float`s (16 bytes) into uniform buffer slot 0. Requires a 16-byte-aligned effective byte offset (`0, 16, 32, 48`, or row index `0..3`). |
| `materials.set_uniform(material_id, slot_or_offset, x, y?, z?, w?)` | `boolean` | Convenience dispatcher: calls `set_uniform_vec4` when `z` or `w` is provided, `set_uniform_vec2` when `y` is provided, or `set_uniform_float` when only `x` is provided. |
| `materials.set_uniform_block(material_id, f0, f1, ...)` | `boolean` | Writes up to 16 positional `float` arguments (up to 64 bytes) starting at byte offset `0` in a single call. |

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

---

### 5.2. C++ API Reference

#### `MaterialRegistry` ([`src/Renderer/MaterialRegistry.h`](../src/Renderer/MaterialRegistry.h))

Installed as a `Registry` singleton (`registry.Get<MaterialRegistry>()`) and exposed on `EngineContext::materials` and `Renderer::RenderPassContext::materials`:

```cpp
#include "Renderer/MaterialRegistry.h"

auto& matReg = registry.Get<MaterialRegistry>();
if (matReg.IsGpuSupported()) {
  ShaderLoadOptions opts{};
  opts.path = "shaders/palette_flash";
  opts.numSamplers = 2;       // 1 primary + 1 extra
  opts.numUniformBuffers = 1;

  const MaterialRegistry::ShaderHandle sh = matReg.LoadShader("palette_flash", opts);
  const MaterialRegistry::MaterialId mat = matReg.CreateMaterial(sh);
  matReg.SetMaterialTexture(mat, /*extraSlotIndex=*/0, "lut_undead", SDL_SCALEMODE_NEAREST);
  matReg.SetUniformVec4(mat, /*byteOffset=*/0,  1.0f, 0.9f, 0.2f, 0.75f);
  matReg.SetUniformVec4(mat, /*byteOffset=*/16, 0.5f, 1.0f, 0.001f, 0.0f);
}
```

Key C++ methods on `MaterialRegistry`:
- `bool IsGpuSupported() const noexcept` / `SDL_GPUDevice* GpuDevice() const noexcept`
- `ShaderHandle LoadShader(const std::string& shaderId, const ShaderLoadOptions& opts)`
- `ShaderHandle LoadShader(const std::string& shaderId, const std::string& path)`
- `ShaderHandle FindShader(const std::string& shaderId) const noexcept`
- `MaterialId CreateMaterial(ShaderHandle shader)` / `MaterialId CreateMaterial(const std::string& shaderId)`
- `MaterialId CloneMaterial(MaterialId sourceId)` / `bool DestroyMaterial(MaterialId id) noexcept`
- `bool IsValidMaterial(MaterialId id) const noexcept` / `ShaderHandle GetMaterialShader(MaterialId id) const noexcept`
- `void ClearMaterials() noexcept` / `void DestroyAll() noexcept`
- `void SetPostProcessMaterial(MaterialId id) noexcept` / `MaterialId GetPostProcessMaterial() const noexcept`
- `bool SetMaterialTexture(MaterialId id, std::uint32_t extraSlotIndex, const std::string& textureAssetId, SDL_ScaleMode scaleMode = SDL_SCALEMODE_NEAREST)`
- `bool SetUniformFloat(MaterialId id, std::uint32_t byteOffset, float v0) noexcept` (4-byte aligned `byteOffset`)
- `bool SetUniformVec2(MaterialId id, std::uint32_t byteOffset, float x, float y) noexcept` (8-byte aligned `byteOffset`)
- `bool SetUniformVec4(MaterialId id, std::uint32_t byteOffset, float x, float y, float z, float w) noexcept` (16-byte aligned `byteOffset`)
- `bool SetUniformBytes(MaterialId id, std::uint32_t byteOffset, const void* data, std::uint32_t size) noexcept`
- `const std::uint8_t* GetUniformBytes(MaterialId id, std::uint32_t* outSize = nullptr) const noexcept`
- `void BindMaterial(SDL_Renderer* renderer, MaterialId id)` / `void ResetMaterial(SDL_Renderer* renderer) noexcept`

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
  Verify that `samplers` (`numSamplers`) passed to `materials.load_shader` equals `1 + K` (1 primary texture at binding 0 plus `K` extra material textures at bindings `1..K`). If your shader samples `u_palette_lut` at binding 1, you must pass `samplers = 2`.
- **`set_uniform_vec2` or `set_uniform_vec4` returns `false`:**
  Check byte offset alignment and the 64-byte buffer limit (`kMaxUniformBytes = 64`). `set_uniform_vec2` requires an 8-byte aligned offset (`0, 8, 16, ...` or row index `0..3`), and `set_uniform_vec4` requires a 16-byte aligned offset (`0, 16, 32, 48` or row index `0..3`).
- **`materials.is_supported()` returns `false`:**
  Check startup logs for `Renderer backend override set to: standard` or `Headless mode enabled`. Ensure you are not passing `--headless`, `--renderer=standard`, `--renderer=software`, or `OCTARINE_GPU_RENDERER=0`.

### Visual Verification & Test Commands

Run the unit and integration test suite (verifies `MaterialRegistry` lifecycle, 255-slot pool exhaustion/reuse, `std140` alignment rules, software fallback safety, `RenderKey` material sorting, and Lua `materials.*` round-trips):

```bash
ctest --test-dir build/player-debug -R GpuRenderStateTest --output-on-failure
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
