#include "core/session.hpp"
#include "core/http.hpp"
#include "core/json_util.hpp"
#include "core/process.hpp"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <map>
#include <sstream>

static std::string html_escape(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s) {
    switch (c) {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      case '"': out += "&quot;"; break;
      default: out.push_back(c); break;
    }
  }
  return out;
}

static std::string safe_filename_timestamp(const std::string& iso) {
  std::string out = iso;
  for (char& c : out)
    if (c == ':' || c == '.') c = '-';
  return out;
}

static void session_write_line(const SessionState& state, const nlohmann::json& j) {
  if (!state.persist || state.session_file.empty()) return;
  std::ofstream ofs(state.session_file, std::ios::app);
  if (ofs) ofs << j.dump() << '\n';
}

static void session_rewrite_all(const SessionState& state) {
  if (!state.persist || state.session_file.empty()) return;
  std::error_code ec;
  if (state.session_file.has_parent_path()) {
    std::filesystem::create_directories(state.session_file.parent_path(), ec);
  }
  std::ofstream ofs(state.session_file, std::ios::trunc);
  if (!ofs) return;
  ofs << session_header_to_json(state.header).dump() << '\n';
  for (const auto& e : state.entries) ofs << e.raw.dump() << '\n';
}

static const SessionEntry* find_entry_by_id(const SessionState& state, const std::string& id) {
  for (const auto& e : state.entries) {
    if (e.id == id) return &e;
  }
  return nullptr;
}

static SessionState append_entry(SessionState state, SessionEntry entry) {
  entry.id = generate_short_id(state.used_ids);
  state.used_ids.insert(entry.id);
  entry.parent_id = state.leaf_id;
  entry.timestamp = now_iso8601();
  entry.raw["type"] = entry.type;
  entry.raw["id"] = entry.id;
  entry.raw["parentId"] = entry.parent_id ? nlohmann::json(*entry.parent_id) : nlohmann::json(nullptr);
  entry.raw["timestamp"] = entry.timestamp;

  state.leaf_id = entry.id;
  session_write_line(state, entry.raw);
  state.entries.push_back(std::move(entry));
  return state;
}

nlohmann::json session_header_to_json(const SessionHeader& h) {
  nlohmann::json j = {
      {"type", "session"}, {"version", h.version}, {"id", h.id}, {"timestamp", h.timestamp}, {"cwd", h.cwd}};
  if (h.parent_session) j["parentSession"] = *h.parent_session;
  return j;
}

SessionHeader session_header_from_json(const nlohmann::json& j) {
  SessionHeader h;
  h.type = j.value("type", "session");
  h.version = j.value("version", 3);
  h.id = j.value("id", generate_uuid_v4());
  h.timestamp = j.value("timestamp", now_iso8601());
  h.cwd = j.value("cwd", "");
  if (j.contains("parentSession") && j["parentSession"].is_string()) {
    h.parent_session = j["parentSession"].get<std::string>();
  }
  return h;
}

std::string encode_cwd_dir(const std::string& cwd) {
  std::string s = cwd;
  while (!s.empty() && (s.front() == '/' || s.front() == '\\')) s.erase(s.begin());
  for (char& c : s)
    if (c == '/' || c == '\\' || c == ':') c = '-';
  return "--" + s + "--";
}

SessionState session_create(const std::filesystem::path& agent_dir, const std::string& cwd,
                            const std::optional<std::filesystem::path>& session_dir_override, bool persist,
                            const std::optional<std::string>& parent_session,
                            const std::optional<std::string>& explicit_id) {
  SessionState st;
  st.agent_dir = agent_dir;
  st.cwd = cwd;
  st.persist = persist;
  if (session_dir_override) {
    st.session_dir = *session_dir_override;
  } else if (const char* env_dir = std::getenv("PI_CODING_AGENT_SESSION_DIR"); env_dir && *env_dir) {
    st.session_dir = std::filesystem::path(env_dir);
  } else {
    st.session_dir = agent_dir / "sessions" / encode_cwd_dir(cwd);
  }

  st.header.type = "session";
  st.header.version = 3;
  st.header.id = explicit_id.value_or(generate_uuid_v4());
  st.header.timestamp = now_iso8601();
  st.header.cwd = cwd;
  st.header.parent_session = parent_session;

  if (st.persist) {
    std::error_code ec;
    std::filesystem::create_directories(st.session_dir, ec);
    st.session_file = st.session_dir / (safe_filename_timestamp(st.header.timestamp) + "_" + st.header.id + ".jsonl");
    session_rewrite_all(st);
  }
  return st;
}

