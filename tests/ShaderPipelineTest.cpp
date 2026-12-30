// Automated verification gate (AC6) for Octarine Engine's multi-language shader pipeline:
// - AssetCatalog per-platform shader target filtering (.shader.json always retained)
// - octarine-shaderc --validate-meta rejection of vec3, bool, misaligned vec2, and >256B UBOs
// - Lua reflection-driven materials.set_param / create({ params, textures }) / reload_shader
// - ShaderHotReload mtime reload of updated .shader.json
// - Gated live Slang/GLSL/HLSL reflection parity & .override.msl substitution when SDK CLIs exist

#include <SDL3/SDL.h>

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <sol/sol.hpp>
#include <string>
#include <thread>
#include <vector>

#if !defined(_WIN32)
#include <sys/stat.h>
#endif

#include "AssetManager/AssetCatalog.h"
#include "AssetManager/AssetManager.h"
#include "ECS/Registry.h"
#include "Engine/EngineBootstrap.h"
#include "Engine/ShaderHotReload.h"
#include "Game/EngineContext.h"
#include "Game/Game.h"
#include "Game/GameConfig.h"
#include "General/EnvVar.h"
#include "General/Logger.h"
#include "Lua/Bindings/RegisterAllBindings.h"
#include "Lua/Modules/RegisterAllModules.h"
#include "Renderer/MaterialPlan.h"
#include "Renderer/MaterialRegistry.h"
#include "Systems/ScriptSystem.h"
#include "TestHarness.h"

namespace {
using octarine::test::Check;
using octarine::test::CheckEq;

namespace fs = std::filesystem;

void WriteFile(const fs::path& p, const std::string& body) {
  std::error_code ec;
  fs::create_directories(p.parent_path(), ec);
  std::ofstream out(p, std::ios::binary);
  out << body;
}

std::string FindShaderc() {
  std::error_code ec;
  if (const auto env = octarine::GetEnvOpt("OCTARINE_SHADERC"); env.has_value() && fs::is_regular_file(*env, ec)) {
    return *env;
  }
  const std::vector<fs::path> candidates = {
      fs::path("build/tools/octarine-shaderc/bin/octarine-shaderc"),
      fs::path("../tools/octarine-shaderc/bin/octarine-shaderc"),
      fs::path("../../../build/tools/octarine-shaderc/bin/octarine-shaderc"),
      fs::path("build/tools/octarine-shaderc/bin/octarine-shaderc.exe"),
  };
  for (const auto& c : candidates) {
    if (fs::is_regular_file(c, ec)) return fs::weakly_canonical(c, ec).string();
  }
  return {};
}

class ScopedEnvVar {
 public:
  ScopedEnvVar(std::string name, const std::optional<std::string>& newVal) : name_(std::move(name)) {
    prev_ = octarine::GetEnvOpt(name_.c_str());
    Set(newVal);
  }
  ~ScopedEnvVar() { Set(prev_); }
  ScopedEnvVar(const ScopedEnvVar&) = delete;
  ScopedEnvVar& operator=(const ScopedEnvVar&) = delete;

 private:
  void Set(const std::optional<std::string>& val) const {
#if defined(_WIN32)
    _putenv_s(name_.c_str(), val.has_value() ? val->c_str() : "");
#else
    if (val.has_value()) {
      setenv(name_.c_str(), val->c_str(), 1);
    } else {
      unsetenv(name_.c_str());
    }
#endif
  }

