#include <cstdio>
#include <limits>
#include <vector>

#include "Debug/DebugTheme.h"
#include "Debug/SystemProfilerTracker.h"
#include "TestHarness.h"
#include "imgui.h"

using octarine::test::Check;

namespace {

void TestSystemProfilerDeterministicSort() {
  using octarine::debug::ProfilerSortColumn;
  using octarine::debug::SortProfilerSystemIndices;
  using octarine::debug::SystemTimingStats;

  const std::vector<SystemTimingStats> systems = {
      {.orderIndex = 0,
       .name = "Physics",
       .lastUs = 40.0,
       .avgUs = 10.0,
       .p95Us = 15.0,
       .maxUs = 80.0,
       .shareOfUpdate = 0.20f},
      {.orderIndex = 1,
       .name = "AI",
       .lastUs = 5.0,
       .avgUs = 10.0,
       .p95Us = 50.0,
       .maxUs = 60.0,
       .shareOfUpdate = 0.50f},
      {.orderIndex = 2,
       .name = "Physics",
       .lastUs = 20.0,
       .avgUs = 10.0,
       .p95Us = 30.0,
       .maxUs = 95.0,
       .shareOfUpdate = 0.30f},
      {.orderIndex = 3,
       .name = "Render",
       .lastUs = 100.0,
       .avgUs = 25.0,
       .p95Us = 120.0,
       .maxUs = 150.0,
       .shareOfUpdate = 0.80f},
  };

  // Tied avgUs must break ties deterministically by orderIndex regardless of initial index permutation.
  std::vector<std::size_t> ascPermA = {0, 1, 2, 3};
  std::vector<std::size_t> ascPermB = {2, 3, 1, 0};
  SortProfilerSystemIndices(systems, ascPermA, ProfilerSortColumn::AvgUs, true);
  SortProfilerSystemIndices(systems, ascPermB, ProfilerSortColumn::AvgUs, true);
  const std::vector<std::size_t> kWantAvgAsc = {0, 1, 2, 3};
  Check(ascPermA == kWantAvgAsc && ascPermB == kWantAvgAsc,
        "SortProfilerSystemIndices breaks tied avgUs deterministically by orderIndex (asc)");

  std::vector<std::size_t> descPermA = {0, 1, 2, 3};
  std::vector<std::size_t> descPermB = {2, 0, 1, 3};
  SortProfilerSystemIndices(systems, descPermA, ProfilerSortColumn::AvgUs, false);
  SortProfilerSystemIndices(systems, descPermB, ProfilerSortColumn::AvgUs, false);
  const std::vector<std::size_t> kWantAvgDesc = {3, 0, 1, 2};
  Check(descPermA == kWantAvgDesc && descPermB == kWantAvgDesc,
        "SortProfilerSystemIndices breaks tied avgUs deterministically by orderIndex (desc)");

  // Duplicate names must break ties deterministically by orderIndex regardless of input order.
  std::vector<std::size_t> namePerm = {2, 3, 0, 1};
  SortProfilerSystemIndices(systems, namePerm, ProfilerSortColumn::Name, true);
  const std::vector<std::size_t> kWantNameAsc = {1, 0, 2, 3};
  Check(namePerm == kWantNameAsc, "SortProfilerSystemIndices breaks duplicate names by orderIndex");

  // Metric columns sort by their own metric rather than falling through to avgUs.
  std::vector<std::size_t> byLast = {0, 1, 2, 3};
  SortProfilerSystemIndices(systems, byLast, ProfilerSortColumn::LastUs, true);
  Check(byLast == std::vector<std::size_t>({1, 2, 0, 3}), "SortProfilerSystemIndices sorts by LastUs");

  std::vector<std::size_t> byP95 = {0, 1, 2, 3};
  SortProfilerSystemIndices(systems, byP95, ProfilerSortColumn::P95Us, false);
  Check(byP95 == std::vector<std::size_t>({3, 1, 2, 0}), "SortProfilerSystemIndices sorts by P95Us");

  std::vector<std::size_t> byPeak = {0, 1, 2, 3};
  SortProfilerSystemIndices(systems, byPeak, ProfilerSortColumn::PeakUs, false);
  Check(byPeak == std::vector<std::size_t>({3, 2, 0, 1}), "SortProfilerSystemIndices sorts by PeakUs");

  std::vector<std::size_t> byShare = {0, 1, 2, 3};
  SortProfilerSystemIndices(systems, byShare, ProfilerSortColumn::ShareOfUpdate, false);
  Check(byShare == std::vector<std::size_t>({3, 1, 2, 0}), "SortProfilerSystemIndices sorts by ShareOfUpdate");

  // NaN metric values must produce a strict weak ordering and deterministic tie-broken order.
  const double kNaN = std::numeric_limits<double>::quiet_NaN();
  const std::vector<SystemTimingStats> nanSystems = {
      {.orderIndex = 0, .name = "NanA", .avgUs = kNaN},
      {.orderIndex = 1, .name = "Fast", .avgUs = 2.0},
      {.orderIndex = 2, .name = "NanB", .avgUs = kNaN},
      {.orderIndex = 3, .name = "Slow", .avgUs = 12.0},
  };
  std::vector<std::size_t> nanAsc = {2, 3, 0, 1};
  SortProfilerSystemIndices(nanSystems, nanAsc, ProfilerSortColumn::AvgUs, true);
  Check(nanAsc == std::vector<std::size_t>({1, 3, 0, 2}),
        "SortProfilerSystemIndices places NaN deterministically after finite values (asc)");

  std::vector<std::size_t> nanDesc = {2, 1, 0, 3};
  SortProfilerSystemIndices(nanSystems, nanDesc, ProfilerSortColumn::AvgUs, false);
  Check(nanDesc == std::vector<std::size_t>({3, 1, 0, 2}),
        "SortProfilerSystemIndices places NaN deterministically after finite values (desc)");
}

}  // namespace

