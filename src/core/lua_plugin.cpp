#include "core/lua_plugin.hpp"
#include "core/json_util.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
#include <lualib.h>
}

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <exception>
#include <mutex>
#include <regex>

namespace {

constexpr int MAX_JSON_DEPTH = 32;
constexpr std::size_t MAX_LUA_ERR_BUF = 512;

struct LuaStateDeleter {
  void operator()(lua_State* state) const noexcept {
    if (state) lua_close(state);
  }
};

using LuaStatePtr = std::unique_ptr<lua_State, LuaStateDeleter>;

class LuaStackGuard {
 public:
  explicit LuaStackGuard(lua_State* state) noexcept : state_(state), top_(lua_gettop(state)) {}
  ~LuaStackGuard() noexcept {
    if (state_) lua_settop(state_, top_);
  }

  LuaStackGuard(const LuaStackGuard&) = delete;
  LuaStackGuard& operator=(const LuaStackGuard&) = delete;
  LuaStackGuard(LuaStackGuard&&) = delete;
  LuaStackGuard& operator=(LuaStackGuard&&) = delete;

 private:
  lua_State* state_ = nullptr;
  int top_ = 0;
};

struct LuaToolEntry {
  ToolDefinition definition;
  int handler_ref = LUA_NOREF;
};

struct LuaHookEntry {
  std::string event;
  std::string matcher;
  int handler_ref = LUA_NOREF;
};

struct LuaCommandEntry {
  std::string name;
  std::string description;
  int handler_ref = LUA_NOREF;
};

}  // namespace

struct LuaPluginRuntime {
  std::mutex mutex;
  LuaStatePtr state;
  std::string plugin_name;
  std::string plugin_root;
  std::vector<LuaToolEntry> tools;
  std::vector<LuaHookEntry> hooks;
  std::vector<LuaCommandEntry> commands;
  std::vector<std::string> logs;
  std::string last_error;
};

