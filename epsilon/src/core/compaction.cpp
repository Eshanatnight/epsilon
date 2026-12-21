#include "core/compaction.hpp"
#include "core/providers.hpp"

#include <algorithm>
#include <limits>
#include <numeric>
#include <set>
#include <sstream>
#include <utility>

static void collect_files(const std::vector<SessionEntry>& entries, std::set<std::string>& read_files,
                          std::set<std::string>& modified_files) {
  for (const auto& e : entries) {
    if (e.type == "compaction") {
      for (const auto& f : e.read_files) read_files.insert(f);
      for (const auto& f : e.modified_files) modified_files.insert(f);
    } else if (e.type == "message" && e.message && e.message->role == "assistant") {
      for (const auto& b : e.message->content) {
        if (b.type == "toolCall" && b.arguments.contains("path") && b.arguments["path"].is_string()) {
          const std::string p = b.arguments["path"].get<std::string>();
          if (b.name == "read") read_files.insert(p);
          else if (b.name == "write" || b.name == "edit") modified_files.insert(p);
        }
      }
    }
  }
  for (const auto& f : modified_files) read_files.erase(f);
}

static bool is_valid_cut_point(const SessionEntry& e) {
  if (e.type == "branch_summary" || e.type == "custom_message") return true;
  if (e.type == "message" && e.message) return e.message->role != "toolResult";
  return false;
}

std::int64_t calculate_context_tokens(const Usage& usage) {
  if (usage.total_tokens > 0) return usage.total_tokens;
  return static_cast<std::int64_t>(std::min<long double>(
      std::numeric_limits<std::int64_t>::max(),
      static_cast<long double>(usage.input) + usage.output + usage.cache_read + usage.cache_write));
}

std::int64_t estimate_message_tokens(const AgentMessage& msg) {
  std::int64_t chars = 0;
  for (const auto& b : msg.content) {
    if (b.type == "text") chars += static_cast<std::int64_t>(b.text.size());
    else if (b.type == "thinking") chars += static_cast<std::int64_t>(b.thinking.size());
    else if (b.type == "image") chars += 4800;
    else if (b.type == "toolCall") chars += static_cast<std::int64_t>(b.name.size() + b.arguments.dump().size());
  }
  chars += static_cast<std::int64_t>(msg.output.size() + msg.summary.size());
  return std::max<std::int64_t>(1, (chars + 3) / 4);
}

std::int64_t estimate_context_tokens(const std::vector<AgentMessage>& messages) {
  for (std::size_t i = messages.size(); i > 0; --i) {
    const auto& m = messages[i - 1];
    if (m.role == "assistant" && m.stop_reason != "aborted" && m.stop_reason != "error") {
      const std::int64_t usage_tokens = calculate_context_tokens(m.usage);
      if (usage_tokens > 0) {
        std::int64_t trailing = 0;
        for (std::size_t j = i; j < messages.size(); ++j) {
          trailing += estimate_message_tokens(messages[j]);
        }
        return usage_tokens + trailing;
      }
    }
  }
  return std::accumulate(messages.begin(), messages.end(), std::int64_t{0},
                         [](std::int64_t acc, const AgentMessage& m) { return acc + estimate_message_tokens(m); });
}

std::int64_t estimate_session_context_tokens(const SessionState& session) {
  const auto path = session_branch_path(session);
  std::optional<std::size_t> latest_invalidating_idx;
  std::optional<std::size_t> last_valid_assistant_idx;
  for (std::size_t i = 0; i < path.size(); ++i) {
    const auto& e = path[i];
    if (e.type == "compaction" || e.type == "context_edit") {
      latest_invalidating_idx = i;
    } else if (e.type == "message" && e.message && e.message->role == "assistant" &&
               e.message->stop_reason != "aborted" && e.message->stop_reason != "error" &&
               calculate_context_tokens(e.message->usage) > 0) {
      last_valid_assistant_idx = i;
    }
  }

  const auto sctx = session_build_context(session);
  if (last_valid_assistant_idx && (!latest_invalidating_idx || *last_valid_assistant_idx > *latest_invalidating_idx)) {
    return estimate_context_tokens(sctx.messages);
  }
  return std::accumulate(sctx.messages.begin(), sctx.messages.end(), std::int64_t{0},
                         [](std::int64_t acc, const AgentMessage& m) { return acc + estimate_message_tokens(m); });
}

bool should_compact(std::int64_t context_tokens, int context_window, const CompactionSettings& settings) {
  return settings.enabled && context_window > 0 &&
         context_tokens > static_cast<std::int64_t>(context_window) - settings.reserve_tokens;
}

