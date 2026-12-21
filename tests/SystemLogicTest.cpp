// Checks for system logic + the Registry's system-dispatch plumbing. Part 1 unit-tests a real
// gameplay system's math by calling its functor directly (no Registry needed). Part 2 wires a
// system through Registry::RegisterSystem + Update to prove the query -> ForEach dispatch actually
// moves matching entities and skips non-matching ones. gtest-free; exit code = failed-check count.
// Registered with ctest as SystemLogicTest. Links the ECS core only.

#include <atomic>
#include <cmath>
#include <glm/glm.hpp>
#include <iostream>
#include <thread>

#include "Components/AnimationComponent.h"
#include "Components/LifetimeComponent.h"
#include "Components/ScaleComponent.h"
#include "Components/SpriteComponent.h"
#include "ECS/Query.h"  // full ComponentQuery definition for RegisterSystem dispatch
#include "ECS/Registry.h"
#include "Game/GameConfig.h"
#include "General/AngleUnit.h"
#include "General/Logger.h"
#include "General/Rotation2D.h"
#include "General/ThreadPool.h"
#include "Systems/AnimationSystem.h"
#include "Systems/LifetimeSystem.h"
#include "Systems/OffScreenDespawnSystem.h"
#include "Systems/VelocityIntegrationSystem.h"
#include "TestHarness.h"

using octarine::test::Check;
using octarine::test::CheckEq;

namespace {
struct Position {
  float x = 0.0f;
  float y = 0.0f;
};
struct Velocity {
  float dx = 0.0f;
  float dy = 0.0f;
};
}  // namespace

namespace {
constexpr float kQuarterTurn = 1.5707964F;  // pi/2

bool NearVec(const glm::vec2 got, const glm::vec2 want, const float eps = 1e-4F) {
  return std::fabs(got.x - want.x) < eps && std::fabs(got.y - want.y) < eps;
}

// The shared rotation helpers every pivot-aware consumer (transform propagation, collision,
// collider debug draw, the primitive renderer) is built on.
void CheckRotation2D() {
  using octarine::Rotation2D;

  std::cout << "[rotation2d] identity short-circuit and basic rotation\n";
  // FromRadians(0) must be *exactly* identity, not merely close: KDTreeCollisionSystem uses
  // IsIdentity() to skip the oriented narrowphase, and a 0.9999999 cosine would defeat it.
  const Rotation2D identity = Rotation2D::FromRadians(0.0);
  Check(identity.IsIdentity(), "zero radians resolves to exact identity");
  Check(identity.cos == 1.0F && identity.sin == 0.0F, "identity holds exact cos/sin");
  Check(!Rotation2D::FromRadians(kQuarterTurn).IsIdentity(), "a quarter turn is not identity");

  const Rotation2D quarter = Rotation2D::FromRadians(kQuarterTurn);
  Check(NearVec(octarine::Rotate({1.0F, 0.0F}, quarter), {0.0F, 1.0F}), "a quarter turn maps +x onto +y");
  Check(NearVec(octarine::Rotate({0.0F, 1.0F}, quarter), {-1.0F, 0.0F}), "a quarter turn maps +y onto -x");

  std::cout << "[rotation2d] rotation about an arbitrary centre\n";
  const glm::vec2 origin{10.0F, 10.0F};
  // The centre of rotation is the one fixed point, and it must be bit-exact — TransformSystem
  // relies on a child sitting on its parent's pivot not drifting frame over frame.
  Check(octarine::RotateAround(origin, origin, quarter) == origin, "the centre is a fixed point");
  Check(NearVec(octarine::RotateAround({11.0F, 10.0F}, origin, quarter), {10.0F, 11.0F}),
        "a point offset from the centre swings around it");
  const glm::vec2 arbitrary{3.0F, -7.0F};
  Check(octarine::RotateAround(arbitrary, origin, identity) == arbitrary, "identity leaves a point untouched");

  std::cout << "[rotation2d] enclosing AABB half-extents\n";
  const glm::vec2 half{4.0F, 2.0F};
  Check(octarine::RotatedHalfExtents(half, identity) == half, "an unrotated box encloses itself");
  Check(NearVec(octarine::RotatedHalfExtents(half, quarter), {2.0F, 4.0F}),
        "a quarter turn swaps the enclosing extents");
  // A 45-degree box needs a strictly larger AABB than either axis-aligned extent.
  const glm::vec2 diagonal = octarine::RotatedHalfExtents(half, Rotation2D::FromRadians(kQuarterTurn / 2.0F));
  Check(diagonal.x > half.x && diagonal.y > half.x, "a diagonal box grows its enclosing AABB");
}
}  // namespace

