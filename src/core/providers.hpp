#pragma once

#include "core/types.hpp"

#include <atomic>
#include <functional>
#include <map>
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
  std::function<void(const Usage& usage)> on_usage;
  std::function<void(const std::string& id, const std::string& name, const nlohmann::json& args)> on_tool_exec_start;
  std::function<void(const std::string& id, const std::string& name, const nlohmann::json& args,
                     const std::string& partial_text)>
      on_tool_exec_update;
  std::function<void(const std::string& id, const std::string& name, const nlohmann::json& args,
                     const nlohmann::json& result, bool is_error)>
      on_tool_exec_end;
};

struct CompletionRequest {
  Model model;
  std::string api_key;
  std::string system_prompt;
  std::vector<AgentMessage> messages;
  std::vector<ToolDefinition> tools;
  ThinkingLevel thinking_level = ThinkingLevel::Off;
  std::string session_id;
  std::string transport = "auto";
  int timeout_ms = 120000;
  int provider_max_retries = 0;
  int provider_max_retry_delay_ms = 10000;
  std::atomic<bool>* cancel_flag = nullptr;
};

bool is_retryable_http_status(long status_code);
bool cache_warmer_should_warm(const std::string& mode, bool is_streaming);
CompletionRequest cache_warmer_build_request(const CompletionRequest& base);

using CustomStreamHandler = std::function<AgentMessage(const CompletionRequest& req, const StreamCallbacks& cb)>;

void providers_register_custom(const std::string& api_name, CustomStreamHandler handler);
void providers_unregister_custom(const std::string& api_name);

AgentMessage stream_completion(const CompletionRequest& req, const StreamCallbacks& cb);

nlohmann::json build_anthropic_payload(const CompletionRequest& req);
nlohmann::json build_openai_completions_payload(const CompletionRequest& req);
nlohmann::json build_openai_responses_payload(const CompletionRequest& req);
nlohmann::json build_google_payload(const CompletionRequest& req);
nlohmann::json build_bedrock_converse_payload(const CompletionRequest& req);

struct OpenAIStreamState {
  AgentMessage out;
  bool started = false;
  bool text_started = false;
  bool think_started = false;
  bool think_ended = false;
  std::string acc_text;
  std::string acc_think;
  struct TcState {
    std::string id, name, args_str;
    bool started = false;
  };
  std::map<int, TcState> tool_calls;
};

void process_openai_completions_sse_data(const std::string& data, OpenAIStreamState& state, const StreamCallbacks& cb);
void process_openai_responses_sse_data(const std::string& event_type, const std::string& data, OpenAIStreamState& state,
                                       const StreamCallbacks& cb);
void finalize_openai_stream_state(const Model& model, OpenAIStreamState& state, const StreamCallbacks& cb);
