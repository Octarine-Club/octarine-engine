#include "Debug/Panels/ParticleStudioWidgets.h"

#if defined(OCTARINE_WITH_IMGUI) && !defined(OCTARINE_SHIPPED)

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <vector>

#include "imgui.h"

namespace octarine::debug {

namespace {

constexpr std::size_t kMinCurveKeys = 2U;
constexpr std::size_t kMaxCurveKeys = 6U;
constexpr std::size_t kMinGradientStops = 2U;
constexpr std::size_t kMaxGradientStops = 8U;
constexpr float kMinKeySeparation = 0.01F;
constexpr float kHandleHitRadiusSq = 81.0F;
constexpr float kCurveCanvasHeight = 96.0F;
constexpr float kGradientBarHeight = 24.0F;
constexpr float kGradientMarkerHeight = 12.0F;

[[nodiscard]] ImU32 ToImU32(const SDL_FColor c) noexcept {
  return ImGui::ColorConvertFloat4ToU32(ImVec4(std::clamp(c.r, 0.0F, 1.0F), std::clamp(c.g, 0.0F, 1.0F),
                                               std::clamp(c.b, 0.0F, 1.0F), std::clamp(c.a, 0.0F, 1.0F)));
}

[[nodiscard]] SDL_FColor LerpColor(const SDL_FColor a, const SDL_FColor b, const float frac) noexcept {
  return SDL_FColor{
      a.r + ((b.r - a.r) * frac),
      a.g + ((b.g - a.g) * frac),
      a.b + ((b.b - a.b) * frac),
      a.a + ((b.a - a.a) * frac),
  };
}

[[nodiscard]] float SampleCurveValue(const std::vector<octarine::particles::FloatKeyframe>& keys,
                                     const octarine::particles::CurveInterp interp, const float t,
                                     const float fallback) noexcept {
  if (keys.empty()) {
    return fallback;
  }
  if (keys.size() == 1U || t <= keys.front().t) {
    return keys.front().value;
  }
  if (t >= keys.back().t) {
    return keys.back().value;
  }
  for (std::size_t i = 0U; i + 1U < keys.size(); ++i) {
    const auto& a = keys[i];
    const auto& b = keys[i + 1U];
    if (t <= b.t) {
      if (interp == octarine::particles::CurveInterp::Step || (b.t - a.t) <= 1e-5F) {
        return a.value;
      }
      const float frac = (t - a.t) / (b.t - a.t);
      return a.value + ((b.value - a.value) * frac);
    }
  }
  return keys.back().value;
}

[[nodiscard]] SDL_FColor SampleGradientColor(const std::vector<octarine::particles::ColorKeyframe>& stops,
                                             const octarine::particles::CurveInterp interp, const float t) noexcept {
  constexpr SDL_FColor kWhite{1.0F, 1.0F, 1.0F, 1.0F};
  if (stops.empty()) {
    return kWhite;
  }
  if (stops.size() == 1U || t <= stops.front().t) {
    return stops.front().color;
  }
  if (t >= stops.back().t) {
    return stops.back().color;
  }
  for (std::size_t i = 0U; i + 1U < stops.size(); ++i) {
    const auto& a = stops[i];
    const auto& b = stops[i + 1U];
    if (t <= b.t) {
      if (interp == octarine::particles::CurveInterp::Step || (b.t - a.t) <= 1e-5F) {
        return a.color;
      }
      const float frac = (t - a.t) / (b.t - a.t);
      return LerpColor(a.color, b.color, frac);
    }
  }
  return stops.back().color;
}

[[nodiscard]] ImVec2 CurveToScreen(const ImVec2 origin, const ImVec2 size, const float t, const float val,
                                   const float minVal, const float maxVal) noexcept {
  const float span = std::max(1e-4F, maxVal - minVal);
  const float normY = std::clamp((val - minVal) / span, 0.0F, 1.0F);
  return {origin.x + (std::clamp(t, 0.0F, 1.0F) * size.x), origin.y + ((1.0F - normY) * size.y)};
}

void DrawInterpToggleButton(octarine::particles::CurveInterp& interp, bool& edited) {
  const bool isStep = (interp == octarine::particles::CurveInterp::Step);
  if (ImGui::SmallButton(isStep ? "Step" : "Linear")) {
    interp = isStep ? octarine::particles::CurveInterp::Linear : octarine::particles::CurveInterp::Step;
    edited = true;
  }
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip("Toggle curve interpolation between Linear and Step");
  }
}

void EnsureSeededFloatCurve(std::vector<octarine::particles::FloatKeyframe>& keys, const float minVal,
                            const float maxVal) {
  const float defVal = std::clamp(1.0F, minVal, maxVal);
  if (keys.empty()) {
    keys.push_back({0.0F, defVal});
    keys.push_back({1.0F, defVal});
    return;
  }
  if (keys.size() == 1U) {
    const float existingT = std::clamp(keys[0].t, 0.0F, 1.0F);
    const float secondT = (existingT < 0.5F) ? 1.0F : 0.0F;
    keys.push_back({secondT, keys[0].value});
    std::sort(keys.begin(), keys.end(), [](const auto& a, const auto& b) noexcept { return a.t < b.t; });
  }
}

[[nodiscard]] int InsertFloatKeyAtLargestGap(std::vector<octarine::particles::FloatKeyframe>& keys,
                                             const octarine::particles::CurveInterp interp, const float minVal,
                                             const float maxVal) {
  EnsureSeededFloatCurve(keys, minVal, maxVal);
  if (keys.size() >= kMaxCurveKeys) {
    return static_cast<int>(keys.size()) - 1;
  }
  std::size_t bestIdx = 0U;
  float bestGap = -1.0F;
  for (std::size_t i = 0U; i + 1U < keys.size(); ++i) {
    const float gap = keys[i + 1U].t - keys[i].t;
    if (gap > bestGap) {
      bestGap = gap;
      bestIdx = i;
    }
  }
  const float midT = 0.5F * (keys[bestIdx].t + keys[bestIdx + 1U].t);
  const float midV = std::clamp(SampleCurveValue(keys, interp, midT, 1.0F), minVal, maxVal);
  const auto insertPos = keys.begin() + static_cast<std::ptrdiff_t>(bestIdx + 1U);
  keys.insert(insertPos, {midT, midV});
  return static_cast<int>(bestIdx + 1U);
}

[[nodiscard]] int InsertFloatKeyAt(std::vector<octarine::particles::FloatKeyframe>& keys, const float t,
                                   const float val) {
  if (keys.size() >= kMaxCurveKeys) {
    return -1;
  }
  const auto it = std::find_if(keys.begin(), keys.end(), [t](const auto& k) noexcept { return k.t > t; });
  const int insertedIdx = static_cast<int>(std::distance(keys.begin(), it));
  keys.insert(it, {t, val});
  return insertedIdx;
}

void DrawCurveBackdrop(ImDrawList* drawList, const ImVec2 p0, const ImVec2 size, const float minVal,
                       const float maxVal) {
  const ImVec2 p1{p0.x + size.x, p0.y + size.y};
  drawList->AddRectFilled(p0, p1, IM_COL32(22, 24, 30, 255), 3.0F);
  for (int i = 1; i < 4; ++i) {
    const float gx = p0.x + (size.x * (static_cast<float>(i) * 0.25F));
    drawList->AddLine(ImVec2(gx, p0.y), ImVec2(gx, p1.y), IM_COL32(48, 52, 62, 180));
  }
  const float midY = p0.y + (size.y * 0.5F);
  drawList->AddLine(ImVec2(p0.x, midY), ImVec2(p1.x, midY), IM_COL32(55, 60, 72, 190));
  drawList->AddRect(p0, p1, IM_COL32(82, 90, 108, 255), 3.0F);

  char buf[24]{};
  std::snprintf(buf, sizeof(buf), "%.2f", static_cast<double>(maxVal));
  drawList->AddText(ImVec2(p0.x + 4.0F, p0.y + 2.0F), IM_COL32(150, 160, 180, 190), buf);
  std::snprintf(buf, sizeof(buf), "%.2f", static_cast<double>(minVal));
  drawList->AddText(ImVec2(p0.x + 4.0F, p1.y - 14.0F), IM_COL32(150, 160, 180, 190), buf);
}

void DrawCurvePolyline(ImDrawList* drawList, const std::vector<octarine::particles::FloatKeyframe>& keys,
                       const octarine::particles::CurveInterp interp, const ImVec2 p0, const ImVec2 size,
                       const float minVal, const float maxVal) {
  constexpr ImU32 kLineCol = IM_COL32(110, 210, 255, 255);
  if (keys.empty()) {
    const float y = CurveToScreen(p0, size, 0.0F, std::clamp(1.0F, minVal, maxVal), minVal, maxVal).y;
    drawList->AddLine(ImVec2(p0.x, y), ImVec2(p0.x + size.x, y), IM_COL32(110, 210, 255, 140), 1.5F);
    return;
  }

  std::vector<ImVec2> pts;
  pts.reserve((keys.size() * 2U) + 2U);
  const ImVec2 firstPt = CurveToScreen(p0, size, keys.front().t, keys.front().value, minVal, maxVal);
  if (keys.front().t > 0.0F) {
    pts.emplace_back(p0.x, firstPt.y);
  }
  pts.push_back(firstPt);

  for (std::size_t i = 1U; i < keys.size(); ++i) {
    const ImVec2 prev = pts.back();
    const ImVec2 next = CurveToScreen(p0, size, keys[i].t, keys[i].value, minVal, maxVal);
    if (interp == octarine::particles::CurveInterp::Step) {
      pts.emplace_back(next.x, prev.y);
    }
    pts.push_back(next);
  }
  if (keys.back().t < 1.0F) {
    pts.emplace_back(p0.x + size.x, pts.back().y);
  }
  drawList->AddPolyline(pts.data(), static_cast<int>(pts.size()), kLineCol, ImDrawFlags_None, 2.0F);
}

void DrawCurveHandles(ImDrawList* drawList, const std::vector<octarine::particles::FloatKeyframe>& keys,
                      const ImVec2 p0, const ImVec2 size, const float minVal, const float maxVal,
                      const int selectedIdx) {
  for (std::size_t i = 0U; i < keys.size(); ++i) {
    const ImVec2 pt = CurveToScreen(p0, size, keys[i].t, keys[i].value, minVal, maxVal);
    const bool isSel = (static_cast<int>(i) == selectedIdx);
    const ImU32 fill = isSel ? IM_COL32(255, 206, 84, 255) : IM_COL32(235, 240, 250, 255);
    drawList->AddCircleFilled(pt, isSel ? 5.5F : 4.5F, fill);
    drawList->AddCircle(pt, isSel ? 5.5F : 4.5F, IM_COL32(20, 22, 28, 255), 0, 1.5F);
  }
}

[[nodiscard]] int FindHitCurveHandle(const std::vector<octarine::particles::FloatKeyframe>& keys, const ImVec2 p0,
                                     const ImVec2 size, const float minVal, const float maxVal,
                                     const ImVec2 mouse) noexcept {
  int bestIdx = -1;
  float bestDistSq = kHandleHitRadiusSq;
  for (std::size_t i = 0U; i < keys.size(); ++i) {
    const ImVec2 pt = CurveToScreen(p0, size, keys[i].t, keys[i].value, minVal, maxVal);
    const float dx = mouse.x - pt.x;
    const float dy = mouse.y - pt.y;
    const float distSq = (dx * dx) + (dy * dy);
    if (distSq <= bestDistSq) {
      bestDistSq = distSq;
      bestIdx = static_cast<int>(i);
    }
  }
  return bestIdx;
}

[[nodiscard]] bool ApplyCurveHandleDrag(std::vector<octarine::particles::FloatKeyframe>& keys, const int dragIdx,
                                        const ImVec2 p0, const ImVec2 size, const float minVal, const float maxVal,
                                        const ImVec2 mouse) noexcept {
  if (dragIdx < 0 || static_cast<std::size_t>(dragIdx) >= keys.size()) {
    return false;
  }
  const auto idx = static_cast<std::size_t>(dragIdx);
  const float minT = (idx == 0U) ? 0.0F : (keys[idx - 1U].t + kMinKeySeparation);
  const float maxT = (idx + 1U >= keys.size()) ? 1.0F : (keys[idx + 1U].t - kMinKeySeparation);
  const float rawT = (size.x > 1.0F) ? ((mouse.x - p0.x) / size.x) : 0.0F;
  const float rawNormY = (size.y > 1.0F) ? (1.0F - ((mouse.y - p0.y) / size.y)) : 0.5F;
  const float nextT = std::clamp(rawT, minT, std::max(minT, maxT));
  const float nextV = minVal + (std::clamp(rawNormY, 0.0F, 1.0F) * (maxVal - minVal));

  const bool changed = (std::abs(keys[idx].t - nextT) > 1e-4F) || (std::abs(keys[idx].value - nextV) > 1e-4F);
  keys[idx].t = nextT;
  keys[idx].value = nextV;
  return changed;
}

[[nodiscard]] bool HandleCurveLeftClick(std::vector<octarine::particles::FloatKeyframe>& keys, const ImVec2 p0,
                                        const ImVec2 size, const float minVal, const float maxVal, const ImVec2 mouse,
                                        int& selectedIdx, int& draggingIdx) {
  const int hit = FindHitCurveHandle(keys, p0, size, minVal, maxVal, mouse);
  if (hit >= 0) {
    selectedIdx = hit;
    draggingIdx = hit;
    return false;
  }
  if (!ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) || keys.size() >= kMaxCurveKeys) {
    return false;
  }
  EnsureSeededFloatCurve(keys, minVal, maxVal);
  if (keys.size() >= kMaxCurveKeys) {
    return false;
  }
  const float newT = std::clamp((mouse.x - p0.x) / std::max(1.0F, size.x), 0.0F, 1.0F);
  const float newV =
      minVal + (std::clamp(1.0F - ((mouse.y - p0.y) / std::max(1.0F, size.y)), 0.0F, 1.0F) * (maxVal - minVal));
  selectedIdx = InsertFloatKeyAt(keys, newT, newV);
  draggingIdx = selectedIdx;
  return selectedIdx >= 0;
}

