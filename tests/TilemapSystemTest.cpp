#include <SDL3/SDL.h>

#include <bit>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sol/sol.hpp>
#include <string>
#include <unordered_set>
#include <vector>

#include "AssetManager/AssetManager.h"
#include "AssetManager/AssetPak.h"
#include "AssetManager/TextureAtlasBaker.h"
#include "Components/CameraComponents.h"
#include "Components/ChunkResidentComponent.h"
#include "ECS/EntityPool.h"
#include "ECS/Query.h"
#include "ECS/Registry.h"
#include "Game/EngineContext.h"
#include "Game/GameConfig.h"
#include "General/Logger.h"
#include "Lua/LuaBindingContext.h"
#include "Lua/Modules/TilemapModuleLuaBinding.h"
#include "Renderer/RenderQueue.h"
#include "Renderer/Renderer.h"
#include "Systems/TilemapSystem.h"
#include "TestHarness.h"
#include "Tilemap/LdtkParser.h"
#include "Tilemap/TilemapBuilder.h"
#include "Tilemap/TilemapLoader.h"
#include "Tilemap/TilemapMath.h"
#include "stb/stb_image_write.h"  // header-only; IMPL lives in AtlasBaker.cpp

using octarine::test::Check;
using octarine::test::CheckEq;
using octarine::tilemap::ChunkTemplate;
using octarine::tilemap::FloorDiv;
using octarine::tilemap::GlobalTileToChunk;
using octarine::tilemap::GlobalTileToLocalTile;
using octarine::tilemap::HashChunkCoord;
using octarine::tilemap::kTileChasm;
using octarine::tilemap::kTileEmpty;
using octarine::tilemap::kTileHazard;
using octarine::tilemap::kTileMaskGroundBlocked;
using octarine::tilemap::kTileMaskHazard;
using octarine::tilemap::kTileMaskSolid;
using octarine::tilemap::kTileSolid;
using octarine::tilemap::LdtkParser;
using octarine::tilemap::PositiveMod;
using octarine::tilemap::StitchMode;
using octarine::tilemap::TileLayerMesh;
using octarine::tilemap::TilemapBuilder;
using octarine::tilemap::TilemapData;
using octarine::tilemap::TilemapFormatLoader;
using octarine::tilemap::TilemapLoaderRegistry;
using octarine::tilemap::TilemapLoadOptions;
using octarine::tilemap::TilemapParseOptions;
using octarine::tilemap::TileQuadDesc;
using octarine::tilemap::TilesetDesc;
using octarine::tilemap::WorldToChunk;
using octarine::tilemap::WorldToGlobalTile;

namespace {

// 2-level synthetic LDtk JSON (each level is 4x4 tiles at 16px = 64x64px chunk for compact test assertions).
constexpr const char* kTestLdtkJson = R"JSON({
  "defaultGridSize": 16,
  "defs": {
    "tilesets": [
      {
        "uid": 1,
        "identifier": "CryptTileset",
        "relPath": "textures/crypt.png",
        "pxWid": 256,
        "pxHei": 256,
        "tileGridSize": 16
      }
    ]
  },
  "levels": [
    {
      "identifier": "Chunk_0_0",
      "worldX": 0,
      "worldY": 0,
      "pxWid": 64,
      "pxHei": 64,
      "fieldInstances": [
        { "__identifier": "weight", "__value": 2.0 }
      ],
      "layerInstances": [
        {
          "__identifier": "Entities",
          "__type": "Entities",
          "__gridSize": 16,
          "entityInstances": [
            {
              "__identifier": "Brazier",
              "px": [24, 24],
              "width": 16,
              "height": 16,
              "fieldInstances": [
                { "__identifier": "hp", "__value": 50 },
                { "__identifier": "loot", "__value": "obol_cache" }
              ]
            },
            {
              "__identifier": "Spawner",
              "px": [48, 48],
              "width": 16,
              "height": 16,
              "fieldInstances": []
            }
          ]
        },
        {
          "__identifier": "Props_YSort",
          "__type": "Tiles",
          "__gridSize": 16,
          "__tilesetDefUid": 1,
          "gridTiles": [
            { "px": [16, 16], "src": [0, 32], "f": 0 },
            { "px": [16, 32], "src": [0, 48], "f": 0 },
            { "px": [16, 48], "src": [0, 64], "f": 0 }
          ]
        },
        {
          "__identifier": "Ground_Overlay",
          "__type": "AutoLayer",
          "__gridSize": 16,
          "__tilesetDefUid": 1,
          "autoLayerTiles": [
            { "px": [0, 0], "src": [16, 0], "f": 1 },
            { "px": [16, 0], "src": [32, 0], "f": 2 },
            { "px": [32, 0], "src": [48, 0], "f": 3 }
          ]
        },
        {
          "__identifier": "Ground_Base",
          "__type": "Tiles",
          "__gridSize": 16,
          "__tilesetDefUid": 1,
          "gridTiles": [
            { "px": [0, 0], "src": [0, 0], "f": 0 },
            { "px": [16, 0], "src": [0, 0], "f": 0 }
          ]
        },
        {
          "__identifier": "Collisions",
          "__type": "IntGrid",
          "__cWid": 4,
          "__cHei": 4,
          "__gridSize": 16,
          "intGridCsv": [
            0, 1, 2, 3,
            0, 1, 2, 0,
            0, 0, 0, 0,
            0, 0, 0, 1
          ]
        }
      ]
    },
    {
      "identifier": "Chunk_1_0",
      "worldX": 64,
      "worldY": 0,
      "pxWid": 64,
      "pxHei": 64,
      "fieldInstances": [
        { "__identifier": "weight", "__value": 1.0 }
      ],
      "layerInstances": [
        {
          "__identifier": "Collisions",
          "__type": "IntGrid",
          "__cWid": 4,
          "__cHei": 4,
          "__gridSize": 16,
          "intGridCsv": [
            1, 1, 1, 1,
            0, 0, 0, 0,
            0, 0, 0, 0,
            0, 0, 0, 0
          ]
        }
      ]
    }
  ]
})JSON";

void TestNegativeCoordinateMath() {
  std::cout << "[math] FloorDiv and PositiveMod across negative boundaries\n";
  CheckEq(FloorDiv(0, 32), 0, "FloorDiv(0, 32) == 0");
  CheckEq(PositiveMod(0, 32), 0, "PositiveMod(0, 32) == 0");

  CheckEq(FloorDiv(-1, 32), -1, "FloorDiv(-1, 32) == -1");
  CheckEq(PositiveMod(-1, 32), 31, "PositiveMod(-1, 32) == 31");

  CheckEq(FloorDiv(-32, 32), -1, "FloorDiv(-32, 32) == -1");
  CheckEq(PositiveMod(-32, 32), 0, "PositiveMod(-32, 32) == 0");

  CheckEq(FloorDiv(-33, 32), -2, "FloorDiv(-33, 32) == -2");
  CheckEq(PositiveMod(-33, 32), 31, "PositiveMod(-33, 32) == 31");

  // World-to-tile & chunk boundaries at -0.1, -16.0, -16.1, -512.0, -512.1
  CheckEq(WorldToGlobalTile(0.0f, 16), 0, "WorldToGlobalTile(0.0) == 0");
  CheckEq(WorldToGlobalTile(-0.1f, 16), -1, "WorldToGlobalTile(-0.1) == -1");
  CheckEq(WorldToGlobalTile(-16.0f, 16), -1, "WorldToGlobalTile(-16.0) == -1");
  CheckEq(WorldToGlobalTile(-16.1f, 16), -2, "WorldToGlobalTile(-16.1) == -2");

  const int32_t gt = WorldToGlobalTile(-1.0f, 16);
  CheckEq(GlobalTileToChunk(gt, 32), -1, "global tile -1 is in chunk -1");
  CheckEq(GlobalTileToLocalTile(gt, 32), 31, "global tile -1 is local tile 31");

  CheckEq(WorldToChunk(-0.1f, 512), -1, "WorldToChunk(-0.1, 512) == -1");
  CheckEq(WorldToChunk(-512.0f, 512), -1, "WorldToChunk(-512.0, 512) == -1");
  CheckEq(WorldToChunk(-512.1f, 512), -2, "WorldToChunk(-512.1, 512) == -2");
}

void TestLdtkParserAndFlipBits() {
  std::cout << "[parser] LDtk layers, flip bits, UV inset, and vertical YSort grouping\n";
  const auto dataOpt = LdtkParser::ParseFromJsonString(kTestLdtkJson);
  Check(dataOpt.has_value(), "LdtkParser parsed synthetic JSON");
  if (!dataOpt.has_value()) return;

  const auto& data = *dataOpt;
  CheckEq(data.tileSize, 16, "tileSize == 16");
  CheckEq(data.chunkGridWidth, 4, "chunkGridWidth == 4");
  CheckEq(data.chunkGridHeight, 4, "chunkGridHeight == 4");
  CheckEq(data.templates.size(), static_cast<size_t>(2), "2 non-border templates parsed");

  const auto& tmpl0 = data.templates[0];
  CheckEq(tmpl0.staticLayers.size(), static_cast<size_t>(2), "Ground_Base + Ground_Overlay static layers");
  CheckEq(tmpl0.staticLayers[0].renderLayer, 0u, "Ground_Base on renderLayer 0");
  CheckEq(tmpl0.staticLayers[1].renderLayer, 0u, "Ground_Overlay on renderLayer 0");
  Check(tmpl0.staticLayers[0].renderDepth < tmpl0.staticLayers[1].renderDepth,
        "Ground_Overlay renderDepth orders above Ground_Base");

  // Verify flip bits on Ground_Overlay: tile 0 has f=1 (FlipX), tile 1 has f=2 (FlipY), tile 2 has f=3 (FlipX+FlipY).
  const auto& overlayVerts = tmpl0.staticLayers[1].Vertices();
  CheckEq(overlayVerts.size(), static_cast<size_t>(12), "3 overlay quads = 12 vertices");

  // Verify copy-on-write sharing across ChunkTemplate copies
  ChunkTemplate cowCopy = tmpl0;
  CheckEq(cowCopy.staticLayers[0].GeometryIdentity(), tmpl0.staticLayers[0].GeometryIdentity(),
          "Copied ChunkTemplate shares static layer geometry buffer");
  CheckEq(cowCopy.staticLayers[1].GeometryIdentity(), tmpl0.staticLayers[1].GeometryIdentity(),
          "Copied ChunkTemplate shares overlay geometry buffer before mutation");
  const size_t origVerts = tmpl0.staticLayers[1].Vertices().size();
  cowCopy.staticLayers[1].MutableVertices().push_back(SDL_Vertex{});
  Check(cowCopy.staticLayers[1].GeometryIdentity() != tmpl0.staticLayers[1].GeometryIdentity(),
        "MutableVertices() detaches copy-on-write geometry on write");
  CheckEq(tmpl0.staticLayers[1].Vertices().size(), origVerts, "Source template geometry remains unmodified");
  CheckEq(cowCopy.staticLayers[0].GeometryIdentity(), tmpl0.staticLayers[0].GeometryIdentity(),
          "Unmodified layer keeps shared geometry after sibling layer detaches");
  // Tile 0 (f=1 FlipX): top-left u > top-right u, top-left v < bottom-left v
  Check(overlayVerts[0].tex_coord.x > overlayVerts[1].tex_coord.x, "f=1 swaps U (FlipX)");
  Check(overlayVerts[0].tex_coord.y < overlayVerts[3].tex_coord.y, "f=1 preserves V");
  // Tile 1 (f=2 FlipY): top-left u < top-right u, top-left v > bottom-left v
  Check(overlayVerts[4].tex_coord.x < overlayVerts[5].tex_coord.x, "f=2 preserves U");
  Check(overlayVerts[4].tex_coord.y > overlayVerts[7].tex_coord.y, "f=2 swaps V (FlipY)");
  // Tile 2 (f=3 FlipX+FlipY): both U and V swapped
  Check(overlayVerts[8].tex_coord.x > overlayVerts[9].tex_coord.x, "f=3 swaps U");
  Check(overlayVerts[8].tex_coord.y > overlayVerts[11].tex_coord.y, "f=3 swaps V");

  // Verify vertical Props_YSort grouping: 3 contiguous vertical tiles at y=16, 32, 48 (height=16)
  // must all share sortLocalY = 48 + 16 = 64.0f!
  CheckEq(tmpl0.ysortTiles.size(), static_cast<size_t>(3), "3 Y-sorted prop tiles extracted");
  for (const auto& yt : tmpl0.ysortTiles) {
    Check(std::abs(yt.sortLocalY - 64.0f) < 0.01f, "contiguous vertical pillar shares bottom sortLocalY=64");
  }

  // Verify IntGrid values (0=Empty, 1=Solid, 2=Chasm, 3=Hazard)
  CheckEq(tmpl0.GetCollisionLocal(0, 0), kTileEmpty, "tile (0,0) is Empty");
  CheckEq(tmpl0.GetCollisionLocal(1, 0), kTileSolid, "tile (1,0) is Solid");
  CheckEq(tmpl0.GetCollisionLocal(2, 0), kTileChasm, "tile (2,0) is Chasm");
  CheckEq(tmpl0.GetCollisionLocal(3, 0), kTileHazard, "tile (3,0) is Hazard");
}

void TestSlidingWindowHysteresisAndStitching() {
  std::cout << "[window] 3x3 load / 5x5 unload hysteresis and deterministic stitching\n";
  Registry registry;
  registry.Set<GameConfig>(GameConfig{});
  registry.Set<CameraComponent>(CameraComponent{octarine::Rect{0, 0, 64, 64}, 1.0f});
  registry.Set<RenderQueue>(RenderQueue(256));

  TilemapSystem sys;
  TilemapLoadOptions opts;
  opts.stitchMode = StitchMode::Toroidal;
  opts.loadRadius = 1;    // 3x3 = 9 chunks
  opts.unloadRadius = 2;  // 5x5 hysteresis ring
  Check(sys.LoadFromJsonString(registry, kTestLdtkJson, opts), "TilemapSystem loaded from JSON");
  CheckEq(sys.GetActiveChunkCount(), static_cast<size_t>(9), "initial 3x3 window loads 9 chunks");

  // Shift camera center to chunk (1, 0): old x=-1 column is at distance 2 <= unloadRadius(2), so it stays resident!
  // New x=+2 column loads (+3 chunks) -> total 12 active chunks (zero boundary thrashing).
  sys.UpdateActiveWindow(registry, 1, 0);
  CheckEq(sys.GetActiveChunkCount(), static_cast<size_t>(12),
          "hysteresis retains x=-1 column at distance 2 (12 chunks)");

  // Shift camera back to (0, 0): both x=-1 and x=+2 are within distance 2 -> still 12 chunks, zero reloads!
  sys.UpdateActiveWindow(registry, 0, 0);
  CheckEq(sys.GetActiveChunkCount(), static_cast<size_t>(12), "moving back across boundary causes zero thrashing");

  // Shift camera to (5, 0): all previous chunks (x <= 2) are at distance >= 3 > unloadRadius(2), leaving fresh 3x3 = 9
  // chunks.
  sys.UpdateActiveWindow(registry, 5, 0);
  CheckEq(sys.GetActiveChunkCount(), static_cast<size_t>(9), "chunks beyond unloadRadius=2 unload cleanly");

  // Test ArenaFixed out-of-bounds solid border
  sys.SetStitchMode(registry, StitchMode::ArenaFixed, 42u);
  Check(!sys.IsSolidAt(4.0f, 4.0f, kTileMaskSolid), "ArenaFixed (0,0) tile (0,0) is Empty");
  Check(sys.IsSolidAt(-8.0f, -8.0f, kTileMaskSolid), "ArenaFixed negative out-of-bounds chunk (-1,-1) is Solid border");
  Check(sys.IsSolidAt(200.0f, 200.0f, kTileMaskSolid), "ArenaFixed positive out-of-bounds chunk is Solid border");

  // Test ProceduralHash determinism
  sys.SetStitchMode(registry, StitchMode::ProceduralHash, 999u);
  const uint64_t h1 = HashChunkCoord(-17, 23, 999u);
  const uint64_t h2 = HashChunkCoord(-17, 23, 999u);
  const uint64_t h3 = HashChunkCoord(-17, 23, 1000u);
  CheckEq(h1, h2, "HashChunkCoord is deterministic for identical (cx, cy, seed)");
  Check(h1 != h3, "HashChunkCoord varies with seed");

  // Verify camera zoom != 1.0f preserves world-space viewport dimensions and initializes all RenderKey::Payload fields.
  auto& cam = registry.Get<CameraComponent>();
  cam.viewport = octarine::Rect{0.0f, 0.0f, 64.0f, 64.0f};
  cam.zoom = 2.0f;
  sys.SetStitchMode(registry, StitchMode::Toroidal, 42u);
  sys.SetShowCollisionOverlay(true);
  auto& rq = registry.Get<RenderQueue>();
  rq.Clear();
  sys.Tick(&registry);
  CheckEq(sys.GetCameraChunkX(), 0, "camera chunk X with zoom=2.0 stays at chunk 0");
  CheckEq(sys.GetCameraChunkY(), 0, "camera chunk Y with zoom=2.0 stays at chunk 0");
  for (const auto& key : rq) {
    if (key.type == RenderableType::SPRITE) {
      Check(std::abs(key.payload.sprite.rotation) < 1e-6f, "YSort sprite rotation initialized to 0");
      CheckEq(static_cast<int>(key.payload.sprite.colorMod.a), 255, "YSort sprite alpha initialized to 255");
    } else if (key.type == RenderableType::SQUARE_PRIMITIVE) {
      Check(std::abs(key.payload.square.rotation) < 1e-6f, "Debug overlay square rotation initialized to 0");
    }
  }
  registry.ValidateInvariants();
}

