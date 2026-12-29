// Deterministic regression tests for bugs discovered by fuzz_core_math.
// Every test corresponds to a minimized libFuzzer / ASan / UBSan / oracle finding.

#include <cmath>
#include <limits>
#include <vector>

#include "Systems/KDTreeCollisionSystem.h"
#include "Systems/Particles/ParticleEffectDef.h"
#include "Systems/UILayoutMetrics.h"
#include "TestHarness.h"

namespace {

using octarine::test::Check;
using octarine::test::CheckEq;

void TestIntersectRectsOverflow() {
  constexpr int kMin = std::numeric_limits<int>::min();
  constexpr int kMax = std::numeric_limits<int>::max();

  // Signed overflow in a.x + a.w and b.x + b.w with INT_MIN inputs (minimized repro: 0xb7).
  const SDL_Rect rMin =
      octarine::ui::IntersectRects(SDL_Rect{kMin, kMin, kMin, kMin}, SDL_Rect{kMin, kMin, kMin, kMin});
  CheckEq(rMin.w, 0, "IntersectRects INT_MIN negative dimensions produce zero width");
  CheckEq(rMin.h, 0, "IntersectRects INT_MIN negative dimensions produce zero height");

  // Signed overflow in a.x + a.w with INT_MAX inputs.
  const SDL_Rect rMax =
      octarine::ui::IntersectRects(SDL_Rect{kMax, kMax, kMax, kMax}, SDL_Rect{kMax, kMax, kMax, kMax});
  CheckEq(rMax.x, kMax, "IntersectRects INT_MAX preserves x");
  CheckEq(rMax.w, kMax, "IntersectRects INT_MAX clamps width");
  CheckEq(rMax.h, kMax, "IntersectRects INT_MAX clamps height");

  // Signed overflow in right - left when left == INT_MIN and right == 0.
  const SDL_Rect rSpan =
      octarine::ui::IntersectRects(SDL_Rect{kMin, kMin, kMax, kMax}, SDL_Rect{kMin, kMin, kMax, kMax});
  CheckEq(rSpan.w, kMax, "IntersectRects full-span width stays positive and clamped");
  CheckEq(rSpan.h, kMax, "IntersectRects full-span height stays positive and clamped");

  // Normal overlapping rect sanity check.
  const SDL_Rect rNorm = octarine::ui::IntersectRects(SDL_Rect{10, 20, 100, 50}, SDL_Rect{50, 30, 80, 60});
  Check(rNorm.x == 50 && rNorm.y == 30 && rNorm.w == 60 && rNorm.h == 40, "IntersectRects normal overlap");
}

void TestOffsetColorRgbOverflow() {
  constexpr int kMax = std::numeric_limits<int>::max();
  constexpr int kMin = std::numeric_limits<int>::min();

  const octarine::Color bright{255, 128, 1, 200};
  const octarine::Color hi = octarine::ui::OffsetColorRgb(bright, kMax);
  Check(hi.r == 255 && hi.g == 255 && hi.b == 255 && hi.a == 200,
        "OffsetColorRgb(INT_MAX) clamps RGB to 255 without signed overflow");

  const octarine::Color lo = octarine::ui::OffsetColorRgb(bright, kMin);
  Check(lo.r == 0 && lo.g == 0 && lo.b == 0 && lo.a == 200,
        "OffsetColorRgb(INT_MIN) clamps RGB to 0 without signed overflow");
}

void TestBoxColliderNegativeDimensions() {
  GlobalTransformComponent gt{};
  gt.position = {10.0F, 20.0F};
  gt.scale = {1.0F, 1.0F};
  BoxColliderComponent c{};
  c.width = -32;
  c.height = -16;
  EntityMaskComponent em{};
  const Box b = KDTreeCollisionSystem::BuildBox(Entity{1}, gt, c, em);
  Check(b.minX <= b.maxX && b.minY <= b.maxY, "BuildBox with negative width/height must not produce inverted AABB");
  Check(b.hx >= 0.0F && b.hy >= 0.0F, "BuildBox with negative width/height clamps half-extents to >= 0");
}

void TestTriangleNaNVertexFiltered() {
  Registry reg;
  EventBus bus;
  EngineContext engineCtx{};
  engineCtx.eventBus = &bus;
  reg.Set<EngineContext>(engineCtx);

  const Entity e1 = reg.CreateEntity();
  reg.AddComponent(e1, GlobalTransformComponent{{0.0F, 0.0F}, {1.0F, 1.0F}, 0.0F});
  reg.AddComponent(
      e1, TriangleColliderComponent{{0.0F, 0.0F}, {std::numeric_limits<float>::quiet_NaN(), 0.0F}, {10.0F, 10.0F}});
  reg.AddComponent(e1, EntityMaskComponent{});

  const Entity e2 = reg.CreateEntity();
  reg.AddComponent(e2, GlobalTransformComponent{{0.0F, 0.0F}, {1.0F, 1.0F}, 0.0F});
  reg.AddComponent(e2, BoxColliderComponent{20, 20});
  reg.AddComponent(e2, EntityMaskComponent{});

  KDTreeCollisionSystem kdtree(true);
  ContextFacade ctx(&reg, 1.0F / 60.0F, nullptr, nullptr);
  kdtree(ctx);
  // Only the valid box should be admitted; the triangle with a NaN vertex must be rejected.
  CheckEq(kdtree.LastSubmittedBoxCount(), static_cast<size_t>(1),
          "KDTreeCollisionSystem rejects TriangleCollider with NaN secondary vertex");
  reg.ValidateInvariants();
}

void TestCollinearTrianglePointInTriangle() {
  const glm::vec2 v0{0.0F, 0.0F};
  const glm::vec2 v1{2.0F, 0.0F};
  const glm::vec2 v2{4.0F, 0.0F};
  Check(!octarine::collision::PointInTriangle({100.0F, 0.0F}, v0, v1, v2),
        "PointInTriangle rejects distant point on collinear degenerate triangle line");
  Check(octarine::collision::PointInTriangle({2.0F, 0.0F}, v0, v1, v2),
        "PointInTriangle accepts point lying on collinear degenerate triangle segment");
  Check(!octarine::collision::TrianglesIntersect(v0, v1, v2, {50.0F, 0.0F}, {52.0F, 0.0F}, {54.0F, 0.0F}),
        "TrianglesIntersect rejects disjoint collinear degenerate triangles");
}

void TestParticleLutAdversarialKeyframes() {
  using namespace octarine::particles;
  // Wide finite timestamp span (-FLT_MAX .. FLT_MAX) overflows float subtraction to +Inf -> Inf/Inf = NaN.
  const std::vector<FloatKeyframe> wideKeys = {
      {std::numeric_limits<float>::lowest(), 1.0F},
      {std::numeric_limits<float>::max(), 5.0F},
  };
  BakedFloatLut wideLut{};
  ParticleEffectRegistry::BakeFloatLut(wideKeys, CurveInterp::Linear, wideLut, 1.0F);
  bool allFinite = true;
  for (const float sample : wideLut.samples) {
    if (!std::isfinite(sample)) allFinite = false;
  }
  Check(allFinite, "BakeFloatLut produces finite samples even for extreme finite keyframe timestamps");

  // NaN timestamps must not break strict weak ordering or poison LUT samples.
  const std::vector<FloatKeyframe> nanKeys = {
      {1.0F, 4.0F},
      {std::numeric_limits<float>::quiet_NaN(), 9.0F},
      {0.0F, 2.0F},
  };
  BakedFloatLut nanLut{};
  ParticleEffectRegistry::BakeFloatLut(nanKeys, CurveInterp::Linear, nanLut, 1.0F);
  Check(std::isfinite(nanLut.Sample(0.0F)) && std::abs(nanLut.Sample(0.0F) - 2.0F) < 1e-3F,
        "BakeFloatLut ignores NaN-timestamp keyframes and preserves valid ordering at t=0");
  Check(std::isfinite(nanLut.Sample(1.0F)) && std::abs(nanLut.Sample(1.0F) - 4.0F) < 1e-3F,
        "BakeFloatLut ignores NaN-timestamp keyframes and preserves valid ordering at t=1");

  const std::vector<ColorKeyframe> wideColorKeys = {
      {std::numeric_limits<float>::lowest(), SDL_FColor{0.2F, 0.4F, 0.6F, 1.0F}},
      {std::numeric_limits<float>::max(), SDL_FColor{0.8F, 0.6F, 0.4F, 1.0F}},
  };
  BakedColorLut colorLut{};
  ParticleEffectRegistry::BakeColorLut(wideColorKeys, CurveInterp::Linear, colorLut);
  const SDL_FColor mid = colorLut.Sample(0.5F);
  Check(std::isfinite(mid.r) && std::isfinite(mid.g) && std::isfinite(mid.b) && std::isfinite(mid.a),
        "BakeColorLut produces finite samples for extreme finite keyframe timestamps");
}

void TestParseFontPixelSizeAndQuantizeScale() {
  const float infPx = octarine::ui::ParseFontPixelSize("ui-inf");
  Check(std::isfinite(infPx) && infPx == 16.0F, "ParseFontPixelSize rejects +Inf and falls back to 16");
  const float hugePx = octarine::ui::ParseFontPixelSize("ui-1e99");
  Check(std::isfinite(hugePx) && hugePx == 16.0F, "ParseFontPixelSize rejects overflow-to-Inf and falls back to 16");

  // Large finite scale must saturate to 800, not overflow int and wrap to 10.
  CheckEq(octarine::ui::QuantizeFontScaleKey(1e10F), 800, "QuantizeFontScaleKey(1e10F) saturates to 800");
  CheckEq(octarine::ui::QuantizeFontScaleKey(std::numeric_limits<float>::infinity()), 800,
          "QuantizeFontScaleKey(+Inf) saturates to 800");
  CheckEq(octarine::ui::QuantizeFontScaleKey(-std::numeric_limits<float>::infinity()), 10,
          "QuantizeFontScaleKey(-Inf) saturates to 10");
  CheckEq(octarine::ui::QuantizeFontScaleKey(std::numeric_limits<float>::quiet_NaN()), 100,
          "QuantizeFontScaleKey(NaN) falls back to unit scale 100");

  // MeasureTextLabel with huge wrapWidth * uiScale must not wrap effWrap negative to 1px.
  TextLabelComponent lbl{};
  lbl.fontId = "default-16";
  lbl.text = "hello world";
  lbl.wrapWidth = 1000000000;
  const glm::vec2 measured = octarine::ui::MeasureTextLabel(nullptr, lbl, 0, 4.0F);
  Check(measured.x > 10.0F, "MeasureTextLabel huge wrapWidth * uiScale does not wrap effWrap to 1px");
}

void TestKDTreeLargeCapsuleSymmetryAndHugeBoxSpan() {
  // Reproduces minimized 39-byte crasher: large finite capsule vs small line caused
  // float lenSq overflow -> +Inf/+Inf = NaN in PointSegmentDistanceSq, breaking
  // Box::intersects symmetry and causing KDTree to diverge from brute-force oracle.
  Box cap{};
  cap.entity = Entity{12};
  cap.entityMask = 15U;
  cap.collisionMask = 15U;
  cap.minX = -1.71569e38F;
  cap.minY = -1.71569e38F;
  cap.maxX = 1.71569e38F;
  cap.maxY = 1.71569e38F;
  cap.cx = 8.08022e11F;
  cap.cy = -8.08022e23F;
  cap.hx = 7.85378e11F;
  cap.hy = -7.85378e23F;
  cap.rot = {1.71569e38F, 0.0F};
  cap.shape = ColliderShape::Capsule;

  Box line{};
  line.entity = Entity{14};
  line.entityMask = 15U;
  line.collisionMask = 15U;
  line.minX = -14.5252F;
  line.minY = -44.6542F;
  line.maxX = -8.51257F;
  line.maxY = -34.9851F;
  line.cx = -8.51257F;
  line.cy = -44.6542F;
  line.hx = -14.5252F;
  line.hy = -34.9851F;
  line.rot = {0.0F, 0.0F};
  line.shape = ColliderShape::Line;

  const bool capVsLine = cap.intersects(line);
  const bool lineVsCap = line.intersects(cap);
  CheckEq(capVsLine, lineVsCap, "Box::intersects is symmetric for large finite capsule vs line");

  const float d = octarine::collision::PointSegmentDistanceSq({-8.51257F, -44.6542F}, {8.08022e11F, -8.08022e23F},
                                                              {7.85378e11F, -7.85378e23F});
  Check(!std::isnan(d), "PointSegmentDistanceSq never returns NaN for finite large segment");
}

void TestDegenerateTrianglePairSymmetry() {
  // Minimized crasher: degenerate point triangle vs degenerate segment triangle.
  // Tolerance mismatch (1e-12f in PointInTriangle vs == 0.0f in TrianglesIntersect)
  // caused TrianglesIntersect(a, b) != TrianglesIntersect(b, a).
  const glm::vec2 a0{-499.893F, 1e-12F};
  const glm::vec2 b0{1e-12F, 1e-12F};
  const glm::vec2 b2{-1e8F, -0.0001F};
  const bool ab = octarine::collision::TrianglesIntersect(a0, a0, a0, b0, b0, b2);
  const bool ba = octarine::collision::TrianglesIntersect(b0, b0, b2, a0, a0, a0);
  CheckEq(ab, ba, "TrianglesIntersect is symmetric for degenerate point vs degenerate segment");
}

void TestTinyTriangleVsInteriorPointSymmetry() {
  // Minimized crasher: tiny valid triangle (|Cross2D| ~ 1.8e-12) vs interior point triangle.
  // Threshold mismatch (1e-6f in TrianglesIntersect vs 1e-12f in PointInTriangle) treated
  // the tiny triangle as edge-only when passed first and filled when passed second.
  const glm::vec2 p{1e-12F, 1e-12F};
  const glm::vec2 v0{-4.95752e-10F, -4.98895e-10F};
  const glm::vec2 v1{0.00214751F, 3.08974e-10F};
  const glm::vec2 v2{-4.99e-10F, 3.77471e-10F};
  const bool ab = octarine::collision::TrianglesIntersect(p, p, p, v0, v1, v2);
  const bool ba = octarine::collision::TrianglesIntersect(v0, v1, v2, p, p, p);
  CheckEq(ab, ba, "TrianglesIntersect is symmetric for tiny valid triangle vs interior point");
}

}  // namespace

OCTARINE_TEST_SUITE(CoreMathFuzzRegressionTest) {
  TestIntersectRectsOverflow();
  TestOffsetColorRgbOverflow();
  TestBoxColliderNegativeDimensions();
  TestTriangleNaNVertexFiltered();
  TestCollinearTrianglePointInTriangle();
  TestParticleLutAdversarialKeyframes();
  TestParseFontPixelSizeAndQuantizeScale();
  TestKDTreeLargeCapsuleSymmetryAndHugeBoxSpan();
  TestDegenerateTrianglePairSymmetry();
  TestTinyTriangleVsInteriorPointSymmetry();
  return octarine::test::ReportSummary("CoreMathFuzzRegressionTest");
}
