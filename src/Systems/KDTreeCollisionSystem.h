#pragma once

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <tuple>
#include <utility>
#include <vector>

#include "Components/BoxColliderComponent.h"
#include "Components/CapsuleColliderComponent.h"
#include "Components/CircleColliderComponent.h"
#include "Components/EntityMaskComponent.h"
#include "Components/GlobalTransformComponent.h"
#include "Components/LineColliderComponent.h"
#include "Components/TriangleColliderComponent.h"
#include "ECS/Entity.h"
#include "ECS/Query.h"
#include "ECS/Registry.h"
#include "EventBus/EventBus.h"
#include "Events/CollisionBatchEvent.h"
#include "Events/CollisionExitBatchEvent.h"
#include "Game/EngineContext.h"
#include "Game/GameConfig.h"
#include "General/PerfUtils.h"
#include "General/Rotation2D.h"
#include "General/ThreadPool.h"

constexpr int kMaxDimensions = 2;
constexpr int kMaxRecursionDepth = 64;
constexpr int kBruteforceCutoff = 32;

enum class ColliderShape : uint8_t {
  Box = 0,
  Circle = 1,
  Capsule = 2,
  Triangle = 3,
  Line = 4,
};

inline bool IsFiniteFloat(const float f) noexcept { return (std::bit_cast<uint32_t>(f) & 0x7F800000U) < 0x7F800000U; }

namespace octarine::collision {

[[nodiscard]] inline float Cross2D(const glm::vec2 u, const glm::vec2 v) { return u.x * v.y - u.y * v.x; }

[[nodiscard]] inline float PointSegmentDistanceSq(const glm::vec2 p, const glm::vec2 a, const glm::vec2 b) {
  const glm::dvec2 dp{p.x, p.y};
  const glm::dvec2 da{a.x, a.y};
  const glm::dvec2 db{b.x, b.y};
  const glm::dvec2 ab = db - da;
  const double lenSq = glm::dot(ab, ab);
  double t = 0.0;
  if (lenSq > 1e-12) {
    t = std::clamp(glm::dot(dp - da, ab) / lenSq, 0.0, 1.0);
  }
  const glm::dvec2 diff = dp - (da + ab * t);
  return static_cast<float>(glm::dot(diff, diff));
}

[[nodiscard]] inline bool OppositeSigns(const double a, const double b) {
  return (a > 0.0 && b < 0.0) || (a < 0.0 && b > 0.0);
}

[[nodiscard]] inline bool SegmentsStrictlyCross(const glm::vec2 a1, const glm::vec2 a2, const glm::vec2 b1,
                                                const glm::vec2 b2) {
  const auto crossD = [](const glm::dvec2 u, const glm::dvec2 v) { return u.x * v.y - u.y * v.x; };
  const glm::dvec2 da{static_cast<double>(a2.x) - a1.x, static_cast<double>(a2.y) - a1.y};
  const glm::dvec2 db{static_cast<double>(b2.x) - b1.x, static_cast<double>(b2.y) - b1.y};
  const double d1 = crossD(db, glm::dvec2{static_cast<double>(a1.x) - b1.x, static_cast<double>(a1.y) - b1.y});
  const double d2 = crossD(db, glm::dvec2{static_cast<double>(a2.x) - b1.x, static_cast<double>(a2.y) - b1.y});
  const double d3 = crossD(da, glm::dvec2{static_cast<double>(b1.x) - a1.x, static_cast<double>(b1.y) - a1.y});
  const double d4 = crossD(da, glm::dvec2{static_cast<double>(b2.x) - a1.x, static_cast<double>(b2.y) - a1.y});
  return OppositeSigns(d1, d2) && OppositeSigns(d3, d4);
}

[[nodiscard]] inline float SegmentSegmentDistanceSq(const glm::vec2 a1, const glm::vec2 a2, const glm::vec2 b1,
                                                    const glm::vec2 b2) {
  if (SegmentsStrictlyCross(a1, a2, b1, b2)) return 0.0f;
  return std::min({PointSegmentDistanceSq(a1, b1, b2), PointSegmentDistanceSq(a2, b1, b2),
                   PointSegmentDistanceSq(b1, a1, a2), PointSegmentDistanceSq(b2, a1, a2)});
}

[[nodiscard]] inline float PointAabbDistanceSq(const glm::vec2 p, const float hx, const float hy) {
  const float dx = std::max(std::abs(p.x) - hx, 0.0f);
  const float dy = std::max(std::abs(p.y) - hy, 0.0f);
  return dx * dx + dy * dy;
}

[[nodiscard]] inline float SegmentAabbDistanceSq(const glm::vec2 p1, const glm::vec2 p2, const float hx,
                                                 const float hy) {
  if (PointAabbDistanceSq(p1, hx, hy) == 0.0f || PointAabbDistanceSq(p2, hx, hy) == 0.0f) {
    return 0.0f;
  }
  const glm::vec2 c0{-hx, -hy};
  const glm::vec2 c1{hx, -hy};
  const glm::vec2 c2{hx, hy};
  const glm::vec2 c3{-hx, hy};
  return std::min({SegmentSegmentDistanceSq(p1, p2, c0, c1), SegmentSegmentDistanceSq(p1, p2, c1, c2),
                   SegmentSegmentDistanceSq(p1, p2, c2, c3), SegmentSegmentDistanceSq(p1, p2, c3, c0)});
}

[[nodiscard]] inline double Cross2DDouble(const glm::dvec2 u, const glm::dvec2 v) { return u.x * v.y - u.y * v.x; }

inline constexpr double kDegenerateTriAreaEps = 1e-12;

[[nodiscard]] inline bool PointInTriangle(const glm::vec2 p, const glm::vec2 v0, const glm::vec2 v1,
                                          const glm::vec2 v2) {
  const glm::dvec2 dp{p.x, p.y};
  const glm::dvec2 d0{v0.x, v0.y};
  const glm::dvec2 d1v{v1.x, v1.y};
  const glm::dvec2 d2v{v2.x, v2.y};
  if (std::abs(Cross2DDouble(d1v - d0, d2v - d0)) <= kDegenerateTriAreaEps) {
    return PointSegmentDistanceSq(p, v0, v1) == 0.0f || PointSegmentDistanceSq(p, v1, v2) == 0.0f ||
           PointSegmentDistanceSq(p, v2, v0) == 0.0f;
  }
  const double d1 = Cross2DDouble(d1v - d0, dp - d0);
  const double d2 = Cross2DDouble(d2v - d1v, dp - d1v);
  const double d3 = Cross2DDouble(d0 - d2v, dp - d2v);
  const bool hasNeg = (d1 < 0.0) || (d2 < 0.0) || (d3 < 0.0);
  const bool hasPos = (d1 > 0.0) || (d2 > 0.0) || (d3 > 0.0);
  return !(hasNeg && hasPos);
}

[[nodiscard]] inline float SegmentTriangleDistanceSq(const glm::vec2 p1, const glm::vec2 p2, const glm::vec2 v0,
                                                     const glm::vec2 v1, const glm::vec2 v2) {
  if (PointInTriangle(p1, v0, v1, v2) || PointInTriangle(p2, v0, v1, v2)) {
    return 0.0f;
  }
  return std::min({SegmentSegmentDistanceSq(p1, p2, v0, v1), SegmentSegmentDistanceSq(p1, p2, v1, v2),
                   SegmentSegmentDistanceSq(p1, p2, v2, v0)});
}

[[nodiscard]] inline glm::dvec2 ProjectTriangle(const glm::vec2 v0, const glm::vec2 v1, const glm::vec2 v2,
                                                const glm::dvec2 axis) {
  const double p0 = glm::dot(glm::dvec2{v0.x, v0.y}, axis);
  const double p1 = glm::dot(glm::dvec2{v1.x, v1.y}, axis);
  const double p2 = glm::dot(glm::dvec2{v2.x, v2.y}, axis);
  return {std::min({p0, p1, p2}), std::max({p0, p1, p2})};
}

[[nodiscard]] inline bool IntervalsOverlap(const glm::dvec2 a, const glm::dvec2 b) { return a.y >= b.x && b.y >= a.x; }

[[nodiscard]] inline bool SeparatedByEdge(const glm::vec2 e0, const glm::vec2 e1, const glm::vec2 a0,
                                          const glm::vec2 a1, const glm::vec2 a2, const glm::vec2 b0,
                                          const glm::vec2 b1, const glm::vec2 b2) {
  const glm::dvec2 edge{static_cast<double>(e1.x) - e0.x, static_cast<double>(e1.y) - e0.y};
  if (glm::dot(edge, edge) <= 1e-12) return false;
  const glm::dvec2 axis{-edge.y, edge.x};
  return !IntervalsOverlap(ProjectTriangle(a0, a1, a2, axis), ProjectTriangle(b0, b1, b2, axis));
}

[[nodiscard]] inline bool TrianglesIntersect(const glm::vec2 a0, const glm::vec2 a1, const glm::vec2 a2,
                                             const glm::vec2 b0, const glm::vec2 b1, const glm::vec2 b2) {
  const double areaA =
      std::abs(Cross2DDouble(glm::dvec2{static_cast<double>(a1.x) - a0.x, static_cast<double>(a1.y) - a0.y},
                             glm::dvec2{static_cast<double>(a2.x) - a0.x, static_cast<double>(a2.y) - a0.y}));
  if (areaA <= kDegenerateTriAreaEps) {
    return SegmentTriangleDistanceSq(a0, a1, b0, b1, b2) == 0.0f ||
           SegmentTriangleDistanceSq(a1, a2, b0, b1, b2) == 0.0f ||
           SegmentTriangleDistanceSq(a2, a0, b0, b1, b2) == 0.0f;
  }
  const double areaB =
      std::abs(Cross2DDouble(glm::dvec2{static_cast<double>(b1.x) - b0.x, static_cast<double>(b1.y) - b0.y},
                             glm::dvec2{static_cast<double>(b2.x) - b0.x, static_cast<double>(b2.y) - b0.y}));
  if (areaB <= kDegenerateTriAreaEps) {
    return SegmentTriangleDistanceSq(b0, b1, a0, a1, a2) == 0.0f ||
           SegmentTriangleDistanceSq(b1, b2, a0, a1, a2) == 0.0f ||
           SegmentTriangleDistanceSq(b2, b0, a0, a1, a2) == 0.0f;
  }
  return !SeparatedByEdge(a0, a1, a0, a1, a2, b0, b1, b2) && !SeparatedByEdge(a1, a2, a0, a1, a2, b0, b1, b2) &&
         !SeparatedByEdge(a2, a0, a0, a1, a2, b0, b1, b2) && !SeparatedByEdge(b0, b1, a0, a1, a2, b0, b1, b2) &&
         !SeparatedByEdge(b1, b2, a0, a1, a2, b0, b1, b2) && !SeparatedByEdge(b2, b0, a0, a1, a2, b0, b1, b2);
}

[[nodiscard]] inline bool ObbTriangleSeparatedOnAxis(const glm::vec2 obbCenter, const glm::vec2 obbHalf,
                                                     const glm::vec2 ax0, const glm::vec2 ax1, const glm::vec2 v0,
                                                     const glm::vec2 v1, const glm::vec2 v2, const glm::dvec2 axis) {
  if (glm::dot(axis, axis) <= 1e-12) return false;
  const double cProj = glm::dot(glm::dvec2{obbCenter.x, obbCenter.y}, axis);
  const double rProj = static_cast<double>(obbHalf.x) * std::abs(glm::dot(glm::dvec2{ax0.x, ax0.y}, axis)) +
                       static_cast<double>(obbHalf.y) * std::abs(glm::dot(glm::dvec2{ax1.x, ax1.y}, axis));
  return !IntervalsOverlap({cProj - rProj, cProj + rProj}, ProjectTriangle(v0, v1, v2, axis));
}

[[nodiscard]] inline bool ObbTriangleIntersects(const glm::vec2 obbCenter, const glm::vec2 obbHalf,
                                                const octarine::Rotation2D obbRot, const glm::vec2 v0,
                                                const glm::vec2 v1, const glm::vec2 v2) {
  const glm::vec2 ax0{obbRot.cos, obbRot.sin};
  const glm::vec2 ax1{-obbRot.sin, obbRot.cos};
  const glm::dvec2 e0{static_cast<double>(v1.x) - v0.x, static_cast<double>(v1.y) - v0.y};
  const glm::dvec2 e1{static_cast<double>(v2.x) - v1.x, static_cast<double>(v2.y) - v1.y};
  const glm::dvec2 e2{static_cast<double>(v0.x) - v2.x, static_cast<double>(v0.y) - v2.y};
  return !ObbTriangleSeparatedOnAxis(obbCenter, obbHalf, ax0, ax1, v0, v1, v2, {ax0.x, ax0.y}) &&
         !ObbTriangleSeparatedOnAxis(obbCenter, obbHalf, ax0, ax1, v0, v1, v2, {ax1.x, ax1.y}) &&
         !ObbTriangleSeparatedOnAxis(obbCenter, obbHalf, ax0, ax1, v0, v1, v2, {-e0.y, e0.x}) &&
         !ObbTriangleSeparatedOnAxis(obbCenter, obbHalf, ax0, ax1, v0, v1, v2, {-e1.y, e1.x}) &&
         !ObbTriangleSeparatedOnAxis(obbCenter, obbHalf, ax0, ax1, v0, v1, v2, {-e2.y, e2.x});
}

}  // namespace octarine::collision