void TestCollisionsRaycastAndResolution() {
  std::cout << "[collision] Negative coord queries, Chasm vs Solid masks, DDA raycast, Circle/AABB resolution\n";
  Registry registry;
  registry.Set<GameConfig>(GameConfig{});
  registry.Set<CameraComponent>(CameraComponent{octarine::Rect{0, 0, 64, 64}, 1.0f});

  TilemapSystem sys;
  TilemapLoadOptions opts;
  opts.stitchMode = StitchMode::Toroidal;
  sys.LoadFromJsonString(registry, kTestLdtkJson, opts);

  // In Chunk_0_0 (64x64px, gridCols=2, gridRows=1):
  // Tile (0,0) [0..16, 0..16] = 0 (Empty)
  // Tile (1,0) [16..32, 0..16] = 1 (Solid)
  // Tile (2,0) [32..48, 0..16] = 2 (Chasm)
  // Tile (3,0) [48..64, 0..16] = 3 (Hazard)
  // Tile (3,3) [48..64, 48..64] = 1 (Solid)
  // Because gridCols=2,gridRows=1 in Toroidal mode, chunk (-2, -1) wraps to (0, 0)!
  // In chunk (-2, -1), tile (3, 3) is at global tile (-2*4 + 3, -1*4 + 3) = (-5, -1), world [-72, -8).
  CheckEq(sys.GetTileAt(-72.0f, -8.0f), kTileSolid, "negative coord (-72, -8) maps to wrapped tile (3,3) == Solid");
  Check(sys.IsSolidAt(20.0f, 8.0f, kTileMaskGroundBlocked), "Solid tile blocks ground units");
  Check(sys.IsSolidAt(36.0f, 8.0f, kTileMaskGroundBlocked), "Chasm tile blocks ground units");
  Check(!sys.IsSolidAt(36.0f, 8.0f, kTileMaskSolid), "Chasm tile does NOT block projectiles (kTileMaskSolid)");
  Check(sys.IsSolidAt(52.0f, 8.0f, kTileMaskHazard), "Hazard tile detected by kTileMaskHazard");

  // DDA Raycast: cast horizontally from (4, 8) to (60, 8):
  // With kTileMaskSolid, it should hit Tile (1,0) at x = 16.0!
  const auto hitSolid = sys.Raycast(4.0f, 8.0f, 60.0f, 8.0f, kTileMaskSolid);
  Check(hitSolid.hit, "Raycast hits Solid tile (1,0)");
  Check(std::abs(hitSolid.hitX - 16.0f) < 0.05f, "Raycast hits exact left face of tile (1,0) at x=16");
  Check(std::abs(hitSolid.normalX - (-1.0f)) < 0.01f, "Raycast normal is (-1, 0)");

  // Raycast across Chasm only (from (36, 40) to (36, 4) up through Chasm at (2, 1) [y=16..32]):
  // With kTileMaskSolid, Chasm is ignored so the ray reaches (36, 4) unblocked!
  const auto flyOverChasm = sys.Raycast(36.0f, 40.0f, 36.0f, 4.0f, kTileMaskSolid);
  Check(!flyOverChasm.hit, "Projectile raycast with kTileMaskSolid flies over Chasm");
  const auto blockedByChasm = sys.Raycast(36.0f, 40.0f, 36.0f, 4.0f, kTileMaskGroundBlocked);
  Check(blockedByChasm.hit, "Ground raycast with kTileMaskGroundBlocked stops at Chasm edge (y=32)");
  Check(std::abs(blockedByChasm.hitY - 32.0f) < 0.05f, "Chasm hitY == 32.0");

  // Circle resolution against Solid tile (1,0) [16..32, 0..16]:
  // Place circle of radius 6 at (13, 8) (overlapping x=16 by 3px) -> pushed left to x=10!
  const glm::vec2 resolvedCircle = sys.ResolveCircle(13.0f, 8.0f, 6.0f, kTileMaskGroundBlocked);
  Check(std::abs(resolvedCircle.x - 10.0f) < 0.05f, "ResolveCircle pushes overlapping circle out to x=10");

  // AABB resolution against Solid tile (1,0) [16..32, 0..16]:
  // Place 10x10 AABB at (8, 3) (right edge at 18 overlaps 16 by 2px) -> pushed left to x=6!
  const glm::vec2 resolvedAABB = sys.ResolveAABB(8.0f, 3.0f, 10.0f, 10.0f, kTileMaskGroundBlocked);
  Check(std::abs(resolvedAABB.x - 6.0f) < 0.05f, "ResolveAABB pushes overlapping box out to x=6");
}

void TestPropStreamingPoolingAndConsumedBitmask() {
  std::cout << "[props] ECS prop streaming, PoolableTag parking, and consumed-prop bitmask persistence\n";
  Registry registry;
  registry.Set<GameConfig>(GameConfig{});
  registry.Set<CameraComponent>(CameraComponent{octarine::Rect{0, 0, 64, 64}, 1.0f});
  auto& poolMgr = registry.Set<EntityPoolManager>(EntityPoolManager());

  const ArchetypeID propPoolId = poolMgr.RegisterPool(registry, [](Registry& reg) {
    const Entity e = reg.CreateEntity();
    reg.AddTag<PoolableTag>(e);
    return e;
  });

  sol::state lua;
  lua.open_libraries(sol::lib::base, sol::lib::table);
  lua["spawn_pooled_prop"] = [&registry, &poolMgr, &lua, propPoolId](const std::string& id, const float /*wx*/,
                                                                     const float /*wy*/, const sol::table& /*fields*/,
                                                                     const int32_t /*cx*/, const int32_t /*cy*/,
                                                                     const uint32_t /*pidx*/) -> sol::object {
    if (id == "Spawner") {
      sol::table pack = lua.create_table();
      pack[1] = poolMgr.Spawn(registry, propPoolId);
      pack[2] = poolMgr.Spawn(registry, propPoolId);
      return pack;
    }
    return sol::make_object(lua, poolMgr.Spawn(registry, propPoolId));
  };

  TilemapSystem sys;
  sys.SetPropSpawner(lua["spawn_pooled_prop"]);

  TilemapLoadOptions opts;
  opts.stitchMode = StitchMode::ArenaFixed;
  opts.loadRadius = 0;    // Only load center chunk (0,0)
  opts.unloadRadius = 0;  // Unload immediately when leaving (0,0)
  sys.LoadFromJsonString(registry, kTestLdtkJson, opts);
  registry.ValidateInvariants();

  // Chunk (0,0) has 2 entities in `Entities`: Brazier (propIndex=0 -> 1 entity) and Spawner (propIndex=1 -> table of 2
  // entities).
  int activeProps = 0;
  auto q = registry.CreateQuery<ChunkResidentComponent>();
  q->Update();
  q->ForEach([&](Entity /*e*/, const ChunkResidentComponent& res) {
    CheckEq(res.chunkX, 0, "spawned prop has chunkX == 0");
    CheckEq(res.chunkY, 0, "spawned prop has chunkY == 0");
    ++activeProps;
  });
  CheckEq(activeProps, 3, "3 props spawned (1 single Entity + 2 from table) when chunk (0,0) enters active window");

  // Mark propIndex=0 (Brazier) as consumed (destroyed/looted).
  sys.MarkPropConsumed(0, 0, 0u);
  Check(sys.IsPropConsumed(0, 0, 0u), "propIndex 0 marked consumed");
  Check(!sys.IsPropConsumed(0, 0, 1u), "propIndex 1 still unconsumed");

  // Also test high prop indices (> 64 and up to 255) supported by ConsumedPropMask
  sys.MarkPropConsumed(0, 0, 65u);
  sys.MarkPropConsumed(0, 0, 199u);
  Check(sys.IsPropConsumed(0, 0, 65u), "propIndex 65 marked consumed (words[1])");
  Check(!sys.IsPropConsumed(0, 0, 64u), "propIndex 64 still unconsumed");
  Check(sys.IsPropConsumed(0, 0, 199u), "propIndex 199 marked consumed (words[3])");
  Check(!sys.IsPropConsumed(0, 0, 200u), "propIndex 200 still unconsumed");

  // Move camera to chunk (5, 5) (out-of-bounds border chunk with 0 props) -> chunk (0,0) unloads and parks its 3 props!
  sys.UpdateActiveWindow(registry, 5, 5);
  registry.ValidateInvariants();
  int propsAtBorder = 0;
  q->Update();
  q->ForEach([&](Entity /*e*/, const ChunkResidentComponent& /*res*/) { ++propsAtBorder; });
  CheckEq(propsAtBorder, 0, "props despawned/parked when chunk (0,0) leaves outer window");

  // Move camera back to chunk (0, 0): only unconsumed propIndex=1 (2 entities in table) should respawn!
  sys.UpdateActiveWindow(registry, 0, 0);
  registry.ValidateInvariants();
  int respawnedProps = 0;
  uint32_t survivingPropIdx = 999u;
  q->Update();
  q->ForEach([&](Entity /*e*/, const ChunkResidentComponent& res) {
    ++respawnedProps;
    survivingPropIdx = res.propIndex;
  });
  CheckEq(respawnedProps, 2, "only unconsumed propIndex=1 (2 entities) respawns when revisiting chunk (0,0)");
  CheckEq(survivingPropIdx, 1u, "surviving prop is propIndex=1 (Spawner); consumed Brazier stayed gone");
}

void TestHotReloadFromDisk() {
  std::cout << "[hot-reload] FileWatcher detects .ldtk modification and rebuilds templates in-place\n";
  const auto tempDir = std::filesystem::temp_directory_path() / "octarine-ldtk-hotreload-test";
  std::error_code ec;
  std::filesystem::create_directories(tempDir, ec);
  const std::string ldtkPath = (tempDir / "test_map.ldtk").string();

  {
    std::ofstream out(ldtkPath, std::ios::trunc);
    out << kTestLdtkJson;
  }

  Registry registry;
  registry.Set<GameConfig>(GameConfig{});
  registry.Set<CameraComponent>(CameraComponent{octarine::Rect{0, 0, 64, 64}, 1.0f});

  TilemapSystem sys;
  Check(sys.Load(registry, ldtkPath), "loaded .ldtk file from disk");
  CheckEq(sys.GetTileAt(4.0f, 4.0f), kTileEmpty, "initially tile (0,0) is Empty (0)");

  // Modify tile (0,0) from 0 (Empty) to 1 (Solid) and deterministically advance filesystem timestamp.
  std::string modifiedJson = kTestLdtkJson;
  const auto pos = modifiedJson.find("0, 1, 2, 3,");
  Check(pos != std::string::npos, "located intGridCsv row in JSON");
  if (pos != std::string::npos) {
    modifiedJson.replace(pos, 11, "1, 1, 2, 3,");
  }
  {
    std::ofstream out(ldtkPath, std::ios::trunc);
    out << modifiedJson;
  }
  const auto futureTime = std::filesystem::last_write_time(ldtkPath, ec) + std::chrono::seconds(2);
  std::filesystem::last_write_time(ldtkPath, futureTime, ec);

  Check(sys.PollHotReload(registry, 0.5f, 0.1f), "PollHotReload detected modified .ldtk file");
  CheckEq(sys.GetHotReloadCount(), static_cast<uint64_t>(1), "hotReloadCount incremented to 1");
  CheckEq(sys.GetTileAt(4.0f, 4.0f), kTileSolid, "hot-reloaded template updated tile (0,0) to Solid (1)");

  std::filesystem::remove_all(tempDir, ec);
}

void TestDirectLoadFromDataAndBuilder() {
  std::cout << "[decoupled-ir] TilemapBuilder + TilemapSystem::LoadFromData with zero LDtk involvement\n";
  TilemapData data;
  data.sourceFormat = "procedural_cpp";
  data.tileSize = 16;
  data.chunkGridWidth = 4;
  data.chunkGridHeight = 4;

  TilesetDesc ts;
  ts.assetId = "dungeon_atlas";
  ts.relPath = "textures/dungeon.png";
  ts.textureWidth = 256.0f;
  ts.textureHeight = 256.0f;
  ts.tileGridSize = 16;
  data.tilesetAssets.emplace_back(ts.assetId, ts.relPath);

  ChunkTemplate tmpl;
  tmpl.identifier = "ProcChunk_0_0";
  tmpl.gridX = 0;
  tmpl.gridY = 0;
  tmpl.tileSize = 16;
  tmpl.gridWidth = 4;
  tmpl.gridHeight = 4;
  tmpl.collisions[0] = kTileEmpty;
  tmpl.collisions[1] = kTileSolid;

  TileLayerMesh groundMesh;
  groundMesh.layerName = "Floor";
  groundMesh.tilesetAssetId = ts.assetId;
  groundMesh.tilesetRelPath = ts.relPath;
  groundMesh.renderLayer = 0u;
  TilemapBuilder::ReserveLayerMesh(groundMesh, 1u);
  TilemapBuilder::AppendStaticTileQuad(groundMesh, ts,
                                       TileQuadDesc{0.0f, 0.0f, 32.0f, 16.0f, 16.0f, 1.0f, true, false});
  tmpl.staticLayers.push_back(std::move(groundMesh));

  // Two vertically stacked YSort tiles at x=16, y=16 (top) and y=32 (bottom).
  TilemapBuilder::AppendYSortTile(tmpl.ysortTiles, ts, TileQuadDesc{16.0f, 16.0f, 0.0f, 0.0f, 16.0f});
  TilemapBuilder::AppendYSortTile(tmpl.ysortTiles, ts, TileQuadDesc{16.0f, 32.0f, 0.0f, 16.0f, 16.0f});
  TilemapBuilder::GroupVerticalYSortTiles(tmpl.ysortTiles);
  Check(std::abs(tmpl.ysortTiles[0].sortLocalY - 48.0f) < 1e-4f, "upper YSort tile inherited bottom tile sortLocalY");

  data.templates.push_back(std::move(tmpl));
  TilemapBuilder::FinalizeTilemapData(data);

  Registry registry;
  registry.Set<GameConfig>(GameConfig{});
  registry.Set<CameraComponent>(CameraComponent{octarine::Rect{0, 0, 64, 64}, 1.0f});

  TilemapSystem sys;
  TilemapLoadOptions opts;
  opts.stitchMode = StitchMode::ArenaFixed;
  Check(sys.LoadFromData(registry, std::move(data), opts), "LoadFromData succeeded");
  CheckEq(sys.GetTilemapData().sourceFormat, std::string{"procedural_cpp"}, "sourceFormat preserved");
  Check(!sys.Reload(registry), "Reload on <data> tilemap safely returns false");
  Check(!sys.IsSolidAt(8.0f, 8.0f), "cell (0,0) is empty");
  Check(sys.IsSolidAt(24.0f, 8.0f), "cell (1,0) is solid");
  registry.ValidateInvariants();
}

void TestCustomFormatLoaderRegistration() {
  std::cout << "[format-registry] Custom format registration (.custommap) + hot-reload dispatch\n";
  int customLoadCalls = 0;
  uint8_t dynamicFirstCell = kTileEmpty;

  TilemapFormatLoader customLoader;
  customLoader.formatId = "custom_binary";
  customLoader.extensions = {".custommap"};
  customLoader.loadFromFile = [&](const std::string& path,
                                  const AssetManager* /*assets*/) -> std::optional<TilemapData> {
    std::ifstream in(path);
    if (!in.good()) {
      return std::nullopt;
    }
    ++customLoadCalls;
    TilemapData d;
    d.sourceFormat = "custom_binary";
    d.tileSize = 16;
    d.chunkGridWidth = 4;
    d.chunkGridHeight = 4;
    ChunkTemplate t;
    t.identifier = "Custom_0_0";
    t.gridWidth = 4;
    t.gridHeight = 4;
    t.collisions[0] = dynamicFirstCell;
    d.templates.push_back(std::move(t));
    TilemapBuilder::FinalizeTilemapData(d);
    return d;
  };
  TilemapLoaderRegistry::RegisterFormat(std::move(customLoader));
  Check(TilemapLoaderRegistry::HasFormat("custom_binary"), "HasFormat('custom_binary') is true");
  Check(TilemapLoaderRegistry::HasFormat(".custommap"), "HasFormat('.custommap') is true");

  const auto tempDir = std::filesystem::temp_directory_path() / "octarine-custommap-test";
  std::error_code ec;
  std::filesystem::create_directories(tempDir, ec);
  const std::string mapPath = (tempDir / "level.custommap").string();
  {
    std::ofstream out(mapPath, std::ios::trunc);
    out << "CUSTOM_V1";
  }

  Registry registry;
  registry.Set<GameConfig>(GameConfig{});
  registry.Set<CameraComponent>(CameraComponent{octarine::Rect{0, 0, 64, 64}, 1.0f});

  TilemapSystem sys;
  Check(sys.Load(registry, mapPath), "TilemapSystem::Load auto-detected .custommap format");
  CheckEq(customLoadCalls, 1, "custom loader invoked once on initial Load");
  CheckEq(sys.GetTilemapData().sourceFormat, std::string{"custom_binary"}, "sourceFormat is custom_binary");
  CheckEq(sys.GetTileAt(4.0f, 4.0f), kTileEmpty, "initial custommap cell (0,0) is Empty");

  dynamicFirstCell = kTileHazard;
  Check(sys.Reload(registry), "TilemapSystem::Reload re-invoked custom loader");
  CheckEq(customLoadCalls, 2, "custom loader invoked on Reload");
  CheckEq(sys.GetTileAt(4.0f, 4.0f), kTileHazard, "reloaded custommap cell (0,0) updated to Hazard");

  std::filesystem::remove_all(tempDir, ec);
  registry.ValidateInvariants();
}

class TestLuaBindingContext final : public LuaBindingContext {
 public:
  explicit TestLuaBindingContext(Registry* reg) : registry_(reg) {}
  [[nodiscard]] Registry* GetRegistry() const override { return registry_; }
  [[nodiscard]] SDL_Renderer* GetRenderer() const override { return nullptr; }
  [[nodiscard]] EngineContext& GetContext() override { return ctx_; }
  void LoadScene(const std::string& /*scenePath*/) override {}
  void ReloadScene() override {}
  void StopScene() override {}
  void TrackSceneAssets(const std::vector<std::string>& /*assetIds*/) override {}
  [[nodiscard]] bool IsBakeMode() const override { return false; }
  void RecordBakeValidationFailures(int /*failures*/) override {}
  [[nodiscard]] std::string GetProjectPath() const override { return {}; }
  std::string GetSaveDataPath() override { return {}; }
  void RequestQuit() override {}

 private:
  Registry* registry_ = nullptr;
  EngineContext ctx_{};
};

void TestLuaLoadDataProcedural() {
  std::cout << "[lua-data] tilemap.load_data builds procedural chunks, collisions, and props from Lua table\n";
  sol::state lua;
  lua.open_libraries(sol::lib::base, sol::lib::table, sol::lib::math);

  Registry registry;
  registry.Set<GameConfig>(GameConfig{});
  registry.Set<CameraComponent>(CameraComponent{octarine::Rect{0, 0, 64, 64}, 1.0f});

  TestLuaBindingContext bindCtx(&registry);
  LuaModuleBinding<TilemapModule>::install(lua, bindCtx);

  lua["spawned_prop_hp"] = 0;
  lua.set_function("make_test_prop", [&](const int hp) -> Entity {
    const Entity e = registry.CreateEntity();
    lua["spawned_prop_hp"] = hp;
    return e;
  });

  const auto res = lua.safe_script(R"LUA(
    tilemap.set_prop_spawner(function(id, wx, wy, fields, cx, cy, pidx)
      if id == "Chest" then
        return make_test_prop(fields.hp)
      end
      return nil
    end)

    local ok = tilemap.load_data({
      tile_size = 16,
      chunk_grid_width = 4,
      chunk_grid_height = 4,
      tilesets = {
        { id = "crypt_ts", file = "textures/crypt.png", width = 256, height = 256, tile_size = 16 }
      },
      templates = {
        {
          id = "LuaRoom_0_0",
          grid_x = 0,
          grid_y = 0,
          biome = "crypt",
          edge_north = "Open",
          edge_east = "Open",
          edge_south = "Open",
          edge_west = "Open",
          fields = { difficulty = 3, tag = "entry" },
          collisions = {
            0, 1, 2, 3,
            0, 0, 0, 0,
            0, 0, 0, 0,
            0, 0, 0, 0
          },
          static_layers = {
            {
              name = "Ground",
              tileset = "crypt_ts",
              render_layer = 0,
              render_depth = 0.0,
              tiles = {
                { gx = 0, gy = 0, src_x = 0, src_y = 0, flip_x = true }
              }
            },
            {
              name = "Decals",
              tileset = "crypt_ts",
              render_layer = 0,
              render_depth = 1.0,
              tiles = {
                { gx = 1, gy = 0, src_x = 16, src_y = 0 }
              }
            }
          },
          ysort_tiles = {
            { tileset = "crypt_ts", x = 16, y = 16, src_x = 16, src_y = 0 }
          },
          props = {
            { id = "Chest", x = 32, y = 32, fields = { hp = 77 } }
          }
        },
        {
          id = "LuaCorridor_NS",
          grid_x = 1,
          grid_y = 0,
          biome = "crypt",
          edge_north = "Path",
          edge_east = "Open",
          edge_south = "Path",
          edge_west = "Open",
          collisions = {
            1, 0, 0, 1,
            1, 0, 0, 1,
            1, 0, 0, 1,
            1, 0, 0, 1
          }
        }
      }
    }, { stitch_mode = "procedural_hash", seed = 42, load_radius = 0, unload_radius = 1, tile_scale = 2.0 })
    assert(ok, "tilemap.load_data returned false")
    assert(tilemap.is_loaded(), "tilemap.is_loaded() should be true")
    local cpw, cph, cgw, cgh, tsize = tilemap.get_chunk_size()
    assert(tsize == 32 and cpw == 128 and cph == 128 and cgw == 4 and cgh == 4, "tile_scale=2.0 should double tile/chunk pixel size")
    assert(not tilemap.is_solid_at(16, 16), "scaled cell (0,0) should be empty")
    assert(tilemap.is_solid_at(48, 16), "scaled cell (1,0) should be solid")
    local hit, hx, hy, nx, ny, dist, val = tilemap.raycast(8, 16, 120, 16)
    assert(hit and val == tilemap.TILE_SOLID, "raycast should hit solid cell (1,0)")

    local tmpls = tilemap.get_templates()
    assert(#tmpls == 2, "get_templates should return 2 templates")
    assert(tmpls[1].id == "LuaRoom_0_0" and tmpls[1].biome == "crypt", "template metadata preserved")
    assert(tmpls[1].fields.difficulty == 3 and tmpls[1].fields.tag == "entry", "template fields preserved")

    -- Procedural hash should filter out constrained socket templates (LuaCorridor_NS) in favor of unconstrained (LuaRoom_0_0)
    assert(tilemap.get_chunk_template_id(0, 0) == "LuaRoom_0_0", "procedural hash selects unconstrained template")
    assert(tilemap.set_chunk_override(0, 0, "LuaCorridor_NS"), "set_chunk_override should succeed for known template")
    assert(tilemap.get_chunk_template_id(0, 0) == "LuaCorridor_NS", "override should take effect on resident chunk")
    assert(tilemap.is_solid_at(16, 16), "LuaCorridor_NS cell (0,0) is solid")
    assert(not tilemap.is_solid_at(48, 16), "LuaCorridor_NS cell (1,0) is empty")
    tilemap.clear_chunk_overrides()
    assert(tilemap.get_chunk_template_id(0, 0) == "LuaRoom_0_0", "clear_chunk_overrides restores procedural template")
  )LUA",
                                   sol::script_pass_on_error);
  Check(res.valid(), "Lua tilemap.load_data script executed cleanly");
  CheckEq(lua["spawned_prop_hp"].get<int>(), 77, "prop spawner received Chest prop with fields.hp == 77");
  registry.ValidateInvariants();
}

