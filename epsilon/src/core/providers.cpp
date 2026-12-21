#include "core/providers.hpp"
#include "core/http.hpp"
#include "core/json_util.hpp"

#include <algorithm>
#include <cstdlib>
#include <exception>
#include <limits>
#include <map>
#include <mutex>

static void compute_usage_cost(const Model& m, Usage& u) {
  if (u.total_tokens == 0) {
    u.total_tokens = static_cast<std::int64_t>(
        std::min<long double>(std::numeric_limits<std::int64_t>::max(),
                              static_cast<long double>(u.input) + u.output + u.cache_read + u.cache_write));
  }
  u.cost = (static_cast<double>(u.input) * m.cost.input + static_cast<double>(u.output) * m.cost.output +
            static_cast<double>(u.cache_read) * m.cost.cache_read +
            static_cast<double>(u.cache_write) * m.cost.cache_write) /
           1000000.0;
}

static std::string thinking_to_effort(ThinkingLevel lvl) {
  switch (lvl) {
    case ThinkingLevel::Off: return "none";
    case ThinkingLevel::Minimal: return "minimal";
    case ThinkingLevel::Low: return "low";
    case ThinkingLevel::Medium: return "medium";
    case ThinkingLevel::High:
    case ThinkingLevel::XHigh:
    case ThinkingLevel::Max: return "high";
  }
  return "medium";
}

static int thinking_to_budget(ThinkingLevel lvl) {
  switch (lvl) {
    case ThinkingLevel::Off: return 0;
    case ThinkingLevel::Minimal: return 1024;
    case ThinkingLevel::Low: return 4096;
    case ThinkingLevel::Medium: return 10240;
    case ThinkingLevel::High: return 24576;
    case ThinkingLevel::XHigh:
    case ThinkingLevel::Max: return 32768;
  }
  return 0;
}

static AgentMessage make_provider_error(const Model& m, const std::string& err, bool aborted = false) {
  AgentMessage msg;
  msg.role = "assistant";
  msg.api = m.api;
  msg.provider = m.provider;
  msg.model = m.id;
  msg.timestamp = now_ms();
  msg.stop_reason = aborted ? "aborted" : "error";
  msg.error_message = err;
  return msg;
}

nlohmann::json build_anthropic_payload(const CompletionRequest& req) {
  nlohmann::json messages = nlohmann::json::array();
  for (const auto& m : req.messages) {
    if (m.role == "user" || m.role == "custom" || m.role == "bashExecution" || m.role == "compactionSummary" ||
        m.role == "branchSummary") {
      nlohmann::json content = nlohmann::json::array();
      if (m.role == "bashExecution") {
        content.push_back({{"type", "text"}, {"text", "Ran command: " + m.command + "\n" + m.output}});
      } else if (m.role == "compactionSummary" || m.role == "branchSummary") {
        content.push_back({{"type", "text"}, {"text", m.summary}});
      } else {
        for (const auto& b : m.content) {
          if (b.type == "text") content.push_back({{"type", "text"}, {"text", b.text}});
          else if (b.type == "image") {
            content.push_back(
                {{"type", "image"}, {"source", {{"type", "base64"}, {"media_type", b.mime_type}, {"data", b.data}}}});
          }
        }
      }
      if (!content.empty()) messages.push_back({{"role", "user"}, {"content", content}});
    } else if (m.role == "assistant") {
      nlohmann::json content = nlohmann::json::array();
      for (const auto& b : m.content) {
        if (b.type == "text" && !b.text.empty()) content.push_back({{"type", "text"}, {"text", b.text}});
        else if (b.type == "toolCall")
          content.push_back({{"type", "tool_use"}, {"id", b.id}, {"name", b.name}, {"input", b.arguments}});
      }
      if (!content.empty()) messages.push_back({{"role", "assistant"}, {"content", content}});
    } else if (m.role == "toolResult") {
      nlohmann::json tr_content = nlohmann::json::array();
      for (const auto& b : m.content) {
        if (b.type == "text") tr_content.push_back({{"type", "text"}, {"text", b.text}});
        else if (b.type == "image") {
          tr_content.push_back(
              {{"type", "image"}, {"source", {{"type", "base64"}, {"media_type", b.mime_type}, {"data", b.data}}}});
        }
      }
      nlohmann::json block = {
          {"type", "tool_result"}, {"tool_use_id", m.tool_call_id}, {"content", tr_content}, {"is_error", m.is_error}};
      if (!messages.empty() && messages.back()["role"] == "user" && messages.back()["content"].is_array() &&
          !messages.back()["content"].empty() && messages.back()["content"][0].value("type", "") == "tool_result") {
        messages.back()["content"].push_back(block);
      } else {
        messages.push_back({{"role", "user"}, {"content", nlohmann::json::array({block})}});
      }
    }
  }

  nlohmann::json body = {
      {"model", req.model.id}, {"max_tokens", req.model.max_tokens}, {"stream", true}, {"messages", messages}};
  if (!req.system_prompt.empty()) {
    body["system"] = nlohmann::json::array(
        {{{"type", "text"}, {"text", req.system_prompt}, {"cache_control", {{"type", "ephemeral"}}}}});
  }
  if (!req.tools.empty()) {
    nlohmann::json tools = nlohmann::json::array();
    for (const auto& t : req.tools) {
      tools.push_back({{"name", t.name}, {"description", t.description}, {"input_schema", t.parameters}});
    }
    body["tools"] = tools;
  }
  if (req.model.reasoning && req.thinking_level != ThinkingLevel::Off) {
    const int budget = thinking_to_budget(req.thinking_level);
    if (budget > 0) {
      if (budget >= req.model.max_tokens) body["max_tokens"] = budget + 4096;
      body["thinking"] = {{"type", "enabled"}, {"budget_tokens", budget}};
    }
  }
  return body;
}

