#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

enum class ThinkingLevel { Off, Minimal, Low, Medium, High, XHigh, Max };

[[nodiscard]] constexpr std::string_view thinking_to_string(ThinkingLevel lvl) noexcept {
  switch (lvl) {
    case ThinkingLevel::Off: return "off";
    case ThinkingLevel::Minimal: return "minimal";
    case ThinkingLevel::Low: return "low";
    case ThinkingLevel::Medium: return "medium";
    case ThinkingLevel::High: return "high";
    case ThinkingLevel::XHigh: return "xhigh";
    case ThinkingLevel::Max: return "max";
  }
  std::unreachable();
}

[[nodiscard]] constexpr std::optional<ThinkingLevel> parse_thinking_level(std::string_view s) noexcept {
  if (s == "off") return ThinkingLevel::Off;
  if (s == "minimal") return ThinkingLevel::Minimal;
  if (s == "low") return ThinkingLevel::Low;
  if (s == "medium") return ThinkingLevel::Medium;
  if (s == "high") return ThinkingLevel::High;
  if (s == "xhigh") return ThinkingLevel::XHigh;
  if (s == "max") return ThinkingLevel::Max;
  return std::nullopt;
}

struct ContentBlock {
  std::string type; // "text", "thinking", "image", "toolCall"
  std::string text;
  std::string thinking;
  std::string data;
  std::string mime_type;
  std::string id;
  std::string name;
  nlohmann::json arguments = nlohmann::json::object();
};

[[nodiscard]] inline nlohmann::json content_block_to_json(const ContentBlock& b) {
  if (b.type == "text") return {{"type", "text"}, {"text", b.text}};
  if (b.type == "thinking") return {{"type", "thinking"}, {"thinking", b.thinking}};
  if (b.type == "image") return {{"type", "image"}, {"data", b.data}, {"mimeType", b.mime_type}};
  if (b.type == "toolCall") return {{"type", "toolCall"}, {"id", b.id}, {"name", b.name}, {"arguments", b.arguments}};
  return {{"type", b.type}};
}

[[nodiscard]] inline ContentBlock content_block_from_json(const nlohmann::json& j) {
  ContentBlock b;
  b.type = j.value("type", "text");
  if (b.type == "text") b.text = j.value("text", "");
  else if (b.type == "thinking") b.thinking = j.value("thinking", "");
  else if (b.type == "image") {
    b.data = j.value("data", "");
    b.mime_type = j.value("mimeType", "");
  } else if (b.type == "toolCall") {
    b.id = j.value("id", "");
    b.name = j.value("name", "");
    if (j.contains("arguments") && j["arguments"].is_object()) b.arguments = j["arguments"];
  }
  return b;
}

struct Usage {
  std::int64_t input = 0;
  std::int64_t output = 0;
  std::int64_t cache_read = 0;
  std::int64_t cache_write = 0;
  std::int64_t total_tokens = 0;
  double cost = 0.0;
};

[[nodiscard]] constexpr std::int64_t usage_sum_tokens(const Usage& u) noexcept {
  constexpr std::int64_t MAX_I64 = std::numeric_limits<std::int64_t>::max();
  constexpr std::int64_t MIN_I64 = std::numeric_limits<std::int64_t>::min();
  auto sat_add = [](std::int64_t a, std::int64_t b) noexcept {
    if (b > 0 && a > MAX_I64 - b) return MAX_I64;
    if (b < 0 && a < MIN_I64 - b) return MIN_I64;
    return a + b;
  };
  return sat_add(sat_add(sat_add(u.input, u.output), u.cache_read), u.cache_write);
}

[[nodiscard]] inline nlohmann::json usage_to_json(const Usage& u) {
  return {{"input", u.input},
          {"output", u.output},
          {"cacheRead", u.cache_read},
          {"cacheWrite", u.cache_write},
          {"totalTokens", u.total_tokens > 0 ? u.total_tokens : usage_sum_tokens(u)},
          {"cost", {{"total", u.cost}}}};
}

