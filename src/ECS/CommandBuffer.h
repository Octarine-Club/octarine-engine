#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

#include "ECS/Entity.h"
#include "ECS/Registry.h"
#include "General/Constants.h"

template <typename T>
struct Channel {
  std::vector<T> buffer;
  std::atomic<size_t> count{0};

  std::mutex overflow_mutex;
  std::vector<T> overflow_buffer;

  explicit Channel(const size_t capacity) { buffer.resize(capacity); }

  // Workers record concurrently into buffer slots using atomic index reservation.
  // Full memory synchronization of recorded payloads to the main thread is established
  // by the engine's external system completion barrier (BatchBarrier / thread join)
  // before Playback() runs.
  template <typename... Args>
  void Emplace(Args&&... args) {
    const size_t index = count.fetch_add(1, std::memory_order_relaxed);
    if (index < buffer.size()) {
      buffer[index] = T{std::forward<Args>(args)...};
      return;
    }
    const std::scoped_lock lock(overflow_mutex);
    overflow_buffer.emplace_back(std::forward<Args>(args)...);
  }

  void Clear() {
    const size_t current = count.load(std::memory_order_relaxed);
    const size_t inBuffer = std::min(current, buffer.size());
    if constexpr (!std::is_trivially_destructible_v<T>) {
      for (size_t i = 0; i < inBuffer; ++i) {
        buffer[i] = T{};
      }
    }
    if (current > buffer.size()) {
      const std::scoped_lock lock(overflow_mutex);
      overflow_buffer.clear();
    }
    count.store(0, std::memory_order_release);
  }
};

// Per-system, thread-safe deferred command buffer for state changes that must resolve
// on the main thread (e.g. entity destruction).
class CommandBuffer {
 public:
  enum class CommandType : std::uint8_t { Blam, Despawn };
  struct EntityCommand {
    CommandType type{};
    Entity entity{};
    uint64_t sequence{0};
  };
  using DeferredFn = std::function<void(Registry*)>;
  struct DeferredCommand {
    Entity entity{};
    uint64_t sequence{0};
    DeferredFn fn;
  };

  explicit CommandBuffer(size_t capacity = Constants::kSystemCommandBufferSize)
      : state_(std::make_unique<State>(capacity)) {}

  ~CommandBuffer() = default;
  CommandBuffer(CommandBuffer&&) noexcept = default;
  CommandBuffer& operator=(CommandBuffer&&) noexcept = default;
  CommandBuffer(const CommandBuffer&) = delete;
  CommandBuffer& operator=(const CommandBuffer&) = delete;

  void EmplaceBlam(Entity entity) const {
    const uint64_t seq = state_->next_sequence.fetch_add(1, std::memory_order_relaxed);
    state_->commands.Emplace(EntityCommand{CommandType::Blam, entity, seq});
  }

  void EmplaceDespawn(Entity entity) const {
    const uint64_t seq = state_->next_sequence.fetch_add(1, std::memory_order_relaxed);
    state_->commands.Emplace(EntityCommand{CommandType::Despawn, entity, seq});
  }

  template <typename T>
  void AddComponent(Entity entity, T component) const {
    const uint64_t seq = state_->next_sequence.fetch_add(1, std::memory_order_relaxed);
    state_->deferred.Emplace(DeferredCommand{entity, seq, [entity, c = std::move(component)](Registry* r) mutable {
                                               if (r->IsAlive(entity)) {
                                                 r->AddComponent(entity, std::move(c));
                                               }
                                             }});
  }

  template <typename T>
  void RemoveComponent(Entity entity) const {
    const uint64_t seq = state_->next_sequence.fetch_add(1, std::memory_order_relaxed);
    state_->deferred.Emplace(DeferredCommand{entity, seq, [entity](Registry* r) {
                                               if (r->IsAlive(entity)) {
                                                 r->RemoveComponent<T>(entity);
                                               }
                                             }});
  }

  template <typename T>
  void AddTag(Entity entity) const {
    const uint64_t seq = state_->next_sequence.fetch_add(1, std::memory_order_relaxed);
    state_->deferred.Emplace(DeferredCommand{entity, seq, [entity](Registry* r) {
                                               if (r->IsAlive(entity)) {
                                                 r->AddTag<T>(entity);
                                               }
                                             }});
  }

  template <typename T>
  void RemoveTag(Entity entity) const {
    const uint64_t seq = state_->next_sequence.fetch_add(1, std::memory_order_relaxed);
    state_->deferred.Emplace(DeferredCommand{entity, seq, [entity](Registry* r) {
                                               if (r->IsAlive(entity)) {
                                                 r->RemoveTag<T>(entity);
                                               }
                                             }});
  }

  void Playback(Registry* registry) const;

  void Clear() const {
    state_->commands.Clear();
    state_->deferred.Clear();
    state_->next_sequence.store(0, std::memory_order_relaxed);
  }

 private:
  struct State {
    Channel<EntityCommand> commands;
    Channel<DeferredCommand> deferred;
    std::atomic<uint64_t> next_sequence{0};
    std::vector<EntityCommand> commands_scratch;
    std::vector<DeferredCommand> deferred_scratch;
    explicit State(const size_t capacity) : commands(capacity), deferred(capacity) {}
  };

  std::unique_ptr<State> state_;
};