namespace {

void copy_err(char* dst, std::size_t cap, std::string_view msg) noexcept {
  if (!dst || cap == 0) return;
  const std::size_t n = std::min(cap - 1, msg.size());
  if (n > 0) std::memcpy(dst, msg.data(), n);
  dst[n] = '\0';
}

std::string normalize_command_name(std::string_view raw) {
  const std::string trimmed = trim_str(raw);
  if (trimmed.empty()) return "";
  return trimmed.starts_with('/') ? trimmed : ("/" + trimmed);
}

bool hook_matcher_matches(const std::string& matcher, const nlohmann::json& payload) {
  if (matcher.empty() || matcher == "*") return true;
  const std::string target = payload.value("toolName", "");
  if (target.empty()) return true;
  try {
    return std::regex_search(target, std::regex(matcher));
  } catch (const std::regex_error&) {
    return target.contains(matcher);
  }
}

void push_json_to_lua(lua_State* state, const nlohmann::json& val, int depth = 0) {
  if (depth > MAX_JSON_DEPTH || val.is_null()) {
    lua_pushnil(state);
    return;
  }
  if (val.is_boolean()) {
    lua_pushboolean(state, val.get<bool>() ? 1 : 0);
    return;
  }
  if (val.is_number_integer()) {
    lua_pushinteger(state, static_cast<lua_Integer>(val.get<std::int64_t>()));
    return;
  }
  if (val.is_number_unsigned()) {
    lua_pushinteger(state, static_cast<lua_Integer>(val.get<std::uint64_t>()));
    return;
  }
  if (val.is_number_float()) {
    lua_pushnumber(state, static_cast<lua_Number>(val.get<double>()));
    return;
  }
  if (val.is_string()) {
    const auto& s = val.get_ref<const std::string&>();
    lua_pushlstring(state, s.data(), s.size());
    return;
  }
  if (val.is_array()) {
    lua_createtable(state, static_cast<int>(val.size()), 0);
    lua_Integer idx = 1;
    for (const auto& elem : val) {
      push_json_to_lua(state, elem, depth + 1);
      lua_rawseti(state, -2, idx++);
    }
    return;
  }
  if (val.is_object()) {
    lua_createtable(state, 0, static_cast<int>(val.size()));
    for (const auto& [k, v] : val.items()) {
      lua_pushlstring(state, k.data(), k.size());
      push_json_to_lua(state, v, depth + 1);
      lua_rawset(state, -3);
    }
    return;
  }
  lua_pushnil(state);
}

nlohmann::json lua_to_json(lua_State* state, int index, int depth = 0) {
  if (depth > MAX_JSON_DEPTH) return nullptr;
  const int abs_idx = lua_absindex(state, index);
  switch (lua_type(state, abs_idx)) {
    case LUA_TNIL:
    case LUA_TNONE: return nullptr;
    case LUA_TBOOLEAN: return lua_toboolean(state, abs_idx) != 0;
    case LUA_TNUMBER:
      if (lua_isinteger(state, abs_idx)) {
        return static_cast<std::int64_t>(lua_tointeger(state, abs_idx));
      } else {
        const double num = static_cast<double>(lua_tonumber(state, abs_idx));
        if (!std::isfinite(num)) return nullptr;
        return num;
      }
    case LUA_TSTRING: {
      std::size_t len = 0;
      const char* s = lua_tolstring(state, abs_idx, &len);
      return std::string(s ? s : "", len);
    }
    case LUA_TTABLE: {
      bool is_array = true;
      lua_Integer max_idx = 0;
      std::size_t count = 0;

      lua_pushnil(state);
      while (lua_next(state, abs_idx) != 0) {
        if (lua_isinteger(state, -2)) {
          const lua_Integer k = lua_tointeger(state, -2);
          if (k >= 1) {
            max_idx = std::max(max_idx, k);
          } else {
            is_array = false;
          }
        } else {
          is_array = false;
        }
        ++count;
        lua_pop(state, 1);
      }

      if (count == 0) return nlohmann::json::object();

      if (is_array && static_cast<std::size_t>(max_idx) == count) {
        nlohmann::json arr = nlohmann::json::array();
        for (lua_Integer i = 1; i <= max_idx; ++i) {
          lua_rawgeti(state, abs_idx, i);
          arr.push_back(lua_to_json(state, -1, depth + 1));
          lua_pop(state, 1);
        }
        return arr;
      }

      nlohmann::json obj = nlohmann::json::object();
      lua_pushnil(state);
      while (lua_next(state, abs_idx) != 0) {
        std::string key;
        if (lua_type(state, -2) == LUA_TSTRING) {
          std::size_t klen = 0;
          const char* ks = lua_tolstring(state, -2, &klen);
          key.assign(ks ? ks : "", klen);
        } else if (lua_isinteger(state, -2)) {
          key = std::to_string(lua_tointeger(state, -2));
        } else if (lua_type(state, -2) == LUA_TNUMBER) {
          key = std::to_string(lua_tonumber(state, -2));
        }
        if (!key.empty()) {
          obj[std::move(key)] = lua_to_json(state, -1, depth + 1);
        }
        lua_pop(state, 1);
      }
      return obj;
    }
    default: return nullptr;
  }
}

std::string get_lua_string_field(lua_State* state, int table_idx, const char* field) {
  const LuaStackGuard guard(state);
  lua_getfield(state, table_idx, field);
  if (lua_type(state, -1) != LUA_TSTRING) return "";
  std::size_t len = 0;
  const char* s = lua_tolstring(state, -1, &len);
  return std::string(s ? s : "", len);
}

std::string lua_value_to_string(lua_State* state, int idx) {
  std::size_t len = 0;
  const char* s = luaL_tolstring(state, idx, &len);
  std::string out(s ? s : "", len);
  lua_pop(state, 1);
  return out;
}

std::string pop_lua_error(lua_State* state) {
  std::size_t len = 0;
  const char* s = lua_tolstring(state, -1, &len);
  std::string msg(s ? s : "Lua error", s ? len : 9);
  lua_pop(state, 1);
  return msg;
}

LuaPluginRuntime* get_runtime_upvalue(lua_State* state) {
  return static_cast<LuaPluginRuntime*>(lua_touserdata(state, lua_upvalueindex(1)));
}

bool do_register_tool(lua_State* state, LuaPluginRuntime* rt, char* err_buf, std::size_t err_cap) {
  if (!lua_istable(state, 1)) {
    copy_err(err_buf, err_cap, "register_tool expects a table argument");
    return false;
  }
  const std::string name = trim_str(get_lua_string_field(state, 1, "name"));
  if (name.empty()) {
    copy_err(err_buf, err_cap, "register_tool requires a non-empty 'name' field");
    return false;
  }
  const std::string desc = get_lua_string_field(state, 1, "description");

  nlohmann::json params = {{"type", "object"}, {"properties", nlohmann::json::object()}};
  lua_getfield(state, 1, "parameters");
  if (lua_istable(state, -1)) {
    nlohmann::json parsed = lua_to_json(state, -1);
    if (parsed.is_object()) params = std::move(parsed);
  }
  lua_pop(state, 1);

  lua_getfield(state, 1, "execute");
  if (!lua_isfunction(state, -1)) {
    lua_pop(state, 1);
    copy_err(err_buf, err_cap, "register_tool requires an 'execute' function");
    return false;
  }
  const int ref = luaL_ref(state, LUA_REGISTRYINDEX);

  for (auto& existing : rt->tools) {
    if (existing.definition.name == name) {
      luaL_unref(state, LUA_REGISTRYINDEX, existing.handler_ref);
      existing.definition.description = desc;
      existing.definition.parameters = std::move(params);
      existing.handler_ref = ref;
      return true;
    }
  }
  rt->tools.push_back(LuaToolEntry{
      .definition = ToolDefinition{.name = name, .description = desc, .parameters = std::move(params)},
      .handler_ref = ref,
  });
  return true;
}

int l_register_tool(lua_State* state) {
  char err_buf[MAX_LUA_ERR_BUF]{};
  bool ok = false;
  try {
    auto* rt = get_runtime_upvalue(state);
    if (!rt) {
      copy_err(err_buf, sizeof(err_buf), "missing plugin runtime");
    } else {
      ok = do_register_tool(state, rt, err_buf, sizeof(err_buf));
    }
  } catch (const std::exception& e) {
    copy_err(err_buf, sizeof(err_buf), e.what());
  }
  if (!ok) {
    lua_pushstring(state, err_buf);
    return lua_error(state);
  }
  return 0;
}

bool do_register_hook(lua_State* state, LuaPluginRuntime* rt, char* err_buf, std::size_t err_cap) {
  if (lua_type(state, 1) != LUA_TSTRING || !lua_isfunction(state, 2)) {
    copy_err(err_buf, err_cap, "on(event, handler, opts?) expects a string event and function handler");
    return false;
  }
  std::size_t ev_len = 0;
  const char* ev_s = lua_tolstring(state, 1, &ev_len);
  const std::string event = trim_str(std::string_view(ev_s ? ev_s : "", ev_len));
  if (event.empty()) {
    copy_err(err_buf, err_cap, "on(event, handler) requires a non-empty event name");
    return false;
  }
  std::string matcher;
  if (lua_istable(state, 3)) {
    matcher = get_lua_string_field(state, 3, "matcher");
  }
  lua_pushvalue(state, 2);
  const int ref = luaL_ref(state, LUA_REGISTRYINDEX);
  rt->hooks.push_back(LuaHookEntry{.event = event, .matcher = std::move(matcher), .handler_ref = ref});
  return true;
}

int l_register_hook(lua_State* state) {
  char err_buf[MAX_LUA_ERR_BUF]{};
  bool ok = false;
  try {
    auto* rt = get_runtime_upvalue(state);
    if (!rt) {
      copy_err(err_buf, sizeof(err_buf), "missing plugin runtime");
    } else {
      ok = do_register_hook(state, rt, err_buf, sizeof(err_buf));
    }
  } catch (const std::exception& e) {
    copy_err(err_buf, sizeof(err_buf), e.what());
  }
  if (!ok) {
    lua_pushstring(state, err_buf);
    return lua_error(state);
  }
  return 0;
}

bool do_register_command(lua_State* state, LuaPluginRuntime* rt, char* err_buf, std::size_t err_cap) {
  if (lua_type(state, 1) != LUA_TSTRING) {
    copy_err(err_buf, err_cap, "register_command(name, spec) expects a string name");
    return false;
  }
  std::size_t name_len = 0;
  const char* name_s = lua_tolstring(state, 1, &name_len);
  const std::string name = normalize_command_name(std::string_view(name_s ? name_s : "", name_len));
  if (name.empty() || name == "/") {
    copy_err(err_buf, err_cap, "register_command requires a non-empty command name");
    return false;
  }

  std::string description;
  int ref = LUA_NOREF;
  if (lua_isfunction(state, 2)) {
    lua_pushvalue(state, 2);
    ref = luaL_ref(state, LUA_REGISTRYINDEX);
  } else if (lua_istable(state, 2)) {
    description = get_lua_string_field(state, 2, "description");
    lua_getfield(state, 2, "execute");
    if (!lua_isfunction(state, -1)) {
      lua_pop(state, 1);
      copy_err(err_buf, err_cap, "register_command spec requires an 'execute' function");
      return false;
    }
    ref = luaL_ref(state, LUA_REGISTRYINDEX);
  } else {
    copy_err(err_buf, err_cap, "register_command(name, spec) expects a function or table");
    return false;
  }

  for (auto& existing : rt->commands) {
    if (existing.name == name) {
      luaL_unref(state, LUA_REGISTRYINDEX, existing.handler_ref);
      existing.description = std::move(description);
      existing.handler_ref = ref;
      return true;
    }
  }
  rt->commands.push_back(LuaCommandEntry{.name = name, .description = std::move(description), .handler_ref = ref});
  return true;
}

int l_register_command(lua_State* state) {
  char err_buf[MAX_LUA_ERR_BUF]{};
  bool ok = false;
  try {
    auto* rt = get_runtime_upvalue(state);
    if (!rt) {
      copy_err(err_buf, sizeof(err_buf), "missing plugin runtime");
    } else {
      ok = do_register_command(state, rt, err_buf, sizeof(err_buf));
    }
  } catch (const std::exception& e) {
    copy_err(err_buf, sizeof(err_buf), e.what());
  }
  if (!ok) {
    lua_pushstring(state, err_buf);
    return lua_error(state);
  }
  return 0;
}

int l_log(lua_State* state) {
  try {
    auto* rt = get_runtime_upvalue(state);
    if (!rt) return 0;
    const int n = lua_gettop(state);
    std::string line;
    for (int i = 1; i <= n; ++i) {
      if (i > 1) line.push_back(' ');
      line += lua_value_to_string(state, i);
    }
    rt->logs.push_back(std::move(line));
  } catch (const std::exception&) {
    return 0;
  }
  return 0;
}

int l_json_encode(lua_State* state) {
  char err_buf[MAX_LUA_ERR_BUF]{};
  bool ok = false;
  try {
    const nlohmann::json j = lua_to_json(state, 1);
    const std::string encoded = j.dump();
    lua_pushlstring(state, encoded.data(), encoded.size());
    ok = true;
  } catch (const std::exception& e) {
    copy_err(err_buf, sizeof(err_buf), e.what());
  }
  if (!ok) {
    lua_pushstring(state, err_buf);
    return lua_error(state);
  }
  return 1;
}

int l_json_decode(lua_State* state) {
  if (lua_type(state, 1) != LUA_TSTRING) {
    lua_pushnil(state);
    lua_pushliteral(state, "json.decode expects a string");
    return 2;
  }
  std::string err;
  try {
    std::size_t len = 0;
    const char* s = lua_tolstring(state, 1, &len);
    const auto j = nlohmann::json::parse(s, s + len);
    push_json_to_lua(state, j);
    return 1;
  } catch (const std::exception& e) {
    err = e.what();
  }
  lua_pushnil(state);
  lua_pushlstring(state, err.data(), err.size());
  return 2;
}

void prepend_package_path(lua_State* state, const std::filesystem::path& plugin_root) {
  const LuaStackGuard guard(state);
  lua_getglobal(state, "package");
  if (!lua_istable(state, -1)) return;
  lua_getfield(state, -1, "path");
  const char* cur = lua_tostring(state, -1);
  const std::string root_str = plugin_root.string();
  const std::string updated = root_str + "/?.lua;" + root_str + "/?/init.lua;" + (cur ? cur : "");
  lua_pop(state, 1);
  lua_pushlstring(state, updated.data(), updated.size());
  lua_setfield(state, -2, "path");
}

void register_epsilon_api(lua_State* state, LuaPluginRuntime* rt) {
  const LuaStackGuard guard(state);
  lua_createtable(state, 0, 10);

  lua_pushlstring(state, rt->plugin_name.data(), rt->plugin_name.size());
  lua_setfield(state, -2, "plugin_name");

  lua_pushlstring(state, rt->plugin_root.data(), rt->plugin_root.size());
  lua_setfield(state, -2, "plugin_root");

  auto add_method = [&](const char* name, lua_CFunction fn) {
    lua_pushlightuserdata(state, rt);
    lua_pushcclosure(state, fn, 1);
    lua_setfield(state, -2, name);
  };

  add_method("register_tool", l_register_tool);
  add_method("tool", l_register_tool);
  add_method("on", l_register_hook);
  add_method("register_hook", l_register_hook);
  add_method("register_command", l_register_command);
  add_method("command", l_register_command);
  add_method("log", l_log);

  lua_createtable(state, 0, 2);
  lua_pushcfunction(state, l_json_encode);
  lua_setfield(state, -2, "encode");
  lua_pushcfunction(state, l_json_decode);
  lua_setfield(state, -2, "decode");
  lua_setfield(state, -2, "json");

  lua_setglobal(state, "epsilon");
}

ToolResult parse_lua_tool_result(lua_State* state, int idx) {
  ToolResult tr;
  const int abs_idx = lua_absindex(state, idx);
  switch (lua_type(state, abs_idx)) {
    case LUA_TNIL:
    case LUA_TNONE: return tr;
    case LUA_TSTRING: tr.content.push_back({.type = "text", .text = lua_value_to_string(state, abs_idx)}); return tr;
    case LUA_TTABLE: {
      lua_getfield(state, abs_idx, "is_error");
      if (lua_isboolean(state, -1)) tr.is_error = lua_toboolean(state, -1) != 0;
      lua_pop(state, 1);

      lua_getfield(state, abs_idx, "isError");
      if (lua_isboolean(state, -1)) tr.is_error = lua_toboolean(state, -1) != 0;
      lua_pop(state, 1);

      lua_getfield(state, abs_idx, "details");
      if (!lua_isnil(state, -1)) tr.details = lua_to_json(state, -1);
      lua_pop(state, 1);

      lua_getfield(state, abs_idx, "content");
      if (lua_istable(state, -1)) {
        const auto content_json = lua_to_json(state, -1);
        if (content_json.is_array()) {
          for (const auto& item : content_json) {
            if (item.is_object() && item.value("type", "") == "text") {
              tr.content.push_back({.type = "text", .text = item.value("text", "")});
            }
          }
        }
      }
      lua_pop(state, 1);

      if (tr.content.empty()) {
        lua_getfield(state, abs_idx, "text");
        if (!lua_isnil(state, -1)) {
          tr.content.push_back({.type = "text", .text = lua_value_to_string(state, -1)});
        }
        lua_pop(state, 1);
      }

      if (tr.content.empty()) {
        const auto fallback = lua_to_json(state, abs_idx);
        tr.content.push_back({.type = "text", .text = fallback.dump()});
      }
      return tr;
    }
    default: tr.content.push_back({.type = "text", .text = lua_value_to_string(state, abs_idx)}); return tr;
  }
}

ToolResult exec_lua_tool(const std::shared_ptr<LuaPluginRuntime>& rt, std::size_t tool_index,
                         const nlohmann::json& args, const ToolContext& ctx) {
  std::lock_guard<std::mutex> lock(rt->mutex);
  lua_State* state = rt->state.get();
  if (!state) return {.content = {{.type = "text", .text = "Lua plugin runtime is not initialized"}}, .is_error = true};

  if (tool_index >= rt->tools.size()) {
    return {.content = {{.type = "text", .text = "Lua tool index out of range"}}, .is_error = true};
  }
  const LuaToolEntry& entry = rt->tools[tool_index];

  const LuaStackGuard guard(state);
  lua_rawgeti(state, LUA_REGISTRYINDEX, entry.handler_ref);
  push_json_to_lua(state, args);

  const nlohmann::json ctx_json = {
      {"cwd", ctx.cwd},
      {"session_id", ctx.session_id},
      {"session_file", ctx.session_file},
      {"provider", ctx.provider},
      {"model_id", ctx.model_id},
      {"thinking_level", ctx.thinking_level},
      {"plugin_name", rt->plugin_name},
      {"plugin_root", rt->plugin_root},
  };
  push_json_to_lua(state, ctx_json);

  if (lua_pcall(state, 2, 1, 0) != LUA_OK) {
    const std::string err = pop_lua_error(state);
    rt->last_error = err;
    return {.content = {{.type = "text", .text = "Lua tool error (" + rt->plugin_name + "): " + err}},
            .is_error = true};
  }
  return parse_lua_tool_result(state, -1);
}

}  // namespace

