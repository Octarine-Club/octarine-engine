#pragma once

#include <cstring>
#include <sol/sol.hpp>

namespace octarine::lua_util {

// Shipped-safe C message handler for lua_pcall and sol::protected_function that attaches
// a Lua stack traceback without exposing sol::lib::debug to user scripts.
inline int LuaTracebackHandler(lua_State* L) {
  const char* msg = lua_tostring(L, 1);
  if (msg == nullptr) {
    if (luaL_callmeta(L, 1, "__tostring") && lua_type(L, -1) == LUA_TSTRING) {
      msg = lua_tostring(L, -1);
    } else {
      msg = lua_pushfstring(L, "(error object is a %s value)", luaL_typename(L, 1));
    }
  }
  if (std::strstr(msg, "\nstack traceback:") != nullptr) {
    lua_pushstring(L, msg);
    return 1;
  }
  luaL_traceback(L, L, msg, 1);
  return 1;
}

}  // namespace octarine::lua_util