  std::string name_;
  std::optional<std::string> prev_;
};

bool ProbeToolInDir(const fs::path& dir, const std::string& name) {
  if (dir.empty()) return false;
  std::error_code ec;
#if defined(_WIN32)
  if (fs::is_regular_file(dir / (name + ".exe"), ec)) return true;
#endif
  return fs::is_regular_file(dir / name, ec);
}

bool HasShaderToolOnPath(const std::string& name) {
  const auto pathEnv = octarine::GetEnvOpt("PATH");
  if (!pathEnv.has_value() || pathEnv->empty()) return false;
#if defined(_WIN32)
  constexpr char kSep = ';';
#else
  constexpr char kSep = ':';
#endif
  const std::string& raw = *pathEnv;
  std::size_t pos = 0;
  while (pos <= raw.size()) {
    const std::size_t next = raw.find(kSep, pos);
    const std::string dir = raw.substr(pos, (next == std::string::npos) ? std::string::npos : (next - pos));
    if (ProbeToolInDir(dir, name)) return true;
    if (next == std::string::npos) break;
    pos = next + 1;
  }
  return false;
}

bool HasShaderTool(const std::string& name, const fs::path& shadercDir) {
  if (ProbeToolInDir(shadercDir, name)) return true;
  if (const auto envDir = octarine::GetEnvOpt("OCTARINE_SHADER_TOOLS_DIR"); envDir.has_value() && !envDir->empty()) {
    if (ProbeToolInDir(*envDir, name) || ProbeToolInDir(fs::path(*envDir) / "bin", name)) return true;
  }
#if defined(_WIN32)
  const auto home = octarine::GetEnvOpt("USERPROFILE");
#else
  const auto home = octarine::GetEnvOpt("HOME");
#endif
  if (home.has_value() && !home->empty()) {
    const fs::path cacheDir = fs::path(*home) / ".cache" / "octarine" / "shader-tools";
    if (ProbeToolInDir(cacheDir / "bin", name) || ProbeToolInDir(cacheDir, name)) return true;
  }
  if (const auto vulkanSdk = octarine::GetEnvOpt("VULKAN_SDK"); vulkanSdk.has_value() && !vulkanSdk->empty()) {
    if (ProbeToolInDir(fs::path(*vulkanSdk) / "bin", name)) return true;
  }
  return HasShaderToolOnPath(name);
}

int RunCli(const std::vector<std::string>& args) {
  std::vector<const char*> cArgs;
  cArgs.reserve(args.size() + 1);
  for (const auto& a : args) cArgs.push_back(a.c_str());
  cArgs.push_back(nullptr);
  SDL_Process* proc = SDL_CreateProcess(cArgs.data(), false);
  if (!proc) return -1;
  int code = -1;
  SDL_WaitProcess(proc, true, &code);
  SDL_DestroyProcess(proc);
  return code;
}

void TestCatalogPlatformShaderFilter() {
  std::cout << "[ShaderPipeline: AssetCatalog::FilterShaderTargets]\n";
  const fs::path dir = fs::temp_directory_path() / "oct_shader_filter_test";
  std::error_code ec;
  fs::remove_all(dir, ec);
  WriteFile(dir / "shaders" / "fx.frag.spv", "spv");
  WriteFile(dir / "shaders" / "fx.frag.msl", "msl");
  WriteFile(dir / "shaders" / "fx.frag.dxil", "dxil");
  WriteFile(dir / "shaders" / "fx.override.msl", "// compile-time override input");
  WriteFile(dir / "shaders" / "fx.shader.json", R"({"schema_version":1,"name":"fx"})");
  WriteFile(dir / "sprites" / "hero.override.png", "png");

  sol::state lua;
  AssetCatalog cat;
  Check(cat.ScanFilesystem(dir.string(), lua, std::nullopt), "ScanFilesystem succeeds");
  CheckEq(cat.Size(), static_cast<std::size_t>(5), "4 runtime shader artifacts + non-shader .override.png discovered");
  Check(!cat.Contains("fx.override.msl"), "compile-time .override.msl excluded from AssetCatalog");
  Check(cat.Contains("hero.override"), "non-shader .override.png retained in AssetCatalog");
  const std::size_t pruned = cat.FilterShaderTargets({"spv"});
  CheckEq(pruned, static_cast<std::size_t>(2), "Android filter removes msl and dxil");
  Check(cat.Contains("fx.frag.spv"), "spv retained");
  Check(cat.Contains("fx.shader.json"), ".shader.json sidecar retained");
  Check(!cat.Contains("fx.frag.msl") && !cat.Contains("fx.frag.dxil"), "msl and dxil pruned");
  fs::remove_all(dir, ec);
}

void TestShadercValidateMetaRejections() {
  const std::string shaderc = FindShaderc();
  if (shaderc.empty()) {
    std::cout << "[ShaderPipeline: SKIPPED octarine-shaderc CLI tests (binary not found)]\n";
    return;
  }
  std::cout << "[ShaderPipeline: octarine-shaderc --validate-meta]\n";
  const fs::path dir = fs::temp_directory_path() / "oct_shaderc_meta_test";
  std::error_code ec;
  fs::remove_all(dir, ec);

  const fs::path valid = dir / "ok.shader.json";
  const fs::path badVec3 = dir / "bad_vec3.shader.json";
  const fs::path badBool = dir / "bad_bool.shader.json";
  const fs::path badAlign = dir / "bad_align.shader.json";
  const fs::path badSize = dir / "bad_size.shader.json";
  const fs::path badTypes = dir / "bad_types.shader.json";

  WriteFile(
      valid,
      R"({"schema_version":1,"name":"ok","resources":{"num_samplers":1,"num_uniform_buffers":1},"uniform_buffers":[{"size":16,"fields":[{"name":"a","type":"float","offset":0,"size":4},{"name":"b","type":"vec2","offset":8,"size":8}]}]})");
  WriteFile(
      badVec3,
      R"({"schema_version":1,"name":"v3","resources":{"num_samplers":1,"num_uniform_buffers":1},"uniform_buffers":[{"size":16,"fields":[{"name":"c","type":"vec3","offset":0,"size":12}]}]})");
  WriteFile(
      badBool,
      R"({"schema_version":1,"name":"bl","resources":{"num_samplers":1,"num_uniform_buffers":1},"uniform_buffers":[{"size":16,"fields":[{"name":"flag","type":"bool","offset":0,"size":4}]}]})");
  WriteFile(
      badAlign,
      R"({"schema_version":1,"name":"al","resources":{"num_samplers":1,"num_uniform_buffers":1},"uniform_buffers":[{"size":16,"fields":[{"name":"b","type":"vec2","offset":4,"size":8}]}]})");
  WriteFile(
      badSize,
      R"({"schema_version":1,"name":"sz","resources":{"num_samplers":1,"num_uniform_buffers":1},"uniform_buffers":[{"size":272,"fields":[]}]})");
  WriteFile(
      badTypes,
      R"({"schema_version":"1","name":42,"resources":{"num_samplers":"2","num_uniform_buffers":null},"uniform_buffers":[{"size":"bad","fields":[{"name":7,"type":true,"offset":"0","size":null}]}]})");

  CheckEq(RunCli({shaderc, "--validate-meta", valid.string()}), 0, "valid std140 float+vec2 manifest passes");
  Check(RunCli({shaderc, "--validate-meta", badVec3.string()}) != 0, "vec3 field rejected");
  Check(RunCli({shaderc, "--validate-meta", badBool.string()}) != 0, "bool field rejected");
  Check(RunCli({shaderc, "--validate-meta", badAlign.string()}) != 0, "unaligned vec2 rejected");
  Check(RunCli({shaderc, "--validate-meta", badSize.string()}) != 0, ">256B uniform block rejected");
  CheckEq(RunCli({shaderc, "--validate-meta", badTypes.string()}), 1,
          "wrongly typed JSON fields rejected cleanly without crash");
  fs::remove_all(dir, ec);
}

std::string ReadTextFile(const fs::path& p) {
  std::ifstream in(p, std::ios::binary);
  if (!in) return {};
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

fs::path FindEngineShadersLib() {
  std::error_code ec;
  const std::vector<fs::path> candidates = {
      fs::path("shaders/lib"),
      fs::path("../shaders/lib"),
      fs::path("../../shaders/lib"),
      fs::path("../../../shaders/lib"),
  };
  for (const auto& c : candidates) {
    if (fs::is_regular_file(c / "octarine_sdl3.hlsl", ec)) return fs::weakly_canonical(c, ec);
  }
  return {};
}

void TestShadercHlslDepfileAndPortableMeta() {
  const std::string shaderc = FindShaderc();
  const fs::path engineLib = FindEngineShadersLib();
  if (shaderc.empty() || engineLib.empty() || !HasShaderTool("shadercross", fs::path(shaderc).parent_path())) {
    std::cout
        << "[ShaderPipeline: SKIPPED HLSL/portable-meta CLI tests (shaderc, shaders/lib, or shadercross not found)]\n";
    return;
  }
  std::cout << "[ShaderPipeline: HLSL multi-include, depfile, --source-root, --merge-backends]\n";
  const fs::path dir = fs::temp_directory_path() / "oct_shaderc_hlsl_portable_test";
  std::error_code ec;
  fs::remove_all(dir, ec);

  const fs::path hlslSrc = dir / "shaders" / "tint_post.hlsl";
  const fs::path projectLib = dir / "shaders" / "lib";
  const fs::path outDir = dir / "out";
  const fs::path depFile = dir / "deps" / "tint_post.d";
  fs::create_directories(projectLib, ec);
  WriteFile(projectLib / "local_helper.hlsl", "float3 ApplyBoost(float3 rgb, float s) { return rgb * s; }\n");
  WriteFile(hlslSrc, R"(
#include "octarine_sdl3.hlsl"
#include "local_helper.hlsl"

cbuffer TintParams : register(b0, space3) {
    float4 u_tint;
};

float4 main(FragmentInput input) : SV_Target0 {
    float4 texel = oct_sample_sprite(input.uv) * input.color;
    float3 boosted = ApplyBoost(texel.rgb, 1.0);
    return float4(lerp(boosted, u_tint.rgb, saturate(u_tint.a)), texel.a);
}
)");

  const int rc = RunCli({shaderc, "--name", "tint_post", "--out-dir", outDir.string(), "--targets", "spv,msl,dxil",
                         "--depfile", depFile.string(), "--source-root", dir.string(), "-I", projectLib.string(), "-I",
                         engineLib.string(), hlslSrc.string()});
  CheckEq(rc, 0, "HLSL shader with 2 -I dirs compiles to spv/msl/dxil");
  const std::string depBody = ReadTextFile(depFile);
  Check(!depBody.empty() && depBody.find("tint_post.hlsl") != std::string::npos,
        "HLSL --depfile emitted valid dependency rule");

  const std::string metaAll = ReadTextFile(outDir / "tint_post.shader.json");
  Check(metaAll.find(R"("source": "shaders/tint_post.hlsl")") != std::string::npos,
        "--source-root writes project-relative source path");
  Check(metaAll.find(R"("spv")") != std::string::npos && metaAll.find(R"("msl")") != std::string::npos &&
            metaAll.find(R"("dxil")") != std::string::npos,
        "all 3 backends emitted in .shader.json");
  Check(metaAll.find(R"("u_tint")") != std::string::npos, "HLSL cbuffer field u_tint reflected");

  const int rcMerge =
      RunCli({shaderc, "--name", "tint_post", "--out-dir", outDir.string(), "--targets", "msl", "--merge-backends",
              "--source-root", dir.string(), "-I", projectLib.string(), "-I", engineLib.string(), hlslSrc.string()});
  CheckEq(rcMerge, 0, "single-backend --merge-backends compile succeeds");
  const std::string metaMerged = ReadTextFile(outDir / "tint_post.shader.json");
  Check(metaMerged.find(R"("spv")") != std::string::npos && metaMerged.find(R"("msl")") != std::string::npos &&
            metaMerged.find(R"("dxil")") != std::string::npos,
        "--merge-backends preserves existing spv and dxil backend entries");
  Check(metaMerged.find(R"("source": "shaders/tint_post.hlsl")") != std::string::npos,
        "--merge-backends keeps project-relative source path");

  // Malformed existing backend types must not crash --merge-backends.
  WriteFile(
      outDir / "tint_post.shader.json",
      R"({"backends":{"spv":{"file":null,"override":"bad"},"dxil":{"file":"tint_post.frag.dxil","entrypoint":"main","override":false}}})");
  const int rcMalformedMerge =
      RunCli({shaderc, "--name", "tint_post", "--out-dir", outDir.string(), "--targets", "msl", "--merge-backends",
              "--source-root", dir.string(), "-I", projectLib.string(), "-I", engineLib.string(), hlslSrc.string()});
  CheckEq(rcMalformedMerge, 0, "--merge-backends tolerates wrongly typed backend fields");
  const std::string metaRecovered = ReadTextFile(outDir / "tint_post.shader.json");
  Check(metaRecovered.find(R"("dxil")") != std::string::npos && metaRecovered.find(R"("spv")") == std::string::npos,
        "--merge-backends skips invalid spv entry and keeps valid dxil entry");

  // HLSL --depfile clears stale/duplicate override entries across incremental rebuilds, and
  // staging handles -I pointing to an ancestor of --out-dir without recursive self-copy.
  const fs::path nestedOut = dir / "shaders" / "nested_out";
  const fs::path overrideMsl = dir / "shaders" / "tint_post.override.msl";
  WriteFile(overrideMsl, "// override msl\n");
  const std::vector<std::string> depCmd = {shaderc,
                                           "--name",
                                           "tint_post",
                                           "--out-dir",
                                           nestedOut.string(),
                                           "--targets",
                                           "msl",
                                           "--depfile",
                                           depFile.string(),
                                           "-I",
                                           (dir / "shaders").string(),
                                           "-I",
                                           projectLib.string(),
                                           "-I",
                                           engineLib.string(),
                                           hlslSrc.string()};
  CheckEq(RunCli(depCmd), 0, "HLSL compile with ancestor -I and .override.msl succeeds");
  CheckEq(RunCli(depCmd), 0, "HLSL repeat compile with .override.msl succeeds");
  const std::string depWithOverride = ReadTextFile(depFile);
  const auto firstHit = depWithOverride.find("tint_post.override.msl");
  Check(firstHit != std::string::npos &&
            depWithOverride.find("tint_post.override.msl", firstHit + 1) == std::string::npos,
        "HLSL --depfile records .override.msl exactly once across rebuilds");

  fs::remove(overrideMsl, ec);
  CheckEq(RunCli(depCmd), 0, "HLSL compile after removing .override.msl succeeds");
  const std::string depWithoutOverride = ReadTextFile(depFile);
  Check(depWithoutOverride.find("tint_post.override.msl") == std::string::npos,
        "HLSL --depfile drops removed .override.msl on rebuild");

  // Frontend depfiles (Slang/GLSL) must target <stem>.shader.json rather than the deleted .tmp.spv.
  const fs::path slangSrc = engineLib.parent_path() / "palette_flash.slang";
  if (fs::is_regular_file(slangSrc, ec)) {
    const fs::path slangDep = dir / "deps" / "palette_flash.d";
    const int rcSlang = RunCli({shaderc, "--name", "palette_flash", "--out-dir", outDir.string(), "--targets", "spv",
                                "--depfile", slangDep.string(), "-I", engineLib.string(), slangSrc.string()});
    if (rcSlang == 0) {
      const std::string slangDepBody = ReadTextFile(slangDep);
      const auto colonPos = slangDepBody.find(':');
      const std::string targetPart = (colonPos != std::string::npos) ? slangDepBody.substr(0, colonPos) : "";
      Check(targetPart.ends_with("palette_flash.shader.json"),
            "Slang --depfile target rewritten from .tmp.spv to palette_flash.shader.json");
      Check(slangDepBody.find(".tmp.spv") == std::string::npos, "Slang --depfile does not reference deleted .tmp.spv");
    }
  }
  fs::remove_all(dir, ec);
}

void VerifyLuaFusedBloomBindings(sol::state& lua, const MaterialRegistry& matReg) {
  const auto fusedLuaRes = lua.safe_script(R"LUA(
    materials.set_world_post_process(mat, 97)
    materials.set_bloom({
      extract = mat,
      blur_h = mat,
      blur_v = mat,
      scale = 0.25,
      max_layer = 97,
      enabled = true,
      fuse_with_world_post = true,
      world_post_bloom_slot = 1,
    })
  )LUA",
                                           sol::script_pass_on_error);
  Check(fusedLuaRes.valid(), "Lua fused materials.set_bloom executed cleanly");
  Check(matReg.IsBloomFusedWithWorldPost(), "Lua fuse_with_world_post=true enables IsBloomFusedWithWorldPost");
  Check(matReg.IsBloomConfigured(), "Lua fused bloom without composite sets IsBloomConfigured=true");
  CheckEq(static_cast<unsigned int>(matReg.GetBloomConfig().compositeMat), 0U,
          "Lua fused bloom omits standalone compositeMat (0)");
  Check(std::abs(matReg.GetBloomConfig().resolutionScale - 0.25F) < 1e-6F,
        "Lua materials.set_bloom preserves scale=0.25");
  CheckEq(static_cast<unsigned int>(matReg.GetBloomConfig().worldPostBloomSlot), 1U,
          "Lua materials.set_bloom stores world_post_bloom_slot=1");

  const auto clampLuaRes = lua.safe_script(R"LUA(
    materials.set_bloom({
      extract = mat,
      blur_h = mat,
      blur_v = mat,
      scale = 0.01,
      fuse_with_world_post = true,
      world_post_bloom_slot = 99,
    })
  )LUA",
                                           sol::script_pass_on_error);
  Check(clampLuaRes.valid(), "Lua clamped bloom config executed cleanly");
  Check(std::abs(matReg.GetBloomConfig().resolutionScale - 0.125F) < 1e-6F,
        "Lua materials.set_bloom clamps tiny scale 0.01 to 0.125");
  CheckEq(static_cast<unsigned int>(matReg.GetBloomConfig().worldPostBloomSlot),
          static_cast<unsigned int>(MaterialRegistry::kMaxExtraSamplers - 1U),
          "Lua materials.set_bloom clamps world_post_bloom_slot=99 to max extra slot");

