#pragma once
#include <condition_variable>
#include <exception>
#include <mutex>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "Component.h"
#include "Context.h"
#include "Entity.h"
#include "General/PerfUtils.h"
#include "General/ThreadPool.h"

template <typename... TComponents>
class ArchetypeQuery {
 public:
  ArchetypeQuery() = default;

  explicit ArchetypeQuery(ArchetypeType type, std::vector<Archetype*> matching_archetypes,
                          const bool include_inactive = false)
      : type_(std::move(type)),
        matching_archetypes_(std::move(matching_archetypes)),
        include_inactive_(include_inactive) {
    assert(sizeof...(TComponents) == type_.size());
    arch_component_offsets_.reserve(matching_archetypes_.size());
    for (const auto* arch : matching_archetypes_) {
      std::array<size_t, sizeof...(TComponents)> offsets{};
      for (size_t i = 0; i < type_.size(); ++i) {
        offsets[i] = arch->GetComponentByteOffset(type_[i]);
      }
      arch_component_offsets_.push_back(offsets);
    }
  }

  void AddMatchingArchetype(Archetype* arch) {
    matching_archetypes_.push_back(arch);
    std::array<size_t, sizeof...(TComponents)> offsets{};
    for (size_t i = 0; i < type_.size(); ++i) {
      offsets[i] = arch->GetComponentByteOffset(type_[i]);
    }
    arch_component_offsets_.push_back(offsets);
  }

  [[nodiscard]] size_t GetTotalEntityCount() const {
    size_t total = 0;
    for (const auto* arch : matching_archetypes_) {
      for (const auto& chunk : arch->chunks_) {
        total += include_inactive_ ? chunk.GetEntityCount() : chunk.GetActiveCount();
      }
    }
    return total;
  }

  // Process matching entities serially via direct chunk-batched loops.
  template <typename Func>
  void ForEach(Func&& func) const {
    auto&& f = std::forward<Func>(func);
    ForEachImpl(f);
  }

  // Process matching chunks directly via contiguous typed component arrays.
  // Supports void(size_t count, const Entity* entities, PtrT... ptrs) or void(size_t count, PtrT... ptrs).
  template <typename Func>
  void ForEachChunk(Func&& func) const {
    auto&& f = std::forward<Func>(func);
    ForEachChunkImpl(f);
  }

  static constexpr size_t kDefaultSerialBelowEntities = 8192;
  static constexpr size_t kMaxParallelBatches = 64;

  // Process matching entities in parallel across chunks.
  // serialBelowEntities: threshold below which execution runs serially on the calling thread.
  template <typename Func>
  void ParallelForEach(Func&& func, const size_t serialBelowEntities = kDefaultSerialBelowEntities) const {
    auto&& f = std::forward<Func>(func);
    ParallelForEachImpl(f, serialBelowEntities);
  }

  // Process matching chunks in parallel batches, passing batchIdx in [0, numBatches) to func:
  // void(size_t batchIdx, size_t count, const Entity* entities, PtrT... ptrs) or
  // void(size_t batchIdx, size_t count, PtrT... ptrs).
  // Returns the number of batches executed (0 if empty, 1 if serial, <= kMaxParallelBatches).
  template <typename Func>
  size_t ParallelForEachChunkIndexed(Func&& func,
                                     const size_t serialBelowEntities = kDefaultSerialBelowEntities) const {
    auto&& f = std::forward<Func>(func);
    return DispatchChunkBatches(serialBelowEntities, [&](const size_t batchIdx, const size_t begin, const size_t end) {
      ProcessChunkArraysRange(chunk_work_scratch_, batchIdx, begin, end, f);
    });
  }

