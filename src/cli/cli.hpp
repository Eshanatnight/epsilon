#pragma once

#include "core/extensibility.hpp"
#include "core/types.hpp"

#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

enum class CliSubcommand { None, Auth, Mcp };

struct McpAddOptions {
  std::string name;
  std::string type;
  std::string command;
  std::vector<std::string> args;
  std::string url;
  std::map<std::string, std::string> env;
  std::map<std::string, std::string> headers;
  bool enabled = true;
  std::optional<std::string> error;
};

struct CliOptions {
  std::filesystem::path agent_dir;

  CliSubcommand subcommand = CliSubcommand::None;
  std::vector<std::string> subcommand_args;

  bool show_help = false;
  bool show_version = false;

  std::optional<std::string> provider;
  std::optional<std::string> model;
  std::optional<std::string> api_key;
  std::optional<ThinkingLevel> thinking;
  std::vector<std::string> scoped_models;
  bool list_models = false;
  std::string list_models_filter;
  bool use_acp = false;
  bool force_api = false;
  bool use_agy_acp = false;
  bool use_claude_acp = false;
  bool use_codex_acp = false;
  std::optional<std::string> acp_command;

  bool cont = false;
  bool resume = false;
  std::optional<std::string> session;
  std::optional<std::string> session_id;
  std::optional<std::string> fork;
  std::optional<std::filesystem::path> session_dir;
  bool no_session = false;
  std::optional<std::string> name;

  std::optional<std::vector<std::string>> enabled_tools;
  std::vector<std::string> excluded_tools;
  bool no_builtin_tools = false;
  bool no_tools = false;
  bool no_mcp = false;
  std::optional<int> max_turns;
  std::optional<double> max_cost;
  bool offline = false;
  bool verbose = false;
  std::optional<bool> project_trust_override;

  ExtOptions ext_opts;
  std::vector<std::string> extra_plugins;
  bool no_plugins = false;
  std::optional<std::string> system_prompt_arg;
  std::vector<std::string> append_system_prompt_args;
  TuiMode tui_mode = TuiMode::Fullscreen;
  bool print = false;
  std::string mode;
  std::optional<std::string> export_in;
  std::optional<std::string> export_out;

  std::vector<std::string> positional;
  std::optional<std::string> error;
};

CliOptions parse_cli_args(const std::vector<std::string>& args, const std::filesystem::path& default_agent_dir_val);
McpAddOptions parse_mcp_add_args(const std::vector<std::string>& args);
ExecutionMode resolve_execution_mode(const CliOptions& opts, bool stdin_tty, bool stdout_tty);
std::optional<std::string> detect_image_mime_type(const std::filesystem::path& p);
