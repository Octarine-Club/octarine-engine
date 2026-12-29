#include "Systems/InputRecorder.h"

#include <bit>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

#include "ECS/Registry.h"
#include "EventBus/EventBus.h"
#include "Events/GamepadButtonEvent.h"
#include "Events/KeyInputEvent.h"
#include "Events/MouseInputEvent.h"
#include "Events/MouseWheelEvent.h"
#include "General/Logger.h"
#include "General/Utf8Path.h"
#include "Systems/InputSystem.h"

namespace {

constexpr std::uint32_t kMaxSerializedEvents = 10'000'000u;

void WriteU8(std::vector<std::uint8_t>& out, const std::uint8_t v) { out.push_back(v); }

void WriteU16(std::vector<std::uint8_t>& out, const std::uint16_t v) {
  out.push_back(static_cast<std::uint8_t>(static_cast<unsigned int>(v) & 0xFFu));
  out.push_back(static_cast<std::uint8_t>((static_cast<unsigned int>(v) >> 8u) & 0xFFu));
}

void WriteU32(std::vector<std::uint8_t>& out, const std::uint32_t v) {
  out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
  out.push_back(static_cast<std::uint8_t>((v >> 8u) & 0xFFu));
  out.push_back(static_cast<std::uint8_t>((v >> 16u) & 0xFFu));
  out.push_back(static_cast<std::uint8_t>((v >> 24u) & 0xFFu));
}

void WriteU64(std::vector<std::uint8_t>& out, const std::uint64_t v) {
  WriteU32(out, static_cast<std::uint32_t>(v & 0xFFFFFFFFull));
  WriteU32(out, static_cast<std::uint32_t>((v >> 32u) & 0xFFFFFFFFull));
}

void WriteF32(std::vector<std::uint8_t>& out, const float v) { WriteU32(out, std::bit_cast<std::uint32_t>(v)); }

struct ByteReader {
  const std::uint8_t* data = nullptr;
  std::size_t size = 0;
  std::size_t pos = 0;

  [[nodiscard]] bool Has(const std::size_t n) const noexcept { return n <= size && pos <= size - n; }

  bool ReadU8(std::uint8_t& v) noexcept {
    if (!Has(1)) return false;
    v = data[pos++];
    return true;
  }

  bool ReadU16(std::uint16_t& v) noexcept {
    if (!Has(2)) return false;
    v = static_cast<std::uint16_t>(static_cast<std::uint32_t>(data[pos]) |
                                   (static_cast<std::uint32_t>(data[pos + 1]) << 8u));
    pos += 2;
    return true;
  }

  bool ReadU32(std::uint32_t& v) noexcept {
    if (!Has(4)) return false;
    v = static_cast<std::uint32_t>(data[pos]) | (static_cast<std::uint32_t>(data[pos + 1]) << 8u) |
        (static_cast<std::uint32_t>(data[pos + 2]) << 16u) | (static_cast<std::uint32_t>(data[pos + 3]) << 24u);
    pos += 4;
    return true;
  }

  bool ReadU64(std::uint64_t& v) noexcept {
    std::uint32_t lo = 0;
    std::uint32_t hi = 0;
    if (!ReadU32(lo) || !ReadU32(hi)) return false;
    v = static_cast<std::uint64_t>(lo) | (static_cast<std::uint64_t>(hi) << 32u);
    return true;
  }