nlohmann::json build_openai_completions_payload(const CompletionRequest& req) {
  nlohmann::json messages = nlohmann::json::array();
  if (!req.system_prompt.empty()) messages.push_back({{"role", "system"}, {"content", req.system_prompt}});
  for (const auto& m : req.messages) {
    if (m.role == "user" || m.role == "custom" || m.role == "bashExecution" || m.role == "compactionSummary" ||
        m.role == "branchSummary") {
      if (m.role == "bashExecution") {
        messages.push_back({{"role", "user"}, {"content", "Ran command: " + m.command + "\n" + m.output}});
      } else if (m.role == "compactionSummary" || m.role == "branchSummary") {
        messages.push_back({{"role", "user"}, {"content", m.summary}});
      } else {
        const bool has_image =
            std::any_of(m.content.begin(), m.content.end(), [](const ContentBlock& b) { return b.type == "image"; });
        if (!has_image) {
          messages.push_back({{"role", "user"}, {"content", message_plain_text(m)}});
        } else {
          nlohmann::json parts = nlohmann::json::array();
          for (const auto& b : m.content) {
            if (b.type == "text") parts.push_back({{"type", "text"}, {"text", b.text}});
            else if (b.type == "image")
              parts.push_back(
                  {{"type", "image_url"}, {"image_url", {{"url", "data:" + b.mime_type + ";base64," + b.data}}}});
          }
          messages.push_back({{"role", "user"}, {"content", parts}});
        }
      }
    } else if (m.role == "assistant") {
      nlohmann::json msg = {{"role", "assistant"}};
      const std::string txt = message_plain_text(m);
      msg["content"] = txt.empty() ? nlohmann::json(nullptr) : nlohmann::json(txt);
      nlohmann::json tcs = nlohmann::json::array();
      for (const auto& b : m.content) {
        if (b.type == "toolCall") {
          tcs.push_back({{"id", b.id},
                         {"type", "function"},
                         {"function", {{"name", b.name}, {"arguments", b.arguments.dump()}}}});
        }
      }
      if (!tcs.empty()) msg["tool_calls"] = tcs;
      messages.push_back(std::move(msg));
    } else if (m.role == "toolResult") {
      messages.push_back({{"role", "tool"}, {"tool_call_id", m.tool_call_id}, {"content", message_plain_text(m)}});
    }
  }

  nlohmann::json body = {{"model", req.model.id},
                         {"messages", messages},
                         {"stream", true},
                         {"stream_options", {{"include_usage", true}}},
                         {"max_completion_tokens", req.model.max_tokens}};
  if (!req.tools.empty()) {
    nlohmann::json tools = nlohmann::json::array();
    for (const auto& t : req.tools) {
      tools.push_back({{"type", "function"},
                       {"function", {{"name", t.name}, {"description", t.description}, {"parameters", t.parameters}}}});
    }
    body["tools"] = tools;
  }
  if (req.model.reasoning && req.thinking_level != ThinkingLevel::Off) {
    body["reasoning_effort"] = thinking_to_effort(req.thinking_level);
  }
  return body;
}

nlohmann::json build_openai_responses_payload(const CompletionRequest& req) {
  nlohmann::json input = nlohmann::json::array();
  for (const auto& m : req.messages) {
    if (m.role == "user" || m.role == "custom" || m.role == "bashExecution" || m.role == "compactionSummary" ||
        m.role == "branchSummary") {
      nlohmann::json parts = nlohmann::json::array();
      if (m.role == "bashExecution")
        parts.push_back({{"type", "input_text"}, {"text", "Ran command: " + m.command + "\n" + m.output}});
      else if (m.role == "compactionSummary" || m.role == "branchSummary")
        parts.push_back({{"type", "input_text"}, {"text", m.summary}});
      else {
        for (const auto& b : m.content) {
          if (b.type == "text") parts.push_back({{"type", "input_text"}, {"text", b.text}});
          else if (b.type == "image")
            parts.push_back({{"type", "input_image"}, {"image_url", "data:" + b.mime_type + ";base64," + b.data}});
        }
      }
      input.push_back({{"role", "user"}, {"content", parts}});
    } else if (m.role == "assistant") {
      const std::string txt = message_plain_text(m);
      if (!txt.empty()) {
        input.push_back({{"type", "message"},
                         {"role", "assistant"},
                         {"content", nlohmann::json::array({{{"type", "output_text"}, {"text", txt}}})}});
      }
      for (const auto& b : m.content) {
        if (b.type == "toolCall") {
          input.push_back(
              {{"type", "function_call"}, {"call_id", b.id}, {"name", b.name}, {"arguments", b.arguments.dump()}});
        }
      }
    } else if (m.role == "toolResult") {
      input.push_back(
          {{"type", "function_call_output"}, {"call_id", m.tool_call_id}, {"output", message_plain_text(m)}});
    }
  }

  nlohmann::json body = {{"model", req.model.id},
                         {"input", input},
                         {"stream", true},
                         {"store", false},
                         {"max_output_tokens", req.model.max_tokens}};
  if (!req.system_prompt.empty()) body["instructions"] = req.system_prompt;
  if (!req.tools.empty()) {
    nlohmann::json tools = nlohmann::json::array();
    for (const auto& t : req.tools)
      tools.push_back(
          {{"type", "function"}, {"name", t.name}, {"description", t.description}, {"parameters", t.parameters}});
    body["tools"] = tools;
  }
  if (req.model.reasoning && req.thinking_level != ThinkingLevel::Off) {
    body["reasoning"] = {{"effort", thinking_to_effort(req.thinking_level)}, {"summary", "auto"}};
  }
  return body;
}

nlohmann::json build_google_payload(const CompletionRequest& req) {
  nlohmann::json contents = nlohmann::json::array();
  for (const auto& m : req.messages) {
    if (m.role == "user" || m.role == "custom" || m.role == "bashExecution" || m.role == "compactionSummary" ||
        m.role == "branchSummary") {
      nlohmann::json parts = nlohmann::json::array();
      if (m.role == "bashExecution") parts.push_back({{"text", "Ran command: " + m.command + "\n" + m.output}});
      else if (m.role == "compactionSummary" || m.role == "branchSummary") parts.push_back({{"text", m.summary}});
      else {
        for (const auto& b : m.content) {
          if (b.type == "text") parts.push_back({{"text", b.text}});
          else if (b.type == "image") parts.push_back({{"inlineData", {{"mimeType", b.mime_type}, {"data", b.data}}}});
        }
      }
      if (!parts.empty()) contents.push_back({{"role", "user"}, {"parts", parts}});
    } else if (m.role == "assistant") {
      nlohmann::json parts = nlohmann::json::array();
      for (const auto& b : m.content) {
        if (b.type == "text" && !b.text.empty()) parts.push_back({{"text", b.text}});
        else if (b.type == "toolCall") parts.push_back({{"functionCall", {{"name", b.name}, {"args", b.arguments}}}});
      }
      if (!parts.empty()) contents.push_back({{"role", "model"}, {"parts", parts}});
    } else if (m.role == "toolResult") {
      nlohmann::json part = {
          {"functionResponse",
           {{"name", m.tool_name}, {"response", {{"result", message_plain_text(m)}, {"isError", m.is_error}}}}}};
      if (!contents.empty() && contents.back()["role"] == "user" && contents.back()["parts"].is_array() &&
          !contents.back()["parts"].empty() && contents.back()["parts"][0].contains("functionResponse")) {
        contents.back()["parts"].push_back(part);
      } else {
        contents.push_back({{"role", "user"}, {"parts", nlohmann::json::array({part})}});
      }
    }
  }

  nlohmann::json gen_cfg = {{"maxOutputTokens", req.model.max_tokens}};
  if (req.model.reasoning && req.thinking_level != ThinkingLevel::Off) {
    gen_cfg["thinkingConfig"] = {{"includeThoughts", true}, {"thinkingBudget", thinking_to_budget(req.thinking_level)}};
  }
  nlohmann::json body = {{"contents", contents}, {"generationConfig", gen_cfg}};
  if (!req.system_prompt.empty())
    body["systemInstruction"] = {{"parts", nlohmann::json::array({{{"text", req.system_prompt}}})}};
  if (!req.tools.empty()) {
    nlohmann::json decls = nlohmann::json::array();
    for (const auto& t : req.tools)
      decls.push_back({{"name", t.name}, {"description", t.description}, {"parameters", t.parameters}});
    body["tools"] = nlohmann::json::array({{{"functionDeclarations", decls}}});
  }
  return body;
}

