#include <fuzzer/FuzzedDataProvider.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <glm/glm.hpp>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Components/BoxColliderComponent.h"
#include "Components/CapsuleColliderComponent.h"
#include "Components/CircleColliderComponent.h"
#include "Components/EntityMaskComponent.h"
#include "Components/GlobalTransformComponent.h"
#include "Components/LineColliderComponent.h"
#include "Components/ParticleEmitterAttachment.h"
#include "Components/PivotComponent.h"
#include "Components/PositionComponent.h"
#include "Components/RigidBodyComponent.h"
#include "Components/RotationComponent.h"
#include "Components/ScaleComponent.h"
#include "Components/SpriteComponent.h"
#include "Components/SquarePrimitiveComponent.h"
#include "Components/TextLabelComponent.h"
#include "Components/TriangleColliderComponent.h"
#include "Components/UIButtonComponent.h"
#include "Components/UIFocusComponent.h"
#include "Components/UIStyleStateComponent.h"
#include "ECS/Query.h"
#include "ECS/Registry.h"
#include "EventBus/EventBus.h"
#include "Events/CollisionBatchEvent.h"
#include "Events/CollisionExitBatchEvent.h"
#include "Game/EngineContext.h"
#include "Game/GameConfig.h"
#include "General/AngleUnit.h"
#include "General/BinaryArchive.h"
#include "General/Collections.h"
#include "General/Color.h"
#include "General/LocalSize.h"
#include "General/Logger.h"
#include "General/Rect.h"
#include "General/Rotation2D.h"
#include "General/SimRandom.h"
#include "General/SparsePool.h"
#include "General/ThreadPool.h"
#include "General/Utils.h"
#include "Renderer/RenderCulling.h"
#include "Renderer/RenderKey.h"
#include "Renderer/RenderQueue.h"
#include "Systems/CollisionResponseParallel.h"
#include "Systems/KDTreeCollisionSystem.h"
#include "Systems/Particles/ParticleEffectDef.h"
#include "Systems/Particles/ParticleWorld.h"
#include "Systems/Particles/ParticleWorldSim.h"
#include "Systems/TransformSystem.h"
#include "Systems/UILayoutMetrics.h"
#include "Systems/VelocityIntegrationSystem.h"

namespace {

inline void FuzzCheck(const bool cond, const char* msg) {
  if (!cond) {
    std::fprintf(stderr, "FUZZ INVARIANT VIOLATION: %s\n", msg);
    std::abort();
  }
}

float ConsumeAdversarialFloat(FuzzedDataProvider& fdp) {
  static constexpr std::array<float, 16> kSpecials = {
      0.0F,
      -0.0F,
      1.0F,
      -1.0F,
      std::numeric_limits<float>::min(),
      std::numeric_limits<float>::denorm_min(),
      std::numeric_limits<float>::max(),
      std::numeric_limits<float>::lowest(),
      std::numeric_limits<float>::infinity(),
      -std::numeric_limits<float>::infinity(),
      std::numeric_limits<float>::quiet_NaN(),
      -std::numeric_limits<float>::quiet_NaN(),
      1e20F,
      -1e20F,
      1e-7F,
      1e-12F,
  };
  const uint8_t kind = fdp.ConsumeIntegralInRange<uint8_t>(0, 7);
  if (kind < 4) {
    return fdp.ConsumeFloatingPointInRange<float>(-500.0F, 500.0F);
  }
  if (kind < 6) {
    return std::bit_cast<float>(fdp.ConsumeIntegral<uint32_t>());
  }
  return kSpecials[fdp.ConsumeIntegralInRange<std::size_t>(0, kSpecials.size() - 1)];
}

double ConsumeAdversarialDouble(FuzzedDataProvider& fdp) {
  const uint8_t kind = fdp.ConsumeIntegralInRange<uint8_t>(0, 3);
  if (kind < 2) {
    return fdp.ConsumeFloatingPointInRange<double>(-1e6, 1e6);
  }
  return std::bit_cast<double>(fdp.ConsumeIntegral<uint64_t>());
}

glm::vec2 ConsumeVec2(FuzzedDataProvider& fdp, const bool adversarial) {
  if (adversarial) {
    return {ConsumeAdversarialFloat(fdp), ConsumeAdversarialFloat(fdp)};
  }
  return {fdp.ConsumeFloatingPointInRange<float>(-250.0F, 250.0F),
          fdp.ConsumeFloatingPointInRange<float>(-250.0F, 250.0F)};
}

// Fast deterministic local xorshift32 for expanding compact seeds into dense spatial scenes
// (so even 32-byte inputs reliably exceed kBruteforceCutoff=32 and hit KDTree splits,
// spanning bipartite sets, and sweep-bipartite sorting).
struct LocalRng {
  uint32_t state;
  explicit LocalRng(const uint32_t seed) : state(seed != 0U ? seed : 0x9E3779B9U) {}
  uint32_t NextU32() {
    uint32_t x = state;
    x ^= x << 13U;
    x ^= x >> 17U;
    x ^= x << 5U;
    state = x;
    return x;
  }
  float Range(const float lo, const float hi) {
    const float t = static_cast<float>(NextU32() >> 8U) * (1.0F / 16777216.0F);
    return lo + (hi - lo) * t;
  }
};

// ============================================================================
// Mode 0: KDTreeCollisionSystem (Dense KDTree Split/Bipartite + Async + Oracle)
// ============================================================================
struct FuzzCollisionCapture {
  std::vector<std::pair<Entity, Entity>> lastEntered;
  std::vector<std::pair<Entity, Entity>> lastExited;

