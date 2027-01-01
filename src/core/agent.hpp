#pragma once

#include "core/acp.hpp"
#include "core/auth.hpp"
#include "core/compaction.hpp"
#include "core/extensibility.hpp"
#include "core/mcp.hpp"
#include "core/models.hpp"
#include "core/plugins.hpp"
#include "core/providers.hpp"
#include "core/session.hpp"
#include "core/settings.hpp"
#include "core/tools.hpp"
#include "core/types.hpp"

#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

struct AgentConfig {
  std::filesystem::path agent_dir;
  std::string cwd;
  std::vector<std::string> enabled_tools = {"read", "bash", "edit", "write", "ask_question"};
  std::vector<std::string> excluded_tools;
  std::string custom_system_prompt;
  std::vector<std::string> append_system_prompts;
  bool auto_compaction = true;
  bool auto_retry = true;
  int max_retries = 3;
  std::optional<int> max_turns;
  std::optional<double> max_cost;
  bool project_trusted = true;
  bool load_plugins = true;
  std::vector<std::string> extra_plugins;
  EpsilonSettings settings;
  bool use_acp = false;
  std::string acp_command = "agy";
  std::vector<std::string> acp_args = {"acp", "--stdio"};
  int subagent_depth = 0;
  int max_subagent_depth = 1;
};

struct SubagentManager;

using EventListener = std::function<void(const nlohmann::json& event)>;

struct QueuedMsg {
  std::string text;
  std::vector<ContentBlock> images;
};

struct FileSnapshot {
  std::string path;
  bool existed = false;
  std::string content;
};

struct WorkspaceCheckpoint {
  std::string id;
  std::string entry_id;
  std::string label;
  std::int64_t timestamp = 0;
  std::vector<FileSnapshot> files;
};

struct AgentContext : public std::enable_shared_from_this<AgentContext> {
  AgentConfig config;
  AuthState auth;
  ModelCatalog models;
  SessionState session;
  std::shared_ptr<std::mutex> mcp_mutex = std::make_shared<std::mutex>();
  McpState mcp;
  ExtState ext;
  PluginState plugins;
  AcpState acp;

  Model model;
  ThinkingLevel thinking_level = ThinkingLevel::Off;
  QueueMode steering_mode = QueueMode::All;
  QueueMode follow_up_mode = QueueMode::OneAtATime;

  std::atomic<bool> streaming{false};
  std::atomic<bool> compacting{false};
  std::atomic<bool> cancel_flag{false};
  std::atomic<bool> plan_mode{false};
  std::atomic<std::int64_t> last_activity_ms{0};

  ~AgentContext();

  std::mutex state_mutex;
  std::shared_ptr<SubagentManager> subagents;
  AskQuestionHandler on_ask_question;
  bool has_streaming_usage = false;
  Usage streaming_usage;
  std::int64_t streaming_output_chars = 0;
  std::deque<QueuedMsg> steering_queue;
  std::deque<QueuedMsg> follow_up_queue;
  std::vector<WorkspaceCheckpoint> checkpoints;
  int next_checkpoint_seq = 1;
  std::string active_checkpoint_id;

  std::mutex listeners_mutex;
  std::vector<EventListener> listeners;

  std::jthread warmer_thread;
};

std::shared_ptr<AgentContext> agent_create(const AgentConfig& cfg, const AuthState& auth, const ModelCatalog& models,
                                           const SessionState& session, const McpState& mcp, const ExtState& ext);

void agent_add_listener(AgentContext& ctx, EventListener listener);
void agent_emit_event(AgentContext& ctx, const nlohmann::json& ev);

bool agent_refresh_acp_models(AgentContext& ctx);
bool agent_set_model(AgentContext& ctx, const Model& m);
void agent_set_thinking_level(AgentContext& ctx, ThinkingLevel lvl);
std::optional<ThinkingLevel> agent_saved_thinking_level(const AgentContext& ctx, const Model& m);
void agent_save_model_thinking_level(AgentContext& ctx, const Model& m, ThinkingLevel lvl);
void agent_steer(AgentContext& ctx, const std::string& text, const std::vector<ContentBlock>& images = {});
void agent_follow_up(AgentContext& ctx, const std::string& text, const std::vector<ContentBlock>& images = {});
std::pair<std::vector<std::string>, std::vector<std::string>> agent_clear_queue(AgentContext& ctx);
std::size_t agent_pending_count(AgentContext& ctx);

std::string agent_build_system_prompt(const AgentContext& ctx);
std::vector<RegisteredTool> agent_active_tools(AgentContext& ctx);
void agent_set_plan_mode(AgentContext& ctx, bool enabled);
void agent_begin_checkpoint(AgentContext& ctx, const std::string& label);
void agent_record_file_snapshot(AgentContext& ctx, const std::string& raw_path);
std::vector<WorkspaceCheckpoint> agent_list_checkpoints(AgentContext& ctx);
std::pair<bool, std::string> agent_rewind_checkpoint(AgentContext& ctx, const std::string& checkpoint_id);

struct ContextBreakdown {
  std::string model_provider;
  std::string model_id;
  int context_window = 0;
  bool auto_compaction = true;
  std::int64_t reserve_tokens = 16384;

  std::int64_t system_prompt_tokens = 0;
  std::int64_t context_files_tokens = 0;
  std::vector<std::pair<std::string, std::int64_t>> context_files;

  std::int64_t skills_tokens = 0;
  std::size_t active_skills_count = 0;
  std::size_t total_skills_count = 0;

  std::int64_t tools_tokens = 0;
  std::vector<std::pair<std::string, std::int64_t>> builtin_tools;
  std::vector<std::pair<std::string, std::int64_t>> mcp_tools;

  std::int64_t messages_tokens = 0;
  std::size_t total_messages = 0;
  std::size_t user_messages = 0;
  std::int64_t user_tokens = 0;
  std::size_t assistant_messages = 0;
  std::int64_t assistant_tokens = 0;
  std::size_t tool_result_messages = 0;
  std::int64_t tool_result_tokens = 0;
  std::size_t summary_messages = 0;
  std::int64_t summary_tokens = 0;

  std::int64_t total_tokens() const {
    return system_prompt_tokens + context_files_tokens + skills_tokens + tools_tokens + messages_tokens;
  }
};

struct ContextUsageSnapshot {
  std::int64_t tokens = 0;
  std::int64_t context_window = 0;
  double percent = 0.0;
  bool context_usage_known = true;
  Usage session_tokens;
  double latest_cache_hit_rate = -1.0;
};

ContextUsageSnapshot agent_context_usage(AgentContext& ctx);
std::optional<std::string> agent_check_budget(AgentContext& ctx, int turn_index);
ContextBreakdown agent_context_breakdown(AgentContext& ctx);
std::string format_context_breakdown(const ContextBreakdown& b, const std::string& cwd = "");

void agent_prompt(AgentContext& ctx, const std::string& raw_text, const std::vector<ContentBlock>& images = {});
void agent_abort(AgentContext& ctx);
void agent_wait_idle(const AgentContext& ctx);
CompactionResult agent_compact(AgentContext& ctx, const std::string& custom_instructions = "");
