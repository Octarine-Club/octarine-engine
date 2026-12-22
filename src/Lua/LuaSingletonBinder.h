#pragma once

#include <initializer_list>
#include <sol/sol.hpp>
#include <string_view>
#include <type_traits>
#include <utility>

#include "ECS/Registry.h"
#include "Lua/LuaBindingContext.h"
#include "Lua/LuaSchemaRegistry.h"

namespace octarine::lua_schema {

namespace detail {

template <typename... Ts>
struct TypeList {};

template <typename MemFn>
struct SingletonMethodTraits;

template <typename Ret, typename Sys, typename... Args>
struct SingletonMethodTraits<Ret (Sys::*)(Args...)> {
  using SystemType = Sys;
  using ReturnType = Ret;
  using ArgList = TypeList<Args...>;
};

template <typename Ret, typename Sys, typename... Args>
struct SingletonMethodTraits<Ret (Sys::*)(Args...) const> {
  using SystemType = Sys;
  using ReturnType = Ret;
  using ArgList = TypeList<Args...>;
};

template <typename Ret, typename Sys, typename... Args>
struct SingletonMethodTraits<Ret (Sys::*)(Args...) noexcept> {
  using SystemType = Sys;
  using ReturnType = Ret;
  using ArgList = TypeList<Args...>;
};

template <typename Ret, typename Sys, typename... Args>
struct SingletonMethodTraits<Ret (Sys::*)(Args...) const noexcept> {
  using SystemType = Sys;
  using ReturnType = Ret;
  using ArgList = TypeList<Args...>;
};

template <typename CallOp>
struct CustomSingletonTraits;

template <typename FnObj, typename Ret, typename SysParam, typename... Args>
struct CustomSingletonTraits<Ret (FnObj::*)(SysParam, Args...) const> {
  using SystemParam = SysParam;
  using ReturnType = Ret;
  using ArgList = TypeList<Args...>;
};

template <typename FnObj, typename Ret, typename SysParam, typename... Args>
struct CustomSingletonTraits<Ret (FnObj::*)(SysParam, Args...)> {
  using SystemParam = SysParam;
  using ReturnType = Ret;
  using ArgList = TypeList<Args...>;
};

template <typename FnObj, typename Ret, typename SysParam, typename... Args>
struct CustomSingletonTraits<Ret (FnObj::*)(SysParam, Args...) const noexcept> {
  using SystemParam = SysParam;
  using ReturnType = Ret;
  using ArgList = TypeList<Args...>;
};

template <typename FnObj, typename Ret, typename SysParam, typename... Args>
struct CustomSingletonTraits<Ret (FnObj::*)(SysParam, Args...) noexcept> {
  using SystemParam = SysParam;
  using ReturnType = Ret;
  using ArgList = TypeList<Args...>;
};

template <typename Sys>
Sys* TryGetSingleton(LuaBindingContext* ctx) noexcept {
  auto* registry = ctx != nullptr ? ctx->GetRegistry() : nullptr;
  return registry != nullptr ? registry->TryGet<Sys>() : nullptr;
}

// Named functor templates (instead of lambdas inside member templates) so sol2's
// __PRETTY_FUNCTION__-based user_gc_metatable key includes the full <Sys, Ret, ...>
// specialization and never collides across different return or callable types on Clang.
template <typename Sys, typename MemFn, typename... Args>
struct VoidMethodInvoker {
  LuaBindingContext* ctx;
  MemFn fn;

  void operator()(Args... args) const {
    if (auto* sys = TryGetSingleton<Sys>(ctx)) {
      (sys->*fn)(std::forward<Args>(args)...);
    }
  }
};

template <typename Sys, typename Ret, typename MemFn, typename... Args>
struct RetMethodInvoker {
  LuaBindingContext* ctx;
  MemFn fn;
  Ret fallback;