struct Box {
  Entity entity{};
  uint32_t entityMask{0};
  uint32_t collisionMask{0};
  // AABB enclosing the world-space shape — used by the median-cut broadphase.
  float minX{0.0f};
  float minY{0.0f};
  float maxX{0.0f};
  float maxY{0.0f};
  // Shape narrowphase payload:
  //   - Box:      (cx, cy) = center, (hx, hy) = half-extents, rot = orientation
  //   - Circle:   (cx, cy) = center, (hx, hy) = center, rot.cos = radius
  //   - Capsule:  (cx, cy) = start,  (hx, hy) = end,    rot.cos = radius
  //   - Line:     (cx, cy) = start,  (hx, hy) = end,    rot.cos = 0
  //   - Triangle: (cx, cy) = v0,     (hx, hy) = v1,     (rot.cos, rot.sin) = v2
  float cx{0.0f};
  float cy{0.0f};
  float hx{0.0f};
  float hy{0.0f};
  octarine::Rotation2D rot{};
  ColliderShape shape{ColliderShape::Box};

  [[nodiscard]] bool IsCapsuleLike() const {
    return shape == ColliderShape::Circle || shape == ColliderShape::Capsule || shape == ColliderShape::Line;
  }

  [[nodiscard]] bool intersectsInDimension(const Box& other, const int dim) const {
    if (dim == 0) return maxX >= other.minX && minX <= other.maxX;
    if (dim == 1) return maxY >= other.minY && minY <= other.maxY;
    return false;
  }

  // SAT on the 4 face normals of two OBBs. Only invoked when at least one box is rotated;
  // axis-aligned pairs short-circuit on the AABB check above.
  [[nodiscard]] bool obbIntersects(const Box& other) const {
    const double ax0 = rot.cos, ay0 = rot.sin;
    const double ax1 = -rot.sin, ay1 = rot.cos;
    const double bx0 = other.rot.cos, by0 = other.rot.sin;
    const double bx1 = -other.rot.sin, by1 = other.rot.cos;
    const double dx = static_cast<double>(other.cx) - cx;
    const double dy = static_cast<double>(other.cy) - cy;

    const double axes[4][2] = {{ax0, ay0}, {ax1, ay1}, {bx0, by0}, {bx1, by1}};
    return std::ranges::all_of(axes, [&](const auto& axis) {
      const double ux = axis[0];
      const double uy = axis[1];
      const double aProj = static_cast<double>(hx) * std::abs(ax0 * ux + ay0 * uy) +
                           static_cast<double>(hy) * std::abs(ax1 * ux + ay1 * uy);
      const double bProj = static_cast<double>(other.hx) * std::abs(bx0 * ux + by0 * uy) +
                           static_cast<double>(other.hy) * std::abs(bx1 * ux + by1 * uy);
      const double distProj = std::abs(dx * ux + dy * uy);
      return distProj <= aProj + bProj;
    });
  }

