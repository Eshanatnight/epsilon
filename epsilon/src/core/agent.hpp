#pragma once

#include "core/acp.hpp"
#include "core/auth.hpp"
#include "core/compaction.hpp"
#include "core/extensibility.hpp"
#include "core/mcp.hpp"
#include "core/plugins.hpp"
#include "core/models.hpp"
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
#include <string>
#include <thread>
#include <vector>

struct AgentConfig {
  std::filesystem::path agent_dir;
  std::string cwd;
  std::vector<std::string> enabled_tools = {"read", "bash", "edit", "write"};
  std::vector<std::string> excluded_tools;
  std::string custom_system_prompt;
  std::vector<std::string> append_system_prompts;
  bool auto_compaction = true;
  bool auto_retry = true;
  int max_retries = 3;
  bool project_trusted = true;
  EpsilonSettings settings;
  bool use_acp = false;
  std::string acp_command = "agy";
  std::vector<std::string> acp_args = {"acp", "--stdio"};
};

using EventListener = std::function<void(const nlohmann::json& event)>;

struct QueuedMsg {
  std::string text;
  std::vector<ContentBlock> images;
};

struct AgentContext {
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
  std::atomic<bool> warmer_stop{false};
  std::atomic<std::int64_t> last_activity_ms{0};
  std::thread warmer_thread;

  ~AgentContext();

  std::mutex state_mutex;
  std::deque<QueuedMsg> steering_queue;
  std::deque<QueuedMsg> follow_up_queue;

  std::mutex listeners_mutex;
  std::vector<EventListener> listeners;
};

std::shared_ptr<AgentContext> agent_create(
    AgentConfig cfg,
    AuthState auth,
    ModelCatalog models,
    SessionState session,
    McpState mcp,
    ExtState ext);

void agent_add_listener(AgentContext& ctx, EventListener listener);
void agent_emit_event(AgentContext& ctx, const nlohmann::json& ev);

bool agent_refresh_acp_models(AgentContext& ctx);
bool agent_set_model(AgentContext& ctx, const Model& m);
void agent_set_thinking_level(AgentContext& ctx, ThinkingLevel lvl);
void agent_steer(AgentContext& ctx, const std::string& text, const std::vector<ContentBlock>& images = {});
void agent_follow_up(AgentContext& ctx, const std::string& text, const std::vector<ContentBlock>& images = {});
std::pair<std::vector<std::string>, std::vector<std::string>> agent_clear_queue(AgentContext& ctx);
size_t agent_pending_count(AgentContext& ctx);

std::string agent_build_system_prompt(const AgentContext& ctx);
std::vector<RegisteredTool> agent_active_tools(AgentContext& ctx);

void agent_prompt(AgentContext& ctx, const std::string& raw_text, const std::vector<ContentBlock>& images = {});
void agent_abort(AgentContext& ctx);
void agent_wait_idle(const AgentContext& ctx);
CompactionResult agent_compact(AgentContext& ctx, const std::string& custom_instructions = "");