void TestPaletteAndProceduralVariants() {
  std::cout << "[palette-variants] Palette extraction, SetVariantGenerator hook, SetStitchMode seed regeneration, "
               "and spawn_chance\n";
  TilemapData data;
  data.sourceFormat = "procedural_cpp";
  data.tileSize = 16;
  data.chunkGridWidth = 8;
  data.chunkGridHeight = 8;

  TilesetDesc ts;
  ts.assetId = "dungeon_atlas";
  ts.relPath = "textures/dungeon.png";
  ts.textureWidth = 256.0f;
  ts.textureHeight = 256.0f;
  ts.tileGridSize = 16;
  data.tilesetAssets.emplace_back(ts.assetId, ts.relPath);

  // Palette template at negative coordinates (-2, -2): must not skew playable gridCols/gridRows.
  ChunkTemplate palette;
  palette.identifier = "Chunk_Palette";
  palette.gridX = -2;
  palette.gridY = -2;
  palette.tileSize = 16;
  palette.gridWidth = 8;
  palette.gridHeight = 8;
  palette.collisions[0] = kTileSolid;
  TilemapBuilder::AppendYSortTile(palette.ysortTiles, ts, TileQuadDesc{0.0f, 0.0f, 16.0f, 16.0f, 16.0f});
  data.templates.push_back(std::move(palette));

  // Playable chunk at (0, 0) with custom open socket prefix ("OpenDesert") and a 0% spawn_chance prop.
  ChunkTemplate playable;
  playable.identifier = "Room_0_0";
  playable.gridX = 0;
  playable.gridY = 0;
  playable.tileSize = 16;
  playable.gridWidth = 8;
  playable.gridHeight = 8;
  playable.edgeNorth = "OpenDesert";
  playable.edgeEast = "open_sand";
  playable.edgeSouth = "none";
  playable.edgeWest = "*";
  Check(playable.IsUnconstrainedSocketTemplate(), "generic open/none/* socket prefixes are unconstrained");

  Check(TilemapBuilder::IsPaletteTemplateName("Chunk_Palette"), "IsPaletteTemplateName matches exact Chunk_Palette");
  Check(TilemapBuilder::IsPaletteTemplateName("Biome_PALETTE_Props"),
        "IsPaletteTemplateName matches mixed-case substring");
  Check(!TilemapBuilder::IsPaletteTemplateName("Room_0_0"), "IsPaletteTemplateName rejects non-palette name");

  octarine::tilemap::PropSpawnDesc zeroChanceProp;
  zeroChanceProp.identifier = "NeverSpawns";
  zeroChanceProp.localX = 0.0f;
  zeroChanceProp.localY = 0.0f;
  zeroChanceProp.fields["spawn_chance"] = 0.0;
  zeroChanceProp.fields["SpawnChance"] = 1.0;  // snake_case spawn_chance takes precedence over SpawnChance
  playable.propSpawns.push_back(zeroChanceProp);

  octarine::tilemap::PropSpawnDesc camelZeroProp;
  camelZeroProp.identifier = "NeverSpawns";
  camelZeroProp.localX = 16.0f;
  camelZeroProp.localY = 0.0f;
  camelZeroProp.propIndex = 1u;
  camelZeroProp.fields["SpawnChance"] = 0.0;
  playable.propSpawns.push_back(camelZeroProp);
  data.templates.push_back(std::move(playable));

  TilemapBuilder::FinalizeTilemapData(data);
  CheckEq(data.templates.size(), static_cast<size_t>(1), "Chunk_Palette stripped from playable templates");
  CheckEq(data.paletteTemplates.size(), static_cast<size_t>(1), "Chunk_Palette stored in paletteTemplates");
  CheckEq(data.gridCols, 1, "Chunk_Palette negative coords did not inflate gridCols");
  CheckEq(data.gridRows, 1, "Chunk_Palette negative coords did not inflate gridRows");

  Registry registry;
  registry.Set<GameConfig>(GameConfig{});
  registry.Set<CameraComponent>(CameraComponent{octarine::Rect{0, 0, 64, 64}, 1.0f});

  int spawnedNeverProps = 0;
  sol::state lua;
  lua.open_libraries(sol::lib::base);
  lua.set_function("on_prop", [&](const std::string& id) -> sol::object {
    if (id == "NeverSpawns") ++spawnedNeverProps;
    return sol::lua_nil;
  });

  uint32_t lastGeneratorSeed = 0u;
  TilemapSystem sys;
  sys.SetPropSpawner(lua["on_prop"]);
  sys.SetVariantGenerator([&](TilemapData& d, const int32_t variantCount, const uint32_t seed) {
    lastGeneratorSeed = seed;
    d.templateVariants.clear();
    if (variantCount <= 1 || d.templates.empty() || d.paletteTemplates.empty()) return;
    auto& vars = d.templateVariants[d.templates[0].identifier];
    for (int32_t v = 0; v < variantCount; ++v) {
      ChunkTemplate var = d.templates[0];
      var.ysortTiles = d.paletteTemplates[0].ysortTiles;
      vars.push_back(std::move(var));
    }
  });

  TilemapLoadOptions opts;
  opts.stitchMode = StitchMode::ProceduralHash;
  opts.seed = 100u;
  opts.variantCount = 3;
  opts.loadRadius = 0;
  opts.unloadRadius = 1;
  Check(sys.LoadFromData(registry, std::move(data), opts), "LoadFromData with palette + variants succeeded");
  CheckEq(lastGeneratorSeed, 100u, "VariantGenerator invoked with initial seed 100");

  const auto& loadedData = sys.GetTilemapData();
  const auto varIt = loadedData.templateVariants.find("Room_0_0");
  Check(varIt != loadedData.templateVariants.end(), "templateVariants populated for Room_0_0");
  if (varIt != loadedData.templateVariants.end()) {
    CheckEq(varIt->second.size(), static_cast<size_t>(3), "3 procedural variants generated for Room_0_0");
    Check(!varIt->second[0].ysortTiles.empty(), "VariantGenerator copied palette YSort tile into variant");
  }
  CheckEq(spawnedNeverProps, 0, "prop with spawn_chance=0.0 was never spawned");

  // Changing seed via SetStitchMode regenerates variants cleanly.
  sys.SetStitchMode(registry, StitchMode::ProceduralHash, 999u);
  CheckEq(sys.GetSeed(), 999u, "SetStitchMode updated seed to 999");
  CheckEq(lastGeneratorSeed, 999u, "VariantGenerator re-invoked when SetStitchMode changed seed");
  Check(sys.GetTilemapData().templateVariants.contains("Room_0_0"), "templateVariants regenerated after seed change");
  registry.ValidateInvariants();
}

void TestMultiChunkLevelSlicing() {
  std::cout << "[parser] Multi-chunk LDtk level auto-slicing (3x2 sub-chunks, collisions, props, YSort)\n";
  // Base chunk is 4x4 tiles (64x64 px), multi-chunk structure is 12x8 tiles (192x128 px => 3x2 chunks).
  const std::string multiChunkJson = R"JSON({
    "defaultGridSize": 16,
    "defs": {
      "tilesets": [
        { "uid": 1, "identifier": "test_tiles", "relPath": "tilesets/test.png", "pxWid": 64, "pxHei": 64, "tileGridSize": 16 }
      ]
    },
    "levels": [
      {
        "identifier": "Base_Wilderness",
        "worldX": 0, "worldY": 0, "pxWid": 64, "pxHei": 64,
        "fieldInstances": [],
        "layerInstances": [
          { "__identifier": "Collisions", "__type": "IntGrid", "__cWid": 4, "__cHei": 4, "__gridSize": 16, "intGridCsv": [0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0] }
        ]
      },
      {
        "identifier": "Chunk_Vault",
        "worldX": 128, "worldY": 0, "pxWid": 192, "pxHei": 128,
        "fieldInstances": [
          { "__identifier": "EdgeSouth", "__value": "Road" }
        ],
        "layerInstances": [
          {
            "__identifier": "Entities", "__type": "Entities", "__cWid": 12, "__cHei": 8, "__gridSize": 16,
            "entityInstances": [
              { "__identifier": "ScatterZone", "px": [16, 16], "width": 160, "height": 96, "__pivot": [0.0, 0.0], "fieldInstances": [] },
              { "__identifier": "VaultDoor", "px": [96, 112], "width": 16, "height": 16, "__pivot": [0.5, 0.5], "fieldInstances": [] }
            ]
          },
          {
            "__identifier": "Collisions", "__type": "IntGrid", "__cWid": 12, "__cHei": 8, "__gridSize": 16,
            "intGrid": [
              { "coordId": 0, "v": 1 },
              { "coordId": 90, "v": 4 }
            ]
          },
          {
            "__identifier": "Ground_Base", "__type": "Tiles", "__cWid": 12, "__cHei": 8, "__gridSize": 16, "__tilesetDefUid": 1,
            "gridTiles": [
              { "px": [0, 0], "src": [0, 0], "f": 0, "t": 0, "a": 1.0 },
              { "px": [80, 80], "src": [16, 0], "f": 0, "t": 1, "a": 1.0 }
            ]
          }
        ]
      }
    ]
  })JSON";

  auto parsedOpt = LdtkParser::ParseFromJsonString(multiChunkJson);
  Check(parsedOpt.has_value(), "Multi-chunk LDtk JSON parsed");
  if (!parsedOpt.has_value()) return;

  const auto& data = *parsedOpt;
  CheckEq(data.chunkGridWidth, 4, "Base chunkGridWidth preserved as 4");
  CheckEq(data.chunkGridHeight, 4, "Base chunkGridHeight preserved as 4");
  // 1 base chunk + (3 * 2 = 6) sliced sub-chunks = 7 templates
  CheckEq(data.templates.size(), static_cast<size_t>(7), "3x2 multi-chunk level sliced into 6 sub-chunk templates");

  const ChunkTemplate* sub00 = nullptr;
  const ChunkTemplate* sub11 = nullptr;
  for (const auto& t : data.templates) {
    if (t.identifier == "Chunk_Vault__0_0") sub00 = &t;
    if (t.identifier == "Chunk_Vault__1_1") sub11 = &t;
  }
  Check(sub00 != nullptr && sub11 != nullptr, "Sub-chunks Chunk_Vault__0_0 and Chunk_Vault__1_1 exist");
  if (sub00 != nullptr && sub11 != nullptr) {
    Check(std::abs(sub00->weight) < 1e-6f, "Sliced sub-chunk weight is 0.0 so random stitcher skips it");
    CheckEq(std::get<std::string>(sub00->fields.at("structure_id")), std::string{"Chunk_Vault"}, "structure_id set");
    CheckEq(std::get<int64_t>(sub00->fields.at("span_w")), int64_t{3}, "span_w is 3");
    CheckEq(std::get<int64_t>(sub00->fields.at("span_h")), int64_t{2}, "span_h is 2");
    CheckEq(sub00->GetCollisionLocal(0, 0), kTileSolid, "sub00 (0,0) inherited solid cell");
    // coordId 90 in 12x8 grid => gy = 90 / 12 = 7, gx = 90 % 12 = 6 => sub (1, 1) local (2, 3)
    CheckEq(sub11->GetCollisionLocal(2, 3), octarine::tilemap::kTileSurface,
            "sub11 (2,3) inherited road cell from coordId 90");
    CheckEq(sub11->edgeSouth, std::string{"Road"}, "Bottom-center sub-chunk (1,1) inherited EdgeSouth=Road");
    CheckEq(sub00->edgeNorth, std::string{}, "Unset outer edge stays empty rather than game-specific string");
    CheckEq(sub00->edgeEast, std::string{"__Internal"}, "Shared internal seam tagged __Internal");
    CheckEq(sub11->propSpawns.size(), static_cast<size_t>(2), "sub11 received clipped ScatterZone + VaultDoor point");
  }
}

void TestDataDrivenCollisionLayersAndOptions() {
  std::cout << "[data-driven] Data-driven collision layers, custom channels, default masks, and palette flags\n";

  const std::string multiLayerJson = R"JSON({
    "defaultGridSize": 16,
    "defs": { "tilesets": [] },
    "levels": [
      {
        "identifier": "Level_Arena", "worldX": 0, "worldY": 0, "pxWid": 64, "pxHei": 64,
        "fieldInstances": [],
        "layerInstances": [
          {
            "__identifier": "GroundCollisions", "__type": "IntGrid", "__cWid": 4, "__cHei": 4, "__gridSize": 16,
            "intGridCsv": [
              1, 0, 0, 0,
              0, 0, 0, 0,
              0, 0, 0, 0,
              0, 0, 0, 0
            ]
          },
          {
            "__identifier": "WallCollisions", "__type": "IntGrid", "__cWid": 4, "__cHei": 4, "__gridSize": 16,
            "intGridCsv": [
              0, 1, 0, 0,
              0, 0, 0, 0,
              0, 0, 0, 0,
              0, 0, 0, 0
            ]
          },
          {
            "__identifier": "HazardCollisions", "__type": "IntGrid", "__cWid": 4, "__cHei": 4, "__gridSize": 16,
            "intGridCsv": [
              0, 0, 1, 0,
              0, 0, 0, 0,
              0, 0, 0, 0,
              0, 0, 0, 0
            ]
          }
        ]
      },
      {
        "identifier": "Custom_Palette_Room", "worldX": 100, "worldY": 0, "pxWid": 64, "pxHei": 64,
        "fieldInstances": [
          { "__identifier": "is_palette", "__value": true }
        ],
        "layerInstances": []
      }
    ]
  })JSON";

  TilemapParseOptions parseOpts;
  parseOpts.collisionLayerRules = {
      {"ground", 0},
      {"wall", octarine::tilemap::kTileWall},
      {"hazard", octarine::tilemap::kTileHazard},
  };

  auto dataOpt = LdtkParser::ParseFromJsonString(multiLayerJson, "", parseOpts);
  Check(dataOpt.has_value(), "Parsed multi-layer JSON with custom collisionLayerRules");
  if (!dataOpt.has_value()) return;

  const auto& data = *dataOpt;
  CheckEq(data.paletteTemplates.size(), static_cast<size_t>(1), "Custom_Palette_Room extracted as palette template");
  if (!data.paletteTemplates.empty()) {
    CheckEq(data.paletteTemplates[0].identifier, std::string{"Custom_Palette_Room"},
            "Extracted palette template identifier matches");
    Check(data.paletteTemplates[0].isPalette, "Template isPalette flag is true");
  }

  CheckEq(data.templates.size(), static_cast<size_t>(1), "1 playable level template");
  if (!data.templates.empty()) {
    const auto& tmpl = data.templates[0];
    CheckEq(tmpl.GetCollisionLocal(0, 0), octarine::tilemap::kTileSolid, "Cell (0,0) is kTileSolid");
    CheckEq(tmpl.GetCollisionLocal(1, 0), octarine::tilemap::kTileWall, "Cell (1,0) is kTileWall");
    CheckEq(tmpl.GetCollisionLocal(2, 0), octarine::tilemap::kTileHazard, "Cell (2,0) is kTileHazard");
    CheckEq(tmpl.GetCollisionLocal(3, 0), octarine::tilemap::kTileEmpty, "Cell (3,0) is kTileEmpty");
  }

  Registry registry;
  registry.Set<GameConfig>(GameConfig{});
  registry.Set<CameraComponent>(CameraComponent{octarine::Rect{0, 0, 64, 64}, 1.0f});

  sol::state lua;
  lua.open_libraries(sol::lib::base, sol::lib::table, sol::lib::math);
  TestLuaBindingContext bindCtx(&registry);
  LuaModuleBinding<TilemapModule>::install(lua, bindCtx);

  CheckEq(lua["tilemap"]["TILE_WALL"].get<int>(), 5, "Lua TILE_WALL is 5");
  CheckEq(lua["tilemap"]["TILE_SURFACE"].get<int>(), 4, "Lua TILE_SURFACE is 4");
  CheckEq(lua["tilemap"]["TILE_1"].get<int>(), 1, "Lua TILE_1 is 1");
  CheckEq(lua["tilemap"]["TILE_7"].get<int>(), 7, "Lua TILE_7 is 7");
  CheckEq(lua["tilemap"]["MASK_WALL"].get<int>(), static_cast<int>(1u << 5u), "Lua MASK_WALL is 32");

  lua["multi_json"] = multiLayerJson;
  auto loadRes = lua.safe_script(R"LUA(
    return tilemap.load_json(multi_json, {
      collision_layers = {
        { match = "ground", value = tilemap.TILE_SOLID },
        { match = "wall", value = tilemap.TILE_WALL },
        { match = "hazard", value = tilemap.TILE_HAZARD },
      },
      solid_mask = tilemap.MASK_SOLID,
      raycast_mask = tilemap.MASK_WALL,
    })
  )LUA");
  Check(loadRes.valid() && loadRes.get<bool>(),
        "tilemap.load_json succeeded with Lua collision_layers & default masks");

  auto* sys = registry.TryGet<TilemapSystem>();
  Check(sys != nullptr, "TilemapSystem singleton exists in Registry");
  if (sys != nullptr) {
    CheckEq(sys->GetDefaultSolidMask(), static_cast<uint8_t>(octarine::tilemap::kTileMaskSolid),
            "sys default solid mask is MASK_SOLID");
    CheckEq(sys->GetDefaultRaycastMask(), static_cast<uint8_t>(octarine::tilemap::kTileMaskWall),
            "sys default raycast mask is MASK_WALL");

    Check(sys->IsSolidAt(8.0f, 8.0f), "Tile (0,0) is solid under default mask MASK_SOLID");
    Check(!sys->IsSolidAt(24.0f, 8.0f), "Tile (1,0) Wall is NOT solid under default mask MASK_SOLID");
    Check(sys->IsSolidAt(24.0f, 8.0f, octarine::tilemap::kTileMaskWall),
          "Tile (1,0) is solid when explicitly querying MASK_WALL");

    const auto hit = sys->Raycast(0.0f, 8.0f, 60.0f, 8.0f);
    Check(hit.hit, "Raycast hits wall under default raycast mask MASK_WALL");
    CheckEq(static_cast<int>(hit.tileValue), static_cast<int>(octarine::tilemap::kTileWall),
            "Raycast hit tileValue is kTileWall");

    auto maskScriptRes = lua.safe_script(R"LUA(
      tilemap.set_default_masks(tilemap.MASK_WALL, tilemap.MASK_SOLID)
      local s, r = tilemap.get_default_masks()
      return s, r
    )LUA");
    Check(maskScriptRes.valid(), "tilemap.set_default_masks / get_default_masks ran in Lua");
    CheckEq(maskScriptRes.get<int>(0), static_cast<int>(octarine::tilemap::kTileMaskWall),
            "Lua reported updated solid mask");
    CheckEq(maskScriptRes.get<int>(1), static_cast<int>(octarine::tilemap::kTileMaskSolid),
            "Lua reported updated raycast mask");
    Check(sys->IsSolidAt(24.0f, 8.0f), "Tile (1,0) Wall is now solid under updated default solid mask MASK_WALL");
  }
}

