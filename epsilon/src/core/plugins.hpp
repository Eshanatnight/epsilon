#pragma once

#include "core/extensibility.hpp"
#include "core/mcp.hpp"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

struct PluginHook {
  std::string event;
  std::string matcher;
  std::string command;
  std::vector<std::string> args;
  int timeout_seconds = 30;
  std::string plugin_name;
  std::string plugin_root;
};

struct AgentPlugin {
  std::string name;
  std::string display_name;
  std::string version;
  std::string description;
  std::filesystem::path root_dir;
  std::string source;
  std::vector<Skill> skills;
  std::map<std::string, McpServerConfig> mcp_servers;
  std::vector<PluginHook> hooks;
};

struct PluginState {
  std::vector<AgentPlugin> plugins;
};

struct HookResult {
  bool blocked = false;
  std::string reason;
  std::string additional_context;
};

std::optional<AgentPlugin> plugin_load_dir(const std::filesystem::path& plugin_dir, const std::string& source);

PluginState plugins_discover(const std::filesystem::path& agent_dir, const std::string& cwd,
                             const std::vector<std::string>& extra_plugins = {}, bool trust_project = true);

ExtState plugins_merge_ext(ExtState ext, const PluginState& plugins, bool load_skills);
McpState plugins_merge_mcp(McpState mcp, const PluginState& plugins);

HookResult plugins_run_hooks(const PluginState& plugins, const std::string& event, const nlohmann::json& payload,
                             const std::string& cwd);