  bool ReadF32(float& v) noexcept {
    std::uint32_t bits = 0;
    if (!ReadU32(bits)) return false;
    v = std::bit_cast<float>(bits);
    return true;
  }
};

void SerializeEvent(std::vector<std::uint8_t>& out, const InputRecorder::ReplayEvent& ev) {
  using T = InputRecorder::ReplayEventType;
  WriteU64(out, ev.tick);
  WriteU8(out, static_cast<std::uint8_t>(ev.type));

  switch (ev.type) {
    case T::KeyDown:
    case T::KeyUp:
      WriteU16(out, ev.scancode);
      WriteU16(out, ev.mod);
      WriteU32(out, ev.code);
      break;
    case T::MouseMove:
    case T::MouseWheel:
      WriteF32(out, ev.x);
      WriteF32(out, ev.y);
      break;
    case T::MouseButtonDown:
    case T::MouseButtonUp:
      WriteU8(out, ev.buttonOrAxis);
      WriteF32(out, ev.x);
      WriteF32(out, ev.y);
      break;
    case T::GamepadButtonDown:
    case T::GamepadButtonUp:
      WriteU32(out, ev.code);
      WriteU8(out, ev.buttonOrAxis);
      break;
    case T::GamepadAxis:
      WriteU8(out, ev.buttonOrAxis);
      WriteF32(out, ev.x);
      break;
  }
}

bool IsValidSerializedKeycode(const std::uint32_t code) noexcept {
  if ((code & SDLK_SCANCODE_MASK) != 0U) {
    return (code & ~SDLK_SCANCODE_MASK) < static_cast<std::uint32_t>(SDL_SCANCODE_COUNT);
  }
  return true;
}

bool DeserializeEvent(ByteReader& reader, InputRecorder::ReplayEvent& ev) noexcept {
  using T = InputRecorder::ReplayEventType;
  std::uint8_t rawType = 0;
  if (!reader.ReadU64(ev.tick) || !reader.ReadU8(rawType)) {
    return false;
  }
  ev.type = static_cast<T>(rawType);
  switch (ev.type) {
    case T::KeyDown:
    case T::KeyUp:
      return reader.ReadU16(ev.scancode) && reader.ReadU16(ev.mod) && reader.ReadU32(ev.code) &&
             ev.scancode < static_cast<std::uint16_t>(SDL_SCANCODE_COUNT) && IsValidSerializedKeycode(ev.code);
    case T::MouseMove:
    case T::MouseWheel:
      return reader.ReadF32(ev.x) && reader.ReadF32(ev.y);
    case T::MouseButtonDown:
    case T::MouseButtonUp:
      return reader.ReadU8(ev.buttonOrAxis) && reader.ReadF32(ev.x) && reader.ReadF32(ev.y);
    case T::GamepadButtonDown:
    case T::GamepadButtonUp:
      return reader.ReadU32(ev.code) && reader.ReadU8(ev.buttonOrAxis) &&
             ev.buttonOrAxis < static_cast<std::uint8_t>(SDL_GAMEPAD_BUTTON_COUNT);
    case T::GamepadAxis:
      return reader.ReadU8(ev.buttonOrAxis) && reader.ReadF32(ev.x) &&
             ev.buttonOrAxis < static_cast<std::uint8_t>(SDL_GAMEPAD_AXIS_COUNT);
    default:
      return false;
  }
}

}  // namespace

bool InputRecorder::StartRecording(const std::string& path) { return StartRecording(path, ReplayMetadata{}); }

bool InputRecorder::StartRecording(const std::string& path, const ReplayMetadata& metadata) {
  if (path.empty()) {
    return false;
  }
  mode_ = Mode::Recording;
  outputPath_ = path;
  metadata_ = metadata;
  currentTick_ = 0;
  totalTicks_ = 0;
  playbackCursor_ = 0;
  events_.clear();
  return true;
}

bool InputRecorder::StopRecording() {
  if (mode_ != Mode::Recording) {
    return false;
  }
  totalTicks_ = currentTick_;
  mode_ = Mode::Idle;
  return SaveToFile(outputPath_);
}

bool InputRecorder::StartPlayback(const std::string& path) {
  if (!LoadFromFile(path)) {
    return false;
  }
  mode_ = Mode::PlayingBack;
  currentTick_ = 0;
  playbackCursor_ = 0;
  return true;
}

void InputRecorder::StopPlayback(InputSystem* inputSystem) noexcept {
  if (mode_ == Mode::PlayingBack) {
    mode_ = Mode::Idle;
    if (inputSystem != nullptr) {
      inputSystem->ClearHeldInputs();
    }
  }
}