  Ret operator()(Args... args) const {
    if (auto* sys = TryGetSingleton<Sys>(ctx)) {
      return (sys->*fn)(std::forward<Args>(args)...);
    }
    return fallback;
  }
};

template <typename Sys, typename Fn, typename... Args>
struct VoidCustomInvoker {
  LuaBindingContext* ctx;
  Fn callable;

  void operator()(Args... args) {
    if (auto* sys = TryGetSingleton<Sys>(ctx)) {
      callable(*sys, std::forward<Args>(args)...);
    }
  }
};

template <typename Sys, typename Ret, typename Fn, typename... Args>
struct RetCustomInvoker {
  LuaBindingContext* ctx;
  Fn callable;
  Ret fallback;

  Ret operator()(Args... args) {
    if (auto* sys = TryGetSingleton<Sys>(ctx)) {
      return callable(*sys, std::forward<Args>(args)...);
    }
    return fallback;
  }
};

}  // namespace detail

// Fluent helper for binding methods of a Registry-owned singleton system to a Lua namespace table.
// Performs a single Registry::TryGet<Sys>() per call and automatically registers compile-time
// parameter/return schemas with LuaSchemaRegistry for types/octarine_api.lua generation.
template <typename Sys>
class LuaSingletonBinder {
 public:
  LuaSingletonBinder(sol::table& table, std::string_view tablePrefix, LuaBindingContext& ctx)
      : table_(table), prefix_(tablePrefix), ctx_(ctx) {}

  template <typename MemFn>
  LuaSingletonBinder& Method(std::string_view name, MemFn fn, std::initializer_list<std::string_view> paramNames = {},
                             std::string_view returnTypeOverride = {}) {
    using Traits = detail::SingletonMethodTraits<MemFn>;
    static_assert(std::is_same_v<typename Traits::SystemType, Sys>,
                  "LuaSingletonBinder::Method member pointer must belong to Sys");
    static_assert(std::is_void_v<typename Traits::ReturnType>,
                  "Non-void LuaSingletonBinder::Method requires an explicit defaultVal argument");
    BindVoidMethodImpl(name, fn, paramNames, returnTypeOverride, typename Traits::ArgList{});
    return *this;
  }

  template <typename MemFn, typename DefaultRet>
  LuaSingletonBinder& Method(std::string_view name, MemFn fn, DefaultRet defaultVal,
                             std::initializer_list<std::string_view> paramNames = {},
                             std::string_view returnTypeOverride = {}) {
    using Traits = detail::SingletonMethodTraits<MemFn>;
    using Ret = typename Traits::ReturnType;
    static_assert(std::is_same_v<typename Traits::SystemType, Sys>,
                  "LuaSingletonBinder::Method member pointer must belong to Sys");
    static_assert(!std::is_void_v<Ret>, "Void LuaSingletonBinder::Method does not take a defaultVal");
    BindRetMethodImpl<Ret>(name, fn, static_cast<Ret>(std::move(defaultVal)), paramNames, returnTypeOverride,
                           typename Traits::ArgList{});
    return *this;
  }

  template <typename Fn>
  LuaSingletonBinder& Custom(std::string_view name, Fn&& fn, std::initializer_list<std::string_view> paramNames = {},
                             std::string_view returnTypeOverride = {}) {
    using FnDecayed = std::decay_t<Fn>;
    using Traits = detail::CustomSingletonTraits<decltype(&FnDecayed::operator())>;
    using Ret = typename Traits::ReturnType;
    static_assert(std::is_same_v<std::remove_cvref_t<typename Traits::SystemParam>, Sys>,
                  "LuaSingletonBinder::Custom first parameter must accept Sys");
    if constexpr (std::is_void_v<Ret>) {
      BindVoidCustomImpl<FnDecayed>(name, std::forward<Fn>(fn), paramNames, returnTypeOverride,
                                    typename Traits::ArgList{});
    } else {
      BindRetCustomImpl<Ret, FnDecayed>(name, std::forward<Fn>(fn), Ret{}, paramNames, returnTypeOverride,
                                        typename Traits::ArgList{});
    }
    return *this;
  }