  const auto nanLuaRes = lua.safe_script(R"LUA(
    materials.set_bloom({
      extract = mat,
      blur_h = mat,
      blur_v = mat,
      scale = 0/0,
      fuse_with_world_post = true,
      world_post_bloom_slot = 0/0,
    })
  )LUA",
                                         sol::script_pass_on_error);
  Check(nanLuaRes.valid(), "Lua NaN bloom config executed cleanly without UB");
  Check(std::abs(matReg.GetBloomConfig().resolutionScale - 0.5F) < 1e-6F,
        "Lua materials.set_bloom falls back to 0.5 on NaN scale");
  CheckEq(static_cast<unsigned int>(matReg.GetBloomConfig().worldPostBloomSlot), 0U,
          "Lua materials.set_bloom falls back to slot 0 on NaN world_post_bloom_slot");
}

void TestLuaNamedParamsAndHotReload() {
  std::cout << "[ShaderPipeline: Lua materials.set_param & ShaderHotReload]\n";
  const fs::path dir = fs::temp_directory_path() / "oct_shader_lua_m6_test";
  std::error_code ec;
  fs::remove_all(dir, ec);
  WriteFile(dir / "config.ini", "[Game]\nTitle=ShaderLuaTest\nStartupScript=main.lua\n");
  WriteFile(dir / "main.lua", "-- stub\n");
  WriteFile(dir / "shaders" / "tint.frag.msl", "// msl");
  const fs::path metaPath = dir / "shaders" / "tint.shader.json";
  WriteFile(metaPath, R"({
    "schema_version": 1, "name": "tint", "stage": "fragment",
    "resources": { "num_samplers": 1, "num_uniform_buffers": 1 },
    "uniform_buffers": [{ "name": "P", "set": 3, "binding": 0, "size": 64, "fields": [
      { "name": "color", "type": "vec4", "offset": 0, "size": 16 },
      { "name": "strength", "type": "float", "offset": 16, "size": 4 },
      { "name": "grid", "type": "ivec2", "offset": 24, "size": 8 },
      { "name": "flags", "type": "uvec4", "offset": 32, "size": 16 }
    ]}]
  })");

  Game game;
  Registry* reg = game.GetRegistry();
  GameConfig cfg;
  cfg.LoadConfigFromFile(dir.string());
  reg->Set<GameConfig>(cfg);
  reg->Set<EngineContext>(EngineContext{});
  sol::state& lua = game.GetLua();
  engine_bootstrap::InstallCoreSingletons(*reg, reg->Get<EngineContext>(), 640, 360, true, &lua);
  reg->Get<AssetManager>().LoadGameConfig(cfg);
  RegisterAllLuaBindings();
  ScriptSystem scriptSystem;
  scriptSystem.CreateLuaBindings(lua);
  RegisterAllLuaModules(lua, game);

  const auto res = lua.safe_script(R"LUA(
    sh = materials.load_shader("tint")
    mat = materials.create(sh, { params = { color = {0.2, 0.4, 0.6, 1.0}, strength = 0.5, grid = {-3, 7}, flags = {1, 2, 3, 4} } })
    ok_pos = materials.set_param(mat, "strength", 0.9)
    bad_float_table = materials.set_param(mat, "strength", {1.0, 2.0})
    bad_float_str = materials.set_param(mat, "strength", "oops")
    ok_ivec2 = materials.set_param(mat, "grid", -4, 9)
    ok_uvec4 = materials.set_param(mat, "flags", 100000001, 20, 30, 40)
    bad_uvec4_neg = materials.set_param(mat, "flags", -1, 2, 3, 4)
    bad_uvec4_tbl_neg = materials.set_param(mat, "flags", {-1, 2, 3, 4})
    bad_nonnum = materials.set_param(mat, "color", "oops", 1.0, 2.0, 3.0)
    bad_type = materials.set_param(mat, "color", 1.0)
    bad_name = materials.set_param(mat, "missing", 1.0)
    rel_ok = materials.reload_shader("tint")
  )LUA",
                                   sol::script_pass_on_error);
  Check(res.valid(), "Lua set_param/create/reload script executed cleanly");
  Check(lua["sh"].get_or(0) > 0, "materials.load_shader bare id resolves shaders/tint");
  CheckEq(lua["ok_pos"].get_or(false), true, "materials.set_param updates float param");
  CheckEq(lua["bad_float_table"].get_or(true), false,
          "materials.set_param rejects table passed to float param without zeroing it");
  CheckEq(lua["bad_float_str"].get_or(true), false,
          "materials.set_param rejects string passed to float param without zeroing it");
  CheckEq(lua["ok_ivec2"].get_or(false), true, "materials.set_param updates ivec2 param");
  CheckEq(lua["ok_uvec4"].get_or(false), true, "materials.set_param updates uvec4 param");
  CheckEq(lua["bad_uvec4_neg"].get_or(true), false, "materials.set_param rejects negative positional arg for uvec4");
  CheckEq(lua["bad_uvec4_tbl_neg"].get_or(true), false, "materials.set_param rejects negative table element for uvec4");
  CheckEq(lua["bad_nonnum"].get_or(true), false, "materials.set_param rejects non-numeric valOrX with extra args");
  CheckEq(lua["bad_type"].get_or(true), false, "materials.set_param rejects type mismatch");
  CheckEq(lua["bad_name"].get_or(true), false, "materials.set_param rejects unknown param");
  CheckEq(lua["rel_ok"].get_or(false), true, "materials.reload_shader returns true");

  auto& matReg = reg->Get<MaterialRegistry>();
  const auto matId = static_cast<MaterialRegistry::MaterialId>(lua["mat"].get<int>());
  {
    std::uint32_t preSz = 0;
    const auto* preRaw = matReg.GetUniformBytes(matId, &preSz);
    float preStrength = 0.0f;
    std::uint32_t preFlag0 = 0;
    std::memcpy(&preStrength, preRaw + 16, sizeof(preStrength));
    std::memcpy(&preFlag0, preRaw + 32, sizeof(preFlag0));
    Check(std::abs(preStrength - 0.9f) < 1e-5f, "invalid float set_param preserved strength=0.9");
    CheckEq(preFlag0, 100000001U, "uvec4 preserves exact 32-bit uint > 2^24 via double");
  }
  ShaderHotReload reloader;
  reloader.Tick(matReg, &reg->Get<AssetManager>(), 0.0f, 0.0f);  // Register watch set.
  WriteFile(metaPath, R"({
    "schema_version": 1, "name": "tint", "stage": "fragment",
    "resources": { "num_samplers": 1, "num_uniform_buffers": 1 },
    "uniform_buffers": [{ "name": "P", "set": 3, "binding": 0, "size": 32, "fields": [
      { "name": "strength", "type": "float", "offset": 0, "size": 4 },
      { "name": "color", "type": "vec4", "offset": 16, "size": 16 }
    ]}]
  })");
  fs::last_write_time(metaPath, fs::last_write_time(metaPath) + std::chrono::seconds(2), ec);
  reloader.Tick(matReg, &reg->Get<AssetManager>(), 0.2f, 0.1f);
  CheckEq(reloader.ReloadCount(), static_cast<std::uint64_t>(1), "ShaderHotReload reloaded modified .shader.json");

  std::uint32_t sz = 0;
  const auto* raw = matReg.GetUniformBytes(matId, &sz);
  float vals[8]{};
  std::memcpy(vals, raw, sizeof(vals));
  Check(std::abs(vals[0] - 0.9f) < 1e-5f, "hot-reload preserved strength=0.9 at new offset 0");
  Check(std::abs(vals[4] - 0.2f) < 1e-5f && std::abs(vals[5] - 0.4f) < 1e-5f,
        "hot-reload preserved color at new offset 16");

  VerifyLuaFusedBloomBindings(lua, matReg);

  reg->ValidateInvariants();
  fs::remove_all(dir, ec);
}