[[nodiscard]] bool HandleCurveRightClick(std::vector<octarine::particles::FloatKeyframe>& keys, const ImVec2 p0,
                                         const ImVec2 size, const float minVal, const float maxVal, const ImVec2 mouse,
                                         int& selectedIdx, int& draggingIdx) {
  if (keys.size() <= kMinCurveKeys) {
    return false;
  }
  const int hit = FindHitCurveHandle(keys, p0, size, minVal, maxVal, mouse);
  if (hit < 0) {
    return false;
  }
  keys.erase(keys.begin() + hit);
  selectedIdx = std::clamp(selectedIdx, 0, static_cast<int>(keys.size()) - 1);
  draggingIdx = -1;
  return true;
}

[[nodiscard]] bool HandleCurveCanvasInput(std::vector<octarine::particles::FloatKeyframe>& keys, const ImVec2 p0,
                                          const ImVec2 size, const float minVal, const float maxVal, int& selectedIdx,
                                          int& draggingIdx) {
  const ImVec2 mouse = ImGui::GetIO().MousePos;
  const bool hovered = ImGui::IsItemHovered();
  bool edited = false;

  if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
    edited = HandleCurveLeftClick(keys, p0, size, minVal, maxVal, mouse, selectedIdx, draggingIdx) || edited;
  }
  if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
    edited = HandleCurveRightClick(keys, p0, size, minVal, maxVal, mouse, selectedIdx, draggingIdx) || edited;
  }
  if (draggingIdx >= 0) {
    if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
      edited = ApplyCurveHandleDrag(keys, draggingIdx, p0, size, minVal, maxVal, mouse) || edited;
    } else {
      draggingIdx = -1;
    }
  }
  return edited;
}

