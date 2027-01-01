#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <new>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "Entity.h"
#include "General/Assert.h"

constexpr size_t kChunkSize = size_t{16} * size_t{1024};  // 16KB

class Archetype;

class ComponentTypeManager {
 public:
  static uint32_t NextId() noexcept {
    static std::atomic<uint32_t> next_id{0};
    return next_id.fetch_add(1, std::memory_order_relaxed);
  }
};

template <typename T>
inline uint32_t GetComponentFamily() noexcept {
  using CleanT = std::remove_cvref_t<T>;
  if constexpr (!std::is_same_v<T, CleanT>) {
    return GetComponentFamily<CleanT>();
  } else {
    static const uint32_t id = ComponentTypeManager::NextId();
    return id;
  }
}

struct ChunkHeader {
  uint32_t entity_count;
  // Active entities occupy [0, active_count); inactive occupy [active_count, entity_count).
  uint32_t active_count;
};

// Tracks entity relocation indices during Archetype::RemoveEntity.
struct ChunkRemoveSwap {
  Entity entity;
  size_t chunkIndex;
  size_t indexInChunk;
};

// Tracks intra-chunk entity relocation indices during Chunk::RemoveEntity.
struct ChunkLocalSwap {
  Entity entity{};
  size_t indexInChunk = 0;
};

struct ChunkLocalSwaps {
  std::array<ChunkLocalSwap, 2> items{};
  uint8_t count = 0;

  void Push(const Entity entity, const size_t indexInChunk) {
    assert(count < items.size());
    items[count++] = {entity, indexInChunk};
  }
};

struct ComponentInfo {
  ComponentID id{};
  std::string name;
  size_t size{};
  size_t alignment{};
  // Type-erased lifecycle operations for non-trivial components.
  void (*move_construct)(void* dst, void* src) = nullptr;
  void (*destroy)(void* ptr) = nullptr;
  // In-chunk slot swap for partition shuffling.
  void (*swap)(void* a, void* b) = nullptr;
};

struct EntityLocation {
  Archetype* archetype;
  size_t chunkIndex;
  size_t indexInChunk;
};

struct ArchetypeEdge {
  Archetype* add;
  Archetype* remove;
};

namespace Internal {
inline ArchetypeID GetNextArchetypeID() {
  static ArchetypeID lastID = 0;
  return lastID++;
}
}  // namespace Internal

constexpr size_t kUsableSpace = kChunkSize;

// Align chunk storage to a 64-byte cache line to prevent faults on AVX/AVX2 vectorized SoA moves.
constexpr size_t kChunkAlignment = 64;

class Chunk {
 public:
  explicit Chunk()
      : header_(),
        buffer_(static_cast<unsigned char*>(::operator new[](kUsableSpace, std::align_val_t{kChunkAlignment}))) {
    OCT_VERIFY(buffer_ != nullptr, "Chunk 16KB aligned allocation returned null");
    OCT_VERIFY((reinterpret_cast<std::uintptr_t>(buffer_) % kChunkAlignment) == 0U,
               "Chunk buffer violates 64-byte SIMD alignment");
    header_.entity_count = 0;
    header_.active_count = 0;
  }

  ~Chunk() { ::operator delete[](buffer_, std::align_val_t{kChunkAlignment}); }

  Chunk(Chunk&& other) noexcept : header_(other.header_), buffer_(other.buffer_) {
    other.buffer_ = nullptr;
    other.header_.entity_count = 0;
    other.header_.active_count = 0;
  }

  Chunk& operator=(Chunk&& other) noexcept {
    if (this != &other) {
      ::operator delete[](buffer_, std::align_val_t{kChunkAlignment});
      header_ = other.header_;
      buffer_ = other.buffer_;
      other.buffer_ = nullptr;
      other.header_.entity_count = 0;
      other.header_.active_count = 0;
    }
    return *this;
  }

  Chunk(const Chunk&) = delete;
  Chunk& operator=(const Chunk&) = delete;

  [[nodiscard]] void* GetComponentArray(const size_t offset) const noexcept {
    assert(offset < kUsableSpace);
    return buffer_ + offset;
  }

  [[nodiscard]] size_t GetEntityCount() const { return header_.entity_count; }
  [[nodiscard]] size_t GetActiveCount() const { return header_.active_count; }