#if !defined(_WIN32)
void WriteExecutableScript(const fs::path& p, const std::string& body) {
  WriteFile(p, body);
  ::chmod(p.c_str(), 0755);
}

void BumpMtime(const fs::path& p, const int seconds) {
  std::error_code ec;
  fs::last_write_time(p, fs::last_write_time(p, ec) + std::chrono::seconds(seconds), ec);
}

void PollUntilReloads(ShaderHotReload& reloader, MaterialRegistry& matReg, AssetManager* assets,
                      const std::uint64_t wantCount, const int maxPolls = 100) {
  for (int i = 0; i < maxPolls && reloader.ReloadCount() < wantCount; ++i) {
    reloader.Tick(matReg, assets, 0.01f, 0.5f);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
}

void TestShaderHotReloadAsyncCompileAndLifecycle() {
  std::cout << "[ShaderPipeline: ShaderHotReload async compile, requeue, error, move]\n";
  const fs::path dir = fs::temp_directory_path() / "oct_shader_hotreload_async_test";
  std::error_code ec;
  fs::remove_all(dir, ec);

  WriteFile(dir / "config.ini", "[Game]\nTitle=HotReloadAsync\nStartupScript=main.lua\n");
  WriteFile(dir / "shaders" / "lib" / "helper.slang", "// helper\n");
  const fs::path srcPath = dir / "shaders" / "fx.slang";
  const fs::path metaPath = dir / "shaders" / "fx.shader.json";
  WriteFile(srcPath, "// v1\n");
  WriteFile(dir / "shaders" / "fx.frag.msl", "// msl\n");
  WriteFile(dir / "shaders" / "fx.frag.spv", "spv");
  WriteFile(metaPath, R"({
    "schema_version": 1, "name": "fx", "stage": "fragment", "source": "shaders/fx.slang",
    "resources": { "num_samplers": 1, "num_uniform_buffers": 1 },
    "uniform_buffers": [{ "name": "P", "set": 3, "binding": 0, "size": 16, "fields": [
      { "name": "alpha", "type": "float", "offset": 0, "size": 4 }
    ]}]
  })");

  GameConfig cfg;
  cfg.LoadConfigFromFile(dir.string());
  AssetManager assets;
  assets.LoadGameConfig(cfg);
  MaterialRegistry matReg(nullptr, &assets);
  Check(matReg.LoadShader("fx", "shaders/fx") > 0, "loaded fx shader with source path");

  // 1. Missing shaderc warning path (when no bundled binary exists).
  {
    ScopedEnvVar envExe("OCTARINE_SHADERC", (dir / "missing_shaderc").string());
    ScopedEnvVar envDir("OCTARINE_SHADER_TOOLS_DIR", (dir / "missing_tools").string());
    ShaderHotReload missingReloader;
    missingReloader.Tick(matReg, &assets, 0.0f, 0.0f);
    BumpMtime(srcPath, 2);
    missingReloader.Tick(matReg, &assets, 0.2f, 0.1f);
  }

  // 2. OCTARINE_SHADER_TOOLS_DIR lookup + successful async compile + artifact suppression.
  const fs::path fakeToolsDir = dir / "fake_tools";
  const fs::path okScript = fakeToolsDir / "bin" / "octarine-shaderc";
  WriteExecutableScript(okScript, "#!/bin/sh\necho 'compiled ok'\nexit 0\n");
  {
    ScopedEnvVar envExe("OCTARINE_SHADERC", std::nullopt);
    ScopedEnvVar envDir("OCTARINE_SHADER_TOOLS_DIR", fakeToolsDir.string());
    ShaderHotReload reloader;
    reloader.Tick(matReg, &assets, 0.0f, 0.0f);
    BumpMtime(srcPath, 4);
    reloader.Tick(matReg, &assets, 0.2f, 0.1f);
    PollUntilReloads(reloader, matReg, &assets, 1);
    CheckEq(reloader.ReloadCount(), static_cast<std::uint64_t>(1),
            "ShaderHotReload reloads shader after async shaderc exits 0");

    // Next artifact change should be suppressed once after self-compile.
    BumpMtime(metaPath, 4);
    reloader.Tick(matReg, &assets, 0.2f, 0.1f);
    CheckEq(reloader.ReloadCount(), static_cast<std::uint64_t>(1),
            "ShaderHotReload suppresses duplicate artifact reload after compile");
  }

  // 3. OCTARINE_SHADERC failure path (non-zero exit keeps shader and does not increment reload count).
  const fs::path failScript = dir / "fail_shaderc.sh";
  WriteExecutableScript(failScript, "#!/bin/sh\necho 'syntax error' >&2\nexit 1\n");
  {
    ScopedEnvVar envExe("OCTARINE_SHADERC", failScript.string());
    ShaderHotReload reloader;
    reloader.Tick(matReg, &assets, 0.0f, 0.0f);
    BumpMtime(srcPath, 6);
    reloader.Tick(matReg, &assets, 0.2f, 0.1f);
    for (int i = 0; i < 40; ++i) {
      reloader.Tick(matReg, &assets, 0.01f, 0.5f);
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CheckEq(reloader.ReloadCount(), static_cast<std::uint64_t>(0),
            "ShaderHotReload does not increment ReloadCount when shaderc fails");
  }

  // 4. Requeue while compile is in-flight + move ctor/assign + TerminatePendingProcesses on destroy.
  const fs::path slowScript = dir / "slow_shaderc.sh";
  WriteExecutableScript(slowScript, "#!/bin/sh\nsleep 0.15\necho 'slow ok'\nexit 0\n");
  {
    ScopedEnvVar envExe("OCTARINE_SHADERC", slowScript.string());
    ShaderHotReload reloaderA;
    reloaderA.Tick(matReg, &assets, 0.0f, 0.0f);
    BumpMtime(srcPath, 8);
    reloaderA.Tick(matReg, &assets, 0.2f, 0.1f);
    BumpMtime(srcPath, 10);
    reloaderA.Tick(matReg, &assets, 0.2f, 0.1f);  // Queues needsRecompile while first compile is running.
    ShaderHotReload moved(std::move(reloaderA));
    PollUntilReloads(moved, matReg, &assets, 2, 150);
    Check(moved.ReloadCount() >= 1, "moved ShaderHotReload completes queued async compile");

    // Launch one more slow compile and destroy immediately to exercise TerminatePendingProcesses.
    BumpMtime(srcPath, 12);
    moved.Tick(matReg, &assets, 0.2f, 0.1f);
    ShaderHotReload assigned;
    assigned = std::move(moved);
  }

  fs::remove_all(dir, ec);
}
#endif

void TestEnvVarAndHomeCacheFallback() {
  std::cout << "[ShaderPipeline: octarine::GetEnvVar & ShaderHotReload HOME cache fallback]\n";
  {
    ScopedEnvVar unsetVar("OCTARINE_TEST_ENV_VAR_HELPER", std::nullopt);
    Check(!octarine::GetEnvOpt("OCTARINE_TEST_ENV_VAR_HELPER").has_value(), "GetEnvOpt returns nullopt when unset");
    CheckEq(octarine::GetEnvVar("OCTARINE_TEST_ENV_VAR_HELPER"), std::string(""), "GetEnvVar returns empty when unset");
  }
  {
    ScopedEnvVar setVar("OCTARINE_TEST_ENV_VAR_HELPER", std::string("spv,msl"));
    CheckEq(octarine::GetEnvOpt("OCTARINE_TEST_ENV_VAR_HELPER").value_or(""), std::string("spv,msl"),
            "GetEnvOpt returns value when set");
    CheckEq(octarine::GetEnvVar("OCTARINE_TEST_ENV_VAR_HELPER"), std::string("spv,msl"),
            "GetEnvVar returns value when set");
  }

#if !defined(_WIN32)
  const fs::path dir = fs::temp_directory_path() / "oct_shader_hotreload_home_cache_test";
  std::error_code ec;
  fs::remove_all(dir, ec);
  WriteFile(dir / "config.ini", "[Game]\nTitle=HotReloadHome\nStartupScript=main.lua\n");
  const fs::path srcPath = dir / "shaders" / "fx.slang";
  WriteFile(srcPath, "// v1\n");
  WriteFile(dir / "shaders" / "fx.frag.msl", "// msl\n");
  WriteFile(dir / "shaders" / "fx.frag.spv", "spv");
  WriteFile(dir / "shaders" / "fx.shader.json", R"({
    "schema_version": 1, "name": "fx", "stage": "fragment", "source": "shaders/fx.slang",
    "resources": { "num_samplers": 1, "num_uniform_buffers": 0 }, "uniform_buffers": []
  })");
  const fs::path fakeHome = dir / "fake_home";
  WriteExecutableScript(fakeHome / ".cache" / "octarine" / "shader-tools" / "bin" / "octarine-shaderc",
                        "#!/bin/sh\necho 'compiled via home cache'\nexit 0\n");

  struct ScopedCwd {
    fs::path prev;
    explicit ScopedCwd(const fs::path& next) : prev(fs::current_path()) { fs::current_path(next); }
    ~ScopedCwd() {
      std::error_code restoreEc;
      fs::current_path(prev, restoreEc);
    }
    ScopedCwd(const ScopedCwd&) = delete;
    ScopedCwd& operator=(const ScopedCwd&) = delete;
  };

  {
    ScopedCwd cwdGuard(dir);
    ScopedEnvVar envExe("OCTARINE_SHADERC", std::nullopt);
    ScopedEnvVar envDir("OCTARINE_SHADER_TOOLS_DIR", std::nullopt);
    ScopedEnvVar envHome("HOME", fakeHome.string());
    GameConfig cfg;
    cfg.LoadConfigFromFile(dir.string());
    AssetManager assets;
    assets.LoadGameConfig(cfg);
    MaterialRegistry matReg(nullptr, &assets);
    Check(matReg.LoadShader("fx", "shaders/fx") > 0, "loaded fx shader for HOME cache fallback test");
    ShaderHotReload reloader;
    reloader.Tick(matReg, &assets, 0.0f, 0.0f);
    BumpMtime(srcPath, 2);
    reloader.Tick(matReg, &assets, 0.2f, 0.1f);
    PollUntilReloads(reloader, matReg, &assets, 1);
    CheckEq(reloader.ReloadCount(), static_cast<std::uint64_t>(1),
            "ShaderHotReload resolves octarine-shaderc from HOME cache fallback");
  }
  fs::remove_all(dir, ec);
#endif
}