  [[nodiscard]] static bool CapsuleObbIntersects(const Box& cap, const Box& obb) {
    const octarine::Rotation2D invRot{obb.rot.cos, -obb.rot.sin};
    const glm::vec2 obbCenter{obb.cx, obb.cy};
    const glm::vec2 localP1 = octarine::Rotate(glm::vec2{cap.cx, cap.cy} - obbCenter, invRot);
    const float rSq = cap.rot.cos * cap.rot.cos;
    if (cap.shape == ColliderShape::Circle) {
      return octarine::collision::PointAabbDistanceSq(localP1, obb.hx, obb.hy) <= rSq;
    }
    const glm::vec2 localP2 = octarine::Rotate(glm::vec2{cap.hx, cap.hy} - obbCenter, invRot);
    return octarine::collision::SegmentAabbDistanceSq(localP1, localP2, obb.hx, obb.hy) <= rSq;
  }

  [[nodiscard]] static bool CapsuleTriangleIntersects(const Box& cap, const Box& tri) {
    const float rSq = cap.rot.cos * cap.rot.cos;
    return octarine::collision::SegmentTriangleDistanceSq({cap.cx, cap.cy}, {cap.hx, cap.hy}, {tri.cx, tri.cy},
                                                          {tri.hx, tri.hy}, {tri.rot.cos, tri.rot.sin}) <= rSq;
  }

  [[nodiscard]] static bool CapsulePairIntersects(const Box& a, const Box& b) {
    const double rSum = static_cast<double>(a.rot.cos) + static_cast<double>(b.rot.cos);
    if (a.shape == ColliderShape::Circle && b.shape == ColliderShape::Circle) {
      const double dx = static_cast<double>(b.cx) - a.cx;
      const double dy = static_cast<double>(b.cy) - a.cy;
      return (dx * dx + dy * dy) <= (rSum * rSum);
    }
    return static_cast<double>(octarine::collision::SegmentSegmentDistanceSq({a.cx, a.cy}, {a.hx, a.hy}, {b.cx, b.cy},
                                                                             {b.hx, b.hy})) <= (rSum * rSum);
  }

  [[nodiscard]] static bool BoxTrianglePairIntersects(const Box& a, const Box& b) {
    if (a.shape == ColliderShape::Box) {
      return octarine::collision::ObbTriangleIntersects({a.cx, a.cy}, {a.hx, a.hy}, a.rot, {b.cx, b.cy}, {b.hx, b.hy},
                                                        {b.rot.cos, b.rot.sin});
    }
    return octarine::collision::ObbTriangleIntersects({b.cx, b.cy}, {b.hx, b.hy}, b.rot, {a.cx, a.cy}, {a.hx, a.hy},
                                                      {a.rot.cos, a.rot.sin});
  }

#if defined(__clang__) || defined(__GNUC__)
  [[gnu::noinline]]
#endif
  [[nodiscard]] bool
  narrowphaseIntersects(const Box& other) const {
    if (shape == ColliderShape::Box && other.shape == ColliderShape::Box) {
      return obbIntersects(other);
    }
    if (IsCapsuleLike() && other.IsCapsuleLike()) {
      return CapsulePairIntersects(*this, other);
    }
    if (IsCapsuleLike() && other.shape == ColliderShape::Box) return CapsuleObbIntersects(*this, other);
    if (shape == ColliderShape::Box && other.IsCapsuleLike()) return CapsuleObbIntersects(other, *this);
    if (IsCapsuleLike() && other.shape == ColliderShape::Triangle) return CapsuleTriangleIntersects(*this, other);
    if (shape == ColliderShape::Triangle && other.IsCapsuleLike()) return CapsuleTriangleIntersects(other, *this);
    if (shape == ColliderShape::Box || other.shape == ColliderShape::Box) {
      return BoxTrianglePairIntersects(*this, other);
    }
    return octarine::collision::TrianglesIntersect({cx, cy}, {hx, hy}, {rot.cos, rot.sin}, {other.cx, other.cy},
                                                   {other.hx, other.hy}, {other.rot.cos, other.rot.sin});
  }

  [[nodiscard]] bool containsPoint(const glm::vec2 pt) const {
    if (pt.x < minX || pt.x > maxX || pt.y < minY || pt.y > maxY) return false;
    if (shape == ColliderShape::Box) {
      if (rot.IsIdentity()) return true;
      const glm::vec2 local = octarine::Rotate(pt - glm::vec2{cx, cy}, {rot.cos, -rot.sin});
      return std::abs(local.x) <= hx && std::abs(local.y) <= hy;
    }
    if (IsCapsuleLike()) {
      return octarine::collision::PointSegmentDistanceSq(pt, {cx, cy}, {hx, hy}) <= (rot.cos * rot.cos);
    }
    return octarine::collision::PointInTriangle(pt, {cx, cy}, {hx, hy}, {rot.cos, rot.sin});
  }

  [[nodiscard]] bool intersects(const Box& other) const {
    if (entity == other.entity) return false;
    if (((collisionMask & other.entityMask) | (other.collisionMask & entityMask)) == 0U) {
      return false;
    }
    if (!intersectsInDimension(other, 0) || !intersectsInDimension(other, 1)) return false;
    if ((static_cast<uint8_t>(shape) | static_cast<uint8_t>(other.shape)) == 0U && rot.IsIdentity() &&
        other.rot.IsIdentity()) {
      return true;
    }
    return narrowphaseIntersects(other);
  }
};
static_assert(sizeof(Box) <= 64, "Box must fit in a single 64-byte cache line for KD-tree partitioning");

struct Partitions {
  int leftEnd;
  int rightStart;
};

class KDTreeCollisionSystem {
 public:
  struct AsyncState {
    std::atomic<bool> ready{false};
    std::atomic<bool> in_flight{false};
    std::vector<Box> boxes;
    std::vector<std::pair<Entity, Entity>> pairs;
    std::mutex mutex;
    std::condition_variable cv;
  };

  explicit KDTreeCollisionSystem(bool synchronous = false)
      : synchronous_(synchronous), asyncState_(std::make_unique<AsyncState>()) {}

  ~KDTreeCollisionSystem() { DrainAsync(); }

  KDTreeCollisionSystem(KDTreeCollisionSystem&& other) noexcept
      : prevPairs_([&] {
          other.DrainAsync();
          return std::move(other.prevPairs_);
        }()),
        cachedBoxes_(std::move(other.cachedBoxes_)),
        syncPairsScratch_(std::move(other.syncPairsScratch_)),
        enteringPairs_(std::move(other.enteringPairs_)),
        exitingPairs_(std::move(other.exitingPairs_)),
        gatherScratch_(std::move(other.gatherScratch_)),
        query_(std::move(other.query_)),
        circleQuery_(std::move(other.circleQuery_)),
        capsuleQuery_(std::move(other.capsuleQuery_)),
        triangleQuery_(std::move(other.triangleQuery_)),
        lineQuery_(std::move(other.lineQuery_)),
        synchronous_(other.synchronous_),
        asyncState_(std::move(other.asyncState_)) {}

  KDTreeCollisionSystem& operator=(KDTreeCollisionSystem&& other) noexcept {
    if (this != &other) {
      DrainAsync();
      other.DrainAsync();
      synchronous_ = other.synchronous_;
      prevPairs_ = std::move(other.prevPairs_);
      cachedBoxes_ = std::move(other.cachedBoxes_);
      syncPairsScratch_ = std::move(other.syncPairsScratch_);
      enteringPairs_ = std::move(other.enteringPairs_);
      exitingPairs_ = std::move(other.exitingPairs_);
      gatherScratch_ = std::move(other.gatherScratch_);
      query_ = std::move(other.query_);
      circleQuery_ = std::move(other.circleQuery_);
      capsuleQuery_ = std::move(other.capsuleQuery_);
      triangleQuery_ = std::move(other.triangleQuery_);
      lineQuery_ = std::move(other.lineQuery_);
      asyncState_ = std::move(other.asyncState_);
    }
    return *this;
  }

  KDTreeCollisionSystem(const KDTreeCollisionSystem&) = delete;
  KDTreeCollisionSystem& operator=(const KDTreeCollisionSystem&) = delete;

  void SetSynchronous(bool sync) { synchronous_ = sync; }
  [[nodiscard]] bool IsSynchronous() const { return synchronous_; }
  void SetActiveSubSteps(int subSteps) noexcept { activeSubSteps_ = std::max(1, subSteps); }
  [[nodiscard]] int ActiveSubSteps() const noexcept { return activeSubSteps_; }

  void WaitForAsync() {
    if (!asyncState_ || !asyncState_->in_flight.load(std::memory_order_acquire)) {
      return;
    }
    std::unique_lock<std::mutex> lk(asyncState_->mutex);
    asyncState_->cv.wait(lk, [this] { return asyncState_->ready.load(std::memory_order_acquire); });
  }

