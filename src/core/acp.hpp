#pragma once

#include "core/providers.hpp"
#include "core/types.hpp"

#include <atomic>
#include <cstddef>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

struct AcpMcpBridge;
struct AcpActiveTurn;

struct AcpConfig {
  std::string command = "agy";
  std::vector<std::string> args = {"acp", "--stdio"};
  std::string cwd;
  bool auto_approve_permissions = true;
};

struct AcpModelInfo {
  std::string id;
  std::string name;
};

struct AcpState {
  AcpConfig config;
  int pid = -1;
  int write_fd = -1;
  int read_fd = -1;
  int next_id = 1;
  std::string read_buf;
  std::string session_id;
  std::string current_model_id;
  std::vector<AcpModelInfo> available_models;
  std::string model_config_id;
  bool use_config_option_for_model = false;
  std::string current_effort;
  std::vector<AcpModelInfo> available_efforts;
  std::string effort_config_id;
  bool is_claude_acp = false;
  bool is_codex_acp = false;
  bool supports_std_system_prompt = false;
  std::string last_error;
  std::mutex io_mutex;
  std::shared_ptr<AcpMcpBridge> mcp_bridge;
  std::shared_ptr<AcpActiveTurn> active_turn;
  std::size_t synced_user_turns = 0;
  std::string system_prompt_append;
};

bool acp_is_running(const AcpState& st);
bool acp_start(AcpState& st);
void acp_stop(AcpState& st);
void acp_reset_session(AcpState& st);
void acp_apply_config_options(AcpState& st, const nlohmann::json& config_options);
void acp_apply_session_models(AcpState& st, const nlohmann::json& session_result);
std::vector<Model> acp_catalog_models(const AcpState& st);
bool acp_ensure_session(AcpState& st, const std::string& cwd);
bool acp_set_model(AcpState& st, const std::string& model_id);
bool acp_set_effort(AcpState& st, const std::string& effort);
void acp_cancel_current(AcpState& st);
AgentMessage acp_prompt(AcpState& st, const std::string& text, const std::vector<ContentBlock>& images,
                        const StreamCallbacks& cb, std::atomic<bool>* cancel_flag = nullptr);
void acp_prepare_tools(AcpState& st, const std::vector<ToolDefinition>& tools);
AgentMessage stream_acp_completion(AcpState& st, const CompletionRequest& req, const StreamCallbacks& cb);
