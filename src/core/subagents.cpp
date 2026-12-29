#include "core/subagents.hpp"
#include "core/agent.hpp"
#include "core/json_util.hpp"
#include "core/truncate.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <format>
#include <fstream>
#include <map>
#include <mutex>
#include <random>
#include <sstream>
#include <thread>

namespace {

ToolResult make_tool_text(const std::string& text) {
  return {.content = {{.type = "text", .text = text}}, .is_error = false};
}

ToolResult make_tool_error(const std::string& text) {
  return {.content = {{.type = "text", .text = text}}, .is_error = true};
}

std::vector<std::string> split_csv(const std::string& raw) {
  std::vector<std::string> out;
  const std::string_view sv(raw);
  std::size_t pos = 0;
  while (pos <= sv.size()) {
    std::size_t comma = sv.find(',', pos);
    if (comma == std::string_view::npos) comma = sv.size();
    const std::string t = trim_str(sv.substr(pos, comma - pos));
    if (!t.empty()) out.push_back(t);
    if (comma == sv.size()) break;
    pos = comma + 1;
  }
  return out;
}

std::string strip_quotes(std::string s) {
  s = trim_str(s);
  if (s.size() >= 2 && ((s.front() == '"' && s.back() == '"') || (s.front() == '\'' && s.back() == '\''))) {
    return s.substr(1, s.size() - 2);
  }
  return s;
}

std::optional<SubagentDefinition> parse_agent_markdown(const std::filesystem::path& path, const std::string& scope) {
  std::ifstream ifs(path);
  if (!ifs) return std::nullopt;
  std::ostringstream oss;
  oss << ifs.rdbuf();
  const std::string raw = oss.str();

  std::string fm;
  std::string body = raw;
  if (raw.starts_with("---\n") || raw.starts_with("---\r\n")) {
    const std::size_t first_nl = raw.find('\n');
    const std::size_t end_pos = raw.find("\n---", first_nl + 1);
    if (end_pos != std::string::npos) {
      fm = raw.substr(first_nl + 1, end_pos - (first_nl + 1));
      std::size_t body_start = end_pos + 4;
      if (body_start < raw.size() && raw[body_start] == '\r') ++body_start;
      if (body_start < raw.size() && raw[body_start] == '\n') ++body_start;
      body = raw.substr(body_start);
    }
  }

  SubagentDefinition def;
  def.name = path.stem().string();
  def.scope = scope;
  def.source_path = path;
  def.system_prompt = trim_str(body);

  const std::string_view fm_sv(fm);
  std::size_t fm_pos = 0;
  while (fm_pos <= fm_sv.size()) {
    std::size_t nl = fm_sv.find('\n', fm_pos);
    if (nl == std::string_view::npos) nl = fm_sv.size();
    std::string_view line = fm_sv.substr(fm_pos, nl - fm_pos);
    fm_pos = nl + 1;
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    const std::size_t colon = line.find(':');
    if (colon != std::string_view::npos) {
      const std::string key = to_lower_str(trim_str(line.substr(0, colon)));
      const std::string val = strip_quotes(std::string(line.substr(colon + 1)));
      if (key == "name" && !val.empty()) def.name = val;
      else if (key == "description") def.description = val;
      else if (key == "tools") def.tools = split_csv(val);
      else if (key == "aliases") def.aliases = split_csv(val);
      else if (key == "model") def.model = val;
      else if (key == "defaultcontext" || key == "default_context" || key == "context") {
        def.default_context = (to_lower_str(val) == "fork") ? "fork" : "fresh";
      } else if (key == "output") {
        if (to_lower_str(val) == "false") def.output_disabled = true;
        else def.default_output = val;
      }
    }
    if (nl == fm_sv.size()) break;
  }

  if (def.name.empty()) return std::nullopt;
  if (def.tools.empty()) def.tools = {"read", "grep", "find", "ls"};
  return def;
}

void scan_agent_dir(const std::filesystem::path& dir, const std::string& scope, std::vector<SubagentDefinition>& out) {
  std::error_code ec;
  if (!std::filesystem::exists(dir, ec) || !std::filesystem::is_directory(dir, ec)) return;

  std::vector<std::filesystem::path> files;
  for (auto it = std::filesystem::recursive_directory_iterator(
           dir, std::filesystem::directory_options::skip_permission_denied, ec);
       it != std::filesystem::recursive_directory_iterator(); ++it) {
    if (!it->is_regular_file(ec)) continue;
    const auto p = it->path();
    const std::string fname = p.filename().string();
    if (p.extension() != ".md" || fname.ends_with(".chain.md")) continue;
    files.push_back(p);
  }
  std::sort(files.begin(), files.end());
  for (const auto& p : files) {
    if (auto parsed = parse_agent_markdown(p, scope)) {
      auto existing = std::find_if(out.begin(), out.end(), [&](const SubagentDefinition& d) {
        return to_lower_str(d.name) == to_lower_str(parsed->name);
      });
      if (existing != out.end()) *existing = std::move(*parsed);
      else out.push_back(std::move(*parsed));
    }
  }
}

std::string random_run_id(int seq) {
  thread_local std::mt19937 gen = []() {
    std::random_device rd;
    return std::mt19937(rd());
  }();
  std::uniform_int_distribution<unsigned int> dist(0, 0xffff);
  return std::format("sub_{}_{:04x}", seq, dist(gen));
}

std::string make_default_label(const std::string& agent, const std::string& task) {
  std::string t = trim_str(task);
  for (char& c : t) {
    if (c == '\n' || c == '\r' || c == '\t') c = ' ';
  }
  if (t.size() > 48) t = t.substr(0, 45) + "...";
  return t.empty() ? agent : (agent + ": " + t);
}

std::string format_run_result_text(const SubagentRunSummary& r, std::size_t max_bytes, std::size_t max_lines,
                                   const std::string& output_mode) {
  std::ostringstream oss;
  oss << "Run " << r.id << " (" << r.agent << ") status=" << r.status;
  if (r.ended_at_ms >= r.started_at_ms && r.started_at_ms > 0) {
    oss << " duration=" << (r.ended_at_ms - r.started_at_ms) << "ms";
  }
  if (!r.model.empty()) oss << " model=" << r.model;
  oss << "\n";

  if (!r.session_file.empty()) oss << "Session: " << r.session_file << "\n";
  if (!r.output_path.empty()) oss << "Artifact: " << r.output_path << "\n";
  if (!r.share_url.empty()) oss << "Share URL: " << r.share_url << "\n";
  if (!r.html_path.empty() && r.html_path != r.share_url) oss << "Session HTML: " << r.html_path << "\n";

  if (!r.error_message.empty()) {
    oss << "Error: " << r.error_message << "\n";
  }

  if (output_mode == "file-only") {
    oss << "(outputMode=file-only; full output saved to artifact)";
    return oss.str();
  }

  if (!r.output_text.empty()) {
    const auto trunc = truncate_tail(r.output_text, {.max_lines = max_lines, .max_bytes = max_bytes});
    oss << "\n" << trunc.content;
    if (trunc.truncated) {
      oss << "\n\n[Output truncated to " << trunc.output_lines << "/" << trunc.total_lines << " lines ("
          << trunc.output_bytes << "/" << trunc.total_bytes << " bytes)";
      if (!r.output_path.empty()) oss << "; full output in " << r.output_path;
      oss << "]";
    }
  }
  return oss.str();
}

} // namespace