static AgentMessage stream_anthropic(const CompletionRequest& req, const StreamCallbacks& cb) {
  std::string base = req.model.base_url.empty() ? "https://api.anthropic.com" : req.model.base_url;
  if (base.back() == '/') base.pop_back();
  const std::string url = base + "/v1/messages";

  std::map<std::string, std::string> headers = req.model.headers;
  headers["Content-Type"] = "application/json";
  headers["x-api-key"] = req.api_key;
  headers["anthropic-version"] = "2023-06-01";
  headers["anthropic-beta"] = "prompt-caching-2024-07-31";

  AgentMessage out;
  out.role = "assistant";
  out.api = req.model.api;
  out.provider = req.model.provider;
  out.model = req.model.id;
  out.timestamp = now_ms();
  out.thinking_level = req.thinking_level;
  out.stop_reason = "stop";

  struct BlockState {
    std::string type, id, name, text, partial_json;
  };
  std::map<int, BlockState> blocks;
  bool started = false;

  std::string err;
  const long status = http_stream_sse(
      url, headers, build_anthropic_payload(req).dump(),
      [&](const SseEvent& ev) {
        if (ev.data.empty() || ev.data == "[DONE]") return;
        try {
          const auto j = nlohmann::json::parse(ev.data);
          const std::string type = j.value("type", ev.event);
          if (type == "message_start") {
            if (!started && cb.on_start) {
              started = true;
              cb.on_start();
            }
            if (j.contains("message") && j["message"].contains("usage")) {
              const auto& u = j["message"]["usage"];
              out.usage.input = u.value("input_tokens", std::int64_t{0});
              out.usage.cache_read = u.value("cache_read_input_tokens", std::int64_t{0});
              out.usage.cache_write = u.value("cache_creation_input_tokens", std::int64_t{0});
              if (cb.on_usage) cb.on_usage(out.usage);
            }
          } else if (type == "content_block_start") {
            const int idx = j.value("index", 0);
            const auto& cbk = j["content_block"];
            const std::string btype = cbk.value("type", "text");
            BlockState st{.type = btype};
            if (btype == "text" && cb.on_text_start) cb.on_text_start(idx);
            else if (btype == "thinking" && cb.on_thinking_start) cb.on_thinking_start(idx);
            else if (btype == "tool_use") {
              st.id = cbk.value("id", generate_short_id());
              st.name = cbk.value("name", "");
              if (cb.on_toolcall_start) cb.on_toolcall_start(idx, st.id, st.name);
            }
            blocks[idx] = std::move(st);
          } else if (type == "content_block_delta") {
            const int idx = j.value("index", 0);
            const auto& d = j["delta"];
            const std::string dtype = d.value("type", "");
            auto& st = blocks[idx];
            if (dtype == "text_delta") {
              const std::string t = d.value("text", "");
              st.text += t;
              if (cb.on_text_delta) cb.on_text_delta(idx, t);
            } else if (dtype == "thinking_delta") {
              const std::string t = d.value("thinking", "");
              st.text += t;
              if (cb.on_thinking_delta) cb.on_thinking_delta(idx, t);
            } else if (dtype == "input_json_delta") {
              const std::string pj = d.value("partial_json", "");
              st.partial_json += pj;
              if (cb.on_toolcall_delta) cb.on_toolcall_delta(idx, pj);
            }
          } else if (type == "content_block_stop") {
            const int idx = j.value("index", 0);
            if (auto it = blocks.find(idx); it != blocks.end()) {
              const auto& st = it->second;
              if (st.type == "text") {
                out.content.push_back({.type = "text", .text = st.text});
                if (cb.on_text_end) cb.on_text_end(idx, st.text);
              } else if (st.type == "thinking") {
                out.content.push_back({.type = "thinking", .thinking = st.text});
                if (cb.on_thinking_end) cb.on_thinking_end(idx, st.text);
              } else if (st.type == "tool_use") {
                nlohmann::json args = nlohmann::json::object();
                if (!st.partial_json.empty()) {
                  try {
                    args = nlohmann::json::parse(st.partial_json);
                  } catch (const nlohmann::json::exception&) {}
                }
                ContentBlock tc{.type = "toolCall", .id = st.id, .name = st.name, .arguments = args};
                out.content.push_back(tc);
                if (cb.on_toolcall_end) cb.on_toolcall_end(idx, tc);
              }
            }
          } else if (type == "message_delta") {
            if (j.contains("delta") && j["delta"].contains("stop_reason") && j["delta"]["stop_reason"].is_string()) {
              const std::string sr = j["delta"]["stop_reason"].get<std::string>();
              out.stop_reason = (sr == "tool_use") ? "toolUse" : (sr == "max_tokens" ? "length" : "stop");
            }
            if (j.contains("usage") && j["usage"].is_object()) {
              out.usage.output = j["usage"].value("output_tokens", out.usage.output);
              if (cb.on_usage) cb.on_usage(out.usage);
            }
          } else if (type == "error") {
            out.stop_reason = "error";
            out.error_message = j.contains("error") ? j["error"].dump() : ev.data;
          }
        } catch (const nlohmann::json::exception&) {}
      },
      err, req.cancel_flag);

  if (req.cancel_flag && req.cancel_flag->load()) return make_provider_error(req.model, "Aborted", true);
  if (!err.empty() || status >= 400)
    return make_provider_error(req.model, err.empty() ? ("HTTP " + std::to_string(status)) : err);
  compute_usage_cost(req.model, out.usage);
  return out;
}

