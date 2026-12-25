#pragma once

#include <SDL3/SDL.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

class EventBus;
class InputSystem;
class Registry;

// Compact tick-indexed deterministic input recording & playback stream ("OCRP").
// Captures sparse input deltas (keyboard scancodes/keycodes, mouse buttons/motion/wheel,
// gamepad buttons/axes) and replays them per simulation tick via EventBus + InputSystem.
class InputRecorder {
 public:
  static constexpr char kMagic[4] = {'O', 'C', 'R', 'P'};
  static constexpr std::uint32_t kFormatVersion = 1;

  enum class Mode : std::uint8_t {
    Idle = 0,
    Recording = 1,
    PlayingBack = 2,
  };

  enum class ReplayEventType : std::uint8_t {
    KeyDown = 1,
    KeyUp = 2,
    MouseMove = 3,
    MouseButtonDown = 4,
    MouseButtonUp = 5,
    MouseWheel = 6,
    GamepadButtonDown = 7,
    GamepadButtonUp = 8,
    GamepadAxis = 9,
  };

  struct ReplayMetadata {
    std::uint32_t seed = 0;
    float fixedStepDt = 1.0f / 60.0f;
    std::string initialScene{};
  };

  struct ReplayEvent {
    std::uint64_t tick = 0;
    ReplayEventType type = ReplayEventType::KeyDown;
    std::uint16_t scancode = 0;
    std::uint16_t mod = 0;
    std::uint32_t code = 0;  // SDL_Keycode for key events, SDL_JoystickID for gamepad button events
    std::uint8_t buttonOrAxis = 0;
    float x = 0.0f;  // mouse x, wheel dx, or gamepad axis value
    float y = 0.0f;  // mouse y or wheel dy
  };

  bool StartRecording(const std::string& path);
  bool StartRecording(const std::string& path, const ReplayMetadata& metadata);
  bool StopRecording();

  bool StartPlayback(const std::string& path);
  void StopPlayback(InputSystem* inputSystem = nullptr) noexcept;

  // Live input capture hooks (no-op unless IsRecording()).
  void RecordKey(SDL_Scancode scancode, SDL_Keycode keycode, SDL_Keymod mod, bool isPressed);
  void RecordMouseButton(std::uint8_t button, float x, float y, bool isPressed);
  void RecordMouseMotion(float x, float y);
  void RecordMouseWheel(float dx, float dy);
  void RecordGamepadButton(SDL_JoystickID joystickId, SDL_GamepadButton button, bool isPressed);
  void RecordGamepadAxis(SDL_GamepadAxis axis, float normalizedValue);

  // Dispatches all recorded events matching the current simulation tick.
  // Returns true if playback remains active, false if idle or playback completed.
  bool ApplyTickInputs(EventBus& eventBus, InputSystem* inputSystem);

  // Advances the recorder/playback simulation tick counter by 1.
  void AdvanceTick() noexcept;

  [[nodiscard]] std::vector<std::uint8_t> Serialize() const;
  bool Deserialize(const std::vector<std::uint8_t>& data);
  [[nodiscard]] bool SaveToFile(const std::string& path) const;
  bool LoadFromFile(const std::string& path);

  [[nodiscard]] bool IsRecording() const noexcept { return mode_ == Mode::Recording; }
  [[nodiscard]] bool IsPlayingBack() const noexcept { return mode_ == Mode::PlayingBack; }
  [[nodiscard]] bool ShouldSuppressLiveInput() const noexcept { return mode_ == Mode::PlayingBack; }
  [[nodiscard]] Mode GetMode() const noexcept { return mode_; }
  [[nodiscard]] std::uint64_t GetTick() const noexcept { return currentTick_; }
  [[nodiscard]] std::uint64_t GetTotalTicks() const noexcept { return totalTicks_; }
  [[nodiscard]] const ReplayMetadata& GetMetadata() const noexcept { return metadata_; }
  [[nodiscard]] std::size_t GetEventCount() const noexcept { return events_.size(); }
  [[nodiscard]] const std::vector<ReplayEvent>& GetEvents() const noexcept { return events_; }

  static InputRecorder& Ensure(Registry& registry);

 private:
  static void DispatchEvent(const ReplayEvent& ev, EventBus& eventBus, InputSystem* inputSystem);

  Mode mode_ = Mode::Idle;
  ReplayMetadata metadata_{};
  std::string outputPath_{};
  std::uint64_t currentTick_ = 0;
  std::uint64_t totalTicks_ = 0;
  std::size_t playbackCursor_ = 0;
  std::vector<ReplayEvent> events_{};
};