struct SubagentRunEntry {
  SubagentRunSummary summary;
  std::shared_ptr<AgentContext> child;
  std::thread worker;
  std::mutex mu;
  std::condition_variable cv;
  bool finished = false;
  bool write_artifacts = true;
  bool share_session = false;
  std::size_t max_output_bytes = DEFAULT_MAX_BYTES;
  std::size_t max_output_lines = DEFAULT_MAX_LINES;
  std::string output_mode = "inline";
  std::string explicit_output_file;
};

struct SubagentManager {
  std::mutex mu;
  int next_seq = 1;
  bool shutting_down = false;
  std::map<std::string, std::shared_ptr<SubagentRunEntry>> runs;
  std::vector<std::string> run_order;
};

std::shared_ptr<SubagentManager> subagent_manager_create() {
  return std::make_shared<SubagentManager>();
}

void subagent_manager_shutdown(const std::shared_ptr<SubagentManager>& mgr) {
  if (!mgr) return;
  std::vector<std::shared_ptr<SubagentRunEntry>> entries;
  {
    std::lock_guard<std::mutex> lock(mgr->mu);
    mgr->shutting_down = true;
    for (const auto& id : mgr->run_order) {
      auto it = mgr->runs.find(id);
      if (it != mgr->runs.end()) entries.push_back(it->second);
    }
  }
  for (const auto& e : entries) {
    if (e->child) e->child->cancel_flag.store(true);
  }
  for (const auto& e : entries) {
    if (e->worker.joinable()) e->worker.join();
  }
}

std::vector<SubagentDefinition> subagent_builtin_definitions() {
  return {
      {
          .name = "scout",
          .description = "Fast local codebase recon: relevant files, entry points, data flow, and risks.",
          .system_prompt = "You are a fast, read-only codebase scout. Locate relevant files, symbols, entry points, "
                           "and control/data flow concisely with exact file paths and line numbers.",
          .tools = {"read", "grep", "find", "ls"},
          .default_context = "fresh",
          .scope = "builtin",
      },
      {
          .name = "worker",
          .description = "Implementation work. Edits files, runs checks, and reports verified changes.",
          .system_prompt = "You are a focused implementation worker. Make only the requested changes, verify with "
                           "builds or tests when appropriate, and report exact modified files and check results.",
          .tools = {"read", "bash", "edit", "write", "grep", "find", "ls"},
          .default_context = "fresh",
          .scope = "builtin",
      },
      {
          .name = "reviewer",
          .description = "Read-only code review against task requirements, tests, edge cases, and simplicity.",
          .system_prompt =
              "You are a read-only code reviewer. Inspect the relevant files and diffs, check for bugs, "
              "missing edge cases, and test gaps, and report prioritized findings without modifying files.",
          .tools = {"read", "grep", "find", "ls"},
          .default_context = "fresh",
          .scope = "builtin",
      },
      {
          .name = "oracle",
          .description = "Second opinion before acting. Challenges assumptions without editing.",
          .system_prompt = "You are an advisory oracle. Challenge assumptions, identify hidden risks or simpler "
                           "alternatives, and recommend the safest next step without modifying any files.",
          .tools = {"read", "grep", "find", "ls"},
          .default_context = "fork",
          .scope = "builtin",
      },
      {
          .name = "delegate",
          .description = "Lightweight general delegate inheriting standard coding tools.",
          .system_prompt =
              "You are a focused delegate agent. Complete the assigned task cleanly and return a concise summary.",
          .tools = {"read", "bash", "edit", "write", "grep", "find", "ls"},
          .default_context = "fresh",
          .scope = "builtin",
      },
  };
}

