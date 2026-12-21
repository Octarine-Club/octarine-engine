#include "Debug/DebugShortcut.h"

#include <algorithm>
#include <cctype>
#include <string>

namespace octarine::debug {

namespace {

std::string TrimAndLower(std::string_view sv) {
  const auto first = sv.find_first_not_of(" \t\r\n");
  if (first == std::string_view::npos) return {};
  const auto last = sv.find_last_not_of(" \t\r\n");
  std::string out(sv.substr(first, last - first + 1));
  std::transform(out.begin(), out.end(), out.begin(),
                 [](const unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
  return out;
}

bool ApplyModifierToken(const std::string& token, ParsedDebugShortcut& out) {
  if (token == "ctrl" || token == "control" || token == "cmd" || token == "super" || token == "gui") {
    out.ctrl = true;
    return true;
  }
  if (token == "shift") {
    out.shift = true;
    return true;
  }
  if (token == "alt" || token == "opt" || token == "option") {
    out.alt = true;
    return true;
  }
  return false;
}

bool ResolveSingleCharKey(const char c, ParsedDebugShortcut& out) {
  if (c >= 'a' && c <= 'z') {
    const auto offset = static_cast<Uint32>(c - 'a');
    out.key = SDLK_A + offset;
    out.scancode = static_cast<SDL_Scancode>(static_cast<int>(SDL_SCANCODE_A) + static_cast<int>(offset));
    return true;
  }
  if (c >= '0' && c <= '9') {
    const auto offset = static_cast<Uint32>(c - '0');
    out.key = SDLK_0 + offset;
    out.scancode = (c == '0') ? SDL_SCANCODE_0
                              : static_cast<SDL_Scancode>(static_cast<int>(SDL_SCANCODE_1) + static_cast<int>(c - '1'));
    return true;
  }
  return false;
}

bool ResolveFunctionKey(const std::string& token, ParsedDebugShortcut& out) {
  if (token.size() < 2 || token.size() > 3 || token[0] != 'f') return false;
  int fn = 0;
  for (size_t i = 1; i < token.size(); ++i) {
    if (!std::isdigit(static_cast<unsigned char>(token[i]))) return false;
    fn = (fn * 10) + (token[i] - '0');
  }
  if (fn < 1 || fn > 12) return false;
  const auto offset = static_cast<Uint32>(fn - 1);
  out.key = SDLK_F1 + offset;
  out.scancode = static_cast<SDL_Scancode>(static_cast<int>(SDL_SCANCODE_F1) + static_cast<int>(offset));
  return true;
}

bool ResolveKeyToken(const std::string& token, ParsedDebugShortcut& out) {
  if (token.empty()) return false;
  if (token == "~" || token == "tilde") {
    out.shift = true;
    out.key = SDLK_GRAVE;
    out.scancode = SDL_SCANCODE_GRAVE;
    return true;
  }
  if (token == "`" || token == "grave") {
    out.key = SDLK_GRAVE;
    out.scancode = SDL_SCANCODE_GRAVE;
    return true;
  }
  if (token.size() == 1 && ResolveSingleCharKey(token[0], out)) return true;
  if (ResolveFunctionKey(token, out)) return true;

  const SDL_Keycode sdlKey = SDL_GetKeyFromName(token.c_str());
  const SDL_Scancode sdlScan = SDL_GetScancodeFromName(token.c_str());
  if (sdlKey == SDLK_UNKNOWN && sdlScan == SDL_SCANCODE_UNKNOWN) {
    return false;
  }
  out.key = sdlKey;
  out.scancode = sdlScan;
  return true;
}

}  // namespace

ParsedDebugShortcut ParseDebugShortcut(const std::string_view spec) {
  ParsedDebugShortcut result;
  if (spec.empty()) return result;

  std::string keyToken;
  size_t pos = 0;
  while (pos <= spec.size()) {
    const size_t plus = spec.find('+', pos);
    const std::string_view part = (plus == std::string_view::npos) ? spec.substr(pos) : spec.substr(pos, plus - pos);
    const std::string token = TrimAndLower(part);
    if (token.empty()) return {};

    if (plus != std::string_view::npos) {
      if (!ApplyModifierToken(token, result)) return {};
      pos = plus + 1;
    } else {
      keyToken = token;
      break;
    }
  }

  result.valid = ResolveKeyToken(keyToken, result);
  return result;
}

bool MatchesDebugShortcut(const SDL_KeyboardEvent& event, const ParsedDebugShortcut& shortcut) {
  if (!shortcut.valid || event.repeat) return false;

  const auto mod = event.mod;
#ifdef __APPLE__
  const bool hasCtrl = (mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) != 0;
#else
  if ((mod & SDL_KMOD_GUI) != 0) return false;
  const bool hasCtrl = (mod & SDL_KMOD_CTRL) != 0;
#endif
  const bool hasShift = (mod & SDL_KMOD_SHIFT) != 0;
  const bool hasAlt = (mod & SDL_KMOD_ALT) != 0;

  if (hasCtrl != shortcut.ctrl || hasShift != shortcut.shift || hasAlt != shortcut.alt) {
    return false;
  }
  const bool keyMatch = (shortcut.key != SDLK_UNKNOWN && event.key == shortcut.key);
  const bool scanMatch = (shortcut.scancode != SDL_SCANCODE_UNKNOWN && event.scancode == shortcut.scancode);
  return keyMatch || scanMatch;
}

}  // namespace octarine::debug