std::string serialize_conversation(const std::vector<AgentMessage>& messages) {
  std::ostringstream oss;
  for (const auto& m : messages) {
    if (m.role == "user") {
      oss << "[User]: " << message_plain_text(m) << "\n\n";
    } else if (m.role == "assistant") {
      const std::string txt = message_plain_text(m);
      if (!txt.empty()) oss << "[Assistant]: " << txt << "\n\n";
      std::vector<std::string> calls;
      for (const auto& b : m.content)
        if (b.type == "toolCall") calls.push_back(b.name + "(" + b.arguments.dump() + ")");
      if (!calls.empty()) {
        oss << "[Assistant tool calls]: ";
        for (std::size_t i = 0; i < calls.size(); ++i) {
          if (i > 0) oss << "; ";
          oss << calls[i];
        }
        oss << "\n\n";
      }
    } else if (m.role == "toolResult") {
      std::string txt = message_plain_text(m);
      if (txt.size() > 2000) txt = txt.substr(0, 2000) + "... [truncated]";
      oss << "[Tool result (" << m.tool_name << ")]: " << txt << "\n\n";
    } else if (m.role == "bashExecution") {
      oss << "[Bash (" << m.command << ")]: " << m.output << "\n\n";
    } else if (m.role == "compactionSummary" || m.role == "branchSummary") {
      oss << "[Previous Summary]: " << m.summary << "\n\n";
    }
  }
  return oss.str();
}

std::pair<SessionState, CompactionResult> compact_session(
    SessionState session, const Model& model, const std::string& api_key, const std::string& custom_instructions,
    const CompactionSettings& settings, std::atomic<bool>* cancel_flag, const CompactionCompletionFn& completion_fn) {
  CompactionResult res;
  res.tokens_before = estimate_session_context_tokens(session);

  const auto path = session_branch_path(session);
  if (path.empty()) {
    res.error = "Nothing to compact";
    return {std::move(session), res};
  }

  std::int64_t kept_tokens = 0;
  std::size_t cut_idx = 0;
  for (std::size_t idx = path.size(); idx > 0; --idx) {
    const std::size_t i = idx - 1;
    const std::int64_t t = path[i].message ? estimate_message_tokens(*path[i].message) : 0;
    if (kept_tokens + t > settings.keep_recent_tokens && is_valid_cut_point(path[i])) {
      cut_idx = i;
      break;
    }
    kept_tokens += t;
  }

  std::vector<AgentMessage> to_summarize;
  for (std::size_t i = 0; i < cut_idx; ++i) {
    if (path[i].message) to_summarize.push_back(*path[i].message);
    else if (path[i].type == "compaction") {
      AgentMessage cm;
      cm.role = "compactionSummary";
      cm.summary = path[i].summary;
      to_summarize.push_back(std::move(cm));
    }
  }
  if (to_summarize.empty()) {
    cut_idx = path.size() > 1 ? path.size() - 1 : 0;
    for (std::size_t i = 0; i < cut_idx; ++i)
      if (path[i].message) to_summarize.push_back(*path[i].message);
  }

  std::set<std::string> read_set, mod_set;
  collect_files(path, read_set, mod_set);
  res.read_files.assign(read_set.begin(), read_set.end());
  res.modified_files.assign(mod_set.begin(), mod_set.end());

  const std::string serialized = serialize_conversation(to_summarize);
  if (serialized.empty()) {
    res.error = "Nothing to summarize";
    return {std::move(session), res};
  }

  std::ostringstream prompt;
  prompt << "Summarize the following coding session conversation so work can continue seamlessly.\n"
         << "Use this exact Markdown structure:\n"
         << "## Goal\n## Constraints & Preferences\n## Progress\n### Done\n### In Progress\n### Blocked\n"
         << "## Key Decisions\n## Next Steps\n## Critical Context\n\n";
  if (!custom_instructions.empty()) prompt << "Additional instructions: " << custom_instructions << "\n\n";
  prompt << "<conversation>\n" << serialized << "</conversation>";

  AgentMessage user_msg;
  user_msg.role = "user";
  user_msg.content.push_back({.type = "text", .text = prompt.str()});

  CompletionRequest req;
  req.model = model;
  req.api_key = api_key;
  req.system_prompt = "You are a precise technical summarizer. Output only the structured Markdown summary.";
  req.messages = {user_msg};
  req.thinking_level = ThinkingLevel::Off;
  req.cancel_flag = cancel_flag;

  const AgentMessage resp = completion_fn ? completion_fn(req) : stream_completion(req, {});
  if (resp.stop_reason == "error" || resp.stop_reason == "aborted") {
    res.error = resp.error_message.value_or("Compaction summarization failed");
    return {std::move(session), res};
  }

  std::string summary = message_plain_text(resp);
  if (!res.read_files.empty()) {
    summary += "\n\n<read-files>\n";
    for (const auto& f : res.read_files) summary += f + "\n";
    summary += "</read-files>";
  }
  if (!res.modified_files.empty()) {
    summary += "\n\n<modified-files>\n";
    for (const auto& f : res.modified_files) summary += f + "\n";
    summary += "</modified-files>";
  }

  std::string first_kept_id = (cut_idx < path.size()) ? path[cut_idx].id : "";
  session =
      session_append_compaction(session, summary, first_kept_id, res.tokens_before, res.read_files, res.modified_files);
  if (first_kept_id.empty()) first_kept_id = session.leaf_id.value_or("");

  res.success = true;
  res.summary = summary;
  res.first_kept_entry_id = first_kept_id;
  res.estimated_tokens_after = estimate_session_context_tokens(session);
  return {std::move(session), res};
}
