#include "tui/tui.hpp"
#include "core/json_util.hpp"
#include "core/tools.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>

#include <ftxui/component/component.hpp>
#include <ftxui/component/screen_interactive.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/color.hpp>

static ftxui::Color to_ftxui_color(const Theme& theme, const std::string& token) {
  const RgbColor c = theme_color(theme, token);
  if (c.is_default) return ftxui::Color::Default;
  return ftxui::Color::RGB(c.r, c.g, c.b);
}

static std::string thinking_border_token(ThinkingLevel lvl) {
  switch (lvl) {
    case ThinkingLevel::Off: return "thinkingOff";
    case ThinkingLevel::Minimal: return "thinkingMinimal";
    case ThinkingLevel::Low: return "thinkingLow";
    case ThinkingLevel::Medium: return "thinkingMedium";
    case ThinkingLevel::High: return "thinkingHigh";
    case ThinkingLevel::XHigh: return "thinkingXhigh";
    case ThinkingLevel::Max: return "thinkingMax";
  }
  return "border";
}

static std::string format_tokens_compact(std::int64_t count) {
  char buf[32];
  if (count < 1000) std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(count));
  else if (count < 10000) std::snprintf(buf, sizeof(buf), "%.1fk", static_cast<double>(count) / 1000.0);
  else if (count < 1000000) std::snprintf(buf, sizeof(buf), "%lldk", static_cast<long long>(count / 1000));
  else std::snprintf(buf, sizeof(buf), "%.1fM", static_cast<double>(count) / 1000000.0);
  return buf;
}

static std::string format_cwd_tilde(const std::string& cwd) {
  const std::string home = home_dir().string();
  if (cwd == home) return "~";
  if (cwd.size() > home.size() && cwd.starts_with(home + "/")) {
    return "~" + cwd.substr(home.size());
  }
  return cwd;
}

static std::string detect_git_branch(const std::string& cwd) {
  const std::string cmd = "git -C \"" + cwd + "\" rev-parse --abbrev-ref HEAD 2>/dev/null";
  if (FILE* pipe = ::popen(cmd.c_str(), "r")) {
    std::string out;
    char buf[128];
    while (std::fgets(buf, sizeof(buf), pipe) != nullptr) out.append(buf);
    const int rc = ::pclose(pipe);
    if (rc == 0) return trim_str(out);
  }
  return "";
}

static std::optional<ContentBlock> try_load_image_file(const std::string& raw_path, const std::string& cwd) {
  std::string p_str = trim_str(raw_path);
  if (p_str.size() >= 2 && ((p_str.front() == '\'' && p_str.back() == '\'') ||
                            (p_str.front() == '"' && p_str.back() == '"'))) {
    p_str = p_str.substr(1, p_str.size() - 2);
  }
  p_str = expand_tilde(p_str);
  std::filesystem::path p(p_str);
  if (p.is_relative()) p = std::filesystem::path(cwd) / p;
  std::error_code ec;
  if (!std::filesystem::exists(p, ec) || !std::filesystem::is_regular_file(p, ec)) return std::nullopt;
  const std::string ext = to_lower_str(p.extension().string());
  std::string mime;
  if (ext == ".png") mime = "image/png";
  else if (ext == ".jpg" || ext == ".jpeg") mime = "image/jpeg";
  else if (ext == ".gif") mime = "image/gif";
  else if (ext == ".webp") mime = "image/webp";
  else if (ext == ".bmp") mime = "image/bmp";
  else return std::nullopt;

  std::ifstream ifs(p, std::ios::binary | std::ios::ate);
  if (!ifs) return std::nullopt;
  const auto sz = ifs.tellg();
  if (sz <= 0) return std::nullopt;
  std::string buf(static_cast<size_t>(sz), '\0');
  ifs.seekg(0);
  ifs.read(buf.data(), sz);
  return ContentBlock{.type = "image", .data = base64_encode(buf), .mime_type = mime};
}

static std::vector<std::string> collect_workspace_files(const std::string& cwd, const std::string& query, size_t max_items = 14) {
  std::vector<std::string> matches;
  const std::string q = to_lower_str(query);
  std::error_code ec;
  for (auto it = std::filesystem::recursive_directory_iterator(cwd, std::filesystem::directory_options::skip_permission_denied, ec);
       it != std::filesystem::recursive_directory_iterator(); ++it) {
    const std::string fname = it->path().filename().string();
    if (fname == ".git" || fname == "node_modules" || fname == "build") { it.disable_recursion_pending(); continue; }
    if (!it->is_regular_file(ec)) continue;
    const std::string rel = std::filesystem::relative(it->path(), cwd, ec).generic_string();
    if (q.empty() || to_lower_str(rel).find(q) != std::string::npos) {
      matches.push_back(rel);
      if (matches.size() >= max_items * 3) break;
    }
  }
  std::sort(matches.begin(), matches.end());
  if (matches.size() > max_items) matches.resize(max_items);
  return matches;
}

struct TranscriptItem {
  std::string role; // "user", "assistant", "tool", "system", "bash"
  std::string title;
  std::string text;
  std::string thinking;
  bool is_error = false;
  bool pending = false;
};

static ftxui::Element render_pi_logo() {
  const auto coral = ftxui::Color::RGB(228, 138, 122);
  const auto blue = ftxui::Color::RGB(79, 142, 179);
  const auto yellow = ftxui::Color::RGB(234, 182, 93);
  return ftxui::vbox({
      ftxui::hbox({
          ftxui::text("▀") | ftxui::color(coral) | ftxui::bgcolor(blue),
          ftxui::text("▀█ ") | ftxui::color(coral),
      }),
      ftxui::hbox({
          ftxui::text("█▀") | ftxui::color(blue),
          ftxui::text(" "),
          ftxui::text("█") | ftxui::color(yellow),
      }),
  });
}

