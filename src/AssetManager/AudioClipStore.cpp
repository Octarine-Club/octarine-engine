#include "AssetManager/AudioClipStore.h"

#include "General/Logger.h"

namespace {

[[nodiscard]] std::size_t EstimateClipBytes(MIX_Audio* clip, const Sint64 ioSize, const bool stream) noexcept {
  if (!stream && clip != nullptr) {
    SDL_AudioSpec spec{};
    const Sint64 durationFrames = MIX_GetAudioDuration(clip);
    if (durationFrames > 0 && MIX_GetAudioFormat(clip, &spec) && spec.channels > 0) {
      const std::size_t sampleBytes = SDL_AUDIO_BYTESIZE(spec.format);
      if (sampleBytes > 0U) {
        return static_cast<std::size_t>(durationFrames) * static_cast<std::size_t>(spec.channels) * sampleBytes;
      }
    }
  }
  return ioSize > 0 ? static_cast<std::size_t>(ioSize) : 0U;
}

}  // namespace

MIX_Audio* AudioClipStore::Add(MIX_Mixer* mixer, const std::string& id, SDL_IOStream* io, const bool stream,
                               const std::string& logPath) {
  const Sint64 ioSize = (io != nullptr) ? SDL_GetIOSize(io) : -1;
  // predecode=true is the default for short SFX - full PCM in RAM at load time, lowest play-call
  // latency. predecode=false (meta.stream=true on the source) keeps the file compressed and
  // decodes on demand; pays back as flat memory for long-form music + ambient beds.
  MIX_Audio* clip = MIX_LoadAudio_IO(mixer, io, !stream, true);  // closes the stream regardless
  if (!clip) {
    Logger::Error("Failed to load audio clip " + id + " from " + logPath + ": " + std::string(SDL_GetError()));
    return nullptr;
  }

  const std::size_t estimatedBytes = EstimateClipBytes(clip, ioSize, stream);

  if (const auto it = audio_clips_.find(id); it != audio_clips_.end()) {
    Logger::Warn("Replacing existing audio clip: " + id);
    MIX_DestroyAudio(it->second);
    it->second = clip;
    if (const auto bytesIt = clip_bytes_.find(id); bytesIt != clip_bytes_.end()) {
      total_estimated_bytes_ =
          (total_estimated_bytes_ >= bytesIt->second) ? (total_estimated_bytes_ - bytesIt->second) : 0U;
      bytesIt->second = estimatedBytes;
    } else {
      clip_bytes_.emplace(id, estimatedBytes);
    }
  } else {
    audio_clips_.emplace(id, clip);
    clip_bytes_.emplace(id, estimatedBytes);
  }
  total_estimated_bytes_ += estimatedBytes;

  Logger::Info("Added audio clip: " + id + " from path: " + logPath);
  return clip;
}

MIX_Audio* AudioClipStore::Get(const std::string& id) const {
  const auto it = audio_clips_.find(id);
  return it == audio_clips_.end() ? nullptr : it->second;
}

bool AudioClipStore::Remove(const std::string& id) {
  const auto it = audio_clips_.find(id);
  if (it == audio_clips_.end()) return false;
  MIX_DestroyAudio(it->second);
  audio_clips_.erase(it);
  if (const auto bytesIt = clip_bytes_.find(id); bytesIt != clip_bytes_.end()) {
    total_estimated_bytes_ =
        (total_estimated_bytes_ >= bytesIt->second) ? (total_estimated_bytes_ - bytesIt->second) : 0U;
    clip_bytes_.erase(bytesIt);
  }
  return true;
}

void AudioClipStore::Clear() {
  for (const auto& [id, clip] : audio_clips_) {
    MIX_DestroyAudio(clip);
  }
  audio_clips_.clear();
  clip_bytes_.clear();
  total_estimated_bytes_ = 0U;
}
