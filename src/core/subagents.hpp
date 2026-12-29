#pragma once

#include "core/tools.hpp"
#include "core/types.hpp"

#include <filesystem>
#include <memory>
#include <string>
#include <vector>

struct AgentContext;
struct SubagentManager;

struct SubagentDefinition {
  std::string name;
  std::string description;
  std::string system_prompt;
  std::vector<std::string> tools;
  std::vector<std::string> aliases;
  std::string model;
  std::string default_context = "fresh"; // "fresh" | "fork"
  std::string default_output;
  bool output_disabled = false;
  std::string scope = "builtin"; // "builtin" | "user" | "project"
  std::filesystem::path source_path;
};

struct SubagentRunSummary {
  std::string id;
  std::string agent;
  std::string label;
  std::string task;
  std::string cwd;
  std::string model;
  std::string status; // "running" | "done" | "error" | "stopped" | "aborted"
  bool is_async = true;
  std::int64_t started_at_ms = 0;
  std::int64_t ended_at_ms = 0;
  std::string session_file;
  std::string artifact_dir;
  std::string output_path;
  std::string share_url;
  std::string html_path;
  std::string output_text;
  std::string error_message;
  bool truncated = false;
  Usage usage;
};

std::shared_ptr<SubagentManager> subagent_manager_create();
void subagent_manager_shutdown(const std::shared_ptr<SubagentManager>& mgr);

std::vector<SubagentDefinition> subagent_builtin_definitions();
std::vector<SubagentDefinition> subagent_discover_agents(const std::filesystem::path& agent_dir, const std::string& cwd,
                                                         bool project_trusted, const std::string& scope = "both");

std::optional<SubagentDefinition> subagent_find_agent(const std::vector<SubagentDefinition>& defs,
                                                      const std::string& name_or_alias);

std::vector<RegisteredTool> subagent_create_tools(AgentContext& parent);
std::vector<SubagentRunSummary> subagent_list_runs(const std::shared_ptr<SubagentManager>& mgr);
int subagent_stop_runs(const std::shared_ptr<SubagentManager>& mgr, const std::string& id = "", bool stop_all = false);
