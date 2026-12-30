#include <benchmark/benchmark.h>

#include <algorithm>
#include <sstream>
#include <string>

#include "BenchCommon.h"
#include "Components/CameraComponents.h"
#include "ECS/Registry.h"
#include "Game/EngineContext.h"
#include "Game/GameConfig.h"
#include "Renderer/RenderQueue.h"
#include "Systems/TilemapSystem.h"

namespace {

constexpr double kTilesPer3x3Frame = 9.0 * (1024.0 + 256.0 + 64.0);

// Builds a synthetic 32x32-tile (512x512px) LDtk JSON level with dense Ground_Base + Ground_Overlay
// static meshes, 64 Y-sorted prop tiles, and a bordered/patterned Collisions IntGrid.
std::string BuildDenseBenchLdtkJson() {
  std::ostringstream os;
  os << R"({"defaultGridSize":16,"defs":{"tilesets":[{"uid":1,"identifier":"BenchTileset",)"
     << R"("relPath":"textures/bench.png","pxWid":256,"pxHei":256,"tileGridSize":16}]},)"
     << R"("levels":[{"identifier":"BenchChunk_0_0","worldX":0,"worldY":0,"pxWid":512,"pxHei":512,)"
     << R"("layerInstances":[)";

  // Props_YSort layer (64 tiles)
  os << R"({"__identifier":"Props_YSort","__type":"Tiles","__gridSize":16,"__tilesetDefUid":1,"gridTiles":[)";
  for (int i = 0; i < 64; ++i) {
    if (i > 0) os << ",";
    const int px = (i % 16) * 32;
    const int py = (i / 16) * 128;
    os << R"({"px":[)" << px << "," << py << R"(],"src":[0,0],"f":0})";
  }
  os << "]},";

  // Ground_Overlay layer (256 tiles)
  os << R"({"__identifier":"Ground_Overlay","__type":"AutoLayer","__gridSize":16,"__tilesetDefUid":1,"autoLayerTiles":[)";
  for (int i = 0; i < 256; ++i) {
    if (i > 0) os << ",";
    const int px = (i % 16) * 32;
    const int py = (i / 16) * 32;
    os << R"({"px":[)" << px << "," << py << R"(],"src":[16,0],"f":1})";
  }
  os << "]},";

  // Ground_Base layer (1024 tiles = full 32x32)
  os << R"({"__identifier":"Ground_Base","__type":"Tiles","__gridSize":16,"__tilesetDefUid":1,"gridTiles":[)";
  for (int y = 0; y < 32; ++y) {
    for (int x = 0; x < 32; ++x) {
      if (x > 0 || y > 0) os << ",";
      os << R"({"px":[)" << (x * 16) << "," << (y * 16) << R"(],"src":[0,0],"f":0})";
    }
  }
  os << "]},";

  // Collisions IntGrid (32x32 = 1024 cells)
  os << R"({"__identifier":"Collisions","__type":"IntGrid","__cWid":32,"__cHei":32,"__gridSize":16,"intGridCsv":[)";
  for (int y = 0; y < 32; ++y) {
    for (int x = 0; x < 32; ++x) {
      if (x > 0 || y > 0) os << ",";
      const int val = (x == 0 || y == 0 || (x % 8 == 4 && y % 8 == 4)) ? 1 : 0;
      os << val;
    }
  }
  os << "]}]}]}";
  return os.str();
}

void SetupBenchTilemap(Registry& registry, TilemapSystem& sys) {
  GameConfig cfg;
  cfg.windowWidth = 1920;
  cfg.windowHeight = 1080;
  registry.Set<GameConfig>(cfg);
  registry.Set<CameraComponent>(CameraComponent{octarine::Rect{-256.0f, -256.0f, 1920.0f, 1080.0f}, 1.0f});
  registry.Set<RenderQueue>(RenderQueue(8192));

  octarine::tilemap::TilemapLoadOptions opts;
  opts.stitchMode = octarine::tilemap::StitchMode::Toroidal;
  opts.loadRadius = 1;
  opts.unloadRadius = 2;
  const std::string json = BuildDenseBenchLdtkJson();
  sys.LoadFromJsonString(registry, json, opts);
}

void BM_TilemapRenderTick3x3(benchmark::State& state) {
  Registry registry;
  TilemapSystem sys;
  SetupBenchTilemap(registry, sys);
  auto& rq = registry.Get<RenderQueue>();

  // Warm-up tick populates snapped vertex caches and render queue scratch.
  rq.Clear();
  sys.Tick(&registry);

  bench::AllocScope allocScope;
  bench::HwCounterScope hwScope(kTilesPer3x3Frame);

  for (auto _ : state) {
    rq.Clear();
    sys.Tick(&registry);
    benchmark::DoNotOptimize(rq.Size());
  }

  allocScope.Stop();
  hwScope.Stop();
  // 9 active chunks * (1024 base + 256 overlay + 64 ysort) = 12,096 tiles processed per frame.
  bench::ReportPerEntity(state, kTilesPer3x3Frame);
  allocScope.Report(state);
  hwScope.Report(state);
}
BENCHMARK(BM_TilemapRenderTick3x3)->Name("Sys/Tilemap/RenderTick3x3");

void BM_TilemapRenderTick3x3Expand(benchmark::State& state) {
  Registry registry;
  TilemapSystem sys;
  SetupBenchTilemap(registry, sys);
  auto& cfg = registry.Get<GameConfig>();
  cfg.windowWidth = 1314;
  cfg.windowHeight = 720;
  auto& ctx = registry.Set<EngineContext>(EngineContext{});
  ctx.sceneRenderScaleX = 1920.0F / 1314.0F;
  ctx.sceneRenderScaleY = 1052.0F / 720.0F;
  ctx.sceneRenderScale = std::max(ctx.sceneRenderScaleX, ctx.sceneRenderScaleY);
  auto& cam = registry.Get<CameraComponent>();
  cam.zoom = 0.911875F;
  cam.viewport = octarine::Rect{-240.13F, -150.49F, 1314.0F / cam.zoom, 720.0F / cam.zoom};
  auto& rq = registry.Get<RenderQueue>();

  rq.Clear();
  sys.Tick(&registry);

  bench::AllocScope allocScope;
  bench::HwCounterScope hwScope(kTilesPer3x3Frame);

  for (auto _ : state) {
    rq.Clear();
    sys.Tick(&registry);
    benchmark::DoNotOptimize(rq.Size());
  }

  allocScope.Stop();
  hwScope.Stop();
  bench::ReportPerEntity(state, kTilesPer3x3Frame);
  allocScope.Report(state);
  hwScope.Report(state);
}
BENCHMARK(BM_TilemapRenderTick3x3Expand)->Name("Sys/Tilemap/RenderTick3x3Expand");

// Moving camera scrolls continuously across 512x512px chunk boundaries under Expand scaling,
// forcing UpdateActiveWindow chunk churn (load/unload) and full per-frame static vertex re-snapping.
void BM_TilemapCameraScrollChunkChurn(benchmark::State& state) {
  Registry registry;
  TilemapSystem sys;
  SetupBenchTilemap(registry, sys);

  auto& cfg = registry.Get<GameConfig>();
  cfg.windowWidth = 1314;
  cfg.windowHeight = 720;
  auto& ctx = registry.Set<EngineContext>(EngineContext{});
  ctx.sceneRenderScaleX = 1920.0F / 1314.0F;
  ctx.sceneRenderScaleY = 1052.0F / 720.0F;
  ctx.sceneRenderScale = std::max(ctx.sceneRenderScaleX, ctx.sceneRenderScaleY);

  auto& cam = registry.Get<CameraComponent>();
  cam.zoom = 0.911875F;
  const float viewW = 1314.0F / cam.zoom;
  const float viewH = 720.0F / cam.zoom;
  cam.viewport = octarine::Rect{0.0F, 0.0F, viewW, viewH};
  auto& rq = registry.Get<RenderQueue>();

  rq.Clear();
  sys.Tick(&registry);

  bench::AllocScope allocScope;
  bench::HwCounterScope hwScope(kTilesPer3x3Frame);

  double camPosX = 0.0;
  double camPosY = 0.0;
  for (auto _ : state) {
    // 128px X / 64px Y per frame crosses a 512px chunk edge every 4 frames and invalidates
    // snapped vertices on every active chunk every frame.
    camPosX += 128.0;
    camPosY += 64.0;
    if (camPosX > 1.0e6) {
      camPosX = 0.0;
      camPosY = 0.0;
    }
    cam.viewport.x = static_cast<float>(camPosX);
    cam.viewport.y = static_cast<float>(camPosY);
    rq.Clear();
    sys.Tick(&registry);
    benchmark::DoNotOptimize(rq.Size());
  }

  allocScope.Stop();
  hwScope.Stop();
  state.counters["active_chunks"] = static_cast<double>(sys.GetActiveChunkCount());
  bench::ReportPerEntity(state, kTilesPer3x3Frame);
  allocScope.Report(state);
  hwScope.Report(state);
}
BENCHMARK(BM_TilemapCameraScrollChunkChurn)->Name("Sys/Tilemap/CameraScrollChunkChurn");

void BM_TilemapIsSolidAtBatch(benchmark::State& state) {
  const auto n = static_cast<int>(state.range(0));
  Registry registry;
  TilemapSystem sys;
  SetupBenchTilemap(registry, sys);

  bench::AllocScope allocScope;
  bench::HwCounterScope hwScope(static_cast<double>(n));

  for (auto _ : state) {
    int solidHits = 0;
    for (int i = 0; i < n; ++i) {
      const auto wx = static_cast<float>((i * 37) % 2048 - 1024);
      const auto wy = static_cast<float>((i * 53) % 2048 - 1024);
      solidHits += sys.IsSolidAt(wx, wy) ? 1 : 0;
    }
    benchmark::DoNotOptimize(solidHits);
  }

  allocScope.Stop();
  hwScope.Stop();
  bench::ReportPerEntity(state, static_cast<double>(n));
  allocScope.Report(state);
  hwScope.Report(state);
}
BENCHMARK(BM_TilemapIsSolidAtBatch)->Name("Sys/Tilemap/IsSolidAtBatch")->RangeMultiplier(4)->Range(1024, 16384);

void BM_TilemapRaycastBatch(benchmark::State& state) {
  const auto n = static_cast<int>(state.range(0));
  Registry registry;
  TilemapSystem sys;
  SetupBenchTilemap(registry, sys);

  bench::AllocScope allocScope;
  bench::HwCounterScope hwScope(static_cast<double>(n));

  for (auto _ : state) {
    int hits = 0;
    for (int i = 0; i < n; ++i) {
      const float x0 = static_cast<float>((i * 29) % 1024 - 512) + 24.0f;
      const float y0 = static_cast<float>((i * 43) % 1024 - 512) + 24.0f;
      const auto res = sys.Raycast(x0, y0, x0 + 192.0f, y0 + 96.0f);
      hits += res.hit ? 1 : 0;
    }
    benchmark::DoNotOptimize(hits);
  }

  allocScope.Stop();
  hwScope.Stop();
  bench::ReportPerEntity(state, static_cast<double>(n));
  allocScope.Report(state);
  hwScope.Report(state);
}
BENCHMARK(BM_TilemapRaycastBatch)->Name("Sys/Tilemap/RaycastBatch")->RangeMultiplier(4)->Range(256, 4096);

void BM_TilemapResolveCircleBatch(benchmark::State& state) {
  const auto n = static_cast<int>(state.range(0));
  Registry registry;
  TilemapSystem sys;
  SetupBenchTilemap(registry, sys);

  bench::AllocScope allocScope;
  bench::HwCounterScope hwScope(static_cast<double>(n));

  for (auto _ : state) {
    float accX = 0.0f;
    for (int i = 0; i < n; ++i) {
      const auto wx = static_cast<float>((i * 19) % 1024 - 512);
      const auto wy = static_cast<float>((i * 31) % 1024 - 512);
      const glm::vec2 resolved = sys.ResolveCircle(wx, wy, 10.0f);
      accX += resolved.x;
    }
    benchmark::DoNotOptimize(accX);
  }

  allocScope.Stop();
  hwScope.Stop();
  bench::ReportPerEntity(state, static_cast<double>(n));
  allocScope.Report(state);
  hwScope.Report(state);
}
BENCHMARK(BM_TilemapResolveCircleBatch)->Name("Sys/Tilemap/ResolveCircleBatch")->RangeMultiplier(4)->Range(1024, 16384);

void BM_TilemapResolveAABBBatch(benchmark::State& state) {
  const auto n = static_cast<int>(state.range(0));
  Registry registry;
  TilemapSystem sys;
  SetupBenchTilemap(registry, sys);

  bench::AllocScope allocScope;
  bench::HwCounterScope hwScope(static_cast<double>(n));

  for (auto _ : state) {
    float accX = 0.0f;
    for (int i = 0; i < n; ++i) {
      const auto wx = static_cast<float>((i * 19) % 1024 - 512);
      const auto wy = static_cast<float>((i * 31) % 1024 - 512);
      const glm::vec2 resolved = sys.ResolveAABB(wx, wy, 20.0f, 20.0f);
      accX += resolved.x;
    }
    benchmark::DoNotOptimize(accX);
  }

  allocScope.Stop();
  hwScope.Stop();
  bench::ReportPerEntity(state, static_cast<double>(n));
  allocScope.Report(state);
  hwScope.Report(state);
}
BENCHMARK(BM_TilemapResolveAABBBatch)->Name("Sys/Tilemap/ResolveAABBBatch")->RangeMultiplier(4)->Range(1024, 16384);

void BM_TilemapIsSolidAtOutOfWindowOverrides(benchmark::State& state) {
  const auto n = static_cast<int>(state.range(0));
  Registry registry;
  GameConfig cfg;
  cfg.windowWidth = 1920;
  cfg.windowHeight = 1080;
  registry.Set<GameConfig>(cfg);
  registry.Set<CameraComponent>(CameraComponent{octarine::Rect{0.0f, 0.0f, 1920.0f, 1080.0f}, 1.0f});
  registry.Set<RenderQueue>(RenderQueue(8192));

  octarine::tilemap::TilemapData data;
  data.tileSize = 32;
  data.chunkGridWidth = 32;
  data.chunkGridHeight = 32;
  data.gridCols = 28;
  data.gridRows = 28;
  for (int t = 0; t < 29; ++t) {
    octarine::tilemap::ChunkTemplate tmpl;
    tmpl.identifier = "Chunk_" + std::to_string(t);
    tmpl.tileSize = 32;
    tmpl.gridWidth = 32;
    tmpl.gridHeight = 32;
    tmpl.weight = (t == 0) ? 1.0f : 0.0f;
    for (size_t i = 0; i < 1024u; ++i) {
      tmpl.collisions[i] = (i % 17u == 0u) ? octarine::tilemap::kTileWall : octarine::tilemap::kTileEmpty;
    }
    data.templates.push_back(std::move(tmpl));
  }

  TilemapSystem sys;
  octarine::tilemap::TilemapLoadOptions opts;
  opts.stitchMode = octarine::tilemap::StitchMode::ProceduralHash;
  opts.loadRadius = 1;
  opts.unloadRadius = 2;
  opts.variantCount = 8;
  sys.LoadFromData(registry, std::move(data), opts);
  for (int cy = 4; cy < 12; ++cy) {
    for (int cx = 4; cx < 12; ++cx) {
      sys.SetChunkOverride(registry, cx, cy, "Chunk_28");
    }
  }

  bench::AllocScope allocScope;
  bench::HwCounterScope hwScope(static_cast<double>(n));

  for (auto _ : state) {
    int solidHits = 0;
    for (int i = 0; i < n; ++i) {
      const auto wx = static_cast<float>(4096 + (i * 64) % 8192);
      const auto wy = static_cast<float>(4096 + ((i * 197) % 8192));
      solidHits += sys.IsSolidAt(wx, wy) ? 1 : 0;
    }
    benchmark::DoNotOptimize(solidHits);
  }

  allocScope.Stop();
  hwScope.Stop();
  bench::ReportPerEntity(state, static_cast<double>(n));
  allocScope.Report(state);
  hwScope.Report(state);
}
BENCHMARK(BM_TilemapIsSolidAtOutOfWindowOverrides)->Name("Sys/Tilemap/IsSolidAtOutOfWindowOverrides")->Arg(16384);

}  // namespace