void InputRecorder::RecordKey(const SDL_Scancode scancode, const SDL_Keycode keycode, const SDL_Keymod mod,
                              const bool isPressed) {
  if (mode_ != Mode::Recording) {
    return;
  }
  ReplayEvent ev{};
  ev.tick = currentTick_;
  ev.type = isPressed ? ReplayEventType::KeyDown : ReplayEventType::KeyUp;
  ev.scancode = static_cast<std::uint16_t>(scancode);
  ev.mod = static_cast<std::uint16_t>(mod);
  ev.code = static_cast<std::uint32_t>(keycode);
  events_.push_back(ev);
}

void InputRecorder::RecordMouseButton(const std::uint8_t button, const float x, const float y, const bool isPressed) {
  if (mode_ != Mode::Recording) {
    return;
  }
  ReplayEvent ev{};
  ev.tick = currentTick_;
  ev.type = isPressed ? ReplayEventType::MouseButtonDown : ReplayEventType::MouseButtonUp;
  ev.buttonOrAxis = button;
  ev.x = x;
  ev.y = y;
  events_.push_back(ev);
}

void InputRecorder::RecordMouseMotion(const float x, const float y) {
  if (mode_ != Mode::Recording) {
    return;
  }
  ReplayEvent ev{};
  ev.tick = currentTick_;
  ev.type = ReplayEventType::MouseMove;
  ev.x = x;
  ev.y = y;
  events_.push_back(ev);
}

void InputRecorder::RecordMouseWheel(const float dx, const float dy) {
  if (mode_ != Mode::Recording) {
    return;
  }
  ReplayEvent ev{};
  ev.tick = currentTick_;
  ev.type = ReplayEventType::MouseWheel;
  ev.x = dx;
  ev.y = dy;
  events_.push_back(ev);
}

void InputRecorder::RecordGamepadButton(const SDL_JoystickID joystickId, const SDL_GamepadButton button,
                                        const bool isPressed) {
  if (mode_ != Mode::Recording) {
    return;
  }
  ReplayEvent ev{};
  ev.tick = currentTick_;
  ev.type = isPressed ? ReplayEventType::GamepadButtonDown : ReplayEventType::GamepadButtonUp;
  ev.code = static_cast<std::uint32_t>(joystickId);
  ev.buttonOrAxis = static_cast<std::uint8_t>(button);
  events_.push_back(ev);
}

void InputRecorder::RecordGamepadAxis(const SDL_GamepadAxis axis, const float normalizedValue) {
  if (mode_ != Mode::Recording) {
    return;
  }
  ReplayEvent ev{};
  ev.tick = currentTick_;
  ev.type = ReplayEventType::GamepadAxis;
  ev.buttonOrAxis = static_cast<std::uint8_t>(axis);
  ev.x = normalizedValue;
  events_.push_back(ev);
}