std::optional<SessionState> session_load_file(const std::filesystem::path& agent_dir, const std::filesystem::path& path,
                                              bool persist) {
  std::ifstream ifs(path);
  if (!ifs) return std::nullopt;

  SessionState st;
  st.agent_dir = agent_dir;
  st.persist = persist;
  st.session_file = path;

  bool has_hdr = false;
  std::string last_id;
  std::string line;
  while (std::getline(ifs, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.empty()) continue;
    try {
      const auto j = nlohmann::json::parse(line);
      const std::string type = j.value("type", "");
      if (type == "session") {
        st.header = session_header_from_json(j);
        has_hdr = true;
        continue;
      }
      SessionEntry e;
      e.type = type;
      e.id = (j.contains("id") && j["id"].is_string()) ? j["id"].get<std::string>() : generate_short_id(st.used_ids);
      st.used_ids.insert(e.id);
      if (j.contains("parentId") && j["parentId"].is_string()) e.parent_id = j["parentId"].get<std::string>();
      else if (st.header.version < 2 && !last_id.empty()) e.parent_id = last_id;
      e.timestamp = j.value("timestamp", now_iso8601());
      e.raw = j;
      e.raw["id"] = e.id;
      e.raw["parentId"] = e.parent_id ? nlohmann::json(*e.parent_id) : nlohmann::json(nullptr);

      if (type == "message" && j.contains("message") && j["message"].is_object()) {
        auto msg = agent_message_from_json(j["message"]);
        if (msg.role == "hookMessage") msg.role = "custom";
        e.message = std::move(msg);
      } else if (type == "model_change") {
        e.provider = j.value("provider", "");
        e.model_id = j.value("modelId", "");
      } else if (type == "thinking_level_change") {
        e.thinking_level = j.value("thinkingLevel", "off");
      } else if (type == "session_info") {
        e.session_name = j.value("name", "");
        st.session_name = e.session_name;
      } else if (type == "compaction") {
        e.summary = j.value("summary", "");
        e.first_kept_entry_id = j.value("firstKeptEntryId", "");
        e.tokens_before = j.value("tokensBefore", std::int64_t{0});
        if (j.contains("details") && j["details"].is_object()) {
          if (j["details"].contains("readFiles") && j["details"]["readFiles"].is_array()) {
            for (const auto& f : j["details"]["readFiles"])
              if (f.is_string()) e.read_files.push_back(f.get<std::string>());
          }
          if (j["details"].contains("modifiedFiles") && j["details"]["modifiedFiles"].is_array()) {
            for (const auto& f : j["details"]["modifiedFiles"])
              if (f.is_string()) e.modified_files.push_back(f.get<std::string>());
          }
        }
      } else if (type == "branch_summary") {
        e.from_id = j.value("fromId", "");
        e.summary = j.value("summary", "");
      } else if (type == "context_edit") {
        e.target_id = j.value("targetId", "");
        if (j.contains("replacement") && j["replacement"].is_object() && j["replacement"].contains("content")) {
          e.replacement_content = j["replacement"]["content"].get<std::string>();
        }
      } else if (type == "label") {
        e.target_id = j.value("targetId", "");
        if (j.contains("label") && j["label"].is_string()) e.label_text = j["label"].get<std::string>();
      } else if (type == "custom_message") {
        AgentMessage cm;
        cm.role = "custom";
        cm.custom_type = j.value("customType", "");
        cm.display = j.value("display", true);
        if (j.contains("content") && j["content"].is_string()) {
          cm.content.push_back({.type = "text", .text = j["content"].get<std::string>()});
        }
        e.message = std::move(cm);
      }

      last_id = e.id;
      st.entries.push_back(std::move(e));
    } catch (const nlohmann::json::exception&) {}
  }

  if (!has_hdr) return std::nullopt;
  st.header.version = 3;
  st.cwd = st.header.cwd;
  st.session_dir = agent_dir / "sessions" / encode_cwd_dir(st.cwd);
  st.leaf_id = last_id.empty() ? std::nullopt : std::optional<std::string>(last_id);
  return st;
}