bool WriteGutteredTilesetPng(const std::string& path) {
  // 34x34 RGBA PNG: 2x2 grid of 16x16 tiles with a 1px transparent-black (0,0,0,0) gutter.
  // Top-left & bottom tiles = solid ground (200, 180, 120, 255); top-right tile = YSort (100, 210, 140, 255).
  constexpr int kSize = 34;
  std::vector<unsigned char> pixels(static_cast<std::size_t>(kSize) * static_cast<std::size_t>(kSize) * 4u, 0);
  auto fillTile = [&](const int ox, const int oy, const unsigned char r, const unsigned char g, const unsigned char b) {
    for (int y = 0; y < 16; ++y) {
      for (int x = 0; x < 16; ++x) {
        const size_t idx = (static_cast<size_t>(oy + y) * kSize + static_cast<size_t>(ox + x)) * 4u;
        pixels[idx + 0] = r;
        pixels[idx + 1] = g;
        pixels[idx + 2] = b;
        pixels[idx + 3] = 255;
      }
    }
  };
  fillTile(0, 0, 200, 180, 120);
  fillTile(17, 0, 100, 210, 140);
  fillTile(0, 17, 200, 180, 120);
  fillTile(17, 17, 200, 180, 120);
  return stbi_write_png(path.c_str(), kSize, kSize, 4, pixels.data(), kSize * 4) != 0;
}

void TestExpandSubpixelTargetPixelSnapping() {
  std::cout << "[expand-seams] Physical target-pixel snapping eliminates Expand/1080p tilemap & chunk seams\n";
  SDL_Init(0);

  const auto tempDir = std::filesystem::temp_directory_path() / "octarine-tilemap-expand-seam-test";
  std::error_code ec;
  std::filesystem::remove_all(tempDir, ec);
  std::filesystem::create_directories(tempDir, ec);
  const std::string tilesetPath = (tempDir / "gutter_tileset.png").string();
  Check(WriteGutteredTilesetPng(tilesetPath), "wrote 34x34 guttered tileset PNG");

  struct ViewportCase {
    const char* label;
    int logicalW;
    int logicalH;
    int targetW;
    int targetH;
  };
  const ViewportCase viewports[] = {
      {"Native1280x720->1080p", 1280, 720, 1920, 1080},
      {"Expand1314x720->1920x1052", 1314, 720, 1920, 1052},
  };
  struct CameraCase {
    float camX;
    float camY;
    float zoom;
  };
  const CameraCase cameras[] = {
      {-200.37f, -120.81f, 0.9f},
      {-240.13f, -150.49f, 0.911875f},
      {-63.55f, -63.55f, 1.013194f},
  };

  for (const auto& vp : viewports) {
    SDL_Surface* backbuf = SDL_CreateSurface(vp.targetW, vp.targetH, SDL_PIXELFORMAT_RGBA32);
    SDL_Renderer* sdlRenderer = backbuf != nullptr ? SDL_CreateSoftwareRenderer(backbuf) : nullptr;
    Check(sdlRenderer != nullptr, std::string(vp.label) + ": software SDL_Renderer created");
    if (sdlRenderer == nullptr) {
      SDL_DestroySurface(backbuf);
      continue;
    }

    Renderer renderer;
    renderer.SetLogicalSize(vp.logicalW, vp.logicalH);
    Check(renderer.EnsureSceneTargetSize(sdlRenderer, vp.targetW, vp.targetH),
          std::string(vp.label) + ": EnsureSceneTargetSize succeeded");

    Registry registry;
    auto& cfg = registry.Set<GameConfig>(GameConfig{});
    cfg.SetBaseWidth(1280);
    cfg.SetBaseHeight(720);
    cfg.windowWidth = vp.logicalW;
    cfg.windowHeight = vp.logicalH;

    auto& assets = registry.Set<AssetManager>(AssetManager());
    assets.SetDefaultScaleMode("pixelart");

    auto& ctx = registry.Set<EngineContext>(EngineContext{});
    ctx.sdlRenderer = sdlRenderer;
    ctx.assets = &assets;
    ctx.sceneRenderScale = renderer.GetRenderScale();
    ctx.sceneRenderScaleX = renderer.GetRenderScaleX();
    ctx.sceneRenderScaleY = renderer.GetRenderScaleY();

    registry.Set<RenderQueue>(RenderQueue(8192));
    registry.Set<CameraComponent>(CameraComponent{
        octarine::Rect{cameras[0].camX, cameras[0].camY, static_cast<float>(vp.logicalW) / cameras[0].zoom,
                       static_cast<float>(vp.logicalH) / cameras[0].zoom},
        cameras[0].zoom});

    TilemapData data;
    data.sourceFormat = "seam_test";
    data.tileSize = 16;
    data.chunkGridWidth = 4;
    data.chunkGridHeight = 4;
    TilesetDesc ts{"gutter_tiles", tilesetPath, 34.0f, 34.0f, 16};
    data.tilesetAssets.emplace_back(ts.assetId, ts.relPath);

    ChunkTemplate tmpl;
    tmpl.identifier = "Chunk_0_0";
    tmpl.tileSize = 16;
    tmpl.gridWidth = 4;
    tmpl.gridHeight = 4;
    TileLayerMesh groundMesh;
    groundMesh.layerName = "Ground";
    groundMesh.tilesetAssetId = ts.assetId;
    groundMesh.tilesetRelPath = ts.relPath;
    groundMesh.renderLayer = 0u;
    TilemapBuilder::ReserveLayerMesh(groundMesh, 16u);
    for (int ty = 0; ty < 4; ++ty) {
      for (int tx = 0; tx < 4; ++tx) {
        const float srcY = ((tx + ty) % 2 == 0) ? 0.0f : 17.0f;
        TilemapBuilder::AppendStaticTileQuad(
            groundMesh, ts,
            TileQuadDesc{static_cast<float>(tx * 16), static_cast<float>(ty * 16), 0.0f, srcY, 16.0f, 1.0f});
      }
    }
    tmpl.staticLayers.push_back(std::move(groundMesh));
    // Adjacent 2x2 YSort block in chunk (0,0) covering local [16..48, 16..48] (scaled 2x -> [32..96, 32..96]).
    for (int yy = 1; yy <= 2; ++yy) {
      for (int xx = 1; xx <= 2; ++xx) {
        TilemapBuilder::AppendYSortTile(
            tmpl.ysortTiles, ts,
            TileQuadDesc{static_cast<float>(xx * 16), static_cast<float>(yy * 16), 17.0f, 0.0f, 16.0f});
      }
    }
    data.templates.push_back(std::move(tmpl));
    TilemapBuilder::FinalizeTilemapData(data);

    TilemapSystem sys;
    TilemapLoadOptions loadOpts;
    loadOpts.stitchMode = StitchMode::Toroidal;
    loadOpts.tileScale = 2.0f;
    loadOpts.loadRadius = 6;
    loadOpts.unloadRadius = 7;
    Check(sys.LoadFromData(registry, std::move(data), loadOpts), std::string(vp.label) + ": LoadFromData succeeded");

    SDL_Texture* fallbackTex = assets.GetTexture("gutter_tiles");
    SDL_ScaleMode loadedMode = SDL_SCALEMODE_INVALID;
    Check(fallbackTex != nullptr && SDL_GetTextureScaleMode(fallbackTex, &loadedMode) &&
              loadedMode == SDL_SCALEMODE_NEAREST,
          std::string(vp.label) + ": fallback tileset texture forces SDL_SCALEMODE_NEAREST under pixelart default");
    assets.SetDefaultScaleMode("linear");
    assets.SetDefaultScaleMode("pixelart");
    loadedMode = SDL_SCALEMODE_INVALID;
    Check(SDL_GetTextureScaleMode(fallbackTex, &loadedMode) && loadedMode == SDL_SCALEMODE_NEAREST,
          std::string(vp.label) + ": fallback tileset retains SDL_SCALEMODE_NEAREST across SetDefaultScaleMode");

    const float scaleX = renderer.GetRenderScaleX();
    const float scaleY = renderer.GetRenderScaleY();

    for (size_t ci = 0; ci < sizeof(cameras) / sizeof(cameras[0]); ++ci) {
      const auto& camCfg = cameras[ci];
      auto& cam = registry.Get<CameraComponent>();
      cam.zoom = camCfg.zoom;
      cam.viewport = octarine::Rect{camCfg.camX, camCfg.camY, static_cast<float>(vp.logicalW) / camCfg.zoom,
                                    static_cast<float>(vp.logicalH) / camCfg.zoom};

      auto& rq = registry.Get<RenderQueue>();
      rq.Clear();
      sys.Tick(&registry);
      rq.Sort();

      int unalignedVertices = 0;
      for (const RenderKey& key : rq) {
        if (key.type != RenderableType::TILE_CHUNK) continue;
        const auto& cmd = key.payload.tileChunk;
        for (int v = 0; v < cmd.vertexCount; ++v) {
          const float px = cmd.vertices[v].position.x * scaleX;
          const float py = cmd.vertices[v].position.y * scaleY;
          if (std::abs(px - std::round(px)) > 0.01f || std::abs(py - std::round(py)) > 0.01f) {
            ++unalignedVertices;
          }
        }
      }
      CheckEq(unalignedVertices, 0,
              std::string(vp.label) + " cam#" + std::to_string(ci) + ": all tile vertices snap to target pixels");

      renderer.BeginScene(sdlRenderer);
      renderer.DrawQueue(rq, sdlRenderer);
      renderer.EndScene(sdlRenderer);

      SDL_SetRenderTarget(sdlRenderer, renderer.GetSceneTexture());
      SDL_Surface* readSurf = SDL_RenderReadPixels(sdlRenderer, nullptr);
      SDL_SetRenderTarget(sdlRenderer, nullptr);
      Check(readSurf != nullptr, std::string(vp.label) + " cam#" + std::to_string(ci) + ": readback scene texture");
      if (readSurf != nullptr) {
        int badPixels = 0;
        for (int py = 0; py < vp.targetH; ++py) {
          for (int px = 0; px < vp.targetW; ++px) {
            Uint8 r = 0, g = 0, b = 0, a = 0;
            SDL_ReadSurfacePixel(readSurf, px, py, &r, &g, &b, &a);
            const bool isGround = (r == 200 && g == 180 && b == 120);
            const bool isYsort = (r == 100 && g == 210 && b == 140);
            if (!isGround && !isYsort) {
              ++badPixels;
            }
          }
        }
        CheckEq(badPixels, 0,
                std::string(vp.label) + " cam#" + std::to_string(ci) + ": zero background/gutter seam pixels");

        // Also check interior of the chunk-(0,0) 2x2 YSort block [world 36..92, 36..92] has zero ground seam bleed.
        const int yx0 = static_cast<int>(std::ceil((38.0f - camCfg.camX) * camCfg.zoom * scaleX));
        const int yx1 = static_cast<int>(std::floor((90.0f - camCfg.camX) * camCfg.zoom * scaleX));
        const int yy0 = static_cast<int>(std::ceil((38.0f - camCfg.camY) * camCfg.zoom * scaleY));
        const int yy1 = static_cast<int>(std::floor((90.0f - camCfg.camY) * camCfg.zoom * scaleY));
        int ysortSeamPixels = 0;
        for (int py = std::max(0, yy0); py <= std::min(vp.targetH - 1, yy1); ++py) {
          for (int px = std::max(0, yx0); px <= std::min(vp.targetW - 1, yx1); ++px) {
            Uint8 r = 0, g = 0, b = 0, a = 0;
            SDL_ReadSurfacePixel(readSurf, px, py, &r, &g, &b, &a);
            if (r != 100 || g != 210 || b != 140) {
              ++ysortSeamPixels;
            }
          }
        }
        Check(yx1 > yx0 && yy1 > yy0,
              std::string(vp.label) + " cam#" + std::to_string(ci) + ": YSort patch is onscreen");
        CheckEq(ysortSeamPixels, 0,
                std::string(vp.label) + " cam#" + std::to_string(ci) + ": zero YSort tile seam pixels");
        SDL_DestroySurface(readSurf);
      }
    }

    registry.ValidateInvariants();
    renderer.DestroyScene();
    SDL_DestroyRenderer(sdlRenderer);
    SDL_DestroySurface(backbuf);
  }

  std::filesystem::remove_all(tempDir, ec);
  SDL_Quit();
}

void TestCachedTemplateLookupAndOverrides() {
  std::cout << "[cache] O(1) GetChunkTemplate & precomputed override/variant resolution\n";
  Registry registry;
  registry.Set<GameConfig>(GameConfig{});
  registry.Set<CameraComponent>(CameraComponent{octarine::Rect{0, 0, 512, 512}, 1.0f});

  octarine::tilemap::TilemapData data;
  data.tileSize = 16;
  data.chunkGridWidth = 8;
  data.chunkGridHeight = 8;
  data.gridCols = 2;
  data.gridRows = 1;

  for (int i = 0; i < 20; ++i) {
    octarine::tilemap::ChunkTemplate tmpl;
    tmpl.identifier = "Tmpl_" + std::to_string(i);
    tmpl.tileSize = 16;
    tmpl.gridWidth = 8;
    tmpl.gridHeight = 8;
    tmpl.weight = (i == 0) ? 1.0f : 0.0f;
    tmpl.collisions.fill(i == 19 ? octarine::tilemap::kTileWall : octarine::tilemap::kTileEmpty);
    data.templates.push_back(std::move(tmpl));
  }

  TilemapSystem sys;
  TilemapLoadOptions opts;
  opts.stitchMode = StitchMode::ProceduralHash;
  opts.seed = 42u;
  opts.loadRadius = 0;
  opts.unloadRadius = 0;
  opts.variantCount = 4;
  Check(sys.LoadFromData(registry, std::move(data), opts, "<cache-test>"), "LoadFromData succeeds");

  // Out-of-window chunk (10, -4) starts as Tmpl_0 (empty)
  const auto* baseOut = sys.GetChunkTemplate(10, -4);
  Check(baseOut != nullptr && baseOut->identifier == "Tmpl_0", "Out-of-window chunk resolves base template");
  Check(!sys.IsSolidAt(10.0f * 128.0f + 16.0f, -4.0f * 128.0f + 16.0f), "Base out-of-window chunk is open");

  // Override out-of-window chunk to Tmpl_19 (wall)
  Check(sys.SetChunkOverride(registry, 10, -4, "Tmpl_19"), "SetChunkOverride on out-of-window chunk succeeds");
  const auto* ovOut = sys.GetChunkTemplate(10, -4);
  Check(ovOut != nullptr && ovOut->identifier == "Tmpl_19", "GetChunkTemplate returns cached override");
  Check(sys.IsSolidAt(10.0f * 128.0f + 16.0f, -4.0f * 128.0f + 16.0f), "Overridden out-of-window chunk is solid");
  Check(!sys.SetChunkOverride(registry, 10, -4, "NonExistent"), "Unknown template override rejected");

  // SetStitchMode with new seed rebuilds variants and keeps override intact
  sys.SetStitchMode(registry, StitchMode::ProceduralHash, 99u);
  CheckEq(sys.GetChunkTemplateId(10, -4), std::string("Tmpl_19"), "Override survives SetStitchMode seed change");

  // ClearChunkOverrides restores base template
  sys.ClearChunkOverrides(registry);
  Check(!sys.IsSolidAt(10.0f * 128.0f + 16.0f, -4.0f * 128.0f + 16.0f),
        "ClearChunkOverrides clears resolved_overrides_");
}

