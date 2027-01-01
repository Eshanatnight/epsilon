#pragma once

#include "core/plugins.hpp"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <memory>
#include <string>
#include <vector>

struct LuaPluginLoadOutput {
  std::shared_ptr<LuaPluginRuntime> runtime;
  std::string name;
  std::string display_name;
  std::string version;
  std::string description;
  std::string load_error;
};

LuaPluginLoadOutput lua_plugin_load(const std::filesystem::path& entry_file, const std::filesystem::path& plugin_root,
                                    const std::string& default_name);

std::vector<RegisteredTool> lua_plugin_create_tools(const std::shared_ptr<LuaPluginRuntime>& runtime);

std::vector<PluginCommandInfo> lua_plugin_list_commands(const std::shared_ptr<LuaPluginRuntime>& runtime);

std::optional<PluginCommandResult> lua_plugin_run_command(const std::shared_ptr<LuaPluginRuntime>& runtime,
                                                          const std::string& command_name, const std::string& args,
                                                          const nlohmann::json& ctx_json);

bool lua_plugin_has_hook_for(const std::shared_ptr<LuaPluginRuntime>& runtime, const std::string& event);

HookResult lua_plugin_run_hooks(const std::shared_ptr<LuaPluginRuntime>& runtime, const std::string& event,
                                const nlohmann::json& payload);

std::vector<std::string> lua_plugin_logs(const std::shared_ptr<LuaPluginRuntime>& runtime);
std::size_t lua_plugin_hook_count(const std::shared_ptr<LuaPluginRuntime>& runtime);
std::size_t lua_plugin_tool_count(const std::shared_ptr<LuaPluginRuntime>& runtime);
std::size_t lua_plugin_command_count(const std::shared_ptr<LuaPluginRuntime>& runtime);
