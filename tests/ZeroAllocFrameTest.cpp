#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <memory>
#include <new>

#include "Components/CameraComponents.h"
#include "Components/GlobalTransformComponent.h"
#include "Components/ParticleEmitterAttachment.h"
#include "Components/PivotComponent.h"
#include "Components/PositionComponent.h"
#include "Components/RigidBodyComponent.h"
#include "Components/RotationComponent.h"
#include "Components/ScaleComponent.h"
#include "ECS/CommandBuffer.h"
#include "ECS/Context.h"
#include "ECS/Query.h"
#include "ECS/Registry.h"
#include "EventBus/EventBus.h"
#include "Game/EngineContext.h"
#include "Game/EngineOptions.h"
#include "Game/GameConfig.h"
#include "General/ThreadPool.h"
#include "Renderer/RenderQueue.h"
#include "Systems/ParticleSimulationSystem.h"
#include "Systems/Particles/ParticleEffectDef.h"
#include "Systems/Particles/ParticleTypes.h"
#include "Systems/Particles/ParticleWorld.h"
#include "Systems/RenderParticleSystem.h"
#include "Systems/TransformSystem.h"
#include "Systems/VelocityIntegrationSystem.h"
#include "TestHarness.h"

using octarine::test::Check;
using octarine::test::CheckEq;

// ============================================================================
// Allocation Tracking Hooks
// ============================================================================

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define OCTARINE_HAS_SANITIZER 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || __has_feature(memory_sanitizer)
#define OCTARINE_HAS_SANITIZER 1
#endif
#endif

#if !defined(OCTARINE_HAS_SANITIZER)
namespace {

std::atomic<bool>& TrackAllocations() noexcept {
  static constinit std::atomic<bool> flag{false};
  return flag;
}

std::atomic<uint64_t>& AllocationCount() noexcept {
  static constinit std::atomic<uint64_t> count{0};
  return count;
}

std::atomic<uint64_t>& AllocatedBytes() noexcept {
  static constinit std::atomic<uint64_t> bytes{0};
  return bytes;
}

}  // namespace

// NOLINTBEGIN(cppcoreguidelines-no-malloc) -- global operator new/delete overrides require malloc/free
void* operator new(std::size_t size) {
  if (TrackAllocations().load(std::memory_order_relaxed)) {
    AllocationCount().fetch_add(1, std::memory_order_relaxed);
    AllocatedBytes().fetch_add(size, std::memory_order_relaxed);
  }
  void* ptr = std::malloc(size);
  if (!ptr) throw std::bad_alloc();
  return ptr;
}

void* operator new[](std::size_t size) {
  if (TrackAllocations().load(std::memory_order_relaxed)) {
    AllocationCount().fetch_add(1, std::memory_order_relaxed);
    AllocatedBytes().fetch_add(size, std::memory_order_relaxed);
  }
  void* ptr = std::malloc(size);
  if (!ptr) throw std::bad_alloc();
  return ptr;
}

void* operator new(std::size_t size, std::align_val_t al) {
  if (TrackAllocations().load(std::memory_order_relaxed)) {
    AllocationCount().fetch_add(1, std::memory_order_relaxed);
    AllocatedBytes().fetch_add(size, std::memory_order_relaxed);
  }
  void* ptr = nullptr;
#if defined(_WIN32)
  ptr = _aligned_malloc(size, static_cast<size_t>(al));
#else
  if (posix_memalign(&ptr, static_cast<size_t>(al), size) != 0) {
    ptr = nullptr;
  }
#endif
  if (!ptr) throw std::bad_alloc();
  return ptr;
}

void* operator new[](std::size_t size, std::align_val_t al) { return ::operator new(size, al); }

void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
  if (TrackAllocations().load(std::memory_order_relaxed)) {
    AllocationCount().fetch_add(1, std::memory_order_relaxed);
    AllocatedBytes().fetch_add(size, std::memory_order_relaxed);
  }
  return std::malloc(size);
}

void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
  if (TrackAllocations().load(std::memory_order_relaxed)) {
    AllocationCount().fetch_add(1, std::memory_order_relaxed);
    AllocatedBytes().fetch_add(size, std::memory_order_relaxed);
  }
  return std::malloc(size);
}