  [[nodiscard]] const Entity* GetEntityArray() const { return reinterpret_cast<const Entity*>(buffer_); }

  template <typename T>
  void AddComponent(T&& component, const size_t offset, const size_t index) {
    using DecayedT = std::decay_t<T>;
    assert(offset < kUsableSpace);
    assert(index < header_.entity_count);
    ::new (buffer_ + offset + index * sizeof(DecayedT)) DecayedT(std::forward<T>(component));
  }

  // Appends entity record prior to component initialization.
  void AddEntity(const Entity entity, [[maybe_unused]] const size_t capacity) {
    assert(header_.entity_count < capacity);
    auto* entity_array = reinterpret_cast<Entity*>(buffer_);
    entity_array[header_.entity_count] = entity;
    header_.entity_count++;
  }

  void IncrementActive() {
    assert(header_.active_count < header_.entity_count);
    ++header_.active_count;
  }

  void DecrementActive() {
    assert(header_.active_count > 0);
    --header_.active_count;
  }

  // Swaps entity and component data between two slots in the chunk.
  void Swap(const size_t i, const size_t j, const std::vector<size_t>& componentOffsets,
            const std::vector<ComponentInfo>& componentInfos) const {
    assert(componentOffsets.size() == componentInfos.size());
    assert(i < header_.entity_count && j < header_.entity_count);
    if (i == j) return;
    auto* entity_array = reinterpret_cast<Entity*>(buffer_);
    std::swap(entity_array[i], entity_array[j]);
    for (size_t c = 0; c < componentOffsets.size(); ++c) {
      const auto& info = componentInfos[c];
      if (info.size == 0 || !info.swap) continue;
      unsigned char* a = buffer_ + componentOffsets[c] + i * info.size;
      unsigned char* b = buffer_ + componentOffsets[c] + j * info.size;
      info.swap(a, b);
    }
  }

  // Removes entity and relocates boundary entities to preserve dense storage without heap allocation.
  ChunkLocalSwaps RemoveEntity(const size_t index, const std::vector<size_t>& componentOffsets,
                               const std::vector<ComponentInfo>& componentInfos) {
    assert(componentOffsets.size() == componentInfos.size());
    ChunkLocalSwaps swaps;
    if (index >= header_.entity_count) return swaps;

    const auto* entityArray = reinterpret_cast<Entity*>(buffer_);
    const bool wasActive = index < header_.active_count;

    DestroyComponentsAt(index, componentOffsets, componentInfos);

    // Active-region collapse: pull the last active entity into the freed slot so the active
    // prefix stays dense. Skip when the removed entity was already at the boundary.
    if (wasActive && index + 1 < header_.active_count) {
      const size_t srcIdx = header_.active_count - 1;
      MoveEntitySlot(index, srcIdx, componentOffsets, componentInfos);
      swaps.Push(entityArray[index], index);
    }

    if (wasActive) --header_.active_count;

    // The freed slot after the active collapse is either `index` (inactive removal) or the
    // post-decrement active_count (active removal — the slot that was the active boundary).
    const size_t freedSlot = wasActive ? header_.active_count : index;
    const size_t lastSlot = header_.entity_count - 1;

    // Standard swap-with-end: pull the last entity (always inactive at this point) into the
    // freed slot. Skip when there's nothing to pull.
    if (freedSlot != lastSlot) {
      MoveEntitySlot(freedSlot, lastSlot, componentOffsets, componentInfos);
      swaps.Push(entityArray[freedSlot], freedSlot);
    }

    --header_.entity_count;
    assert(header_.active_count <= header_.entity_count);
    return swaps;
  }

  // Destroys all live non-trivial components in this chunk prior to buffer deallocation.
  void DestroyAll(const std::vector<size_t>& componentOffsets, const std::vector<ComponentInfo>& componentInfos) {
    if (!buffer_) return;
    assert(componentOffsets.size() == componentInfos.size());
    for (size_t i = 0; i < header_.entity_count; ++i) {
      DestroyComponentsAt(i, componentOffsets, componentInfos);
    }
    header_.entity_count = 0;
    header_.active_count = 0;
  }