void TestYSortTileFrustumCullingAndChunkBatching() {
  std::cout << "[cull+batch] Y-sort per-tile viewport culling & multi-chunk TILE_CHUNK batching\n";
  SDL_Init(SDL_INIT_VIDEO);

  SDL_Surface* backbuf = SDL_CreateSurface(128, 64, SDL_PIXELFORMAT_RGBA32);
  SDL_Renderer* sdlRenderer = backbuf != nullptr ? SDL_CreateSoftwareRenderer(backbuf) : nullptr;
  Check(sdlRenderer != nullptr, "cull+batch: software SDL_Renderer created");
  if (sdlRenderer == nullptr) {
    SDL_DestroySurface(backbuf);
    SDL_Quit();
    return;
  }

  SDL_Surface* tileSurf = SDL_CreateSurface(16, 16, SDL_PIXELFORMAT_RGBA32);
  const Uint32 green = SDL_MapSurfaceRGBA(tileSurf, 40, 210, 90, 255);
  SDL_FillSurfaceRect(tileSurf, nullptr, green);
  SDL_Texture* tileTex = SDL_CreateTextureFromSurface(sdlRenderer, tileSurf);
  SDL_DestroySurface(tileSurf);
  Check(tileTex != nullptr, "cull+batch: test tile texture created");

  // 1. Verify SubmitChunkRenderCommands culls out-of-viewport ysortTiles per tile.
  Registry registry;
  auto& cfg = registry.Set<GameConfig>(GameConfig{});
  cfg.windowWidth = 100;
  cfg.windowHeight = 100;
  auto& assets = registry.Set<AssetManager>(AssetManager());
  assets.AddTexture(sdlRenderer, "ytex", "");
  registry.Set<CameraComponent>(CameraComponent{octarine::Rect{0.0f, 0.0f, 100.0f, 100.0f}, 1.0f});
  auto& rq = registry.Set<RenderQueue>(RenderQueue(64));

  octarine::tilemap::TilemapData data;
  data.tileSize = 16;
  data.chunkGridWidth = 32;  // 512px chunk
  data.chunkGridHeight = 8;

  octarine::tilemap::ChunkTemplate tmpl;
  tmpl.identifier = "YSortCullChunk";
  tmpl.tileSize = 16;
  tmpl.gridWidth = 32;
  tmpl.gridHeight = 8;
  tmpl.weight = 1.0f;

  octarine::tilemap::YSortTileCmd visTile{};
  visTile.localX = 16.0f;
  visTile.localY = 16.0f;
  visTile.sortLocalY = 32.0f;
  visTile.width = 16.0f;
  visTile.height = 16.0f;
  visTile.cachedTexture = tileTex;
  tmpl.ysortTiles.push_back(visTile);

  octarine::tilemap::YSortTileCmd offscreenTile = visTile;
  offscreenTile.localX = 400.0f;  // well past viewW(100) + cullMargin(32)
  tmpl.ysortTiles.push_back(offscreenTile);

  data.templates.push_back(std::move(tmpl));

  TilemapSystem sys;
  TilemapLoadOptions opts;
  opts.loadRadius = 0;
  opts.unloadRadius = 0;
  Check(sys.LoadFromData(registry, std::move(data), opts, "<ysort-cull>"), "LoadFromData ysort cull test succeeds");
  sys.Tick(&registry);
  CheckEq(rq.Size(), size_t{1}, "SubmitChunkYSortTiles culls offscreen tile and keeps visible tile");

  // 2. Verify contiguous same-texture TILE_CHUNK commands coalesce and render every chunk quad accurately.
  Renderer renderer;
  renderer.SetLogicalSize(128, 64);
  Check(renderer.EnsureSceneTargetSize(sdlRenderer, 128, 64), "cull+batch: EnsureSceneTargetSize succeeds");

  RenderQueue batchQueue(16);
  const SDL_FColor white{1.0f, 1.0f, 1.0f, 1.0f};
  const int indices[6] = {0, 1, 2, 0, 2, 3};
  const SDL_Vertex leftChunk[4] = {
      {{8.0f, 8.0f}, white, {0.0f, 0.0f}},
      {{24.0f, 8.0f}, white, {1.0f, 0.0f}},
      {{24.0f, 24.0f}, white, {1.0f, 1.0f}},
      {{8.0f, 24.0f}, white, {0.0f, 1.0f}},
  };
  const SDL_Vertex rightChunk[4] = {
      {{80.0f, 24.0f}, white, {0.0f, 0.0f}},
      {{96.0f, 24.0f}, white, {1.0f, 0.0f}},
      {{96.0f, 40.0f}, white, {1.0f, 1.0f}},
      {{80.0f, 40.0f}, white, {0.0f, 1.0f}},
  };
  auto& c0 = batchQueue.EmplaceTileChunk(0, 0.0f, tileTex);
  c0.texture = tileTex;
  c0.vertices = leftChunk;
  c0.indices = indices;
  c0.vertexCount = 4;
  c0.indexCount = 6;
  c0.blendMode = SDL_BLENDMODE_BLEND;

  auto& c1 = batchQueue.EmplaceTileChunk(0, 1.0f, tileTex);
  c1.texture = tileTex;
  c1.vertices = rightChunk;
  c1.indices = indices;
  c1.vertexCount = 4;
  c1.indexCount = 6;
  c1.blendMode = SDL_BLENDMODE_BLEND;
  batchQueue.Sort();

  renderer.BeginScene(sdlRenderer);
  renderer.DrawQueue(batchQueue, sdlRenderer);
  renderer.EndScene(sdlRenderer, true);
  renderer.CompositeSceneToWindow(sdlRenderer, nullptr);

  SDL_Surface* readback = SDL_RenderReadPixels(sdlRenderer, nullptr);
  Check(readback != nullptr, "cull+batch: SDL_RenderReadPixels succeeded");
  if (readback != nullptr) {
    uint8_t r = 0, g = 0, b = 0, a = 0;
    SDL_ReadSurfacePixel(readback, 16, 16, &r, &g, &b, &a);
    Check(g > 180 && r < 80, "cull+batch: left coalesced TILE_CHUNK rendered green");
    SDL_ReadSurfacePixel(readback, 88, 32, &r, &g, &b, &a);
    Check(g > 180 && r < 80, "cull+batch: right coalesced TILE_CHUNK rendered green");
    SDL_DestroySurface(readback);
  }

  renderer.DestroyScene();
  SDL_DestroyTexture(tileTex);
  SDL_DestroyRenderer(sdlRenderer);
  SDL_DestroySurface(backbuf);
  SDL_Quit();
}

void TestExternalLdtklPakAndAtlasTilesetLifecycle() {
  std::cout << "[ldtk-ext+atlas+lifecycle] External .ldtkl (loose + pak), GetAtlasSlice UVs, tileset Release, "
               "prop_spawner contract, and stationary snap cache\n";
  SDL_Init(SDL_INIT_VIDEO);

  const std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / "octarine_tilemap_ext_atlas_test";
  std::error_code ec;
  std::filesystem::remove_all(tmpDir, ec);
  std::filesystem::create_directories(tmpDir / "maps" / "ext", ec);
  std::filesystem::create_directories(tmpDir / "textures", ec);

  // Write two 16x16 PNGs into the same atlas group so TextureAtlasBaker packs `crypt` at a non-zero slice or shared
  // atlas.
  std::vector<unsigned char> pxA(std::size_t{16} * 16 * 4, 200);
  std::vector<unsigned char> pxB(std::size_t{32} * 32 * 4, 120);
  Check(stbi_write_png((tmpDir / "textures" / "pad_big.png").string().c_str(), 32, 32, 4, pxB.data(), 32 * 4) != 0 &&
            stbi_write_png((tmpDir / "textures" / "crypt.png").string().c_str(), 16, 16, 4, pxA.data(), 16 * 4) != 0,
        "wrote atlas test PNGs");
  std::ofstream(tmpDir / "textures" / "pad_big.png.meta") << "return { atlas = \"world\", scale_mode = \"nearest\" }\n";
  std::ofstream(tmpDir / "textures" / "crypt.png.meta") << "return { atlas = \"world\", scale_mode = \"nearest\" }\n";

  // External .ldtkl file containing collisions, static tile, ysort tile, and a prop entity.
  std::ofstream(tmpDir / "maps" / "ext" / "Chunk_Ext.ldtkl") << R"JSON({
    "identifier": "Chunk_Ext",
    "pxWid": 64,
    "pxHei": 64,
    "layerInstances": [
      {
        "__identifier": "Entities",
        "__type": "Entities",
        "__gridSize": 16,
        "entityInstances": [
          { "__identifier": "Torch", "px": [16, 16], "width": 16, "height": 16, "fieldInstances": [] }
        ]
      },
      {
        "__identifier": "Props_YSort",
        "__type": "Tiles",
        "__gridSize": 16,
        "__tilesetDefUid": 1,
        "gridTiles": [ { "px": [0, 16], "src": [0, 0], "f": 0 } ]
      },
      {
        "__identifier": "Ground",
        "__type": "Tiles",
        "__gridSize": 16,
        "__tilesetDefUid": 1,
        "gridTiles": [ { "px": [0, 0], "src": [0, 0], "f": 0 } ]
      },
      {
        "__identifier": "Collisions",
        "__type": "IntGrid",
        "__cWid": 4,
        "__cHei": 4,
        "__gridSize": 16,
        "intGridCsv": [
          1, 0, 0, 0,
          0, 0, 0, 0,
          0, 0, 0, 0,
          0, 0, 0, 0
        ]
      }
    ]
  })JSON";

  std::ofstream(tmpDir / "maps" / "world_ext.ldtk") << R"JSON({
    "defaultGridSize": 16,
    "externalLevels": true,
    "defs": {
      "tilesets": [
        { "uid": 1, "identifier": "crypt", "relPath": "../textures/crypt.png", "pxWid": 16, "pxHei": 16, "tileGridSize": 16 }
      ]
    },
    "levels": [
      {
        "identifier": "Chunk_Ext",
        "worldX": 0,
        "worldY": 0,
        "pxWid": 64,
        "pxHei": 64,
        "externalRelPath": "ext/Chunk_Ext.ldtkl",
        "layerInstances": null
      }
    ]
  })JSON";

  // Missing, absolute, or escaping externalRelPath must fail cleanly rather than reading arbitrary files.
  std::ofstream(tmpDir / "maps" / "broken_ext.ldtk") << R"JSON({
    "defaultGridSize": 16,
    "levels": [
      { "identifier": "Broken", "worldX": 0, "worldY": 0, "pxWid": 64, "pxHei": 64,
        "externalRelPath": "ext/DoesNotExist.ldtkl", "layerInstances": null }
    ]
  })JSON";
  Check(!LdtkParser::ParseFromFile((tmpDir / "maps" / "broken_ext.ldtk").string(), nullptr).has_value(),
        "missing external .ldtkl fails LdtkParser::ParseFromFile instead of returning empty chunk");

  const std::filesystem::path outsideLdtkl = tmpDir / "outside_secret.ldtkl";
  const std::filesystem::path rootOutsideLdtkl = tmpDir.parent_path() / "octarine_tilemap_outside_secret.ldtkl";
  std::ofstream(outsideLdtkl) << R"JSON({ "layerInstances": [] })JSON";
  std::ofstream(rootOutsideLdtkl) << R"JSON({ "layerInstances": [] })JSON";
  std::ofstream(tmpDir / "maps" / "abs_ext.ldtk") << std::string(R"JSON({
    "defaultGridSize": 16,
    "levels": [
      { "identifier": "AbsEscape", "worldX": 0, "worldY": 0, "pxWid": 64, "pxHei": 64,
        "externalRelPath": ")JSON") + outsideLdtkl.generic_string() +
                                                         R"JSON(", "layerInstances": null }
    ]
  })JSON";
  Check(!LdtkParser::ParseFromFile((tmpDir / "maps" / "abs_ext.ldtk").string(), nullptr).has_value(),
        "absolute externalRelPath rejected by LdtkParser::ParseFromFile");

  std::ofstream(tmpDir / "maps" / "traversal_ext.ldtk") << R"JSON({
    "defaultGridSize": 16,
    "levels": [
      { "identifier": "TraversalEscape", "worldX": 0, "worldY": 0, "pxWid": 64, "pxHei": 64,
        "externalRelPath": "../outside_secret.ldtkl", "layerInstances": null }
    ]
  })JSON";
  Check(!LdtkParser::ParseFromFile((tmpDir / "maps" / "traversal_ext.ldtk").string(), nullptr).has_value(),
        "escaping ../ externalRelPath rejected without AssetManager");

  std::ofstream(tmpDir / "maps" / "root_traversal_ext.ldtk") << R"JSON({
    "defaultGridSize": 16,
    "levels": [
      { "identifier": "RootTraversalEscape", "worldX": 0, "worldY": 0, "pxWid": 64, "pxHei": 64,
        "externalRelPath": "../../octarine_tilemap_outside_secret.ldtkl", "layerInstances": null }
    ]
  })JSON";

  { std::ofstream(tmpDir / "config.ini") << "Title=ExtTest\nStartupScript=main.lua\n"; }

  {
    sol::state slashLua;
    slashLua.open_libraries(sol::lib::base, sol::lib::table);
    Registry slashReg;
    auto& slashCfg = slashReg.Set<GameConfig>(GameConfig{});
    Check(slashCfg.LoadConfigFromFile(tmpDir.string() + "/"), "GameConfig loaded path with trailing slash");
    AssetManager slashAssets;
    slashAssets.LoadGameConfig(slashCfg);
    Check(
        slashAssets.GetCatalog().Build(tmpDir.string(), slashLua, std::optional<ScaleMode>(ScaleMode::Nearest), false),
        "catalog built with trailing-slash base_path_");
    Check(!LdtkParser::ParseFromFile("maps/abs_ext.ldtk", &slashAssets).has_value(),
          "absolute externalRelPath rejected with AssetManager");
    Check(!LdtkParser::ParseFromFile("maps/root_traversal_ext.ldtk", &slashAssets).has_value(),
          "escaping ../../ externalRelPath outside project root rejected with AssetManager");
    Check(LdtkParser::ParseFromFile("maps/world_ext.ldtk", &slashAssets).has_value(),
          "trailing slash on base_path_ still resolves relative externalRelPath");
    Check(LdtkParser::ParseFromFile("world_ext.ldtk", &slashAssets).has_value(),
          "trailing slash on base_path_ resolves ResolveLdtkDirRelPath via catalog filename lookup");
  }

  SDL_Surface* surf = SDL_CreateSurface(128, 128, SDL_PIXELFORMAT_RGBA32);
  SDL_Renderer* sdlRenderer = surf != nullptr ? SDL_CreateSoftwareRenderer(surf) : nullptr;
  Check(sdlRenderer != nullptr, "software SDL_Renderer created for ext+atlas test");

  if (sdlRenderer != nullptr) {
    sol::state lua;
    lua.open_libraries(sol::lib::base, sol::lib::table);

    Registry registry;
    auto& cfg = registry.Set<GameConfig>(GameConfig{});
    Check(cfg.LoadConfigFromFile(tmpDir.string()), "GameConfig loaded temp dir");
    registry.Set<CameraComponent>(CameraComponent{octarine::Rect{0.0f, 0.0f, 128.0f, 128.0f}, 1.0f});
    registry.Set<RenderQueue>(RenderQueue(256));
    EngineContext ectx{};
    ectx.sdlRenderer = sdlRenderer;
    registry.Set<EngineContext>(ectx);

    auto& assets = registry.Set<AssetManager>(AssetManager{});
    assets.LoadGameConfig(cfg);
    Check(assets.GetCatalog().Build(tmpDir.string(), lua, std::optional<ScaleMode>(ScaleMode::Nearest), false),
          "catalog scanned .ldtk, .ldtkl, and atlas source PNGs");
    Check(TextureAtlasBaker{}.Run(assets.GetCatalog(), tmpDir.string()), "TextureAtlasBaker packed world atlas");

    const auto sliceOpt = assets.GetAtlasSlice("crypt");
    Check(sliceOpt.has_value(), "crypt tileset is packed into __atlas_world with an atlasSlice");

    // Pack into AssetPak and delete loose .ldtk / .ldtkl files to prove VFS pak loading works with zero loose files!
    const std::string pakPath = (tmpDir / "asset_bundle.pak").string();
    Check(AssetPak::Pack(assets.GetCatalog(), pakPath, tmpDir.string()), "AssetPak::Pack succeeded with .ldtkl");
    AssetPak pak;
    Check(pak.Open(pakPath), "AssetPak::Open succeeded");
    assets.SetAssetPak(&pak);
    std::filesystem::remove_all(tmpDir / "maps", ec);

    int spawnedProps = 0;
    lua["on_prop"] = [&](const std::string&, float, float, const sol::table&, int32_t, int32_t, uint32_t) -> Entity {
      ++spawnedProps;
      return registry.CreateEntity();
    };

    TilemapSystem sys;
    sys.SetPropSpawner(lua["on_prop"].get<sol::protected_function>());

    TilemapLoadOptions loadOpts;
    loadOpts.loadRadius = 0;
    loadOpts.unloadRadius = 0;
    Check(sys.Load(registry, "maps/world_ext.ldtk", loadOpts),
          "TilemapSystem::Load resolves .ldtk + external .ldtkl from AssetPak after loose files deleted");
    Check(sys.IsSolidAt(8.0f, 8.0f), "external .ldtkl IntGrid collision cell (0,0) loaded");
    Check(!sys.IsSolidAt(24.0f, 8.0f), "external .ldtkl empty cell (1,0) open");
    Check(spawnedProps == 1, "prop_spawner_ preserved across LoadFromData's internal Unload (ENG-LUA-06 contract)");
    Check(assets.RefCount("crypt") == 1 && assets.GetTexture("crypt") != nullptr,
          "TilemapSystem acquired tileset texture via AssetManager");

    // Verify atlasSlice UVs were composed onto both static layer vertices and YSortTileCmd::srcRect!
    const auto* extTmpl = sys.FindTemplateById("Chunk_Ext");
    Check(extTmpl != nullptr && !extTmpl->staticLayers.empty() && !extTmpl->ysortTiles.empty(),
          "Chunk_Ext has static and YSort layers");
    if (extTmpl != nullptr && sliceOpt.has_value() && !extTmpl->staticLayers.empty() && !extTmpl->ysortTiles.empty()) {
      float atlasW = 1.0f, atlasH = 1.0f;
      SDL_GetTextureSize(assets.GetTexture("crypt"), &atlasW, &atlasH);
      const float expectedU0 = (sliceOpt->x + TilemapBuilder::kUvInsetPx) / atlasW;
      const float expectedV0 = (sliceOpt->y + TilemapBuilder::kUvInsetPx) / atlasH;
      const auto& v0 = extTmpl->staticLayers[0].Vertices()[0];
      Check(std::abs(v0.tex_coord.x - expectedU0) < 1e-4f && std::abs(v0.tex_coord.y - expectedV0) < 1e-4f,
            "static layer UVs offset by GetAtlasSlice and normalized by atlas dimensions");
      Check(std::abs(extTmpl->ysortTiles[0].srcRect.x - (sliceOpt->x + TilemapBuilder::kUvInsetPx)) < 1e-4f &&
                std::abs(extTmpl->ysortTiles[0].srcRect.y - (sliceOpt->y + TilemapBuilder::kUvInsetPx)) < 1e-4f,
            "YSort tile srcRect offset by GetAtlasSlice");
    }

    // Stationary camera snap cache check:
    auto& rq = registry.Get<RenderQueue>();
    rq.Clear();
    sys.Tick(&registry);
    const auto chunkIt = sys.GetActiveChunks().begin();
    Check(chunkIt != sys.GetActiveChunks().end() && chunkIt->second.hasSnappedVertices,
          "ActiveChunk caches snapped static vertices after first Tick");
    const float snappedXBefore = chunkIt->second.layerScreenVertices[0][0].position.x;
    rq.Clear();
    sys.Tick(&registry);
    CheckEq(chunkIt->second.layerScreenVertices[0][0].position.x, snappedXBefore,
            "Stationary camera Tick reuses cached snapped vertices");
    registry.Get<CameraComponent>().viewport.x = 12.0f;
    rq.Clear();
    sys.Tick(&registry);
    Check(std::abs(chunkIt->second.layerScreenVertices[0][0].position.x - (snappedXBefore - 12.0f)) < 0.01f,
          "Moving camera invalidates snap cache and re-snaps vertices");

    // Unload releases tileset textures while preserving prop_spawner_; ClearPropSpawner clears it explicitly.
    sys.Unload(registry);
    CheckEq(assets.RefCount("crypt"), 0, "TilemapSystem::Unload releases acquired tileset refcount to 0");
    Check(assets.GetTexture("crypt") == nullptr,
          "TilemapSystem::Unload unloads backing atlas texture when unreferenced");

    sys.ClearPropSpawner();
    spawnedProps = 0;
    Check(sys.Load(registry, "maps/world_ext.ldtk", loadOpts), "re-Load after ClearPropSpawner succeeds");
    CheckEq(spawnedProps, 0, "ClearPropSpawner prevents stale Lua callback invocation on subsequent Load");

    // Calling LoadFromData directly with un-sliced procedural data after a prior LDtk Load must
    // still apply atlas slice remapping instead of inheriting data_pre_sliced_for_atlas_ == true.
    {
      TilemapData procData;
      procData.sourceFormat = "procedural_cpp";
      procData.tileSize = 16;
      procData.chunkGridWidth = 4;
      procData.chunkGridHeight = 4;
      TilesetDesc procTs;
      procTs.assetId = "crypt";
      procTs.relPath = "textures/crypt.png";
      procTs.textureWidth = 16.0f;
      procTs.textureHeight = 16.0f;
      procTs.tileGridSize = 16;
      procData.tilesetAssets.emplace_back(procTs.assetId, procTs.relPath);

      ChunkTemplate procTmpl;
      procTmpl.identifier = "Proc_0_0";
      procTmpl.tileSize = 16;
      procTmpl.gridWidth = 4;
      procTmpl.gridHeight = 4;
      TileLayerMesh procMesh;
      procMesh.layerName = "Floor";
      procMesh.tilesetAssetId = "crypt";
      procMesh.tilesetRelPath = "textures/crypt.png";
      TilemapBuilder::ReserveLayerMesh(procMesh, 1u);
      TilemapBuilder::AppendStaticTileQuad(procMesh, procTs, TileQuadDesc{0.0f, 0.0f, 0.0f, 0.0f, 16.0f});
      procTmpl.staticLayers.push_back(std::move(procMesh));
      TilemapBuilder::AppendYSortTile(procTmpl.ysortTiles, procTs, TileQuadDesc{0.0f, 0.0f, 0.0f, 0.0f, 16.0f});
      procData.templates.push_back(std::move(procTmpl));
      TilemapBuilder::FinalizeTilemapData(procData);

      Check(sys.LoadFromData(registry, std::move(procData), loadOpts), "LoadFromData after prior LDtk Load succeeds");
      const auto* loadedProc = sys.FindTemplateById("Proc_0_0");
      if (loadedProc != nullptr && sliceOpt.has_value() && !loadedProc->staticLayers.empty() &&
          !loadedProc->ysortTiles.empty()) {
        float atlasW = 1.0f, atlasH = 1.0f;
        SDL_GetTextureSize(assets.GetTexture("crypt"), &atlasW, &atlasH);
        const float expectedU0 = (sliceOpt->x + TilemapBuilder::kUvInsetPx) / atlasW;
        const float expectedV0 = (sliceOpt->y + TilemapBuilder::kUvInsetPx) / atlasH;
        const auto& pv0 = loadedProc->staticLayers[0].Vertices()[0];
        Check(std::abs(pv0.tex_coord.x - expectedU0) < 1e-4f && std::abs(pv0.tex_coord.y - expectedV0) < 1e-4f,
              "LoadFromData after Load remaps un-sliced static layer UVs onto atlas");
        Check(std::abs(loadedProc->ysortTiles[0].srcRect.x - (sliceOpt->x + TilemapBuilder::kUvInsetPx)) < 1e-4f,
              "LoadFromData after Load remaps un-sliced YSort tile srcRect onto atlas");
      }
    }
    sys.Unload(registry);

    assets.SetAssetPak(nullptr);
    SDL_DestroyRenderer(sdlRenderer);
  }
  SDL_DestroySurface(surf);
  std::filesystem::remove(rootOutsideLdtkl, ec);
  std::filesystem::remove_all(tmpDir, ec);
  SDL_Quit();
}