std::optional<SessionState> session_import_file(const std::filesystem::path& agent_dir,
                                                const std::filesystem::path& source_path, bool persist) {
  auto loaded = session_load_file(agent_dir, source_path, persist);
  if (!loaded) return std::nullopt;
  if (loaded->persist) {
    std::error_code ec;
    std::filesystem::create_directories(loaded->session_dir, ec);
    loaded->session_file =
        loaded->session_dir / (safe_filename_timestamp(loaded->header.timestamp) + "_" + loaded->header.id + ".jsonl");
    session_rewrite_all(*loaded);
  }
  return loaded;
}

std::optional<std::filesystem::path> session_find_latest_for_cwd(const std::filesystem::path& agent_dir,
                                                                 const std::string& cwd) {
  const std::filesystem::path dir = agent_dir / "sessions" / encode_cwd_dir(cwd);
  std::error_code ec;
  if (!std::filesystem::exists(dir, ec) || !std::filesystem::is_directory(dir, ec)) return std::nullopt;
  std::filesystem::path best;
  std::filesystem::file_time_type best_time{};
  for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
    if (entry.path().extension() == ".jsonl") {
      const auto t = entry.last_write_time(ec);
      if (best.empty() || t > best_time) {
        best = entry.path();
        best_time = t;
      }
    }
  }
  return best.empty() ? std::nullopt : std::optional<std::filesystem::path>(best);
}

std::vector<SessionInfoSummary> session_list(const SessionState& state, bool all_dirs) {
  std::vector<SessionInfoSummary> out;
  std::error_code ec;
  std::vector<std::filesystem::path> dirs;
  if (all_dirs) {
    const std::filesystem::path root = state.agent_dir / "sessions";
    if (std::filesystem::exists(root, ec)) {
      for (const auto& d : std::filesystem::directory_iterator(root, ec)) {
        if (d.is_directory(ec)) dirs.push_back(d.path());
      }
    }
  } else {
    dirs.push_back(state.session_dir);
  }

  for (const auto& d : dirs) {
    if (!std::filesystem::exists(d, ec)) continue;
    for (const auto& f : std::filesystem::directory_iterator(d, ec)) {
      if (f.path().extension() != ".jsonl") continue;
      std::ifstream ifs(f.path());
      if (!ifs) continue;
      SessionInfoSummary info;
      info.path = f.path().string();
      std::string line;
      while (std::getline(ifs, line)) {
        if (line.empty()) continue;
        try {
          const auto j = nlohmann::json::parse(line);
          const std::string type = j.value("type", "");
          if (type == "session") {
            info.id = j.value("id", "");
            info.cwd = j.value("cwd", "");
            info.timestamp = j.value("timestamp", "");
          } else if (type == "session_info") {
            info.name = j.value("name", "");
          } else if (type == "message") {
            ++info.message_count;
            if (info.first_message.empty() && j.contains("message")) {
              const auto m = agent_message_from_json(j["message"]);
              if (m.role == "user") info.first_message = message_plain_text(m);
            }
          }
        } catch (const nlohmann::json::exception&) {}
      }
      if (!info.id.empty()) out.push_back(std::move(info));
    }
  }
  std::ranges::sort(out,
                    [](const SessionInfoSummary& a, const SessionInfoSummary& b) { return a.timestamp > b.timestamp; });
  return out;
}

SessionState session_append_message(const SessionState& state, const AgentMessage& msg) {
  SessionEntry e;
  e.type = "message";
  e.message = msg;
  e.raw = {{"message", agent_message_to_json(msg)}};
  return append_entry(state, std::move(e));
}

SessionState session_append_model_change(const SessionState& state, const std::string& provider,
                                         const std::string& model_id) {
  SessionEntry e;
  e.type = "model_change";
  e.provider = provider;
  e.model_id = model_id;
  e.raw = {{"provider", provider}, {"modelId", model_id}};
  return append_entry(state, std::move(e));
}