static ftxui::Element render_markdown_lines(const std::string& text, const Theme& theme) {
  ftxui::Elements lines;
  std::istringstream iss(text);
  std::string line;
  bool in_code_block = false;
  while (std::getline(iss, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.starts_with("```")) {
      in_code_block = !in_code_block;
      lines.push_back(ftxui::text(line) | ftxui::color(to_ftxui_color(theme, "muted")));
    } else if (in_code_block) {
      lines.push_back(ftxui::text("  " + line) | ftxui::color(to_ftxui_color(theme, "mdCodeBlock")));
    } else if (line.starts_with("#")) {
      lines.push_back(ftxui::paragraph(line) | ftxui::bold | ftxui::color(to_ftxui_color(theme, "mdHeading")));
    } else if (line.starts_with("- ") || line.starts_with("* ")) {
      lines.push_back(ftxui::hbox({
          ftxui::text("• ") | ftxui::color(to_ftxui_color(theme, "accent")),
          ftxui::paragraph(line.substr(2)) | ftxui::color(to_ftxui_color(theme, "text")) | ftxui::flex
      }));
    } else {
      lines.push_back(ftxui::paragraph(line) | ftxui::color(to_ftxui_color(theme, "text")));
    }
  }
  if (lines.empty()) lines.push_back(ftxui::text(""));
  return ftxui::vbox(std::move(lines));
}