std::vector<SubagentDefinition> subagent_discover_agents(const std::filesystem::path& agent_dir, const std::string& cwd,
                                                         bool project_trusted, const std::string& scope) {
  std::vector<SubagentDefinition> out = subagent_builtin_definitions();
  const std::string s = to_lower_str(scope);
  if (s == "user" || s == "both" || s.empty()) {
    if (!agent_dir.empty()) {
      scan_agent_dir(agent_dir / "agents", "user", out);
    }
  }
  if ((s == "project" || s == "both" || s.empty()) && project_trusted && !cwd.empty()) {
    const std::filesystem::path root(cwd);
    scan_agent_dir(root / ".agents", "project", out);
    scan_agent_dir(root / ".epsilon" / "agents", "project", out);
  }
  return out;
}

std::optional<SubagentDefinition> subagent_find_agent(const std::vector<SubagentDefinition>& defs,
                                                      const std::string& name_or_alias) {
  const std::string needle = to_lower_str(trim_str(name_or_alias));
  for (const auto& d : defs) {
    if (to_lower_str(d.name) == needle) return d;
  }
  for (const auto& d : defs) {
    for (const auto& a : d.aliases) {
      if (to_lower_str(a) == needle) return d;
    }
  }
  return std::nullopt;
}

std::vector<SubagentRunSummary> subagent_list_runs(const std::shared_ptr<SubagentManager>& mgr) {
  std::vector<SubagentRunSummary> out;
  if (!mgr) return out;
  std::vector<std::shared_ptr<SubagentRunEntry>> entries;
  {
    std::lock_guard<std::mutex> lock(mgr->mu);
    for (const auto& id : mgr->run_order) {
      auto it = mgr->runs.find(id);
      if (it != mgr->runs.end()) entries.push_back(it->second);
    }
  }
  for (const auto& e : entries) {
    std::lock_guard<std::mutex> rl(e->mu);
    out.push_back(e->summary);
  }
  return out;
}

int subagent_stop_runs(const std::shared_ptr<SubagentManager>& mgr, const std::string& id, bool stop_all) {
  if (!mgr) return 0;
  int stopped = 0;
  std::vector<std::shared_ptr<SubagentRunEntry>> targets;
  {
    std::lock_guard<std::mutex> ml(mgr->mu);
    if (stop_all || id.empty()) {
      for (const auto& rid : mgr->run_order) {
        if (auto it = mgr->runs.find(rid); it != mgr->runs.end()) targets.push_back(it->second);
      }
    } else if (auto it = mgr->runs.find(id); it != mgr->runs.end()) {
      targets.push_back(it->second);
    } else {
      return -1;
    }
  }
  for (const auto& e : targets) {
    if (e->child && e->child->streaming.load()) {
      e->child->cancel_flag.store(true);
      ++stopped;
    }
  }
  return stopped;
}