  void DrainAsync() {
    WaitForAsync();
    ResetAsyncFlags();
  }

  [[nodiscard]] static glm::vec2 TransformLocalPoint(const glm::vec2 localOffset,
                                                     const GlobalTransformComponent& transform,
                                                     const octarine::Rotation2D rot) {
    return octarine::RotateAround(transform.position + localOffset * transform.scale,
                                  transform.position + transform.pivot, rot);
  }

  static Box BuildBox(Entity entity, const GlobalTransformComponent& transform, const BoxColliderComponent& collider,
                      const EntityMaskComponent& entityMask) {
    const float w = static_cast<float>(std::max(0, collider.width)) * std::abs(transform.scale.x);
    const float h = static_cast<float>(std::max(0, collider.height)) * std::abs(transform.scale.y);
    const float hx = w * 0.5f;
    const float hy = h * 0.5f;

    // transform.position is top-left. apply collider offset (scaled).
    const float boxCx = transform.position.x + collider.offset.x * transform.scale.x + hx;
    const float boxCy = transform.position.y + collider.offset.y * transform.scale.y + hy;

    // FromRadians short-circuits the unrotated majority, and RotateAround collapses to a
    // copy for identity — so a world of axis-aligned colliders pays no trig at all here.
    const octarine::Rotation2D rot = octarine::Rotation2D::FromRadians(transform.rotation);
    const glm::vec2 centre = octarine::RotateAround({boxCx, boxCy}, transform.position + transform.pivot, rot);
    const glm::vec2 aabbHalf = octarine::RotatedHalfExtents({hx, hy}, rot);

    return {.entity = entity,
            .entityMask = static_cast<uint32_t>(entityMask.mask.to_ulong()),
            .collisionMask = static_cast<uint32_t>(collider.collisionMask.to_ulong()),
            .minX = centre.x - aabbHalf.x,
            .minY = centre.y - aabbHalf.y,
            .maxX = centre.x + aabbHalf.x,
            .maxY = centre.y + aabbHalf.y,
            .cx = centre.x,
            .cy = centre.y,
            .hx = hx,
            .hy = hy,
            .rot = rot,
            .shape = ColliderShape::Box};
  }

  static Box BuildBox(Entity entity, const GlobalTransformComponent& transform, const CircleColliderComponent& collider,
                      const EntityMaskComponent& entityMask) {
    const octarine::Rotation2D rot = octarine::Rotation2D::FromRadians(transform.rotation);
    const glm::vec2 centre = TransformLocalPoint(collider.offset, transform, rot);
    const float scaleMax = std::max(std::abs(transform.scale.x), std::abs(transform.scale.y));
    const float r = std::max(0.0f, collider.radius) * scaleMax;

    return {.entity = entity,
            .entityMask = static_cast<uint32_t>(entityMask.mask.to_ulong()),
            .collisionMask = static_cast<uint32_t>(collider.collisionMask.to_ulong()),
            .minX = centre.x - r,
            .minY = centre.y - r,
            .maxX = centre.x + r,
            .maxY = centre.y + r,
            .cx = centre.x,
            .cy = centre.y,
            .hx = centre.x,
            .hy = centre.y,
            .rot = {r, 0.0f},
            .shape = ColliderShape::Circle};
  }

  static Box BuildBox(Entity entity, const GlobalTransformComponent& transform,
                      const CapsuleColliderComponent& collider, const EntityMaskComponent& entityMask) {
    const octarine::Rotation2D rot = octarine::Rotation2D::FromRadians(transform.rotation);
    const glm::vec2 p1 = TransformLocalPoint(collider.start, transform, rot);
    const glm::vec2 p2 = TransformLocalPoint(collider.end, transform, rot);
    const float scaleMax = std::max(std::abs(transform.scale.x), std::abs(transform.scale.y));
    const float r = std::max(0.0f, collider.radius) * scaleMax;

    return {.entity = entity,
            .entityMask = static_cast<uint32_t>(entityMask.mask.to_ulong()),
            .collisionMask = static_cast<uint32_t>(collider.collisionMask.to_ulong()),
            .minX = std::min(p1.x, p2.x) - r,
            .minY = std::min(p1.y, p2.y) - r,
            .maxX = std::max(p1.x, p2.x) + r,
            .maxY = std::max(p1.y, p2.y) + r,
            .cx = p1.x,
            .cy = p1.y,
            .hx = p2.x,
            .hy = p2.y,
            .rot = {r, 0.0f},
            .shape = ColliderShape::Capsule};
  }

  static Box BuildBox(Entity entity, const GlobalTransformComponent& transform,
                      const TriangleColliderComponent& collider, const EntityMaskComponent& entityMask) {
    const octarine::Rotation2D rot = octarine::Rotation2D::FromRadians(transform.rotation);
    const glm::vec2 v0 = TransformLocalPoint(collider.p1, transform, rot);
    const glm::vec2 v1 = TransformLocalPoint(collider.p2, transform, rot);
    const glm::vec2 v2 = TransformLocalPoint(collider.p3, transform, rot);

    return {.entity = entity,
            .entityMask = static_cast<uint32_t>(entityMask.mask.to_ulong()),
            .collisionMask = static_cast<uint32_t>(collider.collisionMask.to_ulong()),
            .minX = std::min({v0.x, v1.x, v2.x}),
            .minY = std::min({v0.y, v1.y, v2.y}),
            .maxX = std::max({v0.x, v1.x, v2.x}),
            .maxY = std::max({v0.y, v1.y, v2.y}),
            .cx = v0.x,
            .cy = v0.y,
            .hx = v1.x,
            .hy = v1.y,
            .rot = {v2.x, v2.y},
            .shape = ColliderShape::Triangle};
  }

  static Box BuildBox(Entity entity, const GlobalTransformComponent& transform, const LineColliderComponent& collider,
                      const EntityMaskComponent& entityMask) {
    const octarine::Rotation2D rot = octarine::Rotation2D::FromRadians(transform.rotation);
    const glm::vec2 p1 = TransformLocalPoint(collider.start, transform, rot);
    const glm::vec2 p2 = TransformLocalPoint(collider.end, transform, rot);

    return {.entity = entity,
            .entityMask = static_cast<uint32_t>(entityMask.mask.to_ulong()),
            .collisionMask = static_cast<uint32_t>(collider.collisionMask.to_ulong()),
            .minX = std::min(p1.x, p2.x),
            .minY = std::min(p1.y, p2.y),
            .maxX = std::max(p1.x, p2.x),
            .maxY = std::max(p1.y, p2.y),
            .cx = p1.x,
            .cy = p1.y,
            .hx = p2.x,
            .hy = p2.y,
            .rot = {0.0f, 0.0f},
            .shape = ColliderShape::Line};
  }

  void operator()(const ContextFacade& ctx) {
    auto* registry = ctx.GetRegistry();
    const auto& engineCtx = registry->Get<EngineContext>();
    auto* eventBus = engineCtx.eventBus;
    EnsureAndUpdateQueries(registry);
    int subSteps = activeSubSteps_;
    if (engineCtx.config != nullptr)
      subSteps = std::max(subSteps, engineCtx.config->GetEngineOptions().simSubSteps);
    else if (const auto* cfg = registry->TryGet<GameConfig>())
      subSteps = std::max(subSteps, cfg->GetEngineOptions().simSubSteps);
    if (synchronous_ || ThreadPool::IsForceSerial() || subSteps > 1) {
      if (asyncState_ && asyncState_->in_flight.load(std::memory_order_acquire)) {
        WaitForAsync();
        ResetAsyncFlags();
        EmitCollisionEvents(eventBus, asyncState_->pairs);
        cachedBoxes_.swap(asyncState_->boxes);
      }
      UpdateSynchronous(eventBus);
    } else {
      UpdateAsynchronous(eventBus);
    }
  }

 private:
  template <typename ColliderT>
  using ColliderQuery = ComponentQuery<GlobalTransformComponent, ColliderT, EntityMaskComponent>;

  void EnsureAndUpdateQueries(Registry* registry) {
    if (!query_) {
      query_ = registry->CreateQuery<GlobalTransformComponent, BoxColliderComponent, EntityMaskComponent>();
      circleQuery_ = registry->CreateQuery<GlobalTransformComponent, CircleColliderComponent, EntityMaskComponent>();
      capsuleQuery_ = registry->CreateQuery<GlobalTransformComponent, CapsuleColliderComponent, EntityMaskComponent>();
      triangleQuery_ =
          registry->CreateQuery<GlobalTransformComponent, TriangleColliderComponent, EntityMaskComponent>();
      lineQuery_ = registry->CreateQuery<GlobalTransformComponent, LineColliderComponent, EntityMaskComponent>();
    }
    query_->Update();
    circleQuery_->Update();
    capsuleQuery_->Update();
    triangleQuery_->Update();
    lineQuery_->Update();
  }