SessionState session_append_thinking_level_change(const SessionState& state, ThinkingLevel lvl) {
  SessionEntry e;
  e.type = "thinking_level_change";
  e.thinking_level = thinking_to_string(lvl);
  e.raw = {{"thinkingLevel", e.thinking_level}};
  return append_entry(state, std::move(e));
}

SessionState session_append_compaction(const SessionState& state, const std::string& summary,
                                       const std::string& first_kept_entry_id, std::int64_t tokens_before,
                                       const std::vector<std::string>& read_files,
                                       const std::vector<std::string>& modified_files) {
  SessionEntry e;
  e.type = "compaction";
  e.summary = summary;
  e.first_kept_entry_id = first_kept_entry_id;
  e.tokens_before = tokens_before;
  e.read_files = read_files;
  e.modified_files = modified_files;
  e.raw = {{"summary", summary},
           {"firstKeptEntryId", first_kept_entry_id},
           {"tokensBefore", tokens_before},
           {"details", {{"readFiles", read_files}, {"modifiedFiles", modified_files}}}};
  return append_entry(state, std::move(e));
}

SessionState session_append_branch_summary(const SessionState& state, const std::string& from_id,
                                           const std::string& summary, const std::vector<std::string>& read_files,
                                           const std::vector<std::string>& modified_files) {
  SessionEntry e;
  e.type = "branch_summary";
  e.from_id = from_id;
  e.summary = summary;
  e.read_files = read_files;
  e.modified_files = modified_files;
  e.raw = {{"fromId", from_id},
           {"summary", summary},
           {"details", {{"readFiles", read_files}, {"modifiedFiles", modified_files}}}};
  return append_entry(state, std::move(e));
}

SessionState session_append_session_info(const SessionState& state, const std::string& name) {
  SessionState next = state;
  next.session_name = name;
  SessionEntry e;
  e.type = "session_info";
  e.session_name = name;
  e.raw = {{"name", name}};
  return append_entry(std::move(next), std::move(e));
}

SessionState session_append_label(const SessionState& state, const std::string& target_id,
                                  const std::optional<std::string>& label) {
  SessionEntry e;
  e.type = "label";
  e.target_id = target_id;
  e.label_text = label;
  e.raw = {{"targetId", target_id}};
  if (label) e.raw["label"] = *label;
  return append_entry(state, std::move(e));
}

SessionState session_append_context_edit(const SessionState& state, const std::string& target_id,
                                         const std::optional<std::string>& replacement) {
  SessionEntry e;
  e.type = "context_edit";
  e.target_id = target_id;
  e.replacement_content = replacement;
  e.raw = {{"targetId", target_id},
           {"replacement", replacement ? nlohmann::json{{"content", *replacement}} : nlohmann::json(nullptr)}};
  return append_entry(state, std::move(e));
}

SessionState session_append_custom(const SessionState& state, const std::string& custom_type,
                                   const nlohmann::json& data) {
  SessionEntry e;
  e.type = "custom";
  e.raw = {{"customType", custom_type}, {"data", data}};
  return append_entry(state, std::move(e));
}

std::optional<nlohmann::json> session_latest_custom_data(const SessionState& state, const std::string& custom_type) {
  for (auto it = state.entries.rbegin(); it != state.entries.rend(); ++it) {
    if (it->type == "custom" && it->raw.value("customType", "") == custom_type && it->raw.contains("data")) {
      return it->raw["data"];
    }
  }
  return std::nullopt;
}

std::pair<SessionState, bool> session_branch_to(const SessionState& state, const std::string& entry_id) {
  if (!find_entry_by_id(state, entry_id)) return {state, false};
  SessionState next = state;
  next.leaf_id = entry_id;
  return {std::move(next), true};
}

std::vector<SessionEntry> session_branch_path(const SessionState& state) {
  std::vector<SessionEntry> path;
  if (!state.leaf_id) return path;
  std::string cur = *state.leaf_id;
  std::set<std::string> seen;
  while (!cur.empty() && !seen.contains(cur)) {
    seen.insert(cur);
    const SessionEntry* e = find_entry_by_id(state, cur);
    if (!e) break;
    path.push_back(*e);
    cur = e->parent_id.value_or("");
  }
  std::reverse(path.begin(), path.end());
  return path;
}

