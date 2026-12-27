#pragma once

#ifndef OCTARINE_SHIPPED

#include <cstdint>
#include <string>
#include <string_view>

namespace octarine::particles {
class ParticleEffectHotReload;
class ParticleWorld;
}  // namespace octarine::particles

namespace octarine::debug {

[[nodiscard]] constexpr std::uint8_t ComputeParticlePreviewLayerMask(const std::uint8_t layerCount,
                                                                     const std::uint8_t soloMask,
                                                                     const std::uint8_t muteMask) noexcept {
  const std::uint8_t validLayerBits =
      (layerCount >= 8U) ? static_cast<std::uint8_t>(0xFFU) : static_cast<std::uint8_t>((1U << layerCount) - 1U);
  if (soloMask != 0U) {
    return static_cast<std::uint8_t>(soloMask & validLayerBits);
  }
  return static_cast<std::uint8_t>(validLayerBits & static_cast<std::uint8_t>(~muteMask));
}

struct SaveParticleFileResult {
  bool ok = false;
  std::uint32_t savedCount = 0U;
  std::string error{};
};

SaveParticleFileResult SaveParticleEffectsToFile(octarine::particles::ParticleWorld& world,
                                                 std::string_view targetSourcePath,
                                                 octarine::particles::ParticleEffectHotReload* hotReload = nullptr,
                                                 std::string_view sandboxRoot = {});

}  // namespace octarine::debug

#endif  // OCTARINE_SHIPPED