void operator delete(void* ptr) noexcept { std::free(ptr); }

void operator delete[](void* ptr) noexcept { std::free(ptr); }

void operator delete(void* ptr, std::size_t) noexcept { std::free(ptr); }

void operator delete[](void* ptr, std::size_t) noexcept { std::free(ptr); }

void operator delete(void* ptr, std::align_val_t) noexcept {
#if defined(_WIN32)
  _aligned_free(ptr);
#else
  std::free(ptr);
#endif
}

void operator delete[](void* ptr, std::align_val_t al) noexcept { ::operator delete(ptr, al); }

void operator delete(void* ptr, std::size_t, std::align_val_t al) noexcept { ::operator delete(ptr, al); }

void operator delete[](void* ptr, std::size_t, std::align_val_t al) noexcept { ::operator delete(ptr, al); }
// NOLINTEND(cppcoreguidelines-no-malloc)
#endif

namespace {

void BeginAllocGate() noexcept {
#if !defined(OCTARINE_HAS_SANITIZER)
  AllocationCount().store(0);
  AllocatedBytes().store(0);
  TrackAllocations().store(true);
#endif
}

void EndAllocGateAndAssert(const char* countMsg, const char* bytesMsg) {
#if !defined(OCTARINE_HAS_SANITIZER)
  TrackAllocations().store(false);
  CheckEq(AllocationCount().load(), uint64_t{0}, countMsg);
  CheckEq(AllocatedBytes().load(), uint64_t{0}, bytesMsg);
#else
  std::cout << "[ZeroAllocFrameTest] Skipping allocation assertions under sanitizer instrumentation\n";
  Check(true, countMsg);
  static_cast<void>(bytesMsg);
#endif
}

void RunEcsSteadyStateTest() {
  Registry registry;
  auto bus = std::make_unique<EventBus>();
  EngineContext ctx;
  ctx.eventBus = bus.get();
  registry.Set<EngineContext>(ctx);

  auto vel = registry.RegisterParallelSystem<PositionComponent, RigidBodyComponent>(VelocityIntegrationSystem{});
  auto trans = registry.RegisterBulkSystem<GlobalTransformComponent>(TransformSystem{});
  registry.Order(trans).After(vel);

  // Spawn 1000 steady-state simulation entities across multiple chunks
  constexpr int kNumEntities = 1000;
  for (int i = 0; i < kNumEntities; ++i) {
    const Entity e = registry.CreateEntity();
    registry.AddComponent(e, PositionComponent{glm::vec2(static_cast<float>(i), 10.0f)});
    registry.AddComponent(e, RigidBodyComponent{glm::vec2(1.5f, -0.5f)});
    registry.AddComponent(e, GlobalTransformComponent{});
    registry.AddComponent(e, ScaleComponent{glm::vec2(1.0f, 1.0f)});
    registry.AddComponent(e, RotationComponent{0.0f});
    registry.AddComponent(e, PivotComponent{glm::vec2(0.5f, 0.5f)});
  }

  // Preallocate CommandBuffer
  CommandBuffer cmd(2048);

  // Standalone query handle for chunk iteration test
  auto query = registry.CreateQuery<PositionComponent, RigidBodyComponent>();

  // Warmup frame (Tick 0): initializes queries, builds system execution DAG, populates scratch work vectors
  const float dt = 1.0f / 60.0f;
  registry.Update(dt);
  query->Update();

  // Warmup CommandBuffer
  for (int i = 0; i < 50; ++i) {
    cmd.EmplaceBlam(Entity{static_cast<EcsId>(i)});
  }
  cmd.Clear();

  BeginAllocGate();

  // Run 100 steady-state frames
  constexpr int kSteadyStateFrames = 100;
  for (int frame = 0; frame < kSteadyStateFrames; ++frame) {
    // 1. Full registry update (Velocity integration + Transform resolution across all chunks)
    registry.Update(dt);

    // 2. Direct archetype chunk query iteration
    query->ForEach([](Entity, PositionComponent& pos, const RigidBodyComponent&) { pos.value.x += 0.001f; });

    // 3. CommandBuffer record and clear within capacity
    for (int i = 0; i < 50; ++i) {
      cmd.EmplaceBlam(Entity{static_cast<EcsId>(i + 5000)});
    }
    cmd.Clear();
  }

  EndAllocGateAndAssert("Steady-state frames must perform 0 heap allocations",
                        "Steady-state frames must allocate 0 heap bytes");
}

octarine::particles::ParticleEffectDef MakeZeroAllocBaseEffect() {
  using namespace octarine::particles;
  ParticleEffectDef def = ParticleEffectDef::MakeDefault();
  def.layerCount = 2U;

  // Layer 0: 2D attracted wisps
  EmitterLayerDef& l0 = def.layers[0];
  l0.shapeType = EmitShapeType::Box;
  l0.shapeWidth = 800.0F;
  l0.shapeHeight = 400.0F;
  l0.lifetime = {10.0F, 10.0F};
  l0.speed = {15.0F, 45.0F};
  l0.drag = 1.5F;
  l0.attractorMask = 0x01U;
  l0.size = {4.0F, 6.0F};
  l0.layer = 6;
  l0.blendMode = octarine::BlendMode::Add;

  // Layer 1: 2.5D bouncing shards with ground shadows
  EmitterLayerDef& l1 = def.layers[1];
  l1.shapeType = EmitShapeType::Circle;
  l1.shapeRadius = 220.0F;
  l1.lifetime = {10.0F, 10.0F};
  l1.speed = {10.0F, 40.0F};
  l1.drag = 1.2F;
  l1.hasHeight = true;
  l1.drawShadow = true;
  l1.initialZ = {8.0F, 24.0F};
  l1.initialVz = {40.0F, 120.0F};
  l1.gravityZ = -320.0F;
  l1.restitution = 0.55F;
  l1.groundFriction = 0.85F;
  l1.size = {4.0F, 6.0F};
  l1.layer = 3;
  l1.blendMode = octarine::BlendMode::Blend;
  return def;
}

octarine::particles::ParticleEffectDef MakeZeroAllocBurstEffect() {
  using namespace octarine::particles;
  ParticleEffectDef def = ParticleEffectDef::MakeDefault();
  def.layerCount = 2U;

  EmitterLayerDef& l0 = def.layers[0];
  l0.burstCount = 8U;
  l0.emissionRate = 30.0F;
  l0.lifetime = {0.25F, 0.35F};
  l0.speed = {20.0F, 60.0F};
  l0.drag = 2.0F;
  l0.attractorMask = 0x01U;
  l0.size = {3.0F, 5.0F};
  l0.layer = 6;

  EmitterLayerDef& l1 = def.layers[1];
  l1.burstCount = 8U;
  l1.lifetime = {0.25F, 0.35F};
  l1.speed = {15.0F, 50.0F};
  l1.hasHeight = true;
  l1.drawShadow = true;
  l1.initialZ = {6.0F, 14.0F};
  l1.initialVz = {50.0F, 100.0F};
  l1.gravityZ = -400.0F;
  l1.restitution = 0.5F;
  l1.size = {3.0F, 5.0F};
  l1.layer = 3;
  return def;
}

void RunParticleSteadyStateTest() {
  using namespace octarine::particles;

  Registry registry;
  auto bus = std::make_unique<EventBus>();
  EngineContext engCtx{};
  engCtx.eventBus = bus.get();
  registry.Set<EngineContext>(engCtx);

  GameConfig config{};
  config.windowWidth = 1280;
  config.windowHeight = 720;
  registry.Set<GameConfig>(config);

  CameraComponent cam{};
  cam.viewport = {0.0F, 0.0F, 1280.0F, 720.0F};
  cam.zoom = 1.0F;
  registry.Set<CameraComponent>(cam);

  const float dt = 1.0F / 60.0F;
  FrameTimingState timing{};
  timing.frameDt = dt;
  timing.simClockDt = dt;
  registry.Set<FrameTimingState>(timing);

  auto& queue = registry.Set<RenderQueue>(RenderQueue(256U));
  queue.SetLayerYSort(3U, true, 16.0F);
  queue.SetLayerYSort(6U, false);

  auto& world = registry.Set<ParticleWorld>(ParticleWorld(32U, 16U));
  world.SetSeed(20260417U);

  const EffectId baseFx = world.Effects().UpsertEffect("zero_alloc_base", MakeZeroAllocBaseEffect());
  const EffectId burstFx = world.Effects().UpsertEffect("zero_alloc_burst", MakeZeroAllocBurstEffect());

  AttractorDesc attr{};
  attr.x = 640.0F;
  attr.y = 360.0F;
  attr.strength = 120.0F;
  attr.tangentStrength = 80.0F;
  attr.radius = 500.0F;
  attr.channelMask = 0x01U;
  static_cast<void>(world.AddAttractor(attr));

  // Attach a continuous emitter to exercise ParticleWorld::SyncAttachments under the zero-alloc gate.
  const Entity attachedEntity = registry.CreateEntity();
  registry.AddComponent(attachedEntity, PositionComponent{glm::vec2(640.0F, 360.0F)});
  static_cast<void>(world.Attach(registry, attachedEntity, burstFx, 0.0F, 0.0F));

  // Seed 2,000 persistent active particles (1,000 2D attracted + 1,000 2.5D shadowed).
  BurstParams seedParams{};
  seedParams.x = 640.0F;
  seedParams.y = 360.0F;
  seedParams.explicitCount = 1000U;
  static_cast<void>(world.Burst(baseFx, seedParams));

  ParticleSimulationSystem particleSim;
  RenderParticleSystem particleRender;
  ContextFacade pCtx(&registry, dt, nullptr, nullptr);

  BurstParams liveBurst{};
  liveBurst.x = 600.0F;
  liveBurst.y = 360.0F;

  BurstParams queuedBurst{};
  queuedBurst.x = 680.0F;
  queuedBurst.y = 360.0F;

  // Warmup frames initialize shared quad index static, attachment query, and RenderQueue sort scratch.
  static_cast<void>(ParticleWorld::SharedQuadIndices());
  for (int w = 0; w < 2; ++w) {
    queue.Clear();
    static_cast<void>(world.Burst(burstFx, liveBurst));
    world.EnqueueBurst(burstFx, queuedBurst);
    particleSim(pCtx);
    particleRender(pCtx);
    queue.Sort();
  }

  Check(world.ActiveParticleCount() >= 2000U, "Particle zero-alloc test starts with >= 2,000 active particles");
  Check(world.ActiveHeightBlockCount() > 0U, "Particle zero-alloc test exercises 2.5D shadowed height blocks");
  Check(queue.Size() > 0U, "Particle zero-alloc warmup emits PARTICLE_BATCH render commands");

  BeginAllocGate();

  constexpr int kParticleFrames = 100;
  std::uint32_t totalBatches = 0U;
  for (int frame = 0; frame < kParticleFrames; ++frame) {
    queue.Clear();
    static_cast<void>(world.Burst(burstFx, liveBurst));
    world.EnqueueBurst(burstFx, queuedBurst);
    particleSim(pCtx);
    particleRender(pCtx);
    queue.Sort();
    totalBatches += static_cast<std::uint32_t>(queue.Size());
  }

  EndAllocGateAndAssert("Particle steady-state frames (2k active + 2.5D shadows + bursts) must perform 0 heap allocs",
                        "Particle steady-state frames (2k active + 2.5D shadows + bursts) must allocate 0 heap bytes");

  Check(world.ActiveParticleCount() >= 2000U, "Particle steady-state maintains >= 2,000 active particles");
  Check(totalBatches >= static_cast<std::uint32_t>(kParticleFrames),
        "Particle steady-state submits coalesced PARTICLE_BATCH commands every frame");
  CheckEq(world.DroppedBursts(), 0U, "Particle steady-state drops 0 queued bursts");
  CheckEq(world.DroppedQuads(), 0U, "Particle steady-state drops 0 rendered quads");
  registry.ValidateInvariants();
}

}  // namespace

// ============================================================================
// Main Steady-State Simulation Test
// ============================================================================

int main() {
  try {
    ThreadPool::SetForceSerial(true);

    RunEcsSteadyStateTest();
    RunParticleSteadyStateTest();

    return octarine::test::ReportSummary("ZeroAllocFrameTest");
  } catch (const std::exception& ex) {
    std::cerr << "ZeroAllocFrameTest unhandled exception: " << ex.what() << "\n";
    return 1;
  } catch (...) {
    std::cerr << "ZeroAllocFrameTest unhandled unknown exception\n";
    return 1;
  }
}