int run_interactive_tui(AgentContext& agent, const TuiOptions& opts) {
  auto screen = (opts.mode == TuiMode::Fullscreen)
                    ? ftxui::ScreenInteractive::Fullscreen()
                    : ftxui::ScreenInteractive::FitComponent();

  std::mutex ui_mutex;
  std::vector<TranscriptItem> transcript;
  std::string streaming_text;
  std::string streaming_thinking;
  std::string status_notice;
  bool show_thinking = true;
  bool expand_tools = false;
  const std::string git_branch = detect_git_branch(agent.config.cwd);

  std::string editor_text;
  std::vector<ContentBlock> attached_images = opts.initial_images;
  std::vector<std::string> input_history;
  int history_idx = -1;
  bool ctrl_c_armed = false;

  // Picker modal state
  bool picker_active = false;
  std::string picker_title;
  std::vector<std::string> picker_labels;
  std::vector<std::string> picker_values;
  int picker_selected = 0;
  std::function<void(const std::string&)> picker_on_select;

  auto add_system_msg = [&](const std::string& msg, bool err = false) {
    std::lock_guard<std::mutex> lock(ui_mutex);
    transcript.push_back({"system", err ? "Error" : "Info", msg, "", err, false});
    screen.PostEvent(ftxui::Event::Custom);
  };

  {
    const auto ctx = session_build_context(agent.session);
    for (const auto& m : ctx.messages) {
      if (m.role == "user") {
        transcript.push_back({"user", "You", message_plain_text(m), "", false, false});
      } else if (m.role == "assistant") {
        std::string think;
        for (const auto& b : m.content) if (b.type == "thinking") think += b.thinking;
        transcript.push_back({"assistant", m.model.empty() ? "Assistant" : m.model, message_plain_text(m), think, false, false});
      } else if (m.role == "toolResult") {
        transcript.push_back({"tool", m.tool_name, tool_result_plain_text({m.content, m.details, m.is_error}), "", m.is_error, false});
      } else if (m.role == "bashExecution") {
        transcript.push_back({"bash", "$ " + m.command, m.output, "", false, false});
      } else if (m.role == "compactionSummary") {
        transcript.push_back({"system", "Compaction Summary", m.summary, "", false, false});
      }
    }
  }

  agent_add_listener(agent, [&](const nlohmann::json& ev) {
    {
      std::lock_guard<std::mutex> lock(ui_mutex);
      const std::string type = ev.value("type", "");
      if (type == "message_start" && ev.contains("message")) {
        if (ev["message"].value("role", "") == "assistant") {
          streaming_text.clear();
          streaming_thinking.clear();
        }
      } else if (type == "message_update" && ev.contains("assistantMessageEvent")) {
        const auto& ae = ev["assistantMessageEvent"];
        const std::string atype = ae.value("type", "");
        if (atype == "text_delta") streaming_text += ae.value("delta", "");
        else if (atype == "thinking_delta") streaming_thinking += ae.value("delta", "");
      } else if (type == "message_end" && ev.contains("message")) {
        if (ev["message"].value("role", "") == "assistant") {
          const auto am = agent_message_from_json(ev["message"]);
          std::string think = streaming_thinking;
          if (think.empty()) for (const auto& b : am.content) if (b.type == "thinking") think += b.thinking;
          std::string txt = message_plain_text(am);
          if (txt.empty() && am.error_message) txt = "Error: " + *am.error_message;
          transcript.push_back({"assistant", am.model, txt, think, am.stop_reason == "error", false});
          streaming_text.clear();
          streaming_thinking.clear();
        }
      } else if (type == "tool_execution_start") {
        const std::string tname = ev.value("toolName", "");
        std::string arg_hint;
        if (ev.contains("args") && ev["args"].is_object()) {
          if (ev["args"].contains("path")) arg_hint = " " + ev["args"]["path"].get<std::string>();
          else if (ev["args"].contains("command")) arg_hint = " " + ev["args"]["command"].get<std::string>();
          else if (ev["args"].contains("pattern")) arg_hint = " " + ev["args"]["pattern"].get<std::string>();
        }
        status_notice = tname + arg_hint;
        transcript.push_back({"tool", tname + arg_hint, "", "", false, true});
      } else if (type == "tool_execution_end") {
        status_notice.clear();
        const std::string tname = ev.value("toolName", "");
        const bool is_err = ev.value("isError", false);
        std::string out_txt;
        if (ev.contains("result") && ev["result"].contains("content")) {
          for (const auto& b : ev["result"]["content"]) {
            if (b.value("type", "") == "text") out_txt += b.value("text", "");
          }
        }
        if (!transcript.empty() && transcript.back().role == "tool" && transcript.back().pending) {
          transcript.back().text = out_txt;
          transcript.back().is_error = is_err;
          transcript.back().pending = false;
        } else {
          transcript.push_back({"tool", tname, out_txt, "", is_err, false});
        }
      } else if (type == "compaction_start") {
        status_notice = "Compacting...";
      } else if (type == "compaction_end") {
        status_notice.clear();
        if (ev.contains("result")) transcript.push_back({"system", "Compacted", "Context compacted successfully.", "", false, false});
      }
    }
    screen.PostEvent(ftxui::Event::Custom);
  });

  std::thread agent_thread;
  auto launch_prompt = [&](const std::string& text, const std::vector<ContentBlock>& imgs) {
    if (agent_thread.joinable()) agent_thread.join();
    {
      std::lock_guard<std::mutex> lock(ui_mutex);
      transcript.push_back({"user", "You", text, "", false, false});
    }
    screen.PostEvent(ftxui::Event::Custom);
    agent_thread = std::thread([&agent, text, imgs, &screen]() {
      agent_prompt(agent, text, imgs);
      screen.PostEvent(ftxui::Event::Custom);
    });
  };

  if (!opts.initial_prompt.empty() || !opts.initial_images.empty()) {
    launch_prompt(opts.initial_prompt, opts.initial_images);
  }

  auto handle_slash_command = [&](const std::string& input) -> bool {
    const size_t sp = input.find_first_of(" \t");
    const std::string cmd = (sp == std::string::npos) ? input : input.substr(0, sp);
    const std::string arg = (sp == std::string::npos) ? "" : trim_str(input.substr(sp + 1));

    if (cmd == "/quit" || cmd == "/exit") return true;
    if (cmd == "/new") {
      agent_abort(agent);
      if (agent_thread.joinable()) agent_thread.join();
      {
        std::lock_guard<std::mutex> lock(agent.state_mutex);
        agent.session = session_create(agent.config.agent_dir, agent.config.cwd, agent.session.session_dir, agent.session.persist);
      }
      std::lock_guard<std::mutex> lock(ui_mutex);
      transcript.clear();
      return false;
    }
    if (cmd == "/name") {
      if (arg.empty()) add_system_msg("Session name: " + (agent.session.session_name.empty() ? "(unnamed)" : agent.session.session_name));
      else {
        std::lock_guard<std::mutex> lock(agent.state_mutex);
        agent.session = session_append_session_info(std::move(agent.session), arg);
        add_system_msg("Session named: " + arg);
      }
      return false;
    }
    if (cmd == "/clone") {
      std::lock_guard<std::mutex> lock(agent.state_mutex);
      agent.session = session_clone_current(agent.session);
      add_system_msg("Cloned branch into new session: " + agent.session.header.id);
      return false;
    }
    if (cmd == "/import") {
      if (arg.empty()) add_system_msg("Usage: /import <path>", true);
      else if (auto imp = session_import_file(agent.config.agent_dir, expand_tilde(arg), agent.session.persist)) {
        std::lock_guard<std::mutex> lock(agent.state_mutex);
        agent.session = std::move(*imp);
        add_system_msg("Imported session: " + agent.session.header.id);
      } else add_system_msg("Failed to import session: " + arg, true);
      return false;
    }
    if (cmd == "/export") {
      std::optional<std::filesystem::path> dest;
      if (!arg.empty()) dest = std::filesystem::path(expand_tilde(arg));
      std::lock_guard<std::mutex> lock(agent.state_mutex);
      if (dest && dest->extension() == ".jsonl") {
        if (session_export_jsonl(agent.session, *dest)) add_system_msg("Exported JSONL: " + dest->string());
        else add_system_msg("Failed to export JSONL", true);
      } else {
        std::string written;
        if (session_export_html(agent.session, dest, written)) add_system_msg("Exported HTML: " + written);
        else add_system_msg("Failed to export HTML", true);
      }
      return false;
    }
    if (cmd == "/share") {
      std::lock_guard<std::mutex> lock(agent.state_mutex);
      const auto [ok, link] = session_share(agent.session);
      add_system_msg((ok ? "Shared: " : "Share failed: ") + link, !ok);
      return false;
    }
    if (cmd == "/compact") {
      add_system_msg("Compacting context...");
      const auto res = agent_compact(agent, arg);
      if (res.success) add_system_msg("Compacted (" + std::to_string(res.tokens_before) + " -> " + std::to_string(res.estimated_tokens_after) + " est. tokens)");
      else add_system_msg("Compaction failed: " + res.error, true);
      return false;
    }
    if (cmd == "/login") {
      const size_t sp2 = arg.find(' ');
      const std::string prov = (sp2 == std::string::npos) ? arg : arg.substr(0, sp2);
      const std::string key = (sp2 == std::string::npos) ? "" : trim_str(arg.substr(sp2 + 1));
      if (prov.empty() || key.empty()) add_system_msg("Usage: /login <provider> <api_key> (openai, anthropic, google)");
      else {
        std::lock_guard<std::mutex> lock(agent.state_mutex);
        agent.auth = auth_set_api_key(std::move(agent.auth), prov, key);
        add_system_msg("Saved API key for " + prov);
      }
      return false;
    }
    if (cmd == "/logout") {
      if (arg.empty()) add_system_msg("Usage: /logout <provider>");
      else {
        std::lock_guard<std::mutex> lock(agent.state_mutex);
        auto [next_auth, removed] = auth_remove_credential(std::move(agent.auth), arg);
        agent.auth = std::move(next_auth);
        add_system_msg(removed ? ("Removed credentials for " + arg) : ("No stored credentials for " + arg));
      }
      return false;
    }
    if (cmd == "/model") {
      if (!arg.empty()) {
        if (auto m = models_resolve_pattern(agent.models, arg)) {
          agent_set_model(agent, m->model);
          if (m->thinking) agent_set_thinking_level(agent, *m->thinking);
          add_system_msg("Model set to " + m->model.provider + "/" + m->model.id);
        } else add_system_msg("Model not found: " + arg, true);
      } else {
        picker_title = "Select Model";
        picker_labels.clear();
        picker_values.clear();
        picker_selected = 0;
        for (const auto& m : agent.models.models) {
          picker_labels.push_back(m.provider + "/" + m.id + "  (" + m.name + ")");
          picker_values.push_back(m.provider + "/" + m.id);
        }
        picker_on_select = [&](const std::string& val) {
          if (auto m = models_resolve_pattern(agent.models, val)) {
            agent_set_model(agent, m->model);
            add_system_msg("Model set to " + m->model.provider + "/" + m->model.id);
          }
        };
        picker_active = true;
      }
      return false;
    }
    if (cmd == "/scoped-models") {
      if (arg.empty()) {
        std::string cur;
        for (const auto& p : agent.models.scoped_patterns) cur += p + " ";
        add_system_msg("Scoped models: " + (cur.empty() ? "(all)" : cur) + "\nUsage: /scoped-models <pat1> <pat2> ...");
      } else {
        auto pats = split_shell_args(arg);
        std::lock_guard<std::mutex> lock(agent.state_mutex);
        agent.models = models_set_scoped(std::move(agent.models), pats);
        add_system_msg("Updated scoped models (" + std::to_string(pats.size()) + " patterns)");
      }
      return false;
    }
    if (cmd == "/thinking") {
      if (arg.empty()) {
        picker_title = "Select Thinking Level";
        picker_labels.clear();
        picker_values.clear();
        picker_selected = 0;
        for (auto l : available_thinking_levels(agent.model)) {
          picker_labels.push_back(thinking_to_string(l));
          picker_values.push_back(thinking_to_string(l));
        }
        picker_on_select = [&](const std::string& val) {
          if (auto lvl = parse_thinking_level(val)) {
            agent_set_thinking_level(agent, *lvl);
            add_system_msg("Thinking level: " + thinking_to_string(agent.thinking_level));
          }
        };
        picker_active = true;
      } else if (auto lvl = parse_thinking_level(arg)) {
        agent_set_thinking_level(agent, *lvl);
        add_system_msg("Thinking level: " + thinking_to_string(agent.thinking_level));
      } else add_system_msg("Invalid thinking level: " + arg, true);
      return false;
    }
    if (cmd == "/resume") {
      const auto list = session_list(agent.session, false);
      if (list.empty()) add_system_msg("No saved sessions for this directory.");
      else {
        picker_title = "Resume Session";
        picker_labels.clear();
        picker_values.clear();
        picker_selected = 0;
        for (const auto& s : list) {
          picker_labels.push_back((s.name.empty() ? s.id.substr(0, 8) : s.name) + " - " + s.first_message.substr(0, 48));
          picker_values.push_back(s.path);
        }
        picker_on_select = [&](const std::string& path) {
          if (auto loaded = session_load_file(agent.config.agent_dir, path, agent.session.persist)) {
            std::lock_guard<std::mutex> lock(agent.state_mutex);
            agent.session = std::move(*loaded);
            add_system_msg("Resumed session: " + agent.session.header.id);
          }
        };
        picker_active = true;
      }
      return false;
    }
    if (cmd == "/fork") {
      const auto msgs = session_get_fork_messages(agent.session);
      if (msgs.empty()) add_system_msg("No user messages to fork from.");
      else {
        picker_title = "Fork From Message";
        picker_labels.clear();
        picker_values.clear();
        picker_selected = 0;
        for (const auto& [eid, txt] : msgs) {
          picker_labels.push_back(eid + ": " + txt.substr(0, 56));
          picker_values.push_back(eid);
        }
        picker_on_select = [&](const std::string& eid) {
          std::lock_guard<std::mutex> lock(agent.state_mutex);
          if (auto res = session_fork_from(agent.session, eid)) {
            agent.session = std::move(res->first);
            editor_text = res->second;
            add_system_msg("Forked into new session: " + agent.session.header.id);
          }
        };
        picker_active = true;
      }
      return false;
    }
    if (cmd == "/tree") {
      if (agent.session.entries.empty()) add_system_msg("Session tree is empty.");
      else {
        picker_title = "Navigate Session Tree";
        picker_labels.clear();
        picker_values.clear();
        picker_selected = 0;
        for (const auto& e : agent.session.entries) {
          std::string lbl = e.id + " [" + e.type + "]";
          if (e.message) lbl += " " + e.message->role + ": " + message_plain_text(*e.message).substr(0, 44);
          picker_labels.push_back(lbl);
          picker_values.push_back(e.id);
        }
        picker_on_select = [&](const std::string& eid) {
          std::lock_guard<std::mutex> lock(agent.state_mutex);
          auto [next_sess, ok] = session_branch_to(std::move(agent.session), eid);
          agent.session = std::move(next_sess);
          if (ok) add_system_msg("Branched to entry " + eid);
        };
        picker_active = true;
      }
      return false;
    }
    if (cmd == "/mcp") {
      std::lock_guard<std::mutex> lock(*agent.mcp_mutex);
      if (arg.starts_with("reconnect ")) {
        const std::string sname = trim_str(arg.substr(10));
        agent.mcp = mcp_connect_server(std::move(agent.mcp), sname);
        const bool ok = agent.mcp.servers.contains(sname) && agent.mcp.servers.at(sname).connected;
        add_system_msg(ok ? ("Reconnected MCP server: " + sname) : ("Failed to reconnect: " + sname), !ok);
      } else if (arg.starts_with("enable ")) {
        const std::string sname = trim_str(arg.substr(7));
        agent.mcp = mcp_set_enabled(std::move(agent.mcp), sname, true);
        add_system_msg("Enabled MCP server: " + sname);
      } else if (arg.starts_with("disable ")) {
        const std::string sname = trim_str(arg.substr(8));
        agent.mcp = mcp_set_enabled(std::move(agent.mcp), sname, false);
        add_system_msg("Disabled MCP server: " + sname);
      } else if (agent.mcp.servers.empty()) {
        add_system_msg("No MCP servers configured. Add to ~/.pi/agent/mcp.json or .pi/mcp.json.");
      } else {
        std::ostringstream oss;
        for (const auto& [_, s] : agent.mcp.servers) {
          oss << s.config.name << " [" << (s.connected ? "connected" : "disconnected")
              << ", enabled=" << (s.config.enabled ? "true" : "false")
              << ", tools=" << s.tools.size() << "]";
          if (!s.last_error.empty()) oss << " err=" << s.last_error;
          oss << "\n";
        }
        add_system_msg(oss.str());
      }
      return false;
    }
    if (cmd == "/hotkeys") {
      std::ostringstream oss;
      for (const auto& [act, keys] : agent.ext.keybindings) {
        oss << act << ": ";
        for (size_t i = 0; i < keys.size(); ++i) { if (i > 0) oss << ", "; oss << keys[i]; }
        oss << "\n";
      }
      add_system_msg(oss.str());
      return false;
    }
    if (cmd == "/reload") {
      std::lock_guard<std::mutex> lock(agent.state_mutex);
      agent.ext = ext_load(agent.config.agent_dir, agent.config.cwd);
      agent.models = models_load(agent.config.agent_dir);
      {
        std::lock_guard<std::mutex> mlock(*agent.mcp_mutex);
        agent.mcp = mcp_disconnect_all(std::move(agent.mcp));
        agent.mcp = mcp_connect_all(mcp_load(agent.config.agent_dir, agent.config.cwd));
      }
      add_system_msg("Reloaded keybindings, skills, templates, themes, models, and MCP.");
      return false;
    }
    if (cmd == "/help") {
      add_system_msg("Commands: /new /resume /name /fork /clone /import /export /share /tree /compact /login /logout /model /scoped-models /thinking /mcp /skill:name /hotkeys /reload /quit");
      return false;
    }

    if (const auto expanded = ext_try_expand_input(agent.ext, input)) {
      launch_prompt(*expanded, attached_images);
      attached_images.clear();
      return false;
    }
    add_system_msg("Unknown command: " + cmd + ". Type /help for commands.", true);
    return false;
  };

  ftxui::InputOption input_opt;
  input_opt.multiline = true;
  input_opt.transform = [&](ftxui::InputState state) {
    state.element |= ftxui::color(to_ftxui_color(agent.ext.active_theme, "text"));
    return state.element;
  };
  auto editor_input = ftxui::Input(&editor_text, "", input_opt);

  ftxui::MenuOption menu_opt;
  auto picker_menu = ftxui::Menu(&picker_labels, &picker_selected, menu_opt);

  auto root_container = ftxui::Container::Vertical({editor_input, picker_menu});

  auto renderer = ftxui::Renderer(root_container, [&] {
    std::lock_guard<std::mutex> lock(ui_mutex);
    const Theme& theme = agent.ext.active_theme;

    ftxui::Elements items_dom;
    // Pi header with 2-line pixel logo + version + keybinding hints
    items_dom.push_back(ftxui::vbox({
        ftxui::hbox({
            ftxui::text(" "),
            render_pi_logo(),
            ftxui::text("  "),
            ftxui::vbox({
                ftxui::hbox({
                    ftxui::text("epsilon") | ftxui::bold | ftxui::color(to_ftxui_color(theme, "accent")),
                    ftxui::text(" v0.1.0") | ftxui::color(to_ftxui_color(theme, "muted")),
                    ftxui::text("  ·  ") | ftxui::color(to_ftxui_color(theme, "dim")),
                    ftxui::text("esc") | ftxui::color(to_ftxui_color(theme, "dim")),
                    ftxui::text(" interrupt  ") | ftxui::color(to_ftxui_color(theme, "muted")),
                    ftxui::text("ctrl+c") | ftxui::color(to_ftxui_color(theme, "dim")),
                    ftxui::text(" clear  ") | ftxui::color(to_ftxui_color(theme, "muted")),
                    ftxui::text("ctrl+d") | ftxui::color(to_ftxui_color(theme, "dim")),
                    ftxui::text(" exit") | ftxui::color(to_ftxui_color(theme, "muted")),
                }),
                ftxui::hbox({
                    ftxui::text("shift+tab") | ftxui::color(to_ftxui_color(theme, "dim")),
                    ftxui::text(" thinking  ") | ftxui::color(to_ftxui_color(theme, "muted")),
                    ftxui::text("ctrl+l") | ftxui::color(to_ftxui_color(theme, "dim")),
                    ftxui::text(" model  ") | ftxui::color(to_ftxui_color(theme, "muted")),
                    ftxui::text("ctrl+o") | ftxui::color(to_ftxui_color(theme, "dim")),
                    ftxui::text(" tools  ") | ftxui::color(to_ftxui_color(theme, "muted")),
                    ftxui::text("ctrl+t") | ftxui::color(to_ftxui_color(theme, "dim")),
                    ftxui::text(" thoughts  ") | ftxui::color(to_ftxui_color(theme, "muted")),
                    ftxui::text("/help") | ftxui::color(to_ftxui_color(theme, "dim")),
                }),
            }),
        }),
        ftxui::text("")
    }));

    for (const auto& item : transcript) {
      if (item.role == "user") {
        // Exact pi UserMessageComponent: padded full-width userMessageBg box, no '>' prefix
        items_dom.push_back(
            ftxui::vbox({
                ftxui::text(""),
                ftxui::hbox({
                    ftxui::text(" "),
                    ftxui::paragraph(item.text) | ftxui::color(to_ftxui_color(theme, "userMessageText")) | ftxui::flex,
                    ftxui::text(" "),
                }),
                ftxui::text("")
            }) | ftxui::bgcolor(to_ftxui_color(theme, "userMessageBg"))
        );
      } else if (item.role == "assistant") {
        ftxui::Elements a_parts;
        if (show_thinking && !item.thinking.empty()) {
          a_parts.push_back(ftxui::paragraph(item.thinking) | ftxui::dim | ftxui::color(to_ftxui_color(theme, "thinkingText")));
          a_parts.push_back(ftxui::text(""));
        }
        if (item.is_error) {
          a_parts.push_back(ftxui::paragraph(item.text) | ftxui::color(to_ftxui_color(theme, "error")));
        } else {
          a_parts.push_back(render_markdown_lines(item.text, theme));
        }
        items_dom.push_back(ftxui::hbox({
            ftxui::text(" "),
            ftxui::vbox(std::move(a_parts)) | ftxui::flex,
            ftxui::text(" ")
        }));
      } else if (item.role == "tool") {
        const std::string bg_tok = item.pending ? "toolPendingBg" : (item.is_error ? "toolErrorBg" : "toolSuccessBg");
        ftxui::Elements t_lines;
        t_lines.push_back(ftxui::hbox({
            ftxui::text(" "),
            ftxui::text(item.title) | ftxui::bold | ftxui::color(to_ftxui_color(theme, "toolTitle"))
        }));
        if (!item.text.empty()) {
          std::istringstream iss(item.text);
          std::string line;
          int count = 0;
          int total_lines = 0;
          while (std::getline(iss, line)) {
            ++total_lines;
            if (expand_tools || count < 6) {
              if (line.starts_with("+") && !line.starts_with("+++")) {
                t_lines.push_back(ftxui::text(" " + line) | ftxui::color(to_ftxui_color(theme, "toolDiffAdded")));
              } else if (line.starts_with("-") && !line.starts_with("---")) {
                t_lines.push_back(ftxui::text(" " + line) | ftxui::color(to_ftxui_color(theme, "toolDiffRemoved")));
              } else {
                t_lines.push_back(ftxui::text(" " + line) | ftxui::color(to_ftxui_color(theme, "toolOutput")));
              }
              ++count;
            }
          }
          if (!expand_tools && total_lines > 6) {
            t_lines.push_back(ftxui::text(" ... (" + std::to_string(total_lines - 6) + " more lines, Ctrl+O to expand)") |
                              ftxui::color(to_ftxui_color(theme, "dim")));
          }
        }
        items_dom.push_back(ftxui::vbox(std::move(t_lines)) | ftxui::bgcolor(to_ftxui_color(theme, bg_tok)));
      } else if (item.role == "bash") {
        items_dom.push_back(ftxui::vbox({
            ftxui::text(" " + item.title) | ftxui::bold | ftxui::color(to_ftxui_color(theme, "bashMode")),
            ftxui::hbox({ftxui::text(" "), ftxui::paragraph(item.text) | ftxui::color(to_ftxui_color(theme, "toolOutput")) | ftxui::flex})
        }) | ftxui::bgcolor(to_ftxui_color(theme, "toolPendingBg")));
      } else {
        items_dom.push_back(ftxui::hbox({
            ftxui::text(" "),
            ftxui::paragraph(item.text) | ftxui::color(to_ftxui_color(theme, item.is_error ? "error" : "muted")) | ftxui::flex
        }));
      }
      items_dom.push_back(ftxui::text(""));
    }

    if (agent.streaming.load()) {
      ftxui::Elements s_parts;
      if (show_thinking && !streaming_thinking.empty()) {
        s_parts.push_back(ftxui::paragraph(streaming_thinking) | ftxui::dim | ftxui::color(to_ftxui_color(theme, "thinkingText")));
      }
      if (!streaming_text.empty()) {
        s_parts.push_back(render_markdown_lines(streaming_text, theme));
      } else {
        s_parts.push_back(ftxui::text(status_notice.empty() ? "Thinking..." : status_notice) |
                          ftxui::color(to_ftxui_color(theme, "accent")));
      }
      items_dom.push_back(ftxui::hbox({ftxui::text(" "), ftxui::vbox(std::move(s_parts)) | ftxui::flex}));
    }

    auto transcript_view = ftxui::vbox(std::move(items_dom)) | ftxui::yframe | ftxui::vscroll_indicator | ftxui::flex;

    const std::string border_tok = (!editor_text.empty() && editor_text[0] == '!')
                                       ? "bashMode"
                                       : thinking_border_token(agent.thinking_level);
    const auto border_col = to_ftxui_color(theme, border_tok);

    ftxui::Elements editor_status_parts;
    if (!attached_images.empty()) {
      editor_status_parts.push_back(ftxui::text("[Images: " + std::to_string(attached_images.size()) + "] ") |
                                    ftxui::color(to_ftxui_color(theme, "warning")));
    }
    const size_t pending = agent_pending_count(agent);
    if (pending > 0) {
      editor_status_parts.push_back(ftxui::text("[Queued: " + std::to_string(pending) + " · option+up to edit] ") |
                                    ftxui::color(to_ftxui_color(theme, "warning")));
    }

    auto editor_box = ftxui::vbox({
        ftxui::separatorLight() | ftxui::color(border_col),
        ftxui::hbox({ftxui::text(" "), editor_input->Render() | ftxui::flex, ftxui::text(" ")}),
        ftxui::separatorLight() | ftxui::color(border_col)
    });

    // Exact 2-line pi FooterComponent
    const auto stats = session_get_stats(agent.session);
    const auto sctx = session_build_context(agent.session);
    const std::int64_t est_ctx = estimate_context_tokens(sctx.messages);
    const double ctx_pct = agent.model.context_window > 0
                               ? (100.0 * static_cast<double>(est_ctx) / static_cast<double>(agent.model.context_window))
                               : 0.0;

    std::string left_loc = format_cwd_tilde(agent.config.cwd);
    if (!git_branch.empty()) left_loc += " (" + git_branch + ")";
    if (!agent.session.session_name.empty()) left_loc += " • " + agent.session.session_name;

    std::ostringstream stats_ss;
    if (stats.tokens.input > 0) stats_ss << "↑" << format_tokens_compact(stats.tokens.input) << " ";
    if (stats.tokens.output > 0) stats_ss << "↓" << format_tokens_compact(stats.tokens.output) << " ";
    if (stats.tokens.cache_read > 0) stats_ss << "R" << format_tokens_compact(stats.tokens.cache_read) << " ";
    if (stats.tokens.cost > 0.0) {
      char cbuf[32];
      std::snprintf(cbuf, sizeof(cbuf), "$%.3f ", stats.tokens.cost);
      stats_ss << cbuf;
    }
    char pct_buf[64];
    std::snprintf(pct_buf, sizeof(pct_buf), "%.1f%%/%s%s", ctx_pct,
                  format_tokens_compact(agent.model.context_window).c_str(),
                  agent.config.auto_compaction ? " (auto)" : "");

    const std::string ctx_tok = (ctx_pct > 90.0) ? "error" : ((ctx_pct > 70.0) ? "warning" : "dim");
    const std::string think_str = (agent.thinking_level == ThinkingLevel::Off)
                                      ? "thinking off"
                                      : thinking_to_string(agent.thinking_level);
    const std::string right_model = "(" + agent.model.provider + ") " + agent.model.id +
                                    (agent.model.reasoning ? (" • " + think_str) : "");

    auto footer = ftxui::vbox({
        ftxui::hbox({
            ftxui::text(" " + left_loc) | ftxui::color(to_ftxui_color(theme, "dim")),
            ftxui::filler(),
            ftxui::hbox(std::move(editor_status_parts))
        }),
        ftxui::hbox({
            ftxui::text(" " + stats_ss.str()) | ftxui::color(to_ftxui_color(theme, "dim")),
            ftxui::text(pct_buf) | ftxui::color(to_ftxui_color(theme, ctx_tok)),
            ftxui::filler(),
            ftxui::text(right_model + " ") | ftxui::color(to_ftxui_color(theme, "dim"))
        })
    });

    auto main_layout = ftxui::vbox({transcript_view, editor_box, footer});
    if (picker_active) {
      auto modal = ftxui::vbox({
                       ftxui::text(" " + picker_title + " ") | ftxui::bold | ftxui::color(to_ftxui_color(theme, "accent")),
                       ftxui::separator(),
                       picker_menu->Render() | ftxui::vscroll_indicator | ftxui::frame | ftxui::size(ftxui::HEIGHT, ftxui::LESS_THAN, 14)
                   }) |
                   ftxui::border |
                   ftxui::bgcolor(to_ftxui_color(theme, "toolPendingBg")) |
                   ftxui::size(ftxui::WIDTH, ftxui::LESS_THAN, 80);
      return ftxui::dbox({main_layout, modal | ftxui::center});
    }
    return main_layout;
  });

  auto app = ftxui::CatchEvent(renderer, [&](ftxui::Event ev) {
    if (ev == ftxui::Event::Custom) return true;

    if (picker_active) {
      if (ev == ftxui::Event::Escape) { picker_active = false; return true; }
      if (ev == ftxui::Event::Return && !picker_values.empty()) {
        const std::string chosen = picker_values[static_cast<size_t>(picker_selected)];
        auto fn = picker_on_select;
        picker_active = false;
        if (fn) fn(chosen);
        return true;
      }
      return picker_menu->OnEvent(ev);
    }

    if (ev.input() == "\x04" && editor_text.empty()) { screen.Exit(); return true; } // Ctrl+D
    if (ev.input() == "\x03") { // Ctrl+C
      if (!editor_text.empty()) { editor_text.clear(); ctrl_c_armed = false; }
      else if (ctrl_c_armed) { screen.Exit(); }
      else { ctrl_c_armed = true; add_system_msg("Press Ctrl+C again to exit."); }
      return true;
    }
    ctrl_c_armed = false;

    if (ev == ftxui::Event::Escape) {
      if (agent.streaming.load()) {
        agent_abort(agent);
        const auto [st, fu] = agent_clear_queue(agent);
        std::string restored;
        for (const auto& s : st) restored += (restored.empty() ? "" : "\n") + s;
        for (const auto& f : fu) restored += (restored.empty() ? "" : "\n") + f;
        if (!restored.empty()) editor_text = restored;
      }
      return true;
    }
    if (ev.input() == "\x1b[1;3A") { // Alt+Up
      const auto [st, fu] = agent_clear_queue(agent);
      std::string restored;
      for (const auto& s : st) restored += (restored.empty() ? "" : "\n") + s;
      for (const auto& f : fu) restored += (restored.empty() ? "" : "\n") + f;
      if (!restored.empty()) editor_text = restored;
      return true;
    }
    if (ev == ftxui::Event::TabReverse) { // Shift+Tab
      agent_set_thinking_level(agent, next_thinking_level(agent.model, agent.thinking_level));
      return true;
    }
    if (ev.input() == "\x0c") { handle_slash_command("/model"); return true; } // Ctrl+L
    if (ev.input() == "\x10") { // Ctrl+P
      const auto& all = agent.models.models;
      if (!all.empty()) {
        size_t idx = 0;
        for (size_t i = 0; i < all.size(); ++i) {
          if (all[i].provider == agent.model.provider && all[i].id == agent.model.id) { idx = (i + 1) % all.size(); break; }
        }
        agent_set_model(agent, all[idx]);
      }
      return true;
    }
    if (ev.input() == "\x0f") { expand_tools = !expand_tools; return true; } // Ctrl+O
    if (ev.input() == "\x14") { show_thinking = !show_thinking; return true; } // Ctrl+T
    if (ev.input() == "\x07") { // Ctrl+G
      const std::filesystem::path tmp = std::filesystem::temp_directory_path() / ("epsilon-edit-" + generate_short_id() + ".md");
      { std::ofstream ofs(tmp, std::ios::trunc); ofs << editor_text; }
      const char* ed = std::getenv("VISUAL");
      if (!ed || !*ed) ed = std::getenv("EDITOR");
      if (!ed || !*ed) ed = "vi";
      const std::string cmd = std::string(ed) + " \"" + tmp.string() + "\"";
      screen.WithRestoredIO([&]() { std::system(cmd.c_str()); })();
      if (std::ifstream ifs(tmp); ifs) {
        std::ostringstream oss;
        oss << ifs.rdbuf();
        editor_text = oss.str();
        if (!editor_text.empty() && editor_text.back() == '\n') editor_text.pop_back();
      }
      std::error_code ec;
      std::filesystem::remove(tmp, ec);
      return true;
    }
    if (ev == ftxui::Event::Tab) {
      if (const auto at_pos = editor_text.rfind('@'); at_pos != std::string::npos) {
        const std::string query = editor_text.substr(at_pos + 1);
        const auto files = collect_workspace_files(agent.config.cwd, query);
        if (files.size() == 1) editor_text = editor_text.substr(0, at_pos + 1) + files[0];
        else if (!files.empty()) {
          picker_title = "Select File (@" + query + ")";
          picker_labels = files;
          picker_values = files;
          picker_selected = 0;
          picker_on_select = [&, at_pos](const std::string& chosen) { editor_text = editor_text.substr(0, at_pos + 1) + chosen; };
          picker_active = true;
        }
        return true;
      }
      if (!editor_text.empty() && editor_text[0] == '/') {
        std::vector<std::string> cmds = {"/new", "/resume", "/name", "/fork", "/clone", "/import",
                                         "/export", "/share", "/tree", "/compact", "/login", "/logout",
                                         "/model", "/scoped-models", "/thinking", "/mcp", "/hotkeys", "/reload", "/help"};
        for (const auto& s : agent.ext.skills) cmds.push_back("/skill:" + s.name);
        for (const auto& t : agent.ext.templates) cmds.push_back("/" + t.name);
        std::vector<std::string> matches;
        for (const auto& c : cmds) if (c.starts_with(editor_text)) matches.push_back(c);
        if (matches.size() == 1) editor_text = matches[0] + " ";
        else if (!matches.empty()) {
          picker_title = "Commands";
          picker_labels = matches;
          picker_values = matches;
          picker_selected = 0;
          picker_on_select = [&](const std::string& chosen) { editor_text = chosen + " "; };
          picker_active = true;
        }
        return true;
      }
    }

    // Alt+Enter -> queue follow-up
    if (ev.input() == "\x1b\r" || ev.input() == "\x1b\n") {
      const std::string txt = trim_str(editor_text);
      if (!txt.empty()) {
        editor_text.clear();
        if (agent.streaming.load()) { agent_follow_up(agent, txt, attached_images); attached_images.clear(); }
        else { launch_prompt(txt, attached_images); attached_images.clear(); }
      }
      return true;
    }
    // Shift+Enter -> newline
    if (ev.input() == "\x1b[13;2u" || ev.input() == "\x1b[27;2;13~") {
      editor_text.push_back('\n');
      return true;
    }
    // Enter -> submit / steer / inline shell / slash command
    if (ev == ftxui::Event::Return) {
      const std::string txt = trim_str(editor_text);
      if (txt.empty() && attached_images.empty()) return true;
      editor_text.clear();
      input_history.push_back(txt);
      history_idx = -1;

      if (auto img = try_load_image_file(txt, agent.config.cwd)) {
        attached_images.push_back(*img);
        add_system_msg("Attached image: " + txt);
        return true;
      }

      if (txt.starts_with("!!")) {
        const std::string scmd = trim_str(txt.substr(2));
        ToolContext tctx{.cwd = agent.config.cwd};
        const char* sh = std::getenv("SHELL");
        const auto r = run_shell_command((sh && *sh) ? sh : "/bin/bash", {"-c"}, scmd, 0.0, tctx);
        std::lock_guard<std::mutex> lock(ui_mutex);
        transcript.push_back({"bash", "!! " + scmd, r.output, "", r.exit_code != 0, false});
      } else if (txt.starts_with("!")) {
        const std::string scmd = trim_str(txt.substr(1));
        ToolContext tctx{.cwd = agent.config.cwd};
        const char* sh = std::getenv("SHELL");
        const auto r = run_shell_command((sh && *sh) ? sh : "/bin/bash", {"-c"}, scmd, 0.0, tctx);
        AgentMessage bm;
        bm.role = "bashExecution";
        bm.command = scmd;
        bm.output = r.output;
        bm.exit_code = r.exit_code;
        bm.exclude_from_context = false;
        bm.timestamp = now_ms();
        { std::lock_guard<std::mutex> lock(agent.state_mutex); agent.session = session_append_message(std::move(agent.session), bm); }
        std::lock_guard<std::mutex> lock(ui_mutex);
        transcript.push_back({"bash", "! " + scmd, r.output, "", r.exit_code != 0, false});
      } else if (txt.starts_with("/")) {
        if (handle_slash_command(txt)) screen.Exit();
      } else if (agent.streaming.load()) {
        agent_steer(agent, txt, attached_images);
        attached_images.clear();
      } else {
        launch_prompt(txt, attached_images);
        attached_images.clear();
      }
      return true;
    }

    if (ev == ftxui::Event::ArrowUp && editor_text.find('\n') == std::string::npos && !input_history.empty()) {
      if (history_idx < 0) history_idx = static_cast<int>(input_history.size()) - 1;
      else if (history_idx > 0) --history_idx;
      editor_text = input_history[static_cast<size_t>(history_idx)];
      return true;
    }
    if (ev == ftxui::Event::ArrowDown && editor_text.find('\n') == std::string::npos && history_idx >= 0) {
      if (history_idx + 1 < static_cast<int>(input_history.size())) {
        ++history_idx;
        editor_text = input_history[static_cast<size_t>(history_idx)];
      } else {
        history_idx = -1;
        editor_text.clear();
      }
      return true;
    }

    return editor_input->OnEvent(ev);
  });

  screen.Loop(app);
  agent_abort(agent);
  if (agent_thread.joinable()) agent_thread.join();
  return 0;
}