void TestTilemapMaterialLuaBindings() {
  std::cout << "[tilemap] tilemap.set_ysort_material & tilemap.set_layer_material Lua bindings + RenderQueue\n";
  Registry reg;
  GameConfig cfg;
  reg.Set<GameConfig>(cfg);
  reg.Set<CameraComponent>(CameraComponent{octarine::Rect{0.0f, 0.0f, 1280.0f, 720.0f}, 1.0f});
  auto& rq = reg.Set<RenderQueue>(RenderQueue(128));
  auto& sys = reg.Set<TilemapSystem>(TilemapSystem());

  TilemapData data;
  data.sourceFormat = "procedural_cpp";
  data.tileSize = 16;
  data.chunkGridWidth = 2;
  data.chunkGridHeight = 2;
  TilesetDesc ts;
  ts.assetId = "crypt";
  ts.textureWidth = 16.0f;
  ts.textureHeight = 16.0f;
  ts.tileGridSize = 16;
  data.tilesetAssets.emplace_back(ts.assetId, "");
  ChunkTemplate tmpl;
  tmpl.identifier = "Mat_0_0";
  tmpl.tileSize = 16;
  tmpl.gridWidth = 2;
  tmpl.gridHeight = 2;
  TileLayerMesh layer;
  layer.layerName = "Ground_Base";
  layer.tilesetAssetId = "crypt";
  TilemapBuilder::ReserveLayerMesh(layer, 1u);
  TilemapBuilder::AppendStaticTileQuad(layer, ts, TileQuadDesc{0.0f, 0.0f, 0.0f, 0.0f, 16.0f});
  tmpl.staticLayers.push_back(std::move(layer));
  TilemapBuilder::AppendYSortTile(tmpl.ysortTiles, ts, TileQuadDesc{0.0f, 0.0f, 0.0f, 0.0f, 16.0f});
  data.templates.push_back(std::move(tmpl));
  TilemapBuilder::FinalizeTilemapData(data);
  sys.SetVariantGenerator([](TilemapData& d, const int32_t variantCount, const uint32_t /*seed*/) {
    if (variantCount <= 1 || d.templates.empty()) return;
    auto& vars = d.templateVariants[d.templates[0].identifier];
    vars.clear();
    for (int32_t i = 0; i < variantCount; ++i) {
      ChunkTemplate copy = d.templates[0];
      copy.identifier = d.templates[0].identifier + "_v" + std::to_string(i);
      for (auto& l : copy.staticLayers) l.materialId = 0;
      vars.push_back(std::move(copy));
    }
  });
  TilemapLoadOptions loadOpts;
  loadOpts.variantCount = 2;
  Check(sys.LoadFromData(reg, std::move(data), loadOpts), "TilemapSystem LoadFromData succeeded for material test");

  sol::state lua;
  lua.open_libraries(sol::lib::base, sol::lib::table);
  TestLuaBindingContext ctx(&reg);
  LuaModuleBinding<TilemapModule>::install(lua, ctx);

  Check(lua.safe_script(R"(
    tilemap.set_ysort_material(31)
    ys_got = tilemap.get_ysort_material()
    layer_ok = tilemap.set_layer_material("Ground_Base", 17)
    layer_got = tilemap.get_layer_material("Ground_Base")
  )",
                        sol::script_pass_on_error)
            .valid(),
        "tilemap material Lua script executed cleanly");
  CheckEq(lua["ys_got"].get_or(-1), 31, "tilemap.get_ysort_material returns 31");
  Check(lua["layer_ok"].get_or(false), "tilemap.set_layer_material matched Ground_Base");
  CheckEq(lua["layer_got"].get_or(-1), 17, "tilemap.get_layer_material returns 17");

  rq.Clear();
  sys.Tick(&reg);
  bool sawStatic17 = false;
  bool sawYsort31 = false;
  for (const auto& key : rq) {
    if (key.type == RenderableType::TILE_CHUNK && key.materialId == 17) sawStatic17 = true;
    if (key.type == RenderableType::SPRITE && key.materialId == 31) sawYsort31 = true;
  }
  Check(sawStatic17, "Static tile chunk emitted with materialId 17");
  Check(sawYsort31, "YSort tile emitted with materialId 31");

  sys.SetStitchMode(reg, StitchMode::ProceduralHash, 999u);
  rq.Clear();
  sys.Tick(&reg);
  bool sawStatic17AfterSeedChange = false;
  for (const auto& key : rq) {
    if (key.type == RenderableType::TILE_CHUNK && key.materialId == 17) sawStatic17AfterSeedChange = true;
  }
  Check(sawStatic17AfterSeedChange, "Static layer material 17 survives SetStitchMode seed change on variants");

  sys.ClearMaterials();
  CheckEq(static_cast<int>(sys.GetYSortMaterial()), 0, "ClearMaterials resets ysort material to 0");
  CheckEq(static_cast<int>(sys.GetStaticLayerMaterial("Ground_Base")), 0,
          "ClearMaterials resets static layer material to 0");
  rq.Clear();
  sys.Tick(&reg);
  bool sawNonZeroAfterClear = false;
  for (const auto& key : rq) {
    if ((key.type == RenderableType::TILE_CHUNK || key.type == RenderableType::SPRITE) && key.materialId != 0) {
      sawNonZeroAfterClear = true;
    }
  }
  Check(!sawNonZeroAfterClear, "Tilemap emits materialId 0 on static and ysort tiles after ClearMaterials");
  reg.ValidateInvariants();
}

void TestParsedCacheExternalLevelsAndOnReload() {
  std::cout << "[tilemap] Parsed TilemapData cache, external .ldtkl watch, and tilemap.on_reload\n";
  const auto tempDir = std::filesystem::temp_directory_path() / "octarine_tilemap_hl3_cache_test";
  std::error_code ec;
  std::filesystem::remove_all(tempDir, ec);
  std::filesystem::create_directories(tempDir / "levels", ec);

  const auto rootFile = tempDir / "world.ldtk";
  const auto extFile = tempDir / "levels" / "level_0.ldtkl";

  auto writeLevel = [&](const int solidCellVal) {
    std::ofstream f(extFile, std::ios::trunc);
    f << R"JSON({
      "identifier": "Chunk_0_0", "worldX": 0, "worldY": 0, "pxWid": 64, "pxHei": 64,
      "fieldInstances": [],
      "layerInstances": [{
        "__identifier": "Collisions", "__type": "IntGrid", "__cWid": 4, "__cHei": 4, "__gridSize": 16,
        "intGridCsv": [)JSON"
      << solidCellVal << R"JSON(,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0]
      }]
    })JSON";
  };

  {
    std::ofstream f(rootFile, std::ios::trunc);
    f << R"JSON({
      "defaultGridSize": 16,
      "externalLevels": true,
      "defs": { "tilesets": [] },
      "levels": [
        { "identifier": "Chunk_0_0", "worldX": 0, "worldY": 0, "pxWid": 64, "pxHei": 64, "externalRelPath": "levels/level_0.ldtkl" }
      ]
    })JSON";
  }
  writeLevel(1);

  Registry reg;
  reg.Set<GameConfig>(GameConfig{});
  reg.Set<CameraComponent>(CameraComponent{octarine::Rect{0, 0, 64, 64}, 1.0f});

  sol::state lua;
  lua.open_libraries(sol::lib::base);
  uint64_t callbackRev = 0;
  uint64_t callbackCount = 0;
  lua.set_function("on_tm_reload", [&](const uint64_t rev, const uint64_t count) {
    callbackRev = rev;
    callbackCount = count;
  });

  TilemapSystem sys;
  sys.SetOnReload(lua["on_tm_reload"]);

  TilemapLoadOptions opts;
  opts.stitchMode = StitchMode::ArenaFixed;
  opts.loadRadius = 0;
  opts.unloadRadius = 1;

  Check(sys.Load(reg, rootFile.string(), opts), "Initial Load of external-level LDtk succeeds");
  CheckEq(sys.GetParseCacheMissCount(), static_cast<uint64_t>(1), "First load records 1 parse cache miss");
  CheckEq(sys.GetParseCacheHitCount(), static_cast<uint64_t>(0), "First load records 0 parse cache hits");
  CheckEq(sys.GetTileAt(8.0f, 8.0f), kTileSolid, "Initial external level collision tile is solid (1)");

  // Unload + Load with unchanged file stamps must hit parsed cache (zero re-parse).
  sys.Unload(reg);
  Check(sys.Load(reg, rootFile.string(), opts), "Second Load after Unload succeeds");
  CheckEq(sys.GetParseCacheHitCount(), static_cast<uint64_t>(1), "Second load hits parsed TilemapData cache");
  CheckEq(sys.GetParseCacheMissCount(), static_cast<uint64_t>(1), "Second load did not re-parse unchanged LDtk");

  // Modify ONLY the external .ldtkl file (bump mtime so FileWatcher detects it reliably).
  writeLevel(0);
  const auto curTime = std::filesystem::last_write_time(extFile, ec);
  std::filesystem::last_write_time(extFile, curTime + std::chrono::seconds(2), ec);

  const bool reloaded = sys.PollHotReload(reg, 0.5f, 0.1f);
  CheckEq(reloaded, true, "PollHotReload detects modification to external .ldtkl file");
  CheckEq(sys.GetTileAt(8.0f, 8.0f), kTileEmpty, "Reloaded external .ldtkl updated collision tile to empty (0)");
  CheckEq(callbackCount, static_cast<uint64_t>(1), "on_reload callback received hot_reload_count=1");
  CheckEq(callbackRev, sys.GetMapRevision(), "on_reload callback received current map_revision");

  // Next Unload + Load after reload hits the refreshed cache entry cleanly.
  sys.Unload(reg);
  Check(sys.Load(reg, rootFile.string(), opts), "Third Load after hot-reload succeeds");
  CheckEq(sys.GetParseCacheHitCount(), static_cast<uint64_t>(2), "Refreshed parsed cache hit after reload");
  CheckEq(sys.GetTileAt(8.0f, 8.0f), kTileEmpty, "Cached tilemap reflects updated external level");

  sys.ClearOnReload();
  sys.Unload(reg);
  std::filesystem::remove_all(tempDir, ec);
  reg.ValidateInvariants();
}

void TestLuaPaddedSolidAt() {
  std::cout << "[lua-padded-solid] tilemap.is_padded_solid_at 5-point center+cardinal, masks, and finite guards\n";

  Registry reg;
  reg.Set<GameConfig>(GameConfig{});
  sol::state lua;
  lua.open_libraries(sol::lib::base, sol::lib::math, sol::lib::table);
  TestLuaBindingContext ctx(&reg);
  LuaModuleBinding<TilemapModule>::install(lua, ctx);

  const auto res = lua.safe_script(R"LUA(
    -- Unloaded tilemap always returns false.
    assert(tilemap.is_padded_solid_at(24, 24, 16) == false, "unloaded tilemap should return false")

    -- 5x5 grid of 16px tiles (80x80 px):
    -- Row 0: 1 1 1 1 1
    -- Row 1: 1 0 0 0 1
    -- Row 2: 1 0 0 2 1   (cell (3,2) is TILE_CHASM=2)
    -- Row 3: 1 0 0 0 1
    -- Row 4: 1 1 1 1 1
    local ok = tilemap.load_data({
      tile_size = 16,
      chunk_grid_width = 5,
      chunk_grid_height = 5,
      templates = {
        {
          id = "PadArena",
          collisions = {
            1, 1, 1, 1, 1,
            1, 0, 0, 0, 1,
            1, 0, 0, 2, 1,
            1, 0, 0, 0, 1,
            1, 1, 1, 1, 1,
          },
        },
      },
    }, { stitch_mode = "arena_fixed", load_radius = 0, unload_radius = 1 })
    assert(ok == true, "load_data for padded solid test failed")

    -- Center solid (cell (0,0) -> (8,8)): true even with pad <= 0.
    assert(tilemap.is_padded_solid_at(8, 8, 0) == true, "center solid with pad=0")
    assert(tilemap.is_padded_solid_at(8, 8, -4) == true, "center solid with negative pad")

    -- Center open (cell (2,2) -> (40,40)): open with pad=4, hits chasm on +X at pad=10 with default mask.
    assert(tilemap.is_padded_solid_at(40, 40, 0) == false, "center open with pad=0")
    assert(tilemap.is_padded_solid_at(40, 40, 4) == false, "center open with small pad=4")
    assert(tilemap.is_padded_solid_at(40, 40, 10) == true, "+X probe hits chasm under default MASK_GROUND_BLOCKED")
    assert(tilemap.is_padded_solid_at(40, 40, 10, tilemap.MASK_SOLID) == false, "chasm ignored under MASK_SOLID")
    assert(tilemap.is_padded_solid_at(40, 40, 10, tilemap.MASK_CHASM) == true, "chasm matched under MASK_CHASM")

    -- Test each individual cardinal direction hitting wall (row/col 0 and 4):
    -- (-X) near left wall: (20, 40) is in open cell (1,2); x-6=14 hits wall cell (0,2).
    assert(tilemap.is_padded_solid_at(20, 40, 2) == false, "(-X) open before reaching wall")
    assert(tilemap.is_padded_solid_at(20, 40, 6) == true, "(-X) probe hits left wall")
    -- (+X) near right wall: (60, 24) is in open cell (3,1); x+6=66 hits wall cell (4,1).
    assert(tilemap.is_padded_solid_at(60, 24, 2) == false, "(+X) open before reaching wall")
    assert(tilemap.is_padded_solid_at(60, 24, 6) == true, "(+X) probe hits right wall")
    -- (-Y) near top wall: (40, 20) is in open cell (2,1); y-6=14 hits wall cell (2,0).
    assert(tilemap.is_padded_solid_at(40, 20, 2) == false, "(-Y) open before reaching wall")
    assert(tilemap.is_padded_solid_at(40, 20, 6) == true, "(-Y) probe hits top wall")
    -- (+Y) near bottom wall: (40, 60) is in open cell (2,3); y+6=66 hits wall cell (2,4).
    assert(tilemap.is_padded_solid_at(40, 60, 2) == false, "(+Y) open before reaching wall")
    assert(tilemap.is_padded_solid_at(40, 60, 6) == true, "(+Y) probe hits bottom wall")

    -- Exact equivalence against manual 5-point is_solid_at across a sample grid.
    local pad = 12
    local mask = tilemap.MASK_GROUND_BLOCKED
    for gx = 4, 76, 8 do
      for gy = 4, 76, 8 do
        local expected = tilemap.is_solid_at(gx, gy, mask)
          or tilemap.is_solid_at(gx + pad, gy, mask)
          or tilemap.is_solid_at(gx - pad, gy, mask)
          or tilemap.is_solid_at(gx, gy + pad, mask)
          or tilemap.is_solid_at(gx, gy - pad, mask)
        local got = tilemap.is_padded_solid_at(gx, gy, pad, mask)
        assert(got == expected, "5-point parity mismatch at " .. gx .. "," .. gy)
      end
    end

    -- Non-finite and out-of-range coordinates/pads return false safely.
    assert(tilemap.is_padded_solid_at(0/0, 40, 8) == false)
    assert(tilemap.is_padded_solid_at(40, 1/0, 8) == false)
    assert(tilemap.is_padded_solid_at(40, 40, 0/0) == false)
    assert(tilemap.is_padded_solid_at(40, 40, 1/0) == false)
    assert(tilemap.is_padded_solid_at(1e15, 40, 8) == false)
    tilemap.unload()
  )LUA",
                                   sol::script_pass_on_error);
  Check(res.valid(), "tilemap.is_padded_solid_at Lua test suite executed cleanly");
  if (!res.valid()) {
    const sol::error err = res;
    std::cerr << "  Lua error: " << err.what() << "\n";
  }
  reg.ValidateInvariants();
}

