#pragma once

#include <cstdint>

#include "General/Logger.h"

class Registry;

namespace octarine::debug {

enum class ConsoleSeverityFilter : std::uint8_t { All, Info, Warn, Error, Lua };

[[nodiscard]] inline bool MatchesConsoleSeverity(const Logger::HistoryEntry& entry,
                                                 const ConsoleSeverityFilter filter) {
  switch (filter) {
    case ConsoleSeverityFilter::All:
      return true;
    case ConsoleSeverityFilter::Error:
      return entry.level == Logger::LogLevel::Error;
    case ConsoleSeverityFilter::Warn:
      return entry.level == Logger::LogLevel::Warn;
    case ConsoleSeverityFilter::Info:
      return entry.level == Logger::LogLevel::Info;
    case ConsoleSeverityFilter::Lua:
      return entry.isLua || entry.text.starts_with("> ");
  }
  return false;
}

#ifdef OCTARINE_WITH_IMGUI
void DrawLuaConsolePanel(Registry& registry);
#endif

}  // namespace octarine::debug