[[nodiscard]] bool DrawSelectedCurveKeyFields(std::vector<octarine::particles::FloatKeyframe>& keys,
                                              const int selectedIdx, const float minVal, const float maxVal) {
  if (selectedIdx < 0 || static_cast<std::size_t>(selectedIdx) >= keys.size()) {
    return false;
  }
  const auto idx = static_cast<std::size_t>(selectedIdx);
  const float minT = (idx == 0U) ? 0.0F : (keys[idx - 1U].t + kMinKeySeparation);
  const float maxT = (idx + 1U >= keys.size()) ? 1.0F : (keys[idx + 1U].t - kMinKeySeparation);
  bool edited = false;

  ImGui::SetNextItemWidth(76.0F);
  if (ImGui::DragFloat("t##curve_t", &keys[idx].t, 0.01F, minT, std::max(minT, maxT), "%.2f")) {
    keys[idx].t = std::clamp(keys[idx].t, minT, std::max(minT, maxT));
    edited = true;
  }
  ImGui::SameLine();
  ImGui::SetNextItemWidth(86.0F);
  if (ImGui::DragFloat("val##curve_v", &keys[idx].value, 0.02F, minVal, maxVal, "%.2f")) {
    keys[idx].value = std::clamp(keys[idx].value, minVal, maxVal);
    edited = true;
  }
  return edited;
}