void process_openai_completions_sse_data(const std::string& data, OpenAIStreamState& state, const StreamCallbacks& cb) {
  if (data.empty() || data == "[DONE]") return;
  try {
    const auto j = nlohmann::json::parse(data);
    if (!state.started) {
      state.started = true;
      if (cb.on_start) cb.on_start();
    }
    if (j.contains("usage") && j["usage"].is_object()) {
      state.out.usage.input = j["usage"].value("prompt_tokens", std::int64_t{0});
      state.out.usage.output = j["usage"].value("completion_tokens", std::int64_t{0});
      state.out.usage.total_tokens = j["usage"].value("total_tokens", std::int64_t{0});
      if (cb.on_usage) cb.on_usage(state.out.usage);
    }
    if (!j.contains("choices") || !j["choices"].is_array() || j["choices"].empty()) return;
    const auto& ch = j["choices"][0];
    if (ch.contains("delta") && ch["delta"].is_object()) {
      const auto& d = ch["delta"];
      std::string think_delta;
      if (d.contains("reasoning_content") && d["reasoning_content"].is_string()) {
        think_delta = d["reasoning_content"].get<std::string>();
      } else if (d.contains("reasoning") && d["reasoning"].is_string()) {
        think_delta = d["reasoning"].get<std::string>();
      }
      if (!think_delta.empty()) {
        if (!state.think_started) {
          state.think_started = true;
          if (cb.on_thinking_start) cb.on_thinking_start(0);
        }
        state.acc_think += think_delta;
        if (cb.on_thinking_delta) cb.on_thinking_delta(0, think_delta);
      }
      if (d.contains("content") && d["content"].is_string()) {
        const std::string t = d["content"].get<std::string>();
        if (state.think_started && !state.think_ended) {
          state.think_ended = true;
          if (cb.on_thinking_end) cb.on_thinking_end(0, state.acc_think);
        }
        if (!state.text_started) {
          state.text_started = true;
          if (cb.on_text_start) cb.on_text_start(0);
        }
        state.acc_text += t;
        if (cb.on_text_delta) cb.on_text_delta(0, t);
      }
      if (d.contains("tool_calls") && d["tool_calls"].is_array()) {
        for (const auto& tc : d["tool_calls"]) {
          const int idx = tc.value("index", 0);
          auto& st = state.tool_calls[idx];
          if (tc.contains("id") && tc["id"].is_string()) st.id = tc["id"].get<std::string>();
          if (tc.contains("function") && tc["function"].is_object()) {
            const auto& fn = tc["function"];
            if (fn.contains("name") && fn["name"].is_string()) st.name += fn["name"].get<std::string>();
            if (!st.started && !st.name.empty()) {
              st.started = true;
              if (st.id.empty()) st.id = generate_short_id();
              if (cb.on_toolcall_start) cb.on_toolcall_start(idx + 1, st.id, st.name);
            }
            if (fn.contains("arguments") && fn["arguments"].is_string()) {
              const std::string frag = fn["arguments"].get<std::string>();
              st.args_str += frag;
              if (cb.on_toolcall_delta) cb.on_toolcall_delta(idx + 1, frag);
            }
          }
        }
      }
    }
    if (ch.contains("finish_reason") && ch["finish_reason"].is_string()) {
      const std::string fr = ch["finish_reason"].get<std::string>();
      state.out.stop_reason = (fr == "tool_calls") ? "toolUse" : (fr == "length" ? "length" : "stop");
    }
  } catch (const nlohmann::json::exception&) {}
}

void process_openai_responses_sse_data(const std::string& event_type, const std::string& data, OpenAIStreamState& state,
                                       const StreamCallbacks& cb) {
  if (data.empty() || data == "[DONE]") return;
  try {
    const auto j = nlohmann::json::parse(data);
    const std::string type = j.value("type", event_type);
    if (!state.started) {
      state.started = true;
      if (cb.on_start) cb.on_start();
    }
    if (type == "response.reasoning_summary_text.delta" || type == "response.reasoning_text.delta") {
      const std::string d = j.value("delta", "");
      if (!d.empty()) {
        if (!state.think_started) {
          state.think_started = true;
          if (cb.on_thinking_start) cb.on_thinking_start(0);
        }
        state.acc_think += d;
        if (cb.on_thinking_delta) cb.on_thinking_delta(0, d);
      }
    } else if (type == "response.reasoning_summary_text.done" || type == "response.reasoning_text.done") {
      if (state.think_started && !state.think_ended) {
        state.think_ended = true;
        if (cb.on_thinking_end) cb.on_thinking_end(0, state.acc_think);
      }
    } else if (type == "response.output_text.delta") {
      const std::string d = j.value("delta", "");
      if (!state.text_started) {
        state.text_started = true;
        if (cb.on_text_start) cb.on_text_start(0);
      }
      state.acc_text += d;
      if (cb.on_text_delta) cb.on_text_delta(0, d);
    } else if (type == "response.output_item.added" && j.contains("item")) {
      const auto& item = j["item"];
      const int idx = j.value("output_index", 0);
      if (item.value("type", "") == "function_call") {
        OpenAIStreamState::TcState st{
            .id = item.value("call_id", generate_short_id()), .name = item.value("name", ""), .started = true};
        state.tool_calls[idx] = st;
        if (cb.on_toolcall_start) cb.on_toolcall_start(idx, st.id, st.name);
      }
    } else if (type == "response.function_call_arguments.delta") {
      const int idx = j.value("output_index", 0);
      const std::string d = j.value("delta", "");
      state.tool_calls[idx].args_str += d;
      if (cb.on_toolcall_delta) cb.on_toolcall_delta(idx, d);
    } else if (type == "response.function_call_arguments.done") {
      const int idx = j.value("output_index", 0);
      if (j.contains("arguments") && j["arguments"].is_string())
        state.tool_calls[idx].args_str = j["arguments"].get<std::string>();
    } else if (type == "response.completed" && j.contains("response")) {
      const auto& resp = j["response"];
      if (resp.contains("usage") && resp["usage"].is_object()) {
        state.out.usage.input = resp["usage"].value("input_tokens", std::int64_t{0});
        state.out.usage.output = resp["usage"].value("output_tokens", std::int64_t{0});
        state.out.usage.total_tokens = resp["usage"].value("total_tokens", std::int64_t{0});
        if (cb.on_usage) cb.on_usage(state.out.usage);
      }
    } else if (type == "response.failed") {
      state.out.stop_reason = "error";
      state.out.error_message = j.dump();
    }
  } catch (const nlohmann::json::exception&) {}
}

