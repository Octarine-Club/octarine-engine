#pragma once

#if defined(OCTARINE_WITH_IMGUI) && !defined(OCTARINE_SHIPPED)

#include <vector>

#include "Systems/Particles/ParticleEffectDef.h"
#include "Systems/Particles/ParticleTypes.h"

namespace octarine::debug {

bool DrawFloatCurveEditor(const char* label, std::vector<octarine::particles::FloatKeyframe>& keys,
                          octarine::particles::CurveInterp& interp, float minVal, float maxVal);

bool DrawColorGradientEditor(const char* label, std::vector<octarine::particles::ColorKeyframe>& stops,
                             octarine::particles::CurveInterp& interp);

}  // namespace octarine::debug

#endif  // defined(OCTARINE_WITH_IMGUI) && !defined(OCTARINE_SHIPPED)
