#pragma once

#include "core/session.hpp"
#include "core/types.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

struct CompletionRequest;

struct CompactionSettings {
  bool enabled = true;
  std::int64_t reserve_tokens = 16384;
  std::int64_t keep_recent_tokens = 20000;
};

struct CompactionResult {
  bool success = false;
  std::string summary;
  std::string first_kept_entry_id;
  std::int64_t tokens_before = 0;
  std::int64_t estimated_tokens_after = 0;
  std::vector<std::string> read_files;
  std::vector<std::string> modified_files;
  std::string error;
};

std::int64_t calculate_context_tokens(const Usage& usage);
std::int64_t estimate_message_tokens(const AgentMessage& msg);
std::int64_t estimate_context_tokens(const std::vector<AgentMessage>& messages);
std::int64_t estimate_session_context_tokens(const SessionState& session);
bool should_compact(std::int64_t context_tokens, int context_window, const CompactionSettings& settings = {});
std::string serialize_conversation(const std::vector<AgentMessage>& messages);

using CompactionCompletionFn = std::function<AgentMessage(const CompletionRequest&)>;

std::pair<SessionState, CompactionResult> compact_session(SessionState session, const Model& model,
                                                          const std::string& api_key,
                                                          const std::string& custom_instructions = "",
                                                          const CompactionSettings& settings = {},
                                                          std::atomic<bool>* cancel_flag = nullptr,
                                                          const CompactionCompletionFn& completion_fn = {});