void finalize_openai_stream_state(const Model& model, OpenAIStreamState& state, const StreamCallbacks& cb) {
  if (state.think_started) {
    if (!state.think_ended) {
      state.think_ended = true;
      if (cb.on_thinking_end) cb.on_thinking_end(0, state.acc_think);
    }
    state.out.content.push_back({.type = "thinking", .thinking = state.acc_think});
  }
  if (state.text_started) {
    state.out.content.push_back({.type = "text", .text = state.acc_text});
    if (cb.on_text_end) cb.on_text_end(0, state.acc_text);
  }
  if (!state.tool_calls.empty()) {
    if (model.api == "openai-responses") state.out.stop_reason = "toolUse";
    for (const auto& [idx, st] : state.tool_calls) {
      nlohmann::json args = nlohmann::json::object();
      if (!st.args_str.empty()) {
        try {
          args = nlohmann::json::parse(st.args_str);
        } catch (const nlohmann::json::exception&) {}
      }
      ContentBlock b{.type = "toolCall", .id = st.id, .name = st.name, .arguments = args};
      state.out.content.push_back(b);
      if (cb.on_toolcall_end) cb.on_toolcall_end(idx + (model.api == "openai-completions" ? 1 : 0), b);
    }
  }
  compute_usage_cost(model, state.out.usage);
}

static AgentMessage stream_openai_completions(const CompletionRequest& req, const StreamCallbacks& cb) {
  std::string base = req.model.base_url.empty() ? "https://api.openai.com/v1" : req.model.base_url;
  if (base.back() == '/') base.pop_back();
  const std::string url = base + "/chat/completions";

  std::map<std::string, std::string> headers = req.model.headers;
  headers["Content-Type"] = "application/json";
  headers["Authorization"] = "Bearer " + req.api_key;

  OpenAIStreamState state;
  state.out.role = "assistant";
  state.out.api = req.model.api;
  state.out.provider = req.model.provider;
  state.out.model = req.model.id;
  state.out.timestamp = now_ms();
  state.out.thinking_level = req.thinking_level;
  state.out.stop_reason = "stop";

  std::string err;
  const long status = http_stream_sse(
      url, headers, build_openai_completions_payload(req).dump(),
      [&](const SseEvent& ev) { process_openai_completions_sse_data(ev.data, state, cb); }, err, req.cancel_flag);

  if (req.cancel_flag && req.cancel_flag->load()) return make_provider_error(req.model, "Aborted", true);
  if (!err.empty() || status >= 400)
    return make_provider_error(req.model, err.empty() ? ("HTTP " + std::to_string(status)) : err);

  finalize_openai_stream_state(req.model, state, cb);
  return state.out;
}

static AgentMessage stream_openai_responses(const CompletionRequest& req, const StreamCallbacks& cb) {
  std::string base = req.model.base_url.empty() ? "https://api.openai.com/v1" : req.model.base_url;
  if (base.back() == '/') base.pop_back();
  const std::string url = base + "/responses";

  std::map<std::string, std::string> headers = req.model.headers;
  headers["Content-Type"] = "application/json";
  headers["Authorization"] = "Bearer " + req.api_key;

  OpenAIStreamState state;
  state.out.role = "assistant";
  state.out.api = req.model.api;
  state.out.provider = req.model.provider;
  state.out.model = req.model.id;
  state.out.timestamp = now_ms();
  state.out.thinking_level = req.thinking_level;
  state.out.stop_reason = "stop";

  std::string err;
  long status = 0;
  if (req.transport == "websocket" || req.transport == "websocket-cached") {
    const bool cached = (req.transport == "websocket-cached");
    status = http_stream_ws(
        url, headers, build_openai_responses_payload(req).dump(),
        [&](const std::string& msg) { process_openai_responses_sse_data("", msg, state, cb); }, err, req.cancel_flag,
        std::max(1, req.timeout_ms / 1000), cached);
  } else {
    status = http_stream_sse(
        url, headers, build_openai_responses_payload(req).dump(),
        [&](const SseEvent& ev) { process_openai_responses_sse_data(ev.event, ev.data, state, cb); }, err,
        req.cancel_flag, std::max(1, req.timeout_ms / 1000));
  }

  if (req.cancel_flag && req.cancel_flag->load()) return make_provider_error(req.model, "Aborted", true);
  if (!err.empty() || status >= 400)
    return make_provider_error(req.model, err.empty() ? ("HTTP " + std::to_string(status)) : err);

  finalize_openai_stream_state(req.model, state, cb);
  return state.out;
}