void TestBakeShaderTargetFilter() {
  std::cout << "[ShaderPipeline: Game::Bake OCTARINE_SHADER_TARGETS filtering]\n";
  const fs::path dir = fs::temp_directory_path() / "oct_shader_bake_filter_test";
  std::error_code ec;
  fs::remove_all(dir, ec);
  WriteFile(dir / "config.ini", "[Game]\nTitle=BakeShaderTest\nStartupScript=main.lua\n");
  WriteFile(dir / "main.lua", "function setup() end\n");
  WriteFile(dir / "shaders" / "fx.frag.spv", "spv");
  WriteFile(dir / "shaders" / "fx.frag.msl", "msl");
  WriteFile(dir / "shaders" / "fx.frag.dxil", "dxil");
  WriteFile(dir / "shaders" / "fx.shader.json", R"({"schema_version":1,"name":"fx"})");

  ScopedEnvVar envTargets("OCTARINE_SHADER_TARGETS", std::string("spv,msl"));
  Check(Game::Bake(dir.string(), ""), "Game::Bake succeeds with OCTARINE_SHADER_TARGETS=spv,msl");
  const std::string manifest = ReadTextFile(dir / "asset_manifest.lua");
  Check(manifest.find("fx.frag.spv") != std::string::npos, "bake manifest retains spv");
  Check(manifest.find("fx.frag.msl") != std::string::npos, "bake manifest retains msl");
  Check(manifest.find("fx.shader.json") != std::string::npos, "bake manifest retains .shader.json");
  Check(manifest.find("fx.frag.dxil") == std::string::npos, "bake manifest prunes dxil");
  fs::remove_all(dir, ec);
}

