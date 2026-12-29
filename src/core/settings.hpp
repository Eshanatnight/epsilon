#pragma once

#include "core/trust.hpp"
#include "core/types.hpp"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

struct RetrySettings {
  bool enabled = true;
  int max_retries = 3;
  int base_delay_ms = 2000;
  int max_agent_delay_ms = 60000;
  int provider_timeout_ms = 120000;
  int provider_max_retries = 2;
  int provider_max_delay_ms = 10000;
};

struct CompactionPolicySettings {
  bool enabled = true;
  int reserve_tokens = 16384;
  int keep_recent_tokens = 20000;
};

struct EpsilonSettings {
  std::optional<std::string> default_provider;
  std::optional<std::string> default_model;
  std::optional<std::string> subagent_model;
  std::optional<ThinkingLevel> default_thinking_level;
  std::string default_mode = "api"; // "api" | "acp"
  std::string acp_mode = "antigravity"; // "antigravity" | "claude" | "codex"
  std::optional<std::string> acp_command;
  std::map<std::string, ThinkingLevel> model_thinking_levels;
  std::map<std::string, int> thinking_budgets;
  std::optional<std::vector<std::string>> default_tools;
  std::vector<std::string> enabled_models;
  std::optional<std::string> theme;

  QueueMode steering_mode = QueueMode::All;
  QueueMode follow_up_mode = QueueMode::OneAtATime;
  std::string transport = "auto";
  std::string http_proxy;
  std::string shell_path;
  std::string shell_command_prefix;
  RetrySettings retry;
  CompactionPolicySettings compaction;
  std::string cache_warming = "off";

  TuiMode tui_mode = TuiMode::Fullscreen;
  bool hide_thinking_block = false;
  std::string tree_filter_mode = "default";
  std::string session_share_destination = "auto";
  DefaultProjectTrust default_project_trust = DefaultProjectTrust::Ask;
  bool images_auto_resize = true;
  bool images_block = false;
};

std::filesystem::path settings_config_toml_path(const std::filesystem::path& agent_dir);
bool settings_ensure_config_toml(const std::filesystem::path& agent_dir);

EpsilonSettings settings_load(const std::filesystem::path& agent_dir, const std::string& cwd,
                              bool trust_project = true);

void settings_patch_global(const std::filesystem::path& agent_dir, const nlohmann::json& patch);