TilemapData BuildPoolChurnTilemapData() {
  TilemapData data;
  data.sourceFormat = "pool_churn_test";
  data.tileSize = 16;
  data.chunkGridWidth = 16;
  data.chunkGridHeight = 16;
  TilesetDesc ts{"pool_ts", "", 256.0f, 256.0f, 16};
  data.tilesetAssets.emplace_back(ts.assetId, ts.relPath);

  ChunkTemplate dense;
  dense.identifier = "Pool_Dense";
  dense.gridX = 0;
  dense.gridY = 0;
  dense.tileSize = 16;
  dense.gridWidth = 16;
  dense.gridHeight = 16;
  dense.weight = 1.0f;

  TileLayerMesh baseLayer;
  baseLayer.layerName = "Ground_Base";
  baseLayer.tilesetAssetId = ts.assetId;
  baseLayer.renderLayer = 0u;
  baseLayer.renderDepth = 0.0f;
  TilemapBuilder::ReserveLayerMesh(baseLayer, 256u);
  for (int ty = 0; ty < 16; ++ty) {
    for (int tx = 0; tx < 16; ++tx) {
      TilemapBuilder::AppendStaticTileQuad(
          baseLayer, ts, TileQuadDesc{static_cast<float>(tx * 16), static_cast<float>(ty * 16), 0.0f, 0.0f, 16.0f});
    }
  }
  dense.staticLayers.push_back(std::move(baseLayer));

  TileLayerMesh overlayLayer;
  overlayLayer.layerName = "Ground_Overlay";
  overlayLayer.tilesetAssetId = ts.assetId;
  overlayLayer.renderLayer = 0u;
  overlayLayer.renderDepth = 1.0f;
  TilemapBuilder::ReserveLayerMesh(overlayLayer, 64u);
  for (int ty = 0; ty < 8; ++ty) {
    for (int tx = 0; tx < 8; ++tx) {
      TilemapBuilder::AppendStaticTileQuad(
          overlayLayer, ts, TileQuadDesc{static_cast<float>(tx * 32), static_cast<float>(ty * 32), 16.0f, 0.0f, 16.0f});
    }
  }
  dense.staticLayers.push_back(std::move(overlayLayer));

  // Second template with fewer static layers (1 instead of 2) to verify mixed-layer pool recycling.
  ChunkTemplate sparse;
  sparse.identifier = "Pool_Sparse";
  sparse.gridX = 1;
  sparse.gridY = 0;
  sparse.tileSize = 16;
  sparse.gridWidth = 16;
  sparse.gridHeight = 16;
  sparse.weight = 1.0f;

  TileLayerMesh sparseLayer;
  sparseLayer.layerName = "Ground_Base";
  sparseLayer.tilesetAssetId = ts.assetId;
  sparseLayer.renderLayer = 0u;
  sparseLayer.renderDepth = 0.0f;
  TilemapBuilder::ReserveLayerMesh(sparseLayer, 64u);
  for (int ty = 0; ty < 8; ++ty) {
    for (int tx = 0; tx < 8; ++tx) {
      TilemapBuilder::AppendStaticTileQuad(
          sparseLayer, ts, TileQuadDesc{static_cast<float>(tx * 32), static_cast<float>(ty * 32), 32.0f, 0.0f, 16.0f});
    }
  }
  sparse.staticLayers.push_back(std::move(sparseLayer));

  data.templates.push_back(std::move(dense));
  data.templates.push_back(std::move(sparse));
  TilemapBuilder::FinalizeTilemapData(data);
  return data;
}

void VerifySnappedChunkParityAtCamera(Registry& reg, TilemapSystem& pooledSys, const float camX, const float camY) {
  auto& cam = reg.Get<CameraComponent>();
  cam.viewport.x = camX;
  cam.viewport.y = camY;
  auto& rq = reg.Get<RenderQueue>();
  rq.Clear();
  pooledSys.Tick(&reg);

  Registry freshReg;
  freshReg.Set<GameConfig>(GameConfig{});
  freshReg.Set<CameraComponent>(cam);
  auto& freshRq = freshReg.Set<RenderQueue>(RenderQueue(4096));
  TilemapSystem freshSys;
  TilemapLoadOptions freshOpts;
  freshOpts.stitchMode = StitchMode::Toroidal;
  freshOpts.loadRadius = 1;
  freshOpts.unloadRadius = 2;
  Check(freshSys.LoadFromData(freshReg, BuildPoolChurnTilemapData(), freshOpts, "<fresh-parity>"),
        "fresh baseline TilemapSystem loaded");
  freshRq.Clear();
  freshSys.Tick(&freshReg);

  int vertexMismatches = 0;
  for (const auto& [key, freshChunk] : freshSys.GetActiveChunks()) {
    const auto it = pooledSys.GetActiveChunks().find(key);
    if (it == pooledSys.GetActiveChunks().end() || freshChunk.templatePtr == nullptr) {
      ++vertexMismatches;
      continue;
    }
    const size_t layers = freshChunk.templatePtr->staticLayers.size();
    for (size_t li = 0; li < layers; ++li) {
      const auto& a = it->second.layerScreenVertices[li];
      const auto& b = freshChunk.layerScreenVertices[li];
      if (a.size() != b.size()) {
        ++vertexMismatches;
        continue;
      }
      for (size_t vi = 0; vi < a.size(); ++vi) {
        if (std::bit_cast<uint32_t>(a[vi].position.x) != std::bit_cast<uint32_t>(b[vi].position.x) ||
            std::bit_cast<uint32_t>(a[vi].position.y) != std::bit_cast<uint32_t>(b[vi].position.y)) {
          ++vertexMismatches;
        }
      }
    }
  }
  CheckEq(vertexMismatches, 0, "recycled chunks match fresh baseline vertices bit-for-bit after teleport");
}

void TestActiveChunkBufferPoolRecyclingAndUnload() {
  std::cout << "[chunk-pool] ActiveChunk buffer pool recycles buffers across camera scroll churn & cleans on Unload\n";
  Registry reg;
  reg.Set<GameConfig>(GameConfig{});
  reg.Set<CameraComponent>(CameraComponent{octarine::Rect{0.0f, 0.0f, 512.0f, 512.0f}, 1.0f});
  auto& rq = reg.Set<RenderQueue>(RenderQueue(4096));

  TilemapSystem sys;
  TilemapLoadOptions opts;
  opts.stitchMode = StitchMode::Toroidal;
  opts.loadRadius = 1;
  opts.unloadRadius = 2;
  Check(sys.LoadFromData(reg, BuildPoolChurnTilemapData(), opts, "<pool-test>"), "loaded pool test tilemap");
  CheckEq(sys.GetActiveChunkCount(), size_t{9}, "initial 3x3 active window has 9 chunks");
  CheckEq(sys.GetPooledChunkCount(), size_t{0}, "initial chunk pool is empty");
  CheckEq(sys.GetChunkPoolReuseCount(), uint64_t{0}, "initial chunk pool reuse count is 0");

  // Warm steady-state horizontal scrolling (5 chunk crossings fill the 4x3 horizontal hysteresis band
  // and give every pooled chunk dense-layer vertex capacity).
  for (int step = 1; step <= 6; ++step) {
    reg.Get<CameraComponent>().viewport.x = static_cast<float>(step * 256);
    rq.Clear();
    sys.Tick(&reg);
  }
  const uint64_t reusesAfterWarmup = sys.GetChunkPoolReuseCount();
  Check(reusesAfterWarmup > 0u, "camera scrolling across unload ring recycles evicted ActiveChunks");

  const std::size_t warmHorizBytes = sys.GetEstimatedMemoryBytes().activeAndVariantMeshBytes;
  std::unordered_set<const SDL_Vertex*> knownBuffers;
  for (const auto& [_, chunk] : sys.GetActiveChunks()) {
    if (!chunk.layerScreenVertices.empty() && chunk.layerScreenVertices[0].data() != nullptr) {
      knownBuffers.insert(chunk.layerScreenVertices[0].data());
    }
  }

  // 20 additional horizontal chunk crossings must incur 0 bytes of steady-state mesh buffer growth!
  for (int step = 7; step <= 26; ++step) {
    reg.Get<CameraComponent>().viewport.x = static_cast<float>(step * 256) + 13.5f;
    rq.Clear();
    sys.Tick(&reg);
  }
  CheckEq(sys.GetEstimatedMemoryBytes().activeAndVariantMeshBytes, warmHorizBytes,
          "steady-state horizontal scroll churn has 0 bytes mesh buffer growth across 20 chunk crossings");
  Check(sys.GetChunkPoolReuseCount() >= reusesAfterWarmup + 60u,
        "chunk pool reuse counter advances on every horizontal chunk crossing");

  size_t reusedBufferHits = 0u;
  for (const auto& [_, chunk] : sys.GetActiveChunks()) {
    if (!chunk.layerScreenVertices.empty() && knownBuffers.contains(chunk.layerScreenVertices[0].data())) {
      ++reusedBufferHits;
    }
  }
  Check(reusedBufferHits > 0u, "active chunks after 20 scroll steps reuse earlier layerScreenVertices heap buffers");

  // Diagonal + reversal churn stays bounded to the 5x5 outer hysteresis ring (<= 25 active + pooled chunks).
  for (int step = 1; step <= 16; ++step) {
    const int cx = (step <= 8) ? (26 + step) : (34 - (step - 8) * 2);
    const int cy = (step <= 8) ? step : (8 - (step - 8));
    reg.Get<CameraComponent>().viewport.x = static_cast<float>(cx * 256) + 5.25f;
    reg.Get<CameraComponent>().viewport.y = static_cast<float>(cy * 256) - 7.75f;
    rq.Clear();
    sys.Tick(&reg);
  }
  Check(sys.GetActiveChunkCount() + sys.GetPooledChunkCount() <= size_t{25},
        "diagonal scroll churn keeps active + pooled chunks bounded by 5x5 hysteresis window");

  // Far jump evicts all previous chunks into the bounded pool and produces bit-exact vertices vs a fresh system.
  VerifySnappedChunkParityAtCamera(reg, sys, 25600.25f, -12800.75f);
  Check(sys.GetPooledChunkCount() > 0u && sys.GetPooledChunkCount() <= size_t{25},
        "evicted chunks remain bounded inside chunk pool after teleport");

  // Shrinking window radii trims the pool bound immediately.
  sys.SetWindowRadii(0, 0);
  Check(sys.GetPooledChunkCount() <= size_t{1}, "SetWindowRadii(0, 0) trims chunk pool to <= 1");

  // Unload clears both active_chunks_ and chunk_pool_, leaving 0 retained active/pooled mesh bytes.
  sys.Unload(reg);
  CheckEq(sys.GetActiveChunkCount(), size_t{0}, "Unload clears active chunks");
  CheckEq(sys.GetPooledChunkCount(), size_t{0}, "Unload clears pooled chunks");
  CheckEq(sys.GetEstimatedMemoryBytes().activeAndVariantMeshBytes, std::size_t{0U},
          "Unload releases all active and pooled mesh memory");

  // Re-loading after Unload works cleanly with zero stale refs.
  Check(sys.LoadFromData(reg, BuildPoolChurnTilemapData(), opts, "<pool-reload>"), "re-Load after Unload succeeds");
  CheckEq(sys.GetActiveChunkCount(), size_t{9}, "re-Load restores 3x3 active window cleanly");
  sys.Unload(reg);

  // ActiveChunk pool recycling with prop spawner: evicted chunks despawn props and recycled chunks reuse spawnedProps
  // cleanly with zero leaked entities.
  {
    TilemapData propMap = BuildPoolChurnTilemapData();
    for (auto& tmpl : propMap.templates) {
      octarine::tilemap::PropSpawnDesc prop{};
      prop.identifier = "PoolCrate";
      prop.localX = 64.0F;
      prop.localY = 64.0F;
      prop.width = 16.0F;
      prop.height = 16.0F;
      tmpl.propSpawns.push_back(prop);
    }
    TilemapBuilder::FinalizeTilemapData(propMap);

    sol::state lua;
    lua.open_libraries(sol::lib::base, sol::lib::table);
    lua.new_usertype<Entity>("Entity", "id", &Entity::id);
    int spawnedTotal = 0;
    lua["spawn_pool_prop"] = [&reg, &spawnedTotal](const std::string& /*id*/, float /*wx*/, float /*wy*/,
                                                   const sol::table& /*fields*/, int32_t /*cx*/, int32_t /*cy*/,
                                                   uint32_t /*pidx*/) -> Entity {
      ++spawnedTotal;
      return reg.CreateEntity();
    };

    TilemapSystem propSys;
    propSys.SetPropSpawner(lua["spawn_pool_prop"]);
    TilemapLoadOptions propOpts;
    propOpts.stitchMode = StitchMode::Toroidal;
    propOpts.loadRadius = 0;
    propOpts.unloadRadius = 0;
    reg.Get<CameraComponent>().viewport.x = 0.0F;
    reg.Get<CameraComponent>().viewport.y = 0.0F;
    Check(propSys.LoadFromData(reg, propMap, propOpts, "<pool-props>"), "loaded prop-spawner pool churn map");
    for (int step = 1; step <= 6; ++step) {
      reg.Get<CameraComponent>().viewport.x = static_cast<float>(step * 256);
      rq.Clear();
      propSys.Tick(&reg);
      reg.Update(1.0F / 60.0F);
    }
    Check(propSys.GetChunkPoolReuseCount() >= 5u, "prop-spawner churn recycles pooled ActiveChunk entries");
    Check(spawnedTotal >= 7, "prop spawner runs on each newly activated chunk");
    auto residentQ = reg.CreateQuery<ChunkResidentComponent>();
    residentQ->Update();
    int liveResidents = 0;
    residentQ->ForEach([&](Entity, const ChunkResidentComponent&) { ++liveResidents; });
    CheckEq(liveResidents, 1, "only active 1x1 chunk retains live prop entities after pool recycling");
    propSys.Unload(reg);
    reg.Update(1.0F / 60.0F);
    residentQ->Update();
    liveResidents = 0;
    residentQ->ForEach([&](Entity, const ChunkResidentComponent&) { ++liveResidents; });
    CheckEq(liveResidents, 0, "Unload cleans up all remaining spawned prop entities with zero leaks");
  }
  reg.ValidateInvariants();
}

TilemapData BuildDdaCacheTestData() {
  TilemapData data;
  data.sourceFormat = "dda_cache_test";
  data.tileSize = 16;
  data.chunkGridWidth = 16;
  data.chunkGridHeight = 16;

  ChunkTemplate openTmpl;
  openTmpl.identifier = "Dda_Open";
  openTmpl.gridX = 0;
  openTmpl.gridY = 0;
  openTmpl.tileSize = 16;
  openTmpl.gridWidth = 16;
  openTmpl.gridHeight = 16;
  openTmpl.weight = 1.0f;
  // Interior pillars and seam tiles so multi-chunk rays and seam-straddling circles collide deterministically.
  openTmpl.collisions[static_cast<size_t>(4 * 16 + 10)] = kTileSolid;
  openTmpl.collisions[static_cast<size_t>(7 * 16 + 3)] = kTileChasm;
  openTmpl.collisions[static_cast<size_t>(11 * 16 + 12)] = octarine::tilemap::kTileWall;
  openTmpl.collisions[static_cast<size_t>(15 * 16 + 15)] = kTileSolid;  // bottom-right corner seam
  openTmpl.collisions[static_cast<size_t>(0 * 16 + 15)] = kTileSolid;   // top-right corner seam

  ChunkTemplate corridorTmpl;
  corridorTmpl.identifier = "Dda_Corridor";
  corridorTmpl.gridX = 1;
  corridorTmpl.gridY = 0;
  corridorTmpl.tileSize = 16;
  corridorTmpl.gridWidth = 16;
  corridorTmpl.gridHeight = 16;
  corridorTmpl.weight = 1.0f;
  corridorTmpl.collisions[static_cast<size_t>(0 * 16 + 0)] = kTileSolid;   // top-left corner seam
  corridorTmpl.collisions[static_cast<size_t>(15 * 16 + 0)] = kTileSolid;  // bottom-left corner seam
  corridorTmpl.collisions[static_cast<size_t>(5 * 16 + 6)] = kTileHazard;
  corridorTmpl.collisions[static_cast<size_t>(8 * 16 + 9)] = kTileSolid;

  ChunkTemplate overrideTmpl;
  overrideTmpl.identifier = "Dda_Override";
  overrideTmpl.gridX = 0;
  overrideTmpl.gridY = 1;
  overrideTmpl.tileSize = 16;
  overrideTmpl.gridWidth = 16;
  overrideTmpl.gridHeight = 16;
  overrideTmpl.weight = 0.0f;
  for (int ty = 2; ty <= 13; ++ty) {
    overrideTmpl.collisions[static_cast<size_t>(ty) * 16u + 8u] = octarine::tilemap::kTileWall;
  }
  overrideTmpl.collisions[static_cast<size_t>(0 * 16 + 0)] = kTileChasm;

  data.templates.push_back(std::move(openTmpl));
  data.templates.push_back(std::move(corridorTmpl));
  data.templates.push_back(std::move(overrideTmpl));
  TilemapBuilder::FinalizeTilemapData(data);
  return data;
}

void CheckRaycastHitsBitExact(const octarine::tilemap::TileRaycastHit& got,
                              const octarine::tilemap::TileRaycastHit& expected, const std::string& label) {
  CheckEq(got.hit, expected.hit, label + ": hit");
  CheckEq(std::bit_cast<uint32_t>(got.hitX), std::bit_cast<uint32_t>(expected.hitX), label + ": hitX");
  CheckEq(std::bit_cast<uint32_t>(got.hitY), std::bit_cast<uint32_t>(expected.hitY), label + ": hitY");
  CheckEq(std::bit_cast<uint32_t>(got.normalX), std::bit_cast<uint32_t>(expected.normalX), label + ": normalX");
  CheckEq(std::bit_cast<uint32_t>(got.normalY), std::bit_cast<uint32_t>(expected.normalY), label + ": normalY");
  CheckEq(std::bit_cast<uint32_t>(got.distance), std::bit_cast<uint32_t>(expected.distance), label + ": distance");
  CheckEq(got.tileValue, expected.tileValue, label + ": tileValue");
  CheckEq(got.tileX, expected.tileX, label + ": tileX");
  CheckEq(got.tileY, expected.tileY, label + ": tileY");
}

void CheckVec2BitExact(const glm::vec2 got, const glm::vec2 expected, const std::string& label) {
  CheckEq(std::bit_cast<uint32_t>(got.x), std::bit_cast<uint32_t>(expected.x), label + ": x");
  CheckEq(std::bit_cast<uint32_t>(got.y), std::bit_cast<uint32_t>(expected.y), label + ": y");
}

