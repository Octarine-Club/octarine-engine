#pragma once

#include <SDL3/SDL.h>

#include <array>

#include "General/BlendMode.h"
#include "General/Constants.h"

namespace octarine {

// Boundary translation from the backend-agnostic component enum to SDL's sparse constants.
inline SDL_BlendMode ToSdlBlendMode(const BlendMode mode) {
  switch (mode) {
    case BlendMode::None:
      return SDL_BLENDMODE_NONE;
    case BlendMode::Add:
      return SDL_BLENDMODE_ADD;
    case BlendMode::Mod:
      return SDL_BLENDMODE_MOD;
    case BlendMode::Mul:
      return SDL_BLENDMODE_MUL;
    case BlendMode::BlendPremultiplied:
      return SDL_BLENDMODE_BLEND_PREMULTIPLIED;
    case BlendMode::Blend:
    default:
      return SDL_BLENDMODE_BLEND;
  }
}

}  // namespace octarine

// 4-corner color/alpha modulation (clockwise from top-left: TL, TR, BR, BL).
struct QuadGradient {
  SDL_Color topLeft{Constants::kUint8Max, Constants::kUint8Max, Constants::kUint8Max, Constants::kUint8Max};
  SDL_Color topRight{Constants::kUint8Max, Constants::kUint8Max, Constants::kUint8Max, Constants::kUint8Max};
  SDL_Color bottomRight{Constants::kUint8Max, Constants::kUint8Max, Constants::kUint8Max, Constants::kUint8Max};
  SDL_Color bottomLeft{Constants::kUint8Max, Constants::kUint8Max, Constants::kUint8Max, Constants::kUint8Max};

  [[nodiscard]] static constexpr QuadGradient Vertical(const SDL_Color top, const SDL_Color bottom) noexcept {
    return {top, top, bottom, bottom};
  }

  [[nodiscard]] static constexpr QuadGradient Horizontal(const SDL_Color left, const SDL_Color right) noexcept {
    return {left, right, right, left};
  }
};

struct SpriteCommand {
  float destX{}, destY{}, destW{}, destH{};
  SDL_FRect srcRect{};
  float rotation{};
  SDL_FPoint pivot{};
  SDL_FlipMode flip{};
  SDL_Texture* texture{};
  // Per-draw modulation: rgb tints (multiplies) the texture, alpha fades it. 255 = no-op.
  SDL_Color colorMod{Constants::kUint8Max, Constants::kUint8Max, Constants::kUint8Max, Constants::kUint8Max};
  SDL_BlendMode blendMode{SDL_BLENDMODE_BLEND};
};

struct SquareCommand {
  SDL_FRect destRect{};
  SDL_Color color{};
  float rotation{};
  SDL_FPoint pivot{};
  SDL_BlendMode blendMode{SDL_BLENDMODE_BLEND};
  std::array<SDL_Color, 4> cornerColors{};
  bool hasCornerColors{false};

  constexpr void SetCornerColors(const SDL_Color topLeft, const SDL_Color topRight, const SDL_Color bottomRight,
                                 const SDL_Color bottomLeft) noexcept {
    cornerColors = {topLeft, topRight, bottomRight, bottomLeft};
    hasCornerColors = true;
  }

  constexpr void SetVerticalGradient(const SDL_Color top, const SDL_Color bottom) noexcept {
    SetCornerColors(top, top, bottom, bottom);
  }

  constexpr void SetHorizontalGradient(const SDL_Color left, const SDL_Color right) noexcept {
    SetCornerColors(left, right, right, left);
  }
};

struct TextCommand {
  SDL_FRect destRect{};
  SDL_Texture* texture{};
  SDL_Color colorMod{Constants::kUint8Max, Constants::kUint8Max, Constants::kUint8Max, Constants::kUint8Max};
};

struct CircleCommand {
  SDL_FPoint center{};
  float radiusX{};
  float radiusY{};
  float rotation{};
  float thickness{1.0f};
  SDL_Color color{};
  SDL_BlendMode blendMode{SDL_BLENDMODE_BLEND};
  bool filled{true};
};

struct LineCommand {
  SDL_FPoint start{};
  SDL_FPoint end{};
  float thickness{1.0f};
  SDL_Color color{};
  SDL_BlendMode blendMode{SDL_BLENDMODE_BLEND};
};

struct TriangleCommand {
  SDL_FPoint p1{};
  SDL_FPoint p2{};
  SDL_FPoint p3{};
  float thickness{1.0f};
  SDL_Color color{};
  SDL_BlendMode blendMode{SDL_BLENDMODE_BLEND};
  bool filled{true};
};

struct CapsuleCommand {
  SDL_FPoint start{};
  SDL_FPoint end{};
  float radius{};
  float thickness{1.0f};
  SDL_Color color{};
  SDL_BlendMode blendMode{SDL_BLENDMODE_BLEND};
  bool filled{true};
};

struct TileChunkCommand {
  const SDL_Vertex* vertices{nullptr};
  const int* indices{nullptr};
  SDL_Texture* texture{nullptr};
  int vertexCount{0};
  int indexCount{0};
  SDL_BlendMode blendMode{SDL_BLENDMODE_BLEND};
};

// Maximum vertices per single SDL_RenderGeometry submission for PARTICLE_BATCH.
// Quad-aligned batches exceeding this limit are sliced into <= kMaxParticleBatchVerts chunks
// reusing indices[0..((sliceVerts/4)*6)-1] (a 0-based sequential quad index buffer).
inline constexpr int kMaxParticleBatchVerts = 60000;

// Non-owning zero-copy geometry batch submitted to RenderQueue.
// Callers must guarantee vertices and indices remain valid until Renderer::DrawQueue completes
// (including across paused presentation frames that re-draw the cached RenderQueue).
// When vertexCount > kMaxParticleBatchVerts, vertexCount must be a multiple of 4,
// indexCount must equal (vertexCount / 4) * 6, and indices must hold a 0-based sequential
// quad index buffer covering at least kMaxParticleBatchVerts vertices.
struct ParticleBatchCommand {
  const SDL_Vertex* vertices{nullptr};
  const int* indices{nullptr};
  SDL_Texture* texture{nullptr};  // nullptr -> untextured (uses 1x1 white_tex_ if materialId != 0)
  int vertexCount{0};
  int indexCount{0};
  SDL_BlendMode blendMode{SDL_BLENDMODE_BLEND};
};