  [[nodiscard]] size_t TotalColliderCount() const {
    return query_->GetCount() + circleQuery_->GetCount() + capsuleQuery_->GetCount() + triangleQuery_->GetCount() +
           lineQuery_->GetCount();
  }

  template <typename QueryT>
  static void ScanMaskUnions(QueryT& q, uint32_t& entityUnion, uint32_t& collisionUnion) {
    if (q.GetCount() == 0) return;
    uint32_t localEntity = 0;
    uint32_t localCollision = 0;
    q.ForEachChunk([&](const size_t count, const GlobalTransformComponent* /*transforms*/, const auto* colliders,
                       const EntityMaskComponent* masks) {
      for (size_t i = 0; i < count; ++i) {
        localEntity |= static_cast<uint32_t>(masks[i].mask.to_ulong());
        localCollision |= static_cast<uint32_t>(colliders[i].collisionMask.to_ulong());
      }
    });
    entityUnion |= localEntity;
    collisionUnion |= localCollision;
  }

  void GatherMaskUnions(uint32_t& entityUnion, uint32_t& collisionUnion) {
    ScanMaskUnions(*query_, entityUnion, collisionUnion);
    ScanMaskUnions(*circleQuery_, entityUnion, collisionUnion);
    ScanMaskUnions(*capsuleQuery_, entityUnion, collisionUnion);
    ScanMaskUnions(*triangleQuery_, entityUnion, collisionUnion);
    ScanMaskUnions(*lineQuery_, entityUnion, collisionUnion);
  }

  [[nodiscard]] static bool IsValidFiniteBox(const Box& b) noexcept {
    return IsFiniteFloat(b.minX) && IsFiniteFloat(b.minY) && IsFiniteFloat(b.maxX) && IsFiniteFloat(b.maxY) &&
           IsFiniteFloat(b.cx) && IsFiniteFloat(b.cy) && IsFiniteFloat(b.hx) && IsFiniteFloat(b.hy) &&
           IsFiniteFloat(b.rot.cos) && IsFiniteFloat(b.rot.sin) && b.minX <= b.maxX && b.minY <= b.maxY;
  }

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324)  // Structure padded due to alignas(64) cache-line alignment.
#endif
  struct alignas(64) BatchGatherScratch {
    std::vector<Box> boxes;
    uint32_t entityUnion{0};
    uint32_t collisionUnion{0};
  };