[[nodiscard]] inline Usage usage_from_json(const nlohmann::json& j) {
  Usage u;
  u.input = j.value("input", std::int64_t{0});
  u.output = j.value("output", std::int64_t{0});
  u.cache_read = j.value("cacheRead", std::int64_t{0});
  u.cache_write = j.value("cacheWrite", std::int64_t{0});
  u.total_tokens = j.value("totalTokens", std::int64_t{0});
  if (j.contains("cost") && j["cost"].is_object()) u.cost = j["cost"].value("total", 0.0);
  else if (j.contains("cost") && j["cost"].is_number()) u.cost = j["cost"].get<double>();
  return u;
}

struct AgentMessage {
  std::string role;
  std::vector<ContentBlock> content;
  std::int64_t timestamp = 0;
  std::string api;
  std::string provider;
  std::string model;
  Usage usage;
  std::string stop_reason;
  std::optional<std::string> error_message;
  std::optional<ThinkingLevel> thinking_level;
  std::string tool_call_id;
  std::string tool_name;
  bool is_error = false;
  nlohmann::json details;
  std::string command;
  std::string output;
  std::optional<int> exit_code;
  bool cancelled = false;
  bool truncated = false;
  std::optional<std::string> full_output_path;
  bool exclude_from_context = false;
  std::string summary;
  std::int64_t tokens_before = 0;
  std::string from_id;
  std::string custom_type;
  bool display = true;
};

[[nodiscard]] inline std::string message_plain_text(const AgentMessage& m) {
  std::string out;
  for (const auto& b : m.content) {
    if (b.type == "text") {
      if (!out.empty()) out += '\n';
      out += b.text;
    }
  }
  if (out.empty() && !m.output.empty()) return m.output;
  if (out.empty() && !m.summary.empty()) return m.summary;
  return out;
}

[[nodiscard]] inline nlohmann::json agent_message_to_json(const AgentMessage& m) {
  nlohmann::json j;
  j["role"] = m.role;
  j["timestamp"] = m.timestamp;
  nlohmann::json arr = nlohmann::json::array();
  for (const auto& c : m.content) arr.push_back(content_block_to_json(c));

  if (m.role == "user") {
    j["content"] = arr;
  } else if (m.role == "assistant") {
    j["content"] = arr;
    if (!m.api.empty()) j["api"] = m.api;
    if (!m.provider.empty()) j["provider"] = m.provider;
    if (!m.model.empty()) j["model"] = m.model;
    j["usage"] = usage_to_json(m.usage);
    if (!m.stop_reason.empty()) j["stopReason"] = m.stop_reason;
    if (m.error_message) j["errorMessage"] = *m.error_message;
    if (m.thinking_level) j["thinkingLevel"] = thinking_to_string(*m.thinking_level);
  } else if (m.role == "toolResult") {
    j["toolCallId"] = m.tool_call_id;
    j["toolName"] = m.tool_name;
    j["content"] = arr;
    j["isError"] = m.is_error;
    if (!m.details.is_null()) j["details"] = m.details;
  } else if (m.role == "bashExecution") {
    j["command"] = m.command;
    j["output"] = m.output;
    if (m.exit_code) j["exitCode"] = *m.exit_code;
    j["cancelled"] = m.cancelled;
    j["truncated"] = m.truncated;
    if (m.full_output_path) j["fullOutputPath"] = *m.full_output_path;
    j["excludeFromContext"] = m.exclude_from_context;
  } else if (m.role == "compactionSummary") {
    j["summary"] = m.summary;
    j["tokensBefore"] = m.tokens_before;
  } else if (m.role == "branchSummary") {
    j["summary"] = m.summary;
    j["fromId"] = m.from_id;
  } else if (m.role == "custom") {
    j["customType"] = m.custom_type;
    j["content"] = arr;
    j["display"] = m.display;
    if (!m.details.is_null()) j["details"] = m.details;
  } else {
    j["content"] = arr;
  }
  return j;
}