  void OnEnter(const CollisionBatchEvent& evt) { lastEntered = evt.pairs; }
  void OnExit(const CollisionExitBatchEvent& evt) { lastExited = evt.pairs; }
};

std::vector<std::pair<Entity, Entity>> CanonicalPairs(std::vector<std::pair<Entity, Entity>> pairs) {
  for (auto& [a, b] : pairs) {
    if (b.id < a.id) std::swap(a, b);
  }
  std::sort(pairs.begin(), pairs.end(), [](const auto& x, const auto& y) {
    if (x.first.id != y.first.id) return x.first.id < y.first.id;
    return x.second.id < y.second.id;
  });
  pairs.erase(std::unique(pairs.begin(), pairs.end()), pairs.end());
  return pairs;
}

void FuzzKDTreeDenseOracle(FuzzedDataProvider& fdp) {
  // Compactly generate 36..160 colliders so KD-tree ALWAYS splits past kBruteforceCutoff=32
  // and frequently triggers PartitionBoxes, ProcessSpanningBipartite, and FindIntersectionsSweepBipartite
  // (both brute-force bipartite <= 1024 pairs and sweep-sort bipartite > 1024 pairs).
  const uint8_t submode = fdp.ConsumeIntegralInRange<uint8_t>(0, 3);
  const bool useAsync = (submode == 1);
  const bool adversarial = (submode == 2);
  const bool spanningHeavy = (submode == 3);
  const int count = fdp.ConsumeIntegralInRange<int>(36, spanningHeavy ? 150 : 110);
  LocalRng rng(fdp.ConsumeIntegral<uint32_t>());

  Registry reg;
  EventBus bus;
  EngineContext engineCtx{};
  engineCtx.eventBus = &bus;
  reg.Set<EngineContext>(engineCtx);

  FuzzCollisionCapture cap;
  auto subEnter = bus.SubscribeEvent<FuzzCollisionCapture, CollisionBatchEvent>(&cap, &FuzzCollisionCapture::OnEnter);
  auto subExit = bus.SubscribeEvent<FuzzCollisionCapture, CollisionExitBatchEvent>(&cap, &FuzzCollisionCapture::OnExit);

  KDTreeCollisionSystem kdtree(!useAsync);
  if (fdp.ConsumeBool()) {
    // Exercise move constructor/assignment and setters.
    KDTreeCollisionSystem moved(std::move(kdtree));
    kdtree = std::move(moved);
    kdtree.SetSynchronous(!useAsync);
    kdtree.SetActiveSubSteps(1);
    FuzzCheck(kdtree.IsSynchronous() == !useAsync, "KDTree IsSynchronous mismatch");
    FuzzCheck(kdtree.ActiveSubSteps() == 1, "KDTree ActiveSubSteps mismatch");
  }

  std::vector<Box> oracleBoxes;
  oracleBoxes.reserve(static_cast<std::size_t>(count));
  std::vector<Entity> entities;
  entities.reserve(static_cast<std::size_t>(count));

  const float spreadX = fdp.ConsumeFloatingPointInRange<float>(10.0F, 400.0F);
  const float spreadY = fdp.ConsumeFloatingPointInRange<float>(10.0F, 400.0F);
  const uint8_t maskMode = fdp.ConsumeIntegralInRange<uint8_t>(0, 3);

  for (int i = 0; i < count; ++i) {
    const Entity e = reg.CreateEntity();
    entities.push_back(e);

    GlobalTransformComponent gt{};
    const bool injectBad = adversarial && (rng.NextU32() % 7U == 0U) && fdp.remaining_bytes() > 0;
    if (injectBad) {
      gt.position = ConsumeVec2(fdp, true);
      gt.scale = ConsumeVec2(fdp, true);
      gt.rotation = ConsumeAdversarialFloat(fdp);
      gt.pivot = ConsumeVec2(fdp, true);
    } else if (spanningHeavy && (i % 3 == 0)) {
      // Cluster near median to create a large spanning set (> 32 boxes) and force SweepBipartite sorting.
      gt.position = {rng.Range(-15.0F, 15.0F), rng.Range(-spreadY, spreadY)};
      gt.scale = {rng.Range(0.5F, 2.0F), rng.Range(0.5F, 2.0F)};
      gt.rotation = (rng.NextU32() & 1U) ? rng.Range(-3.14F, 3.14F) : 0.0F;
      gt.pivot = {rng.Range(-8.0F, 8.0F), rng.Range(-8.0F, 8.0F)};
    } else {
      gt.position = {rng.Range(-spreadX, spreadX), rng.Range(-spreadY, spreadY)};
      gt.scale = {rng.Range(-2.5F, 2.5F), rng.Range(-2.5F, 2.5F)};
      gt.rotation = (rng.NextU32() & 3U) == 0U ? rng.Range(-6.28F, 6.28F) : 0.0F;
      gt.pivot = {rng.Range(-12.0F, 12.0F), rng.Range(-12.0F, 12.0F)};
    }

    uint32_t eBits = 0xFU;
    uint32_t cBits = 0xFU;
    if (maskMode == 1) {
      eBits = (rng.NextU32() % 15U) + 1U;
      cBits = (rng.NextU32() % 15U) + 1U;
    } else if (maskMode == 2) {
      eBits = rng.NextU32() & 3U;
      cBits = rng.NextU32() & 3U;
    } else if (maskMode == 3) {
      eBits = 1U;
      cBits = 0U;  // Tests filterCollision == 0 fast path.
    }

    EntityMaskComponent em{};
    em.mask = EntityMask(eBits);
    reg.AddComponent(e, gt);
    reg.AddComponent(e, em);

    const uint32_t shapeSel = rng.NextU32() % 5U;
    Box built{};
    if (shapeSel == 0U) {
      BoxColliderComponent c{};
      if (injectBad) {
        c.width = fdp.ConsumeIntegralInRange<int>(-100, 10000);
        c.height = fdp.ConsumeIntegralInRange<int>(-100, 10000);
      } else if (spanningHeavy && (i % 3 == 0)) {
        c.width = static_cast<int>(rng.Range(40.0F, 90.0F));
        c.height = static_cast<int>(rng.Range(10.0F, 40.0F));
      } else {
        const bool huge = (rng.NextU32() % 23U) == 0U;
        c.width = huge ? static_cast<int>(rng.Range(250.0F, 600.0F)) : static_cast<int>(rng.Range(0.0F, 36.0F));
        c.height = huge ? static_cast<int>(rng.Range(250.0F, 600.0F)) : static_cast<int>(rng.Range(0.0F, 36.0F));
      }
      c.offset = {rng.Range(-10.0F, 10.0F), rng.Range(-10.0F, 10.0F)};
      c.collisionMask = EntityMask(cBits);
      reg.AddComponent(e, c);
      built = KDTreeCollisionSystem::BuildBox(e, gt, c, em);
    } else if (shapeSel == 1U) {
      CircleColliderComponent c{};
      c.radius = injectBad ? ConsumeAdversarialFloat(fdp) : rng.Range(-2.0F, 35.0F);
      c.offset = {rng.Range(-10.0F, 10.0F), rng.Range(-10.0F, 10.0F)};
      c.collisionMask = EntityMask(cBits);
      reg.AddComponent(e, c);
      built = KDTreeCollisionSystem::BuildBox(e, gt, c, em);
    } else if (shapeSel == 2U) {
      CapsuleColliderComponent c{};
      c.start = {rng.Range(-25.0F, 25.0F), rng.Range(-25.0F, 25.0F)};
      c.end = {rng.Range(-25.0F, 25.0F), rng.Range(-25.0F, 25.0F)};
      c.radius = injectBad ? ConsumeAdversarialFloat(fdp) : rng.Range(-1.0F, 25.0F);
      c.collisionMask = EntityMask(cBits);
      reg.AddComponent(e, c);
      built = KDTreeCollisionSystem::BuildBox(e, gt, c, em);
    } else if (shapeSel == 3U) {
      TriangleColliderComponent c{};
      c.p1 = injectBad ? ConsumeVec2(fdp, true) : glm::vec2{rng.Range(-30.0F, 30.0F), rng.Range(-30.0F, 30.0F)};
      c.p2 = injectBad ? ConsumeVec2(fdp, true) : glm::vec2{rng.Range(-30.0F, 30.0F), rng.Range(-30.0F, 30.0F)};
      c.p3 = injectBad ? ConsumeVec2(fdp, true) : glm::vec2{rng.Range(-30.0F, 30.0F), rng.Range(-30.0F, 30.0F)};
      c.collisionMask = EntityMask(cBits);
      reg.AddComponent(e, c);
      built = KDTreeCollisionSystem::BuildBox(e, gt, c, em);
    } else {
      LineColliderComponent c{};
      c.start = {rng.Range(-30.0F, 30.0F), rng.Range(-30.0F, 30.0F)};
      c.end = {rng.Range(-30.0F, 30.0F), rng.Range(-30.0F, 30.0F)};
      c.collisionMask = EntityMask(cBits);
      reg.AddComponent(e, c);
      built = KDTreeCollisionSystem::BuildBox(e, gt, c, em);
    }

    if (IsFiniteFloat(built.minX) && IsFiniteFloat(built.minY) && IsFiniteFloat(built.maxX) &&
        IsFiniteFloat(built.maxY) && IsFiniteFloat(built.cx) && IsFiniteFloat(built.cy) && IsFiniteFloat(built.hx) &&
        IsFiniteFloat(built.hy) && IsFiniteFloat(built.rot.cos) && IsFiniteFloat(built.rot.sin) &&
        built.minX <= built.maxX && built.minY <= built.maxY) {
      oracleBoxes.push_back(built);
    }
  }

  ContextFacade ctx(&reg, 1.0F / 60.0F, nullptr, nullptr);
  if (useAsync) {
    // Frame 1 submits async job; wait for completion; Frame 2 harvests pairs and submits next job.
    kdtree(ctx);
    kdtree.WaitForAsync();
    kdtree(ctx);
    kdtree.DrainAsync();
  } else {
    kdtree(ctx);
  }
  (void)kdtree.LastSubmittedBoxCount();

  // Brute-force O(N^2) oracle over the exact finite boxes.
  std::vector<std::pair<Entity, Entity>> expected;
  for (std::size_t i = 0; i < oracleBoxes.size(); ++i) {
    for (std::size_t j = i + 1; j < oracleBoxes.size(); ++j) {
      if (oracleBoxes[i].intersects(oracleBoxes[j])) {
        expected.emplace_back(oracleBoxes[i].entity, oracleBoxes[j].entity);
      }
    }
  }
  expected = CanonicalPairs(std::move(expected));
  auto actual = CanonicalPairs(cap.lastEntered);

  if (!adversarial) {
    FuzzCheck(actual == expected, "KDTreeCollisionSystem pairs differ from brute-force O(N^2) oracle");
  } else {
    // Even in adversarial scenes (negative collider dims, NaN vertices, huge coords),
    // every box admitted into the KD-tree must have finite payload and valid min <= max,
    // and KD-tree must still match the brute-force oracle over the admitted finite boxes.
    for (const Box& b : oracleBoxes) {
      FuzzCheck(b.minX <= b.maxX && b.minY <= b.maxY, "BuildBox produced inverted AABB (min > max)");
    }
    FuzzCheck(actual == expected, "KDTreeCollisionSystem adversarial pairs differ from brute-force oracle");
  }
  for (const auto& [a, b] : actual) {
    FuzzCheck(kdtree.IsOverlapping(a, b), "IsOverlapping false for reported pair");
  }

  // Exercise containsPoint + second tick enter/exit transitions.
  const glm::vec2 pt = ConsumeVec2(fdp, adversarial);
  for (std::size_t i = 0; i < std::min<std::size_t>(oracleBoxes.size(), 12); ++i) {
    volatile bool inside = oracleBoxes[i].containsPoint(pt);
    (void)inside;
  }

  if (!entities.empty() && !useAsync) {
    reg.GetComponent<GlobalTransformComponent>(entities[0]).position = ConsumeVec2(fdp, adversarial);
    if (entities.size() > 1) {
      reg.QueueDespawnEntity(entities.back());
      reg.Update(0.0F);
    }
    kdtree(ctx);
    for (const auto& [a, b] : cap.lastEntered) {
      FuzzCheck(kdtree.IsOverlapping(a, b), "IsOverlapping false after tick 2 enter");
    }
    for (const auto& [a, b] : cap.lastExited) {
      FuzzCheck(!kdtree.IsOverlapping(a, b), "IsOverlapping true after tick 2 exit");
    }
  }

  // Direct adversarial narrowphase geometry checks.
  const glm::vec2 p0 = ConsumeVec2(fdp, true);
  const glm::vec2 p1 = ConsumeVec2(fdp, true);
  const glm::vec2 p2 = ConsumeVec2(fdp, true);
  const glm::vec2 p3 = ConsumeVec2(fdp, true);
  const float dSeg = octarine::collision::PointSegmentDistanceSq(p0, p1, p2);
  if (std::isfinite(dSeg)) FuzzCheck(dSeg >= 0.0F, "PointSegmentDistanceSq negative");
  const float dSegSeg = octarine::collision::SegmentSegmentDistanceSq(p0, p1, p2, p3);
  if (std::isfinite(dSegSeg)) FuzzCheck(dSegSeg >= 0.0F, "SegmentSegmentDistanceSq negative");
  const float hx = std::abs(ConsumeAdversarialFloat(fdp));
  const float hy = std::abs(ConsumeAdversarialFloat(fdp));
  const float dAabb = octarine::collision::SegmentAabbDistanceSq(p0, p1, hx, hy);
  if (std::isfinite(dAabb)) FuzzCheck(dAabb >= 0.0F, "SegmentAabbDistanceSq negative");
  const float dTri = octarine::collision::SegmentTriangleDistanceSq(p0, p1, p2, p3, pt);
  if (std::isfinite(dTri)) FuzzCheck(dTri >= 0.0F, "SegmentTriangleDistanceSq negative");
  volatile bool tInt = octarine::collision::TrianglesIntersect(p0, p1, p2, p3, pt, p0);
  volatile bool obbInt = octarine::collision::ObbTriangleIntersects(
      p0, {hx, hy}, octarine::Rotation2D::FromRadians(ConsumeAdversarialFloat(fdp)), p1, p2, p3);
  (void)tInt;
  (void)obbInt;
  // Collinear degenerate triangle must not claim an off-segment point is inside.
  if (std::isfinite(p0.x) && std::isfinite(p0.y) && std::abs(p0.x) < 100.0F && std::abs(p0.y) < 100.0F) {
    const glm::vec2 t0 = p0;
    const glm::vec2 t1 = p0 + glm::vec2{2.0F, 0.0F};
    const glm::vec2 t2 = p0 + glm::vec2{4.0F, 0.0F};
    const glm::vec2 farOnLine = p0 + glm::vec2{100.0F, 0.0F};
    FuzzCheck(!octarine::collision::PointInTriangle(farOnLine, t0, t1, t2),
              "PointInTriangle returned true for far point on collinear degenerate triangle line");
  }
}

// ============================================================================
// Mode 1: CollisionResponseParallel
// ============================================================================
void FuzzCollisionResponseParallel(FuzzedDataProvider& fdp) {
  const std::size_t n = fdp.ConsumeIntegralInRange<std::size_t>(0, 128);
  const std::size_t threshold = fdp.ConsumeIntegralInRange<std::size_t>(0, 64);
  const bool forceSerial = fdp.ConsumeBool();

  std::vector<std::pair<Entity, Entity>> pairs;
  pairs.reserve(n);
  for (std::size_t i = 0; i < n; ++i) {
    pairs.emplace_back(Entity{fdp.ConsumeIntegralInRange<uint64_t>(1, 50)},
                       Entity{fdp.ConsumeIntegralInRange<uint64_t>(1, 50)});
  }

  auto classify = [](const Entity a, const Entity b, std::vector<uint64_t>& sink) {
    if (((a.id ^ b.id) & 1U) == 0U) {
      sink.push_back((a.id << 16U) ^ b.id);
    }
    if ((a.id + b.id) % 5U == 0U) {
      sink.push_back(a.id * 31U + b.id);
    }
  };

  std::vector<uint64_t> serialOracle;
  for (const auto& [a, b] : pairs) {
    classify(a, b, serialOracle);
  }
  std::sort(serialOracle.begin(), serialOracle.end());

  const bool prevSerial = ThreadPool::IsForceSerial();
  ThreadPool::SetForceSerial(forceSerial);

  std::vector<uint64_t> actual;
  RunCollisionResponse<uint64_t>(pairs, threshold, classify, [&](const uint64_t hit) { actual.push_back(hit); });

  ThreadPool::SetForceSerial(prevSerial);

  std::sort(actual.begin(), actual.end());
  FuzzCheck(actual == serialOracle, "RunCollisionResponse mismatch with serial oracle");
}

// ============================================================================
// Mode 2: SparsePool & Collections
// ============================================================================
void FuzzSparsePoolAndCollections(FuzzedDataProvider& fdp) {
  const std::size_t initCap = fdp.ConsumeIntegralInRange<std::size_t>(0, 64);
  SparsePool<std::string> pool(initCap);
  IPool* iPool = &pool;
  std::unordered_map<int, std::string> oracle;

  const int ops = fdp.ConsumeIntegralInRange<int>(1, 128);
  for (int i = 0; i < ops && fdp.remaining_bytes() > 0; ++i) {
    const uint8_t op = fdp.ConsumeIntegralInRange<uint8_t>(0, 5);
    const int id = fdp.ConsumeIntegralInRange<int>(-16, 32);
    if (op == 0 || op == 1) {
      std::string val = fdp.ConsumeRandomLengthString(16);
      pool.Set(id, val);
      oracle[id] = std::move(val);
    } else if (op == 2) {
      iPool->Remove(id);
      oracle.erase(id);
    } else if (op == 3) {
      const bool hasPool = pool.Contains(id);
      const bool hasOracle = oracle.count(id) > 0;
      FuzzCheck(hasPool == hasOracle, "SparsePool::Contains mismatch");
      if (hasOracle) {
        FuzzCheck(pool.Get(id) == oracle.at(id), "SparsePool::Get value mismatch");
        const auto& cpool = pool;
        FuzzCheck(cpool.Get(id) == oracle.at(id), "SparsePool::Get const value mismatch");
      } else {
        bool threw = false;
        try {
          (void)pool.Get(id);
        } catch (const std::runtime_error&) {
          threw = true;
        }
        FuzzCheck(threw, "SparsePool::Get failed to throw on missing id");
        bool constThrew = false;
        try {
          const auto& cpool = pool;
          (void)cpool.Get(id);
        } catch (const std::runtime_error&) {
          constThrew = true;
        }
        FuzzCheck(constThrew, "SparsePool::Get const failed to throw on missing id");
      }
    } else {
      pool.Clear();
      oracle.clear();
    }
    FuzzCheck(pool.GetSize() == oracle.size(), "SparsePool::GetSize mismatch");
    FuzzCheck(pool.IsEmpty() == oracle.empty(), "SparsePool::IsEmpty mismatch");
  }
  for (const auto& [k, v] : oracle) {
    FuzzCheck(pool.Contains(k) && pool.Get(k) == v, "SparsePool final state mismatch");
  }

  std::vector<int> vec;
  std::vector<int> refVec;
  const int vOps = fdp.ConsumeIntegralInRange<int>(1, 64);
  for (int i = 0; i < vOps && fdp.remaining_bytes() > 0; ++i) {
    const uint8_t op = fdp.ConsumeIntegralInRange<uint8_t>(0, 1);
    const int val = fdp.ConsumeIntegralInRange<int>(-8, 8);
    if (op == 0) {
      vec.push_back(val);
      refVec.push_back(val);
    } else {
      const bool removed = Collections::SwapAndPop(vec, val);
      const auto it = std::find(refVec.begin(), refVec.end(), val);
      const bool refRemoved = (it != refVec.end());
      if (refRemoved) refVec.erase(it);
      FuzzCheck(removed == refRemoved, "Collections::SwapAndPop return mismatch");
      auto sortedVec = vec;
      auto sortedRef = refVec;
      std::sort(sortedVec.begin(), sortedVec.end());
      std::sort(sortedRef.begin(), sortedRef.end());
      FuzzCheck(sortedVec == sortedRef, "Collections::SwapAndPop multiset mismatch");
    }
  }
}

// ============================================================================
// Mode 3: BinaryArchive (Arbitrary Deserialization + Round-Trip)
// ============================================================================
template <typename T>
bool BitEqual(const T& a, const T& b) {
  return std::memcmp(&a, &b, sizeof(T)) == 0;
}

void FuzzBinaryArchive(FuzzedDataProvider& fdp) {
  const bool roundTrip = fdp.ConsumeBool();
  if (!roundTrip) {
    const std::string raw = fdp.ConsumeRandomLengthString(512);
    octarine::BinaryReader r(raw);
    const int steps = fdp.ConsumeIntegralInRange<int>(1, 48);
    for (int i = 0; i < steps && fdp.remaining_bytes() > 0; ++i) {
      const uint8_t op = fdp.ConsumeIntegralInRange<uint8_t>(0, 17);
      switch (op) {
        case 0: {
          bool v = false;
          (void)r.ReadBool(v);
          break;
        }
        case 1: {
          uint8_t v = 0;
          (void)r.ReadU8(v);
          break;
        }
        case 2: {
          uint16_t v = 0;
          (void)r.ReadU16(v);
          break;
        }
        case 3: {
          uint32_t v = 0;
          (void)r.ReadU32(v);
          break;
        }
        case 4: {
          uint64_t v = 0;
          (void)r.ReadU64(v);
          break;
        }
        case 5: {
          int8_t v = 0;
          (void)r.ReadI8(v);
          break;
        }
        case 6: {
          int16_t v = 0;
          (void)r.ReadI16(v);
          break;
        }
        case 7: {
          int32_t v = 0;
          (void)r.ReadI32(v);
          break;
        }
        case 8: {
          int64_t v = 0;
          (void)r.ReadI64(v);
          break;
        }
        case 9: {
          float v = 0.0F;
          (void)r.ReadF32(v);
          break;
        }
        case 10: {
          double v = 0.0;
          (void)r.ReadF64(v);
          break;
        }
        case 11: {
          glm::vec2 v{};
          (void)r.ReadVec2(v);
          break;
        }
        case 12: {
          glm::vec3 v{};
          (void)r.ReadVec3(v);
          break;
        }
        case 13: {
          glm::vec4 v{};
          (void)r.ReadVec4(v);
          break;
        }
        case 14: {
          std::vector<uint8_t> buf(fdp.ConsumeIntegralInRange<std::size_t>(0, 64));
          (void)r.ReadBytes(buf);
          break;
        }
        case 15: {
          std::string s;
          const std::size_t maxLen = fdp.ConsumeIntegralInRange<std::size_t>(0, 256);
          (void)r.ReadString(s, maxLen);
          break;
        }
        case 16: {
          std::vector<uint16_t> vec;
          const std::size_t maxEl = fdp.ConsumeIntegralInRange<std::size_t>(0, 256);
          (void)r.ReadVector(vec, [](octarine::BinaryReader& br, uint16_t& elem) { return br.ReadU16(elem); }, maxEl);
          break;
        }
        default: {
          const std::size_t skip = fdp.ConsumeIntegralInRange<std::size_t>(0, 1024);
          (void)r.Skip(skip);
          break;
        }
      }
      FuzzCheck(r.Position() + r.Remaining() == r.Size(), "BinaryReader position+remaining != size");
      FuzzCheck(r.AtEnd() == (r.Remaining() == 0), "BinaryReader AtEnd mismatch");
    }
    return;
  }

  std::string buf;
  octarine::BinaryWriter w(buf);
  w.Reserve(fdp.ConsumeIntegralInRange<std::size_t>(0, 256));

  const bool bVal = fdp.ConsumeBool();
  const uint8_t u8Val = fdp.ConsumeIntegral<uint8_t>();
  const uint16_t u16Val = fdp.ConsumeIntegral<uint16_t>();
  const uint32_t u32Val = fdp.ConsumeIntegral<uint32_t>();
  const uint64_t u64Val = fdp.ConsumeIntegral<uint64_t>();
  const int8_t i8Val = fdp.ConsumeIntegral<int8_t>();
  const int16_t i16Val = fdp.ConsumeIntegral<int16_t>();
  const int32_t i32Val = fdp.ConsumeIntegral<int32_t>();
  const int64_t i64Val = fdp.ConsumeIntegral<int64_t>();
  const float f32Val = ConsumeAdversarialFloat(fdp);
  const double f64Val = ConsumeAdversarialDouble(fdp);
  const glm::vec2 v2Val{ConsumeAdversarialFloat(fdp), ConsumeAdversarialFloat(fdp)};
  const glm::vec3 v3Val{ConsumeAdversarialFloat(fdp), ConsumeAdversarialFloat(fdp), ConsumeAdversarialFloat(fdp)};
  const glm::vec4 v4Val{ConsumeAdversarialFloat(fdp), ConsumeAdversarialFloat(fdp), ConsumeAdversarialFloat(fdp),
                        ConsumeAdversarialFloat(fdp)};
  const std::string sVal = fdp.ConsumeRandomLengthString(64);
  const std::vector<uint8_t> rawBytes = fdp.ConsumeBytes<uint8_t>(fdp.ConsumeIntegralInRange<std::size_t>(0, 32));
  std::vector<int32_t> iVec;
  const std::size_t vecLen = fdp.ConsumeIntegralInRange<std::size_t>(0, 16);
  for (std::size_t i = 0; i < vecLen; ++i) iVec.push_back(fdp.ConsumeIntegral<int32_t>());

  w.WriteBool(bVal);
  w.WriteU8(u8Val);
  w.WriteU16(u16Val);
  w.WriteU32(u32Val);
  w.WriteU64(u64Val);
  w.WriteI8(i8Val);
  w.WriteI16(i16Val);
  w.WriteI32(i32Val);
  w.WriteI64(i64Val);
  w.WriteF32(f32Val);
  w.WriteF64(f64Val);
  w.WriteVec2(v2Val);
  w.WriteVec3(v3Val);
  w.WriteVec4(v4Val);
  FuzzCheck(w.WriteString(sVal), "BinaryWriter::WriteString failed");
  w.WriteBytes(rawBytes);
  FuzzCheck(w.WriteVector(iVec, [](octarine::BinaryWriter& bw, int32_t x) { bw.WriteI32(x); }),
            "BinaryWriter::WriteVector failed");
  FuzzCheck(w.WriteVector(iVec,
                          [](octarine::BinaryWriter& bw, int32_t x) {
                            bw.WriteI32(x);
                            return true;
                          }),
            "BinaryWriter::WriteVector bool callback failed");
  FuzzCheck(w.Size() == buf.size(), "BinaryWriter::Size mismatch");

  octarine::BinaryReader r(buf);
  bool rb{};
  uint8_t ru8{};
  uint16_t ru16{};
  uint32_t ru32{};
  uint64_t ru64{};
  int8_t ri8{};
  int16_t ri16{};
  int32_t ri32{};
  int64_t ri64{};
  float rf32{};
  double rf64{};
  glm::vec2 rv2{};
  glm::vec3 rv3{};
  glm::vec4 rv4{};
  std::string rs;
  std::vector<uint8_t> rBytes(rawBytes.size());
  std::vector<int32_t> rVec;
  std::vector<int32_t> rVec2;

  FuzzCheck(r.ReadBool(rb) && rb == bVal, "ReadBool round-trip");
  FuzzCheck(r.ReadU8(ru8) && ru8 == u8Val, "ReadU8 round-trip");
  FuzzCheck(r.ReadU16(ru16) && ru16 == u16Val, "ReadU16 round-trip");
  FuzzCheck(r.ReadU32(ru32) && ru32 == u32Val, "ReadU32 round-trip");
  FuzzCheck(r.ReadU64(ru64) && ru64 == u64Val, "ReadU64 round-trip");
  FuzzCheck(r.ReadI8(ri8) && ri8 == i8Val, "ReadI8 round-trip");
  FuzzCheck(r.ReadI16(ri16) && ri16 == i16Val, "ReadI16 round-trip");
  FuzzCheck(r.ReadI32(ri32) && ri32 == i32Val, "ReadI32 round-trip");
  FuzzCheck(r.ReadI64(ri64) && ri64 == i64Val, "ReadI64 round-trip");
  FuzzCheck(r.ReadF32(rf32) && BitEqual(rf32, f32Val), "ReadF32 round-trip");
  FuzzCheck(r.ReadF64(rf64) && BitEqual(rf64, f64Val), "ReadF64 round-trip");
  FuzzCheck(r.ReadVec2(rv2) && BitEqual(rv2, v2Val), "ReadVec2 round-trip");
  FuzzCheck(r.ReadVec3(rv3) && BitEqual(rv3, v3Val), "ReadVec3 round-trip");
  FuzzCheck(r.ReadVec4(rv4) && BitEqual(rv4, v4Val), "ReadVec4 round-trip");
  FuzzCheck(r.ReadString(rs) && rs == sVal, "ReadString round-trip");
  FuzzCheck(r.ReadBytes(rBytes) && rBytes == rawBytes, "ReadBytes round-trip");
  FuzzCheck(r.ReadVector(rVec, [](octarine::BinaryReader& br, int32_t& x) { return br.ReadI32(x); }) && rVec == iVec,
            "ReadVector round-trip");
  FuzzCheck(r.ReadVector(rVec2, [](octarine::BinaryReader& br, int32_t& x) { return br.ReadI32(x); }) && rVec2 == iVec,
            "ReadVector 2 round-trip");
  FuzzCheck(r.AtEnd(), "BinaryReader not at end after round-trip");
}

// ============================================================================
// Mode 4: RenderKey, RenderQueue & RenderCulling
// ============================================================================
void FuzzRenderPrimitives(FuzzedDataProvider& fdp) {
  const std::size_t cap = fdp.ConsumeIntegralInRange<std::size_t>(0, 256);
  RenderQueue rq(cap);
  if (fdp.ConsumeBool()) {
    RenderQueue moved(std::move(rq));
    rq = std::move(moved);
  }

  const int cfgOps = fdp.ConsumeIntegralInRange<int>(0, 8);
  for (int i = 0; i < cfgOps && fdp.remaining_bytes() > 0; ++i) {
    const unsigned int layer = fdp.ConsumeIntegralInRange<unsigned int>(0, 2100);
    rq.set_layer_y_sort(layer, fdp.ConsumeBool(), ConsumeAdversarialFloat(fdp));
    rq.SetLayerMaterial(layer, fdp.ConsumeIntegral<uint8_t>());
    (void)rq.GetLayerMaterial(layer);
  }
  if (fdp.ConsumeBool()) {
    rq.ResetLayerYSort();
    rq.ResetLayerMaterials();
  }

  const bool overflowClips = fdp.ConsumeBool();
  const int clipCount = overflowClips ? 260 : fdp.ConsumeIntegralInRange<int>(0, 16);
  for (int i = 0; i < clipCount; ++i) {
    SDL_Rect rc{overflowClips ? i : fdp.ConsumeIntegralInRange<int>(-100, 100),
                overflowClips ? (i * 2) : fdp.ConsumeIntegralInRange<int>(-100, 100),
                overflowClips ? 10 : fdp.ConsumeIntegralInRange<int>(-10, 100),
                overflowClips ? 10 : fdp.ConsumeIntegralInRange<int>(-10, 100)};
    const uint8_t id = rq.RegisterClipRect(rc);
    if (id != 0) {
      const SDL_Rect* got = rq.GetClipRect(id);
      FuzzCheck(got != nullptr && got->x == rc.x && got->y == rc.y && got->w == rc.w && got->h == rc.h,
                "RenderQueue::GetClipRect mismatch");
    }
  }
  FuzzCheck(rq.GetClipRect(0) == nullptr, "RenderQueue::GetClipRect(0) must be null");
  FuzzCheck(rq.GetGradient(0) == nullptr, "RenderQueue::GetGradient(0) must be null");

  struct KeySnap {
    uint64_t sortKey;
    RenderableType type;
    uint8_t clipId;
    uint8_t materialId;
    uint16_t gradientId;
  };
  std::vector<KeySnap> oracle;

  const int items = fdp.ConsumeIntegralInRange<int>(0, 300);
  for (int i = 0; i < items && fdp.remaining_bytes() > 0; ++i) {
    const unsigned int layer = fdp.ConsumeIntegral<uint16_t>();
    const float depth = ConsumeAdversarialFloat(fdp);
    const auto* batchPtr = reinterpret_cast<const void*>(static_cast<uintptr_t>(fdp.ConsumeIntegral<uint32_t>()));
    const auto blend = static_cast<octarine::BlendMode>(fdp.ConsumeIntegralInRange<uint8_t>(0, 3));
    const uint8_t clipId = fdp.ConsumeIntegralInRange<uint8_t>(0, 16);
    const uint8_t matId = fdp.ConsumeIntegral<uint8_t>();
    const uint8_t kind = fdp.ConsumeIntegralInRange<uint8_t>(0, 9);

    const std::size_t beforeSize = rq.Size();
    switch (kind) {
      case 0:
        (void)rq.EmplaceSprite(layer, depth, batchPtr, blend, clipId, matId);
        break;
      case 1: {
        QuadGradient g{};
        (void)rq.EmplaceSpriteGradient(layer, depth, g, batchPtr, blend, clipId, matId);
        break;
      }
      case 2:
        (void)rq.EmplaceSquare(layer, depth, batchPtr, blend, clipId, matId);
        break;
      case 3:
        (void)rq.EmplaceText(layer, depth, batchPtr, clipId, matId);
        break;
      case 4:
        (void)rq.EmplaceCircle(layer, depth, batchPtr, blend, clipId, matId);
        break;
      case 5:
        (void)rq.EmplaceLine(layer, depth, batchPtr, blend, clipId, matId);
        break;
      case 6:
        (void)rq.EmplaceTriangle(layer, depth, batchPtr, blend, clipId, matId);
        break;
      case 7:
        (void)rq.EmplaceCapsule(layer, depth, batchPtr, blend, clipId, matId);
        break;
      case 8:
        (void)rq.EmplaceTileChunk(layer, depth, batchPtr, blend, clipId, matId);
        break;
      default:
        (void)rq.EmplaceParticleBatch(layer, depth, batchPtr, blend, clipId, matId);
        break;
    }
    if (rq.Size() > beforeSize) {
      const RenderKey& emplaced = *(rq.begin() + static_cast<std::ptrdiff_t>(beforeSize));
      if (emplaced.gradientId != 0) {
        FuzzCheck(rq.GetGradient(emplaced.gradientId) != nullptr, "RenderQueue::GetGradient missing");
      }
      oracle.push_back({emplaced.sortKey, emplaced.type, emplaced.clipId, emplaced.materialId, emplaced.gradientId});
    }
  }

  FuzzCheck(rq.Size() == oracle.size(), "RenderQueue::Size mismatch");
  FuzzCheck(rq.Size() <= cap, "RenderQueue exceeded capacity");
  (void)rq.HasOverflowed();

  std::stable_sort(oracle.begin(), oracle.end(),
                   [](const KeySnap& a, const KeySnap& b) { return a.sortKey < b.sortKey; });
  rq.Sort();

  std::size_t idx = 0;
  for (auto it = rq.cbegin(); it != rq.cend(); ++it) {
    const RenderKey& rk = *it;
    FuzzCheck(idx < oracle.size(), "RenderQueue iterator overrun");
    FuzzCheck(rk.sortKey == oracle[idx].sortKey && rk.type == oracle[idx].type && rk.clipId == oracle[idx].clipId &&
                  rk.materialId == oracle[idx].materialId && rk.gradientId == oracle[idx].gradientId,
              "RenderQueue::Sort radix sort mismatch vs std::stable_sort");
    if (idx > 0) {
      const RenderKey& prev = *(it - 1);
      FuzzCheck((prev <=> rk) <= 0, "RenderKey operator<=> inconsistent with sorted order");
      (void)(prev == rk);
    }
    ++idx;
  }
  FuzzCheck(idx == oracle.size(), "RenderQueue sorted count mismatch");

  const unsigned int l1 = fdp.ConsumeIntegralInRange<unsigned int>(0, 65535);
  const unsigned int l2 = fdp.ConsumeIntegralInRange<unsigned int>(0, 65535);
  const float d1 = ConsumeAdversarialFloat(fdp);
  const float d2 = ConsumeAdversarialFloat(fdp);
  const float band = ConsumeAdversarialFloat(fdp);
  const uint64_t k1 = RenderKey::ComputeSortKey(l1, d1, RenderableType::SPRITE, nullptr, 0, 0, band, true);
  const uint64_t k2 = RenderKey::ComputeSortKey(l2, d2, RenderableType::SPRITE, nullptr, 0, 0, band, true);
  if (l1 < l2) {
    FuzzCheck(k1 < k2, "ComputeSortKey layer ordering violated");
  } else if (l1 == l2 && std::isfinite(d1) && std::isfinite(d2) && std::isfinite(band) && band > 0.0F && d1 <= d2) {
    FuzzCheck(k1 <= k2, "ComputeSortKey depth ordering violated");
  }

  const float ox = ConsumeAdversarialFloat(fdp);
  const float oy = ConsumeAdversarialFloat(fdp);
  const float w = ConsumeAdversarialFloat(fdp);
  const float h = ConsumeAdversarialFloat(fdp);
  const float px = ConsumeAdversarialFloat(fdp);
  const float py = ConsumeAdversarialFloat(fdp);
  const float rot = ConsumeAdversarialFloat(fdp);
  const bool fixed = fdp.ConsumeBool();
  const octarine::Rect cam{ConsumeAdversarialFloat(fdp), ConsumeAdversarialFloat(fdp), ConsumeAdversarialFloat(fdp),
                           ConsumeAdversarialFloat(fdp)};
  const float ww = ConsumeAdversarialFloat(fdp);
  const float wh = ConsumeAdversarialFloat(fdp);

  const bool aabbOut = IsRenderableOutsideViewport(ox, oy, w, h, fixed, cam, ww, wh);
  const bool rot0Out = IsRotatedQuadOutsideViewport(ox, oy, w, h, px, py, 0.0F, fixed, cam, ww, wh);
  FuzzCheck(aabbOut == rot0Out, "IsRotatedQuadOutsideViewport(rot=0) != IsRenderableOutsideViewport");
  volatile bool rotOut = IsRotatedQuadOutsideViewport(ox, oy, w, h, px, py, rot, fixed, cam, ww, wh);
  (void)rotOut;

  const uint64_t prevGen = rq.ClearGeneration();
  rq.Clear();
  FuzzCheck(rq.IsEmpty() && rq.Size() == 0 && rq.ClearGeneration() == prevGen + 1, "RenderQueue::Clear failed");
}

// ============================================================================
// Mode 5: Core Math, Rotation2D, AngleUnit, SimRandom, Utils, Transform & Velocity
// ============================================================================
void FuzzMathAndTransforms(FuzzedDataProvider& fdp) {
  const float angle = ConsumeAdversarialFloat(fdp);
  const octarine::Rotation2D r = octarine::Rotation2D::FromRadians(angle);
  if (angle == 0.0F) {
    FuzzCheck(r.IsIdentity(), "Rotation2D::FromRadians(0) not identity");
  }
  const glm::vec2 v = ConsumeVec2(fdp, true);
  const glm::vec2 origin = ConsumeVec2(fdp, true);
  const glm::vec2 rv = octarine::Rotate(v, r);
  const glm::vec2 ra = octarine::RotateAround(v, origin, r);
  const glm::vec2 rh = octarine::RotatedHalfExtents({std::abs(v.x), std::abs(v.y)}, r);
  if (std::isfinite(rh.x) && std::isfinite(rh.y)) {
    FuzzCheck(rh.x >= 0.0F && rh.y >= 0.0F, "RotatedHalfExtents negative for non-negative half");
  }
  (void)rv;
  (void)ra;

  const auto savedUnit = octarine::AngleUnits::Get();
  const auto u = fdp.ConsumeBool() ? octarine::AngleUnit::Radians : octarine::AngleUnit::Degrees;
  octarine::AngleUnits::Set(u);
  FuzzCheck(octarine::AngleUnits::Get() == u, "AngleUnits::Set/Get mismatch");
  const float rad = octarine::AngleUnits::ToRadians(angle);
  const float auth = octarine::AngleUnits::ToAuthored(rad);
  (void)auth;
  (void)octarine::AngleUnits::Suffix();
  (void)octarine::AngleUnits::IsDegrees();
  octarine::AngleUnits::Set(savedUnit);

  const uint32_t seed = fdp.ConsumeIntegral<uint32_t>();
  sim_random::Seed(seed);
  const uint32_t u0 = sim_random::NextU32();
  const float f0 = sim_random::Float01();
  FuzzCheck(f0 >= 0.0F && f0 < 1.0F, "sim_random::Float01 out of [0, 1)");
  const float rf = sim_random::RangeFloat(ConsumeAdversarialFloat(fdp), ConsumeAdversarialFloat(fdp));
  (void)rf;
  sim_random::Seed(seed);
  FuzzCheck(sim_random::NextU32() == u0, "sim_random not deterministic after Seed");
  FuzzCheck(sim_random::Float01() == f0, "sim_random::Float01 not deterministic");

  SpriteComponent sp{};
  sp.width = ConsumeAdversarialFloat(fdp);
  sp.height = ConsumeAdversarialFloat(fdp);
  SquarePrimitiveComponent sq{};
  sq.width = ConsumeAdversarialFloat(fdp);
  sq.height = ConsumeAdversarialFloat(fdp);
  BoxColliderComponent bc{};
  bc.width = fdp.ConsumeIntegral<int>();
  bc.height = fdp.ConsumeIntegral<int>();
  const uint8_t mask = fdp.ConsumeIntegralInRange<uint8_t>(0, 7);
  const glm::vec2 ls =
      octarine::LocalSize((mask & 1U) ? &sp : nullptr, (mask & 2U) ? &sq : nullptr, (mask & 4U) ? &bc : nullptr);
  if (mask == 0U) {
    FuzzCheck(ls.x == 0.0F && ls.y == 0.0F, "LocalSize(null,null,null) != 0");
  }

  const std::string s = fdp.ConsumeRandomLengthString(64);
  const char delim = fdp.ConsumeIntegral<char>();
  const auto tokens = SplitString(s, delim);
  (void)tokens;
  std::vector<float> fv;
  const std::size_t fn = fdp.ConsumeIntegralInRange<std::size_t>(0, 16);
  for (std::size_t i = 0; i < fn; ++i) fv.push_back(ConsumeAdversarialFloat(fdp));
  volatile float avg = GetAverage(fv);
  if (fv.empty()) FuzzCheck(avg == 0.0F, "GetAverage(empty) != 0");

  Registry velReg;
  velReg.SetPaused(fdp.ConsumeBool());
  VelocityIntegrationSystem velSys;
  const bool active = velSys.Prepare(&velReg);
  FuzzCheck(active == !velReg.IsPaused(), "VelocityIntegrationSystem::Prepare mismatch");
  PositionComponent pos{ConsumeVec2(fdp, true)};
  RigidBodyComponent rb{};
  rb.velocity = ConsumeVec2(fdp, true);
  velSys(ConsumeAdversarialFloat(fdp), pos, rb);

  Registry reg;
  const int nEnts = fdp.ConsumeIntegralInRange<int>(1, 16);
  std::vector<Entity> ents;
  for (int i = 0; i < nEnts && fdp.remaining_bytes() > 0; ++i) {
    const Entity e = reg.CreateEntity();
    ents.push_back(e);
    if (fdp.ConsumeBool()) reg.AddComponent(e, GlobalTransformComponent{});
    if (fdp.ConsumeBool()) reg.AddComponent(e, PositionComponent{ConsumeVec2(fdp, true)});
    if (fdp.ConsumeBool()) reg.AddComponent(e, ScaleComponent{ConsumeVec2(fdp, true)});
    if (fdp.ConsumeBool()) reg.AddComponent(e, RotationComponent{ConsumeAdversarialFloat(fdp)});
    if (fdp.ConsumeBool()) reg.AddComponent(e, PivotComponent{ConsumeVec2(fdp, true)});
    if (fdp.ConsumeBool()) {
      BoxColliderComponent c{};
      c.width = fdp.ConsumeIntegralInRange<int>(-100, 100);
      c.height = fdp.ConsumeIntegralInRange<int>(-100, 100);
      reg.AddComponent(e, c);
    }
  }
  for (int i = 0; i < nEnts && fdp.remaining_bytes() > 0; ++i) {
    if (fdp.ConsumeBool() && ents.size() > 1) {
      const std::size_t cIdx = fdp.ConsumeIntegralInRange<std::size_t>(0, ents.size() - 1);
      const std::size_t pIdx = fdp.ConsumeIntegralInRange<std::size_t>(0, ents.size() - 1);
      reg.SetParent(ents[cIdx], ents[pIdx]);
    }
  }
  TransformSystem tfSys;
  ContextFacade ctx(&reg, 1.0F / 60.0F, nullptr, nullptr);
  tfSys(ctx);
  if (ents.size() > 1) {
    reg.QueueDespawnEntity(ents[0]);
    reg.Update(0.0F);
    tfSys(ctx);
  }
}

// ============================================================================
// Mode 6: Particles (LUTs, ParticleEffectRegistry, ParticleWorld, Attachments, Sim)
// ============================================================================
void VerifyParticleWorldInvariants(const octarine::particles::ParticleWorld& world, const bool capLowered) {
  if (!capLowered) {
    FuzzCheck(world.ActiveParticleCount() <= world.MaxActive(), "ParticleWorld ActiveParticleCount > MaxActive");
  }
  FuzzCheck(world.ActiveParticleCount() <= world.Capacity(), "ParticleWorld ActiveParticleCount > Capacity");
  FuzzCheck(world.ActiveEmitterCount() == world.ActiveEmitterSlots().size(),
            "ParticleWorld ActiveEmitterCount != ActiveEmitterSlots.size()");

  std::uint32_t sumParticles = 0U;
  const auto& activeBlocks = world.ActiveBlocks();
  const auto& headers = world.Headers();
  for (std::size_t i = 0; i < activeBlocks.size(); ++i) {
    const std::uint16_t bIdx = activeBlocks[i];
    FuzzCheck(bIdx < headers.size(), "ParticleWorld active block index OOB");
    const auto& hdr = headers[bIdx];
    FuzzCheck(hdr.inUse, "ParticleWorld active block not marked inUse");
    FuzzCheck(hdr.activeListIdx == i, "ParticleWorld block activeListIdx mismatch");
    FuzzCheck(hdr.count <= octarine::particles::ParticleWorld::kBlockSize, "ParticleWorld block count > kBlockSize");
    sumParticles += hdr.count;
  }
  FuzzCheck(sumParticles == world.ActiveParticleCount(), "ParticleWorld sum(block.count) != ActiveParticleCount()");
}

void FuzzParticles(FuzzedDataProvider& fdp) {
  using namespace octarine::particles;

  const uint8_t sub = fdp.ConsumeIntegralInRange<uint8_t>(0, 2);

  // Submode 0: Dedicated LUT baking & sampling with adversarial/unsorted/NaN keyframes.
  if (sub == 0) {
    const std::size_t fkCount = fdp.ConsumeIntegralInRange<std::size_t>(0, 16);
    std::vector<FloatKeyframe> fKeys;
    fKeys.reserve(fkCount);
    const float defVal = fdp.ConsumeFloatingPointInRange<float>(-10.0F, 10.0F);
    bool allFiniteVals = true;
    for (std::size_t i = 0; i < fkCount; ++i) {
      const float val = fdp.ConsumeFloatingPointInRange<float>(-100.0F, 100.0F);
      fKeys.push_back({ConsumeAdversarialFloat(fdp), val});
    }
    BakedFloatLut fLut{};
    const auto fInterp = fdp.ConsumeBool() ? CurveInterp::Step : CurveInterp::Linear;
    ParticleEffectRegistry::BakeFloatLut(fKeys, fInterp, fLut, defVal);
    if (allFiniteVals) {
      for (std::uint32_t i = 0U; i < kLutSampleCount; ++i) {
        FuzzCheck(std::isfinite(fLut.samples[i]),
                  "BakeFloatLut produced non-finite sample from finite keyframe values");
      }
    }
    for (int i = 0; i < 8; ++i) {
      volatile float s = fLut.Sample(ConsumeAdversarialFloat(fdp));
      (void)s;
    }

    const std::size_t ckCount = fdp.ConsumeIntegralInRange<std::size_t>(0, 12);
    std::vector<ColorKeyframe> cKeys;
    cKeys.reserve(ckCount);
    for (std::size_t i = 0; i < ckCount; ++i) {
      cKeys.push_back(
          {ConsumeAdversarialFloat(fdp), SDL_FColor{ConsumeAdversarialFloat(fdp), ConsumeAdversarialFloat(fdp),
                                                    ConsumeAdversarialFloat(fdp), ConsumeAdversarialFloat(fdp)}});
    }
    BakedColorLut cLut{};
    const auto cInterp = fdp.ConsumeBool() ? CurveInterp::Step : CurveInterp::Linear;
    ParticleEffectRegistry::BakeColorLut(cKeys, cInterp, cLut);
    for (int i = 0; i < 6; ++i) {
      volatile SDL_FColor c = cLut.Sample(ConsumeAdversarialFloat(fdp));
      (void)c;
    }

    ParticleEffectRegistry reg;
    ParticleEffectDef hot = ParticleEffectDef::MakeDefault();
    hot.layerCount = fdp.ConsumeIntegralInRange<std::uint32_t>(0, 10);
    const EffectId id1 = reg.UpsertEffect("hot_only", hot);
    FuzzCheck(reg.FindEffect("hot_only") == id1, "FindEffect mismatch");
    FuzzCheck(reg.EffectName(id1) == "hot_only", "EffectName mismatch");
    FuzzCheck(reg.GetEffect(EffectId{}) == nullptr, "GetEffect(invalid) must be null");
    FuzzCheck(reg.GetAuthoringMutable(id1) != nullptr, "GetAuthoringMutable missing");
    reg.BakeLuts(id1);
    return;
  }

  // Submode 1 & 2: Full ParticleWorld simulation, attachments, attractors, move ops, parallel step.
  const std::uint32_t maxBlocks = fdp.ConsumeIntegralInRange<std::uint32_t>(4, 12);
  const std::uint32_t maxHeightBlocks = fdp.ConsumeIntegralInRange<std::uint32_t>(2, 6);
  ParticleWorld world(maxBlocks, maxHeightBlocks);
  world.SetSeed(fdp.ConsumeIntegral<uint32_t>());
  if (fdp.ConsumeBool()) {
    ParticleWorld moved(std::move(world));
    world = std::move(moved);
    (void)ParticleWorld::SharedQuadIndices();
    world.ResetTelemetryCounters();
  }

  ParticleEffectDef def = ParticleEffectDef::MakeDefault();
  def.layerCount = fdp.ConsumeIntegralInRange<std::uint32_t>(1, 3);
  def.clock = fdp.ConsumeBool() ? EmitterClock::Unscaled : EmitterClock::Sim;
  def.sceneScoped = fdp.ConsumeBool();

  for (std::uint32_t l = 0; l < def.layerCount; ++l) {
    EmitterLayerDef& layer = def.layers[l];
    layer.lifetime = {fdp.ConsumeFloatingPointInRange<float>(0.01F, 1.5F),
                      fdp.ConsumeFloatingPointInRange<float>(0.05F, 2.0F)};
    layer.speed = {ConsumeAdversarialFloat(fdp), ConsumeAdversarialFloat(fdp)};
    layer.angleRad = {ConsumeAdversarialFloat(fdp), ConsumeAdversarialFloat(fdp)};
    layer.initialRot = {ConsumeAdversarialFloat(fdp), ConsumeAdversarialFloat(fdp)};
    layer.angVel = {ConsumeAdversarialFloat(fdp), ConsumeAdversarialFloat(fdp)};
    layer.initialZ = {ConsumeAdversarialFloat(fdp), ConsumeAdversarialFloat(fdp)};
    layer.initialVz = {ConsumeAdversarialFloat(fdp), ConsumeAdversarialFloat(fdp)};
    layer.emissionRate = fdp.ConsumeFloatingPointInRange<float>(0.0F, 500.0F);
    layer.burstCount = fdp.ConsumeIntegralInRange<std::uint32_t>(1, 200);
    layer.maxParticles = fdp.ConsumeIntegralInRange<std::uint32_t>(0, 600);
    layer.startDelay = fdp.ConsumeBool() ? fdp.ConsumeFloatingPointInRange<float>(0.0F, 0.1F) : 0.0F;
    layer.duration = fdp.ConsumeFloatingPointInRange<float>(-1.0F, 1.0F);
    layer.shapeType = static_cast<EmitShapeType>(fdp.ConsumeIntegralInRange<uint8_t>(0, 5));
    layer.shapeRadius = ConsumeAdversarialFloat(fdp);
    layer.shapeInnerRadius = ConsumeAdversarialFloat(fdp);
    layer.shapeWidth = ConsumeAdversarialFloat(fdp);
    layer.shapeHeight = ConsumeAdversarialFloat(fdp);
    layer.shapeAngleSpread = ConsumeAdversarialFloat(fdp);
    layer.gravityX = ConsumeAdversarialFloat(fdp);
    layer.gravityY = ConsumeAdversarialFloat(fdp);
    layer.gravityZ = ConsumeAdversarialFloat(fdp);
    layer.drag = ConsumeAdversarialFloat(fdp);
    layer.restitution = ConsumeAdversarialFloat(fdp);
    layer.groundFriction = ConsumeAdversarialFloat(fdp);
    layer.hasHeight = fdp.ConsumeBool();
    layer.attractorMask = fdp.ConsumeIntegral<uint32_t>();
    layer.flipbookCols = fdp.ConsumeIntegralInRange<uint8_t>(0, 8);
    layer.flipbookRows = fdp.ConsumeIntegralInRange<uint8_t>(0, 8);
    layer.flipbookRandomStart = fdp.ConsumeBool();
    layer.looping = fdp.ConsumeBool();
    layer.emitOutward = fdp.ConsumeBool();
    layer.alignToVelocity = fdp.ConsumeBool();
  }

  const EffectId eid = world.Effects().UpsertEffect("fuzz_fx", def);
  FuzzCheck(eid.IsValid(), "UpsertEffect returned invalid id");

  Registry reg;
  std::vector<Entity> attachedEnts;
  std::vector<ParticleHandle> emitters;
  std::vector<AttractorHandle> attractors;

  const int ops = fdp.ConsumeIntegralInRange<int>(1, 28);
  bool capLowered = false;
  for (int i = 0; i < ops && fdp.remaining_bytes() > 0; ++i) {
    const uint8_t op = fdp.ConsumeIntegralInRange<uint8_t>(0, 17);
    switch (op) {
      case 0: {
        BurstParams bp{};
        bp.x = ConsumeAdversarialFloat(fdp);
        bp.y = ConsumeAdversarialFloat(fdp);
        bp.angleRad = ConsumeAdversarialFloat(fdp);
        bp.countScale = ConsumeAdversarialFloat(fdp);
        bp.scale = ConsumeAdversarialFloat(fdp);
        bp.speedScale = ConsumeAdversarialFloat(fdp);
        bp.radiusOverride = ConsumeAdversarialFloat(fdp);
        bp.explicitCount = fdp.ConsumeIntegralInRange<std::uint32_t>(0, 300);
        (void)world.Burst(eid, bp);
        break;
      }
      case 1: {
        BurstParams bp{};
        bp.x = ConsumeAdversarialFloat(fdp);
        bp.y = ConsumeAdversarialFloat(fdp);
        bp.explicitCount = fdp.ConsumeIntegralInRange<std::uint32_t>(0, 128);
        world.EnqueueBurst(eid, bp);
        break;
      }
      case 2: {
        SpawnParams sp{};
        sp.x = ConsumeAdversarialFloat(fdp);
        sp.y = ConsumeAdversarialFloat(fdp);
        sp.scale = ConsumeAdversarialFloat(fdp);
        sp.rateScale = ConsumeAdversarialFloat(fdp);
        sp.intensity = ConsumeAdversarialFloat(fdp);
        sp.durationOverride = ConsumeAdversarialFloat(fdp);
        sp.autoBurst = fdp.ConsumeBool();
        sp.paused = fdp.ConsumeBool();
        sp.studioPreview = fdp.ConsumeBool();
        const ParticleHandle h = world.Spawn(eid, sp);
        if (h.IsValid()) emitters.push_back(h);
        break;
      }
      case 3: {
        const float simDt =
            fdp.ConsumeBool() ? fdp.ConsumeFloatingPointInRange<float>(0.0F, 0.25F) : ConsumeAdversarialFloat(fdp);
        const float unscaledDt =
            fdp.ConsumeBool() ? fdp.ConsumeFloatingPointInRange<float>(0.0F, 0.25F) : ConsumeAdversarialFloat(fdp);
        ThreadPool* pool = (sub == 2) ? &ThreadPool::Instance() : nullptr;
        StepWithClocks(world, simDt, unscaledDt, pool);
        break;
      }
      case 4: {
        if (!emitters.empty()) {
          const ParticleHandle h = emitters[fdp.ConsumeIntegralInRange<std::size_t>(0, emitters.size() - 1)];
          (void)world.IsAlive(h);
          world.SetPos(h, ConsumeAdversarialFloat(fdp), ConsumeAdversarialFloat(fdp));
          world.SetOffset(h, ConsumeAdversarialFloat(fdp), ConsumeAdversarialFloat(fdp));
          world.SetTint(h, SDL_FColor{ConsumeAdversarialFloat(fdp), ConsumeAdversarialFloat(fdp),
                                      ConsumeAdversarialFloat(fdp), ConsumeAdversarialFloat(fdp)});
          world.SetScale(h, ConsumeAdversarialFloat(fdp));
          world.SetRateScale(h, ConsumeAdversarialFloat(fdp));
          world.SetIntensity(h, ConsumeAdversarialFloat(fdp));
          world.SetRotation(h, ConsumeAdversarialFloat(fdp));
          (void)world.BurstFromHandle(h, ConsumeAdversarialFloat(fdp));
        }
        break;
      }
      case 5: {
        if (!emitters.empty()) {
          world.Stop(emitters[fdp.ConsumeIntegralInRange<std::size_t>(0, emitters.size() - 1)]);
        }
        break;
      }
      case 6: {
        if (!emitters.empty()) {
          world.Kill(emitters[fdp.ConsumeIntegralInRange<std::size_t>(0, emitters.size() - 1)]);
        }
        break;
      }
      case 7: {
        if (!emitters.empty()) {
          const ParticleHandle h = emitters[fdp.ConsumeIntegralInRange<std::size_t>(0, emitters.size() - 1)];
          if (fdp.ConsumeBool())
            world.Pause(h);
          else
            world.Resume(h);
        }
        break;
      }
      case 8: {
        AttractorDesc ad{};
        ad.x = ConsumeAdversarialFloat(fdp);
        ad.y = ConsumeAdversarialFloat(fdp);
        ad.strength = ConsumeAdversarialFloat(fdp);
        ad.radius = ConsumeAdversarialFloat(fdp);
        ad.tangentStrength = ConsumeAdversarialFloat(fdp);
        ad.killRadius = ConsumeAdversarialFloat(fdp);
        ad.channelMask = fdp.ConsumeIntegral<uint32_t>();
        ad.enabled = fdp.ConsumeBool();
        const AttractorHandle ah = world.AddAttractor(ad);
        if (ah.IsValid()) attractors.push_back(ah);
        break;
      }
      case 9: {
        if (!attractors.empty()) {
          const AttractorHandle ah = attractors[fdp.ConsumeIntegralInRange<std::size_t>(0, attractors.size() - 1)];
          if (fdp.ConsumeBool()) {
            AttractorDesc ad{};
            ad.x = ConsumeAdversarialFloat(fdp);
            ad.y = ConsumeAdversarialFloat(fdp);
            ad.strength = ConsumeAdversarialFloat(fdp);
            ad.radius = ConsumeAdversarialFloat(fdp);
            (void)world.UpdateAttractor(ah, ad);
          } else {
            (void)world.RemoveAttractor(ah);
          }
        }
        break;
      }
      case 10: {
        world.SetBudgetScale(ConsumeAdversarialFloat(fdp));
        world.SetQualityTier(fdp.ConsumeIntegral<uint8_t>());
        world.SetReducedFlash(fdp.ConsumeBool());
        world.SetStudioPreviewClockOverride(ConsumeAdversarialFloat(fdp), fdp.ConsumeBool());
        break;
      }
      case 11: {
        world.ClearActive();
        break;
      }
      case 12: {
        world.ClearAttractors();
        break;
      }
      case 13: {
        // Attach emitter to an ECS entity and exercise SyncAttachments.
        const Entity e = reg.CreateEntity();
        if (fdp.ConsumeBool()) {
          reg.AddComponent(e, GlobalTransformComponent{ConsumeVec2(fdp, true), {1.0F, 1.0F}, 0.0F});
        } else {
          reg.AddComponent(e, PositionComponent{ConsumeVec2(fdp, true)});
        }
        const ParticleHandle h = world.Attach(reg, e, eid, ConsumeAdversarialFloat(fdp), ConsumeAdversarialFloat(fdp));
        if (h.IsValid()) {
          emitters.push_back(h);
          if (!attractors.empty()) {
            world.SetAttractor(h, attractors.back());
            world.SetAttractorEntity(h, e.id);
          }
        }
        attachedEnts.push_back(e);
        break;
      }
      case 14: {
        if (!attachedEnts.empty()) {
          const Entity e = attachedEnts[fdp.ConsumeIntegralInRange<std::size_t>(0, attachedEnts.size() - 1)];
          if (reg.IsAlive(e) && fdp.ConsumeBool()) {
            (void)world.Attach(reg, e, eid, 1.0F, 2.0F);
          } else if (reg.IsAlive(e)) {
            reg.QueueDespawnEntity(e);
            reg.Update(0.0F);
          }
        }
        ContextFacade ctx(&reg, 1.0F / 60.0F, nullptr, nullptr);
        StepParticleWorld(world, reg, nullptr, nullptr, ctx);
        break;
      }
      case 15: {
        const std::uint32_t newCap = fdp.ConsumeIntegralInRange<std::uint32_t>(0, 4096);
        if (newCap < world.ActiveParticleCount()) {
          capLowered = true;
        }
        world.SetMaxActive(newCap);
        break;
      }
      case 16: {
        world.RegisterNamedMaterial(fdp.ConsumeRandomLengthString(12), fdp.ConsumeIntegral<uint8_t>());
        (void)world.GetTextureSlot(fdp.ConsumeIntegralInRange<std::uint32_t>(0, 4));
        break;
      }
      default: {
        world.Effects().ClearSceneScoped();
        break;
      }
    }
    VerifyParticleWorldInvariants(world, capLowered);
    if (world.ActiveParticleCount() <= world.MaxActive()) {
      capLowered = false;
    }
  }
}

// ============================================================================
// Mode 7: UILayoutMetrics (Split into unstarved submodes!)
// ============================================================================
class SyntheticGlyphMetricsProvider final : public octarine::ui::IGlyphMetricsProvider {
 public:
  struct Config {
    bool linearScaleMode = false;
    bool hasAtlas = true;
    int atlasLineSkip = 16;
    bool hasBaseFont = true;
    const void* fontHandle = nullptr;
    std::uint64_t fontGeneration = 1;
    float baseSizePx = 16.0F;
    bool allowScaledMeasure = true;
    bool allowNegativeScaledOut = false;
    bool injectAdversarialMetrics = false;
    bool missingGlyphChance = false;
    std::uint32_t seed = 1;
    int forcedOutW = 0;
    int forcedOutH = 0;
    bool useForcedOut = false;
  };