static void execute_child_turn(AgentContext& parent, const std::shared_ptr<SubagentRunEntry>& entry,
                               const std::string& prompt_text) {
  const auto agent_dir = parent.config.agent_dir;
  const std::filesystem::path art_dir(entry->summary.artifact_dir);
  std::error_code ec;
  if (entry->write_artifacts && !art_dir.empty()) {
    std::filesystem::create_directories(art_dir, ec);
  }

  std::shared_ptr<std::mutex> ev_mu = std::make_shared<std::mutex>();
  std::shared_ptr<std::ofstream> ev_ofs;
  if (entry->write_artifacts && !art_dir.empty()) {
    ev_ofs = std::make_shared<std::ofstream>(art_dir / "events.jsonl", std::ios::app);
  }

  agent_add_listener(*entry->child, [ev_mu, ev_ofs](const nlohmann::json& ev) {
    if (!ev_ofs || !(*ev_ofs)) return;
    std::lock_guard<std::mutex> lk(*ev_mu);
    (*ev_ofs) << ev.dump() << "\n";
    ev_ofs->flush();
  });

  agent_prompt(*entry->child, prompt_text);

  const std::int64_t end_ms = now_ms();
  const auto stats = session_get_stats(entry->child->session);
  const std::optional<std::string> last_txt = session_last_assistant_text(entry->child->session);

  std::string final_status = "done";
  std::string err_msg;
  const auto msgs = session_build_context(entry->child->session).messages;
  if (!msgs.empty() && msgs.back().role == "assistant") {
    if (msgs.back().stop_reason == "aborted") {
      final_status = entry->child->cancel_flag.load() ? "stopped" : "aborted";
    } else if (msgs.back().stop_reason == "error") {
      final_status = "error";
      err_msg = msgs.back().error_message.value_or("Subagent execution error");
    }
  } else if (entry->child->cancel_flag.load()) {
    final_status = "stopped";
  }

  const std::string output_text = last_txt.value_or("");
  std::string output_artifact;
  if (entry->write_artifacts && !art_dir.empty()) {
    const auto out_file = art_dir / "output.md";
    std::ofstream ofs(out_file, std::ios::trunc);
    if (ofs) {
      ofs << output_text;
      output_artifact = out_file.string();
    }
  }
  if (!entry->explicit_output_file.empty()) {
    const std::filesystem::path p = std::filesystem::path(entry->explicit_output_file).is_absolute()
                                        ? std::filesystem::path(entry->explicit_output_file)
                                        : (std::filesystem::path(entry->summary.cwd) / entry->explicit_output_file);
    if (p.has_parent_path()) std::filesystem::create_directories(p.parent_path(), ec);
    std::ofstream ofs(p, std::ios::trunc);
    if (ofs) ofs << output_text;
  }

  std::string share_url;
  std::string html_path;
  if (entry->share_session) {
    const std::filesystem::path html_dest =
        art_dir.empty() ? (std::filesystem::temp_directory_path(ec) / (entry->summary.id + ".html"))
                        : (art_dir / "session.html");
    std::string written;
    if (session_export_html(entry->child->session, html_dest, written)) {
      html_path = written;
    }
    const auto [ok, share_res] = session_share(entry->child->session, parent.config.settings.session_share_destination);
    if (ok) share_url = share_res;
  }

  if (entry->write_artifacts && !art_dir.empty()) {
    nlohmann::json meta = {
        {"id", entry->summary.id},
        {"agent", entry->summary.agent},
        {"label", entry->summary.label},
        {"task", entry->summary.task},
        {"cwd", entry->summary.cwd},
        {"model", entry->summary.model},
        {"status", final_status},
        {"startedAt", entry->summary.started_at_ms},
        {"endedAt", end_ms},
        {"durationMs", end_ms - entry->summary.started_at_ms},
        {"sessionFile", entry->summary.session_file},
        {"outputArtifact", output_artifact},
        {"shareUrl", share_url},
        {"htmlPath", html_path},
        {"usage", usage_to_json(stats.tokens)},
    };
    std::ofstream mfs(art_dir / "meta.json", std::ios::trunc);
    if (mfs) mfs << meta.dump(2) << "\n";
  }

  {
    std::lock_guard<std::mutex> rl(entry->mu);
    entry->summary.status = final_status;
    entry->summary.ended_at_ms = end_ms;
    entry->summary.output_text = output_text;
    entry->summary.error_message = err_msg;
    entry->summary.output_path = output_artifact;
    entry->summary.share_url = share_url;
    entry->summary.html_path = html_path;
    entry->summary.usage = stats.tokens;
    entry->finished = true;
    entry->cv.notify_all();
  }

  agent_emit_event(parent, {
                               {"type", "subagent_complete"},
                               {"runId", entry->summary.id},
                               {"agent", entry->summary.agent},
                               {"status", final_status},
                               {"isAsync", entry->summary.is_async},
                               {"sessionFile", entry->summary.session_file},
                               {"outputArtifact", output_artifact},
                               {"shareUrl", share_url},
                           });

  if (entry->summary.is_async && parent.subagents) {
    bool shutting_down = false;
    {
      std::lock_guard<std::mutex> ml(parent.subagents->mu);
      shutting_down = parent.subagents->shutting_down;
    }
    if (!shutting_down && parent.streaming.load()) {
      SubagentRunSummary snap;
      {
        std::lock_guard<std::mutex> rl(entry->mu);
        snap = entry->summary;
      }
      agent_follow_up(parent,
                      "[Subagent completed]\n" + format_run_result_text(snap, entry->max_output_bytes,
                                                                        entry->max_output_lines, entry->output_mode));
    }
  }
}

