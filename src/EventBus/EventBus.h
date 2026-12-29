#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <functional>  // Required for std::function
#include <list>
#include <map>
#include <memory>  // Required for std::shared_ptr / std::weak_ptr / std::unique_ptr
#include <typeindex>
#include <utility>

#include "Event.h"  // Assuming Event is a base class or relevant type
#include "General/Logger.h"

// Type-erased event callback interface with unique subscription ID.
class IEventCallback {
  virtual void CallEvent(Event& e) = 0;

 public:
  explicit IEventCallback(std::uint64_t id) : id_(id) {}

  IEventCallback(const IEventCallback&) = delete;
  IEventCallback& operator=(const IEventCallback&) = delete;

  IEventCallback(IEventCallback&&) = delete;
  IEventCallback& operator=(IEventCallback&&) = delete;

  virtual ~IEventCallback() = default;

  void Execute(Event& e) { CallEvent(e); }

  [[nodiscard]] std::uint64_t Id() const noexcept { return id_; }
  void MarkRemoved() noexcept { removed_ = true; }
  [[nodiscard]] bool IsRemoved() const noexcept { return removed_; }

 private:
  std::uint64_t id_;
  bool removed_ = false;
};

template <typename TOwner, typename TEvent>
class EventCallback final : public IEventCallback {
  std::function<void(Event&)> invoker_;

 public:
  EventCallback(std::uint64_t id, TOwner* ownerInstance, void (TOwner::*callbackFunction)(TEvent&))
      : IEventCallback(id), invoker_([ownerInstance, callbackFunction](Event& e) {
          std::invoke(callbackFunction, ownerInstance, static_cast<TEvent&>(e));
        }) {}

  // Constructor for const TEvent&
  EventCallback(std::uint64_t id, TOwner* ownerInstance, void (TOwner::*callbackFunction)(const TEvent&))
      : IEventCallback(id), invoker_([ownerInstance, callbackFunction](Event& e) {
          std::invoke(callbackFunction, ownerInstance, static_cast<const TEvent&>(e));
        }) {}

  EventCallback(const EventCallback&) = delete;
  EventCallback& operator=(const EventCallback&) = delete;

  EventCallback(EventCallback&&) = delete;
  EventCallback& operator=(EventCallback&&) = delete;

  ~EventCallback() override = default;

 private:
  void CallEvent(Event& e) override {
    if (invoker_) {
      invoker_(e);
    }
  }
};

using HandlerList = std::list<std::unique_ptr<IEventCallback>>;

class EventBus {
  // Dispatch table shared with SubscriptionHandles to safely decouple lifetimes.
  struct Dispatcher {
    std::map<std::type_index, HandlerList> subscribers;
    std::size_t dispatchDepth = 0;
    bool needsCompact = false;
    bool destroyed = false;

    void Remove(const std::type_index& eventTypeId, std::uint64_t id) noexcept {
      const auto it = subscribers.find(eventTypeId);
      if (it == subscribers.end()) return;
      if (dispatchDepth == 0) {
        it->second.remove_if([id](const std::unique_ptr<IEventCallback>& cb) noexcept { return cb && cb->Id() == id; });
        return;
      }
      for (auto& cb : it->second) {
        if (cb && !cb->IsRemoved() && cb->Id() == id) {
          // Mark removed in-place until active EmitEvent frames unwind so neither the list node
          // nor an in-flight callback's std::function is freed while on the call stack, without
          // allocating inside noexcept Reset() / ~SubscriptionHandle().
          cb->MarkRemoved();
          needsCompact = true;
          break;
        }
      }
    }

    void FinishDispatch() noexcept {
      if (dispatchDepth > 0) {
        --dispatchDepth;
      }
      if (dispatchDepth == 0) {
        if (destroyed) {
          subscribers.clear();
          needsCompact = false;
        } else if (needsCompact) {
          for (auto& [_, list] : subscribers) {
            list.remove_if(
                [](const std::unique_ptr<IEventCallback>& cb) noexcept { return cb == nullptr || cb->IsRemoved(); });
          }
          needsCompact = false;
        }
      }
    }
  };

  struct DispatchGuard {
    std::shared_ptr<Dispatcher> dispatcher;
    explicit DispatchGuard(std::shared_ptr<Dispatcher> d) : dispatcher(std::move(d)) { ++dispatcher->dispatchDepth; }
    ~DispatchGuard() { dispatcher->FinishDispatch(); }
    DispatchGuard(const DispatchGuard&) = delete;
    DispatchGuard& operator=(const DispatchGuard&) = delete;
    DispatchGuard(DispatchGuard&&) = delete;
    DispatchGuard& operator=(DispatchGuard&&) = delete;
  };

  std::shared_ptr<Dispatcher> dispatcher_ = std::make_shared<Dispatcher>();
  std::uint64_t next_id_ = 1;