static AgentMessage stream_google(const CompletionRequest& req, const StreamCallbacks& cb) {
  std::string base =
      req.model.base_url.empty() ? "https://generativelanguage.googleapis.com/v1beta" : req.model.base_url;
  if (base.back() == '/') base.pop_back();
  const std::string url = base + "/models/" + req.model.id + ":streamGenerateContent?alt=sse&key=" + req.api_key;

  std::map<std::string, std::string> headers = req.model.headers;
  headers["Content-Type"] = "application/json";

  AgentMessage out;
  out.role = "assistant";
  out.api = req.model.api;
  out.provider = req.model.provider;
  out.model = req.model.id;
  out.timestamp = now_ms();
  out.thinking_level = req.thinking_level;
  out.stop_reason = "stop";

  bool started = false, text_started = false, thinking_started = false;
  std::string acc_text, acc_thinking;
  std::vector<ContentBlock> tool_calls;

  std::string err;
  const long status = http_stream_sse(
      url, headers, build_google_payload(req).dump(),
      [&](const SseEvent& ev) {
        if (ev.data.empty()) return;
        try {
          const auto j = nlohmann::json::parse(ev.data);
          if (!started) {
            started = true;
            if (cb.on_start) cb.on_start();
          }
          if (j.contains("usageMetadata") && j["usageMetadata"].is_object()) {
            const auto& u = j["usageMetadata"];
            out.usage.input = u.value("promptTokenCount", std::int64_t{0});
            out.usage.output = u.value("candidatesTokenCount", std::int64_t{0});
            out.usage.cache_read = u.value("cachedContentTokenCount", std::int64_t{0});
            out.usage.total_tokens = u.value("totalTokenCount", std::int64_t{0});
            if (cb.on_usage) cb.on_usage(out.usage);
          }
          if (!j.contains("candidates") || !j["candidates"].is_array() || j["candidates"].empty()) return;
          const auto& cand = j["candidates"][0];
          if (cand.contains("content") && cand["content"].contains("parts")) {
            for (const auto& part : cand["content"]["parts"]) {
              const bool is_thought = part.value("thought", false);
              if (part.contains("text") && part["text"].is_string()) {
                const std::string t = part["text"].get<std::string>();
                if (is_thought) {
                  if (!thinking_started) {
                    thinking_started = true;
                    if (cb.on_thinking_start) cb.on_thinking_start(0);
                  }
                  acc_thinking += t;
                  if (cb.on_thinking_delta) cb.on_thinking_delta(0, t);
                } else {
                  if (!text_started) {
                    text_started = true;
                    if (cb.on_text_start) cb.on_text_start(1);
                  }
                  acc_text += t;
                  if (cb.on_text_delta) cb.on_text_delta(1, t);
                }
              } else if (part.contains("functionCall") && part["functionCall"].is_object()) {
                const auto& fc = part["functionCall"];
                const std::string id = "call_" + generate_short_id();
                const std::string name = fc.value("name", "");
                const nlohmann::json args = fc.contains("args") ? fc["args"] : nlohmann::json::object();
                const int idx = 2 + static_cast<int>(tool_calls.size());
                if (cb.on_toolcall_start) cb.on_toolcall_start(idx, id, name);
                ContentBlock b{.type = "toolCall", .id = id, .name = name, .arguments = args};
                tool_calls.push_back(b);
                if (cb.on_toolcall_end) cb.on_toolcall_end(idx, b);
              }
            }
          }
          if (cand.contains("finishReason") && cand["finishReason"].is_string() &&
              cand["finishReason"].get<std::string>() == "MAX_TOKENS") {
            out.stop_reason = "length";
          }
        } catch (const nlohmann::json::exception&) {}
      },
      err, req.cancel_flag);

  if (req.cancel_flag && req.cancel_flag->load()) return make_provider_error(req.model, "Aborted", true);
  if (!err.empty() || status >= 400)
    return make_provider_error(req.model, err.empty() ? ("HTTP " + std::to_string(status)) : err);

  if (thinking_started) {
    out.content.push_back({.type = "thinking", .thinking = acc_thinking});
    if (cb.on_thinking_end) cb.on_thinking_end(0, acc_thinking);
  }
  if (text_started) {
    out.content.push_back({.type = "text", .text = acc_text});
    if (cb.on_text_end) cb.on_text_end(1, acc_text);
  }
  if (!tool_calls.empty()) {
    out.stop_reason = "toolUse";
    for (auto& tc : tool_calls) out.content.push_back(std::move(tc));
  }
  compute_usage_cost(req.model, out.usage);
  return out;
}

namespace {

std::mutex& custom_providers_mutex() {
  static std::mutex m;
  return m;
}

std::map<std::string, CustomStreamHandler>& custom_providers_map() {
  static std::map<std::string, CustomStreamHandler> m;
  return m;
}

} // namespace

void providers_register_custom(const std::string& api_name, CustomStreamHandler handler) {
  std::lock_guard<std::mutex> lock(custom_providers_mutex());
  custom_providers_map()[api_name] = std::move(handler);
}

void providers_unregister_custom(const std::string& api_name) {
  std::lock_guard<std::mutex> lock(custom_providers_mutex());
  custom_providers_map().erase(api_name);
}

nlohmann::json build_bedrock_converse_payload(const CompletionRequest& req) {
  nlohmann::json messages = nlohmann::json::array();
  for (const auto& m : req.messages) {
    if (m.role == "user") {
      nlohmann::json content = nlohmann::json::array();
      for (const auto& b : m.content) {
        if (b.type == "text" && !b.text.empty()) {
          content.push_back({{"text", b.text}});
        }
      }
      if (!content.empty()) messages.push_back({{"role", "user"}, {"content", std::move(content)}});
    } else if (m.role == "assistant") {
      nlohmann::json content = nlohmann::json::array();
      for (const auto& b : m.content) {
        if (b.type == "text" && !b.text.empty()) {
          content.push_back({{"text", b.text}});
        } else if (b.type == "toolCall") {
          content.push_back({{"toolUse",
                              {{"toolUseId", b.id},
                               {"name", b.name},
                               {"input", b.arguments.is_object() ? b.arguments : nlohmann::json::object()}}}});
        }
      }
      if (!content.empty()) messages.push_back({{"role", "assistant"}, {"content", std::move(content)}});
    } else if (m.role == "toolResult") {
      nlohmann::json res_content = nlohmann::json::array();
      std::string txt;
      for (const auto& b : m.content) {
        if (b.type == "text" && !b.text.empty()) {
          if (!txt.empty()) txt += '\n';
          txt += b.text;
        }
      }
      res_content.push_back({{"text", txt.empty() ? "(empty)" : txt}});
      messages.push_back({{"role", "user"},
                          {"content", nlohmann::json::array({{{"toolResult",
                                                               {{"toolUseId", m.tool_call_id},
                                                                {"content", res_content},
                                                                {"status", m.is_error ? "error" : "success"}}}}})}});
    }
  }

  nlohmann::json payload = {{"messages", std::move(messages)},
                            {"inferenceConfig", {{"maxTokens", std::min(req.model.max_tokens, 8192)}}}};
  if (!req.system_prompt.empty()) {
    payload["system"] = nlohmann::json::array({{{"text", req.system_prompt}}});
  }
  if (!req.tools.empty()) {
    nlohmann::json tools = nlohmann::json::array();
    for (const auto& t : req.tools) {
      tools.push_back({{"toolSpec",
                        {{"name", t.name},
                         {"description", t.description},
                         {"inputSchema",
                          {{"json", t.parameters.is_object() ? t.parameters : nlohmann::json{{"type", "object"}}}}}}}});
    }
    payload["toolConfig"] = {{"tools", std::move(tools)}};
  }
  return payload;
}

