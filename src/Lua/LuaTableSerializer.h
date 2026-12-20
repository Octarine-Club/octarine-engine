#pragma once

#include <cstddef>
#include <sol/sol.hpp>
#include <string>
#include <string_view>

// Serializes a Lua table to a loadable Lua literal (the body after `return `). Backs
// storage.write_table / project.write_table / storage.write_save; the safe inverse is
// Deserialize(), which parses pure canonical data without invoking the Lua VM.
//
// Supported: nested tables, strings, numbers (integer subtype preserved; non-finite values emit
// the env-free expressions 1/0, -1/0, 0/0), booleans. Keys may be numbers, strings, or booleans.
// Functions, userdata, threads, and cyclic tables are errors - the caller gets false + a message
// rather than a silently incomplete save.
//
// Output is deterministic (number keys ascending, then string keys lexicographic, then false,
// true) so emitted files diff cleanly under version control - project.write_table output is
// expected to be committed to game repos.
namespace lua_table_serializer {

struct DeserializeLimits {
  int maxDepth{64};
  std::size_t maxNodes{1'000'000};
  std::size_t maxBytes{32ULL * 1024ULL * 1024ULL};
};

// Appends the serialized form of `table` to `out`. Returns false on unsupported types, cycles,
// or nesting deeper than an internal sanity bound, with a human-readable reason in *error.
bool Serialize(const sol::table& table, std::string& out, std::string* error);

// Zero-VM pure-data recursive-descent parser for LuaTableSerializer's canonical grammar:
// optional `return` prefix, `{ ... }`, `[key] = val` (numbers, quoted strings with escapes,
// booleans, `1/0`, `-1/0`, `0/0`). Restores the Lua stack on failure.
bool Deserialize(const sol::state_view& lua, std::string_view text, sol::table& outTable, std::string* error,
                 DeserializeLimits limits = {});

}  // namespace lua_table_serializer