[[nodiscard]] inline AgentMessage agent_message_from_json(const nlohmann::json& j) {
  AgentMessage m;
  m.role = j.value("role", "user");
  m.timestamp = j.value("timestamp", std::int64_t{0});
  if (j.contains("content")) {
    if (j["content"].is_string()) {
      m.content.push_back({.type = "text", .text = j["content"].get<std::string>()});
    } else if (j["content"].is_array()) {
      for (const auto& item : j["content"]) {
        m.content.push_back(content_block_from_json(item));
      }
    }
  }
  if (m.role == "assistant") {
    m.api = j.value("api", "");
    m.provider = j.value("provider", "");
    m.model = j.value("model", "");
    if (j.contains("usage") && j["usage"].is_object()) m.usage = usage_from_json(j["usage"]);
    m.stop_reason = j.value("stopReason", "");
    if (j.contains("errorMessage") && j["errorMessage"].is_string())
      m.error_message = j["errorMessage"].get<std::string>();
    if (j.contains("thinkingLevel") && j["thinkingLevel"].is_string())
      m.thinking_level = parse_thinking_level(j["thinkingLevel"].get<std::string>());
  } else if (m.role == "toolResult") {
    m.tool_call_id = j.value("toolCallId", "");
    m.tool_name = j.value("toolName", "");
    m.is_error = j.value("isError", false);
    if (j.contains("details")) m.details = j["details"];
  } else if (m.role == "bashExecution") {
    m.command = j.value("command", "");
    m.output = j.value("output", "");
    if (j.contains("exitCode") && j["exitCode"].is_number_integer()) m.exit_code = j["exitCode"].get<int>();
    m.cancelled = j.value("cancelled", false);
    m.truncated = j.value("truncated", false);
    if (j.contains("fullOutputPath") && j["fullOutputPath"].is_string())
      m.full_output_path = j["fullOutputPath"].get<std::string>();
    m.exclude_from_context = j.value("excludeFromContext", false);
  } else if (m.role == "compactionSummary") {
    m.summary = j.value("summary", "");
    m.tokens_before = j.value("tokensBefore", std::int64_t{0});
  } else if (m.role == "branchSummary") {
    m.summary = j.value("summary", "");
    m.from_id = j.value("fromId", "");
  } else if (m.role == "custom") {
    m.custom_type = j.value("customType", "");
    m.display = j.value("display", true);
    if (j.contains("details")) m.details = j["details"];
  }
  return m;
}

struct ModelCost {
  double input = 0.0;
  double output = 0.0;
  double cache_read = 0.0;
  double cache_write = 0.0;
};

struct Model {
  std::string id;
  std::string name;
  std::string api;
  std::string provider;
  std::string base_url;
  bool reasoning = false;
  std::vector<std::string> input_types = {"text"};
  int context_window = 128000;
  int max_tokens = 16384;
  ModelCost cost;
  std::map<std::string, std::string> headers;
};

[[nodiscard]] inline nlohmann::json model_to_json(const Model& m) {
  return {{"id", m.id},
          {"name", m.name.empty() ? m.id : m.name},
          {"api", m.api},
          {"provider", m.provider},
          {"baseUrl", m.base_url},
          {"reasoning", m.reasoning},
          {"input", m.input_types},
          {"contextWindow", m.context_window},
          {"maxTokens", m.max_tokens},
          {"cost",
           {{"input", m.cost.input},
            {"output", m.cost.output},
            {"cacheRead", m.cost.cache_read},
            {"cacheWrite", m.cost.cache_write}}}};
}

struct ToolDefinition {
  std::string name;
  std::string description;
  nlohmann::json parameters;
};

struct ToolResult {
  std::vector<ContentBlock> content;
  nlohmann::json details;
  bool is_error = false;
};

[[nodiscard]] inline std::string tool_result_plain_text(const ToolResult& r) {
  std::string out;
  for (const auto& b : r.content) {
    if (b.type == "text") {
      if (!out.empty()) out += '\n';
      out += b.text;
    }
  }
  return out;
}

[[nodiscard]] inline nlohmann::json tool_result_to_json(const ToolResult& r) {
  nlohmann::json arr = nlohmann::json::array();
  for (const auto& b : r.content) arr.push_back(content_block_to_json(b));
  nlohmann::json j = {{"content", arr}, {"isError", r.is_error}};
  if (!r.details.is_null()) j["details"] = r.details;
  return j;
}

enum class ExecutionMode { Interactive, Print, Json, Rpc };
enum class TuiMode { Fullscreen, Regular };
enum class QueueMode { All, OneAtATime };
