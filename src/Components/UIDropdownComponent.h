#pragma once

#include <sol/sol.hpp>
#include <string>
#include <vector>

#include "ECS/Entity.h"

struct UIDropdownOption {
  std::string value{};
  std::string label{};
  Entity itemEntity{static_cast<EcsId>(-1)};
};

// State for <Dropdown> / <Select> widgets.
// The trigger entity owns this component; `menuEntity` is a UIOverlayPortalComponent popup.
struct UIDropdownComponent {
  Entity menuEntity{static_cast<EcsId>(-1)};
  Entity labelEntity{static_cast<EcsId>(-1)};
  std::vector<UIDropdownOption> options{};
  int selectedIndex = -1;
  int highlightedIndex = -1;
  bool isOpen = false;
  std::string placeholder{};
  sol::protected_function onSelectCallback = sol::lua_nil;

  [[nodiscard]] std::string SelectedValue() const {
    if (selectedIndex >= 0 && static_cast<std::size_t>(selectedIndex) < options.size()) {
      return options[static_cast<std::size_t>(selectedIndex)].value;
    }
    return {};
  }

  [[nodiscard]] std::string SelectedLabel() const {
    if (selectedIndex >= 0 && static_cast<std::size_t>(selectedIndex) < options.size()) {
      return options[static_cast<std::size_t>(selectedIndex)].label;
    }
    return {};
  }
};