void DrawCheckerboardBar(ImDrawList* drawList, const ImVec2 p0, const ImVec2 size) {
  constexpr float kCell = 6.0F;
  const float endX = p0.x + size.x;
  const float endY = p0.y + size.y;
  const int rows = static_cast<int>(std::ceil(size.y / kCell));
  const int cols = static_cast<int>(std::ceil(size.x / kCell));
  for (int row = 0; row < rows; ++row) {
    const float y = p0.y + (static_cast<float>(row) * kCell);
    for (int col = 0; col < cols; ++col) {
      const float x = p0.x + (static_cast<float>(col) * kCell);
      const ImU32 c = (((row + col) & 1) == 0) ? IM_COL32(68, 72, 82, 255) : IM_COL32(46, 50, 58, 255);
      drawList->AddRectFilled(ImVec2(x, y), ImVec2(std::min(x + kCell, endX), std::min(y + kCell, endY)), c);
    }
  }
}

void DrawGradientBarSegments(ImDrawList* drawList, const std::vector<octarine::particles::ColorKeyframe>& stops,
                             const octarine::particles::CurveInterp interp, const ImVec2 p0, const ImVec2 barSize) {
  DrawCheckerboardBar(drawList, p0, barSize);
  const ImVec2 p1{p0.x + barSize.x, p0.y + barSize.y};
  if (stops.empty()) {
    drawList->AddRectFilled(p0, p1, IM_COL32(255, 255, 255, 255));
    drawList->AddRect(p0, p1, IM_COL32(90, 98, 114, 255));
    return;
  }

  const float firstX = p0.x + (std::clamp(stops.front().t, 0.0F, 1.0F) * barSize.x);
  if (firstX > p0.x) {
    drawList->AddRectFilled(p0, ImVec2(firstX, p1.y), ToImU32(stops.front().color));
  }
  for (std::size_t i = 0U; i + 1U < stops.size(); ++i) {
    const float x0 = p0.x + (std::clamp(stops[i].t, 0.0F, 1.0F) * barSize.x);
    const float x1 = p0.x + (std::clamp(stops[i + 1U].t, 0.0F, 1.0F) * barSize.x);
    const ImU32 cLeft = ToImU32(stops[i].color);
    const ImU32 cRight = (interp == octarine::particles::CurveInterp::Step) ? cLeft : ToImU32(stops[i + 1U].color);
    drawList->AddRectFilledMultiColor(ImVec2(x0, p0.y), ImVec2(x1, p1.y), cLeft, cRight, cRight, cLeft);
  }
  const float lastX = p0.x + (std::clamp(stops.back().t, 0.0F, 1.0F) * barSize.x);
  if (lastX < p1.x) {
    drawList->AddRectFilled(ImVec2(lastX, p0.y), p1, ToImU32(stops.back().color));
  }
  drawList->AddRect(p0, p1, IM_COL32(90, 98, 114, 255));
}