OCTARINE_TEST_SUITE(DebugThemeTest) {
  TestSystemProfilerDeterministicSort();
#ifdef OCTARINE_WITH_IMGUI
  std::printf("[DebugTheme] Octarine Discworld yellowish-purple palette verification\n");

  IMGUI_CHECKVERSION();
  ImGuiContext* ctx = ImGui::CreateContext();
  ImGuiStyle style;

  octarine::debug::ApplyOctarineTheme(&style);

  // Backgrounds: verify windows have translucent purple hue and menus have solid opacity
  const ImVec4& windowBg = style.Colors[ImGuiCol_WindowBg];
  Check(windowBg.w >= 0.85f && windowBg.w <= 0.90f, "WindowBg has ~86% opacity (10% translucent)");
  Check(windowBg.x > windowBg.y && windowBg.z > windowBg.y, "WindowBg has purple hue (R > G and B > G)");

  const ImVec4& menuBarBg = style.Colors[ImGuiCol_MenuBarBg];
  Check(menuBarBg.w >= 0.95f, "MenuBarBg has solid opacity (>= 0.95)");
  Check(menuBarBg.x > menuBarBg.y && menuBarBg.z > menuBarBg.y, "MenuBarBg has purple hue");

  const ImVec4& popupBg = style.Colors[ImGuiCol_PopupBg];
  Check(popupBg.w >= 0.95f, "PopupBg (menu dropdowns) has solid opacity (>= 0.95)");
  Check(popupBg.x > popupBg.y && popupBg.z > popupBg.y, "PopupBg has purple hue");

  // Octarine Yellow Accents: verify checkmarks, slider grabs, and tab lines are yellowish/golden
  const ImVec4& checkMark = style.Colors[ImGuiCol_CheckMark];
  Check(checkMark.x > 0.75f && checkMark.y > 0.75f && checkMark.z < 0.60f,
        "CheckMark is octarine yellowish (high R & G, lower B)");

  const ImVec4& sliderGrab = style.Colors[ImGuiCol_SliderGrab];
  Check(sliderGrab.x > 0.75f && sliderGrab.y > 0.70f && sliderGrab.z < 0.60f,
        "SliderGrab is octarine yellowish (high R & G, lower B)");

  const ImVec4& tabOverline = style.Colors[ImGuiCol_TabSelectedOverline];
  Check(tabOverline.x > 0.75f && tabOverline.y > 0.75f && tabOverline.z < 0.60f,
        "TabSelectedOverline is octarine yellowish accent");

  // Borders: verify borders are enabled for popup menus and windows
  Check(style.WindowBorderSize >= 1.0f, "WindowBorderSize >= 1.0f for crisp window contrast");
  Check(style.PopupBorderSize >= 1.0f, "PopupBorderSize >= 1.0f for readable menu dropdown edges");

  ImGui::DestroyContext(ctx);
  std::printf("[DebugTheme] All tests passed!\n");
#else
  std::printf("[DebugTheme] Skipped (OCTARINE_WITH_IMGUI off)\n");
#endif
  return octarine::test::ReportSummary("DebugThemeTest");
}