#ifdef _MSC_VER
#pragma warning(pop)
#endif

  template <typename ColliderT>
  static void GatherChunkBoxes(const size_t chunkCount, const Entity* entities,
                               const GlobalTransformComponent* transforms, const ColliderT* colliders,
                               const EntityMaskComponent* masks, const uint32_t filterEntity,
                               const uint32_t filterCollision, std::vector<Box>& outBoxes, uint32_t& entityUnion,
                               uint32_t& collisionUnion) {
    uint32_t localEntity = 0;
    uint32_t localCollision = 0;
    for (size_t i = 0; i < chunkCount; ++i) {
      const auto eMask = static_cast<uint32_t>(masks[i].mask.to_ulong());
      const auto cMask = static_cast<uint32_t>(colliders[i].collisionMask.to_ulong());
      if ((cMask & filterEntity) == 0U && (eMask & filterCollision) == 0U) {
        continue;
      }
      const Box b = BuildBox(entities[i], transforms[i], colliders[i], masks[i]);
      if (IsValidFiniteBox(b)) {
        localEntity |= eMask;
        localCollision |= cMask;
        outBoxes.push_back(b);
      }
    }
    entityUnion |= localEntity;
    collisionUnion |= localCollision;
  }

  template <typename QueryT>
  static void AppendBoxesSync(QueryT& q, const uint32_t filterEntity, const uint32_t filterCollision,
                              std::vector<Box>& boxes, uint32_t& entityUnion, uint32_t& collisionUnion) {
    if (q.GetCount() == 0) return;
    q.ForEachChunk([&](const size_t chunkCount, const Entity* entities, const GlobalTransformComponent* transforms,
                       const auto* colliders, const EntityMaskComponent* masks) {
      GatherChunkBoxes(chunkCount, entities, transforms, colliders, masks, filterEntity, filterCollision, boxes,
                       entityUnion, collisionUnion);
    });
  }

  template <typename QueryT>
  void AppendBoxesAsync(QueryT& q, const uint32_t filterEntity, const uint32_t filterCollision, std::vector<Box>& boxes,
                        uint32_t& entityUnion, uint32_t& collisionUnion) {
    const size_t count = q.GetCount();
    if (count == 0) return;
    if (ThreadPool::IsForceSerial() || count < QueryT::kDefaultSerialBelowEntities ||
        ThreadPool::Instance().AvailableConcurrency() <= 1) {
      AppendBoxesSync(q, filterEntity, filterCollision, boxes, entityUnion, collisionUnion);
      return;
    }

    if (gatherScratch_.size() < QueryT::kMaxParallelBatches) {
      gatherScratch_.resize(QueryT::kMaxParallelBatches);
    }
    for (auto& slot : gatherScratch_) {
      slot.boxes.clear();
      slot.entityUnion = 0;
      slot.collisionUnion = 0;
    }

    const size_t numBatches = q.ParallelForEachChunkIndexed(
        [&](const size_t batchIdx, const size_t chunkCount, const Entity* entities,
            const GlobalTransformComponent* transforms, const auto* colliders, const EntityMaskComponent* masks) {
          auto& local = gatherScratch_[batchIdx];
          GatherChunkBoxes(chunkCount, entities, transforms, colliders, masks, filterEntity, filterCollision,
                           local.boxes, local.entityUnion, local.collisionUnion);
        });

    for (size_t b = 0; b < numBatches; ++b) {
      auto& local = gatherScratch_[b];
      entityUnion |= local.entityUnion;
      collisionUnion |= local.collisionUnion;
      boxes.insert(boxes.end(), local.boxes.begin(), local.boxes.end());
      local.boxes.clear();
      local.entityUnion = 0;
      local.collisionUnion = 0;
    }
  }

  static void PruneInactiveMaskBoxes(std::vector<Box>& boxes, const uint32_t entityUnion,
                                     const uint32_t collisionUnion) {
    if (collisionUnion == 0U) {
      boxes.clear();
      return;
    }
    std::erase_if(boxes, [entityUnion, collisionUnion](const Box& b) {
      return (b.collisionMask & entityUnion) == 0U && (b.entityMask & collisionUnion) == 0U;
    });
  }

  void UpdateSynchronous(EventBus* eventBus) {
    std::vector<Box>& boxes = cachedBoxes_;
    boxes.clear();

    uint32_t filterEntity = 0;
    uint32_t filterCollision = 0;
    GatherMaskUnions(filterEntity, filterCollision);
    if (filterCollision == 0U) {
      lastSubmittedBoxCount_ = 0;
      PROFILE_COUNTER_SET("Collision: Box count", 0);
      syncPairsScratch_.clear();
      EmitCollisionEvents(eventBus, syncPairsScratch_);
      return;
    }

    boxes.reserve(TotalColliderCount());
    uint32_t entityUnion = 0;
    uint32_t collisionUnion = 0;
    AppendBoxesSync(*query_, filterEntity, filterCollision, boxes, entityUnion, collisionUnion);
    AppendBoxesSync(*circleQuery_, filterEntity, filterCollision, boxes, entityUnion, collisionUnion);
    AppendBoxesSync(*capsuleQuery_, filterEntity, filterCollision, boxes, entityUnion, collisionUnion);
    AppendBoxesSync(*triangleQuery_, filterEntity, filterCollision, boxes, entityUnion, collisionUnion);
    AppendBoxesSync(*lineQuery_, filterEntity, filterCollision, boxes, entityUnion, collisionUnion);
    PruneInactiveMaskBoxes(boxes, entityUnion, collisionUnion);
    lastSubmittedBoxCount_ = boxes.size();
    std::ranges::sort(boxes, [](const Box& a, const Box& b) {
      return a.entity.id != b.entity.id ? (a.entity.id < b.entity.id) : (a.shape < b.shape);
    });

    PROFILE_COUNTER_SET("Collision: Box count", static_cast<long long>(boxes.size()));

    syncPairsScratch_.clear();
    if (!boxes.empty()) {
      ComputeAsyncCollisions(boxes, syncPairsScratch_);
      CanonicalizeAndDeduplicatePairs(syncPairsScratch_);
    }
    EmitCollisionEvents(eventBus, syncPairsScratch_);
  }

  struct SubmitRollbackGuard {
    ThreadPool& pool;
    AsyncState* state{nullptr};
    bool committed{false};
    SubmitRollbackGuard(ThreadPool& p, AsyncState* s) noexcept : pool(p), state(s) {}
    SubmitRollbackGuard(const SubmitRollbackGuard&) = delete;
    SubmitRollbackGuard& operator=(const SubmitRollbackGuard&) = delete;
    SubmitRollbackGuard(SubmitRollbackGuard&&) = delete;
    SubmitRollbackGuard& operator=(SubmitRollbackGuard&&) = delete;
    ~SubmitRollbackGuard() {
      if (!committed) {
        pool.NoteAsyncWorkerReleased();
        state->in_flight.store(false, std::memory_order_release);
      }
    }
  };

  struct WorkerCompletionGuard {
    ThreadPool& pool;
    AsyncState* s{nullptr};
    bool released{false};
    WorkerCompletionGuard(ThreadPool& p, AsyncState* statePtr) noexcept : pool(p), s(statePtr) {}
    WorkerCompletionGuard(const WorkerCompletionGuard&) = delete;
    WorkerCompletionGuard& operator=(const WorkerCompletionGuard&) = delete;
    WorkerCompletionGuard(WorkerCompletionGuard&&) = delete;
    WorkerCompletionGuard& operator=(WorkerCompletionGuard&&) = delete;
    void ReleaseWorker() noexcept {
      if (released) return;
      released = true;
      pool.NoteAsyncWorkerReleased();
    }
    ~WorkerCompletionGuard() {
      ReleaseWorker();
      const std::scoped_lock lk(s->mutex);
      s->ready.store(true, std::memory_order_release);
      s->cv.notify_one();
    }
  };

  void SubmitAsyncCollisionJob() {
    asyncState_->boxes.swap(cachedBoxes_);
    asyncState_->ready.store(false, std::memory_order_release);
    asyncState_->in_flight.store(true, std::memory_order_release);

    ThreadPool& pool = ThreadPool::Instance();
    pool.NoteAsyncWorkerOccupied();
    SubmitRollbackGuard submitGuard{pool, asyncState_.get()};
    pool.Submit([&pool, state = asyncState_.get()] {
      WorkerCompletionGuard completionGuard{pool, state};
      state->pairs.clear();
      ComputeAsyncCollisions(state->boxes, state->pairs);
      CanonicalizeAndDeduplicatePairs(state->pairs);
      completionGuard.ReleaseWorker();
    });
    submitGuard.committed = true;
  }

  void ResetAsyncFlags() {
    if (!asyncState_) return;
    const std::scoped_lock lk(asyncState_->mutex);
    asyncState_->in_flight.store(false, std::memory_order_relaxed);
    asyncState_->ready.store(false, std::memory_order_relaxed);
  }

  void UpdateAsynchronous(EventBus* eventBus) {
    if (!asyncState_) {
      asyncState_ = std::make_unique<AsyncState>();
    }

    if (asyncState_->in_flight.load(std::memory_order_acquire)) {
      if (!asyncState_->ready.load(std::memory_order_acquire)) {
        return;
      }
      PROFILE_NAMED_SCOPE("Emit Events");
      ResetAsyncFlags();
      EmitCollisionEvents(eventBus, asyncState_->pairs);
      cachedBoxes_.swap(asyncState_->boxes);
    }

    PROFILE_NAMED_SCOPE("Gather Boxes");
    uint32_t filterEntity = 0;
    uint32_t filterCollision = 0;
    GatherMaskUnions(filterEntity, filterCollision);
    if (filterCollision == 0U) {
      cachedBoxes_.clear();
      lastSubmittedBoxCount_ = 0;
      PROFILE_COUNTER_SET("Collision: Box count", 0);
      if (!prevPairs_.empty()) {
        syncPairsScratch_.clear();
        EmitCollisionEvents(eventBus, syncPairsScratch_);
      }
      return;
    }

    const size_t totalColliders = TotalColliderCount();
    cachedBoxes_.clear();
    cachedBoxes_.reserve(totalColliders);
    uint32_t entityUnion = 0;
    uint32_t collisionUnion = 0;

    AppendBoxesAsync(*query_, filterEntity, filterCollision, cachedBoxes_, entityUnion, collisionUnion);
    AppendBoxesAsync(*circleQuery_, filterEntity, filterCollision, cachedBoxes_, entityUnion, collisionUnion);
    AppendBoxesAsync(*capsuleQuery_, filterEntity, filterCollision, cachedBoxes_, entityUnion, collisionUnion);
    AppendBoxesAsync(*triangleQuery_, filterEntity, filterCollision, cachedBoxes_, entityUnion, collisionUnion);
    AppendBoxesAsync(*lineQuery_, filterEntity, filterCollision, cachedBoxes_, entityUnion, collisionUnion);

    PruneInactiveMaskBoxes(cachedBoxes_, entityUnion, collisionUnion);
    lastSubmittedBoxCount_ = cachedBoxes_.size();

    PROFILE_COUNTER_SET("Collision: Box count", static_cast<long long>(cachedBoxes_.size()));

    if (cachedBoxes_.empty()) {
      if (!prevPairs_.empty()) {
        syncPairsScratch_.clear();
        EmitCollisionEvents(eventBus, syncPairsScratch_);
      }
      return;
    }
    std::ranges::sort(cachedBoxes_, [](const Box& a, const Box& b) {
      return a.entity.id != b.entity.id ? (a.entity.id < b.entity.id) : (a.shape < b.shape);
    });
    SubmitAsyncCollisionJob();
  }

 public:
  // Returns true if entity a and entity b are currently overlapping (sustained OR just-entered).
  // Reflects the result of the most recently completed async detection pass (one frame of lag
  // on the very first frame, stable thereafter). Safe to call from on_update or on_collision.
  [[nodiscard]] bool IsOverlapping(const Entity a, const Entity b) const {
    const auto key = a.id < b.id ? std::make_pair(a, b) : std::make_pair(b, a);
    return std::ranges::binary_search(prevPairs_, key, PairLess{});
  }

  /// Box count remaining after active-mask pruning on the most recent gather pass.
  [[nodiscard]] size_t LastSubmittedBoxCount() const noexcept { return lastSubmittedBoxCount_; }

 private:
  struct PairLess {
    bool operator()(const std::pair<Entity, Entity>& a, const std::pair<Entity, Entity>& b) const noexcept {
      if (a.first.id != b.first.id) return a.first.id < b.first.id;
      return a.second.id < b.second.id;
    }
  };

  static void CanonicalizeAndDeduplicatePairs(std::vector<std::pair<Entity, Entity>>& pairs) {
    for (auto& [a, b] : pairs) {
      if (b.id < a.id) std::swap(a, b);
    }
    std::ranges::sort(pairs, PairLess{});
    const auto [first, last] = std::ranges::unique(pairs);
    pairs.erase(first, last);
  }

  // Diff this frame's overlaps against the previous frame and emit the enter/exit batches.
  void EmitCollisionEvents(EventBus* eventBus, std::vector<std::pair<Entity, Entity>>& intersectingPairs) {
    PROFILE_COUNTER_SET("Collision: Intersecting pairs", static_cast<long long>(intersectingPairs.size()));
    enteringPairs_.clear();
    exitingPairs_.clear();
    size_t i = 0, j = 0;
    const size_t nCurr = intersectingPairs.size();
    const size_t nPrev = prevPairs_.size();
    while (i < nCurr && j < nPrev) {
      if (PairLess{}(intersectingPairs[i], prevPairs_[j])) {
        enteringPairs_.push_back(intersectingPairs[i]);
        ++i;
      } else if (PairLess{}(prevPairs_[j], intersectingPairs[i])) {
        exitingPairs_.push_back(prevPairs_[j]);
        ++j;
      } else {
        ++i;
        ++j;
      }
    }
    while (i < nCurr) enteringPairs_.push_back(intersectingPairs[i++]);
    while (j < nPrev) exitingPairs_.push_back(prevPairs_[j++]);
    prevPairs_.swap(intersectingPairs);
    PROFILE_COUNTER_SET("Collision: Entering pairs", static_cast<long long>(enteringPairs_.size()));
    eventBus->EmitEvent<CollisionBatchEvent>(enteringPairs_);
    eventBus->EmitEvent<CollisionExitBatchEvent>(exitingPairs_);
  }

  std::vector<std::pair<Entity, Entity>> prevPairs_;
  std::vector<Box> cachedBoxes_;
  std::vector<std::pair<Entity, Entity>> syncPairsScratch_;
  std::vector<std::pair<Entity, Entity>> enteringPairs_;
  std::vector<std::pair<Entity, Entity>> exitingPairs_;
  std::vector<BatchGatherScratch> gatherScratch_;
  std::unique_ptr<ColliderQuery<BoxColliderComponent>> query_;
  std::unique_ptr<ColliderQuery<CircleColliderComponent>> circleQuery_;
  std::unique_ptr<ColliderQuery<CapsuleColliderComponent>> capsuleQuery_;
  std::unique_ptr<ColliderQuery<TriangleColliderComponent>> triangleQuery_;
  std::unique_ptr<ColliderQuery<LineColliderComponent>> lineQuery_;
  bool synchronous_{false};
  int activeSubSteps_{1};
  size_t lastSubmittedBoxCount_{0};
  std::unique_ptr<AsyncState> asyncState_;

  static void BruteForceHugeBoxes(const std::vector<Box>& boxes, const std::vector<Box>::iterator& hugeBoxesBegin,
                                  std::vector<std::pair<Entity, Entity>>& intersectingPairs) {
    ACCUMULATE_PROFILE_SCOPE("Huge Box Brute Force");
    for (auto hugeIt = hugeBoxesBegin; hugeIt != boxes.end(); ++hugeIt) {
      for (auto normalIt = boxes.begin(); normalIt != hugeBoxesBegin; ++normalIt) {
        if (hugeIt->intersects(*normalIt)) {
          intersectingPairs.emplace_back(hugeIt->entity, normalIt->entity);
        }
      }
      for (auto otherHugeIt = hugeIt + 1; otherHugeIt != boxes.end(); ++otherHugeIt) {
        if (hugeIt->intersects(*otherHugeIt)) {
          intersectingPairs.emplace_back(hugeIt->entity, otherHugeIt->entity);
        }
      }
    }
  }

  static void ComputeAsyncCollisions(std::vector<Box>& boxes,
                                     std::vector<std::pair<Entity, Entity>>& intersectingPairs) {
    // ProfilingAccumulator is thread_local and AggregateProfilingSession saves/restores any
    // enclosing thread-local session, so async collision workers never race with or wipe
    // main-thread accumulators (and synchronous collision preserves outer main-thread sums).
    AGGREGATE_PROFILE_SESSION("Async Box Creation");
    if (boxes.empty()) return;

    ACCUMULATE_PROFILE_SCOPE("Huge Box Extraction");

    // Dynamically calculate the huge box threshold to be scale-invariant.
    // Defines a "huge outlier" as a box >= 4x the average size.
    // Compute spans in double to prevent float subtraction overflow on wide finite boxes.
    double sum = 0.0;
    for (const auto& b : boxes) {
      const double spanX = static_cast<double>(b.maxX) - static_cast<double>(b.minX);
      const double spanY = static_cast<double>(b.maxY) - static_cast<double>(b.minY);
      sum += std::max(spanX, spanY);
    }
    const double mean = sum / static_cast<double>(boxes.size());
    const double hugeThreshold = mean * 4.0;
    // Extract any box larger than the dynamic threshold. These are typically background bounds or map
    // triggers that cross the entire level. Putting them in the KD-Tree destroys the median
    // splits and breaks the Sweep Bipartite early-outs.
    const auto hugeBoxesBegin = std::ranges::partition(boxes, [hugeThreshold](const Box& b) {
                                  return (static_cast<double>(b.maxX) - static_cast<double>(b.minX)) <= hugeThreshold &&
                                         (static_cast<double>(b.maxY) - static_cast<double>(b.minY)) <= hugeThreshold;
                                }).begin();

    const int normalCount = static_cast<int>(std::distance(boxes.begin(), hugeBoxesBegin));
    if (normalCount > 0) {
      FindIntersectionsRecursive(boxes, 0, normalCount, 0, 0, intersectingPairs);
    }

    if (hugeBoxesBegin != boxes.end()) {
      BruteForceHugeBoxes(boxes, hugeBoxesBegin, intersectingPairs);
    }
  }

  static void FindIntersectionsBruteForce(const std::vector<Box>& boxes, const int begin, const int end,
                                          std::vector<std::pair<Entity, Entity>>& intersectingPairs) {
    ACCUMULATE_PROFILE_SCOPE("Brute Force Intersection");

    uint32_t entityUnion = 0;
    uint32_t collUnion = 0;
    for (int i = begin; i < end; ++i) {
      entityUnion |= boxes[static_cast<size_t>(i)].entityMask;
      collUnion |= boxes[static_cast<size_t>(i)].collisionMask;
    }
    if ((entityUnion & collUnion) == 0U) {
      return;
    }

    int checks = 0;
    for (int i = begin; i < end; ++i) {
      for (int j = i + 1; j < end; ++j) {
        checks++;
        const auto& bi = boxes[static_cast<size_t>(i)];
        const auto& bj = boxes[static_cast<size_t>(j)];
        if (bi.intersects(bj)) {
          intersectingPairs.emplace_back(bi.entity, bj.entity);
        }
      }
    }
#ifdef OCTARINE_PROFILING
    PROFILE_COUNTER_ADD("Collision: Brute Force Checks", checks);
#else
    (void)checks;
#endif
  }

  [[nodiscard]] static Partitions PartitionBoxes(std::vector<Box>& boxes, const int begin, const int end,
                                                 const int dimension, const float medianValue) {
    ACCUMULATE_PROFILE_SCOPE("Partition Boxes");
    const auto first = boxes.begin() + begin;
    const auto last = boxes.begin() + end;

    const auto leftEndIt = std::partition(first, last, [&](const Box& box) {
      if (dimension == 0) {
        return box.maxX < medianValue;
      }

      return box.maxY < medianValue;
    });

    const auto rightBeginIt = std::partition(leftEndIt, last, [&](const Box& box) {
      if (dimension == 0) {
        return box.minX <= medianValue;
      }

      return box.minY <= medianValue;
    });

    const int leftEnd = static_cast<int>(std::distance(boxes.begin(), leftEndIt));

    const int rightStart = static_cast<int>(std::distance(boxes.begin(), rightBeginIt));

    return Partitions{leftEnd, rightStart};
  }

  static void FindIntersectionsBruteForceBipartite(const std::vector<Box>& boxes, const int begin1, const int end1,
                                                   const int begin2, const int end2,
                                                   std::vector<std::pair<Entity, Entity>>& pairs) {
    ACCUMULATE_PROFILE_SCOPE("Brute Force Bipartite");
    int checks = 0;
    for (int i = begin1; i < end1; ++i) {
      for (int j = begin2; j < end2; ++j) {
        checks++;
        const auto& bi = boxes[static_cast<size_t>(i)];
        const auto& bj = boxes[static_cast<size_t>(j)];
        if (bi.intersects(bj)) {
          pairs.emplace_back(bi.entity, bj.entity);
        }
      }
    }
#ifdef OCTARINE_PROFILING
    PROFILE_COUNTER_ADD("Collision: Brute Force Bipartite Checks", checks);
#else
    (void)checks;
#endif
  }

  // KD-Tree inherently requires recursion and dense Bipartite bounds-checking logic.
  // NOLINTNEXTLINE(misc-no-recursion,readability-function-cognitive-complexity)
  static void FindIntersectionsSweepBipartite(std::vector<Box>& boxes, const int begin1, const int end1,
                                              const int begin2, const int end2, const int dimension,
                                              std::vector<std::pair<Entity, Entity>>& pairs) {
    ACCUMULATE_PROFILE_SCOPE("Sweep Bipartite");

    if (end1 - begin1 == 0 || end2 - begin2 == 0) return;

    // Aggregate Mask Pruning: Skips bipartite sweep entirely if the union of entity and collision masks proves no
    // interaction is possible.
    uint32_t entity1 = 0;
    uint32_t coll1 = 0;
    for (int i = begin1; i < end1; ++i) {
      entity1 |= boxes[static_cast<size_t>(i)].entityMask;
      coll1 |= boxes[static_cast<size_t>(i)].collisionMask;
    }

    uint32_t entity2 = 0;
    uint32_t coll2 = 0;
    for (int i = begin2; i < end2; ++i) {
      entity2 |= boxes[static_cast<size_t>(i)].entityMask;
      coll2 |= boxes[static_cast<size_t>(i)].collisionMask;
    }

    const bool groupCanInteract = ((coll1 & entity2) | (coll2 & entity1)) != 0U;
    if (!groupCanInteract) {
      return;
    }

    if ((end1 - begin1) * (end2 - begin2) <= kBruteforceCutoff * kBruteforceCutoff) {
      FindIntersectionsBruteForceBipartite(boxes, begin1, end1, begin2, end2, pairs);
      return;
    }

    {
      ACCUMULATE_PROFILE_SCOPE("Bipartite Sort Phase");
      // All boxes admitted into ComputeAsyncCollisions passed IsValidFiniteBox, so minX/minY are finite.
      if (dimension == 0) {
        constexpr auto kLessX = [](const Box& a, const Box& b) noexcept { return a.minX < b.minX; };
        std::sort(boxes.begin() + begin1, boxes.begin() + end1, kLessX);
        std::sort(boxes.begin() + begin2, boxes.begin() + end2, kLessX);
      } else {
        constexpr auto kLessY = [](const Box& a, const Box& b) noexcept { return a.minY < b.minY; };
        std::sort(boxes.begin() + begin1, boxes.begin() + end1, kLessY);
        std::sort(boxes.begin() + begin2, boxes.begin() + end2, kLessY);
      }
    }

    {
      ACCUMULATE_PROFILE_SCOPE("Bipartite Sweep Phase");
      int sweepChecks = 0;
      if (dimension == 0) {
        int startJ = begin2;
        for (int i = begin1; i < end1; ++i) {
          const Box& a = boxes[static_cast<size_t>(i)];
          while (startJ < end2 && boxes[static_cast<size_t>(startJ)].maxX < a.minX) ++startJ;
          for (int j = startJ; j < end2; ++j) {
            sweepChecks++;
            const Box& b = boxes[static_cast<size_t>(j)];
            if (b.minX > a.maxX) break;
            if (b.maxY < a.minY || b.minY > a.maxY) continue;
            if (a.intersects(b)) pairs.emplace_back(a.entity, b.entity);
          }
        }
      } else {
        int startJ = begin2;
        for (int i = begin1; i < end1; ++i) {
          const Box& a = boxes[static_cast<size_t>(i)];
          while (startJ < end2 && boxes[static_cast<size_t>(startJ)].maxY < a.minY) ++startJ;
          for (int j = startJ; j < end2; ++j) {
            sweepChecks++;
            const Box& b = boxes[static_cast<size_t>(j)];
            if (b.minY > a.maxY) break;
            if (b.maxX < a.minX || b.minX > a.maxX) continue;
            if (a.intersects(b)) pairs.emplace_back(a.entity, b.entity);
          }
        }
      }
#ifdef OCTARINE_PROFILING
      PROFILE_COUNTER_ADD("Collision: Bipartite Sweep Inner Loop Checks", sweepChecks);
#else
      (void)sweepChecks;
#endif
    }
  }

  // Computes the median split value along `dimension` using double midpoint sums so extreme
  // finite boxes (whose float sum overflows to +Inf) stay finite and strictly ordered.
  [[nodiscard]] static float SelectMedianValue(std::vector<Box>& boxes, const int begin, const int end, const int mid,
                                               const int dimension) {
    ACCUMULATE_PROFILE_SCOPE("Find Median");
    if (dimension == 0) {
      std::nth_element(boxes.begin() + begin, boxes.begin() + mid, boxes.begin() + end,
                       [](const Box& a, const Box& b) noexcept {
                         return (static_cast<double>(a.minX) + static_cast<double>(a.maxX)) <
                                (static_cast<double>(b.minX) + static_cast<double>(b.maxX));
                       });
      const Box& midBox = boxes[static_cast<size_t>(mid)];
      return static_cast<float>((static_cast<double>(midBox.minX) + static_cast<double>(midBox.maxX)) * 0.5);
    }
    std::nth_element(boxes.begin() + begin, boxes.begin() + mid, boxes.begin() + end,
                     [](const Box& a, const Box& b) noexcept {
                       return (static_cast<double>(a.minY) + static_cast<double>(a.maxY)) <
                              (static_cast<double>(b.minY) + static_cast<double>(b.maxY));
                     });
    const Box& midBox = boxes[static_cast<size_t>(mid)];
    return static_cast<float>((static_cast<double>(midBox.minY) + static_cast<double>(midBox.maxY)) * 0.5);
  }

  // NOLINTNEXTLINE(misc-no-recursion) - KD-Tree cross-checking inherently requires recursion.
  static void ProcessSpanningBipartite(std::vector<Box>& boxes, const int begin, const int end, const int leftEnd,
                                       const int rightStart, const int dimension, const int nextDimension,
                                       std::vector<std::pair<Entity, Entity>>& intersectingPairs) {
    if (leftEnd >= rightStart) return;

    // Find the min/max bounds of the Spanning set along the current dimension
    float spanMin = std::numeric_limits<float>::max();
    float spanMax = std::numeric_limits<float>::lowest();
    for (int i = leftEnd; i < rightStart; ++i) {
      const float minV = dimension == 0 ? boxes[static_cast<size_t>(i)].minX : boxes[static_cast<size_t>(i)].minY;
      const float maxV = dimension == 0 ? boxes[static_cast<size_t>(i)].maxX : boxes[static_cast<size_t>(i)].maxY;
      if (minV < spanMin) spanMin = minV;
      if (maxV > spanMax) spanMax = maxV;
    }

    const auto activeLeftBegin = std::partition(boxes.begin() + begin, boxes.begin() + leftEnd, [=](const Box& a) {
      const float maxV = dimension == 0 ? a.maxX : a.maxY;
      return maxV < spanMin;
    });
    const int leftOverlapStart = static_cast<int>(std::distance(boxes.begin(), activeLeftBegin));

    const auto activeRightEnd = std::partition(boxes.begin() + rightStart, boxes.begin() + end, [=](const Box& a) {
      const float minV = dimension == 0 ? a.minX : a.minY;
      return minV <= spanMax;
    });
    const int rightOverlapEnd = static_cast<int>(std::distance(boxes.begin(), activeRightEnd));

    FindIntersectionsSweepBipartite(boxes, leftOverlapStart, leftEnd, leftEnd, rightStart, nextDimension,
                                    intersectingPairs);
    FindIntersectionsSweepBipartite(boxes, leftEnd, rightStart, rightStart, rightOverlapEnd, nextDimension,
                                    intersectingPairs);
  }
  // KD-Tree inherently requires recursion.
  // NOLINTNEXTLINE(misc-no-recursion)
  static void FindIntersectionsRecursive(std::vector<Box>& boxes, const int begin, const int end, int dimension,
                                         const int depth, std::vector<std::pair<Entity, Entity>>& intersectingPairs) {
    const int count = end - begin;
    if (count <= 1) {
      return;
    }

    if (count < kBruteforceCutoff || depth >= kMaxRecursionDepth) {
      FindIntersectionsBruteForce(boxes, begin, end, intersectingPairs);
      return;
    }

    const int mid = (begin + end) / 2;
    const float medianValue = SelectMedianValue(boxes, begin, end, mid, dimension);
    if (!IsFiniteFloat(medianValue)) {
      FindIntersectionsBruteForce(boxes, begin, end, intersectingPairs);
      return;
    }

    const auto [leftEnd, rightStart] = PartitionBoxes(boxes, begin, end, dimension, medianValue);
    const int nextDimension = (dimension + 1) % kMaxDimensions;

    FindIntersectionsRecursive(boxes, begin, leftEnd, dimension, depth + 1, intersectingPairs);
    FindIntersectionsRecursive(boxes, rightStart, end, dimension, depth + 1, intersectingPairs);
    FindIntersectionsRecursive(boxes, leftEnd, rightStart, nextDimension, depth + 1, intersectingPairs);

    ProcessSpanningBipartite(boxes, begin, end, leftEnd, rightStart, dimension, nextDimension, intersectingPairs);
  }
};