void DrawGradientStopMarkers(ImDrawList* drawList, const std::vector<octarine::particles::ColorKeyframe>& stops,
                             const ImVec2 p0, const ImVec2 barSize, const int selectedIdx) {
  const float topY = p0.y + barSize.y + 1.0F;
  const float botY = topY + kGradientMarkerHeight - 2.0F;
  for (std::size_t i = 0U; i < stops.size(); ++i) {
    const float cx = p0.x + (std::clamp(stops[i].t, 0.0F, 1.0F) * barSize.x);
    const bool isSel = (static_cast<int>(i) == selectedIdx);
    const ImVec2 tip{cx, topY};
    const ImVec2 left{cx - 5.5F, botY};
    const ImVec2 right{cx + 5.5F, botY};
    const SDL_FColor opaque{stops[i].color.r, stops[i].color.g, stops[i].color.b, 1.0F};
    drawList->AddTriangleFilled(tip, left, right, ToImU32(opaque));
    const ImU32 border = isSel ? IM_COL32(255, 206, 84, 255) : IM_COL32(20, 22, 28, 255);
    drawList->AddTriangle(tip, left, right, border, isSel ? 2.0F : 1.0F);
  }
}

void EnsureSeededGradient(std::vector<octarine::particles::ColorKeyframe>& stops) {
  if (stops.empty()) {
    stops.push_back({0.0F, SDL_FColor{1.0F, 1.0F, 1.0F, 1.0F}});
    stops.push_back({1.0F, SDL_FColor{1.0F, 1.0F, 1.0F, 0.0F}});
    return;
  }
  if (stops.size() == 1U) {
    const float secondT = (stops[0].t < 0.5F) ? 1.0F : 0.0F;
    stops.push_back({secondT, stops[0].color});
    std::sort(stops.begin(), stops.end(), [](const auto& a, const auto& b) noexcept { return a.t < b.t; });
  }
}

