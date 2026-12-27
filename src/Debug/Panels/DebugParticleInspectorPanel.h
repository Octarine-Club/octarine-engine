#pragma once

#if defined(OCTARINE_WITH_IMGUI) && !defined(OCTARINE_SHIPPED)

#include "Components/ParticleEmitterAttachment.h"
#include "ECS/Entity.h"

class Registry;

namespace octarine::debug {

void DrawParticleInspectorPanel(Registry& registry);
void DrawParticleStudioGizmos(Registry& registry);
void CleanupParticleStudioPreview(Registry& registry);
void OpenParticleStudioForEffect(Registry& registry, octarine::particles::EffectId effectId,
                                 Entity targetEntity = Entity{});
bool TickPausedParticleStudioPreview(Registry& registry, float frameDt);

}  // namespace octarine::debug

#endif  // defined(OCTARINE_WITH_IMGUI) && !defined(OCTARINE_SHIPPED)