  template <typename DefaultRet, typename Fn>
  LuaSingletonBinder& CustomOr(std::string_view name, DefaultRet defaultVal, Fn&& fn,
                               std::initializer_list<std::string_view> paramNames = {},
                               std::string_view returnTypeOverride = {}) {
    using FnDecayed = std::decay_t<Fn>;
    using Traits = detail::CustomSingletonTraits<decltype(&FnDecayed::operator())>;
    using Ret = typename Traits::ReturnType;
    static_assert(std::is_same_v<std::remove_cvref_t<typename Traits::SystemParam>, Sys>,
                  "LuaSingletonBinder::CustomOr first parameter must accept Sys");
    static_assert(!std::is_void_v<Ret>, "CustomOr requires a non-void return type");
    BindRetCustomImpl<Ret, FnDecayed>(name, std::forward<Fn>(fn), static_cast<Ret>(std::move(defaultVal)), paramNames,
                                      returnTypeOverride, typename Traits::ArgList{});
    return *this;
  }

  template <typename Fn>
  LuaSingletonBinder& Raw(std::string_view name, Fn&& fn, std::initializer_list<std::string_view> paramNames = {},
                          std::string_view returnTypeOverride = {}) {
    LuaSchemaRegistry::SetFunction(table_, prefix_, name, std::forward<Fn>(fn), paramNames, returnTypeOverride);
    return *this;
  }

 private:
  template <typename MemFn, typename... Args>
  void BindVoidMethodImpl(std::string_view name, MemFn fn, std::initializer_list<std::string_view> paramNames,
                          std::string_view returnTypeOverride, detail::TypeList<Args...>) {
    LuaSchemaRegistry::SetFunction(table_, prefix_, name, detail::VoidMethodInvoker<Sys, MemFn, Args...>{&ctx_, fn},
                                   paramNames, returnTypeOverride);
  }

  template <typename Ret, typename MemFn, typename... Args>
  void BindRetMethodImpl(std::string_view name, MemFn fn, Ret defaultVal,
                         std::initializer_list<std::string_view> paramNames, std::string_view returnTypeOverride,
                         detail::TypeList<Args...>) {
    LuaSchemaRegistry::SetFunction(table_, prefix_, name,
                                   detail::RetMethodInvoker<Sys, Ret, MemFn, Args...>{&ctx_, fn, std::move(defaultVal)},
                                   paramNames, returnTypeOverride);
  }

  template <typename FnDecayed, typename Fn, typename... Args>
  void BindVoidCustomImpl(std::string_view name, Fn&& fn, std::initializer_list<std::string_view> paramNames,
                          std::string_view returnTypeOverride, detail::TypeList<Args...>) {
    LuaSchemaRegistry::SetFunction(table_, prefix_, name,
                                   detail::VoidCustomInvoker<Sys, FnDecayed, Args...>{&ctx_, std::forward<Fn>(fn)},
                                   paramNames, returnTypeOverride);
  }

  template <typename Ret, typename FnDecayed, typename Fn, typename... Args>
  void BindRetCustomImpl(std::string_view name, Fn&& fn, Ret defaultVal,
                         std::initializer_list<std::string_view> paramNames, std::string_view returnTypeOverride,
                         detail::TypeList<Args...>) {
    LuaSchemaRegistry::SetFunction(
        table_, prefix_, name,
        detail::RetCustomInvoker<Sys, Ret, FnDecayed, Args...>{&ctx_, std::forward<Fn>(fn), std::move(defaultVal)},
        paramNames, returnTypeOverride);
  }

  sol::table& table_;
  std::string_view prefix_;
  LuaBindingContext& ctx_;
};

template <typename Sys>
LuaSingletonBinder<Sys> BindSingleton(sol::table& table, std::string_view tablePrefix, LuaBindingContext& ctx) {
  return LuaSingletonBinder<Sys>(table, tablePrefix, ctx);
}

}  // namespace octarine::lua_schema
