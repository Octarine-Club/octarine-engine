#include "AssetManager/TextureStore.h"

#include <SDL3_image/SDL_image.h>

#include "General/Logger.h"

SDL_Texture* TextureStore::Add(SDL_Renderer* renderer, const std::string& id, SDL_IOStream* io,
                               const std::string& logPath) {
  SDL_Surface* surface = IMG_Load_IO(io, true);  // closes the stream
  if (!surface) {
    Logger::Error("Failed to load image surface: " + std::string(SDL_GetError()));
    return nullptr;
  }

  // SDL3's GPU renderer backs INDEX8 textures with an R8 index texture plus an internal
  // palette shader, which custom SDL_GPURenderState fragment shaders bypass. Expanding
  // indexed images to RGBA32 once at upload time ensures custom shaders always sample RGBA.
  SDL_Surface* uploadSurface = surface;
  if (SDL_ISPIXELFORMAT_INDEXED(surface->format)) {
    uploadSurface = SDL_ConvertSurface(surface, SDL_PIXELFORMAT_RGBA32);
    SDL_DestroySurface(surface);
    if (!uploadSurface) {
      Logger::Error("Failed to convert indexed surface to RGBA32: " + std::string(SDL_GetError()));
      return nullptr;
    }
  }

  SDL_Texture* texture = SDL_CreateTextureFromSurface(renderer, uploadSurface);
  SDL_DestroySurface(uploadSurface);
  if (!texture) {
    Logger::Error("Failed to create texture: " + std::string(SDL_GetError()));
    return nullptr;
  }

  if (default_scale_mode_.has_value()) {
    SDL_SetTextureScaleMode(texture, default_scale_mode_.value());
  }
  explicit_scale_ids_.erase(id);

  // Replace prior texture under the same id rather than leaking it.
  if (const auto it = textures_.find(id); it != textures_.end()) {
    Logger::Warn("Replacing existing texture: " + id);
    SDL_DestroyTexture(it->second);
    it->second = texture;
  } else {
    textures_.emplace(id, texture);
  }
  ++generation_;

  Logger::Info("Added texture: " + id + " from path: " + logPath);
  return texture;
}

bool TextureStore::SetExplicitScaleMode(const std::string& id, const SDL_ScaleMode mode) {
  const auto it = textures_.find(id);
  if (it == textures_.end() || it->second == nullptr) {
    return false;
  }
  if (!SDL_SetTextureScaleMode(it->second, mode)) {
    return false;
  }
  explicit_scale_ids_.insert(id);
  return true;
}

SDL_Texture* TextureStore::Get(const std::string& id) const {
  const auto it = textures_.find(id);
  return it == textures_.end() ? nullptr : it->second;
}

bool TextureStore::Remove(const std::string& id) {
  const auto it = textures_.find(id);
  if (it == textures_.end()) return false;
  SDL_DestroyTexture(it->second);
  textures_.erase(it);
  explicit_scale_ids_.erase(id);
  ++generation_;  // invalidate cached SDL_Texture* in sprite renderers
  return true;
}

void TextureStore::Clear() {
  for (const auto& [id, texture] : textures_) {
    SDL_DestroyTexture(texture);
  }
  textures_.clear();
  explicit_scale_ids_.clear();
  ++generation_;
}

namespace {

[[nodiscard]] std::size_t ResolveTextureBytesPerPixel(const SDL_PropertiesID props) noexcept {
  constexpr std::size_t kDefaultBytesPerPixel = 4U;
  const Sint64 fmtVal = SDL_GetNumberProperty(props, SDL_PROP_TEXTURE_FORMAT_NUMBER, 0);
  if (fmtVal <= 0) {
    return kDefaultBytesPerPixel;
  }
  const std::size_t fmtBpp = SDL_BYTESPERPIXEL(static_cast<SDL_PixelFormat>(fmtVal));
  return fmtBpp > 0U ? fmtBpp : kDefaultBytesPerPixel;
}

[[nodiscard]] std::size_t EstimateSingleTextureBytes(SDL_Texture* texture) noexcept {
  if (texture == nullptr) {
    return 0U;
  }
  std::size_t width = 0U;
  std::size_t height = 0U;
  std::size_t bpp = 4U;
  if (const SDL_PropertiesID props = SDL_GetTextureProperties(texture); props != 0U) {
    const Sint64 propW = SDL_GetNumberProperty(props, SDL_PROP_TEXTURE_WIDTH_NUMBER, 0);
    const Sint64 propH = SDL_GetNumberProperty(props, SDL_PROP_TEXTURE_HEIGHT_NUMBER, 0);
    if (propW > 0 && propH > 0) {
      width = static_cast<std::size_t>(propW);
      height = static_cast<std::size_t>(propH);
    }
    bpp = ResolveTextureBytesPerPixel(props);
  }
  if (width == 0U || height == 0U) {
    float fw = 0.0F;
    float fh = 0.0F;
    if (SDL_GetTextureSize(texture, &fw, &fh) && fw > 0.0F && fh > 0.0F) {
      width = static_cast<std::size_t>(fw);
      height = static_cast<std::size_t>(fh);
    }
  }
  return width * height * bpp;
}

}  // namespace

std::size_t TextureStore::GetEstimatedMemoryBytes() const noexcept {
  std::size_t totalBytes = 0U;
  for (const auto& [id, texture] : textures_) {
    totalBytes += EstimateSingleTextureBytes(texture);
  }
  return totalBytes;
}