 private:
  template <typename Func>
  void ForEachImpl(Func& func) const {
    for (size_t a = 0; a < matching_archetypes_.size(); ++a) {
      auto* arch = matching_archetypes_[a];
      const auto& offsets = arch_component_offsets_[a];
      for (size_t c = 0; c < arch->chunks_.size(); ++c) {
        const size_t count = include_inactive_ ? arch->chunks_[c].GetEntityCount() : arch->chunks_[c].GetActiveCount();
        if (count == 0) continue;
        ProcessChunk(arch, offsets, c, count, func);
      }
    }
  }

  template <typename Func>
  void ForEachChunkImpl(Func& func) const {
    for (size_t a = 0; a < matching_archetypes_.size(); ++a) {
      auto* arch = matching_archetypes_[a];
      const auto& offsets = arch_component_offsets_[a];
      for (size_t c = 0; c < arch->chunks_.size(); ++c) {
        const size_t count = include_inactive_ ? arch->chunks_[c].GetEntityCount() : arch->chunks_[c].GetActiveCount();
        if (count == 0) continue;
        const auto arrays = ResolveChunkArrays(arch, offsets, c);
        if constexpr (std::is_invocable_v<Func&, size_t, const Entity*, Internal::resolve_pointer_t<TComponents>...>) {
          const Entity* entities = arch->chunks_[c].GetEntityArray();
          std::apply([&](auto*... ptrs) { func(count, entities, ptrs...); }, arrays);
        } else {
          std::apply([&](auto*... ptrs) { func(count, ptrs...); }, arrays);
        }
      }
    }
  }

  template <typename BatchFn>
  size_t DispatchChunkBatches(const size_t serialBelowEntities, const BatchFn& batchFn) const {
    const size_t totalEntities = CollectChunkWork(chunk_work_scratch_);
    const auto& work = chunk_work_scratch_;
    if (work.empty()) return 0;

    if (ThreadPool::IsForceSerial() || (serialBelowEntities > 0 && totalEntities < serialBelowEntities)) {
      PROFILE_COUNTER_ADD("ParallelForEach: SerialGated", 1);
      batchFn(static_cast<size_t>(0), static_cast<size_t>(0), work.size());
      return 1;
    }

    const size_t maxBatches =
        std::min({work.size(), ThreadPool::Instance().AvailableConcurrency(), kMaxParallelBatches});
    if (maxBatches <= 1) {
      batchFn(static_cast<size_t>(0), static_cast<size_t>(0), work.size());
      return 1;
    }

    std::array<BatchRange, kMaxParallelBatches> batches{};
    const size_t num_batches = BuildEntityWeightedBatches(work, totalEntities, maxBatches, batches);
    PROFILE_COUNTER_ADD("ParallelForEach: Batches", static_cast<long long>(num_batches));
    PROFILE_COUNTER_ADD("ParallelForEach: Chunks", static_cast<long long>(work.size()));
    if (num_batches <= 1) {
      batchFn(static_cast<size_t>(0), static_cast<size_t>(0), work.size());
      return 1;
    }

    // Dispatch batches to pool; caller runs the final batch inline.
    BatchBarrier barrier(num_batches - 1);
    struct DispatchContext {
      const std::array<BatchRange, kMaxParallelBatches>* batches;
      BatchBarrier* barrier;
      const BatchFn* batchFn;
    } ctx{&batches, &barrier, &batchFn};

    ThreadPool::Instance().SubmitBatch(num_batches - 1, [&ctx](const size_t t) {
      return [&ctx, t] {
        const auto [begin, end] = (*ctx.batches)[t];
        if (begin < end) {
          (*ctx.batchFn)(t, begin, end);
        }
        ctx.barrier->Signal();
      };
    });

    const auto [inline_begin, inline_end] = batches[num_batches - 1];
    std::exception_ptr inline_exception = nullptr;
    if (inline_begin < inline_end) {
      try {
        batchFn(num_batches - 1, inline_begin, inline_end);
      } catch (...) {
        inline_exception = std::current_exception();
      }
    }

    barrier.Wait();

    if (inline_exception) {
      std::rethrow_exception(inline_exception);
    }
    return num_batches;
  }