[[nodiscard]] int InsertGradientStopAtLargestGap(std::vector<octarine::particles::ColorKeyframe>& stops,
                                                 const octarine::particles::CurveInterp interp) {
  EnsureSeededGradient(stops);
  if (stops.size() >= kMaxGradientStops) {
    return static_cast<int>(stops.size()) - 1;
  }
  std::size_t bestIdx = 0U;
  float bestGap = -1.0F;
  for (std::size_t i = 0U; i + 1U < stops.size(); ++i) {
    const float gap = stops[i + 1U].t - stops[i].t;
    if (gap > bestGap) {
      bestGap = gap;
      bestIdx = i;
    }
  }
  const float midT = 0.5F * (stops[bestIdx].t + stops[bestIdx + 1U].t);
  const SDL_FColor midCol = SampleGradientColor(stops, interp, midT);
  stops.insert(stops.begin() + static_cast<std::ptrdiff_t>(bestIdx + 1U), {midT, midCol});
  return static_cast<int>(bestIdx + 1U);
}

[[nodiscard]] int FindHitGradientStop(const std::vector<octarine::particles::ColorKeyframe>& stops, const ImVec2 p0,
                                      const ImVec2 barSize, const ImVec2 mouse) noexcept {
  int bestIdx = -1;
  float bestDx = 9.0F;
  for (std::size_t i = 0U; i < stops.size(); ++i) {
    const float cx = p0.x + (std::clamp(stops[i].t, 0.0F, 1.0F) * barSize.x);
    const float dx = std::abs(mouse.x - cx);
    if (dx <= bestDx) {
      bestDx = dx;
      bestIdx = static_cast<int>(i);
    }
  }
  return bestIdx;
}

[[nodiscard]] bool HandleGradientLeftClick(std::vector<octarine::particles::ColorKeyframe>& stops,
                                           const octarine::particles::CurveInterp interp, const ImVec2 p0,
                                           const ImVec2 barSize, const ImVec2 mouse, int& selectedIdx,
                                           int& draggingIdx) {
  const int hit = FindHitGradientStop(stops, p0, barSize, mouse);
  if (hit >= 0) {
    selectedIdx = hit;
    draggingIdx = hit;
    return false;
  }
  if (!ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) || stops.size() >= kMaxGradientStops) {
    return false;
  }
  EnsureSeededGradient(stops);
  const float newT = std::clamp((mouse.x - p0.x) / std::max(1.0F, barSize.x), 0.0F, 1.0F);
  const SDL_FColor sampled = SampleGradientColor(stops, interp, newT);
  const auto it = std::find_if(stops.begin(), stops.end(), [newT](const auto& s) noexcept { return s.t > newT; });
  selectedIdx = static_cast<int>(std::distance(stops.begin(), it));
  stops.insert(it, {newT, sampled});
  draggingIdx = selectedIdx;
  return true;
}

[[nodiscard]] bool HandleGradientRightClick(std::vector<octarine::particles::ColorKeyframe>& stops, const ImVec2 p0,
                                            const ImVec2 barSize, const ImVec2 mouse, int& selectedIdx,
                                            int& draggingIdx) {
  if (stops.size() <= kMinGradientStops) {
    return false;
  }
  const int hit = FindHitGradientStop(stops, p0, barSize, mouse);
  if (hit < 0) {
    return false;
  }
  stops.erase(stops.begin() + hit);
  selectedIdx = std::clamp(selectedIdx, 0, static_cast<int>(stops.size()) - 1);
  draggingIdx = -1;
  return true;
}