  explicit SyntheticGlyphMetricsProvider(const Config& cfg) noexcept : cfg_(cfg) {}

  [[nodiscard]] bool IsLinearScaleMode() const noexcept override { return cfg_.linearScaleMode; }

  [[nodiscard]] bool HasLoadedGlyphAtlas(const std::string& /*fontId*/) const override { return cfg_.hasAtlas; }

  [[nodiscard]] int AtlasLineSkip(const std::string& /*fontId*/) const override { return cfg_.atlasLineSkip; }

  [[nodiscard]] bool QueryAtlasGlyph(const std::string& /*fontId*/, const std::uint32_t codepoint,
                                     octarine::ui::AtlasGlyphMetrics& outGlyph) const override {
    if (!cfg_.hasAtlas) return false;
    const std::uint32_t h = Mix(codepoint ^ cfg_.seed);
    if (cfg_.missingGlyphChance && (h & 7U) == 0U) return false;
    if (cfg_.injectAdversarialMetrics) {
      outGlyph.advance = PickAdversarialMetric(h >> 3U);
    } else {
      // Zero-width glyphs, fractional, and normal pixel advances.
      const std::uint32_t bucket = (h >> 3U) & 7U;
      if (bucket == 0U) {
        outGlyph.advance = 0.0F;
      } else {
        outGlyph.advance = static_cast<float>((h >> 6U) & 31U) * 0.5F;
      }
    }
    return true;
  }