static AgentMessage stream_azure_openai_responses(const CompletionRequest& req, const StreamCallbacks& cb) {
  std::string base = req.model.base_url;
  if (base.empty()) {
    if (const char* res = std::getenv("AZURE_OPENAI_RESOURCE_NAME"); res && *res) {
      base = "https://" + std::string(res) + ".openai.azure.com";
    }
  }
  if (base.empty())
    return make_provider_error(req.model, "Missing baseUrl or AZURE_OPENAI_RESOURCE_NAME for Azure OpenAI");
  while (!base.empty() && base.back() == '/') base.pop_back();
  const char* ver_env = std::getenv("AZURE_OPENAI_API_VERSION");
  const std::string api_ver = (ver_env && *ver_env) ? std::string(ver_env) : "preview";
  const std::string url = (base.find("/openai") != std::string::npos)
                              ? (base + "/v1/responses?api-version=" + api_ver)
                              : (base + "/openai/v1/responses?api-version=" + api_ver);

  std::map<std::string, std::string> headers = req.model.headers;
  headers["Content-Type"] = "application/json";
  headers["api-key"] = req.api_key;

  OpenAIStreamState state;
  state.out.role = "assistant";
  state.out.api = req.model.api;
  state.out.provider = req.model.provider;
  state.out.model = req.model.id;
  state.out.timestamp = now_ms();
  state.out.thinking_level = req.thinking_level;
  state.out.stop_reason = "stop";

  std::string err;
  long status = 0;
  if (req.transport == "websocket" || req.transport == "websocket-cached") {
    const bool cached = (req.transport == "websocket-cached");
    status = http_stream_ws(
        url, headers, build_openai_responses_payload(req).dump(),
        [&](const std::string& msg) { process_openai_responses_sse_data("", msg, state, cb); }, err, req.cancel_flag,
        std::max(1, req.timeout_ms / 1000), cached);
  } else {
    status = http_stream_sse(
        url, headers, build_openai_responses_payload(req).dump(),
        [&](const SseEvent& ev) { process_openai_responses_sse_data(ev.event, ev.data, state, cb); }, err,
        req.cancel_flag, std::max(1, req.timeout_ms / 1000));
  }
  if (req.cancel_flag && req.cancel_flag->load()) return make_provider_error(req.model, "Aborted", true);
  if (!err.empty() || status >= 400)
    return make_provider_error(req.model, err.empty() ? ("HTTP " + std::to_string(status)) : err);
  finalize_openai_stream_state(req.model, state, cb);
  return state.out;
}

static AgentMessage stream_openai_codex_responses(const CompletionRequest& req, const StreamCallbacks& cb) {
  std::string base = req.model.base_url.empty() ? "https://chatgpt.com/backend-api" : req.model.base_url;
  while (!base.empty() && base.back() == '/') base.pop_back();
  const std::string url = base + "/codex/responses";

  std::map<std::string, std::string> headers = req.model.headers;
  headers["Content-Type"] = "application/json";
  headers["Authorization"] = "Bearer " + req.api_key;
  headers["originator"] = "pi";
  headers["OpenAI-Beta"] = "responses=experimental";

  nlohmann::json payload = build_openai_responses_payload(req);
  payload["store"] = false;

  OpenAIStreamState state;
  state.out.role = "assistant";
  state.out.api = req.model.api;
  state.out.provider = req.model.provider;
  state.out.model = req.model.id;
  state.out.timestamp = now_ms();
  state.out.thinking_level = req.thinking_level;
  state.out.stop_reason = "stop";

  std::string err;
  const long status = http_stream_sse(
      url, headers, payload.dump(),
      [&](const SseEvent& ev) { process_openai_responses_sse_data(ev.event, ev.data, state, cb); }, err,
      req.cancel_flag);
  if (req.cancel_flag && req.cancel_flag->load()) return make_provider_error(req.model, "Aborted", true);
  if (!err.empty() || status >= 400)
    return make_provider_error(req.model, err.empty() ? ("HTTP " + std::to_string(status)) : err);
  finalize_openai_stream_state(req.model, state, cb);
  return state.out;
}

static AgentMessage stream_mistral_conversations(const CompletionRequest& req, const StreamCallbacks& cb) {
  std::string base = req.model.base_url.empty() ? "https://api.mistral.ai/v1" : req.model.base_url;
  while (!base.empty() && base.back() == '/') base.pop_back();
  const std::string url = base + "/chat/completions";

  std::map<std::string, std::string> headers = req.model.headers;
  headers["Content-Type"] = "application/json";
  headers["Authorization"] = "Bearer " + req.api_key;

  OpenAIStreamState state;
  state.out.role = "assistant";
  state.out.api = req.model.api;
  state.out.provider = req.model.provider;
  state.out.model = req.model.id;
  state.out.timestamp = now_ms();
  state.out.thinking_level = req.thinking_level;
  state.out.stop_reason = "stop";

  std::string err;
  const long status = http_stream_sse(
      url, headers, build_openai_completions_payload(req).dump(),
      [&](const SseEvent& ev) { process_openai_completions_sse_data(ev.data, state, cb); }, err, req.cancel_flag);
  if (req.cancel_flag && req.cancel_flag->load()) return make_provider_error(req.model, "Aborted", true);
  if (!err.empty() || status >= 400)
    return make_provider_error(req.model, err.empty() ? ("HTTP " + std::to_string(status)) : err);
  finalize_openai_stream_state(req.model, state, cb);
  return state.out;
}

static AgentMessage stream_google_bearer(const CompletionRequest& req, const StreamCallbacks& cb, bool is_cli) {
  std::string url = req.model.base_url;
  if (url.empty()) {
    if (is_cli) {
      url = "https://cloudcode-pa.googleapis.com/v1internal:streamGenerateContent?alt=sse";
    } else {
      const char* loc_env = std::getenv("GOOGLE_CLOUD_LOCATION");
      const char* proj_env = std::getenv("GOOGLE_CLOUD_PROJECT");
      const std::string loc = (loc_env && *loc_env) ? std::string(loc_env) : "us-central1";
      const std::string proj = (proj_env && *proj_env) ? std::string(proj_env) : "";
      if (proj.empty())
        return make_provider_error(req.model, "Missing GOOGLE_CLOUD_PROJECT or baseUrl for google-vertex");
      url = "https://" + loc + "-aiplatform.googleapis.com/v1/projects/" + proj + "/locations/" + loc +
            "/publishers/google/models/" + req.model.id + ":streamGenerateContent?alt=sse";
    }
  }

  std::map<std::string, std::string> headers = req.model.headers;
  headers["Content-Type"] = "application/json";
  headers["Authorization"] = "Bearer " + req.api_key;

  nlohmann::json body = build_google_payload(req);
  if (is_cli) {
    body = {{"model", req.model.id}, {"request", std::move(body)}};
    if (const char* proj_env = std::getenv("GOOGLE_CLOUD_PROJECT"); proj_env && *proj_env) {
      body["project"] = std::string(proj_env);
    }
  }

  AgentMessage out;
  out.role = "assistant";
  out.api = req.model.api;
  out.provider = req.model.provider;
  out.model = req.model.id;
  out.timestamp = now_ms();
  out.thinking_level = req.thinking_level;
  out.stop_reason = "stop";

  bool started = false, text_started = false;
  std::string acc_text;
  std::string err;
  const long status = http_stream_sse(
      url, headers, body.dump(),
      [&](const SseEvent& ev) {
        if (ev.data.empty()) return;
        try {
          auto j = nlohmann::json::parse(ev.data);
          if (j.contains("response") && j["response"].is_object()) j = j["response"];
          if (!started) {
            started = true;
            if (cb.on_start) cb.on_start();
          }
          if (j.contains("candidates") && j["candidates"].is_array() && !j["candidates"].empty()) {
            const auto& cand = j["candidates"][0];
            if (cand.contains("content") && cand["content"].contains("parts")) {
              for (const auto& part : cand["content"]["parts"]) {
                if (part.contains("text") && part["text"].is_string() && !part.value("thought", false)) {
                  const std::string t = part["text"].get<std::string>();
                  if (!text_started) {
                    text_started = true;
                    if (cb.on_text_start) cb.on_text_start(0);
                  }
                  acc_text += t;
                  if (cb.on_text_delta) cb.on_text_delta(0, t);
                }
              }
            }
          }
        } catch (const nlohmann::json::exception&) {}
      },
      err, req.cancel_flag);
  if (req.cancel_flag && req.cancel_flag->load()) return make_provider_error(req.model, "Aborted", true);
  if (!err.empty() || status >= 400)
    return make_provider_error(req.model, err.empty() ? ("HTTP " + std::to_string(status)) : err);
  if (text_started) {
    out.content.push_back({.type = "text", .text = acc_text});
    if (cb.on_text_end) cb.on_text_end(0, acc_text);
  }
  compute_usage_cost(req.model, out.usage);
  return out;
}

