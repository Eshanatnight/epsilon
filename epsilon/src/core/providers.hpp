#pragma once

#include "core/types.hpp"

#include <atomic>
#include <functional>
#include <string>
#include <vector>

struct StreamCallbacks {
  std::function<void()> on_start;
  std::function<void(int content_index)> on_text_start;
  std::function<void(int content_index, const std::string& delta)> on_text_delta;
  std::function<void(int content_index, const std::string& content)> on_text_end;
  std::function<void(int content_index)> on_thinking_start;
  std::function<void(int content_index, const std::string& delta)> on_thinking_delta;
  std::function<void(int content_index, const std::string& content)> on_thinking_end;
  std::function<void(int content_index, const std::string& id, const std::string& name)> on_toolcall_start;
  std::function<void(int content_index, const std::string& delta)> on_toolcall_delta;
  std::function<void(int content_index, const ContentBlock& tool_call)> on_toolcall_end;
};

struct CompletionRequest {
  Model model;
  std::string api_key;
  std::string system_prompt;
  std::vector<AgentMessage> messages;
  std::vector<ToolDefinition> tools;
  ThinkingLevel thinking_level = ThinkingLevel::Off;
  std::string session_id;
  std::atomic<bool>* cancel_flag = nullptr;
};

AgentMessage stream_completion(const CompletionRequest& req, const StreamCallbacks& cb);

nlohmann::json build_anthropic_payload(const CompletionRequest& req);
nlohmann::json build_openai_completions_payload(const CompletionRequest& req);
nlohmann::json build_openai_responses_payload(const CompletionRequest& req);
nlohmann::json build_google_payload(const CompletionRequest& req);