std::vector<SessionTreeNode> session_get_tree(const SessionState& state) {
  std::map<std::string, std::vector<SessionEntry>> children_map;
  std::vector<SessionEntry> roots;
  for (const auto& e : state.entries) {
    if (!e.parent_id) roots.push_back(e);
    else children_map[*e.parent_id].push_back(e);
  }
  std::function<SessionTreeNode(const SessionEntry&)> build_node = [&](const SessionEntry& e) {
    SessionTreeNode node{.entry = e};
    if (auto it = children_map.find(e.id); it != children_map.end()) {
      for (const auto& ch : it->second) node.children.push_back(build_node(ch));
    }
    return node;
  };
  std::vector<SessionTreeNode> tree;
  for (const auto& r : roots) tree.push_back(build_node(r));
  return tree;
}

std::map<std::string, std::string> session_entry_labels(const SessionState& state) {
  std::map<std::string, std::string> labels;
  for (const auto& e : state.entries) {
    if (e.type == "label" && !e.target_id.empty()) {
      if (e.label_text && !e.label_text->empty()) labels[e.target_id] = *e.label_text;
      else labels.erase(e.target_id);
    }
  }
  return labels;
}

std::vector<SessionEntry> session_filter_tree_entries(const SessionState& state, const std::string& filter_mode) {
  const auto labels = session_entry_labels(state);
  std::vector<SessionEntry> out;
  for (const auto& e : state.entries) {
    if (filter_mode == "all") {
      out.push_back(e);
      continue;
    }
    if (filter_mode == "labeled-only") {
      if (labels.contains(e.id)) out.push_back(e);
      continue;
    }
    if (filter_mode == "user-only") {
      if (e.type == "message" && e.message && e.message->role == "user") out.push_back(e);
      continue;
    }
    if (filter_mode == "no-tools") {
      if (e.type == "message" && e.message && e.message->role != "toolResult") out.push_back(e);
      else if (e.type == "compaction" || e.type == "branch_summary" || e.type == "custom_message") out.push_back(e);
      continue;
    }
    // "default"
    if (e.type == "message" || e.type == "compaction" || e.type == "branch_summary" || e.type == "custom_message") {
      out.push_back(e);
    }
  }
  return out;
}

std::vector<std::pair<std::string, std::string>> session_get_fork_messages(const SessionState& state) {
  std::vector<std::pair<std::string, std::string>> out;
  for (const auto& e : state.entries) {
    if (e.type == "message" && e.message && e.message->role == "user") {
      out.emplace_back(e.id, message_plain_text(*e.message));
    }
  }
  return out;
}

std::optional<std::pair<SessionState, std::string>> session_fork_from(const SessionState& state,
                                                                      const std::string& entry_id) {
  const SessionEntry* target = find_entry_by_id(state, entry_id);
  if (!target) return std::nullopt;
  std::string out_text;
  if (target->type == "message" && target->message) out_text = message_plain_text(*target->message);

  std::vector<SessionEntry> kept;
  std::string cur = target->parent_id.value_or("");
  std::set<std::string> seen;
  while (!cur.empty() && !seen.contains(cur)) {
    seen.insert(cur);
    const SessionEntry* e = find_entry_by_id(state, cur);
    if (!e) break;
    kept.push_back(*e);
    cur = e->parent_id.value_or("");
  }
  std::reverse(kept.begin(), kept.end());

  const std::optional<std::string> parent =
      state.session_file.empty() ? std::nullopt : std::optional<std::string>(state.session_file.string());
  SessionState next = session_create(state.agent_dir, state.cwd, state.session_dir, state.persist, parent);
  for (const auto& k : kept) {
    next.used_ids.insert(k.id);
    next.entries.push_back(k);
    next.leaf_id = k.id;
  }
  session_rewrite_all(next);
  return std::make_pair(std::move(next), std::move(out_text));
}

SessionState session_clone_current(const SessionState& state) {
  const auto path = session_branch_path(state);
  const std::optional<std::string> parent =
      state.session_file.empty() ? std::nullopt : std::optional<std::string>(state.session_file.string());
  SessionState next = session_create(state.agent_dir, state.cwd, state.session_dir, state.persist, parent);
  for (const auto& e : path) {
    next.used_ids.insert(e.id);
    next.entries.push_back(e);
    next.leaf_id = e.id;
  }
  session_rewrite_all(next);
  return next;
}