  [[nodiscard]] float QueryAtlasKerning(const std::string& /*fontId*/, const std::uint32_t prevCodepoint,
                                        const std::uint32_t codepoint) const override {
    const std::uint32_t h = Mix((prevCodepoint * 131U) ^ codepoint ^ (cfg_.seed * 17U));
    if (cfg_.injectAdversarialMetrics) {
      return PickAdversarialMetric(h);
    }
    // Mix of zero, negative, and positive kerning.
    const std::uint32_t bucket = h & 7U;
    if (bucket < 4U) return 0.0F;
    if (bucket < 6U) return -static_cast<float>((h >> 3U) & 7U);
    return static_cast<float>((h >> 3U) & 7U);
  }

  [[nodiscard]] bool QueryBaseFont(const std::string& /*fontId*/,
                                   octarine::ui::FontMetricsIdentity& outIdentity) const override {
    if (!cfg_.hasBaseFont) return false;
    outIdentity.handle = cfg_.fontHandle;
    outIdentity.generation = cfg_.fontGeneration;
    outIdentity.baseSizePx = cfg_.baseSizePx;
    return true;
  }

  [[nodiscard]] bool MeasureScaledText(const std::string& /*fontId*/, const float effScale, const std::string& text,
                                       const bool wrapped, const int wrapWidth, int& outWidth,
                                       int& outHeight) const override {
    ++measure_calls_;
    if (!cfg_.allowScaledMeasure) return false;
    if (cfg_.useForcedOut) {
      outWidth = cfg_.forcedOutW;
      outHeight = cfg_.forcedOutH;
      return true;
    }
    const double safeScale =
        (std::isfinite(effScale) && effScale > 0.0F) ? std::clamp<double>(effScale, 0.1, 16.0) : 1.0;
    const double charW = std::max(1.0, 8.0 * safeScale);
    const double lineH = std::max(1.0, 16.0 * safeScale);
    int lines = 1;
    double curW = 0.0;
    double maxW = 0.0;
    const double maxWrap = (wrapped && wrapWidth > 0) ? static_cast<double>(wrapWidth) : 0.0;
    for (const char c : text) {
      if (c == '\n') {
        maxW = std::max(maxW, curW);
        curW = 0.0;
        if (lines < 100000) ++lines;
        continue;
      }
      if (maxWrap > 0.0 && curW > 0.0 && (curW + charW) > maxWrap) {
        maxW = std::max(maxW, curW);
        curW = charW;
        if (lines < 100000) ++lines;
      } else {
        curW += charW;
      }
    }
    maxW = std::max(maxW, curW);
    outWidth = static_cast<int>(std::clamp(std::ceil(maxW), 0.0, static_cast<double>(std::numeric_limits<int>::max())));
    outHeight = static_cast<int>(std::clamp(std::ceil(static_cast<double>(lines) * lineH), 0.0,
                                            static_cast<double>(std::numeric_limits<int>::max())));
    if (cfg_.allowNegativeScaledOut) {
      outWidth = -outWidth - 1;
      outHeight = -outHeight - 1;
    }
    return true;
  }