  template <typename Func>
  void ParallelForEachImpl(Func& func, const size_t serialBelowEntities) const {
    static_cast<void>(
        DispatchChunkBatches(serialBelowEntities, [&](const size_t /*batchIdx*/, const size_t begin, const size_t end) {
          ProcessChunks(chunk_work_scratch_, begin, end, func);
        }));
  }
  struct ChunkWork {
    Archetype* archetype;
    const std::array<size_t, sizeof...(TComponents)>* offsets;
    size_t chunkIdx;
    size_t entityCount;
  };

  struct BatchRange {
    size_t begin = 0;
    size_t end = 0;
  };

  // Synchronizes batch completion before unwinding stack.
  struct BatchBarrier {
    size_t remaining;
    std::mutex mutex;
    std::condition_variable cv;

    explicit BatchBarrier(size_t count) : remaining(count) {}

    void Signal() {
      const std::scoped_lock lk(mutex);
      if (--remaining == 0) {
        cv.notify_one();
      }
    }

    void Wait() {
      std::unique_lock<std::mutex> lk(mutex);
      cv.wait(lk, [this] { return remaining == 0; });
    }
  };
  using ArrayTuple = std::tuple<Internal::resolve_pointer_t<TComponents>...>;

  // Resolves typed component arrays for a single chunk using precomputed byte offsets.
  auto ResolveChunkArrays(const Archetype* arch, const std::array<size_t, sizeof...(TComponents)>& offsets,
                          const size_t chunkIdx) const {
    return [&]<std::size_t... Is>(std::index_sequence<Is...>) {
      return ArrayTuple{[&]() -> Internal::resolve_pointer_t<TComponents> {
        using Comp = std::tuple_element_t<Is, std::tuple<TComponents...>>;
        using RawT = Internal::unwrap_opt_t<Comp>;
        if constexpr (Internal::is_optional_v<Comp>) {
          if (offsets[Is] == Archetype::kInvalidComponentIndex) return nullptr;
        }
        return arch->template GetComponentArrayByOffset<RawT>(chunkIdx, offsets[Is]);
      }()...};
    }(std::index_sequence_for<TComponents...>{});
  }

  // Yields a component reference (required) or pointer (optional) at the given entity index.
  template <std::size_t I>
  static auto ResolveComponent(const ArrayTuple& arrays, size_t e)
      -> Internal::resolve_yield_t<std::tuple_element_t<I, std::tuple<TComponents...>>> {
    using Comp = std::tuple_element_t<I, std::tuple<TComponents...>>;
    auto* array = std::get<I>(arrays);
    if constexpr (Internal::is_optional_v<Comp>) {
      return array ? &array[e] : nullptr;
    } else {
      return array[e];
    }
  }

  template <typename Func, std::size_t... Is>
  static void InvokeChunkLoop(Archetype* arch, size_t chunkIdx, size_t count, const ArrayTuple& arrays, Func& func,
                              std::index_sequence<Is...>) {
    if constexpr (std::is_invocable_v<Func, Entity, Internal::resolve_yield_t<TComponents>...>) {
      const Entity* entities = arch->chunks_[chunkIdx].GetEntityArray();
      for (size_t e = 0; e < count; ++e) {
        func(entities[e], ResolveComponent<Is>(arrays, e)...);
      }
    } else if constexpr (std::is_invocable_v<Func, Internal::resolve_yield_t<TComponents>...>) {
      for (size_t e = 0; e < count; ++e) {
        func(ResolveComponent<Is>(arrays, e)...);
      }
    } else {
      static_assert(!std::is_same_v<Func, Func>,
                    "The function passed to ForEach does not match the required signatures. "
                    "Expected one of: void(Entity, T&..., U*...) or void(T&..., U*...).");
    }
  }