[[nodiscard]] bool ApplyGradientStopDrag(std::vector<octarine::particles::ColorKeyframe>& stops, const ImVec2 p0,
                                         const ImVec2 barSize, const ImVec2 mouse, int& draggingIdx) noexcept {
  if (draggingIdx < 0 || static_cast<std::size_t>(draggingIdx) >= stops.size()) {
    draggingIdx = -1;
    return false;
  }
  if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
    draggingIdx = -1;
    return false;
  }
  const auto idx = static_cast<std::size_t>(draggingIdx);
  const float minT = (idx == 0U) ? 0.0F : (stops[idx - 1U].t + kMinKeySeparation);
  const float maxT = (idx + 1U >= stops.size()) ? 1.0F : (stops[idx + 1U].t - kMinKeySeparation);
  const float nextT = std::clamp((mouse.x - p0.x) / std::max(1.0F, barSize.x), minT, std::max(minT, maxT));
  const bool changed = std::abs(stops[idx].t - nextT) > 1e-4F;
  stops[idx].t = nextT;
  return changed;
}

[[nodiscard]] bool HandleGradientBarInput(std::vector<octarine::particles::ColorKeyframe>& stops,
                                          const octarine::particles::CurveInterp interp, const ImVec2 p0,
                                          const ImVec2 barSize, int& selectedIdx, int& draggingIdx) {
  const ImVec2 mouse = ImGui::GetIO().MousePos;
  const bool hovered = ImGui::IsItemHovered();
  bool edited = false;

  if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
    edited = HandleGradientLeftClick(stops, interp, p0, barSize, mouse, selectedIdx, draggingIdx) || edited;
  }
  if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
    edited = HandleGradientRightClick(stops, p0, barSize, mouse, selectedIdx, draggingIdx) || edited;
  }
  edited = ApplyGradientStopDrag(stops, p0, barSize, mouse, draggingIdx) || edited;
  return edited;
}

[[nodiscard]] bool DrawSelectedGradientStopFields(std::vector<octarine::particles::ColorKeyframe>& stops,
                                                  const int selectedIdx) {
  if (selectedIdx < 0 || static_cast<std::size_t>(selectedIdx) >= stops.size()) {
    return false;
  }
  const auto idx = static_cast<std::size_t>(selectedIdx);
  const float minT = (idx == 0U) ? 0.0F : (stops[idx - 1U].t + kMinKeySeparation);
  const float maxT = (idx + 1U >= stops.size()) ? 1.0F : (stops[idx + 1U].t - kMinKeySeparation);
  bool edited = false;

  ImGui::SetNextItemWidth(68.0F);
  if (ImGui::DragFloat("t##stop_t", &stops[idx].t, 0.01F, minT, std::max(minT, maxT), "%.2f")) {
    stops[idx].t = std::clamp(stops[idx].t, minT, std::max(minT, maxT));
    edited = true;
  }
  ImGui::SameLine();
  std::array<float, 4> rgba{stops[idx].color.r, stops[idx].color.g, stops[idx].color.b, stops[idx].color.a};
  if (ImGui::ColorEdit4("Stop##stop_col", rgba.data(), ImGuiColorEditFlags_AlphaBar | ImGuiColorEditFlags_Float)) {
    stops[idx].color = SDL_FColor{rgba[0], rgba[1], rgba[2], rgba[3]};
    edited = true;
  }
  return edited;
}

}  // namespace