 private:
  void DestroyComponentsAt(const size_t slot, const std::vector<size_t>& componentOffsets,
                           const std::vector<ComponentInfo>& componentInfos) const {
    assert(slot < header_.entity_count);
    assert(componentOffsets.size() == componentInfos.size());
    for (size_t c = 0; c < componentOffsets.size(); ++c) {
      const auto& info = componentInfos[c];
      if (!info.destroy) continue;
      unsigned char* slot_ptr = buffer_ + componentOffsets[c] + slot * info.size;
      info.destroy(slot_ptr);
    }
  }

  void MoveEntitySlot(const size_t destSlot, const size_t srcSlot, const std::vector<size_t>& componentOffsets,
                      const std::vector<ComponentInfo>& componentInfos) const {
    assert(destSlot < header_.entity_count);
    assert(srcSlot < header_.entity_count);
    assert(destSlot != srcSlot);
    assert(componentOffsets.size() == componentInfos.size());
    auto* entityArray = reinterpret_cast<Entity*>(buffer_);
    for (size_t c = 0; c < componentOffsets.size(); ++c) {
      const auto& info = componentInfos[c];
      if (info.size == 0) continue;
      unsigned char* dest_ptr = buffer_ + componentOffsets[c] + destSlot * info.size;
      unsigned char* source_ptr = buffer_ + componentOffsets[c] + srcSlot * info.size;
      if (info.move_construct) {
        info.move_construct(dest_ptr, source_ptr);
      } else {
        std::memcpy(dest_ptr, source_ptr, info.size);
      }
      if (info.destroy) info.destroy(source_ptr);
    }
    entityArray[destSlot] = entityArray[srcSlot];
  }

  ChunkHeader header_;
  unsigned char* buffer_;
};

class Archetype {
 public:
  template <typename... TComponents>
  friend class ArchetypeQuery;

  explicit Archetype(const std::vector<ComponentInfo>& componentsInfo, const bool retainFirstChunk = false)
      : archetype_id_(Internal::GetNextArchetypeID()),
        component_infos_(componentsInfo),
        retain_first_chunk_(retainFirstChunk) {
    archetype_type_.reserve(component_infos_.size());

    // Sort component_infos_ by id so component ordering matches archetype_type_ ordering.
    std::ranges::sort(component_infos_, [](const ComponentInfo& a, const ComponentInfo& b) { return a.id < b.id; });

    for (auto& component_info : component_infos_) {
      archetype_type_.push_back(component_info.id);
    }

    CalculateLayout();
  }

  ~Archetype() {
    for (auto& chunk : chunks_) {
      chunk.DestroyAll(component_offsets_, component_infos_);
    }
  }

  Archetype(const Archetype&) = delete;
  Archetype& operator=(const Archetype&) = delete;
  Archetype(Archetype&&) = delete;
  Archetype& operator=(Archetype&&) = delete;

  [[nodiscard]] const ArchetypeType& type() const { return archetype_type_; }
  [[nodiscard]] ArchetypeID GetID() const { return archetype_id_; }
  [[nodiscard]] const std::vector<ComponentInfo>& component_infos() const { return component_infos_; }

  [[nodiscard]] Entity GetEntity(size_t chunkIndex, size_t indexInChunk) const {
    assert(chunkIndex < chunks_.size());
    assert(indexInChunk < chunks_[chunkIndex].GetEntityCount());
    return chunks_[chunkIndex].GetEntityArray()[indexInChunk];
  }

  [[nodiscard]] size_t GetActiveCountInChunk(size_t chunkIndex) const {
    assert(chunkIndex < chunks_.size());
    return chunks_[chunkIndex].GetActiveCount();
  }

  [[nodiscard]] size_t GetEntityCountInChunk(size_t chunkIndex) const {
    assert(chunkIndex < chunks_.size());
    return chunks_[chunkIndex].GetEntityCount();
  }

  [[nodiscard]] size_t GetChunkCount() const { return chunks_.size(); }
  [[nodiscard]] size_t GetChunkCapacity() const { return chunk_capacity_; }

  [[nodiscard]] size_t GetEntityCount() const {
    size_t count = 0;
    for (const auto& chunk : chunks_) {
      count += chunk.GetEntityCount();
    }
    return count;
  }

