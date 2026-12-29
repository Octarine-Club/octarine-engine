#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <glm/glm.hpp>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace octarine {

// Lightweight little-endian binary writer appending into a caller-owned std::string buffer.
// Designed for C++ game modules implementing custom binary save formats for SaveStore.
class BinaryWriter {
 public:
  explicit BinaryWriter(std::string& out) noexcept : out_(&out) {}

  void Reserve(std::size_t bytes) { out_->reserve(out_->size() + bytes); }

  [[nodiscard]] std::size_t Size() const noexcept { return out_->size(); }

  void WriteBool(bool v) { WriteU8(v ? 1U : 0U); }

  void WriteU8(std::uint8_t v) { out_->push_back(static_cast<char>(v)); }

  void WriteU16(std::uint16_t v) {
    const auto u = static_cast<unsigned int>(v);
    out_->push_back(static_cast<char>(u & 0xFFU));
    out_->push_back(static_cast<char>((u >> 8U) & 0xFFU));
  }

  void WriteU32(std::uint32_t v) {
    for (unsigned shift = 0; shift < 32; shift += 8) {
      out_->push_back(static_cast<char>((v >> shift) & 0xFFU));
    }
  }

  void WriteU64(std::uint64_t v) {
    for (unsigned shift = 0; shift < 64; shift += 8) {
      out_->push_back(static_cast<char>((v >> shift) & 0xFFU));
    }
  }

  void WriteI8(std::int8_t v) { WriteU8(static_cast<std::uint8_t>(v)); }

  void WriteI16(std::int16_t v) { WriteU16(static_cast<std::uint16_t>(v)); }

  void WriteI32(std::int32_t v) { WriteU32(static_cast<std::uint32_t>(v)); }

  void WriteI64(std::int64_t v) { WriteU64(static_cast<std::uint64_t>(v)); }

  void WriteF32(float v) { WriteU32(std::bit_cast<std::uint32_t>(v)); }

  void WriteF64(double v) { WriteU64(std::bit_cast<std::uint64_t>(v)); }

  void WriteVec2(const glm::vec2& v) {
    WriteF32(v.x);
    WriteF32(v.y);
  }

  void WriteVec3(const glm::vec3& v) {
    WriteF32(v.x);
    WriteF32(v.y);
    WriteF32(v.z);
  }

  void WriteVec4(const glm::vec4& v) {
    WriteF32(v.x);
    WriteF32(v.y);
    WriteF32(v.z);
    WriteF32(v.w);
  }

  void WriteBytes(std::span<const std::uint8_t> bytes) {
    if (!bytes.empty()) {
      out_->append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    }
  }

  [[nodiscard]] bool WriteString(std::string_view str) {
    if (str.size() > std::numeric_limits<std::uint32_t>::max()) {
      return false;
    }
    WriteU32(static_cast<std::uint32_t>(str.size()));
    if (!str.empty()) {
      out_->append(str.data(), str.size());
    }
    return true;
  }

  template <typename T, typename WriteElemFn>
  [[nodiscard]] bool WriteVector(const std::vector<T>& items, WriteElemFn&& fn) {
    auto&& writeElem = std::forward<WriteElemFn>(fn);
    if (items.size() > std::numeric_limits<std::uint32_t>::max()) {
      return false;
    }
    WriteU32(static_cast<std::uint32_t>(items.size()));
    if constexpr (std::is_convertible_v<decltype(writeElem(*this, std::declval<const T&>())), bool>) {
      return std::ranges::all_of(items, [&](const auto& item) { return static_cast<bool>(writeElem(*this, item)); });
    } else {
      for (const auto& item : items) {
        writeElem(*this, item);
      }
      return true;
    }
  }

 private:
  std::string* out_;
};

// Bounds-checked little-endian binary reader over a non-owning std::string_view.
// Never throws and never reads past the input buffer.
class BinaryReader {
 public:
  static constexpr std::size_t kDefaultMaxStringBytes = 16ULL * 1024ULL * 1024ULL;
  static constexpr std::size_t kDefaultMaxVectorElements = 1'000'000ULL;

  explicit BinaryReader(std::string_view data) noexcept : data_(data) {}

  [[nodiscard]] std::size_t Size() const noexcept { return data_.size(); }
  [[nodiscard]] std::size_t Position() const noexcept { return pos_; }
  [[nodiscard]] std::size_t Remaining() const noexcept { return data_.size() - pos_; }
  [[nodiscard]] bool AtEnd() const noexcept { return pos_ >= data_.size(); }

  [[nodiscard]] bool Skip(std::size_t bytes) noexcept {
    if (bytes > Remaining()) return false;
    pos_ += bytes;
    return true;
  }

  [[nodiscard]] bool ReadBool(bool& out) noexcept {
    std::uint8_t raw = 0;
    if (!ReadU8(raw) || raw > 1U) return false;
    out = (raw != 0U);
    return true;
  }

