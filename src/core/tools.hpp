#pragma once

#include "core/types.hpp"

#include <atomic>
#include <cstddef>
#include <functional>
#include <string>
#include <vector>

using AskQuestionHandler = std::function<nlohmann::json(const nlohmann::json& request)>;

struct ToolContext {
  std::string cwd;
  std::string session_id;
  std::string session_file;
  std::string provider;
  std::string model_id;
  std::string thinking_level;
  bool expose_session_env = true;
  std::atomic<bool>* cancel_flag = nullptr;
  std::function<void(const std::string& delta)> on_stream_output;
  AskQuestionHandler on_ask_question;
};

using ToolExecutor = std::function<ToolResult(const nlohmann::json& args, ToolContext& ctx)>;

struct RegisteredTool {
  ToolDefinition definition;
  ToolExecutor execute;
};

std::vector<std::string> all_builtin_tool_names();
std::vector<std::string> coding_tool_names();
std::vector<std::string> readonly_tool_names();

std::vector<RegisteredTool> create_builtin_tools(const std::vector<std::string>& enabled_names);

std::string build_unified_diff(const std::string& old_text, const std::string& new_text, int context_lines = 4,
                               int* first_changed_line = nullptr);

std::vector<std::string> find_workspace_files(const std::string& cwd, const std::string& query,
                                              std::size_t max_items = 14);
ToolResult tool_read(const nlohmann::json& args, ToolContext& ctx);
ToolResult tool_write(const nlohmann::json& args, ToolContext& ctx);
ToolResult tool_edit(const nlohmann::json& args, ToolContext& ctx);
ToolResult tool_bash(const nlohmann::json& args, ToolContext& ctx);
ToolResult tool_powershell(const nlohmann::json& args, ToolContext& ctx);
ToolResult tool_grep(const nlohmann::json& args, ToolContext& ctx);
ToolResult tool_find(const nlohmann::json& args, ToolContext& ctx);
ToolResult tool_ls(const nlohmann::json& args, ToolContext& ctx);
ToolResult tool_ask_question(const nlohmann::json& args, ToolContext& ctx);

struct ShellRunResult {
  std::string output;
  int exit_code = 0;
  bool cancelled = false;
  bool timed_out = false;
  bool truncated = false;
  std::optional<std::string> full_output_path;
};

ShellRunResult run_shell_command(const std::string& shell_bin, const std::vector<std::string>& shell_args,
                                 const std::string& command, double timeout_seconds, ToolContext& ctx,
                                 const std::string& log_prefix = "epsilon-bash-");