  [[nodiscard]] size_t GetActiveCount() const {
    size_t count = 0;
    for (const auto& chunk : chunks_) {
      count += chunk.GetActiveCount();
    }
    return count;
  }

  [[nodiscard]] bool IsEmpty() const { return chunks_.empty(); }

  EntityLocation AddEntity(const Entity entity) {
    // Cached first-non-full chunk index advances monotonically as earlier chunks fill.
    while (first_non_full_chunk_ < chunks_.size() &&
           chunks_[first_non_full_chunk_].GetEntityCount() >= chunk_capacity_) {
      ++first_non_full_chunk_;
    }

    if (first_non_full_chunk_ < chunks_.size()) {
      auto& chunk = chunks_[first_non_full_chunk_];
      chunk.AddEntity(entity, chunk_capacity_);
      return {this, first_non_full_chunk_, chunk.GetEntityCount() - 1};
    }

    chunks_.emplace_back();
    chunks_.back().AddEntity(entity, chunk_capacity_);
    return {this, chunks_.size() - 1, 0};
  }

  // Allocation-free entity removal invoking onRelocate(Entity, chunkIndex, indexInChunk) for displaced entities.
  template <typename RelocateFn>
  void RemoveEntity(const EntityLocation& location, RelocateFn&& onRelocate) {
    auto&& relocate = std::forward<RelocateFn>(onRelocate);
    AssertLocation(location);
    const size_t targetChunk = location.chunkIndex;
    const auto localSwaps =
        chunks_[targetChunk].RemoveEntity(location.indexInChunk, component_offsets_, component_infos_);

    for (uint8_t i = 0; i < localSwaps.count; ++i) {
      const auto& swap = localSwaps.items[i];
      assert(swap.indexInChunk < chunks_[targetChunk].GetEntityCount());
      relocate(swap.entity, targetChunk, swap.indexInChunk);
    }

    if (chunks_[targetChunk].GetEntityCount() == 0) {
      PruneEmptyChunkAt(targetChunk, relocate);
    } else if (targetChunk < first_non_full_chunk_) {
      first_non_full_chunk_ = targetChunk;
    }
    assert(retain_first_chunk_ || targetChunk >= chunks_.size() || chunks_[targetChunk].GetEntityCount() > 0);
  }

  // Returns relocations from removal (boundary collapse, swap-with-end, and chunk pruning).
  std::vector<ChunkRemoveSwap> RemoveEntity(const EntityLocation& location) {
    std::vector<ChunkRemoveSwap> swaps;
    RemoveEntity(location, [&](const Entity entity, const size_t chunkIdx, const size_t idxInChunk) {
      swaps.push_back({entity, chunkIdx, idxInChunk});
    });
    return swaps;
  }

  // Outcome of partition transition, including any displaced entity.
  struct PartitionResult {
    size_t newSlot;
    std::optional<Entity> displaced;
  };

  // Moves entity from inactive tail into active prefix.
  PartitionResult Activate(const EntityLocation& location) {
    AssertLocation(location);
    auto& chunk = chunks_[location.chunkIndex];
    assert(location.indexInChunk >= chunk.GetActiveCount());
    const size_t boundary = chunk.GetActiveCount();
    PartitionResult result{boundary, std::nullopt};
    if (location.indexInChunk != boundary) {
      chunk.Swap(location.indexInChunk, boundary, component_offsets_, component_infos_);
      result.displaced = chunk.GetEntityArray()[location.indexInChunk];
    }
    chunk.IncrementActive();
    return result;
  }

  // Moves entity from active prefix into inactive tail.
  PartitionResult Deactivate(const EntityLocation& location) {
    AssertLocation(location);
    auto& chunk = chunks_[location.chunkIndex];
    assert(location.indexInChunk < chunk.GetActiveCount());
    chunk.DecrementActive();
    const size_t boundary = chunk.GetActiveCount();  // post-decrement: new first inactive slot
    PartitionResult result{boundary, std::nullopt};
    if (location.indexInChunk != boundary) {
      chunk.Swap(location.indexInChunk, boundary, component_offsets_, component_infos_);
      result.displaced = chunk.GetEntityArray()[location.indexInChunk];
    }
    return result;
  }

  static constexpr size_t kInvalidComponentIndex = static_cast<size_t>(-1);