LuaPluginLoadOutput lua_plugin_load(const std::filesystem::path& entry_file, const std::filesystem::path& plugin_root,
                                    const std::string& default_name) {
  LuaPluginLoadOutput out;
  out.name = default_name;
  out.display_name = default_name;

  auto rt = std::make_shared<LuaPluginRuntime>();
  rt->plugin_name = default_name;
  rt->plugin_root = plugin_root.string();
  rt->state.reset(luaL_newstate());
  if (!rt->state) {
    out.load_error = "Failed to allocate Lua state";
    rt->last_error = out.load_error;
    out.runtime = std::move(rt);
    return out;
  }

  lua_State* state = rt->state.get();
  luaL_openlibs(state);
  prepend_package_path(state, plugin_root);
  register_epsilon_api(state, rt.get());

  const std::string entry_str = entry_file.string();
  if (luaL_loadfile(state, entry_str.c_str()) != LUA_OK) {
    out.load_error = pop_lua_error(state);
    rt->last_error = out.load_error;
    out.runtime = std::move(rt);
    return out;
  }

  if (lua_pcall(state, 0, 1, 0) != LUA_OK) {
    out.load_error = pop_lua_error(state);
    rt->last_error = out.load_error;
    out.runtime = std::move(rt);
    return out;
  }

  if (lua_istable(state, -1)) {
    const int ret_idx = lua_absindex(state, -1);
    if (const std::string n = trim_str(get_lua_string_field(state, ret_idx, "name")); !n.empty()) {
      out.name = n;
      rt->plugin_name = n;
    }
    if (const std::string d = get_lua_string_field(state, ret_idx, "display_name"); !d.empty()) {
      out.display_name = d;
    } else if (const std::string d2 = get_lua_string_field(state, ret_idx, "displayName"); !d2.empty()) {
      out.display_name = d2;
    } else {
      out.display_name = out.name;
    }
    out.version = get_lua_string_field(state, ret_idx, "version");
    out.description = get_lua_string_field(state, ret_idx, "description");

    lua_getfield(state, ret_idx, "setup");
    if (lua_isfunction(state, -1)) {
      lua_getglobal(state, "epsilon");
      if (lua_pcall(state, 1, 0, 0) != LUA_OK) {
        out.load_error = pop_lua_error(state);
        rt->last_error = out.load_error;
      }
    } else {
      lua_pop(state, 1);
    }
  }
  lua_pop(state, 1);

  out.runtime = std::move(rt);
  return out;
}