void TestDdaChunkCacheLookupReduction() {
  std::cout << "[dda-cache] ChunkTileQueryCache eliminates redundant same-chunk lookups\n";
  Registry reg;
  reg.Set<GameConfig>(GameConfig{});
  reg.Set<CameraComponent>(CameraComponent{octarine::Rect{0.0f, 0.0f, 256.0f, 256.0f}, 1.0f});

  TilemapSystem sys;
  TilemapLoadOptions opts;
  opts.stitchMode = StitchMode::Toroidal;
  opts.loadRadius = 1;
  opts.unloadRadius = 2;
  Check(sys.LoadFromData(reg, BuildDdaCacheTestData(), opts, "<dda-lookup>"), "loaded DDA cache lookup test map");
  Check(sys.SetChunkOverride(reg, 1, 0, "Dda_Override"), "applied chunk override at (1, 0)");

  auto uncached = [&sys](const int32_t gx, const int32_t gy) noexcept { return sys.GetTileByGlobalCoord(gx, gy); };

  // 1. Single-chunk raycast spanning 10+ tiles inside chunk (0, 0): exactly 1 chunk template lookup.
  int singleChunkLookups = 0;
  octarine::tilemap::ChunkTileQueryCache singleRayCache(16, 16, [&](const int32_t cx, const int32_t cy) noexcept {
    ++singleChunkLookups;
    return sys.GetChunkTemplate(cx, cy);
  });
  const auto gotSingle =
      octarine::tilemap::RaycastTilemap(8.0f, 72.0f, 232.0f, 72.0f, 16, kTileMaskGroundBlocked, singleRayCache);
  const auto expSingle =
      octarine::tilemap::RaycastTilemap(8.0f, 72.0f, 232.0f, 72.0f, 16, kTileMaskGroundBlocked, uncached);
  CheckRaycastHitsBitExact(gotSingle, expSingle, "single-chunk cached raycast");
  CheckEq(singleChunkLookups, 1, "10-tile intra-chunk raycast performs exactly 1 chunk template lookup");
  Check(singleRayCache.HasCachedChunk() && singleRayCache.LastChunkX() == 0 && singleRayCache.LastChunkY() == 0,
        "ChunkTileQueryCache tracks cached chunk coordinates (0, 0)");

  // 2. Multi-chunk ray crossing (-1, 0) -> (0, 0) -> overridden (1, 0): only 1 lookup per chunk crossed.
  int multiChunkLookups = 0;
  octarine::tilemap::ChunkTileQueryCache multiRayCache(16, 16, [&](const int32_t cx, const int32_t cy) noexcept {
    ++multiChunkLookups;
    return sys.GetChunkTemplate(cx, cy);
  });
  const auto gotMulti = octarine::tilemap::RaycastTilemap(-200.0f, 96.0f, 480.0f, 96.0f, 16,
                                                          octarine::tilemap::kTileMaskWall, multiRayCache);
  const auto expMulti =
      octarine::tilemap::RaycastTilemap(-200.0f, 96.0f, 480.0f, 96.0f, 16, octarine::tilemap::kTileMaskWall, uncached);
  Check(gotMulti.hit, "multi-chunk ray hits wall inside overridden chunk (1, 0)");
  CheckRaycastHitsBitExact(gotMulti, expMulti, "multi-chunk cached raycast with override");
  CheckEq(multiChunkLookups, 3, "42-tile 3-chunk raycast performs exactly 3 chunk lookups");

  // 3. Intra-chunk ResolveCircle (9 tiles across 2 passes): exactly 1 chunk template lookup.
  int circleLookups = 0;
  octarine::tilemap::ChunkTileQueryCache circleCache(16, 16, [&](const int32_t cx, const int32_t cy) noexcept {
    ++circleLookups;
    return sys.GetChunkTemplate(cx, cy);
  });
  const glm::vec2 gotCircle =
      octarine::tilemap::ResolveCircleVsTilemap(164.0f, 68.0f, 14.0f, 16, kTileMaskGroundBlocked, circleCache);
  const glm::vec2 expCircle =
      octarine::tilemap::ResolveCircleVsTilemap(164.0f, 68.0f, 14.0f, 16, kTileMaskGroundBlocked, uncached);
  CheckVec2BitExact(gotCircle, expCircle, "intra-chunk cached ResolveCircle");
  CheckEq(circleLookups, 1, "multi-tile intra-chunk ResolveCircle performs exactly 1 chunk lookup");

  // 4. Null chunk template caching avoids re-querying null chunks on consecutive steps.
  int nullLookups = 0;
  octarine::tilemap::ChunkTileQueryCache nullCache(16, 16, [&](int32_t, int32_t) noexcept -> const ChunkTemplate* {
    ++nullLookups;
    return nullptr;
  });
  for (int tx = 0; tx < 16; ++tx) {
    CheckEq(nullCache(tx, 0), kTileEmpty, "null chunk cache returns kTileEmpty");
  }
  CheckEq(nullLookups, 1, "null chunk template cached for all 16 tiles in same chunk");
  reg.ValidateInvariants();
}

void VerifyDdaParityBatch(const TilemapSystem& sys, const std::string& tag) {
  auto uncached = [&sys](const int32_t gx, const int32_t gy) noexcept { return sys.GetTileByGlobalCoord(gx, gy); };
  const uint8_t masks[] = {kTileMaskSolid, kTileMaskGroundBlocked, octarine::tilemap::kTileMaskWall, kTileMaskHazard};
  const float rayCoords[][4] = {
      {-300.0f, -200.0f, 450.0f, 340.0f},   {420.0f, 120.0f, -420.0f, -80.0f}, {-16.5f, 40.0f, 540.0f, 40.0f},
      {1200.0f, -900.0f, 1800.0f, -650.0f},  // out-of-window chunks including overrides
      {-1400.0f, 700.0f, -900.0f, 950.0f},
  };
  for (const uint8_t mask : masks) {
    for (size_t i = 0; i < sizeof(rayCoords) / sizeof(rayCoords[0]); ++i) {
      const auto& r = rayCoords[i];
      const auto got = sys.Raycast(r[0], r[1], r[2], r[3], mask);
      const auto exp = octarine::tilemap::RaycastTilemap(r[0], r[1], r[2], r[3], sys.GetTileSize(), mask, uncached);
      CheckRaycastHitsBitExact(got, exp, tag + " ray#" + std::to_string(i));
    }
  }

  // Seam-straddling circles & AABBs at 4-chunk negative/positive origin corner, chunk seams, and out-of-window chunks.
  const float circleCases[][3] = {
      {0.0f, 0.0f, 18.0f},    {-2.0f, -2.0f, 12.0f},     {256.0f, 0.0f, 16.0f},     {254.0f, 254.0f, 20.0f},
      {164.0f, 68.0f, 10.0f}, {1664.0f, -960.0f, 18.0f}, {-1152.0f, 832.0f, 22.0f}, {384.0f, 100.0f, 16.0f},
  };
  for (const uint8_t mask : masks) {
    for (size_t i = 0; i < sizeof(circleCases) / sizeof(circleCases[0]); ++i) {
      const auto& c = circleCases[i];
      const glm::vec2 gotC = sys.ResolveCircle(c[0], c[1], c[2], mask);
      const glm::vec2 expC =
          octarine::tilemap::ResolveCircleVsTilemap(c[0], c[1], c[2], sys.GetTileSize(), mask, uncached);
      CheckVec2BitExact(gotC, expC, tag + " circle#" + std::to_string(i));

      const glm::vec2 gotB = sys.ResolveAABB(c[0] - c[2], c[1] - c[2], c[2] * 2.0f, c[2] * 2.0f, mask);
      const glm::vec2 expB = octarine::tilemap::ResolveAABBVsTilemap(c[0] - c[2], c[1] - c[2], c[2] * 2.0f, c[2] * 2.0f,
                                                                     sys.GetTileSize(), mask, uncached);
      CheckVec2BitExact(gotB, expB, tag + " aabb#" + std::to_string(i));
    }
  }
}

void TestDdaChunkCacheMultiChunkAndOverrideParity() {
  std::cout << "[dda-cache] Raycast, ResolveCircle, and ResolveAABB bit-exact parity across seams & overrides\n";
  Registry reg;
  reg.Set<GameConfig>(GameConfig{});
  reg.Set<CameraComponent>(CameraComponent{octarine::Rect{0.0f, 0.0f, 256.0f, 256.0f}, 1.0f});

  TilemapSystem sys;
  TilemapLoadOptions opts;
  opts.stitchMode = StitchMode::Toroidal;
  opts.loadRadius = 1;
  opts.unloadRadius = 2;
  Check(sys.LoadFromData(reg, BuildDdaCacheTestData(), opts, "<dda-parity>"), "loaded DDA parity tilemap");

  // Resident + out-of-window chunk overrides (including negative coordinates).
  Check(sys.SetChunkOverride(reg, 0, 0, "Dda_Override"), "override resident (0,0)");
  Check(sys.SetChunkOverride(reg, -1, -1, "Dda_Override"), "override resident (-1,-1)");
  Check(sys.SetChunkOverride(reg, 6, -4, "Dda_Override"), "override out-of-window (6,-4)");
  Check(sys.SetChunkOverride(reg, -5, 3, "Dda_Override"), "override out-of-window (-5,3)");

  VerifyDdaParityBatch(sys, "toroidal+overrides");

  sys.SetStitchMode(reg, StitchMode::ProceduralHash, 777u);
  VerifyDdaParityBatch(sys, "procedural+overrides");

  sys.SetStitchMode(reg, StitchMode::ArenaFixed, 777u);
  VerifyDdaParityBatch(sys, "arena+overrides");

  sys.ClearChunkOverrides(reg);
  VerifyDdaParityBatch(sys, "arena+cleared");
  reg.ValidateInvariants();
}

constexpr float ReferenceNextFloatUp(const float x) noexcept {
  if (x >= std::numeric_limits<float>::max()) {
    return x;
  }
  if (x == 0.0F) {
    return std::bit_cast<float>(std::uint32_t{1U});
  }
  const auto bits = std::bit_cast<std::uint32_t>(x);
  const std::uint32_t nextBits = (x > 0.0F) ? (bits + 1U) : (bits - 1U);
  return std::bit_cast<float>(nextBits);
}

constexpr float ReferenceNextFloatDown(const float x) noexcept {
  if (x <= std::numeric_limits<float>::lowest()) {
    return x;
  }
  if (x == 0.0F) {
    return std::bit_cast<float>(std::uint32_t{0x80000001U});
  }
  const auto bits = std::bit_cast<std::uint32_t>(x);
  const std::uint32_t nextBits = (x < 0.0F) ? (bits + 1U) : (bits - 1U);
  return std::bit_cast<float>(nextBits);
}

float ReferenceSnapTargetPixelToLogical(const double targetPx, const float safeScale) noexcept {
  const auto scale = static_cast<double>(safeScale);
  auto logical = static_cast<float>(targetPx / scale);
  const auto targetPxF = static_cast<float>(targetPx);
  for (int i = 0; i < 8; ++i) {
    const float prod = logical * safeScale;
    if (targetPx > 0.0 && prod < targetPxF) {
      logical = ReferenceNextFloatUp(logical);
    } else if (targetPx < 0.0 && prod > targetPxF) {
      logical = ReferenceNextFloatDown(logical);
    } else {
      break;
    }
  }
  return logical;
}

void ReferenceComputeSnappedLogicalQuadBounds(const double worldStart, const double worldSize, const double camCoord,
                                              const double zoom, const float renderScale, float& outMin,
                                              float& outMax) noexcept {
  const float safeScale = (renderScale > 0.001F) ? renderScale : 1.0F;
  const auto scale = static_cast<double>(safeScale);
  const double startTargetPx = std::round((worldStart - camCoord) * zoom * scale);
  const double endTargetPx = std::round((worldStart + worldSize - camCoord) * zoom * scale);
  const double spanPx = std::max(1.0, endTargetPx - startTargetPx);

  outMin = ReferenceSnapTargetPixelToLogical(startTargetPx, safeScale);
  outMax = ReferenceSnapTargetPixelToLogical(endTargetPx, safeScale);
  if (outMax <= outMin) {
    outMax = outMin + (1.0F / safeScale);
  }
  const auto minSpan = static_cast<float>(spanPx);
  for (int i = 0; i < 8; ++i) {
    if ((outMax - outMin) * safeScale >= minSpan) {
      break;
    }
    outMax = ReferenceNextFloatUp(outMax);
  }
}

void TestUnitScaleSnapFastPathBitExactParity() {
  std::cout << "[snap-fastpath] SnapTargetPixelToLogical & ComputeSnappedLogicalQuadBounds scale==1.0f bit-exact\n";
  const double targetValues[] = {
      0.0,
      -0.0,
      1.0,
      -1.0,
      2.0,
      -2.0,
      16.0,
      -16.0,
      512.0,
      -512.0,
      1280.0,
      -1280.0,
      1920.0,
      -1920.0,
      0.5,
      -0.5,
      1.5,
      -1.5,
      15.5,
      -15.5,
      1023.5,
      -1023.5,
      0.25,
      -0.25,
      0.3,
      -0.3,
      8388607.0,
      -8388607.0,
      8388607.5,
      -8388607.5,
      8388608.0,
      -8388608.0,
      8388608.5,
      -8388608.5,
      16777214.0,
      -16777214.0,
      16777215.0,
      -16777215.0,
      16777215.5,
      -16777215.5,
      16777216.0,
      -16777216.0,
      16777217.0,
      -16777217.0,
      33554433.0,
      -33554433.0,
      1.0e9,
      -1.0e9,
      1.0e20,
      -1.0e20,
      std::numeric_limits<double>::infinity(),
      -std::numeric_limits<double>::infinity(),
  };
  const float scales[] = {1.0F, 0.5F, 1.5F, 1920.0F / 1314.0F, 1052.0F / 720.0F, 2.0F};

  int snapMismatches = 0;
  for (const float s : scales) {
    for (const double v : targetValues) {
      const float got = octarine::tilemap::SnapTargetPixelToLogical(v, s);
      const float exp = ReferenceSnapTargetPixelToLogical(v, s);
      if (std::bit_cast<uint32_t>(got) != std::bit_cast<uint32_t>(exp)) {
        ++snapMismatches;
      }
    }
    const float gotNan = octarine::tilemap::SnapTargetPixelToLogical(std::numeric_limits<double>::quiet_NaN(), s);
    if (!std::isnan(gotNan)) {
      ++snapMismatches;
    }
  }
  CheckEq(snapMismatches, 0, "SnapTargetPixelToLogical matches reference bit-for-bit across all scales and coords");

  struct QuadCase {
    double start;
    double size;
    double cam;
    double zoom;
    float scale;
  };
  const QuadCase quadCases[] = {
      {0.0, 16.0, 0.0, 1.0, 1.0F},
      {-16.0, 16.0, 0.0, 1.0, 1.0F},
      {0.0, 0.0, 0.0, 1.0, 1.0F},
      {-0.0, 0.0, 0.0, 1.0, 1.0F},
      {-0.1, 0.0, 0.0, 1.0, 1.0F},
      {128.37, 32.0, -64.81, 0.911875, 1.0F},
      {-240.13, 16.0, 150.49, 1.013194, 1.0F},
      {100.0, -4.0, 50.0, 1.0, 1.0F},
      {16777214.0, 1.0, 0.0, 1.0, 1.0F},
      {16777215.0, 0.0, 0.0, 1.0, 1.0F},
      {16777216.0, 0.0, 0.0, 1.0, 1.0F},
      {16777216.0, 1.0, 0.0, 1.0, 1.0F},
      {-16777216.0, 1.0, 0.0, 1.0, 1.0F},
      {-16777215.0, 0.0, 0.0, 1.0, 1.0F},
      {-10000000.0, 20000001.0, 0.0, 1.0, 1.0F},
      {16777217.0, 16.0, 0.0, 1.0, 1.0F},
      {128.37, 32.0, -64.81, 0.911875, 0.0F},  // fallback safeScale == 1.0F
      {128.37, 32.0, -64.81, 0.911875, 1.5F},
      {-240.13, 16.0, 150.49, 0.911875, 1920.0F / 1314.0F},
  };
  for (size_t i = 0; i < sizeof(quadCases) / sizeof(quadCases[0]); ++i) {
    const auto& qc = quadCases[i];
    float gotMin = 0.0F;
    float gotMax = 0.0F;
    float expMin = 0.0F;
    float expMax = 0.0F;
    octarine::tilemap::ComputeSnappedLogicalQuadBounds(qc.start, qc.size, qc.cam, qc.zoom, qc.scale, gotMin, gotMax);
    ReferenceComputeSnappedLogicalQuadBounds(qc.start, qc.size, qc.cam, qc.zoom, qc.scale, expMin, expMax);
    CheckEq(std::bit_cast<uint32_t>(gotMin), std::bit_cast<uint32_t>(expMin),
            "ComputeSnappedLogicalQuadBounds outMin bit-exact case#" + std::to_string(i));
    CheckEq(std::bit_cast<uint32_t>(gotMax), std::bit_cast<uint32_t>(expMax),
            "ComputeSnappedLogicalQuadBounds outMax bit-exact case#" + std::to_string(i));
  }
}

void VerifyUnitScaleTickVerticesBitExact() {
  // End-to-end TilemapSystem::Tick at scale==1.0F matches reference snapped vertices bit-for-bit.
  Registry reg;
  reg.Set<GameConfig>(GameConfig{});
  auto& ctx = reg.Set<EngineContext>(EngineContext{});
  ctx.sceneRenderScale = 1.0F;
  ctx.sceneRenderScaleX = 1.0F;
  ctx.sceneRenderScaleY = 1.0F;
  reg.Set<CameraComponent>(CameraComponent{octarine::Rect{-63.37f, -41.63f, 512.0f, 512.0f}, 0.911875f});
  auto& rq = reg.Set<RenderQueue>(RenderQueue(4096));

  TilemapSystem sys;
  TilemapLoadOptions opts;
  opts.stitchMode = StitchMode::Toroidal;
  opts.loadRadius = 0;
  opts.unloadRadius = 0;
  Check(sys.LoadFromData(reg, BuildPoolChurnTilemapData(), opts, "<snap-e2e>"), "loaded scale=1.0F snap e2e map");
  rq.Clear();
  sys.Tick(&reg);
  const auto it = sys.GetActiveChunks().find(octarine::tilemap::PackChunkKey(0, 0));
  Check(it != sys.GetActiveChunks().end() && it->second.templatePtr != nullptr, "chunk (0,0) active after Tick");
  if (it == sys.GetActiveChunks().end() || it->second.templatePtr == nullptr) {
    return;
  }
  const auto& localVerts = it->second.templatePtr->staticLayers[0].Vertices();
  const auto& screenVerts = it->second.layerScreenVertices[0];
  CheckEq(screenVerts.size(), localVerts.size(), "screen vertices match local vertex count");
  int quadMismatches = 0;
  for (size_t q = 0; q < localVerts.size() / 4u; ++q) {
    const auto lx0 = static_cast<double>(localVerts[q * 4u].position.x);
    const auto ly0 = static_cast<double>(localVerts[q * 4u].position.y);
    const auto lw = static_cast<double>(localVerts[q * 4u + 2u].position.x) - lx0;
    const auto lh = static_cast<double>(localVerts[q * 4u + 2u].position.y) - ly0;
    float ex0 = 0.0F, ex1 = 0.0F, ey0 = 0.0F, ey1 = 0.0F;
    ReferenceComputeSnappedLogicalQuadBounds(lx0, lw, static_cast<double>(-63.37f), static_cast<double>(0.911875f),
                                             1.0F, ex0, ex1);
    ReferenceComputeSnappedLogicalQuadBounds(ly0, lh, static_cast<double>(-41.63f), static_cast<double>(0.911875f),
                                             1.0F, ey0, ey1);
    if (std::bit_cast<uint32_t>(screenVerts[q * 4u].position.x) != std::bit_cast<uint32_t>(ex0) ||
        std::bit_cast<uint32_t>(screenVerts[q * 4u + 2u].position.x) != std::bit_cast<uint32_t>(ex1) ||
        std::bit_cast<uint32_t>(screenVerts[q * 4u].position.y) != std::bit_cast<uint32_t>(ey0) ||
        std::bit_cast<uint32_t>(screenVerts[q * 4u + 2u].position.y) != std::bit_cast<uint32_t>(ey1)) {
      ++quadMismatches;
    }
  }
  CheckEq(quadMismatches, 0, "Tick scale=1.0F static quads match reference bounds bit-for-bit");
  reg.ValidateInvariants();
}

}  // namespace

OCTARINE_TEST_SUITE(TilemapSystemTest) {
  Logger::Init();

  TestNegativeCoordinateMath();
  TestLdtkParserAndFlipBits();
  TestSlidingWindowHysteresisAndStitching();
  TestCollisionsRaycastAndResolution();
  TestPropStreamingPoolingAndConsumedBitmask();
  TestHotReloadFromDisk();
  TestDirectLoadFromDataAndBuilder();
  TestCustomFormatLoaderRegistration();
  TestLuaLoadDataProcedural();
  TestPaletteAndProceduralVariants();
  TestMultiChunkLevelSlicing();
  TestDataDrivenCollisionLayersAndOptions();
  TestExpandSubpixelTargetPixelSnapping();
  TestCachedTemplateLookupAndOverrides();
  TestYSortTileFrustumCullingAndChunkBatching();
  TestExternalLdtklPakAndAtlasTilesetLifecycle();
  TestTilemapMaterialLuaBindings();
  TestParsedCacheExternalLevelsAndOnReload();
  TestLuaPaddedSolidAt();
  TestActiveChunkBufferPoolRecyclingAndUnload();
  TestDdaChunkCacheLookupReduction();
  TestDdaChunkCacheMultiChunkAndOverrideParity();
  TestUnitScaleSnapFastPathBitExactParity();
  VerifyUnitScaleTickVerticesBitExact();
  return octarine::test::ReportSummary("TilemapSystemTest");
}