  [[nodiscard]] size_t GetComponentIndex(const ComponentID id) const noexcept {
    for (size_t i = 0; i < archetype_type_.size(); ++i) {
      if (archetype_type_[i] == id) return i;
      if (archetype_type_[i] > id) break;
    }
    return kInvalidComponentIndex;
  }

  [[nodiscard]] size_t GetComponentByteOffset(const ComponentID id) const {
    const size_t idx = GetComponentIndex(id);
    return idx != kInvalidComponentIndex ? component_offsets_[idx] : kInvalidComponentIndex;
  }

  [[nodiscard]] bool HasComponent(const ComponentID id) const {
    return GetComponentIndex(id) != kInvalidComponentIndex;
  }

  template <typename T>
  void AddComponent(const EntityLocation& location, const Entity& componentEntity, T&& component) {
    AssertLocation(location);
    const auto id = componentEntity.GetId();
    const auto index = GetComponentIndex(id);
    assert(index != kInvalidComponentIndex);
    chunks_[location.chunkIndex].AddComponent(std::forward<T>(component), component_offsets_[index],
                                              location.indexInChunk);
  }

  template <typename T>
  [[nodiscard]] T* GetComponentArrayByIndex(const size_t chunkIndex, const size_t componentIndex) const noexcept {
    assert(chunkIndex < chunks_.size());
    assert(componentIndex < component_offsets_.size());
    return static_cast<T*>(chunks_[chunkIndex].GetComponentArray(component_offsets_[componentIndex]));
  }

  template <typename T>
  [[nodiscard]] T* GetComponentArrayByOffset(const size_t chunkIndex, const size_t byteOffset) const {
    assert(chunkIndex < chunks_.size());
    return static_cast<T*>(chunks_[chunkIndex].GetComponentArray(byteOffset));
  }

  template <typename T>
  [[nodiscard]] T* GetComponentArray(const size_t chunkIndex, const ComponentID componentId) const {
    assert(chunkIndex < chunks_.size());
    const auto index = GetComponentIndex(componentId);
    assert(index != kInvalidComponentIndex);
    return static_cast<T*>(chunks_[chunkIndex].GetComponentArray(component_offsets_[index]));
  }

  template <typename T>
  [[nodiscard]] T* TryGetComponentArray(const size_t chunkIndex, const ComponentID componentId) const {
    assert(chunkIndex < chunks_.size());
    const auto index = GetComponentIndex(componentId);
    if (index == kInvalidComponentIndex) {
      return nullptr;
    }
    return static_cast<T*>(chunks_[chunkIndex].GetComponentArray(component_offsets_[index]));
  }

  // Move-constructs shared components between source and destination archetype slots using a
  // linear two-pointer walk over the sorted component ID arrays.
  void CopyComponents(const EntityLocation& sourceLocation, const EntityLocation& destinationLocation) const {
    assert(sourceLocation.archetype != this);
    assert(destinationLocation.archetype == this);
    const auto& sourceType = sourceLocation.archetype->type();

    size_t srcIdx = 0;
    size_t dstIdx = 0;
    while (srcIdx < sourceType.size() && dstIdx < archetype_type_.size()) {
      if (sourceType[srcIdx] < archetype_type_[dstIdx]) {
        ++srcIdx;
      } else if (archetype_type_[dstIdx] < sourceType[srcIdx]) {
        ++dstIdx;
      } else {
        CopyComponentSlot(sourceLocation, destinationLocation, srcIdx, dstIdx);
        ++srcIdx;
        ++dstIdx;
      }
    }
  }

  std::unordered_map<EntityID, ArchetypeEdge> edges;

 private:
  void CopyComponentSlot(const EntityLocation& sourceLocation, const EntityLocation& destinationLocation,
                         const size_t sourceTypeIndex, const size_t destTypeIndex) const {
    const auto& info = component_infos_[destTypeIndex];
    if (info.size == 0) return;

    const auto& sourceChunk = sourceLocation.archetype->chunks_[sourceLocation.chunkIndex];
    auto& destChunk = chunks_[destinationLocation.chunkIndex];

    void* sourceArray = sourceChunk.GetComponentArray(sourceLocation.archetype->component_offsets_[sourceTypeIndex]);
    void* destArray = destChunk.GetComponentArray(component_offsets_[destTypeIndex]);

    unsigned char* source_component_ptr =
        static_cast<unsigned char*>(sourceArray) + sourceLocation.indexInChunk * info.size;
    unsigned char* dest_component_ptr =
        static_cast<unsigned char*>(destArray) + destinationLocation.indexInChunk * info.size;

    if (info.move_construct) {
      info.move_construct(dest_component_ptr, source_component_ptr);
    } else {
      std::memcpy(dest_component_ptr, source_component_ptr, info.size);
    }
  }

