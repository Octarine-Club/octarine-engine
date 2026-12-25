#pragma once

#include <cmath>
#include <string>

#include "EventBus/Event.h"

struct AudioPlayEvent : Event {
  std::string clipId;
  std::string bus;
  float volume;
  float pitch = 1.0F;
  bool applyMasterSfxVolume = true;

  AudioPlayEvent(std::string t_clipId, const float t_volume)
      : clipId(std::move(t_clipId)), volume(t_volume), applyMasterSfxVolume(std::abs(t_volume - 1.0F) < 1e-4F) {}

  AudioPlayEvent(std::string t_clipId, const float t_volume, const bool t_applyMasterSfxVolume)
      : clipId(std::move(t_clipId)), volume(t_volume), applyMasterSfxVolume(t_applyMasterSfxVolume) {}

  AudioPlayEvent(std::string t_clipId, const float t_volume, const bool t_applyMasterSfxVolume, const float t_pitch,
                 std::string t_bus = {})
      : clipId(std::move(t_clipId)),
        bus(std::move(t_bus)),
        volume(t_volume),
        pitch(t_pitch),
        applyMasterSfxVolume(t_applyMasterSfxVolume) {}
};
