#pragma once

#include "core/extensibility.hpp"
#include "core/types.hpp"

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

struct CliOptions {
  std::filesystem::path agent_dir;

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

  ExtOptions ext_opts;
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
ExecutionMode resolve_execution_mode(const CliOptions& opts, bool stdin_tty, bool stdout_tty);