// AngleUnits is a boundary conversion, not a storage change: radians mode is the identity, and
// degrees mode round-trips without drifting.
void CheckAngleUnits() {
  using octarine::AngleUnit;
  using octarine::AngleUnits;

  // Checked before anything calls Set, so this is genuinely the unconfigured default.
  Check(AngleUnits::IsDegrees(), "degrees is the default unit");

  AngleUnits::Set(AngleUnit::Radians);
  Check(AngleUnits::ToRadians(kQuarterTurn) == kQuarterTurn, "radians mode passes authored values through");
  Check(AngleUnits::ToAuthored(kQuarterTurn) == kQuarterTurn, "radians mode passes stored values through");

  AngleUnits::Set(AngleUnit::Degrees);
  Check(std::fabs(AngleUnits::ToRadians(90.0F) - kQuarterTurn) < 1e-6F, "degrees mode converts 90 to pi/2");
  Check(std::fabs(AngleUnits::ToAuthored(kQuarterTurn) - 90.0F) < 1e-4F, "degrees mode converts pi/2 back to 90");
  Check(std::fabs(AngleUnits::ToAuthored(AngleUnits::ToRadians(137.5F)) - 137.5F) < 1e-3F,
        "degrees round-trip is stable");
}

OCTARINE_TEST_SUITE(SystemLogicTest) {
  CheckRotation2D();
  CheckAngleUnits();

  // Part 1 — real gameplay math: position advances by velocity * dt.
  {
    VelocityIntegrationSystem system;
    PositionComponent position(glm::vec2(0.0f, 0.0f));
    const RigidBodyComponent body(glm::vec2(3.0f, 4.0f));
    system(0.5f, position, body);
    Check(position.value.x == 1.5f, "VelocityIntegrationSystem advances x by velocity.x * dt");
    Check(position.value.y == 2.0f, "VelocityIntegrationSystem advances y by velocity.y * dt");
  }

  // Part 2 — dispatch plumbing: a registered system runs over matching entities on Update and
  // leaves non-matching entities untouched.
  {
    Registry registry;
    registry.RegisterSystem<Position, Velocity>([](Position& position, Velocity& velocity) {
      position.x += velocity.dx;
      position.y += velocity.dy;
    });

    const Entity moving = registry.CreateEntity();
    registry.AddComponent(moving, Position{0.0f, 0.0f});
    registry.AddComponent(moving, Velocity{2.0f, -1.0f});

    const Entity stationary = registry.CreateEntity();
    registry.AddComponent(stationary, Position{10.0f, 10.0f});  // no Velocity — must be skipped

    registry.Update(1.0f / 60.0f);

    Check(registry.GetComponent<Position>(moving).x == 2.0f && registry.GetComponent<Position>(moving).y == -1.0f,
          "system advanced the entity matching its full component query");
    Check(registry.GetComponent<Position>(stationary).x == 10.0f &&
              registry.GetComponent<Position>(stationary).y == 10.0f,
          "system skipped the entity missing a queried component");
  }

  // Part 3 — LifetimeSystem countdown and despawn.
  {
    std::cout << "[lifetime] LifetimeComponent counts down and queues despawn\n";
    Registry registry;
    registry.RegisterBulkSystem<LifetimeComponent>(LifetimeSystem());

    const Entity e1 = registry.CreateEntity();
    registry.AddComponent(e1, LifetimeComponent(1.0f));
    const Entity e2 = registry.CreateEntity();
    registry.AddComponent(e2, LifetimeComponent(0.2f));

    registry.Update(0.1f);
    Check(registry.IsAlive(e1), "entity 1 still alive after 0.1s");
    Check(registry.IsAlive(e2), "entity 2 still alive after 0.1s");
    Check(std::abs(registry.GetComponent<LifetimeComponent>(e1).remainingDuration - 0.9f) < 1e-4f,
          "remaining duration reduced");

    registry.Update(0.15f);
    Check(registry.IsAlive(e1), "entity 1 still alive after 0.25s total");
    Check(!registry.IsAlive(e2), "entity 2 despawned when remaining duration reached 0");
  }

  // Part 4 — AnimationSystem timer math and frame advancing.
  {
    std::cout << "[animation] AnimationSystem advances frames by integer floor without timer drift\n";
    AnimationSystem animSystem;
    SpriteComponent sprite;
    sprite.width = 32.0f;
    sprite.height = 32.0f;
    AnimationComponent anim;
    anim.numFrames = 10;
    anim.frameRateSpeed = 10;  // 10 FPS -> timePerFrame = 0.1s
    anim.currentFrame = 0;
    anim.frameTimer = 0.0f;
    anim.shouldLoop = true;

    // Advance 0.16s: 1.6 frames elapsed. With truncation, exactly 1 frame advances (currentFrame = 1),
    // and remaining timer retains the 0.06s remainder.
    animSystem(0.16f, sprite, anim);
    Check(anim.currentFrame == 1, "0.16s at 10 FPS advances exactly 1 frame");
    Check(std::abs(anim.frameTimer - 0.06f) < 1e-4f, "remaining frameTimer retains 0.06s remainder");
    Check(sprite.srcRect.x == 32.0f, "srcRect.x aligns to frame 1");
  }

  // Part 5 — OffScreenDespawnSystem with negative scale (mirrored sprite).
  {
    std::cout << "[offscreen] OffScreenDespawnSystem handles mirrored/negative scales without premature despawn\n";
    Registry registry;
    GameConfig config;
    config.windowWidth = 800;
    config.windowHeight = 600;
    config.playableAreaWidth = 800;
    config.playableAreaHeight = 600;
    registry.Set<GameConfig>(config);

    registry.RegisterParallelSystem<PositionComponent, SpriteComponent, Opt<GlobalTransformComponent>,
                                    Opt<ScaleComponent>, Opt<CameraFollowComponent>>(OffScreenDespawnSystem());

    // Entity near left edge (x = 20), width = 64, mirrored scale x = -1.0.
    // Screen bounds [0, 800]. Sprite occupies x in [-44, 20]. Partially visible on screen!
    const Entity mirroredOnScreen = registry.CreateEntity();
    SpriteComponent spriteOnScreen;
    spriteOnScreen.width = 64.0f;
    spriteOnScreen.height = 64.0f;
    registry.AddComponent(mirroredOnScreen, PositionComponent(glm::vec2(20.0f, 100.0f)));
    registry.AddComponent(mirroredOnScreen, ScaleComponent(glm::vec2(-1.0f, 1.0f)));
    registry.AddComponent(mirroredOnScreen, spriteOnScreen);

    // Entity truly offscreen left: x = -10, width = 64, scale x = -1.0.
    // Sprite occupies x in [-74, -10]. Completely < 0! Must despawn.
    const Entity mirroredOffScreen = registry.CreateEntity();
    registry.AddComponent(mirroredOffScreen, PositionComponent(glm::vec2(-10.0f, 100.0f)));
    registry.AddComponent(mirroredOffScreen, ScaleComponent(glm::vec2(-1.0f, 1.0f)));
    registry.AddComponent(mirroredOffScreen, spriteOnScreen);

    registry.Update(0.016f);

    Check(registry.IsAlive(mirroredOnScreen), "partially visible mirrored sprite at x=20 is NOT despawned");
    Check(!registry.IsAlive(mirroredOffScreen), "fully offscreen mirrored sprite at x=-10 IS despawned");
    registry.ValidateInvariants();
  }

  // Part 6 - RegisterParallelSystem with Opt<T> and custom serialBelowEntities threshold.
  {
    Registry registry;
    const Entity withScale = registry.CreateEntityWithBundle(PositionComponent(glm::vec2(1.0f, 2.0f)),
                                                             ScaleComponent(glm::vec2(3.0f, 4.0f)));
    const Entity withoutScale = registry.CreateEntityWithBundle(PositionComponent(glm::vec2(5.0f, 6.0f)));

    registry.RegisterParallelSystem<PositionComponent, Opt<ScaleComponent>>(
        [](PositionComponent& pos, const ScaleComponent* scale) {
          if (scale != nullptr) {
            pos.value.x *= scale->value.x;
            pos.value.y *= scale->value.y;
          } else {
            pos.value.x += 10.0f;
          }
        },
        1024);

    registry.Update(0.016f);
    CheckEq(registry.GetComponent<PositionComponent>(withScale).value.x, 3.0f,
            "RegisterParallelSystem Opt<T> yields non-null pointer when component present");
    CheckEq(registry.GetComponent<PositionComponent>(withoutScale).value.x, 15.0f,
            "RegisterParallelSystem Opt<T> yields nullptr when component absent");
  }

  // ThreadPool ring-buffer resize and Logger Lua coverage
  {
    constexpr int kJobCount = 128;
    std::atomic<int> completed{0};
    for (int i = 0; i < kJobCount; ++i) {
      ThreadPool::Instance().Submit([&completed] { completed.fetch_add(1, std::memory_order_relaxed); });
    }
    while (completed.load(std::memory_order_relaxed) < kJobCount) {
      std::this_thread::yield();
    }
    CheckEq(completed.load(), kJobCount, "All ThreadPool jobs completed after ring buffer growth");

    Logger::WarnLua("test warning message");
#ifndef OCTARINE_SHIPPED
    Logger::InfoLua("test info message");
#endif
  }

  return octarine::test::Result();
}