void InputRecorder::DispatchEvent(const ReplayEvent& ev, EventBus& eventBus, InputSystem* inputSystem) {
  switch (ev.type) {
    case ReplayEventType::KeyDown:
    case ReplayEventType::KeyUp: {
      if (ev.scancode >= static_cast<std::uint16_t>(SDL_SCANCODE_COUNT) || !IsValidSerializedKeycode(ev.code)) {
        break;
      }
      const bool pressed = (ev.type == ReplayEventType::KeyDown);
      const KeyInputEvent keyEv(static_cast<SDL_Keycode>(ev.code), static_cast<SDL_Keymod>(ev.mod), pressed,
                                static_cast<SDL_Scancode>(ev.scancode));
      eventBus.EmitEvent<KeyInputEvent>(keyEv);
      break;
    }
    case ReplayEventType::MouseMove: {
      SDL_MouseButtonEvent motion{};
      motion.type = SDL_EVENT_MOUSE_MOTION;
      motion.x = ev.x;
      motion.y = ev.y;
      eventBus.EmitEvent<MouseInputEvent>(motion);
      break;
    }
    case ReplayEventType::MouseButtonDown:
    case ReplayEventType::MouseButtonUp: {
      SDL_MouseButtonEvent btn{};
      btn.type =
          (ev.type == ReplayEventType::MouseButtonDown) ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
      btn.button = ev.buttonOrAxis;
      btn.down = (ev.type == ReplayEventType::MouseButtonDown);
      btn.x = ev.x;
      btn.y = ev.y;
      eventBus.EmitEvent<MouseInputEvent>(btn);
      break;
    }
    case ReplayEventType::MouseWheel: {
      eventBus.EmitEvent<MouseWheelEvent>(ev.x, ev.y);
      break;
    }
    case ReplayEventType::GamepadButtonDown:
    case ReplayEventType::GamepadButtonUp: {
      if (ev.buttonOrAxis >= static_cast<std::uint8_t>(SDL_GAMEPAD_BUTTON_COUNT)) {
        break;
      }
      const auto btn = static_cast<SDL_GamepadButton>(ev.buttonOrAxis);
      const char* rawName = SDL_GetGamepadStringForButton(btn);
      std::string name = rawName ? InputSystem::CanonicalizeGamepadButton(rawName) : "";
      const bool pressed = (ev.type == ReplayEventType::GamepadButtonDown);
      GamepadButtonEvent padEv(static_cast<SDL_JoystickID>(ev.code), btn, std::move(name), pressed);
      eventBus.EmitEvent<GamepadButtonEvent>(padEv);
      break;
    }
    case ReplayEventType::GamepadAxis: {
      if (inputSystem != nullptr && ev.buttonOrAxis < static_cast<std::uint8_t>(SDL_GAMEPAD_AXIS_COUNT)) {
        inputSystem->SetGamepadAxis(static_cast<SDL_GamepadAxis>(ev.buttonOrAxis), ev.x);
      }
      break;
    }
  }
}

bool InputRecorder::ApplyTickInputs(EventBus& eventBus, InputSystem* inputSystem) {
  if (mode_ != Mode::PlayingBack) {
    return false;
  }

  while (playbackCursor_ < events_.size() && events_[playbackCursor_].tick < currentTick_) {
    ++playbackCursor_;
  }
  while (playbackCursor_ < events_.size() && events_[playbackCursor_].tick == currentTick_) {
    DispatchEvent(events_[playbackCursor_], eventBus, inputSystem);
    ++playbackCursor_;
  }

  const bool finished = (playbackCursor_ >= events_.size()) && (currentTick_ >= totalTicks_);
  if (finished) {
    mode_ = Mode::Idle;
    if (inputSystem != nullptr) {
      inputSystem->ClearHeldInputs();
    }
    return false;
  }
  return true;
}

void InputRecorder::AdvanceTick() noexcept {
  if (mode_ == Mode::Recording || mode_ == Mode::PlayingBack) {
    ++currentTick_;
    if (mode_ == Mode::Recording) {
      totalTicks_ = currentTick_;
    }
  }
}

std::vector<std::uint8_t> InputRecorder::Serialize() const {
  std::vector<std::uint8_t> out;
  out.reserve(64 + metadata_.initialScene.size() + (events_.size() * 20));

  for (const char c : kMagic) {
    WriteU8(out, static_cast<std::uint8_t>(c));
  }
  WriteU32(out, kFormatVersion);
  WriteU32(out, metadata_.seed);
  WriteF32(out, metadata_.fixedStepDt);
  WriteU64(out, totalTicks_);

  const std::size_t sceneLen =
      std::min<std::size_t>(metadata_.initialScene.size(), std::numeric_limits<std::uint16_t>::max());
  WriteU16(out, static_cast<std::uint16_t>(sceneLen));
  for (std::size_t i = 0; i < sceneLen; ++i) {
    WriteU8(out, static_cast<std::uint8_t>(metadata_.initialScene[i]));
  }

  WriteU32(out, static_cast<std::uint32_t>(events_.size()));
  for (const auto& ev : events_) {
    SerializeEvent(out, ev);
  }
  return out;
}