  size_t ComputeLayoutForCapacity(const size_t capacity) {
    constexpr size_t kCacheLineAlignment = 64;
    size_t current_offset = capacity * sizeof(Entity);
    for (size_t i = 0; i < component_infos_.size(); ++i) {
      const auto& info = component_infos_[i];
      if (info.size == 0) {
        component_offsets_[i] = current_offset;
        continue;
      }
      const size_t align = std::max(info.alignment, kCacheLineAlignment);
      const size_t padding = (align - (current_offset % align)) % align;
      current_offset += padding;
      component_offsets_[i] = current_offset;
      current_offset += capacity * info.size;
    }
    return current_offset;
  }

  void CalculateLayout() {
    size_t entityComponentSize = sizeof(Entity);
    for (const auto& info : component_infos_) {
      entityComponentSize += info.size;
    }

    if (entityComponentSize == 0) {
      chunk_capacity_ = 0;
      return;
    }

    chunk_capacity_ = kUsableSpace / entityComponentSize;
    component_offsets_.resize(component_infos_.size());
    size_t current_offset = ComputeLayoutForCapacity(chunk_capacity_);

    while (chunk_capacity_ > 0 && current_offset > kUsableSpace) {
      const size_t overflow = current_offset - kUsableSpace;
      const size_t step = std::max<size_t>(1, overflow / entityComponentSize);
      chunk_capacity_ = chunk_capacity_ > step ? chunk_capacity_ - step : 0;
      current_offset = ComputeLayoutForCapacity(chunk_capacity_);
    }
    if (chunk_capacity_ == 0) {
      throw std::length_error("Combined component size exceeds maximum chunk capacity (16KB)");
    }
    OCT_VERIFY(current_offset <= kUsableSpace, "Archetype chunk layout exceeds 16KB usable space");
  }

  void AssertLocation([[maybe_unused]] const EntityLocation& location) const {
    assert(location.archetype == this);
    assert(location.chunkIndex < chunks_.size());
    assert(location.indexInChunk < chunks_[location.chunkIndex].GetEntityCount());
  }

  template <typename RelocateFn>
  void PruneEmptyChunkAt(const size_t targetChunk, RelocateFn& onRelocate) {
    assert(!chunks_.empty());
    assert(targetChunk < chunks_.size());
    assert(chunks_[targetChunk].GetEntityCount() == 0);
    if (retain_first_chunk_ && chunks_.size() == 1) {
      first_non_full_chunk_ = 0;
      return;
    }
    const size_t lastChunkIdx = chunks_.size() - 1;
    if (targetChunk == lastChunkIdx) {
      chunks_.pop_back();
    } else {
      chunks_[targetChunk] = std::move(chunks_.back());
      chunks_.pop_back();
      assert(chunks_[targetChunk].GetEntityCount() > 0);
      const auto* entityArray = chunks_[targetChunk].GetEntityArray();
      const size_t count = chunks_[targetChunk].GetEntityCount();
      for (size_t i = 0; i < count; ++i) {
        onRelocate(entityArray[i], targetChunk, i);
      }
    }

    if (first_non_full_chunk_ > chunks_.size()) {
      first_non_full_chunk_ = chunks_.size();
    } else if (targetChunk < first_non_full_chunk_) {
      first_non_full_chunk_ = targetChunk;
    }
    assert(first_non_full_chunk_ <= chunks_.size());
  }

  ArchetypeID archetype_id_;
  ArchetypeType archetype_type_;
  std::vector<ComponentInfo> component_infos_;
  std::vector<size_t> component_offsets_;
  std::vector<Chunk> chunks_;
  size_t chunk_capacity_ = 0;
  size_t first_non_full_chunk_ = 0;
  bool retain_first_chunk_ = false;
};