bool session_export_jsonl(const SessionState& state, const std::filesystem::path& output_path) {
  std::error_code ec;
  if (output_path.has_parent_path()) std::filesystem::create_directories(output_path.parent_path(), ec);
  std::ofstream ofs(output_path, std::ios::trunc);
  if (!ofs) return false;
  ofs << session_header_to_json(state.header).dump() << '\n';
  for (const auto& e : state.entries) ofs << e.raw.dump() << '\n';
  return true;
}

bool session_export_html(const SessionState& state, const std::optional<std::filesystem::path>& output_path,
                         std::string& out_written_path) {
  const std::filesystem::path dest = output_path.value_or(
      std::filesystem::path(state.cwd) /
      ("epsilon-session-" + state.header.id.substr(0, std::min<std::size_t>(8, state.header.id.size())) + ".html"));
  std::error_code ec;
  if (dest.has_parent_path()) std::filesystem::create_directories(dest.parent_path(), ec);
  std::ofstream ofs(dest, std::ios::trunc);
  if (!ofs) return false;

  const auto ctx = session_build_context(state);
  ofs << "<!DOCTYPE html>\n<html lang=\"en\">\n<head>\n<meta charset=\"UTF-8\">\n"
      << "<title>Epsilon Session " << html_escape(state.header.id) << "</title>\n"
      << "<style>body{font-family:system-ui,sans-serif;max-width:900px;margin:2rem auto;padding:0 1rem;background:#111;color:#eee;}"
      << ".msg{border:1px solid #333;border-radius:8px;padding:1rem;margin:1rem 0;background:#1b1b1b;}"
      << ".role{font-weight:700;margin-bottom:.5rem;color:#7dd3fc;}"
      << "pre{white-space:pre-wrap;word-break:break-word;background:#0d0d0d;padding:.75rem;border-radius:6px;}</style>\n"
      << "</head>\n<body>\n<h1>Session "
      << html_escape(state.session_name.empty() ? state.header.id : state.session_name) << "</h1>\n"
      << "<p>CWD: " << html_escape(state.header.cwd) << " | Timestamp: " << html_escape(state.header.timestamp)
      << "</p>\n";

  for (const auto& m : ctx.messages) {
    ofs << "<div class=\"msg\"><div class=\"role\">" << html_escape(m.role) << "</div><pre>"
        << html_escape(message_plain_text(m)) << "</pre></div>\n";
  }
  ofs << "</body>\n</html>\n";
  out_written_path = dest.string();
  return true;
}

std::string session_resolve_share_destination(const std::string& configured_dest, const std::string& radius_token) {
  if (configured_dest == "radius") return "radius";
  if (configured_dest == "gist") return "gist";
  return !radius_token.empty() ? "radius" : "gist";
}

std::pair<bool, std::string> session_share(const SessionState& state, const std::string& destination,
                                           const std::string& radius_token_arg) {
  const std::filesystem::path tmp_html =
      std::filesystem::temp_directory_path() /
      ("epsilon-share-" + state.header.id.substr(0, std::min<std::size_t>(8, state.header.id.size())) + ".html");
  std::string written;
  if (!session_export_html(state, tmp_html, written)) return {false, "Failed to export session HTML for sharing"};

  std::string radius_token = radius_token_arg;
  if (radius_token.empty()) {
    if (const char* v = std::getenv("PI_RADIUS_TOKEN"); v && *v) radius_token = v;
    else if (const char* v2 = std::getenv("RADIUS_TOKEN"); v2 && *v2) radius_token = v2;
  }

  const std::string dest = session_resolve_share_destination(destination, radius_token);
  if (dest == "radius") {
    if (radius_token.empty()) return {false, "Radius sharing requires PI_RADIUS_TOKEN or RADIUS_TOKEN"};
    std::ifstream ifs(written);
    std::ostringstream oss;
    if (ifs) oss << ifs.rdbuf();
    const char* url_env = std::getenv("PI_RADIUS_URL");
    const std::string endpoint = (url_env && *url_env) ? std::string(url_env) : "https://radius.sh/api/artifacts";
    const nlohmann::json body = {
        {"title", state.session_name.empty()
                      ? ("epsilon-" + state.header.id.substr(0, std::min<std::size_t>(8, state.header.id.size())))
                      : state.session_name},
        {"contentType", "text/html"},
        {"content", oss.str()},
    };
    const auto resp = http_request("POST", endpoint,
                                   {{"Content-Type", "application/json"}, {"Authorization", "Bearer " + radius_token}},
                                   body.dump(), 30);
    if (resp.error.empty() && resp.status_code < 400) {
      try {
        const auto j = nlohmann::json::parse(resp.body);
        if (j.contains("url") && j["url"].is_string()) return {true, j["url"].get<std::string>()};
      } catch (const nlohmann::json::exception&) {}
      return {true, trim_str(resp.body)};
    }
    return {false,
            !resp.error.empty() ? resp.error : ("Radius upload failed: HTTP " + std::to_string(resp.status_code))};
  }

  if (auto res = run_argv_capture({"gh", "gist", "create", written})) {
    const std::string out = trim_str(*res);
    if (out.contains("https://")) {
      if (const char* viewer = std::getenv("PI_SHARE_VIEWER_URL"); viewer && *viewer) {
        const std::size_t slash = out.rfind('/');
        if (slash != std::string::npos) return {true, std::string(viewer) + "?" + out.substr(slash + 1)};
      }
      return {true, out};
    }
  }
  return {true, "file://" + written};
}