bool InputRecorder::Deserialize(const std::vector<std::uint8_t>& data) {
  ByteReader reader{data.data(), data.size(), 0};
  if (!reader.Has(4) || std::memcmp(reader.data, kMagic, 4) != 0) {
    return false;
  }
  reader.pos = 4;

  std::uint32_t version = 0;
  ReplayMetadata parsedMeta{};
  std::uint64_t parsedTotalTicks = 0;
  std::uint16_t sceneLen = 0;
  std::uint32_t eventCount = 0;

  if (!reader.ReadU32(version) || version != kFormatVersion || !reader.ReadU32(parsedMeta.seed) ||
      !reader.ReadF32(parsedMeta.fixedStepDt) || !reader.ReadU64(parsedTotalTicks) || !reader.ReadU16(sceneLen)) {
    return false;
  }
  if (!reader.Has(sceneLen)) {
    return false;
  }
  parsedMeta.initialScene.assign(reinterpret_cast<const char*>(reader.data + reader.pos), sceneLen);
  reader.pos += sceneLen;

  if (!reader.ReadU32(eventCount) || eventCount > kMaxSerializedEvents) {
    return false;
  }
  constexpr std::size_t kMinSerializedEventBytes = 14;
  if (!reader.Has(static_cast<std::size_t>(eventCount) * kMinSerializedEventBytes)) {
    return false;
  }

  std::vector<ReplayEvent> parsedEvents;
  parsedEvents.reserve(eventCount);
  for (std::uint32_t i = 0; i < eventCount; ++i) {
    ReplayEvent ev{};
    if (!DeserializeEvent(reader, ev)) {
      return false;
    }
    parsedEvents.push_back(ev);
  }

  metadata_ = std::move(parsedMeta);
  totalTicks_ = parsedTotalTicks;
  events_ = std::move(parsedEvents);
  currentTick_ = 0;
  playbackCursor_ = 0;
  return true;
}

bool InputRecorder::SaveToFile(const std::string& path) const {
  if (path.empty()) {
    return false;
  }
  std::error_code ec;
  const std::filesystem::path target = octarine::Utf8Path(path);
  if (target.has_parent_path()) {
    std::filesystem::create_directories(target.parent_path(), ec);
    if (ec) {
      Logger::Warn("InputRecorder: failed to create parent directory for " + path);
      return false;
    }
  }
  const std::vector<std::uint8_t> bytes = Serialize();
  std::ofstream out(target, std::ios::binary | std::ios::trunc);
  if (!out) {
    Logger::Warn("InputRecorder: failed to open replay file for writing: " + path);
    return false;
  }
  out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
  return out.good();
}

bool InputRecorder::LoadFromFile(const std::string& path) {
  if (path.empty()) {
    return false;
  }
  const std::filesystem::path target = octarine::Utf8Path(path);
  std::ifstream in(target, std::ios::binary | std::ios::ate);
  if (!in) {
    Logger::Warn("InputRecorder: failed to open replay file for reading: " + path);
    return false;
  }
  constexpr std::streamsize kMaxReplayFileBytes = std::streamsize{64} * 1024 * 1024;
  const std::streamsize fileSize = in.tellg();
  if (fileSize <= 0 || fileSize > kMaxReplayFileBytes) {
    return false;
  }
  in.seekg(0, std::ios::beg);
  std::vector<std::uint8_t> bytes(static_cast<std::size_t>(fileSize));
  if (!in.read(reinterpret_cast<char*>(bytes.data()), fileSize)) {
    return false;
  }
  return Deserialize(bytes);
}

InputRecorder& InputRecorder::Ensure(Registry& registry) {
  if (auto* existing = registry.TryGet<InputRecorder>()) {
    return *existing;
  }
  return registry.Set<InputRecorder>(InputRecorder{});
}