 public:
  // RAII handle that unsubscribes on destruction. Safe to outlive EventBus.
  class [[nodiscard]] SubscriptionHandle {
   public:
    SubscriptionHandle() = default;

    SubscriptionHandle(std::weak_ptr<Dispatcher> dispatcher, std::type_index eventTypeId, std::uint64_t id)
        : dispatcher_(std::move(dispatcher)), event_type_id_(eventTypeId), id_(id) {}

    SubscriptionHandle(const SubscriptionHandle&) = delete;
    SubscriptionHandle& operator=(const SubscriptionHandle&) = delete;

    SubscriptionHandle(SubscriptionHandle&& other) noexcept
        : dispatcher_(std::move(other.dispatcher_)), event_type_id_(other.event_type_id_), id_(other.id_) {
      other.dispatcher_.reset();
    }

    SubscriptionHandle& operator=(SubscriptionHandle&& other) noexcept {
      if (this != &other) {
        Reset();
        dispatcher_ = std::move(other.dispatcher_);
        event_type_id_ = other.event_type_id_;
        id_ = other.id_;
        other.dispatcher_.reset();
      }
      return *this;
    }

    ~SubscriptionHandle() { Reset(); }

    void Reset() noexcept {
      if (const auto dispatcher = dispatcher_.lock()) {
        dispatcher->Remove(event_type_id_, id_);
      }
      dispatcher_.reset();
    }

    [[nodiscard]] bool Active() const {
      const auto dispatcher = dispatcher_.lock();
      return dispatcher != nullptr && !dispatcher->destroyed;
    }

   private:
    std::weak_ptr<Dispatcher> dispatcher_;
    std::type_index event_type_id_ = typeid(void);
    std::uint64_t id_ = 0;
  };

  EventBus() { Logger::Info("Event bus created"); }

  EventBus(const EventBus&) = delete;
  EventBus& operator=(const EventBus&) = delete;

  EventBus(EventBus&&) = delete;
  EventBus& operator=(EventBus&&) = delete;

  ~EventBus() {
    if (dispatcher_) {
      dispatcher_->destroyed = true;
      if (dispatcher_->dispatchDepth == 0) {
        dispatcher_->subscribers.clear();
      }
    }
    try {
      Logger::Info("Event bus destructed");
    } catch (const std::exception& e) {
      std::fprintf(stderr, "EventBus::~EventBus: failed to log destruction: %s\n", e.what());
    } catch (...) {
      std::fputs("EventBus::~EventBus: failed to log destruction\n", stderr);
    }
  }

  template <typename TOwner, typename TEvent>
  [[nodiscard]] SubscriptionHandle SubscribeEvent(TOwner* ownerInstance, void (TOwner::*callbackFunction)(TEvent&)) {
    const std::type_index eventTypeId = typeid(TEvent);
    const std::uint64_t id = next_id_++;
    dispatcher_->subscribers[eventTypeId].push_back(
        std::make_unique<EventCallback<TOwner, TEvent>>(id, ownerInstance, callbackFunction));
    return {dispatcher_, eventTypeId, id};
  }

  template <typename TOwner, typename TEvent>
  [[nodiscard]] SubscriptionHandle SubscribeEvent(TOwner* ownerInstance,
                                                  void (TOwner::*callbackFunction)(const TEvent&)) {
    const std::type_index eventTypeId = typeid(TEvent);
    const std::uint64_t id = next_id_++;
    dispatcher_->subscribers[eventTypeId].push_back(
        std::make_unique<EventCallback<TOwner, TEvent>>(id, ownerInstance, callbackFunction));
    return {dispatcher_, eventTypeId, id};
  }

  template <typename TEvent, typename... TArgs>
  void EmitEvent(TArgs&&... args) {
    // Hold a strong reference to Dispatcher across the entire emit so destroying EventBus
    // inside a listener cannot free the subscriber table mid-iteration.
    const std::shared_ptr<Dispatcher> dispatcher = dispatcher_;
    if (!dispatcher || dispatcher->destroyed) {
      return;
    }
    const std::type_index eventTypeId = typeid(TEvent);
    const auto it = dispatcher->subscribers.find(eventTypeId);
    if (it != dispatcher->subscribers.end()) {
      TEvent event(std::forward<TArgs>(args)...);
      DispatchGuard guard(dispatcher);
      // Snapshot current list size: push_back during dispatch appends after initialCount,
      // and Remove() tombstones entries without erasing list nodes while dispatchDepth > 0.
      const std::size_t initialCount = it->second.size();
      auto nodeIt = it->second.begin();
      for (std::size_t i = 0; i < initialCount && nodeIt != it->second.end(); ++i, ++nodeIt) {
        if (dispatcher->destroyed) {
          break;
        }
        if (IEventCallback* cb = nodeIt->get(); cb != nullptr && !cb->IsRemoved()) {
          cb->Execute(event);
        }
      }
    }
  }
};