static AgentMessage stream_bedrock_converse(const CompletionRequest& req, const StreamCallbacks& cb) {
  const char* reg_env = std::getenv("AWS_REGION");
  const std::string region = (reg_env && *reg_env) ? std::string(reg_env) : "us-east-1";
  std::string base =
      req.model.base_url.empty() ? ("https://bedrock-runtime." + region + ".amazonaws.com") : req.model.base_url;
  while (!base.empty() && base.back() == '/') base.pop_back();
  const std::string url = base + "/model/" + req.model.id + "/converse";

  std::map<std::string, std::string> headers = req.model.headers;
  headers["Content-Type"] = "application/json";
  if (!req.api_key.empty()) headers["Authorization"] = "Bearer " + req.api_key;

  const auto resp = http_request("POST", url, headers, build_bedrock_converse_payload(req).dump(), 120);
  if (!resp.error.empty() || resp.status_code >= 400) {
    return make_provider_error(req.model,
                               !resp.error.empty() ? resp.error : ("HTTP " + std::to_string(resp.status_code)));
  }

  AgentMessage out;
  out.role = "assistant";
  out.api = req.model.api;
  out.provider = req.model.provider;
  out.model = req.model.id;
  out.timestamp = now_ms();
  out.thinking_level = req.thinking_level;
  out.stop_reason = "stop";
  try {
    const auto j = nlohmann::json::parse(resp.body);
    if (cb.on_start) cb.on_start();
    if (j.contains("output") && j["output"].contains("message") && j["output"]["message"].contains("content")) {
      for (const auto& block : j["output"]["message"]["content"]) {
        if (block.contains("text") && block["text"].is_string()) {
          const std::string t = block["text"].get<std::string>();
          if (cb.on_text_start) cb.on_text_start(0);
          if (cb.on_text_delta) cb.on_text_delta(0, t);
          if (cb.on_text_end) cb.on_text_end(0, t);
          out.content.push_back({.type = "text", .text = t});
        } else if (block.contains("toolUse") && block["toolUse"].is_object()) {
          const auto& tu = block["toolUse"];
          ContentBlock b{
              .type = "toolCall",
              .id = tu.value("toolUseId", generate_short_id()),
              .name = tu.value("name", ""),
              .arguments = tu.contains("input") ? tu["input"] : nlohmann::json::object(),
          };
          out.content.push_back(b);
          out.stop_reason = "toolUse";
        }
      }
    }
    if (j.contains("usage") && j["usage"].is_object()) {
      out.usage.input = j["usage"].value("inputTokens", std::int64_t{0});
      out.usage.output = j["usage"].value("outputTokens", std::int64_t{0});
      out.usage.cache_read = j["usage"].value("cacheReadInputTokens", std::int64_t{0});
      out.usage.cache_write = j["usage"].value("cacheWriteInputTokens", std::int64_t{0});
      if (cb.on_usage) cb.on_usage(out.usage);
    }
  } catch (const std::exception& e) {
    return make_provider_error(req.model, e.what());
  }
  compute_usage_cost(req.model, out.usage);
  return out;
}

bool is_retryable_http_status(long status_code) {
  return status_code == 408 || status_code == 429 || status_code == 500 || status_code == 502 || status_code == 503 ||
         status_code == 504;
}

bool cache_warmer_should_warm(const std::string& mode, bool is_streaming) {
  if (mode == "streaming") return is_streaming;
  if (mode == "idle") return !is_streaming;
  return false;
}

CompletionRequest cache_warmer_build_request(const CompletionRequest& base) {
  CompletionRequest warm = base;
  warm.model.max_tokens = 1;
  warm.thinking_level = ThinkingLevel::Off;
  return warm;
}

AgentMessage stream_completion(const CompletionRequest& req, const StreamCallbacks& cb) {
  CustomStreamHandler custom;
  {
    std::lock_guard<std::mutex> lock(custom_providers_mutex());
    if (auto it = custom_providers_map().find(req.model.api); it != custom_providers_map().end()) custom = it->second;
  }
  if (custom) return custom(req, cb);
  if (req.model.api == "anthropic-messages") return stream_anthropic(req, cb);
  if (req.model.api == "openai-completions") return stream_openai_completions(req, cb);
  if (req.model.api == "openai-responses") return stream_openai_responses(req, cb);
  if (req.model.api == "azure-openai-responses") return stream_azure_openai_responses(req, cb);
  if (req.model.api == "openai-codex-responses") return stream_openai_codex_responses(req, cb);
  if (req.model.api == "mistral-conversations") return stream_mistral_conversations(req, cb);
  if (req.model.api == "google-generative-ai") return stream_google(req, cb);
  if (req.model.api == "google-vertex") return stream_google_bearer(req, cb, false);
  if (req.model.api == "google-gemini-cli") return stream_google_bearer(req, cb, true);
  if (req.model.api == "bedrock-converse-stream") return stream_bedrock_converse(req, cb);
  return make_provider_error(req.model, "Unsupported model API: " + req.model.api);
}