  // Resolves typed component arrays and iterates entities within a single chunk.
  template <typename Func>
  void ProcessChunk(Archetype* arch, const std::array<size_t, sizeof...(TComponents)>& offsets, size_t chunkIdx,
                    size_t count, Func& func) const {
    const auto arrays = ResolveChunkArrays(arch, offsets, chunkIdx);
    InvokeChunkLoop(arch, chunkIdx, count, arrays, func, std::index_sequence_for<TComponents...>{});
  }

  size_t CollectChunkWork(std::vector<ChunkWork>& work) const {
    work.clear();
    size_t totalEntities = 0;
    for (size_t a = 0; a < matching_archetypes_.size(); ++a) {
      auto* arch = matching_archetypes_[a];
      const auto& offsets = arch_component_offsets_[a];
      for (size_t c = 0; c < arch->chunks_.size(); ++c) {
        const size_t count = include_inactive_ ? arch->chunks_[c].GetEntityCount() : arch->chunks_[c].GetActiveCount();
        if (count > 0) {
          work.push_back({arch, &offsets, c, count});
          totalEntities += count;
        }
      }
    }
    return totalEntities;
  }

  static size_t BuildEntityWeightedBatches(const std::vector<ChunkWork>& work, const size_t totalEntities,
                                           const size_t maxBatches, std::array<BatchRange, kMaxParallelBatches>& out) {
    size_t chunkCursor = 0;
    size_t actualBatches = 0;
    size_t remainingEntities = totalEntities;
    for (size_t b = 0; b < maxBatches && chunkCursor < work.size(); ++b) {
      const size_t batchesLeft = maxBatches - b;
      const size_t targetEntities = (remainingEntities + batchesLeft - 1) / batchesLeft;
      const size_t begin = chunkCursor;
      size_t batchEntities = 0;
      while (chunkCursor < work.size() &&
             (chunkCursor == begin || (work.size() - chunkCursor >= batchesLeft &&
                                       batchEntities + work[chunkCursor].entityCount <= targetEntities))) {
        batchEntities += work[chunkCursor].entityCount;
        ++chunkCursor;
      }
      out[actualBatches++] = {begin, chunkCursor};
      remainingEntities = remainingEntities > batchEntities ? remainingEntities - batchEntities : 0;
    }
    if (chunkCursor < work.size() && actualBatches > 0) {
      out[actualBatches - 1].end = work.size();
    }
    return actualBatches;
  }

  template <typename Func>
  void ProcessChunks(const std::vector<ChunkWork>& work, size_t begin, size_t end, Func& func) const {
    for (size_t i = begin; i < end; ++i) {
      const auto& w = work[i];
      ProcessChunk(w.archetype, *w.offsets, w.chunkIdx, w.entityCount, func);
    }
  }

  template <typename Func>
  void ProcessChunkArraysRange(const std::vector<ChunkWork>& work, const size_t batchIdx, const size_t begin,
                               const size_t end, Func& func) const {
    for (size_t i = begin; i < end; ++i) {
      const auto& w = work[i];
      const auto arrays = ResolveChunkArrays(w.archetype, *w.offsets, w.chunkIdx);
      if constexpr (std::is_invocable_v<Func&, size_t, size_t, const Entity*,
                                        Internal::resolve_pointer_t<TComponents>...>) {
        const Entity* entities = w.archetype->chunks_[w.chunkIdx].GetEntityArray();
        std::apply([&](auto*... ptrs) { func(batchIdx, w.entityCount, entities, ptrs...); }, arrays);
      } else {
        std::apply([&](auto*... ptrs) { func(batchIdx, w.entityCount, ptrs...); }, arrays);
      }
    }
  }

  ArchetypeType type_;
  std::vector<Archetype*> matching_archetypes_;
  std::vector<std::array<size_t, sizeof...(TComponents)>> arch_component_offsets_;
  mutable std::vector<ChunkWork> chunk_work_scratch_;
  bool include_inactive_ = false;
};