std::vector<RegisteredTool> lua_plugin_create_tools(const std::shared_ptr<LuaPluginRuntime>& runtime) {
  std::vector<RegisteredTool> out;
  if (!runtime) return out;
  std::lock_guard<std::mutex> lock(runtime->mutex);
  out.reserve(runtime->tools.size());
  for (std::size_t i = 0; i < runtime->tools.size(); ++i) {
    out.push_back(RegisteredTool{
        .definition = runtime->tools[i].definition,
        .execute = [runtime, i](const nlohmann::json& args,
                                ToolContext& ctx) { return exec_lua_tool(runtime, i, args, ctx); },
    });
  }
  return out;
}

std::vector<PluginCommandInfo> lua_plugin_list_commands(const std::shared_ptr<LuaPluginRuntime>& runtime) {
  std::vector<PluginCommandInfo> out;
  if (!runtime) return out;
  std::lock_guard<std::mutex> lock(runtime->mutex);
  out.reserve(runtime->commands.size());
  for (const auto& cmd : runtime->commands) {
    out.push_back(PluginCommandInfo{
        .name = cmd.name,
        .description = cmd.description,
        .plugin_name = runtime->plugin_name,
    });
  }
  return out;
}

std::optional<PluginCommandResult> lua_plugin_run_command(const std::shared_ptr<LuaPluginRuntime>& runtime,
                                                          const std::string& command_name, const std::string& args,
                                                          const nlohmann::json& ctx_json) {
  if (!runtime) return std::nullopt;
  const std::string norm_name = normalize_command_name(command_name);
  std::lock_guard<std::mutex> lock(runtime->mutex);
  lua_State* state = runtime->state.get();
  if (!state) return std::nullopt;

  const auto it =
      std::ranges::find_if(runtime->commands, [&](const LuaCommandEntry& entry) { return entry.name == norm_name; });
  if (it == runtime->commands.end()) return std::nullopt;

  const LuaStackGuard guard(state);
  lua_rawgeti(state, LUA_REGISTRYINDEX, it->handler_ref);
  lua_pushlstring(state, args.data(), args.size());
  push_json_to_lua(state, ctx_json);

  PluginCommandResult res;
  if (lua_pcall(state, 2, 1, 0) != LUA_OK) {
    res.ok = false;
    res.message = pop_lua_error(state);
    runtime->last_error = res.message;
    return res;
  }

  switch (lua_type(state, -1)) {
    case LUA_TNIL:
    case LUA_TNONE: return res;
    case LUA_TSTRING: res.message = lua_value_to_string(state, -1); return res;
    case LUA_TTABLE: {
      const int idx = lua_absindex(state, -1);
      lua_getfield(state, idx, "ok");
      if (lua_isboolean(state, -1)) res.ok = lua_toboolean(state, -1) != 0;
      lua_pop(state, 1);

      res.message = get_lua_string_field(state, idx, "message");
      if (const std::string prompt = get_lua_string_field(state, idx, "prompt"); !prompt.empty()) {
        res.prompt = prompt;
      }
      return res;
    }
    default: res.message = lua_value_to_string(state, -1); return res;
  }
}