SessionContext session_build_context(const SessionState& state) {
  SessionContext ctx;
  const auto path = session_branch_path(state);
  std::optional<std::size_t> comp_idx;
  for (std::size_t i = 0; i < path.size(); ++i) {
    if (path[i].type == "compaction") comp_idx = i;
    if (path[i].type == "model_change") {
      ctx.provider = path[i].provider;
      ctx.model_id = path[i].model_id;
    } else if (path[i].type == "thinking_level_change") {
      if (auto lvl = parse_thinking_level(path[i].thinking_level)) ctx.thinking_level = *lvl;
    } else if (path[i].type == "message" && path[i].message && path[i].message->role == "assistant") {
      if (!path[i].message->provider.empty()) ctx.provider = path[i].message->provider;
      if (!path[i].message->model.empty()) ctx.model_id = path[i].message->model;
    }
  }

  std::map<std::string, std::optional<std::string>> edits;
  for (const auto& e : path)
    if (e.type == "context_edit") edits[e.target_id] = e.replacement_content;

  auto emit_entry = [&](const SessionEntry& e) {
    if (e.type == "message" && e.message) {
      if (e.message->role == "bashExecution" && e.message->exclude_from_context) return;
      if (auto it = edits.find(e.id); it != edits.end()) {
        if (!it->second) return;
        AgentMessage modified = *e.message;
        modified.content = {{.type = "text", .text = *it->second}};
        ctx.messages.push_back(std::move(modified));
        return;
      }
      ctx.messages.push_back(*e.message);
    } else if (e.type == "custom_message" && e.message) {
      ctx.messages.push_back(*e.message);
    } else if (e.type == "branch_summary") {
      AgentMessage bm;
      bm.role = "branchSummary";
      bm.summary = e.summary;
      bm.from_id = e.from_id;
      ctx.messages.push_back(std::move(bm));
    }
  };

  if (comp_idx) {
    const auto& comp = path[*comp_idx];
    AgentMessage cm;
    cm.role = "compactionSummary";
    cm.summary = comp.summary;
    cm.tokens_before = comp.tokens_before;
    ctx.messages.push_back(std::move(cm));

    bool found_kept = (comp.first_kept_entry_id == comp.id);
    for (std::size_t i = 0; i < *comp_idx; ++i) {
      if (path[i].id == comp.first_kept_entry_id) found_kept = true;
      if (found_kept) emit_entry(path[i]);
    }
    for (std::size_t i = *comp_idx + 1; i < path.size(); ++i) emit_entry(path[i]);
  } else {
    for (const auto& e : path) emit_entry(e);
  }
  return ctx;
}