bool DrawFloatCurveEditor(const char* label, std::vector<octarine::particles::FloatKeyframe>& keys,
                          octarine::particles::CurveInterp& interp, const float minVal, const float maxVal) {
  ImGui::PushID(label);
  ImGuiStorage* storage = ImGui::GetStateStorage();
  const ImGuiID selId = ImGui::GetID("sel_key");
  const ImGuiID dragId = ImGui::GetID("drag_key");
  int selectedIdx = storage->GetInt(selId, 0);
  int draggingIdx = storage->GetInt(dragId, -1);
  if (keys.empty()) {
    selectedIdx = -1;
    draggingIdx = -1;
  } else {
    selectedIdx = std::clamp(selectedIdx, 0, static_cast<int>(keys.size()) - 1);
  }

  bool edited = false;
  ImGui::TextUnformatted(label);
  ImGui::SameLine();
  DrawInterpToggleButton(interp, edited);
  ImGui::SameLine();
  ImGui::BeginDisabled(keys.size() >= kMaxCurveKeys);
  if (ImGui::SmallButton("+ Pt")) {
    selectedIdx = InsertFloatKeyAtLargestGap(keys, interp, minVal, maxVal);
    edited = true;
  }
  ImGui::EndDisabled();
  ImGui::SameLine();
  ImGui::BeginDisabled(keys.size() <= kMinCurveKeys);
  if (ImGui::SmallButton("- Pt") && selectedIdx >= 0 && static_cast<std::size_t>(selectedIdx) < keys.size()) {
    keys.erase(keys.begin() + selectedIdx);
    selectedIdx = std::clamp(selectedIdx, 0, static_cast<int>(keys.size()) - 1);
    draggingIdx = -1;
    edited = true;
  }
  ImGui::EndDisabled();

  const float availW = std::max(120.0F, ImGui::GetContentRegionAvail().x);
  const ImVec2 canvasPos = ImGui::GetCursorScreenPos();
  const ImVec2 canvasSize{availW, kCurveCanvasHeight};
  ImGui::InvisibleButton("##curve_canvas", canvasSize);

  if (HandleCurveCanvasInput(keys, canvasPos, canvasSize, minVal, maxVal, selectedIdx, draggingIdx)) {
    edited = true;
  }

  ImDrawList* drawList = ImGui::GetWindowDrawList();
  DrawCurveBackdrop(drawList, canvasPos, canvasSize, minVal, maxVal);
  DrawCurvePolyline(drawList, keys, interp, canvasPos, canvasSize, minVal, maxVal);
  DrawCurveHandles(drawList, keys, canvasPos, canvasSize, minVal, maxVal, selectedIdx);

  if (DrawSelectedCurveKeyFields(keys, selectedIdx, minVal, maxVal)) {
    edited = true;
  }

  storage->SetInt(selId, selectedIdx);
  storage->SetInt(dragId, draggingIdx);
  ImGui::PopID();
  return edited;
}

bool DrawColorGradientEditor(const char* label, std::vector<octarine::particles::ColorKeyframe>& stops,
                             octarine::particles::CurveInterp& interp) {
  ImGui::PushID(label);
  ImGuiStorage* storage = ImGui::GetStateStorage();
  const ImGuiID selId = ImGui::GetID("sel_stop");
  const ImGuiID dragId = ImGui::GetID("drag_stop");
  int selectedIdx = storage->GetInt(selId, 0);
  int draggingIdx = storage->GetInt(dragId, -1);
  if (stops.empty()) {
    selectedIdx = -1;
    draggingIdx = -1;
  } else {
    selectedIdx = std::clamp(selectedIdx, 0, static_cast<int>(stops.size()) - 1);
  }

  bool edited = false;
  ImGui::TextUnformatted(label);
  ImGui::SameLine();
  DrawInterpToggleButton(interp, edited);
  ImGui::SameLine();
  ImGui::BeginDisabled(stops.size() >= kMaxGradientStops);
  if (ImGui::SmallButton("+ Stop")) {
    selectedIdx = InsertGradientStopAtLargestGap(stops, interp);
    edited = true;
  }
  ImGui::EndDisabled();
  ImGui::SameLine();
  ImGui::BeginDisabled(stops.size() <= kMinGradientStops);
  if (ImGui::SmallButton("- Stop") && selectedIdx >= 0 && static_cast<std::size_t>(selectedIdx) < stops.size()) {
    stops.erase(stops.begin() + selectedIdx);
    selectedIdx = std::clamp(selectedIdx, 0, static_cast<int>(stops.size()) - 1);
    draggingIdx = -1;
    edited = true;
  }
  ImGui::EndDisabled();

  const float availW = std::max(120.0F, ImGui::GetContentRegionAvail().x);
  const ImVec2 barPos = ImGui::GetCursorScreenPos();
  const ImVec2 barSize{availW, kGradientBarHeight};
  ImGui::InvisibleButton("##grad_bar", ImVec2(availW, kGradientBarHeight + kGradientMarkerHeight));

  if (HandleGradientBarInput(stops, interp, barPos, barSize, selectedIdx, draggingIdx)) {
    edited = true;
  }

  ImDrawList* drawList = ImGui::GetWindowDrawList();
  DrawGradientBarSegments(drawList, stops, interp, barPos, barSize);
  DrawGradientStopMarkers(drawList, stops, barPos, barSize, selectedIdx);

  if (DrawSelectedGradientStopFields(stops, selectedIdx)) {
    edited = true;
  }

  storage->SetInt(selId, selectedIdx);
  storage->SetInt(dragId, draggingIdx);
  ImGui::PopID();
  return edited;
}

}  // namespace octarine::debug

#endif  // defined(OCTARINE_WITH_IMGUI) && !defined(OCTARINE_SHIPPED)