void TestMaterialWriteReflectedDetailReporting() {
  std::cout << "[WriteReflected] noexcept detail reporting for reflection errors\n";
  MaterialUniformBuffer buf{};
  const float fVal = 1.5F;
  const float vec2Val[2] = {1.0F, 2.0F};
  std::string detail = "stale";

  Check(buf.WriteReflected(nullptr, "u_time", ShaderUniformType::Float, &fVal, sizeof(fVal), &detail) ==
            MaterialPlanStatus::MissingReflection,
        "WriteReflected returns MissingReflection on null reflection");
  Check(detail.find("reflection") != std::string::npos, "WriteReflected overwrites stale detail on MissingReflection");

  ShaderReflection refl{};
  refl.uniformBlockSize = 32U;
  refl.fields.push_back(
      ShaderUniformField{.name = "u_time", .offset = 0U, .size = 4U, .type = ShaderUniformType::Float});
  refl.fields.push_back(
      ShaderUniformField{.name = "u_bad_align", .offset = 4U, .size = 8U, .type = ShaderUniformType::Vec2});
  refl.fields.push_back(
      ShaderUniformField{.name = "u_oob", .offset = 256U, .size = 4U, .type = ShaderUniformType::Float});

  Check(buf.WriteReflected(&refl, "u_missing", ShaderUniformType::Float, &fVal, sizeof(fVal), &detail) ==
            MaterialPlanStatus::UnknownUniformField,
        "WriteReflected returns UnknownUniformField");
  Check(detail == "unknown uniform parameter.", "WriteReflected reports unknown uniform detail");

  Check(buf.WriteReflected(&refl, "u_time", ShaderUniformType::Vec2, vec2Val, sizeof(vec2Val), &detail) ==
            MaterialPlanStatus::UniformTypeMismatch,
        "WriteReflected returns UniformTypeMismatch");
  Check(detail == "type mismatch: shader declares 'float', caller passed 'vec2'.",
        "WriteReflected formats exact type mismatch detail inside noexcept boundary");

  Check(buf.WriteReflected(&refl, "u_bad_align", ShaderUniformType::Vec2, vec2Val, sizeof(vec2Val), &detail) ==
            MaterialPlanStatus::MisalignedUniformField,
        "WriteReflected returns MisalignedUniformField");
  Check(detail.find("std140") != std::string::npos, "WriteReflected reports std140 misalignment detail");

  Check(buf.WriteReflected(&refl, "u_oob", ShaderUniformType::Float, &fVal, sizeof(fVal), &detail) ==
            MaterialPlanStatus::UniformFieldOutOfBounds,
        "WriteReflected returns UniformFieldOutOfBounds");
  Check(detail.find("256-byte") != std::string::npos, "WriteReflected reports 256-byte overflow detail");

  // Null outDetail must succeed/fail cleanly without allocating.
  Check(buf.WriteReflected(&refl, "u_time", ShaderUniformType::Vec2, vec2Val, sizeof(vec2Val), nullptr) ==
            MaterialPlanStatus::UniformTypeMismatch,
        "WriteReflected handles null outDetail on type mismatch");
  Check(buf.WriteReflected(&refl, "u_time", ShaderUniformType::Float, &fVal, sizeof(fVal), &detail) ==
            MaterialPlanStatus::Ok,
        "WriteReflected writes valid reflected float field");
}

}  // namespace

OCTARINE_TEST_SUITE(ShaderPipelineTest) {
  Logger::Init();
  TestCatalogPlatformShaderFilter();
  TestShadercValidateMetaRejections();
  TestShadercHlslDepfileAndPortableMeta();
  TestLuaNamedParamsAndHotReload();
#if !defined(_WIN32)
  TestShaderHotReloadAsyncCompileAndLifecycle();
#endif
  TestEnvVarAndHomeCacheFallback();
  TestBakeShaderTargetFilter();
  TestMaterialWriteReflectedDetailReporting();
  return octarine::test::ReportSummary("OctarineShaderPipelineTest");
}