static std::pair<std::shared_ptr<SubagentRunEntry>, std::string> launch_subagent_run(
    AgentContext& parent, const SubagentDefinition& def, const std::string& task, const std::string& child_cwd,
    const std::string& model_spec, const std::string& context_mode, const std::string& label, bool is_async,
    const nlohmann::json& options, const std::string& explicit_output) {
  auto mgr = parent.subagents;
  if (!mgr) return {nullptr, "Subagent manager is not initialized."};

  std::string run_id;
  {
    std::lock_guard<std::mutex> ml(mgr->mu);
    run_id = random_run_id(mgr->next_seq++);
  }

  const std::filesystem::path base_sub_dir = parent.config.agent_dir.empty()
                                                 ? (std::filesystem::temp_directory_path() / "epsilon-subagents")
                                                 : (parent.config.agent_dir / "subagents");
  const std::filesystem::path session_dir = (options.contains("sessionDir") && options["sessionDir"].is_string() &&
                                             !options["sessionDir"].get<std::string>().empty())
                                                ? std::filesystem::path(options["sessionDir"].get<std::string>())
                                                : (base_sub_dir / "sessions");
  const std::filesystem::path artifact_dir = base_sub_dir / "artifacts" / run_id;

  AgentConfig ccfg = parent.config;
  ccfg.cwd = child_cwd.empty() ? parent.config.cwd : child_cwd;
  ccfg.enabled_tools = def.tools;
  ccfg.excluded_tools.clear();
  ccfg.custom_system_prompt = def.system_prompt;
  ccfg.append_system_prompts.clear();
  ccfg.subagent_depth = parent.config.subagent_depth + 1;

  const std::optional<std::string> parent_sess_ref =
      parent.session.session_file.empty() ? std::nullopt
                                          : std::optional<std::string>(parent.session.session_file.string());
  SessionState child_sess = session_create(parent.config.agent_dir, ccfg.cwd, session_dir, true, parent_sess_ref);
  if (context_mode == "fork") {
    for (const auto& m : session_build_context(parent.session).messages) {
      child_sess = session_append_message(std::move(child_sess), m);
    }
  }

  auto child = agent_create(std::move(ccfg), parent.auth, parent.models, std::move(child_sess), parent.mcp, parent.ext);

  {
    std::lock_guard<std::mutex> pl(parent.state_mutex);
    child->on_ask_question = parent.on_ask_question;
    child->model = parent.model;
    child->thinking_level = parent.thinking_level;
  }

  const std::string chosen_model = !model_spec.empty()  ? model_spec
                                   : !def.model.empty() ? def.model
                                                        : parent.config.settings.subagent_model.value_or("");
  if (!chosen_model.empty()) {
    if (auto resolved = models_resolve_pattern(child->models, chosen_model)) {
      agent_set_model(*child, resolved->model);
      if (resolved->thinking) agent_set_thinking_level(*child, *resolved->thinking);
    } else {
      return {nullptr, "Unknown subagent model: " + chosen_model};
    }
  }

  auto entry = std::make_shared<SubagentRunEntry>();
  entry->child = child;
  entry->summary.id = run_id;
  entry->summary.agent = def.name;
  entry->summary.label = label.empty() ? make_default_label(def.name, task) : label;
  entry->summary.task = task;
  entry->summary.cwd = child->config.cwd;
  entry->summary.model = child->model.provider + "/" + child->model.id;
  entry->summary.status = "running";
  entry->summary.is_async = is_async;
  entry->summary.started_at_ms = now_ms();
  entry->summary.session_file = child->session.session_file.string();
  entry->summary.artifact_dir = artifact_dir.string();

  entry->write_artifacts = options.value("artifacts", true);
  entry->share_session = options.value("share", false);
  entry->output_mode = options.value("outputMode", std::string("inline"));
  if (!explicit_output.empty()) {
    entry->explicit_output_file = explicit_output;
  } else if (!def.output_disabled && !def.default_output.empty()) {
    entry->explicit_output_file = def.default_output;
  }
  if (options.contains("maxOutput") && options["maxOutput"].is_object()) {
    const auto& mo = options["maxOutput"];
    if (mo.contains("bytes") && mo["bytes"].is_number_integer()) {
      const auto v = mo["bytes"].get<std::int64_t>();
      if (v > 0) entry->max_output_bytes = static_cast<std::size_t>(v);
    }
    if (mo.contains("lines") && mo["lines"].is_number_integer()) {
      const auto v = mo["lines"].get<std::int64_t>();
      if (v > 0) entry->max_output_lines = static_cast<std::size_t>(v);
    }
  }

  {
    std::lock_guard<std::mutex> ml(mgr->mu);
    mgr->runs[run_id] = entry;
    mgr->run_order.push_back(run_id);
  }

  entry->worker = std::thread([&parent, entry, task]() { execute_child_turn(parent, entry, task); });

  return {entry, ""};
}

static bool wait_for_entry(const std::shared_ptr<SubagentRunEntry>& e, int timeout_ms, std::atomic<bool>* cancel_flag) {
  std::unique_lock<std::mutex> lk(e->mu);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(1, timeout_ms));
  while (!e->finished) {
    if (cancel_flag && cancel_flag->load()) {
      if (e->child) e->child->cancel_flag.store(true);
      return false;
    }
    if (e->cv.wait_until(lk, std::min(deadline, std::chrono::steady_clock::now() + std::chrono::milliseconds(40))) ==
        std::cv_status::timeout) {
      if (std::chrono::steady_clock::now() >= deadline) return false;
    }
  }
  return true;
}

