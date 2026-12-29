#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "Game/EngineOptions.h"

// Per-file asset metadata, parsed from an optional `<file>.meta` Lua sidecar. A missing sidecar
// means "all defaults". Each struct owns an `applyDefaults(...)` that fills any unset field from
// project-wide defaults (GameConfig) and the constants below, so downstream code always sees a
// fully-resolved struct. These types depend on nothing engine-specific (no SDL) so they can be
// unit-tested in isolation.

// Glyph size baked when a font sidecar omits `sizes`.
inline constexpr float kDefaultFontSize = 16.0F;

struct TextureMeta {
  std::optional<std::string> id;       // override the derived id (filename stem)
  std::optional<ScaleMode> scaleMode;  // nearest/linear; falls back to the project default
  std::optional<std::string> atlas;    // atlas group name ; nullopt = loose texture
  bool noAtlas{false};                 // meta.no_atlas = true ; never folded into an atlas even if
                                       // a sibling pulls the group via atlas=. For pixel-art that
                                       // hates packing bleed at sub-pixel src_rect math.

  // `defaultScaleMode` is the GameConfig DefaultScalingMode (nullopt -> nearest). An explicit
  // sidecar value always wins.
  void applyDefaults(std::optional<ScaleMode> defaultScaleMode) {
    if (!scaleMode.has_value()) {
      scaleMode = defaultScaleMode.value_or(ScaleMode::Nearest);
    }
  }
};

struct FontSizeEntry {
  std::optional<std::string> id{};
  float size{kDefaultFontSize};

  FontSizeEntry() = default;
  // Implicit conversion from float keeps `meta.sizes = {12.0F, 16.0F}` ergonomic at call sites
  // (exercised by tests/AssetPipelineTest.cpp).
  // NOLINTBEGIN(google-explicit-constructor,cppcoreguidelines-explicit-constructor,misc-explicit-constructor) -- above
  FontSizeEntry(float s) : size(s) {}
  // NOLINTEND(google-explicit-constructor,cppcoreguidelines-explicit-constructor,misc-explicit-constructor)
  FontSizeEntry(std::optional<std::string> i, float s) : id(std::move(i)), size(s) {}

  bool operator==(float s) const { return size == s; }
};

struct FontMeta {
  std::optional<std::string> id{};     // override the derived id base (filename stem)
  std::vector<FontSizeEntry> sizes{};  // one catalog entry per size; defaults to { kDefaultFontSize }

  void applyDefaults() {
    if (sizes.empty()) {
      sizes.emplace_back(std::nullopt, kDefaultFontSize);
    }
  }
};

struct AudioMeta {
  std::optional<std::string> id;  // override the derived id (filename stem)
  bool stream{false};             // stream from disk vs full decode
  bool normalize{false};          // run BS.1770 loudness normalization at bake (WAV only)

  void applyDefaults() {}  // `stream`/`normalize` already carry their defaults
};