bool lua_plugin_has_hook_for(const std::shared_ptr<LuaPluginRuntime>& runtime, const std::string& event) {
  if (!runtime) return false;
  std::lock_guard<std::mutex> lock(runtime->mutex);
  return std::ranges::any_of(runtime->hooks, [&](const LuaHookEntry& hk) { return hk.event == event; });
}

HookResult lua_plugin_run_hooks(const std::shared_ptr<LuaPluginRuntime>& runtime, const std::string& event,
                                const nlohmann::json& payload) {
  HookResult out;
  if (!runtime) return out;
  std::lock_guard<std::mutex> lock(runtime->mutex);
  lua_State* state = runtime->state.get();
  if (!state) return out;

  for (const auto& hk : runtime->hooks) {
    if (hk.event != event) continue;
    if (!hook_matcher_matches(hk.matcher, payload)) continue;

    const LuaStackGuard guard(state);
    lua_rawgeti(state, LUA_REGISTRYINDEX, hk.handler_ref);
    push_json_to_lua(state, payload);

    if (lua_pcall(state, 1, 1, 0) != LUA_OK) {
      const std::string err = pop_lua_error(state);
      runtime->last_error = err;
      std::fprintf(stderr, "[plugin:%s] Lua hook error (%s): %s\n", runtime->plugin_name.c_str(), event.c_str(),
                   err.c_str());
      continue;
    }

    if (lua_type(state, -1) == LUA_TSTRING) {
      const std::string ctx = trim_str(lua_value_to_string(state, -1));
      if (!ctx.empty()) {
        if (!out.additional_context.empty()) out.additional_context += '\n';
        out.additional_context += ctx;
      }
    } else if (lua_istable(state, -1)) {
      const int idx = lua_absindex(state, -1);
      bool blocked = false;
      lua_getfield(state, idx, "block");
      if (lua_isboolean(state, -1) && lua_toboolean(state, -1) != 0) blocked = true;
      lua_pop(state, 1);

      lua_getfield(state, idx, "continue");
      if (lua_isboolean(state, -1) && lua_toboolean(state, -1) == 0) blocked = true;
      lua_pop(state, 1);

      if (get_lua_string_field(state, idx, "decision") == "block") blocked = true;

      if (blocked) {
        out.blocked = true;
        out.reason = get_lua_string_field(state, idx, "reason");
        if (out.reason.empty()) out.reason = get_lua_string_field(state, idx, "stopReason");
        if (out.reason.empty()) out.reason = "Blocked by Lua plugin hook (" + runtime->plugin_name + ")";
        return out;
      }

      std::string ctx = get_lua_string_field(state, idx, "additional_context");
      if (ctx.empty()) ctx = get_lua_string_field(state, idx, "additionalContext");
      ctx = trim_str(ctx);
      if (!ctx.empty()) {
        if (!out.additional_context.empty()) out.additional_context += '\n';
        out.additional_context += ctx;
      }
    }
  }
  return out;
}

std::vector<std::string> lua_plugin_logs(const std::shared_ptr<LuaPluginRuntime>& runtime) {
  if (!runtime) return {};
  std::lock_guard<std::mutex> lock(runtime->mutex);
  return runtime->logs;
}

std::size_t lua_plugin_hook_count(const std::shared_ptr<LuaPluginRuntime>& runtime) {
  if (!runtime) return 0;
  std::lock_guard<std::mutex> lock(runtime->mutex);
  return runtime->hooks.size();
}

std::size_t lua_plugin_tool_count(const std::shared_ptr<LuaPluginRuntime>& runtime) {
  if (!runtime) return 0;
  std::lock_guard<std::mutex> lock(runtime->mutex);
  return runtime->tools.size();
}

std::size_t lua_plugin_command_count(const std::shared_ptr<LuaPluginRuntime>& runtime) {
  if (!runtime) return 0;
  std::lock_guard<std::mutex> lock(runtime->mutex);
  return runtime->commands.size();
}