std::vector<RegisteredTool> subagent_create_tools(AgentContext& parent) {
  std::vector<RegisteredTool> tools;

  // 1. subagent
  tools.push_back(
      {{"subagent",
        "Delegate a task to a specialized subagent (or parallel tasks array). Runs async in background by default; pass async: false to wait.",
        {{"type", "object"},
         {"properties",
          {{"agent",
            {{"type", "string"}, {"description", "Agent name (e.g. scout, worker, reviewer, oracle, delegate)"}}},
           {"task", {{"type", "string"}, {"description", "Task instructions for the subagent"}}},
           {"tasks",
            {{"type", "array"},
             {"items",
              {{"type", "object"},
               {"properties",
                {{"agent", {{"type", "string"}}},
                 {"task", {{"type", "string"}}},
                 {"cwd", {{"type", "string"}}},
                 {"model", {{"type", "string"}}},
                 {"label", {{"type", "string"}}}}},
               {"required", nlohmann::json::array({"agent", "task"})}}}}},
           {"cwd", {{"type", "string"}}},
           {"model", {{"type", "string"}}},
           {"context", {{"type", "string"}, {"enum", nlohmann::json::array({"fresh", "fork"})}}},
           {"output", {{"type", "string"}}},
           {"label", {{"type", "string"}}},
           {"async", {{"type", "boolean"}, {"description", "Default true (background); false waits for completion"}}},
           {"timeoutMs", {{"type", "integer"}}},
           {"options",
            {{"type", "object"},
             {"properties",
              {{"agentScope", {{"type", "string"}, {"enum", nlohmann::json::array({"user", "project", "both"})}}},
               {"artifacts", {{"type", "boolean"}}},
               {"maxOutput",
                {{"type", "object"},
                 {"properties", {{"bytes", {{"type", "integer"}}}, {"lines", {{"type", "integer"}}}}}}},
               {"outputMode", {{"type", "string"}, {"enum", nlohmann::json::array({"inline", "file-only"})}}},
               {"sessionDir", {{"type", "string"}}},
               {"share", {{"type", "boolean"}}}}}}}}}}},
       [&parent](const nlohmann::json& args, ToolContext& tctx) -> ToolResult {
         if (args.contains("action")) {
           return make_tool_error(
               "subagent: action was replaced by dedicated tools: subagent_agents, subagent_status, "
               "subagent_steer, subagent_resume, subagent_stop, subagent_wait.");
         }
         if (parent.config.subagent_depth >= parent.config.max_subagent_depth) {
           return make_tool_error("Subagent recursion limit reached; cannot spawn nested subagents.");
         }

         const nlohmann::json options =
             (args.contains("options") && args["options"].is_object()) ? args["options"] : nlohmann::json::object();
         const std::string scope = options.value("agentScope", std::string("both"));
         const std::string base_cwd = args.value("cwd", parent.config.cwd);
         const bool is_async = args.value("async", true);
         const int timeout_ms = args.value("timeoutMs", 1800000);
         const std::string explicit_output =
             (args.contains("output") && args["output"].is_string()) ? args["output"].get<std::string>() : "";
         const std::string top_model = args.value("model", "");
         const std::string top_ctx = args.value("context", "");

         const auto defs =
             subagent_discover_agents(parent.config.agent_dir, base_cwd, parent.config.project_trusted, scope);

         if (args.contains("tasks") && args["tasks"].is_array() && !args["tasks"].empty()) {
           std::vector<std::shared_ptr<SubagentRunEntry>> spawned;
           for (const auto& item : args["tasks"]) {
             if (!item.is_object()) return make_tool_error("Each item in tasks must be an object.");
             const std::string aname = item.value("agent", "");
             const std::string ttxt = item.value("task", "");
             if (aname.empty() || ttxt.empty()) return make_tool_error("Each task requires 'agent' and 'task'.");
             const auto def = subagent_find_agent(defs, aname);
             if (!def) return make_tool_error("Unknown subagent: " + aname);
             const std::string ctx_mode = top_ctx.empty() ? def->default_context : top_ctx;
             const auto [entry, err] =
                 launch_subagent_run(parent, *def, ttxt, item.value("cwd", base_cwd), item.value("model", top_model),
                                     ctx_mode, item.value("label", ""), is_async, options, explicit_output);
             if (!entry) return make_tool_error(err);
             spawned.push_back(entry);
           }

           if (!is_async) {
             std::ostringstream oss;
             for (std::size_t i = 0; i < spawned.size(); ++i) {
               wait_for_entry(spawned[i], timeout_ms, tctx.cancel_flag);
               SubagentRunSummary snap;
               {
                 std::lock_guard<std::mutex> rl(spawned[i]->mu);
                 snap = spawned[i]->summary;
               }
               if (i > 0) oss << "\n\n---\n\n";
               oss << format_run_result_text(snap, spawned[i]->max_output_bytes, spawned[i]->max_output_lines,
                                             spawned[i]->output_mode);
             }
             return make_tool_text(oss.str());
           }

           std::ostringstream oss;
           oss << "Started " << spawned.size() << " background subagents:\n";
           for (const auto& e : spawned) {
             oss << "- " << e->summary.id << " (" << e->summary.agent << "): " << e->summary.label
                 << " [session=" << e->summary.session_file << "]\n";
           }
           return make_tool_text(oss.str());
         }

         const std::string aname = args.value("agent", "");
         const std::string ttxt = args.value("task", "");
         if (aname.empty() || ttxt.empty()) {
           return make_tool_error("subagent requires 'agent' and 'task' (or a 'tasks' array).");
         }
         const auto def = subagent_find_agent(defs, aname);
         if (!def) return make_tool_error("Unknown subagent: " + aname);
         const std::string ctx_mode = top_ctx.empty() ? def->default_context : top_ctx;
         const auto [entry, err] = launch_subagent_run(parent, *def, ttxt, base_cwd, top_model, ctx_mode,
                                                       args.value("label", ""), is_async, options, explicit_output);
         if (!entry) return make_tool_error(err);

         if (!is_async) {
           const bool ok = wait_for_entry(entry, timeout_ms, tctx.cancel_flag);
           SubagentRunSummary snap;
           {
             std::lock_guard<std::mutex> rl(entry->mu);
             snap = entry->summary;
           }
           std::string txt =
               format_run_result_text(snap, entry->max_output_bytes, entry->max_output_lines, entry->output_mode);
           if (!ok && snap.status == "running") {
             txt += "\n[Timed out or cancelled while waiting; run remains tracked as " + snap.id + "]";
           }
           return make_tool_text(txt);
         }

         return make_tool_text("Started background subagent " + entry->summary.id + " (" + entry->summary.agent +
                               ")\nLabel: " + entry->summary.label + "\nSession: " + entry->summary.session_file +
                               "\nUse subagent_status or subagent_wait({id: \"" + entry->summary.id +
                               "\"}) to collect results.");
       }});

  // 2. subagent_agents
  tools.push_back(
      {{"subagent_agents",
        "List available subagent definitions or describe one agent.",
        {{"type", "object"},
         {"properties",
          {{"agent", {{"type", "string"}}},
           {"search", {{"type", "string"}}},
           {"agentScope", {{"type", "string"}, {"enum", nlohmann::json::array({"user", "project", "both"})}}},
           {"cwd", {{"type", "string"}}}}}}},
       [&parent](const nlohmann::json& args, ToolContext&) -> ToolResult {
         const std::string scope = args.value("agentScope", std::string("both"));
         const std::string cwd = args.value("cwd", parent.config.cwd);
         const auto defs = subagent_discover_agents(parent.config.agent_dir, cwd, parent.config.project_trusted, scope);
         const std::string single = args.value("agent", "");
         if (!single.empty()) {
           const auto found = subagent_find_agent(defs, single);
           if (!found) return make_tool_error("Unknown subagent: " + single);
           std::ostringstream oss;
           oss << found->name << " (" << found->scope << ")\n"
               << "Description: " << found->description << "\n"
               << "Default context: " << found->default_context << "\n"
               << "Tools: ";
           for (std::size_t i = 0; i < found->tools.size(); ++i) {
             if (i > 0) oss << ", ";
             oss << found->tools[i];
           }
           if (!found->model.empty()) oss << "\nModel: " << found->model;
           if (!found->source_path.empty()) oss << "\nSource: " << found->source_path.string();
           return make_tool_text(oss.str());
         }

         const std::string search = to_lower_str(args.value("search", ""));
         std::ostringstream oss;
         int shown = 0;
         for (const auto& d : defs) {
           if (!search.empty()) {
             const std::string hay = to_lower_str(d.name + " " + d.description);
             if (hay.find(search) == std::string::npos) continue;
           }
           if (shown >= 30) break;
           oss << "- " << d.name << " [" << d.scope << ", " << d.default_context << "]: " << d.description << "\n";
           ++shown;
         }
         if (shown == 0) oss << "No matching subagents found.\n";
         return make_tool_text(oss.str());
       }});

  // 3. subagent_status
  tools.push_back({{"subagent_status",
                    "Show subagent runs or inspect one run by id.",
                    {{"type", "object"}, {"properties", {{"id", {{"type", "string"}}}}}}},
                   [&parent](const nlohmann::json& args, ToolContext&) -> ToolResult {
                     auto mgr = parent.subagents;
                     if (!mgr) return make_tool_text("No subagent runs.");
                     const std::string id = args.value("id", "");
                     if (!id.empty()) {
                       std::shared_ptr<SubagentRunEntry> e;
                       {
                         std::lock_guard<std::mutex> ml(mgr->mu);
                         auto it = mgr->runs.find(id);
                         if (it != mgr->runs.end()) e = it->second;
                       }
                       if (!e) return make_tool_error("Unknown subagent run id: " + id);
                       SubagentRunSummary snap;
                       {
                         std::lock_guard<std::mutex> rl(e->mu);
                         snap = e->summary;
                       }
                       return make_tool_text(
                           format_run_result_text(snap, e->max_output_bytes, e->max_output_lines, e->output_mode));
                     }

                     const auto runs = subagent_list_runs(mgr);
                     if (runs.empty()) return make_tool_text("No subagent runs.");
                     std::ostringstream oss;
                     for (const auto& r : runs) {
                       oss << "- " << r.id << " [" << r.status << "] " << r.agent << " (" << r.label << ")";
                       if (!r.output_path.empty()) oss << " artifact=" << r.output_path;
                       if (!r.share_url.empty()) oss << " share=" << r.share_url;
                       oss << "\n";
                     }
                     return make_tool_text(oss.str());
                   }});

  // 4. subagent_wait
  tools.push_back({{"subagent_wait",
                    "Wait for one or more background subagent runs to finish and return their outputs.",
                    {{"type", "object"},
                     {"properties",
                      {{"id", {{"type", "string"}}},
                       {"ids", {{"type", "array"}, {"items", {{"type", "string"}}}}},
                       {"timeoutMs", {{"type", "integer"}}}}}}},
                   [&parent](const nlohmann::json& args, ToolContext& tctx) -> ToolResult {
                     auto mgr = parent.subagents;
                     if (!mgr) return make_tool_error("No subagent manager.");
                     std::vector<std::string> target_ids;
                     if (args.contains("id") && args["id"].is_string() && !args["id"].get<std::string>().empty()) {
                       target_ids.push_back(args["id"].get<std::string>());
                     }
                     if (args.contains("ids") && args["ids"].is_array()) {
                       for (const auto& v : args["ids"]) {
                         if (v.is_string() && !v.get<std::string>().empty()) target_ids.push_back(v.get<std::string>());
                       }
                     }
                     std::vector<std::shared_ptr<SubagentRunEntry>> targets;
                     {
                       std::lock_guard<std::mutex> ml(mgr->mu);
                       if (target_ids.empty()) {
                         for (const auto& rid : mgr->run_order) {
                           auto it = mgr->runs.find(rid);
                           if (it != mgr->runs.end()) targets.push_back(it->second);
                         }
                       } else {
                         for (const auto& rid : target_ids) {
                           auto it = mgr->runs.find(rid);
                           if (it == mgr->runs.end()) return make_tool_error("Unknown subagent run id: " + rid);
                           targets.push_back(it->second);
                         }
                       }
                     }
                     if (targets.empty()) return make_tool_text("No subagent runs to wait for.");
                     const int timeout_ms = args.value("timeoutMs", 120000);
                     std::ostringstream oss;
                     for (std::size_t i = 0; i < targets.size(); ++i) {
                       wait_for_entry(targets[i], timeout_ms, tctx.cancel_flag);
                       SubagentRunSummary snap;
                       {
                         std::lock_guard<std::mutex> rl(targets[i]->mu);
                         snap = targets[i]->summary;
                       }
                       if (i > 0) oss << "\n\n---\n\n";
                       oss << format_run_result_text(snap, targets[i]->max_output_bytes, targets[i]->max_output_lines,
                                                     targets[i]->output_mode);
                     }
                     return make_tool_text(oss.str());
                   }});

  // 5. subagent_steer
  tools.push_back({{"subagent_steer",
                    "Send a steering message to a running subagent.",
                    {{"type", "object"},
                     {"properties", {{"id", {{"type", "string"}}}, {"message", {{"type", "string"}}}}},
                     {"required", nlohmann::json::array({"id", "message"})}}},
                   [&parent](const nlohmann::json& args, ToolContext&) -> ToolResult {
                     auto mgr = parent.subagents;
                     if (!mgr) return make_tool_error("No subagent manager.");
                     const std::string id = args.value("id", "");
                     const std::string msg = args.value("message", "");
                     if (id.empty() || msg.empty())
                       return make_tool_error("subagent_steer requires 'id' and 'message'.");
                     std::shared_ptr<SubagentRunEntry> e;
                     {
                       std::lock_guard<std::mutex> ml(mgr->mu);
                       auto it = mgr->runs.find(id);
                       if (it != mgr->runs.end()) e = it->second;
                     }
                     if (!e || !e->child) return make_tool_error("Unknown subagent run id: " + id);
                     if (!e->child->streaming.load())
                       return make_tool_error("Subagent " + id + " is not currently running.");
                     agent_steer(*e->child, msg);
                     return make_tool_text("Steered subagent " + id + ".");
                   }});

  // 6. subagent_resume
  tools.push_back({{"subagent_resume",
                    "Continue a finished or stopped subagent run with a new message.",
                    {{"type", "object"},
                     {"properties",
                      {{"id", {{"type", "string"}}},
                       {"message", {{"type", "string"}}},
                       {"async", {{"type", "boolean"}}},
                       {"timeoutMs", {{"type", "integer"}}}}},
                     {"required", nlohmann::json::array({"id", "message"})}}},
                   [&parent](const nlohmann::json& args, ToolContext& tctx) -> ToolResult {
                     auto mgr = parent.subagents;
                     if (!mgr) return make_tool_error("No subagent manager.");
                     const std::string id = args.value("id", "");
                     const std::string msg = args.value("message", "");
                     if (id.empty() || msg.empty())
                       return make_tool_error("subagent_resume requires 'id' and 'message'.");
                     std::shared_ptr<SubagentRunEntry> e;
                     {
                       std::lock_guard<std::mutex> ml(mgr->mu);
                       auto it = mgr->runs.find(id);
                       if (it != mgr->runs.end()) e = it->second;
                     }
                     if (!e || !e->child) return make_tool_error("Unknown subagent run id: " + id);
                     {
                       std::lock_guard<std::mutex> rl(e->mu);
                       if (!e->finished) return make_tool_error("Subagent " + id + " is still running.");
                       e->finished = false;
                       e->summary.status = "running";
                       e->summary.is_async = args.value("async", true);
                       e->summary.error_message.clear();
                       e->child->cancel_flag.store(false);
                     }
                     if (e->worker.joinable()) e->worker.join();
                     e->worker = std::thread([&parent, e, msg]() { execute_child_turn(parent, e, msg); });
                     if (!e->summary.is_async) {
                       wait_for_entry(e, args.value("timeoutMs", 1800000), tctx.cancel_flag);
                       SubagentRunSummary snap;
                       {
                         std::lock_guard<std::mutex> rl(e->mu);
                         snap = e->summary;
                       }
                       return make_tool_text(
                           format_run_result_text(snap, e->max_output_bytes, e->max_output_lines, e->output_mode));
                     }
                     return make_tool_text("Resumed subagent " + id + " in background.");
                   }});

  // 7. subagent_stop
  tools.push_back(
      {{"subagent_stop",
        "Stop one running subagent by id or all running subagents.",
        {{"type", "object"}, {"properties", {{"id", {{"type", "string"}}}, {"all", {{"type", "boolean"}}}}}}},
       [&parent](const nlohmann::json& args, ToolContext&) -> ToolResult {
         auto mgr = parent.subagents;
         if (!mgr) return make_tool_text("No subagent runs.");
         const std::string id = args.value("id", "");
         const bool stop_all = args.value("all", false);
         const int stopped = subagent_stop_runs(mgr, id, stop_all);
         if (stopped < 0) return make_tool_error("Unknown subagent run id: " + id);
         return make_tool_text("Requested stop for " + std::to_string(stopped) + " subagent run(s).");
       }});

  return tools;
}