  [[nodiscard]] bool ReadU8(std::uint8_t& out) noexcept {
    if (Remaining() < 1) return false;
    out = static_cast<std::uint8_t>(data_[pos_++]);
    return true;
  }

  [[nodiscard]] bool ReadU16(std::uint16_t& out) noexcept {
    if (Remaining() < 2) return false;
    const auto b0 = static_cast<unsigned int>(static_cast<std::uint8_t>(data_[pos_]));
    const auto b1 = static_cast<unsigned int>(static_cast<std::uint8_t>(data_[pos_ + 1]));
    pos_ += 2;
    out = static_cast<std::uint16_t>(b0 | (b1 << 8U));
    return true;
  }

  [[nodiscard]] bool ReadU32(std::uint32_t& out) noexcept {
    if (Remaining() < 4) return false;
    std::uint32_t v = 0;
    for (unsigned i = 0; i < 4; ++i) {
      v |= static_cast<std::uint32_t>(static_cast<std::uint8_t>(data_[pos_ + i])) << (i * 8U);
    }
    pos_ += 4;
    out = v;
    return true;
  }

  [[nodiscard]] bool ReadU64(std::uint64_t& out) noexcept {
    if (Remaining() < 8) return false;
    std::uint64_t v = 0;
    for (unsigned i = 0; i < 8; ++i) {
      v |= static_cast<std::uint64_t>(static_cast<std::uint8_t>(data_[pos_ + i])) << (i * 8U);
    }
    pos_ += 8;
    out = v;
    return true;
  }

  [[nodiscard]] bool ReadI8(std::int8_t& out) noexcept {
    std::uint8_t raw = 0;
    if (!ReadU8(raw)) return false;
    out = static_cast<std::int8_t>(raw);
    return true;
  }

  [[nodiscard]] bool ReadI16(std::int16_t& out) noexcept {
    std::uint16_t raw = 0;
    if (!ReadU16(raw)) return false;
    out = static_cast<std::int16_t>(raw);
    return true;
  }

  [[nodiscard]] bool ReadI32(std::int32_t& out) noexcept {
    std::uint32_t raw = 0;
    if (!ReadU32(raw)) return false;
    out = static_cast<std::int32_t>(raw);
    return true;
  }

  [[nodiscard]] bool ReadI64(std::int64_t& out) noexcept {
    std::uint64_t raw = 0;
    if (!ReadU64(raw)) return false;
    out = static_cast<std::int64_t>(raw);
    return true;
  }

  [[nodiscard]] bool ReadF32(float& out) noexcept {
    std::uint32_t raw = 0;
    if (!ReadU32(raw)) return false;
    out = std::bit_cast<float>(raw);
    return true;
  }

  [[nodiscard]] bool ReadF64(double& out) noexcept {
    std::uint64_t raw = 0;
    if (!ReadU64(raw)) return false;
    out = std::bit_cast<double>(raw);
    return true;
  }

  [[nodiscard]] bool ReadVec2(glm::vec2& out) noexcept { return ReadF32(out.x) && ReadF32(out.y); }

  [[nodiscard]] bool ReadVec3(glm::vec3& out) noexcept { return ReadF32(out.x) && ReadF32(out.y) && ReadF32(out.z); }

  [[nodiscard]] bool ReadVec4(glm::vec4& out) noexcept {
    return ReadF32(out.x) && ReadF32(out.y) && ReadF32(out.z) && ReadF32(out.w);
  }

  [[nodiscard]] bool ReadBytes(std::span<std::uint8_t> out) noexcept {
    if (out.size() > Remaining()) return false;
    if (!out.empty()) {
      std::memcpy(out.data(), data_.data() + pos_, out.size());
      pos_ += out.size();
    }
    return true;
  }

  [[nodiscard]] bool ReadString(std::string& out, std::size_t maxLen = kDefaultMaxStringBytes) {
    std::uint32_t len = 0;
    if (!ReadU32(len) || static_cast<std::size_t>(len) > maxLen || static_cast<std::size_t>(len) > Remaining()) {
      return false;
    }
    out.assign(data_.data() + pos_, len);
    pos_ += len;
    return true;
  }

  template <typename T, typename ReadElemFn>
  [[nodiscard]] bool ReadVector(std::vector<T>& out, ReadElemFn&& fn,
                                std::size_t maxElements = kDefaultMaxVectorElements) {
    auto&& readElem = std::forward<ReadElemFn>(fn);
    std::uint32_t count = 0;
    if (!ReadU32(count) || static_cast<std::size_t>(count) > maxElements) {
      return false;
    }
    out.clear();
    // Cap pre-allocation by remaining byte count so a forged count header cannot cause an OOM spike.
    out.reserve(std::min<std::size_t>(count, Remaining()));
    for (std::uint32_t i = 0; i < count; ++i) {
      T elem{};
      if (!readElem(*this, elem)) {
        out.clear();
        return false;
      }
      out.push_back(std::move(elem));
    }
    return true;
  }

 private:
  std::string_view data_;
  std::size_t pos_{0};
};

}  // namespace octarine