  void SetFontGeneration(const std::uint64_t gen) noexcept { cfg_.fontGeneration = gen; }
  void SetBaseSizePx(const float px) noexcept { cfg_.baseSizePx = px; }
  [[nodiscard]] int MeasureCalls() const noexcept { return measure_calls_; }

 private:
  static std::uint32_t Mix(std::uint32_t x) noexcept {
    x ^= x >> 16U;
    x *= 0x7FEB352DU;
    x ^= x >> 15U;
    x *= 0x846CA68BU;
    x ^= x >> 16U;
    return x;
  }

  static float PickAdversarialMetric(const std::uint32_t h) noexcept {
    static constexpr std::array<float, 16> kVals = {
        0.0F,
        -0.0F,
        -1.0F,
        -16.0F,
        -1e20F,
        -std::numeric_limits<float>::max(),
        7.5F,
        1e20F,
        std::numeric_limits<float>::max(),
        std::numeric_limits<float>::denorm_min(),
        std::numeric_limits<float>::infinity(),
        -std::numeric_limits<float>::infinity(),
        std::numeric_limits<float>::quiet_NaN(),
        -std::numeric_limits<float>::quiet_NaN(),
        0.25F,
        1024.0F,
    };
    return kVals[h % kVals.size()];
  }

  Config cfg_;
  mutable int measure_calls_ = 0;
};

void CheckSentinelOrValidSize(const glm::vec2 sz, const char* context) {
  const bool isSentinel = (sz.x == -1.0F && sz.y == -1.0F);
  const bool isValid = std::isfinite(sz.x) && std::isfinite(sz.y) && sz.x >= 0.0F && sz.y >= 0.0F;
  FuzzCheck(isSentinel || isValid, context);
}

void CheckNonNegativeFiniteSize(const glm::vec2 sz, const char* context) {
  FuzzCheck(std::isfinite(sz.x) && std::isfinite(sz.y) && sz.x >= 0.0F && sz.y >= 0.0F, context);
}

void FuzzUILayoutMetrics(FuzzedDataProvider& fdp) {
  const uint8_t sub = fdp.ConsumeIntegralInRange<uint8_t>(0, 5);

  if (sub == 0) {
    // Scale, quantization, atlas scale, font pixel size parsing.
    GameConfig cfg;
    if (fdp.ConsumeBool()) {
      cfg.windowWidth = fdp.ConsumeIntegralInRange<int>(1, 7680);
      cfg.windowHeight = fdp.ConsumeIntegralInRange<int>(1, 4320);
      cfg.SetBaseWidth(fdp.ConsumeIntegralInRange<int>(1, 3840));
      cfg.SetBaseHeight(fdp.ConsumeIntegralInRange<int>(1, 2160));
    } else {
      cfg.windowWidth = fdp.ConsumeIntegral<int>();
      cfg.windowHeight = fdp.ConsumeIntegral<int>();
      cfg.SetBaseWidth(fdp.ConsumeIntegral<int>());
      cfg.SetBaseHeight(fdp.ConsumeIntegral<int>());
    }
    cfg.GetEngineOptions().uiScale = ConsumeAdversarialFloat(fdp);
    cfg.GetEngineOptions().uiScaleMode = static_cast<UiScaleMode>(fdp.ConsumeIntegralInRange<uint8_t>(0, 2));
    cfg.GetEngineOptions().presentationMode = static_cast<PresentationMode>(fdp.ConsumeIntegralInRange<uint8_t>(0, 2));

    const float clamped = octarine::ui::ClampUserUiScale(ConsumeAdversarialFloat(fdp));
    FuzzCheck(std::isfinite(clamped) && clamped >= octarine::ui::kMinUiScale && clamped <= octarine::ui::kMaxUiScale,
              "ClampUserUiScale out of bounds");
    const float resolved = octarine::ui::ResolveUiScale(cfg);
    FuzzCheck(std::isfinite(resolved) && resolved >= octarine::ui::kMinUiScale && resolved <= octarine::ui::kMaxUiScale,
              "ResolveUiScale out of bounds");

    // Also exercise ResolveUiScale(const Registry*) paths.
    FuzzCheck(octarine::ui::ResolveUiScale(static_cast<const Registry*>(nullptr)) == 1.0F,
              "ResolveUiScale(nullptr) != 1.0");
    Registry reg;
    FuzzCheck(octarine::ui::ResolveUiScale(&reg) == 1.0F, "ResolveUiScale(no GameConfig) != 1.0");
    reg.Set<GameConfig>(cfg);
    const float regResolved = octarine::ui::ResolveUiScale(&reg);
    FuzzCheck(regResolved == resolved, "ResolveUiScale(&reg) mismatch with ResolveUiScale(cfg)");

    const float qScale = ConsumeAdversarialFloat(fdp);
    const int qk = octarine::ui::QuantizeFontScaleKey(qScale);
    FuzzCheck(qk >= 10 && qk <= 800, "QuantizeFontScaleKey out of [10, 800]");
    if (std::isfinite(qScale) && qScale >= 8.0F) {
      FuzzCheck(qk == 800, "QuantizeFontScaleKey wrapped instead of saturating to 800");
    }
    const float qBase = ConsumeAdversarialFloat(fdp);
    const int qbk = octarine::ui::QuantizeFontBaseSizeKey(qBase);
    FuzzCheck(qbk >= 0 && qbk <= 1000000, "QuantizeFontBaseSizeKey out of [0, 1000000]");
    if (std::isfinite(qBase) && qBase >= 10000.0F) {
      FuzzCheck(qbk == 1000000, "QuantizeFontBaseSizeKey wrapped instead of saturating to 1000000");
    }
    const float intScaleInput =
        fdp.ConsumeBool() ? static_cast<float>(fdp.ConsumeIntegralInRange<int>(1, 4)) : ConsumeAdversarialFloat(fdp);
    const int intScale = octarine::ui::ResolveIntegerAtlasScale(intScaleInput);
    FuzzCheck(intScale >= 0 && intScale <= 4, "ResolveIntegerAtlasScale out of [0, 4]");

    const std::string fontId = fdp.ConsumeRemainingBytesAsString();
    const float px = octarine::ui::ParseFontPixelSize(fontId);
    FuzzCheck(std::isfinite(px) && px > 0.0F, "ParseFontPixelSize returned non-finite or non-positive");
    if (!fontId.empty() && fontId.back() == 'f') {
      const float pxInf = octarine::ui::ParseFontPixelSize("font-inf");
      FuzzCheck(std::isfinite(pxInf) && pxInf > 0.0F, "ParseFontPixelSize(\"font-inf\") returned non-finite");
      const float pxNeg = octarine::ui::ParseFontPixelSize("font--5");
      FuzzCheck(std::isfinite(pxNeg) && pxNeg > 0.0F, "ParseFontPixelSize(\"font--5\") returned non-finite");
      const float pxNan = octarine::ui::ParseFontPixelSize("font-nan");
      FuzzCheck(std::isfinite(pxNan) && pxNan > 0.0F, "ParseFontPixelSize(\"font-nan\") returned non-finite");
    }
    return;
  }

  if (sub == 1) {
    // UTF-8 decoding & PseudoLocalize (including placeholder and boundary UTF-8 patterns).
    const bool injectPlaceholder = fdp.ConsumeBool();
    std::string utf8 = fdp.ConsumeRemainingBytesAsString();
    if (injectPlaceholder && utf8.size() < 256) {
      utf8.append(" {val} {a{b}} {a\nb} {open");
    }
    std::size_t idx = 0;
    while (idx < utf8.size()) {
      const std::size_t before = idx;
      std::uint32_t cp = 0;
      if (octarine::ui::DecodeNextUtf8Codepoint(utf8, idx, cp)) {
        FuzzCheck(idx > before && idx <= utf8.size(), "DecodeNextUtf8Codepoint invalid index advance");
        FuzzCheck(cp <= 0x10FFFFU && !(cp >= 0xD800U && cp <= 0xDFFFU),
                  "DecodeNextUtf8Codepoint produced invalid scalar value");
      } else {
        FuzzCheck(idx == before, "DecodeNextUtf8Codepoint mutated index on failure");
        ++idx;
      }
    }
    std::uint32_t endCp = 0;
    FuzzCheck(!octarine::ui::DecodeNextUtf8Codepoint(utf8, idx, endCp),
              "DecodeNextUtf8Codepoint succeeded past end of string");
    const std::string pseudo = octarine::ui::PseudoLocalize(utf8);
    if (utf8.empty()) FuzzCheck(pseudo.empty(), "PseudoLocalize(empty) not empty");
    return;
  }

  if (sub == 2) {
    // Text measurement with adversarial wrapWidth, uiScale, and empty AssetManager adapter path.
    TextLabelComponent lbl{};
    lbl.wrapWidth = fdp.ConsumeIntegral<int>();
    const int wrapOverride = fdp.ConsumeIntegral<int>();
    const float uiScale = ConsumeAdversarialFloat(fdp);
    const float fontSize = ConsumeAdversarialFloat(fdp);
    const bool useEmptyAssetMgr = fdp.ConsumeBool();
    lbl.fontId = fdp.ConsumeRandomLengthString(24);
    lbl.text = fdp.ConsumeRemainingBytesAsString();

    const glm::vec2 fb = octarine::ui::MeasureFallbackText(lbl.text, fontSize, wrapOverride);
    CheckNonNegativeFiniteSize(fb, "MeasureFallbackText returned non-finite or negative size");

    const glm::vec2 mtNull =
        octarine::ui::MeasureTextLabel(static_cast<Registry*>(nullptr), lbl, wrapOverride, uiScale);
    CheckNonNegativeFiniteSize(mtNull, "MeasureTextLabel(nullptr) returned non-finite or negative size");

    if (useEmptyAssetMgr) {
      Registry reg;
      auto& am = reg.Set<AssetManager>(AssetManager{});
      const glm::vec2 mtAm = octarine::ui::MeasureTextLabel(&reg, lbl, wrapOverride, uiScale);
      CheckNonNegativeFiniteSize(mtAm, "MeasureTextLabel(empty AssetManager) returned non-finite or negative size");

      const bool hasNewline = lbl.text.find('\n') != std::string::npos;
      const glm::vec2 amAtlas = octarine::ui::TryMeasureGlyphAtlas(am, lbl, uiScale, wrapOverride, hasNewline);
      CheckSentinelOrValidSize(amAtlas, "TryMeasureGlyphAtlas(empty AssetManager) invalid output");
      const glm::vec2 amTtf = octarine::ui::MeasureTtfFontText(am, lbl, uiScale, hasNewline, wrapOverride);
      CheckSentinelOrValidSize(amTtf, "MeasureTtfFontText(empty AssetManager) invalid output");

      // Exercise AssetManagerGlyphMetricsProvider and GlyphAtlasMetricsAdapter directly.
      const octarine::ui::AssetManagerGlyphMetricsProvider amProvider(am);
      (void)amProvider.IsLinearScaleMode();
      (void)amProvider.AtlasLineSkip(lbl.fontId);
      octarine::ui::AtlasGlyphMetrics gm{};
      (void)amProvider.QueryAtlasGlyph(lbl.fontId, 'A', gm);
      int outW = 0;
      int outH = 0;
      (void)amProvider.MeasureScaledText(lbl.fontId, uiScale, lbl.text, false, 0, outW, outH);

      GlyphAtlas unloadedAtlas;
      const octarine::ui::GlyphAtlasMetricsAdapter atlasAdapter(unloadedAtlas);
      const glm::vec2 ua = octarine::ui::MeasureFromAtlas(unloadedAtlas, lbl.text);
      CheckSentinelOrValidSize(ua, "MeasureFromAtlas(unloaded GlyphAtlas) invalid output");
      const glm::vec2 uaFull = octarine::ui::MeasureTextLabel(atlasAdapter, lbl, wrapOverride, uiScale);
      CheckNonNegativeFiniteSize(uaFull, "MeasureTextLabel(unloaded GlyphAtlasMetricsAdapter) invalid output");
    }
    return;
  }

  if (sub == 3) {
    // IntersectRects, Color helpers, ResolveVisualState.
    const SDL_Rect ra{fdp.ConsumeIntegral<int>(), fdp.ConsumeIntegral<int>(), fdp.ConsumeIntegral<int>(),
                      fdp.ConsumeIntegral<int>()};
    const SDL_Rect rb{fdp.ConsumeIntegral<int>(), fdp.ConsumeIntegral<int>(), fdp.ConsumeIntegral<int>(),
                      fdp.ConsumeIntegral<int>()};
    const SDL_Rect ri = octarine::ui::IntersectRects(ra, rb);
    FuzzCheck(ri.w >= 0 && ri.h >= 0, "IntersectRects negative dimension");

    const octarine::Color c{fdp.ConsumeIntegral<uint8_t>(), fdp.ConsumeIntegral<uint8_t>(),
                            fdp.ConsumeIntegral<uint8_t>(), fdp.ConsumeIntegral<uint8_t>()};
    const octarine::Color cMod = octarine::ui::ApplyOpacityMod(c, fdp.ConsumeIntegral<uint8_t>());
    const octarine::Color cOff = octarine::ui::OffsetColorRgb(cMod, fdp.ConsumeIntegral<int>());
    (void)cOff;

    Registry reg;
    const Entity e = reg.CreateEntity();
    if (fdp.ConsumeBool()) {
      UIButtonComponent btn{};
      btn.isActive = fdp.ConsumeBool();
      btn.isHovered = fdp.ConsumeBool();
      btn.isPressed = fdp.ConsumeBool();
      btn.hasHoverColor = fdp.ConsumeBool();
      btn.hasPressColor = fdp.ConsumeBool();
      reg.AddComponent(e, btn);
    }
    if (fdp.ConsumeBool()) {
      UIFocusComponent foc{};
      foc.isFocused = fdp.ConsumeBool();
      foc.isChecked = fdp.ConsumeBool();
      foc.isDisabled = fdp.ConsumeBool();
      foc.isInert = fdp.ConsumeBool();
      reg.AddComponent(e, foc);
    }
    if (fdp.ConsumeBool()) {
      UIStyleStateComponent st{};
      st.hover.flags = fdp.ConsumeIntegral<uint8_t>();
      st.press.flags = fdp.ConsumeIntegral<uint8_t>();
      st.focus.flags = fdp.ConsumeIntegral<uint8_t>();
      st.checked.flags = fdp.ConsumeIntegral<uint8_t>();
      st.checkedHover.flags = fdp.ConsumeIntegral<uint8_t>();
      st.checkedPress.flags = fdp.ConsumeIntegral<uint8_t>();
      st.disabled.flags = fdp.ConsumeIntegral<uint8_t>();
      reg.AddComponent(e, st);
    }
    const auto vis = octarine::ui::ResolveVisualState(&reg, e, c, c, c);
    (void)vis;
    const auto visNull = octarine::ui::ResolveVisualState(nullptr, e, c, c, c);
    (void)visNull;
    reg.QueueDespawnEntity(e);
    reg.Update(0.0F);
    const auto visDead = octarine::ui::ResolveVisualState(&reg, e, c, c, c);
    (void)visDead;
    return;
  }

  if (sub == 4) {
    // Synthetic IGlyphMetricsProvider: Atlas path (MeasureFromAtlas, TryMeasureGlyphAtlas, MeasureTextLabel).
    SyntheticGlyphMetricsProvider::Config cfg{};
    cfg.linearScaleMode = fdp.ConsumeBool();
    cfg.hasAtlas = fdp.ConsumeBool();
    cfg.atlasLineSkip = fdp.ConsumeIntegral<int>();
    cfg.hasBaseFont = false;
    cfg.injectAdversarialMetrics = fdp.ConsumeBool();
    cfg.missingGlyphChance = fdp.ConsumeBool();
    cfg.seed = fdp.ConsumeIntegral<uint32_t>();

    TextLabelComponent lbl{};
    lbl.wrapWidth = fdp.ConsumeBool() ? 0 : fdp.ConsumeIntegral<int>();
    const int wrapOverride = fdp.ConsumeBool() ? 0 : fdp.ConsumeIntegral<int>();
    const float scale =
        fdp.ConsumeBool() ? static_cast<float>(fdp.ConsumeIntegralInRange<int>(1, 4)) : ConsumeAdversarialFloat(fdp);
    lbl.fontId = fdp.ConsumeRandomLengthString(16);
    lbl.text = fdp.ConsumeRemainingBytesAsString();

    SyntheticGlyphMetricsProvider provider(cfg);
    const glm::vec2 rawAtlas = octarine::ui::MeasureFromAtlas(provider, lbl.fontId, lbl.text);
    CheckSentinelOrValidSize(rawAtlas, "MeasureFromAtlas returned invalid non-sentinel size");

    const bool hasNewline = lbl.text.find('\n') != std::string::npos;
    const glm::vec2 tryAtlas = octarine::ui::TryMeasureGlyphAtlas(provider, lbl, scale, wrapOverride, hasNewline);
    CheckSentinelOrValidSize(tryAtlas, "TryMeasureGlyphAtlas returned invalid non-sentinel size");

    octarine::ui::TextMeasureCache localCache(4);
    const glm::vec2 full = octarine::ui::MeasureTextLabel(provider, lbl, wrapOverride, scale, &localCache);
    CheckNonNegativeFiniteSize(full, "MeasureTextLabel(atlas provider) returned non-finite or negative size");
    return;
  }

  // Submode 5: Synthetic IGlyphMetricsProvider: Scalable TTF path + TextMeasureCache LRU + full cascade.
  SyntheticGlyphMetricsProvider::Config cfg{};
  cfg.linearScaleMode = fdp.ConsumeBool();
  cfg.hasAtlas = fdp.ConsumeBool();
  cfg.atlasLineSkip = fdp.ConsumeIntegralInRange<int>(-16, 128);
  cfg.hasBaseFont = fdp.ConsumeBool();
  const uintptr_t handleVal = fdp.ConsumeIntegralInRange<uintptr_t>(0, 4);
  cfg.fontHandle = reinterpret_cast<const void*>(handleVal * 16U);
  cfg.fontGeneration = fdp.ConsumeIntegralInRange<std::uint64_t>(0, 4);
  cfg.baseSizePx = ConsumeAdversarialFloat(fdp);
  cfg.allowScaledMeasure = fdp.ConsumeBool();
  cfg.allowNegativeScaledOut = fdp.ConsumeBool();
  cfg.injectAdversarialMetrics = fdp.ConsumeBool();
  cfg.missingGlyphChance = fdp.ConsumeBool();
  cfg.seed = fdp.ConsumeIntegral<uint32_t>();
  cfg.useForcedOut = fdp.ConsumeBool();
  if (cfg.useForcedOut) {
    cfg.forcedOutW = fdp.ConsumeIntegral<int>();
    cfg.forcedOutH = fdp.ConsumeIntegral<int>();
  }

  const std::size_t cacheCap = fdp.ConsumeIntegralInRange<std::size_t>(0, 8);
  octarine::ui::TextMeasureCache cache(cacheCap);
  SyntheticGlyphMetricsProvider provider(cfg);

  const int steps = fdp.ConsumeIntegralInRange<int>(1, 14);
  for (int i = 0; i < steps && fdp.remaining_bytes() > 0; ++i) {
    TextLabelComponent lbl{};
    lbl.fontId = fdp.ConsumeRandomLengthString(12);
    lbl.wrapWidth = fdp.ConsumeIntegral<int>();
    const int wrapOverride = fdp.ConsumeIntegral<int>();
    const float uiScale = ConsumeAdversarialFloat(fdp);
    lbl.text = fdp.ConsumeRandomLengthString(64);
    if (fdp.ConsumeBool()) {
      // Inject huge line counts compactly to stress newline / line-count math.
      lbl.text.append(fdp.ConsumeIntegralInRange<std::size_t>(0, 512), '\n');
    }

    const bool hasNewline = lbl.text.find('\n') != std::string::npos;
    const int effWrap = octarine::ui::ResolveEffectiveWrapWidth(
        lbl.wrapWidth, octarine::ui::ResolveEffectiveTextScale(uiScale), wrapOverride);
    const int callsBefore = provider.MeasureCalls();
    const glm::vec2 m1 = octarine::ui::MeasureTtfFontText(provider, lbl, uiScale, hasNewline, effWrap, cache);
    CheckSentinelOrValidSize(m1, "MeasureTtfFontText returned invalid non-sentinel size");
    FuzzCheck(cache.Size() <= cacheCap, "TextMeasureCache exceeded max capacity");

    // Second identical call must hit cache (when cacheCap > 0 and m1 succeeded) and return exact same size.
    const int callsAfter1 = provider.MeasureCalls();
    const glm::vec2 m2 = octarine::ui::MeasureTtfFontText(provider, lbl, uiScale, hasNewline, effWrap, cache);
    if (cacheCap > 0 && m1.x >= 0.0F) {
      FuzzCheck(provider.MeasureCalls() == callsAfter1, "TextMeasureCache missed on immediate repeat lookup");
      FuzzCheck(m2.x == m1.x && m2.y == m1.y, "TextMeasureCache returned mismatched size on hit");
    }
    (void)callsBefore;

    // Exercise full MeasureTextLabel cascade (Atlas -> TTF -> Fallback).
    const glm::vec2 full = octarine::ui::MeasureTextLabel(provider, lbl, wrapOverride, uiScale, &cache);
    CheckNonNegativeFiniteSize(full, "MeasureTextLabel(TTF provider) returned non-finite or negative size");

    if (fdp.ConsumeBool()) {
      // Exercise duplicate-key update in TextMeasureCache::Insert.
      const octarine::ui::TextMeasureKeyView dupView{cfg.fontHandle,
                                                     cfg.fontGeneration,
                                                     octarine::ui::QuantizeFontBaseSizeKey(cfg.baseSizePx),
                                                     octarine::ui::QuantizeFontScaleKey(uiScale),
                                                     effWrap > 0 ? effWrap : 0,
                                                     effWrap > 0 || hasNewline,
                                                     lbl.fontId,
                                                     lbl.text};
      cache.Insert(dupView, lbl.fontId, lbl.text, {1.0F, 1.0F});
      cache.Insert(dupView, lbl.fontId, lbl.text, {2.0F, 2.0F});
    }
    if (fdp.ConsumeBool()) {
      provider.SetFontGeneration(cfg.fontGeneration + static_cast<std::uint64_t>(i + 1));
    }
    if (fdp.ConsumeBool()) {
      provider.SetBaseSizePx(ConsumeAdversarialFloat(fdp));
    }
    if (fdp.ConsumeBool()) {
      cache.Clear();
      FuzzCheck(cache.Size() == 0, "TextMeasureCache::Clear did not empty cache");
    }
  }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, const size_t size) {
  static const bool kLoggerSilenced = [] {
    Logger::Init();
    Logger::SetLevel("off");
    Logger::SetStdoutLevel("off");
    return true;
  }();
  (void)kLoggerSilenced;

  if (size == 0 || size > 16384) {
    return 0;
  }

  FuzzedDataProvider fdp(data, size);
  const uint8_t mode = fdp.ConsumeIntegralInRange<uint8_t>(0, 7);
  switch (mode) {
    case 0:
      FuzzKDTreeDenseOracle(fdp);
      break;
    case 1:
      FuzzCollisionResponseParallel(fdp);
      break;
    case 2:
      FuzzSparsePoolAndCollections(fdp);
      break;
    case 3:
      FuzzBinaryArchive(fdp);
      break;
    case 4:
      FuzzRenderPrimitives(fdp);
      break;
    case 5:
      FuzzMathAndTransforms(fdp);
      break;
    case 6:
      FuzzParticles(fdp);
      break;
    default:
      FuzzUILayoutMetrics(fdp);
      break;
  }
  return 0;
}