SessionStats session_get_stats(const SessionState& state) {
  SessionStats st;
  st.session_file = state.session_file.string();
  st.session_id = state.header.id;
  for (const auto& e : state.entries) {
    if (e.type != "message" || !e.message) continue;
    const auto& m = *e.message;
    ++st.total_messages;
    if (m.role == "user") ++st.user_messages;
    else if (m.role == "assistant") {
      ++st.assistant_messages;
      st.tokens.input += m.usage.input;
      st.tokens.output += m.usage.output;
      st.tokens.cache_read += m.usage.cache_read;
      st.tokens.cache_write += m.usage.cache_write;
      st.tokens.total_tokens += m.usage.total_tokens;
      st.tokens.cost += m.usage.cost;
      for (const auto& b : m.content)
        if (b.type == "toolCall") ++st.tool_calls;
    } else if (m.role == "toolResult") ++st.tool_results;
  }
  return st;
}

std::optional<std::string> session_last_assistant_text(const SessionState& state) {
  const auto path = session_branch_path(state);
  for (auto it = path.rbegin(); it != path.rend(); ++it) {
    if (it->type == "message" && it->message && it->message->role == "assistant") {
      const std::string txt = message_plain_text(*it->message);
      if (!txt.empty()) return txt;
    }
  }
  return std::nullopt;
}

std::filesystem::path prompt_history_path(const std::filesystem::path& agent_dir, const std::string& cwd) {
  return agent_dir / "history" / (encode_cwd_dir(cwd) + ".jsonl");
}

std::vector<std::string> prompt_history_load(const std::filesystem::path& path, std::size_t max_entries) {
  std::vector<std::string> out;
  std::ifstream ifs(path);
  if (!ifs.is_open()) return out;

  std::string line;
  while (std::getline(ifs, line)) {
    if (line.empty()) continue;
    try {
      const auto j = nlohmann::json::parse(line);
      if (j.is_object() && j.contains("prompt") && j["prompt"].is_string()) {
        const std::string prompt = j["prompt"].get<std::string>();
        if (!prompt.empty() && (out.empty() || out.back() != prompt)) {
          out.push_back(prompt);
        }
      }
    } catch (const nlohmann::json::exception&) {}
  }

  if (max_entries > 0 && out.size() > max_entries) {
    out.erase(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(out.size() - max_entries));
  }
  return out;
}

void prompt_history_append(const std::filesystem::path& path, const std::string& prompt) {
  if (prompt.empty() || path.empty()) return;
  std::error_code ec;
  if (!path.parent_path().empty()) {
    std::filesystem::create_directories(path.parent_path(), ec);
  }
  std::ofstream ofs(path, std::ios::app);
  if (!ofs.is_open()) return;
  ofs << nlohmann::json({{"prompt", prompt}, {"timestamp", now_ms()}}).dump() << '\n';
}

std::vector<SessionSearchHit> session_search(const SessionState& state, const std::string& query, bool all_dirs) {
  std::vector<SessionSearchHit> hits;
  const std::string q = to_lower_str(trim_str(query));
  for (const auto& info : session_list(state, all_dirs)) {
    if (info.message_count == 0) continue;
    if (q.empty()) {
      hits.push_back(SessionSearchHit{info, info.first_message});
      continue;
    }
    const std::string meta = to_lower_str(info.name + " " + info.id + " " + info.cwd + " " + info.first_message);
    if (meta.contains(q)) {
      hits.push_back(SessionSearchHit{info, info.first_message});
      continue;
    }
    std::ifstream ifs(info.path);
    if (!ifs.is_open()) continue;
    std::string line;
    std::string snippet;
    while (std::getline(ifs, line)) {
      if (line.empty()) continue;
      try {
        const auto j = nlohmann::json::parse(line);
        if (j.value("type", "") != "message" || !j.contains("message")) continue;
        const auto msg = agent_message_from_json(j["message"]);
        const std::string txt = message_plain_text(msg);
        const std::string low = to_lower_str(txt);
        if (const auto pos = low.find(q); pos != std::string::npos) {
          const std::size_t start = (pos > 24) ? (pos - 24) : 0;
          const std::size_t len = std::min<std::size_t>(txt.size() - start, 80);
          snippet = txt.substr(start, len);
          std::ranges::replace(snippet, '\n', ' ');
          break;
        }
      } catch (const nlohmann::json::exception&) {}
    }
    if (!snippet.empty()) {
      hits.push_back(SessionSearchHit{info, std::move(snippet)});
    }
  }
  return hits;
}
