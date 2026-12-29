#include "tui/tui.hpp"
#include "core/clipboard.hpp"
#include "core/image.hpp"
#include "core/json_util.hpp"
#include "core/process.hpp"
#include "core/tools.hpp"
#include "tui/render.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <sstream>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#endif

#include <ftxui/component/component.hpp>
#include <ftxui/component/screen_interactive.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/color.hpp>

// FTXUI's ScreenInteractive::Install() clears ICANON and ECHO but leaves IEXTEN
// and ISIG enabled, so macOS/BSD tty drivers intercept Ctrl+O (VDISCARD), Ctrl+V
// (VLNEXT), and Ctrl+C (VINTR -> SIGINT) before they reach stdin.
static void disable_tty_signal_flags() {
#if !defined(_WIN32)
  struct termios term{};
  constexpr tcflag_t MASK = static_cast<tcflag_t>(IEXTEN | ISIG);
  if (::isatty(STDIN_FILENO) != 0 && ::tcgetattr(STDIN_FILENO, &term) == 0) {
    if ((term.c_lflag & MASK) != 0) {
      term.c_lflag &= ~MASK;
      ::tcsetattr(STDIN_FILENO, TCSANOW, &term);
    }
  }
#endif
}

static std::string detect_git_branch(const std::string& cwd) {
  if (auto out = run_argv_capture({"git", "-C", cwd, "rev-parse", "--abbrev-ref", "HEAD"})) {
    return trim_str(*out);
  }
  return "";
}

static std::optional<ContentBlock> try_load_image_file(const std::string& raw_path, const std::string& cwd) {
  std::string p_str = trim_str(raw_path);
  if (p_str.size() >= 2 &&
      ((p_str.front() == '\'' && p_str.back() == '\'') || (p_str.front() == '"' && p_str.back() == '"'))) {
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

  const ProcessedImage img = process_image_file(p, mime, 2000, true);
  if (img.data.empty()) return std::nullopt;
  return ContentBlock{.type = "image", .data = base64_encode(img.data), .mime_type = img.mime_type};
}

static std::vector<std::string> collect_workspace_files(const std::string& cwd, const std::string& query,
                                                        std::size_t max_items = 14) {
  return find_workspace_files(cwd, query, max_items);
}

static std::string format_read_range_from_args(const nlohmann::json& args) {
  if (!args.is_object()) return "";
  const bool has_off = args.contains("offset") && args["offset"].is_number_integer();
  const bool has_lim = args.contains("limit") && args["limit"].is_number_integer();
  if (!has_off && !has_lim) return "";
  const std::int64_t start = has_off ? args["offset"].get<std::int64_t>() : 1;
  if (!has_lim) return ":" + std::to_string(start);
  const std::int64_t count = args["limit"].get<std::int64_t>();
  if (count > 0 && start > std::numeric_limits<std::int64_t>::max() - (count - 1))
    return ":" + std::to_string(start) + "-";
  if (count < 0 && start < std::numeric_limits<std::int64_t>::min() - (count + 1))
    return ":" + std::to_string(start) + "-";
  const std::int64_t end = start + count - 1;
  return ":" + std::to_string(start) + "-" + std::to_string(end);
}

static void populate_tool_call_item(TranscriptItem& ti, const std::string& tname, const nlohmann::json& args,
                                    const std::string& cwd) {
  ti.tool_name = tname;
  if (!args.is_object()) return;

  if (tname == "read") {
    const std::string raw_p = args.value("path", args.value("file_path", ""));
    ti.tool_arg = shorten_path_for_tool(raw_p, cwd);
    ti.tool_range = format_read_range_from_args(args);
  } else if (tname == "edit") {
    const std::string raw_p = args.value("path", args.value("file_path", ""));
    ti.tool_arg = shorten_path_for_tool(raw_p, cwd);
  } else if (tname == "write") {
    const std::string raw_p = args.value("path", args.value("file_path", ""));
    ti.tool_arg = shorten_path_for_tool(raw_p, cwd);
    if (args.contains("content") && args["content"].is_string()) {
      ti.text = args["content"].get<std::string>();
    }
  } else if (tname == "ls") {
    const std::string raw_p = args.value("path", "");
    ti.tool_arg = raw_p.empty() ? "." : shorten_path_for_tool(raw_p, cwd);
    if (args.contains("limit") && args["limit"].is_number_integer()) {
      ti.tool_range = " (limit " + std::to_string(args["limit"].get<std::int64_t>()) + ")";
    }
  } else if (tname == "find") {
    ti.tool_arg = args.value("pattern", "");
    const std::string raw_p = args.value("path", "");
    const std::string path_disp = raw_p.empty() ? "." : shorten_path_for_tool(raw_p, cwd);
    ti.tool_range = " in " + path_disp;
    if (args.contains("limit") && args["limit"].is_number_integer()) {
      ti.tool_range += " (limit " + std::to_string(args["limit"].get<std::int64_t>()) + ")";
    }
  } else if (tname == "grep") {
    ti.tool_arg = args.value("pattern", "");
    const std::string raw_p = args.value("path", "");
    const std::string path_disp = raw_p.empty() ? "." : shorten_path_for_tool(raw_p, cwd);
    ti.tool_range = " in " + path_disp;
    if (args.contains("glob") && args["glob"].is_string() && !args["glob"].get<std::string>().empty()) {
      ti.tool_range += " (" + args["glob"].get<std::string>() + ")";
    }
    if (args.contains("limit") && args["limit"].is_number_integer()) {
      ti.tool_range += " limit " + std::to_string(args["limit"].get<std::int64_t>());
    }
  } else if (tname == "bash") {
    ti.tool_arg = args.value("command", "");
  } else if (tname == "ask_question") {
    if (args.contains("question") && args["question"].is_string()) {
      ti.tool_arg = args["question"].get<std::string>();
    } else if (args.contains("questions") && args["questions"].is_array() && !args["questions"].empty() &&
               args["questions"][0].is_object()) {
      ti.tool_arg = args["questions"][0].value("question", "");
    }
  } else if (args.contains("path") && args["path"].is_string()) {
    ti.tool_arg = shorten_path_for_tool(args["path"].get<std::string>(), cwd);
  } else if (args.contains("pattern") && args["pattern"].is_string()) {
    ti.tool_arg = args["pattern"].get<std::string>();
  }
}

static void append_user_transcript_items(std::vector<TranscriptItem>& out, std::string_view text) {
  std::string_view rem = text;
  bool pushed_skill = false;
  while (true) {
    while (!rem.empty() && (rem.front() == '\n' || rem.front() == '\r' || rem.front() == ' ' || rem.front() == '\t')) {
      rem.remove_prefix(1);
    }
    if (!rem.starts_with("<skill ")) break;
    const std::size_t gt = rem.find('>');
    const std::size_t close = (gt != std::string_view::npos) ? rem.find("</skill>", gt + 1) : std::string_view::npos;
    if (gt == std::string_view::npos || close == std::string_view::npos) break;

    const std::string_view header = rem.substr(0, gt);
    std::string name;
    if (const std::size_t np = header.find("name=\""); np != std::string_view::npos) {
      const std::size_t nstart = np + 6;
      const std::size_t nend = header.find('"', nstart);
      if (nend != std::string_view::npos) name = std::string(header.substr(nstart, nend - nstart));
    }
    std::string_view body = rem.substr(gt + 1, close - (gt + 1));
    while (!body.empty() && (body.front() == '\n' || body.front() == '\r')) body.remove_prefix(1);
    while (!body.empty() && (body.back() == '\n' || body.back() == '\r')) body.remove_suffix(1);

    out.push_back(TranscriptItem{
        .role = "skill",
        .title = name.empty() ? "skill" : std::move(name),
        .text = std::string(body),
    });
    pushed_skill = true;
    rem.remove_prefix(close + 8);
  }
  while (!rem.empty() && (rem.front() == '\n' || rem.front() == '\r')) rem.remove_prefix(1);
  if (!rem.empty() || !pushed_skill) {
    out.push_back(TranscriptItem{.role = "user", .title = "You", .text = std::string(rem)});
  }
}

std::vector<TranscriptItem> build_transcript_from_session(const SessionState& session, const std::string& cwd) {
  std::vector<TranscriptItem> out;
  const auto ctx = session_build_context(session);
  std::unordered_map<std::string, std::pair<std::string, nlohmann::json>> tool_calls_by_id;
  for (const auto& m : ctx.messages) {
    if (m.role == "user") {
      append_user_transcript_items(out, message_plain_text(m));
    } else if (m.role == "assistant") {
      std::string think;
      for (const auto& b : m.content) {
        if (b.type == "thinking") think += b.thinking;
        else if (b.type == "toolCall" && !b.id.empty()) tool_calls_by_id[b.id] = {b.name, b.arguments};
      }
      out.push_back(TranscriptItem{
          .role = "assistant",
          .title = m.model.empty() ? "Assistant" : m.model,
          .text = message_plain_text(m),
          .thinking = think,
      });
    } else if (m.role == "toolResult") {
      TranscriptItem ti;
      ti.role = "tool";
      ti.title = m.tool_name;
      ti.tool_name = m.tool_name;
      ti.is_error = m.is_error;
      if (auto it = tool_calls_by_id.find(m.tool_call_id); it != tool_calls_by_id.end()) {
        populate_tool_call_item(ti, m.tool_name, it->second.second, cwd);
      }
      if (m.tool_name == "write" && !m.is_error && !ti.text.empty()) {
        // Keep the written file content populated from toolCall args.
      } else {
        ti.text = tool_result_plain_text({m.content, m.details, m.is_error});
      }
      if (m.tool_name == "edit" && !m.is_error && m.details.is_object()) {
        if (m.details.contains("diff") && m.details["diff"].is_string()) {
          ti.text = m.details["diff"].get<std::string>();
        }
        if (m.details.contains("firstChangedLine") && m.details["firstChangedLine"].is_number_integer()) {
          ti.tool_range = ":" + std::to_string(m.details["firstChangedLine"].get<int>());
        }
      }
      out.push_back(std::move(ti));
    } else if (m.role == "bashExecution") {
      TranscriptItem ti;
      ti.role = "bash";
      ti.title = "$ " + m.command;
      ti.text = m.output;
      ti.exclude_from_context = m.exclude_from_context;
      out.push_back(std::move(ti));
    } else if (m.role == "compactionSummary") {
      out.push_back(TranscriptItem{.role = "compaction", .text = m.summary, .tokens_before = m.tokens_before});
    }
  }
  return out;
}

bool dispatch_input_event(const ftxui::Component& input, const ftxui::Event& ev, const KeybindingMap& kb) {
  const std::string key_spec = ftxui_event_to_key_spec(ev);
  if (!key_spec.empty() && keybindings_match(kb, "tui.editor.cursorWordLeft", key_spec)) {
    input->OnEvent(ftxui::Event::ArrowLeftCtrl);
    return true;
  }
  if (!key_spec.empty() && keybindings_match(kb, "tui.editor.cursorWordRight", key_spec)) {
    input->OnEvent(ftxui::Event::ArrowRightCtrl);
    return true;
  }
  return input->OnEvent(ev);
}

int run_interactive_tui(AgentContext& agent, const TuiOptions& opts) {
  auto screen = (opts.mode == TuiMode::Fullscreen) ? ftxui::ScreenInteractive::Fullscreen()
                                                   : ftxui::ScreenInteractive::FitComponent();

  std::mutex ui_mutex;
  std::vector<TranscriptItem> transcript;
  std::string streaming_text;
  std::string streaming_thinking;
  std::string status_notice;
  bool show_thinking = true;
  bool expand_tools = false;
  bool auto_follow = true;
  float scroll_ratio = 1.0f;
  bool mouse_dragging = false;
  TextSelection selection;
  std::vector<std::vector<std::string>> captured_cells;
  ftxui::Box scrollbar_box{-1, -1, -1, -1};
  std::string toast_notice;
  std::chrono::steady_clock::time_point toast_until{};
  const std::string git_branch = detect_git_branch(agent.config.cwd);
  auto update_terminal_title = [&]() {
    const std::string label = agent.session.session_name.empty()
                                  ? format_cwd_tilde(agent.config.cwd)
                                  : (agent.session.session_name + " - " + format_cwd_tilde(agent.config.cwd));
    std::fprintf(stdout, "\x1b]0;epsilon - %s\x07", label.c_str());
    std::fflush(stdout);
  };
  update_terminal_title();

  std::string editor_text;
  int editor_cursor = 0;
  std::vector<ContentBlock> attached_images = opts.initial_images;
  const std::filesystem::path history_file = prompt_history_path(agent.config.agent_dir, agent.config.cwd);
  std::vector<std::string> input_history = prompt_history_load(history_file);
  int history_idx = -1;
  std::string history_draft;
  bool ctrl_c_armed = false;
  bool esc_armed = false;
  std::chrono::steady_clock::time_point esc_armed_until{};

  // Selector panel state (epsilon-style bordered panel above footer with live search)
  bool picker_active = false;
  std::string picker_title;
  std::string picker_hint;
  std::string picker_empty_text = "No matching items";
  std::string picker_query;
  std::vector<PickerItem> picker_all_items;
  std::vector<PickerItem> picker_filtered_items;
  int picker_selected = 0;
  bool picker_show_search = true;
  bool picker_keep_open = false;
  std::function<void(const std::string&)> picker_on_select;
  std::function<void()> picker_on_tab;

  // Interactive /login masked API key state
  bool login_active = false;
  std::string login_provider;
  std::string login_key;

  // Interactive /trust selector state
  bool trust_active = false;
  std::vector<ProjectTrustOption> trust_options;
  std::optional<ProjectTrustStoreEntry> trust_saved_decision;
  int trust_selected = 0;

  // Fullscreen Session Tree state
  bool tree_active = false;
  std::string tree_query;
  std::string tree_label_text;
  int tree_filter_idx = 0;
  int tree_selected = 0;
  bool tree_show_label_time = false;
  bool tree_labeling = false;
  std::vector<SessionTreeRow> tree_all_rows;
  std::vector<SessionTreeRow> tree_filtered_rows;

  auto filter_picker_items = [&]() {
    const std::string q = to_lower_str(trim_str(picker_query));
    picker_filtered_items.clear();
    for (const auto& it : picker_all_items) {
      if (q.empty() || to_lower_str(it.primary).find(q) != std::string::npos ||
          to_lower_str(it.secondary).find(q) != std::string::npos ||
          to_lower_str(it.badge).find(q) != std::string::npos || to_lower_str(it.value).find(q) != std::string::npos) {
        picker_filtered_items.push_back(it);
      }
    }
    if (picker_filtered_items.empty()) picker_selected = 0;
    else picker_selected = std::clamp(picker_selected, 0, static_cast<int>(picker_filtered_items.size()) - 1);
  };

  auto open_picker = [&](const std::string& title, const std::string& hint, std::vector<PickerItem> items,
                         const std::function<void(const std::string&)>& on_select, bool show_search = true,
                         int initial_selected = 0, bool keep_open = false,
                         const std::function<void()>& on_tab = nullptr) {
    picker_title = title;
    picker_hint = hint;
    picker_all_items = std::move(items);
    picker_query.clear();
    picker_filtered_items = picker_all_items;
    picker_selected = initial_selected;
    picker_show_search = show_search;
    picker_keep_open = keep_open;
    picker_on_select = on_select;
    picker_on_tab = on_tab;
    picker_active = true;
  };

  // Inline autocomplete state (@file and /command)
  std::string ac_mode; // "", "file", "cmd"
  std::size_t ac_token_start = 0;
  std::vector<PickerItem> ac_items;
  int ac_selected = 0;
  bool ac_dismissed = false;
  std::string ac_last_text;

  auto refresh_autocomplete = [&]() {
    if (editor_text == ac_last_text) return;
    ac_last_text = editor_text;
    ac_dismissed = false;
    ac_mode.clear();
    ac_items.clear();
    ac_selected = 0;

    if (editor_text.empty()) return;

    // Slash command autocomplete when first line starts with '/' and has no space yet
    if (editor_text[0] == '/' && editor_text.find(' ') == std::string::npos &&
        editor_text.find('\n') == std::string::npos) {
      std::vector<std::pair<std::string, std::string>> cmds = {
          {"/new", "Start a new session"},
          {"/resume", "Resume a saved session"},
          {"/name", "Set session display name"},
          {"/fork", "Fork from a previous message"},
          {"/clone", "Clone current branch"},
          {"/import", "Import session file"},
          {"/export", "Export session to HTML or JSONL"},
          {"/share", "Share session"},
          {"/tree", "Navigate session tree"},
          {"/compact", "Compact conversation context"},
          {"/context", "Show context window usage breakdown"},
          {"/login", "Save provider API key"},
          {"/logout", "Remove provider credentials"},
          {"/model", "Select model"},
          {"/scoped-models", "Configure scoped models"},
          {"/effort", "Select reasoning effort"},
          {"/thinking", "Select thinking level"},
          {"/theme", "Select UI theme"},
          {"/mcp", "Manage MCP servers"},
          {"/skills", "Pick a skill"},
          {"/settings", "Configure epsilon settings"},
          {"/copy", "Copy last assistant message to clipboard"},
          {"/session", "Show session info and stats"},
          {"/changelog", "Show epsilon changelog"},
          {"/bug", "Show bug report template"},
          {"/hotkeys", "Show keybindings"},
          {"/trust", "Manage project trust for this directory"},
          {"/reload", "Reload config, skills, themes, MCP"},
          {"/help", "Show available commands"},
          {"/quit", "Exit epsilon"},
      };
      for (const auto& s : agent.ext.skills) cmds.push_back({"/skill:" + s.name, s.description});
      for (const auto& t : agent.ext.templates) cmds.push_back({"/" + t.name, t.description});

      const std::string q = to_lower_str(editor_text);
      const std::string q_body = (q.size() > 1) ? q.substr(1) : "";
      std::vector<PickerItem> prefix_matches;
      std::vector<PickerItem> sub_matches;
      for (const auto& [c, desc] : cmds) {
        const std::string lc = to_lower_str(c);
        const bool is_skill = lc.starts_with("/skill:");
        const std::string skill_name = is_skill ? lc.substr(7) : "";
        if (lc.starts_with(q) || (!q_body.empty() && is_skill && skill_name.starts_with(q_body))) {
          prefix_matches.push_back(PickerItem{.value = c, .primary = c, .secondary = desc});
        } else if (!q_body.empty() && lc.find(q_body) != std::string::npos) {
          sub_matches.push_back(PickerItem{.value = c, .primary = c, .secondary = desc});
        }
      }
      ac_items = std::move(prefix_matches);
      ac_items.insert(ac_items.end(), std::make_move_iterator(sub_matches.begin()),
                      std::make_move_iterator(sub_matches.end()));
      if (!ac_items.empty()) {
        ac_mode = "cmd";
        ac_token_start = 0;
      }
      return;
    }

    // @file autocomplete when typing @<query> at end of current token
    const auto at_pos = editor_text.rfind('@');
    if (at_pos != std::string::npos &&
        (at_pos == 0 || std::isspace(static_cast<unsigned char>(editor_text[at_pos - 1])))) {
      const std::string after = editor_text.substr(at_pos + 1);
      if (after.find_first_of(" \t\n\r") == std::string::npos) {
        const auto files = collect_workspace_files(agent.config.cwd, after, 30);
        for (const auto& f : files) {
          ac_items.push_back(PickerItem{.value = f, .primary = f});
        }
        ac_mode = "file";
        ac_token_start = at_pos;
      }
    }
  };

  auto add_system_msg = [&](const std::string& msg, bool err = false) {
    std::lock_guard<std::mutex> lock(ui_mutex);
    transcript.push_back(
        TranscriptItem{.role = "system", .title = err ? "Error" : "Info", .text = msg, .is_error = err});
    screen.PostEvent(ftxui::Event::Custom);
  };

  auto refresh_transcript_from_session = [&]() {
    SessionState sess_copy;
    {
      std::lock_guard<std::mutex> lock(agent.state_mutex);
      sess_copy = agent.session;
    }
    auto items = build_transcript_from_session(sess_copy, agent.config.cwd);
    {
      std::lock_guard<std::mutex> lock(ui_mutex);
      transcript = std::move(items);
      auto_follow = true;
      scroll_ratio = 1.0f;
    }
    update_terminal_title();
    screen.PostEvent(ftxui::Event::Custom);
  };

  refresh_transcript_from_session();

  std::atomic<int> spinner_frame{0};
  std::atomic<bool> spinner_stop{false};
  std::thread spinner_thread([&]() {
    while (!spinner_stop.load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(80));
      if (spinner_stop.load()) break;
      if (agent.streaming.load() || agent.compacting.load()) {
        spinner_frame.fetch_add(1);
        screen.PostEvent(ftxui::Event::Custom);
      }
    }
  });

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
          if (think.empty())
            for (const auto& b : am.content)
              if (b.type == "thinking") think += b.thinking;
          std::string txt = message_plain_text(am);
          if (txt.empty() && am.error_message) txt = "Error: " + *am.error_message;
          transcript.push_back({"assistant", am.model, txt, think, "", "", "", false, am.stop_reason == "error", false,
                                0, -1, std::nullopt});
          streaming_text.clear();
          streaming_thinking.clear();
        }
      } else if (type == "tool_execution_start") {
        const std::string tname = ev.value("toolName", "");
        TranscriptItem ti;
        ti.role = "tool";
        ti.tool_name = tname;
        if (ev.contains("args") && ev["args"].is_object()) {
          populate_tool_call_item(ti, tname, ev["args"], agent.config.cwd);
        }
        status_notice = tname + (ti.tool_arg.empty() ? "" : (" " + ti.tool_arg));
        ti.title = status_notice;
        ti.pending = true;
        ti.start_ms = now_ms();
        transcript.push_back(std::move(ti));
      } else if (type == "tool_execution_update") {
        if (!transcript.empty() && transcript.back().role == "tool" && transcript.back().pending) {
          if (transcript.back().tool_arg.empty() && ev.contains("args") && ev["args"].is_object()) {
            populate_tool_call_item(transcript.back(), transcript.back().tool_name, ev["args"], agent.config.cwd);
          }
          if (ev.contains("partialResult") && ev["partialResult"].contains("content")) {
            for (const auto& b : ev["partialResult"]["content"]) {
              if (b.value("type", "") == "text") transcript.back().text += b.value("text", "");
            }
          }
        }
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
        std::string edit_range;
        if (tname == "edit" && !is_err && ev.contains("result") && ev["result"].contains("details") &&
            ev["result"]["details"].is_object()) {
          const auto& det = ev["result"]["details"];
          if (det.contains("diff")) out_txt = det.value("diff", out_txt);
          if (det.contains("firstChangedLine") && det["firstChangedLine"].is_number_integer()) {
            edit_range = ":" + std::to_string(det["firstChangedLine"].get<int>());
          }
        }
        if (!transcript.empty() && transcript.back().role == "tool" && transcript.back().pending) {
          if (transcript.back().tool_arg.empty() && ev.contains("args") && ev["args"].is_object()) {
            populate_tool_call_item(transcript.back(), tname, ev["args"], agent.config.cwd);
          }
          if (!(tname == "write" && !is_err && !transcript.back().text.empty())) {
            transcript.back().text = out_txt;
          }
          transcript.back().is_error = is_err;
          transcript.back().pending = false;
          if (transcript.back().start_ms > 0) {
            transcript.back().duration_ms = now_ms() - transcript.back().start_ms;
          }
          if (!edit_range.empty()) transcript.back().tool_range = edit_range;
        } else {
          TranscriptItem ti;
          ti.role = "tool";
          ti.title = tname;
          ti.tool_name = tname;
          ti.tool_range = edit_range;
          ti.text = out_txt;
          ti.is_error = is_err;
          transcript.push_back(std::move(ti));
        }
      } else if (type == "compaction_start") {
        status_notice =
            (ev.value("reason", "") == "threshold") ? "Auto-compacting context..." : "Compacting context...";
      } else if (type == "compaction_end") {
        status_notice.clear();
        if (ev.contains("result")) {
          const auto& r = ev["result"];
          transcript.push_back(TranscriptItem{
              .role = "compaction",
              .text = r.value("summary", ""),
              .tokens_before = r.value("tokensBefore", std::int64_t{0}),
          });
        } else if (ev.contains("errorMessage")) {
          transcript.push_back({"system", "Error", "Compaction failed: " + ev["errorMessage"].get<std::string>(), "",
                                "", "", "", true, false, false, 0, -1, std::nullopt});
        }
      }
    }
    screen.PostEvent(ftxui::Event::Custom);
  });

  std::thread agent_thread;
  auto launch_prompt = [&](const std::string& text, const std::vector<ContentBlock>& imgs) {
    if (agent_thread.joinable()) agent_thread.join();
    {
      std::lock_guard<std::mutex> lock(ui_mutex);
      append_user_transcript_items(transcript, text);
      auto_follow = true;
      scroll_ratio = 1.0f;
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

  static constexpr const char* TREE_FILTERS[] = {"default", "no-tools", "user-only", "labeled-only", "all"};

  auto filter_tree_rows = [&]() {
    const std::string q = to_lower_str(trim_str(tree_query));
    tree_filtered_rows.clear();
    for (const auto& row : tree_all_rows) {
      if (q.empty()) {
        tree_filtered_rows.push_back(row);
        continue;
      }
      const std::string hay = to_lower_str(row.role + " " + row.summary + " " + row.label + " " + row.entry_id);
      if (hay.find(q) != std::string::npos) tree_filtered_rows.push_back(row);
    }
    if (tree_filtered_rows.empty()) {
      tree_selected = 0;
    } else {
      tree_selected = std::clamp(tree_selected, 0, static_cast<int>(tree_filtered_rows.size()) - 1);
    }
  };

  auto rebuild_tree_rows = [&](bool select_last_or_current) {
    SessionState sess_copy;
    {
      std::lock_guard<std::mutex> lock(agent.state_mutex);
      sess_copy = agent.session;
    }
    tree_all_rows = build_session_tree_rows(sess_copy, TREE_FILTERS[tree_filter_idx], agent.config.cwd);
    filter_tree_rows();
    if (select_last_or_current && !tree_filtered_rows.empty()) {
      int found = static_cast<int>(tree_filtered_rows.size()) - 1;
      for (int i = 0; i < static_cast<int>(tree_filtered_rows.size()); ++i) {
        if (tree_filtered_rows[static_cast<std::size_t>(i)].is_current) {
          found = i;
          break;
        }
      }
      tree_selected = found;
    }
  };

  auto open_tree_picker = [&](const std::string& filter_arg) {
    const std::string& target_filter = filter_arg.empty() ? agent.config.settings.tree_filter_mode : filter_arg;
    tree_filter_idx = 0;
    for (int i = 0; i < 5; ++i) {
      if (target_filter == TREE_FILTERS[i]) {
        tree_filter_idx = i;
        break;
      }
    }
    tree_query.clear();
    tree_label_text.clear();
    tree_labeling = false;
    rebuild_tree_rows(true);
    if (tree_all_rows.empty()) {
      add_system_msg("Session tree is empty for filter: " + std::string(TREE_FILTERS[tree_filter_idx]));
      return;
    }
    tree_active = true;
  };

  auto handle_slash_command = [&](const std::string& input) -> bool {
    const std::size_t sp = input.find_first_of(" \t");
    const std::string cmd = (sp == std::string::npos) ? input : input.substr(0, sp);
    const std::string arg = (sp == std::string::npos) ? "" : trim_str(input.substr(sp + 1));

    if (cmd == "/quit" || cmd == "/exit") return true;
    if (cmd == "/new") {
      agent_abort(agent);
      if (agent_thread.joinable()) agent_thread.join();
      {
        std::lock_guard<std::mutex> lock(agent.state_mutex);
        agent.session =
            session_create(agent.config.agent_dir, agent.config.cwd, agent.session.session_dir, agent.session.persist);
      }
      std::lock_guard<std::mutex> lock(ui_mutex);
      transcript.clear();
      return false;
    }
    if (cmd == "/name") {
      if (arg.empty())
        add_system_msg("Session name: " +
                       (agent.session.session_name.empty() ? "(unnamed)" : agent.session.session_name));
      else {
        std::lock_guard<std::mutex> lock(agent.state_mutex);
        agent.session = session_append_session_info(std::move(agent.session), arg);
        update_terminal_title();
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
      const auto rtok = auth_resolve_api_key(agent.auth, "radius").value_or("");
      const auto [ok, link] = session_share(agent.session, agent.config.settings.session_share_destination, rtok);
      add_system_msg((ok ? "Shared: " : "Share failed: ") + link, !ok);
      return false;
    }
    if (cmd == "/compact") {
      if (agent.streaming.load() || agent.compacting.load()) {
        add_system_msg("Agent is busy.", true);
        return false;
      }
      if (agent_thread.joinable()) agent_thread.join();
      agent_thread = std::thread([&agent, arg, &screen]() {
        agent_compact(agent, arg);
        screen.PostEvent(ftxui::Event::Custom);
      });
      return false;
    }
    if (cmd == "/login") {
      if (arg.empty()) {
        std::vector<PickerItem> items;
        for (const std::string& p : {"anthropic", "openai", "google", "openrouter", "groq", "xai", "mistral"}) {
          const bool has_key = auth_resolve_api_key(agent.auth, p).has_value();
          items.push_back(
              PickerItem{.value = p, .primary = p, .badge = has_key ? "[configured]" : "", .is_current = has_key});
        }
        open_picker(
            "Login Provider", "Select a provider to enter an API key:", std::move(items),
            [&](const std::string& prov) {
              login_provider = prov;
              login_key.clear();
              login_active = true;
            },
            false);
      } else {
        const std::size_t sp2 = arg.find(' ');
        const std::string prov = (sp2 == std::string::npos) ? arg : arg.substr(0, sp2);
        const std::string key = (sp2 == std::string::npos) ? "" : trim_str(arg.substr(sp2 + 1));
        if (prov.empty() || key.empty()) add_system_msg("Usage: /login <provider> <api_key>");
        else {
          std::lock_guard<std::mutex> lock(agent.state_mutex);
          agent.auth = auth_set_api_key(std::move(agent.auth), prov, key);
          add_system_msg("Saved API key for " + prov);
        }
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
    if (cmd == "/model" || cmd == "/models") {
      if (agent.config.use_acp && agent.acp.available_models.empty() && !agent.streaming.load()) {
        agent_refresh_acp_models(agent);
      }
      auto current_preferred_effort = [&]() -> std::string {
        if (const auto grp = models_group_for_model(agent.models.models, agent.model); grp && !grp->variants.empty()) {
          return grp->current_effort;
        }
        if (agent.thinking_level != ThinkingLevel::Off) {
          return std::string(thinking_to_string(agent.thinking_level));
        }
        return "";
      };
      if (!arg.empty()) {
        std::string pattern = arg;
        std::optional<std::string> suffix_effort;
        if (const auto colon = pattern.rfind(':'); colon != std::string::npos) {
          if (auto norm = normalize_effort_name(pattern.substr(colon + 1))) {
            suffix_effort = *norm;
            pattern = pattern.substr(0, colon);
          }
        }
        std::string prov_filter;
        std::string id_filter = pattern;
        if (const auto slash = pattern.find('/'); slash != std::string::npos) {
          prov_filter = pattern.substr(0, slash);
          id_filter = pattern.substr(slash + 1);
        }

        std::optional<Model> resolved_model;
        std::string display_id;
        bool matched_variant_group = false;

        for (const auto& m : agent.models.models) {
          if (!prov_filter.empty() && to_lower_str(m.provider) != to_lower_str(prov_filter)) continue;
          if (to_lower_str(m.id) == to_lower_str(id_filter)) {
            resolved_model = m;
            display_id = m.id;
            if (const auto g = models_group_for_model(agent.models.models, m); g && !g->variants.empty()) {
              display_id = g->base_id;
              matched_variant_group = true;
              if (suffix_effort) {
                resolved_model = models_resolve_group_effort(*g, *suffix_effort);
              }
            }
            break;
          }
        }

        if (!resolved_model) {
          const auto groups = models_group(agent.models.models, agent.model);
          for (const auto& g : groups) {
            if (!prov_filter.empty() && to_lower_str(g.provider) != to_lower_str(prov_filter)) continue;
            if (to_lower_str(g.base_id) == to_lower_str(id_filter)) {
              std::string pref;
              if (suffix_effort) {
                pref = *suffix_effort;
              } else if (const auto saved = agent_saved_thinking_level(agent, g.default_model)) {
                pref = std::string(thinking_to_string(*saved));
              } else {
                pref = current_preferred_effort();
              }
              resolved_model = models_resolve_group_effort(g, pref);
              display_id = g.base_id;
              matched_variant_group = !g.variants.empty();
              break;
            }
          }
        }

        std::optional<ThinkingLevel> fallback_thinking;
        if (!resolved_model) {
          if (auto m = models_resolve_pattern(agent.models, arg)) {
            resolved_model = m->model;
            display_id = m->model.id;
            fallback_thinking = m->thinking;
            if (const auto g = models_group_for_model(agent.models.models, m->model); g && !g->variants.empty()) {
              display_id = g->base_id;
              matched_variant_group = true;
              if (m->thinking) {
                resolved_model = models_resolve_group_effort(*g, thinking_to_string(*m->thinking));
              }
            }
          }
        }

        if (resolved_model) {
          if (agent.streaming.load() && resolved_model->api == "acp") {
            add_system_msg("Cannot change ACP model while a response is streaming.", true);
            return false;
          }
          if (agent_set_model(agent, *resolved_model)) {
            if (!matched_variant_group && fallback_thinking) agent_set_thinking_level(agent, *fallback_thinking);
            add_system_msg("Model set to " + resolved_model->provider + "/" + display_id);
          } else {
            const std::string err = agent.acp.last_error.empty() ? "Failed to set model" : agent.acp.last_error;
            add_system_msg("Failed to set model: " + err, true);
          }
        } else add_system_msg("Model not found: " + arg, true);
      } else {
        const bool has_scoped = !agent.models.scoped_patterns.empty();
        const bool use_acp_filter = !has_scoped && agent.config.use_acp;
        auto build_model_items = [&, has_scoped, use_acp_filter](bool filtered) {
          const auto groups = models_group(agent.models.models, agent.model);
          std::vector<PickerItem> items;
          int cur_idx = 0;
          for (const auto& g : groups) {
            const std::string key = g.provider + "/" + g.base_id;
            if (filtered && has_scoped) {
              const bool in_scope = std::any_of(
                  agent.models.scoped_patterns.begin(), agent.models.scoped_patterns.end(), [&](const std::string& p) {
                    if (key.find(p) != std::string::npos || g.base_id.find(p) != std::string::npos) return true;
                    return std::any_of(g.variants.begin(), g.variants.end(), [&](const ModelEffortVariant& v) {
                      const std::string vkey = v.model.provider + "/" + v.model.id;
                      return vkey.find(p) != std::string::npos || v.model.id.find(p) != std::string::npos;
                    });
                  });
              if (!in_scope) continue;
            } else if (filtered && use_acp_filter) {
              if (g.default_model.api != "acp") continue;
            }
            if (g.is_current) cur_idx = static_cast<int>(items.size());
            const std::string distinct_name = (g.base_name != g.base_id) ? ("(" + g.base_name + ")") : "";
            items.push_back(PickerItem{
                .value = key,
                .primary = g.base_id,
                .secondary = distinct_name,
                .badge = "[" + g.provider + "]",
                .is_current = g.is_current,
            });
          }
          return std::pair{std::move(items), cur_idx};
        };

        auto filter_flag = std::make_shared<bool>(has_scoped || use_acp_filter);
        auto [items, cur_idx] = build_model_items(*filter_flag);
        const std::string hint =
            has_scoped
                ? "Scope: scoped (Tab to toggle all/scoped)"
                : (use_acp_filter ? "Showing ACP models (Tab to toggle all/ACP)"
                                  : "Only showing models from configured providers. Use /login to add providers.");
        open_picker(
            "Select Model", hint, std::move(items),
            [&](const std::string& val) {
              const auto groups = models_group(agent.models.models, agent.model);
              const auto it = std::ranges::find_if(
                  groups, [&](const GroupedModel& g) { return (g.provider + "/" + g.base_id) == val; });
              if (it == groups.end()) return;
              std::string pref = current_preferred_effort();
              if (const auto saved = agent_saved_thinking_level(agent, it->default_model)) {
                pref = std::string(thinking_to_string(*saved));
              }
              const Model target = models_resolve_group_effort(*it, pref);
              if (agent.streaming.load() && target.api == "acp") {
                add_system_msg("Cannot change ACP model while a response is streaming.", true);
                return;
              }
              if (agent_set_model(agent, target)) {
                add_system_msg("Model set to " + it->provider + "/" + it->base_id);
              } else {
                const std::string err = agent.acp.last_error.empty() ? "Failed to set model" : agent.acp.last_error;
                add_system_msg("Failed to set model: " + err, true);
              }
            },
            true, cur_idx, false,
            [&, has_scoped, use_acp_filter, filter_flag, build_model_items]() {
              if (!has_scoped && !use_acp_filter) return;
              *filter_flag = !*filter_flag;
              auto [next_items, next_cur] = build_model_items(*filter_flag);
              picker_all_items = std::move(next_items);
              if (has_scoped) {
                picker_hint =
                    *filter_flag ? "Scope: scoped (Tab to toggle all/scoped)" : "Scope: all (Tab to toggle all/scoped)";
              } else {
                picker_hint = *filter_flag ? "Showing ACP models (Tab to toggle all/ACP)"
                                           : "Showing all models (Tab to toggle all/ACP)";
              }
              picker_selected = next_cur;
              filter_picker_items();
            });
      }
      return false;
    }
    if (cmd == "/scoped-models") {
      if (arg.empty()) {
        auto build_scoped_items = [&]() {
          std::vector<PickerItem> items;
          for (const auto& m : agent.models.models) {
            const std::string key = m.provider + "/" + m.id;
            const bool in_scope = std::find(agent.models.scoped_patterns.begin(), agent.models.scoped_patterns.end(),
                                            key) != agent.models.scoped_patterns.end();
            items.push_back(PickerItem{
                .value = key,
                .primary = m.id,
                .badge = "[" + m.provider + "]",
                .is_current = in_scope,
            });
          }
          return items;
        };
        open_picker(
            "Scoped Models", "Enter to toggle model in scope · Esc to close", build_scoped_items(),
            [&, build_scoped_items](const std::string& val) {
              std::lock_guard<std::mutex> lock(agent.state_mutex);
              auto pats = agent.models.scoped_patterns;
              auto it = std::find(pats.begin(), pats.end(), val);
              if (it != pats.end()) pats.erase(it);
              else pats.push_back(val);
              agent.models = models_set_scoped(std::move(agent.models), pats);
              picker_all_items = build_scoped_items();
              filter_picker_items();
            },
            true, 0, true);
      } else {
        auto pats = split_shell_args(arg);
        std::lock_guard<std::mutex> lock(agent.state_mutex);
        agent.models = models_set_scoped(std::move(agent.models), pats);
        add_system_msg("Updated scoped models (" + std::to_string(pats.size()) + " patterns)");
      }
      return false;
    }
    if (cmd == "/effort") {
      if (agent.config.use_acp && agent.acp.available_models.empty() && !agent.streaming.load()) {
        agent_refresh_acp_models(agent);
      }
      const auto grp = models_group_for_model(agent.models.models, agent.model);
      if (grp && !grp->variants.empty()) {
        auto apply_effort_variant = [&](const std::string& val) {
          const auto cur_grp = models_group_for_model(agent.models.models, agent.model);
          if (!cur_grp || cur_grp->variants.empty()) return;
          const auto target = models_find_effort_variant(*cur_grp, val);
          if (!target) {
            std::string avail;
            for (std::size_t i = 0; i < cur_grp->variants.size(); ++i) {
              if (i > 0) avail += ", ";
              avail += cur_grp->variants[i].effort;
            }
            add_system_msg(std::format("Invalid effort \"{}\" for {}. Available: {}", val, cur_grp->base_id, avail),
                           true);
            return;
          }
          if (agent.streaming.load() && target->api == "acp") {
            add_system_msg("Cannot change ACP effort while a response is streaming.", true);
            return;
          }
          if (agent_set_model(agent, *target)) {
            const auto norm = normalize_effort_name(val).value_or(val);
            if (const auto lvl = parse_thinking_level(norm)) {
              agent_save_model_thinking_level(agent, *target, *lvl);
            }
            add_system_msg(std::format("Effort set to {} ({})", norm, cur_grp->base_id));
          } else {
            const std::string err = agent.acp.last_error.empty() ? "Failed to set effort" : agent.acp.last_error;
            add_system_msg("Failed to set effort: " + err, true);
          }
        };
        if (arg.empty()) {
          std::vector<PickerItem> items;
          int cur_idx = 0;
          for (std::size_t i = 0; i < grp->variants.size(); ++i) {
            const auto& v = grp->variants[i];
            const bool is_cur = (v.model.provider == agent.model.provider && v.model.id == agent.model.id);
            if (is_cur) cur_idx = static_cast<int>(i);
            items.push_back(PickerItem{.value = v.effort, .primary = v.effort, .is_current = is_cur});
          }
          open_picker(
              "Select Effort", "Model: " + grp->base_id, std::move(items), apply_effort_variant, false, cur_idx);
        } else {
          apply_effort_variant(arg);
        }
      } else if (agent.config.use_acp && agent.model.api == "acp" && !agent.acp.available_efforts.empty()) {
        auto apply_acp_effort = [&](const std::string& val) {
          const auto norm = normalize_effort_name(val).value_or(to_lower_str(val));
          auto it = std::ranges::find_if(agent.acp.available_efforts, [&](const AcpModelInfo& opt) {
            return to_lower_str(opt.id) == norm || normalize_effort_name(opt.id).value_or("") == norm;
          });
          if (it == agent.acp.available_efforts.end()) {
            std::string avail;
            for (std::size_t i = 0; i < agent.acp.available_efforts.size(); ++i) {
              if (i > 0) avail += ", ";
              avail += agent.acp.available_efforts[i].id;
            }
            add_system_msg(std::format("Invalid effort \"{}\" for {}. Available: {}", val, agent.model.id, avail), true);
            return;
          }
          if (agent.streaming.load()) {
            add_system_msg("Cannot change ACP effort while a response is streaming.", true);
            return;
          }
          if (acp_set_effort(agent.acp, it->id)) {
            if (const auto lvl = parse_thinking_level(normalize_effort_name(it->id).value_or(it->id))) {
              agent_save_model_thinking_level(agent, agent.model, *lvl);
            }
            add_system_msg(std::format("Effort set to {} ({})", it->name, agent.model.id));
          } else {
            const std::string err = agent.acp.last_error.empty() ? "Failed to set effort" : agent.acp.last_error;
            add_system_msg("Failed to set effort: " + err, true);
          }
        };
        if (arg.empty()) {
          std::vector<PickerItem> items;
          int cur_idx = 0;
          for (std::size_t i = 0; i < agent.acp.available_efforts.size(); ++i) {
            const auto& opt = agent.acp.available_efforts[i];
            const bool is_cur = (opt.id == agent.acp.current_effort);
            if (is_cur) cur_idx = static_cast<int>(i);
            items.push_back(PickerItem{.value = opt.id, .primary = opt.name, .is_current = is_cur});
          }
          open_picker("Select Effort", "Model: " + agent.model.id, std::move(items), apply_acp_effort, false, cur_idx);
        } else {
          apply_acp_effort(arg);
        }
      } else {
        if (arg.empty()) {
          std::vector<PickerItem> items;
          int cur_idx = 0;
          const auto levels = available_thinking_levels(agent.model);
          for (std::size_t i = 0; i < levels.size(); ++i) {
            const bool is_cur = (levels[i] == agent.thinking_level);
            if (is_cur) cur_idx = static_cast<int>(i);
            const std::string s(thinking_to_string(levels[i]));
            items.push_back(PickerItem{.value = s, .primary = s, .is_current = is_cur});
          }
          open_picker(
              "Select Effort", "Model: " + agent.model.id, std::move(items),
              [&](const std::string& val) {
                if (auto lvl = parse_thinking_level(val)) {
                  agent_set_thinking_level(agent, *lvl);
                  add_system_msg(std::format("Effort set to {} ({})", thinking_to_string(agent.thinking_level),
                                             agent.model.id));
                }
              },
              false, cur_idx);
        } else if (auto norm = normalize_effort_name(arg)) {
          if (auto lvl = parse_thinking_level(*norm)) {
            agent_set_thinking_level(agent, *lvl);
            add_system_msg(
                std::format("Effort set to {} ({})", thinking_to_string(agent.thinking_level), agent.model.id));
          } else {
            add_system_msg("Invalid effort: " + arg, true);
          }
        } else {
          add_system_msg("Invalid effort: " + arg, true);
        }
      }
      return false;
    }
    if (cmd == "/thinking") {
      if (arg.empty()) {
        std::vector<PickerItem> items;
        int cur_idx = 0;
        const auto levels = available_thinking_levels(agent.model);
        for (std::size_t i = 0; i < levels.size(); ++i) {
          const bool is_cur = (levels[i] == agent.thinking_level);
          if (is_cur) cur_idx = static_cast<int>(i);
          const std::string s(thinking_to_string(levels[i]));
          items.push_back(PickerItem{.value = s, .primary = s, .is_current = is_cur});
        }
        open_picker(
            "Select Thinking Level", "", std::move(items),
            [&](const std::string& val) {
              if (auto lvl = parse_thinking_level(val)) {
                agent_set_thinking_level(agent, *lvl);
                add_system_msg(std::format("Thinking level: {}", thinking_to_string(agent.thinking_level)));
              }
            },
            false, cur_idx);
      } else if (auto lvl = parse_thinking_level(arg)) {
        agent_set_thinking_level(agent, *lvl);
        add_system_msg(std::format("Thinking level: {}", thinking_to_string(agent.thinking_level)));
      } else add_system_msg("Invalid thinking level: " + arg, true);
      return false;
    }
    if (cmd == "/resume") {
      const auto list = session_list(agent.session, false);
      std::vector<PickerItem> items;
      for (const auto& s : list) {
        if (s.message_count == 0) continue;
        items.push_back(PickerItem{
            .value = s.path,
            .primary = s.name.empty() ? s.id.substr(0, 8) : s.name,
            .secondary = s.first_message.substr(0, 48),
        });
      }
      if (items.empty()) {
        add_system_msg("No saved sessions for this directory.");
      } else {
        open_picker("Resume Session", "", std::move(items), [&](const std::string& path) {
          if (auto loaded = session_load_file(agent.config.agent_dir, path, agent.session.persist)) {
            agent_abort(agent);
            if (agent_thread.joinable()) agent_thread.join();
            if (agent.config.use_acp) acp_reset_session(agent.acp);
            std::string resumed_id;
            {
              std::lock_guard<std::mutex> lock(agent.state_mutex);
              agent.session = std::move(*loaded);
              resumed_id = agent.session.header.id;
            }
            refresh_transcript_from_session();
            add_system_msg("Resumed session: " + resumed_id);
          }
        });
      }
      return false;
    }
    if (cmd == "/fork") {
      const auto msgs = session_get_fork_messages(agent.session);
      if (msgs.empty()) add_system_msg("No user messages to fork from.");
      else {
        std::vector<PickerItem> items;
        for (const auto& [eid, txt] : msgs) {
          items.push_back(PickerItem{.value = eid, .primary = eid, .secondary = txt.substr(0, 56)});
        }
        open_picker("Fork From Message", "", std::move(items), [&](const std::string& eid) {
          std::optional<std::pair<SessionState, std::string>> forked;
          {
            std::lock_guard<std::mutex> lock(agent.state_mutex);
            forked = session_fork_from(agent.session, eid);
            if (forked) agent.session = std::move(forked->first);
          }
          if (forked) {
            if (agent.config.use_acp) acp_reset_session(agent.acp);
            editor_text = forked->second;
            refresh_transcript_from_session();
            add_system_msg("Forked into new session: " + agent.session.header.id);
          }
        });
      }
      return false;
    }
    if (cmd == "/settings") {
      auto build_settings_items = [&]() {
        return std::vector<PickerItem>{
            {.value = "auto_compaction",
             .primary = "autoCompaction",
             .secondary = agent.config.auto_compaction ? "true" : "false"},
            {.value = "auto_retry", .primary = "autoRetry", .secondary = agent.config.auto_retry ? "true" : "false"},
            {.value = "hide_thinking", .primary = "hideThinkingBlock", .secondary = show_thinking ? "false" : "true"},
            {.value = "steering_mode",
             .primary = "steeringMode",
             .secondary = (agent.steering_mode == QueueMode::All) ? "all" : "one-at-a-time"},
            {.value = "follow_up_mode",
             .primary = "followUpMode",
             .secondary = (agent.follow_up_mode == QueueMode::All) ? "all" : "one-at-a-time"},
            {.value = "tree_filter", .primary = "treeFilterMode", .secondary = agent.config.settings.tree_filter_mode},
            {.value = "share_dest",
             .primary = "sessionShareDestination",
             .secondary = agent.config.settings.session_share_destination},
        };
      };
      open_picker(
          "Settings", "Enter to toggle setting · Esc to close", build_settings_items(),
          [&](const std::string& key) {
            if (key == "auto_compaction") {
              agent.config.auto_compaction = !agent.config.auto_compaction;
              settings_patch_global(agent.config.agent_dir,
                                    {{"compaction", {{"enabled", agent.config.auto_compaction}}}});
            } else if (key == "auto_retry") {
              agent.config.auto_retry = !agent.config.auto_retry;
              settings_patch_global(agent.config.agent_dir, {{"retry", {{"enabled", agent.config.auto_retry}}}});
            } else if (key == "hide_thinking") {
              show_thinking = !show_thinking;
              settings_patch_global(agent.config.agent_dir, {{"hideThinkingBlock", !show_thinking}});
            } else if (key == "steering_mode") {
              agent.steering_mode = (agent.steering_mode == QueueMode::All) ? QueueMode::OneAtATime : QueueMode::All;
              settings_patch_global(
                  agent.config.agent_dir,
                  {{"steeringMode", agent.steering_mode == QueueMode::All ? "all" : "one-at-a-time"}});
            } else if (key == "follow_up_mode") {
              agent.follow_up_mode = (agent.follow_up_mode == QueueMode::All) ? QueueMode::OneAtATime : QueueMode::All;
              settings_patch_global(
                  agent.config.agent_dir,
                  {{"followUpMode", agent.follow_up_mode == QueueMode::All ? "all" : "one-at-a-time"}});
            } else if (key == "tree_filter") {
              static const char* filters[] = {"default", "no-tools", "user-only", "labeled-only", "all"};
              int next_i = 0;
              for (int i = 0; i < 5; ++i) {
                if (agent.config.settings.tree_filter_mode == filters[i]) {
                  next_i = (i + 1) % 5;
                  break;
                }
              }
              agent.config.settings.tree_filter_mode = filters[next_i];
              settings_patch_global(agent.config.agent_dir,
                                    {{"treeFilterMode", agent.config.settings.tree_filter_mode}});
            } else if (key == "share_dest") {
              static const char* dests[] = {"auto", "gist", "radius"};
              int next_i = 0;
              for (int i = 0; i < 3; ++i) {
                if (agent.config.settings.session_share_destination == dests[i]) {
                  next_i = (i + 1) % 3;
                  break;
                }
              }
              agent.config.settings.session_share_destination = dests[next_i];
              settings_patch_global(agent.config.agent_dir,
                                    {{"sessionShareDestination", agent.config.settings.session_share_destination}});
            }
            picker_all_items = build_settings_items();
            filter_picker_items();
          },
          false, 0, true);
      return false;
    }
    if (cmd == "/copy") {
      const auto sctx = session_build_context(agent.session);
      std::string copied;
      for (auto it = sctx.messages.rbegin(); it != sctx.messages.rend(); ++it) {
        if (it->role == "assistant") {
          for (const auto& b : it->content) {
            if (b.type == "text" && !b.text.empty()) {
              if (!copied.empty()) copied += "\n";
              copied += b.text;
            }
          }
          if (!copied.empty()) break;
        }
      }
      if (!copied.empty() && clipboard_copy_text(copied)) add_system_msg("Copied last assistant message to clipboard.");
      else add_system_msg("No assistant message to copy.", true);
      return false;
    }
    if (cmd == "/context") {
      TranscriptItem ti;
      ti.role = "context";
      ti.context_breakdown = agent_context_breakdown(agent);
      std::lock_guard<std::mutex> lock(ui_mutex);
      transcript.push_back(std::move(ti));
      auto_follow = true;
      return false;
    }
    if (cmd == "/session") {
      const auto st = session_get_stats(agent.session);
      std::ostringstream oss;
      oss << "Session: " << st.session_id
          << (agent.session.session_name.empty() ? "" : (" (" + agent.session.session_name + ")"))
          << "\nFile: " << st.session_file << "\nMessages: " << st.total_messages << " (user=" << st.user_messages
          << ", assistant=" << st.assistant_messages << ", tools=" << st.tool_calls << ")"
          << "\nTokens: in=" << st.tokens.input << " out=" << st.tokens.output << " cache_read=" << st.tokens.cache_read
          << " cost=$" << st.tokens.cost;
      add_system_msg(oss.str());
      return false;
    }
    if (cmd == "/changelog") {
      add_system_msg(
          "Epsilon 0.1.0: C++23 terminal coding agent with cpp-mcp, Agent Plugins, Project Trust Gating, OAuth, Virtual Models, Mermaid/LaTeX, and configurable keybindings.");
      return false;
    }
    if (cmd == "/bug") {
      std::ostringstream oss;
      oss << "Bug report template:\n"
          << "  Epsilon: 0.1.0\n"
          << "  Model: " << agent.model.provider << "/" << agent.model.id << "\n"
          << "  TUI Mode: " << (opts.mode == TuiMode::Fullscreen ? "fullscreen" : "regular") << "\n"
          << "  Issue tracker: https://github.com/earendil-works/pi/issues/new";
      add_system_msg(oss.str());
      return false;
    }
    if (cmd == "/tree") {
      if (arg.starts_with("label ")) {
        const std::string rest = trim_str(arg.substr(6));
        const std::size_t sp2 = rest.find(' ');
        if (sp2 != std::string::npos) {
          const std::string tid = rest.substr(0, sp2);
          const std::string lbl = trim_str(rest.substr(sp2 + 1));
          std::lock_guard<std::mutex> lock(agent.state_mutex);
          agent.session = session_append_label(std::move(agent.session), tid,
                                               lbl.empty() ? std::nullopt : std::optional<std::string>(lbl));
          add_system_msg(lbl.empty() ? ("Cleared label on " + tid) : ("Labeled " + tid + " as \"" + lbl + "\""));
        } else {
          add_system_msg("Usage: /tree label <entryId> <label>", true);
        }
        return false;
      }
      open_tree_picker(arg);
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
        add_system_msg("No MCP servers configured. Add to ~/.epsilon/agent/mcp.json or .epsilon/mcp.json.");
      } else {
        std::ostringstream oss;
        for (const auto& [_, s] : agent.mcp.servers) {
          oss << s.config.name << " [" << (s.connected ? "connected" : "disconnected")
              << ", enabled=" << (s.config.enabled ? "true" : "false") << ", tools=" << s.tools.size() << "]";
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
        for (std::size_t i = 0; i < keys.size(); ++i) {
          if (i > 0) oss << ", ";
          oss << keys[i];
        }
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
    if (cmd == "/theme") {
      if (!arg.empty()) {
        std::lock_guard<std::mutex> lock(agent.state_mutex);
        auto [next_ext, ok] = ext_set_active_theme(std::move(agent.ext), arg);
        agent.ext = std::move(next_ext);
        add_system_msg(ok ? ("Theme set to " + arg) : ("Theme not found: " + arg), !ok);
      } else {
        std::vector<PickerItem> items;
        int cur_idx = 0;
        for (std::size_t i = 0; i < agent.ext.themes.size(); ++i) {
          const auto& t = agent.ext.themes[i];
          const bool cur = (t.name == agent.ext.active_theme.name);
          if (cur) cur_idx = static_cast<int>(i);
          items.push_back(PickerItem{
              .value = t.name,
              .primary = t.name,
              .badge = "(" + t.appearance + ")",
              .is_current = cur,
          });
        }
        open_picker(
            "Select Theme", "", std::move(items),
            [&](const std::string& val) {
              std::lock_guard<std::mutex> lock(agent.state_mutex);
              auto [next_ext, ok] = ext_set_active_theme(std::move(agent.ext), val);
              agent.ext = std::move(next_ext);
              if (ok) add_system_msg("Theme set to " + val);
            },
            false, cur_idx);
      }
      return false;
    }
    if (cmd == "/skills" || cmd == "/skill") {
      if (agent.ext.skills.empty()) {
        add_system_msg("No skills discovered. Add SKILL.md under ~/.epsilon/agent/skills or .epsilon/skills.");
      } else {
        std::vector<PickerItem> items;
        for (const auto& s : agent.ext.skills) {
          std::string desc = s.description;
          for (char& ch : desc) {
            if (ch == '\n' || ch == '\r' || ch == '\t') ch = ' ';
          }
          if (desc.size() > 56) desc = desc.substr(0, 53) + "...";
          items.push_back(PickerItem{
              .value = s.name,
              .primary = s.name,
              .secondary = desc,
              .badge = "[" + s.source + "]",
          });
        }
        open_picker("Select Skill", "Enter to insert /skill:<name> · Esc to cancel", std::move(items),
                    [&](const std::string& sname) {
                      editor_text = "/skill:" + sname + " ";
                      editor_cursor = static_cast<int>(editor_text.size());
                      refresh_autocomplete();
                    });
      }
      return false;
    }
    if (cmd == "/trust") {
      ProjectTrustStore store(agent.config.agent_dir);
      trust_saved_decision = store.get_entry(agent.config.cwd);
      trust_options = get_project_trust_options(agent.config.cwd, false);
      trust_selected = 0;
      for (int i = 0; i < static_cast<int>(trust_options.size()); ++i) {
        const auto& opt = trust_options[static_cast<std::size_t>(i)];
        if (opt.saved_path.has_value() && trust_saved_decision.has_value() &&
            trust_saved_decision->decision == opt.trusted && trust_saved_decision->path == *opt.saved_path) {
          trust_selected = i;
          break;
        }
      }
      trust_active = true;
      return false;
    }
    if (cmd == "/help") {
      add_system_msg(
          "Commands: /new /resume /name /fork /clone /import /export /share /tree /compact /context /login /logout /model /scoped-models /effort /thinking /theme /mcp /skills /skill:name /settings /copy /session /changelog /bug /hotkeys /trust /reload /quit");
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
  input_opt.cursor_position = &editor_cursor;
  input_opt.transform = [&](ftxui::InputState state) {
    state.element |= ftxui::color(to_ftxui_color(agent.ext.active_theme, "text"));
    return state.element;
  };
  auto editor_input = ftxui::Input(&editor_text, "", input_opt);

  ftxui::InputOption search_opt;
  search_opt.multiline = false;
  search_opt.transform = [&](ftxui::InputState state) {
    state.element |= ftxui::color(to_ftxui_color(agent.ext.active_theme, "text"));
    return state.element;
  };
  auto picker_search_input = ftxui::Input(&picker_query, "Search...", search_opt);
  auto tree_search_input = ftxui::Input(&tree_query, "", search_opt);
  auto tree_label_input = ftxui::Input(&tree_label_text, "", search_opt);

  ftxui::InputOption login_opt;
  login_opt.multiline = false;
  login_opt.password = true;
  login_opt.transform = [&](ftxui::InputState state) {
    state.element |= ftxui::color(to_ftxui_color(agent.ext.active_theme, "text"));
    return state.element;
  };
  auto login_key_input = ftxui::Input(&login_key, "API key...", login_opt);

  // Interactive ask_question state
  struct AskQuestionItem {
    std::string question;
    std::vector<std::string> options;
    std::vector<std::string> descriptions;
    std::vector<bool> checked;
    int cursor = 0;
    bool multi_select = false;
    bool allow_other = true;
    bool typing_other = false;
  };
  std::condition_variable ask_cv;
  bool ask_active = false;
  bool ask_done = false;
  bool ask_cancelled = false;
  std::vector<AskQuestionItem> ask_questions;
  std::size_t ask_current = 0;
  std::string ask_custom_text;
  nlohmann::json ask_answers = nlohmann::json::array();
  auto ask_input_opt = ftxui::InputOption::Default();
  ask_input_opt.multiline = false;
  auto ask_input = ftxui::Input(&ask_custom_text, "Type your answer...", ask_input_opt);

  agent.on_ask_question = [&](const nlohmann::json& req) -> nlohmann::json {
    {
      std::lock_guard<std::mutex> lock(ui_mutex);
      ask_questions.clear();
      if (req.contains("questions") && req["questions"].is_array()) {
        for (const auto& q : req["questions"]) {
          AskQuestionItem item;
          item.question = q.value("question", "");
          if (q.contains("options") && q["options"].is_array()) {
            for (const auto& o : q["options"]) {
              if (o.is_string()) {
                item.options.push_back(o.get<std::string>());
                item.descriptions.push_back("");
              } else if (o.is_object()) {
                item.options.push_back(o.value("label", o.value("value", "")));
                item.descriptions.push_back(o.value("description", ""));
              }
            }
          }
          item.checked.assign(item.options.size(), false);
          item.multi_select = q.value("multiSelect", false);
          item.allow_other = q.value("allowOther", true);
          item.typing_other = item.options.empty();
          ask_questions.push_back(std::move(item));
        }
      }
      ask_current = 0;
      ask_custom_text.clear();
      ask_answers = nlohmann::json::array();
      ask_done = ask_questions.empty();
      ask_cancelled = ask_questions.empty();
      ask_active = !ask_questions.empty();
    }
    screen.PostEvent(ftxui::Event::Custom);

    std::unique_lock<std::mutex> lock(ui_mutex);
    while (!ask_done && !agent.cancel_flag.load()) {
      ask_cv.wait_for(lock, std::chrono::milliseconds(50));
    }
    const bool cancelled = ask_cancelled || agent.cancel_flag.load();
    ask_active = false;
    return {{"cancelled", cancelled}, {"answers", ask_answers}};
  };

  auto root_container = ftxui::Container::Vertical(
      {editor_input, picker_search_input, tree_search_input, tree_label_input, login_key_input, ask_input});

  auto renderer = ftxui::Renderer(root_container, [&] {
    disable_tty_signal_flags();
    std::lock_guard<std::mutex> lock(ui_mutex);
    scrollbar_box = {-1, -1, -1, -1};
    const Theme& theme = agent.ext.active_theme;

    ftxui::Elements items_dom;
    HeaderResources hres;
    hres.skills = agent.ext.skills.size();
    hres.templates = agent.ext.templates.size();
    hres.context_files = agent.ext.context_files.size();
    items_dom.push_back(render_header(theme, expand_tools, "0.1.0", hres));

    const std::int64_t cur_ms = now_ms();
    for (const auto& item : transcript) {
      items_dom.push_back(render_transcript_item(item, theme, show_thinking, expand_tools, cur_ms));
      items_dom.push_back(ftxui::text(""));
    }

    if (agent.streaming.load()) {
      items_dom.push_back(
          render_streaming_block(streaming_text, streaming_thinking, theme, show_thinking, expand_tools));
    }

    if (auto_follow) scroll_ratio = 1.0f;
    auto transcript_core = ftxui::vbox(std::move(items_dom)) | ftxui::focusPositionRelative(0.0f, scroll_ratio) |
                           ftxui::yframe | ftxui::flex;
    auto transcript_view =
        (opts.mode == TuiMode::Fullscreen)
            ? ftxui::hbox({std::move(transcript_core),
                           render_scrollbar(scroll_ratio, static_cast<int>(transcript.size()), theme) |
                               ftxui::reflect(scrollbar_box)}) |
                  ftxui::flex
            : std::move(transcript_core);

    const auto ctx_usage = agent_context_usage(agent);
    FooterView fview;
    {
      std::lock_guard<std::mutex> lock(agent.state_mutex);
      fview.cwd = agent.config.cwd;
      fview.session_name = agent.session.session_name;
      fview.provider = agent.model.provider;
      fview.model_id = agent.model.id;
      fview.model_reasoning = agent.model.reasoning;
      fview.thinking_level = agent.thinking_level;
      if (const auto grp = models_group_for_model(agent.models.models, agent.model); grp && !grp->variants.empty()) {
        fview.model_id = grp->base_id;
        if (const auto lvl = parse_thinking_level(grp->current_effort)) {
          fview.model_reasoning = true;
          fview.thinking_level = *lvl;
        }
      } else if (agent.model.api == "acp" && !agent.acp.current_effort.empty()) {
        if (const auto lvl = parse_thinking_level(normalize_effort_name(agent.acp.current_effort).value_or(""))) {
          fview.model_reasoning = true;
          fview.thinking_level = *lvl;
        }
      }
    }
    fview.git_branch = git_branch;
    fview.tokens = ctx_usage.session_tokens;
    fview.latest_cache_hit_rate = ctx_usage.latest_cache_hit_rate;
    fview.estimated_context_tokens = ctx_usage.tokens;
    fview.context_window = ctx_usage.context_window;
    fview.context_usage_known = ctx_usage.context_usage_known;
    fview.auto_compaction = agent.config.auto_compaction;
    fview.attached_images = attached_images.size();
    auto footer = render_footer(fview, theme);

    if (ask_active && ask_current < ask_questions.size()) {
      const auto& q = ask_questions[ask_current];
      AskQuestionView av;
      av.question = q.question;
      av.options = q.options;
      av.descriptions = q.descriptions;
      av.checked = q.checked;
      av.cursor = q.cursor;
      av.index = ask_current;
      av.total = ask_questions.size();
      av.multi_select = q.multi_select;
      av.allow_other = q.allow_other;
      av.typing_other = q.typing_other;
      auto ask_el = render_ask_question_panel(av, ask_input->Render(), theme);
      return ftxui::vbox({transcript_view, ask_el, footer});
    }

    if (login_active) {
      const auto border_col = to_ftxui_color(theme, "border");
      auto login_el = ftxui::vbox({
          ftxui::separatorLight() | ftxui::color(border_col),
          ftxui::text(""),
          ftxui::text(" Enter API key for " + login_provider) | ftxui::bold |
              ftxui::color(to_ftxui_color(theme, "accent")),
          ftxui::text(""),
          ftxui::hbox({ftxui::text(" > ") | ftxui::color(to_ftxui_color(theme, "accent")),
                       login_key_input->Render() | ftxui::flex}),
          ftxui::text(""),
          ftxui::text("  Enter to save · Esc to cancel") | ftxui::color(to_ftxui_color(theme, "dim")),
          ftxui::separatorLight() | ftxui::color(border_col),
      });
      return ftxui::vbox({transcript_view, login_el, footer});
    }

    if (trust_active) {
      auto trust_el = render_trust_selector(agent.config.cwd, trust_saved_decision, agent.config.project_trusted,
                                            trust_options, trust_selected, theme);
      return ftxui::vbox({transcript_view, trust_el, footer});
    }

    if (tree_active) {
      SessionTreeView tv;
      tv.rows = tree_filtered_rows;
      tv.selected = tree_selected;
      tv.filter_mode = TREE_FILTERS[tree_filter_idx];
      tv.show_label_time = tree_show_label_time;
      tv.labeling = tree_labeling;
      return render_session_tree(tv, tree_search_input->Render(), tree_label_input->Render(), theme);
    }

    if (picker_active) {
      PickerView pv;
      pv.title = picker_title;
      pv.hint = picker_hint;
      pv.empty_text = picker_empty_text;
      pv.items = picker_filtered_items;
      pv.selected = picker_selected;
      pv.show_search = picker_show_search;
      auto selector_el = render_selector_panel(pv, picker_search_input->Render(), theme);
      return ftxui::vbox({transcript_view, selector_el, footer});
    }

    std::vector<std::string> steering_msgs;
    std::vector<std::string> follow_up_msgs;
    {
      std::lock_guard<std::mutex> slock(agent.state_mutex);
      for (const auto& q : agent.steering_queue) steering_msgs.push_back(q.text);
      for (const auto& q : agent.follow_up_queue) follow_up_msgs.push_back(q.text);
    }

    const bool is_bash_mode = (!editor_text.empty() && editor_text[0] == '!');
    const int editor_lines = 1 + static_cast<int>(std::count(editor_text.begin(), editor_text.end(), '\n'));
    const int hidden_editor_lines = std::max(0, editor_lines - 6);
    auto pending_el = render_pending_messages(steering_msgs, follow_up_msgs, theme);
    const std::string_view active_toast = (!toast_notice.empty() && std::chrono::steady_clock::now() < toast_until)
                                              ? std::string_view(toast_notice)
                                              : std::string_view{};
    auto editor_box = render_editor_box(editor_input->Render(), theme, agent.thinking_level, is_bash_mode,
                                        agent.streaming.load() || agent.compacting.load(), spinner_frame.load(),
                                        status_notice, hidden_editor_lines, active_toast);

    if (!ac_dismissed && !ac_mode.empty()) {
      const std::string empty_msg = (ac_mode == "file") ? "No matching files" : "No matching commands";
      auto ac_el = render_inline_autocomplete(ac_items, ac_selected, empty_msg, theme);
      return ftxui::vbox({transcript_view, pending_el, editor_box, ac_el, footer});
    }

    return ftxui::vbox({transcript_view, pending_el, editor_box, footer});
  });

  auto selectable_renderer = ftxui::Renderer(
      renderer, [&] { return with_text_selection(renderer->Render(), selection, &scrollbar_box, &captured_cells); });

  auto app = ftxui::CatchEvent(selectable_renderer, [&](ftxui::Event ev) {
    if (ev == ftxui::Event::Custom) return true;

    if (ev.is_mouse()) {
      const auto btn = ev.mouse().button;
      const auto mot = ev.mouse().motion;
      if (!mouse_dragging && btn == ftxui::Mouse::Left && mot == ftxui::Mouse::Pressed) {
        mouse_dragging = true;
        selection.active = true;
        selection.start = {ev.mouse().x, ev.mouse().y};
        selection.end = selection.start;
        toast_notice.clear();
        return false;
      }
      if (mouse_dragging && (btn == ftxui::Mouse::Left || btn == ftxui::Mouse::None)) {
        if (mot == ftxui::Mouse::Pressed) {
          selection.end = {ev.mouse().x, ev.mouse().y};
          return selection.start != selection.end;
        }
        if (mot == ftxui::Mouse::Released) {
          mouse_dragging = false;
          selection.end = {ev.mouse().x, ev.mouse().y};
          const bool dragged = (selection.start != selection.end);
          const std::string copied =
              dragged ? extract_selected_text(captured_cells, selection, scrollbar_box) : std::string{};
          selection.active = false;
          if (!copied.empty() && clipboard_copy_text(copied)) {
            toast_notice = "Copied selection to clipboard";
            toast_until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
          }
          return dragged;
        }
      }
    } else if (mouse_dragging) {
      mouse_dragging = false;
      selection.active = false;
    }

    if (ask_active && ask_current < ask_questions.size()) {
      auto& q = ask_questions[ask_current];
      if (ev == ftxui::Event::Escape) {
        if (q.typing_other && !q.options.empty()) {
          q.typing_other = false;
          ask_custom_text.clear();
        } else {
          std::lock_guard<std::mutex> lock(ui_mutex);
          ask_cancelled = true;
          ask_done = true;
          ask_active = false;
          ask_cv.notify_all();
        }
        return true;
      }
      if (!q.typing_other && !q.options.empty()) {
        const int total_rows = static_cast<int>(q.options.size()) + (q.allow_other ? 1 : 0);
        if (ev == ftxui::Event::ArrowUp) {
          q.cursor = std::max(0, q.cursor - 1);
          return true;
        }
        if (ev == ftxui::Event::ArrowDown) {
          q.cursor = std::min(total_rows - 1, q.cursor + 1);
          return true;
        }
        if (q.multi_select && ev == ftxui::Event::Character(' ') && q.cursor >= 0 &&
            q.cursor < static_cast<int>(q.options.size())) {
          q.checked[static_cast<std::size_t>(q.cursor)] = !q.checked[static_cast<std::size_t>(q.cursor)];
          return true;
        }
        if (ev == ftxui::Event::Return) {
          if (q.allow_other && q.cursor == static_cast<int>(q.options.size())) {
            q.typing_other = true;
            ask_custom_text.clear();
            return true;
          }
          nlohmann::json ans = {{"question", q.question}};
          if (q.multi_select) {
            nlohmann::json selected = nlohmann::json::array();
            for (std::size_t i = 0; i < q.options.size(); ++i) {
              if (q.checked[i]) selected.push_back(q.options[i]);
            }
            if (selected.empty() && q.cursor >= 0 && q.cursor < static_cast<int>(q.options.size())) {
              selected.push_back(q.options[static_cast<std::size_t>(q.cursor)]);
            }
            ans["answers"] = std::move(selected);
          } else {
            ans["answer"] = q.options[static_cast<std::size_t>(q.cursor)];
          }
          std::lock_guard<std::mutex> lock(ui_mutex);
          ask_answers.push_back(std::move(ans));
          ++ask_current;
          ask_custom_text.clear();
          if (ask_current >= ask_questions.size()) {
            ask_done = true;
            ask_active = false;
            ask_cv.notify_all();
          }
          return true;
        }
        return true;
      }
      if (ev == ftxui::Event::Return) {
        const std::string txt = trim_str(ask_custom_text);
        if (txt.empty()) return true;
        nlohmann::json ans = {{"question", q.question}};
        if (q.multi_select) {
          ans["answers"] = nlohmann::json::array({txt});
        } else {
          ans["answer"] = txt;
        }
        std::lock_guard<std::mutex> lock(ui_mutex);
        ask_answers.push_back(std::move(ans));
        ++ask_current;
        ask_custom_text.clear();
        if (ask_current >= ask_questions.size()) {
          ask_done = true;
          ask_active = false;
          ask_cv.notify_all();
        }
        return true;
      }
      return dispatch_input_event(ask_input, ev, agent.ext.keybindings);
    }

    if (login_active) {
      if (ev == ftxui::Event::Escape) {
        login_active = false;
        login_key.clear();
        return true;
      }
      if (ev == ftxui::Event::Return) {
        const std::string k = trim_str(login_key);
        login_active = false;
        login_key.clear();
        if (!k.empty()) {
          std::lock_guard<std::mutex> lock(agent.state_mutex);
          agent.auth = auth_set_api_key(std::move(agent.auth), login_provider, k);
          add_system_msg("Saved API key for " + login_provider);
        }
        return true;
      }
      return dispatch_input_event(login_key_input, ev, agent.ext.keybindings);
    }

    if (trust_active) {
      if (ev == ftxui::Event::Escape) {
        trust_active = false;
        return true;
      }
      if (ev == ftxui::Event::ArrowUp || ev == ftxui::Event::Character('k')) {
        if (!trust_options.empty()) {
          trust_selected = std::max(0, trust_selected - 1);
        }
        return true;
      }
      if (ev == ftxui::Event::ArrowDown || ev == ftxui::Event::Character('j')) {
        if (!trust_options.empty()) {
          trust_selected = std::min(static_cast<int>(trust_options.size()) - 1, trust_selected + 1);
        }
        return true;
      }
      if (ev == ftxui::Event::Return) {
        if (trust_selected >= 0 && trust_selected < static_cast<int>(trust_options.size())) {
          const auto& sel = trust_options[static_cast<std::size_t>(trust_selected)];
          ProjectTrustStore store(agent.config.agent_dir);
          store.set_many(sel.updates);
          add_system_msg(std::string("Saved trust decision: ") + (sel.trusted ? "trusted" : "untrusted") +
                         ". Restart epsilon for this to take effect.");
        }
        trust_active = false;
        return true;
      }
      return true;
    }

    if (tree_active) {
      if (tree_labeling) {
        if (ev == ftxui::Event::Escape) {
          tree_labeling = false;
          tree_label_text.clear();
          return true;
        }
        if (ev == ftxui::Event::Return) {
          if (!tree_filtered_rows.empty()) {
            const int idx = std::clamp(tree_selected, 0, static_cast<int>(tree_filtered_rows.size()) - 1);
            const std::string tid = tree_filtered_rows[static_cast<std::size_t>(idx)].entry_id;
            const std::string lbl = trim_str(tree_label_text);
            {
              std::lock_guard<std::mutex> lock(agent.state_mutex);
              agent.session = session_append_label(std::move(agent.session), tid,
                                                   lbl.empty() ? std::nullopt : std::optional<std::string>(lbl));
            }
            rebuild_tree_rows(false);
          }
          tree_labeling = false;
          tree_label_text.clear();
          return true;
        }
        return dispatch_input_event(tree_label_input, ev, agent.ext.keybindings);
      }

      if (ev == ftxui::Event::Escape) {
        tree_active = false;
        return true;
      }
      if (ev == ftxui::Event::ArrowUp) {
        if (!tree_filtered_rows.empty()) {
          tree_selected = (tree_selected > 0) ? (tree_selected - 1) : (static_cast<int>(tree_filtered_rows.size()) - 1);
        }
        return true;
      }
      if (ev == ftxui::Event::ArrowDown) {
        if (!tree_filtered_rows.empty()) {
          tree_selected = (tree_selected + 1) % static_cast<int>(tree_filtered_rows.size());
        }
        return true;
      }
      constexpr int TREE_PAGE_STEP = 15;
      if (ev == ftxui::Event::ArrowLeft || ev == ftxui::Event::PageUp) {
        if (!tree_filtered_rows.empty()) tree_selected = std::max(0, tree_selected - TREE_PAGE_STEP);
        return true;
      }
      if (ev == ftxui::Event::ArrowRight || ev == ftxui::Event::PageDown) {
        if (!tree_filtered_rows.empty()) {
          tree_selected = std::min(static_cast<int>(tree_filtered_rows.size()) - 1, tree_selected + TREE_PAGE_STEP);
        }
        return true;
      }
      if (ev == ftxui::Event::Home) {
        tree_selected = 0;
        return true;
      }
      if (ev == ftxui::Event::End) {
        if (!tree_filtered_rows.empty()) tree_selected = static_cast<int>(tree_filtered_rows.size()) - 1;
        return true;
      }

      const std::string tkey = ftxui_event_to_key_spec(ev);
      if (ev == ftxui::Event::Return || tkey == "alt+left" || tkey == "alt+right") {
        if (!tree_filtered_rows.empty()) {
          const int idx = std::clamp(tree_selected, 0, static_cast<int>(tree_filtered_rows.size()) - 1);
          const std::string eid = tree_filtered_rows[static_cast<std::size_t>(idx)].entry_id;
          tree_active = false;
          bool ok = false;
          {
            std::lock_guard<std::mutex> lock(agent.state_mutex);
            auto [next_sess, branched] = session_branch_to(std::move(agent.session), eid);
            agent.session = std::move(next_sess);
            ok = branched;
          }
          if (ok) {
            if (agent.config.use_acp) acp_reset_session(agent.acp);
            refresh_transcript_from_session();
            add_system_msg("Branched to entry " + eid);
          }
        }
        return true;
      }
      if (tkey == "ctrl+x") {
        if (!tree_filtered_rows.empty()) {
          const int idx = std::clamp(tree_selected, 0, static_cast<int>(tree_filtered_rows.size()) - 1);
          const std::string& txt = tree_filtered_rows[static_cast<std::size_t>(idx)].copy_text;
          if (!txt.empty() && clipboard_copy_text(txt)) {
            toast_notice = "Copied tree entry to clipboard";
            toast_until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
          }
        }
        return true;
      }
      if (ev.is_character() && ev.character() == "L") {
        if (!tree_filtered_rows.empty()) {
          const int idx = std::clamp(tree_selected, 0, static_cast<int>(tree_filtered_rows.size()) - 1);
          tree_label_text = tree_filtered_rows[static_cast<std::size_t>(idx)].label;
          tree_labeling = true;
        }
        return true;
      }
      if (ev.is_character() && ev.character() == "T") {
        tree_show_label_time = !tree_show_label_time;
        return true;
      }
      auto set_tree_filter = [&](int idx) {
        tree_filter_idx = idx;
        rebuild_tree_rows(true);
      };
      if (tkey == "ctrl+d") {
        set_tree_filter(0);
        return true;
      }
      if (tkey == "ctrl+t") {
        set_tree_filter(1);
        return true;
      }
      if (tkey == "ctrl+u") {
        set_tree_filter(2);
        return true;
      }
      if (tkey == "ctrl+l") {
        set_tree_filter(3);
        return true;
      }
      if (tkey == "ctrl+a") {
        set_tree_filter(4);
        return true;
      }
      if (tkey == "ctrl+o" || ev == ftxui::Event::Tab) {
        set_tree_filter((tree_filter_idx + 1) % 5);
        return true;
      }
      if (tkey == "shift+ctrl+o" || ev == ftxui::Event::TabReverse) {
        set_tree_filter((tree_filter_idx + 4) % 5);
        return true;
      }
      const bool handled = dispatch_input_event(tree_search_input, ev, agent.ext.keybindings);
      filter_tree_rows();
      return handled;
    }

    if (picker_active) {
      if (ev == ftxui::Event::Escape) {
        picker_active = false;
        return true;
      }
      if (ev == ftxui::Event::Tab && picker_on_tab) {
        picker_on_tab();
        return true;
      }
      if (ev == ftxui::Event::ArrowUp) {
        if (!picker_filtered_items.empty()) {
          picker_selected =
              (picker_selected > 0) ? (picker_selected - 1) : (static_cast<int>(picker_filtered_items.size()) - 1);
        }
        return true;
      }
      if (ev == ftxui::Event::ArrowDown) {
        if (!picker_filtered_items.empty()) {
          picker_selected = (picker_selected + 1) % static_cast<int>(picker_filtered_items.size());
        }
        return true;
      }
      if (ev == ftxui::Event::PageUp) {
        picker_selected = std::max(0, picker_selected - 10);
        return true;
      }
      if (ev == ftxui::Event::PageDown && !picker_filtered_items.empty()) {
        picker_selected = std::min(static_cast<int>(picker_filtered_items.size()) - 1, picker_selected + 10);
        return true;
      }
      if (ev == ftxui::Event::Return) {
        if (!picker_filtered_items.empty()) {
          const int idx = std::clamp(picker_selected, 0, static_cast<int>(picker_filtered_items.size()) - 1);
          const std::string chosen = picker_filtered_items[static_cast<std::size_t>(idx)].value;
          auto fn = picker_on_select;
          if (!picker_keep_open) picker_active = false;
          if (fn) fn(chosen);
        }
        return true;
      }
      if (picker_show_search) {
        const bool handled = dispatch_input_event(picker_search_input, ev, agent.ext.keybindings);
        filter_picker_items();
        return handled;
      }
      return true;
    }

    constexpr float PAGE_SCROLL_STEP = 0.15f;
    if (ev == ftxui::Event::PageUp) {
      auto_follow = false;
      scroll_ratio = std::max(0.0f, scroll_ratio - PAGE_SCROLL_STEP);
      return true;
    }
    if (ev == ftxui::Event::PageDown) {
      scroll_ratio = std::min(1.0f, scroll_ratio + PAGE_SCROLL_STEP);
      if (scroll_ratio >= 0.99f) {
        scroll_ratio = 1.0f;
        auto_follow = true;
      }
      return true;
    }
    if (ev == ftxui::Event::Home && editor_text.empty()) {
      auto_follow = false;
      scroll_ratio = 0.0f;
      return true;
    }
    if (ev == ftxui::Event::End && editor_text.empty()) {
      scroll_ratio = 1.0f;
      auto_follow = true;
      return true;
    }
    if (ev.is_mouse()) {
      constexpr float WHEEL_SCROLL_STEP = 0.005f;
      if (ev.mouse().button == ftxui::Mouse::WheelUp) {
        auto_follow = false;
        scroll_ratio = std::max(0.0f, scroll_ratio - WHEEL_SCROLL_STEP);
        return true;
      }
      if (ev.mouse().button == ftxui::Mouse::WheelDown) {
        scroll_ratio = std::min(1.0f, scroll_ratio + WHEEL_SCROLL_STEP);
        if (scroll_ratio >= 0.998f) {
          scroll_ratio = 1.0f;
          auto_follow = true;
        }
        return true;
      }
    }
    if (ev == ftxui::Event::PageUp) {
      std::lock_guard<std::mutex> lock(ui_mutex);
      auto_follow = false;
      scroll_ratio = step_prompt_scroll_ratio(transcript, scroll_ratio, -1);
      return true;
    }
    if (ev == ftxui::Event::PageDown) {
      std::lock_guard<std::mutex> lock(ui_mutex);
      scroll_ratio = step_prompt_scroll_ratio(transcript, scroll_ratio, 1);
      if (scroll_ratio >= 0.99f) {
        scroll_ratio = 1.0f;
        auto_follow = true;
      }
      return true;
    }

    const std::string key_spec = ftxui_event_to_key_spec(ev);

    if (!key_spec.empty() && keybindings_match(agent.ext.keybindings, "app.exit", key_spec)) {
      screen.Exit();
      return true;
    }
    if (!key_spec.empty() && keybindings_match(agent.ext.keybindings, "app.clear", key_spec)) {
      if (!editor_text.empty()) {
        editor_text.clear();
        editor_cursor = 0;
        refresh_autocomplete();
        ctrl_c_armed = false;
      } else if (ctrl_c_armed) {
        screen.Exit();
      } else {
        ctrl_c_armed = true;
        toast_notice = "Press Ctrl+C again to exit";
        toast_until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
      }
      return true;
    }
    ctrl_c_armed = false;

    if (!key_spec.empty() && keybindings_match(agent.ext.keybindings, "app.interrupt", key_spec)) {
      if (!ac_dismissed && !ac_mode.empty()) {
        ac_dismissed = true;
        esc_armed = false;
        return true;
      }
      if (agent.streaming.load() || agent.compacting.load()) {
        agent_abort(agent);
        const auto [st, fu] = agent_clear_queue(agent);
        std::string restored;
        for (const auto& s : st) restored += (restored.empty() ? "" : "\n") + s;
        for (const auto& f : fu) restored += (restored.empty() ? "" : "\n") + f;
        if (!restored.empty()) {
          editor_text = restored;
          editor_cursor = static_cast<int>(editor_text.size());
        }
        esc_armed = false;
        return true;
      }
      if (esc_armed && std::chrono::steady_clock::now() < esc_armed_until) {
        esc_armed = false;
        open_tree_picker("");
      } else {
        esc_armed = true;
        esc_armed_until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
      }
      return true;
    }
    esc_armed = false;
    if (!key_spec.empty() && keybindings_match(agent.ext.keybindings, "app.message.dequeue", key_spec)) {
      const auto [st, fu] = agent_clear_queue(agent);
      std::string restored;
      for (const auto& s : st) restored += (restored.empty() ? "" : "\n") + s;
      for (const auto& f : fu) restored += (restored.empty() ? "" : "\n") + f;
      if (!restored.empty()) {
        editor_text = restored;
        editor_cursor = static_cast<int>(editor_text.size());
      }
      return true;
    }
    if (!key_spec.empty() && keybindings_match(agent.ext.keybindings, "app.thinking.cycle", key_spec)) {
      if (const auto grp = models_group_for_model(agent.models.models, agent.model); grp && grp->variants.size() > 1) {
        std::size_t idx = 0;
        for (std::size_t i = 0; i < grp->variants.size(); ++i) {
          if (grp->variants[i].model.provider == agent.model.provider &&
              grp->variants[i].model.id == agent.model.id) {
            idx = (i + 1) % grp->variants.size();
            break;
          }
        }
        const auto& next_model = grp->variants[idx].model;
        if (agent.streaming.load() && next_model.api == "acp") {
          add_system_msg("Cannot change ACP effort while a response is streaming.", true);
        } else if (!agent_set_model(agent, next_model)) {
          const std::string err = agent.acp.last_error.empty() ? "Failed to set effort" : agent.acp.last_error;
          add_system_msg("Failed to set effort: " + err, true);
        }
      } else if (agent.config.use_acp && agent.model.api == "acp" && agent.acp.available_efforts.size() > 1) {
        std::size_t idx = 0;
        for (std::size_t i = 0; i < agent.acp.available_efforts.size(); ++i) {
          if (agent.acp.available_efforts[i].id == agent.acp.current_effort) {
            idx = (i + 1) % agent.acp.available_efforts.size();
            break;
          }
        }
        const std::string& next_eff = agent.acp.available_efforts[idx].id;
        if (agent.streaming.load()) {
          add_system_msg("Cannot change ACP effort while a response is streaming.", true);
        } else if (!acp_set_effort(agent.acp, next_eff)) {
          const std::string err = agent.acp.last_error.empty() ? "Failed to set effort" : agent.acp.last_error;
          add_system_msg("Failed to set effort: " + err, true);
        }
      } else {
        agent_set_thinking_level(agent, next_thinking_level(agent.model, agent.thinking_level));
      }
      return true;
    }
    if (!key_spec.empty() && keybindings_match(agent.ext.keybindings, "app.model.select", key_spec)) {
      handle_slash_command("/model");
      return true;
    }
    if (!key_spec.empty() && (keybindings_match(agent.ext.keybindings, "app.model.cycle", key_spec) ||
                              keybindings_match(agent.ext.keybindings, "app.model.cycleReverse", key_spec))) {
      const bool reverse = keybindings_match(agent.ext.keybindings, "app.model.cycleReverse", key_spec);
      auto groups = models_group(agent.models.models, agent.model);
      std::vector<GroupedModel> pool;
      std::string preferred_effort;
      for (auto& g : groups) {
        if (g.is_current && !g.variants.empty()) preferred_effort = g.current_effort;
        if (agent.config.use_acp && agent.model.api == "acp") {
          if (g.default_model.api == "acp") pool.push_back(std::move(g));
        } else {
          pool.push_back(std::move(g));
        }
      }
      if (!pool.empty()) {
        std::size_t idx = 0;
        for (std::size_t i = 0; i < pool.size(); ++i) {
          if (pool[i].is_current) {
            idx = reverse ? ((i == 0) ? (pool.size() - 1) : (i - 1)) : ((i + 1) % pool.size());
            break;
          }
        }
        const Model target = models_resolve_group_effort(pool[idx], preferred_effort);
        if (agent.streaming.load() && target.api == "acp") {
          add_system_msg("Cannot change ACP model while a response is streaming.", true);
        } else if (!agent_set_model(agent, target)) {
          const std::string err = agent.acp.last_error.empty() ? "Failed to set model" : agent.acp.last_error;
          add_system_msg("Failed to set model: " + err, true);
        }
      }
      return true;
    }
    if (!key_spec.empty() && keybindings_match(agent.ext.keybindings, "app.tools.expand", key_spec)) {
      expand_tools = !expand_tools;
      return true;
    }
    if (!key_spec.empty() && keybindings_match(agent.ext.keybindings, "app.thinking.toggle", key_spec)) {
      show_thinking = !show_thinking;
      return true;
    }
#if !defined(_WIN32)
    if (!key_spec.empty() && keybindings_match(agent.ext.keybindings, "app.suspend", key_spec)) {
      screen.WithRestoredIO([&]() { ::raise(SIGTSTP); })();
      return true;
    }
#endif
    if (!key_spec.empty() && keybindings_match(agent.ext.keybindings, "app.message.copy", key_spec)) {
      const auto sctx = session_build_context(agent.session);
      std::string copied;
      for (auto it = sctx.messages.rbegin(); it != sctx.messages.rend(); ++it) {
        if (it->role == "assistant") {
          for (const auto& b : it->content) {
            if (b.type == "text" && !b.text.empty()) {
              if (!copied.empty()) copied += "\n";
              copied += b.text;
            }
          }
          if (!copied.empty()) break;
        }
      }
      if (!copied.empty() && clipboard_copy_text(copied)) {
        add_system_msg("Copied last assistant message to clipboard.");
      } else {
        add_system_msg("No assistant message to copy.", true);
      }
      return true;
    }
    if (!key_spec.empty() && keybindings_match(agent.ext.keybindings, "app.clipboard.pasteImage", key_spec)) {
      const std::filesystem::path clip_png =
          std::filesystem::temp_directory_path() / ("epsilon-clip-" + generate_short_id() + ".png");
      if (clipboard_read_image_png(clip_png)) {
        if (auto img = try_load_image_file(clip_png.string(), agent.config.cwd)) {
          attached_images.push_back(*img);
          std::error_code ec;
          std::filesystem::remove(clip_png, ec);
          screen.WithRestoredIO([data = img->data]() { emit_inline_image_to_tty(data); })();
          add_system_msg("Pasted image from clipboard.");
          return true;
        }
      }
      std::error_code ec;
      std::filesystem::remove(clip_png, ec);
      if (const auto pasted_opt = clipboard_read_text()) {
        const std::string& pasted = *pasted_opt;
        const std::string trimmed = trim_str(pasted);
        if (auto img = try_load_image_file(trimmed, agent.config.cwd)) {
          attached_images.push_back(*img);
          add_system_msg("Attached image from clipboard path: " + trimmed);
        } else if (!pasted.empty()) {
          editor_text += pasted;
          editor_cursor = static_cast<int>(editor_text.size());
          refresh_autocomplete();
        }
      }
      return true;
    }
    if (!key_spec.empty() && keybindings_match(agent.ext.keybindings, "app.editor.external", key_spec)) {
      const std::filesystem::path tmp =
          std::filesystem::temp_directory_path() / ("epsilon-edit-" + generate_short_id() + ".md");
      {
        std::ofstream ofs(tmp, std::ios::trunc);
        ofs << editor_text;
      }
      const char* ed = std::getenv("VISUAL");
      if (!ed || !*ed) ed = std::getenv("EDITOR");
#if defined(_WIN32)
      if (!ed || !*ed) ed = "notepad";
#else
      if (!ed || !*ed) ed = "vi";
#endif
      const std::string cmd = std::string(ed) + " \"" + tmp.string() + "\"";
      screen.WithRestoredIO([&]() {
#if defined(_WIN32)
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        std::wstring cmdline = utf8_to_wide(cmd);
        if (::CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
          ::WaitForSingleObject(pi.hProcess, INFINITE);
          ::CloseHandle(pi.hThread);
          ::CloseHandle(pi.hProcess);
        }
#else
        const pid_t pid = ::fork();
        if (pid == 0) {
          const char* argv[] = {"/bin/sh", "-c", cmd.c_str(), nullptr};
          ::execv("/bin/sh", const_cast<char* const*>(argv));
          ::_exit(127);
        }
        if (pid > 0) {
          int status = 0;
          ::waitpid(pid, &status, 0);
        }
#endif
      })();
      if (std::ifstream ifs(tmp); ifs) {
        std::ostringstream oss;
        oss << ifs.rdbuf();
        editor_text = oss.str();
        if (!editor_text.empty() && editor_text.back() == '\n') editor_text.pop_back();
        editor_cursor = static_cast<int>(editor_text.size());
      }
      std::error_code ec;
      std::filesystem::remove(tmp, ec);
      return true;
    }
    if (ev == ftxui::Event::Tab) {
      if (!ac_dismissed && !ac_mode.empty() && !ac_items.empty()) {
        const int idx = std::clamp(ac_selected, 0, static_cast<int>(ac_items.size()) - 1);
        const std::string chosen = ac_items[static_cast<std::size_t>(idx)].value;
        if (ac_mode == "file") {
          editor_text = editor_text.substr(0, ac_token_start + 1) + chosen + " ";
        } else {
          editor_text = chosen + " ";
        }
        editor_cursor = static_cast<int>(editor_text.size());
        refresh_autocomplete();
        return true;
      }
    }

    // Alt+Enter -> queue follow-up
    if (!key_spec.empty() && keybindings_match(agent.ext.keybindings, "app.message.followUp", key_spec)) {
      const std::string txt = trim_str(editor_text);
      if (!txt.empty()) {
        editor_text.clear();
        if (agent.streaming.load()) {
          agent_follow_up(agent, txt, attached_images);
          attached_images.clear();
        } else {
          launch_prompt(txt, attached_images);
          attached_images.clear();
        }
      }
      return true;
    }
    // Shift+Enter -> newline
    if (ev.input() == "\x1b[13;2u" || ev.input() == "\x1b[27;2;13~") {
      editor_text.push_back('\n');
      return true;
    }
    // Enter -> autocomplete accept, or submit / steer / inline shell / slash command
    if (ev == ftxui::Event::Return) {
      if (!ac_dismissed && !ac_items.empty()) {
        const int idx = std::clamp(ac_selected, 0, static_cast<int>(ac_items.size()) - 1);
        const std::string chosen = ac_items[static_cast<std::size_t>(idx)].value;
        if (ac_mode == "file") {
          editor_text = editor_text.substr(0, ac_token_start + 1) + chosen + " ";
          editor_cursor = static_cast<int>(editor_text.size());
          refresh_autocomplete();
          return true;
        }
        if (ac_mode == "cmd" && editor_text != chosen) {
          editor_text = chosen + " ";
          editor_cursor = static_cast<int>(editor_text.size());
          refresh_autocomplete();
          return true;
        }
      }
      const std::string txt = trim_str(editor_text);
      if (txt.empty() && attached_images.empty()) return true;
      editor_text.clear();
      editor_cursor = 0;
      refresh_autocomplete();
      if (!txt.empty()) {
        if (input_history.empty() || input_history.back() != txt) {
          input_history.push_back(txt);
        }
        prompt_history_append(history_file, txt);
      }
      history_idx = -1;
      history_draft.clear();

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
        TranscriptItem ti;
        ti.role = "bash";
        ti.title = "$ " + scmd;
        ti.text = r.output;
        ti.exclude_from_context = true;
        ti.is_error = (r.exit_code != 0);
        transcript.push_back(std::move(ti));
      } else if (txt.starts_with('!')) {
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
        {
          std::lock_guard<std::mutex> lock(agent.state_mutex);
          agent.session = session_append_message(std::move(agent.session), bm);
        }
        std::lock_guard<std::mutex> lock(ui_mutex);
        TranscriptItem ti;
        ti.role = "bash";
        ti.title = "$ " + scmd;
        ti.text = r.output;
        ti.exclude_from_context = false;
        ti.is_error = (r.exit_code != 0);
        transcript.push_back(std::move(ti));
      } else if (txt.starts_with('/')) {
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

    if (!ac_dismissed && !ac_mode.empty() && !ac_items.empty()) {
      if (ev == ftxui::Event::ArrowUp) {
        ac_selected = (ac_selected > 0) ? (ac_selected - 1) : (static_cast<int>(ac_items.size()) - 1);
        return true;
      }
      if (ev == ftxui::Event::ArrowDown) {
        ac_selected = (ac_selected + 1) % static_cast<int>(ac_items.size());
        return true;
      }
    }

    const std::size_t cursor_pos =
        std::min<std::size_t>(static_cast<std::size_t>(std::max(0, editor_cursor)), editor_text.size());
    const bool on_first_line = editor_text.substr(0, cursor_pos).find('\n') == std::string::npos;
    const bool on_last_line = editor_text.find('\n', cursor_pos) == std::string::npos;

    auto dismiss_autocomplete_for_history = [&]() {
      ac_mode.clear();
      ac_items.clear();
      ac_selected = 0;
      ac_dismissed = true;
    };

    if (ev == ftxui::Event::ArrowUp && on_first_line && !input_history.empty()) {
      if (history_idx < 0) {
        history_draft = editor_text;
        history_idx = static_cast<int>(input_history.size()) - 1;
      } else if (history_idx > 0) {
        --history_idx;
      }
      editor_text = input_history[static_cast<std::size_t>(history_idx)];
      editor_cursor = static_cast<int>(editor_text.size());
      dismiss_autocomplete_for_history();
      return true;
    }
    if (ev == ftxui::Event::ArrowDown && on_last_line && history_idx >= 0) {
      if (history_idx + 1 < static_cast<int>(input_history.size())) {
        ++history_idx;
        editor_text = input_history[static_cast<std::size_t>(history_idx)];
      } else {
        history_idx = -1;
        editor_text = history_draft;
        history_draft.clear();
      }
      editor_cursor = static_cast<int>(editor_text.size());
      dismiss_autocomplete_for_history();
      return true;
    }

    const std::string prev_editor_text = editor_text;
    const bool handled = dispatch_input_event(editor_input, ev, agent.ext.keybindings);
    if (editor_text != prev_editor_text) {
      history_idx = -1;
      history_draft.clear();
    }
    refresh_autocomplete();
    return handled;
  });

  if (!agent.config.project_trusted && has_trust_requiring_project_resources(agent.config.cwd)) {
    add_system_msg(
        "This project is not trusted. Project .epsilon resources are ignored. Use /trust to save a trust decision, then restart epsilon.",
        true);
  }

  if (opts.open_resume_picker) {
    handle_slash_command("/resume");
  }

  screen.Loop(app);
  spinner_stop.store(true);
  if (spinner_thread.joinable()) spinner_thread.join();
  agent_abort(agent);
  if (agent_thread.joinable()) agent_thread.join();
  return 0;
}

bool run_project_trust_prompt(const std::string& cwd, ProjectTrustStore& store, TuiMode mode) {
  auto screen =
      (mode == TuiMode::Fullscreen) ? ftxui::ScreenInteractive::Fullscreen() : ftxui::ScreenInteractive::FitComponent();

  const std::vector<ProjectTrustOption> options = get_project_trust_options(cwd, true);
  const Theme theme = theme_builtin_dark();
  int selected = 0;
  bool trusted = false;

  auto renderer = ftxui::Renderer([&]() { return render_trust_prompt(cwd, options, selected, theme); });

  auto app = ftxui::CatchEvent(renderer, [&](const ftxui::Event& ev) {
    if (ev == ftxui::Event::Escape || ev == ftxui::Event::Character('\x03')) {
      trusted = false;
      screen.ExitLoopClosure()();
      return true;
    }
    if (ev == ftxui::Event::ArrowUp || ev == ftxui::Event::Character('k')) {
      selected = std::max(0, selected - 1);
      return true;
    }
    if (ev == ftxui::Event::ArrowDown || ev == ftxui::Event::Character('j')) {
      selected = std::min(static_cast<int>(options.size()) - 1, selected + 1);
      return true;
    }
    if (ev == ftxui::Event::Return) {
      if (selected >= 0 && selected < static_cast<int>(options.size())) {
        const auto& opt = options[static_cast<std::size_t>(selected)];
        if (!opt.updates.empty()) store.set_many(opt.updates);
        trusted = opt.trusted;
      }
      screen.ExitLoopClosure()();
      return true;
    }
    return false;
  });

  screen.Loop(app);
  return trusted;
}

static bool parse_uint_sv(std::string_view sv, int& out) {
  if (sv.empty()) return false;
  int val = 0;
  for (char c : sv) {
    if (c < '0' || c > '9') return false;
    if (val > 1000000) return false;
    val = val * 10 + (c - '0');
  }
  out = val;
  return true;
}

static std::string parse_csi_key_spec(std::string_view in) {
  int codepoint = 0;
  int mod_val = 1;

  if (in.starts_with("\x1b[") && in.ends_with('u') && in.size() > 3) {
    const std::string_view body = in.substr(2, in.size() - 3);
    const std::size_t semi = body.find(';');
    const std::string_view key_part = (semi == std::string_view::npos) ? body : body.substr(0, semi);
    const std::size_t key_colon = key_part.find(':');
    if (!parse_uint_sv((key_colon == std::string_view::npos) ? key_part : key_part.substr(0, key_colon), codepoint)) {
      return "";
    }
    if (semi != std::string_view::npos) {
      const std::string_view mod_part = body.substr(semi + 1);
      if (mod_part.find(';') != std::string_view::npos) return "";
      const std::size_t mod_colon = mod_part.find(':');
      if (mod_colon != std::string_view::npos) {
        int ev_type = 0;
        if (!parse_uint_sv(mod_part.substr(mod_colon + 1), ev_type)) return "";
        if (ev_type == 3) return "";  // Ignore Kitty key-release events.
      }
      if (!parse_uint_sv((mod_colon == std::string_view::npos) ? mod_part : mod_part.substr(0, mod_colon), mod_val)) {
        return "";
      }
    }
  } else if (in.starts_with("\x1b[27;") && in.ends_with('~') && in.size() > 6) {
    const std::string_view body = in.substr(5, in.size() - 6);
    const std::size_t semi = body.find(';');
    if (semi == std::string_view::npos) return "";
    if (!parse_uint_sv(body.substr(0, semi), mod_val)) return "";
    if (!parse_uint_sv(body.substr(semi + 1), codepoint)) return "";
  } else {
    return "";
  }

  if (mod_val < 1) return "";
  const int mods = (mod_val - 1) & 0x0F;
  std::string key_name;
  if (codepoint == 13) key_name = "enter";
  else if (codepoint == 27) key_name = "escape";
  else if (codepoint == 9) key_name = "tab";
  else if (codepoint >= 'A' && codepoint <= 'Z') key_name.assign(1, static_cast<char>('a' + (codepoint - 'A')));
  else if (codepoint >= 'a' && codepoint <= 'z') key_name.assign(1, static_cast<char>(codepoint));
  else if (codepoint >= '0' && codepoint <= '9') key_name.assign(1, static_cast<char>(codepoint));
  else return "";

  if (mods == 0 && codepoint != 13 && codepoint != 27 && codepoint != 9) return "";

  std::string spec;
  if (mods & 1) spec += "shift+";
  if (mods & 2) spec += "alt+";
  if (mods & 4) spec += "ctrl+";
  if (mods & 8) spec += "super+";
  spec += key_name;
  return spec;
}

std::string ftxui_event_to_key_spec(const ftxui::Event& ev) {
  if (ev == ftxui::Event::Escape) return "escape";
  if (ev == ftxui::Event::TabReverse) return "shift+tab";
  if (ev == ftxui::Event::Tab) return "tab";
  if (ev == ftxui::Event::Return) return "enter";
  if (ev == ftxui::Event::ArrowLeftCtrl) return "ctrl+left";
  if (ev == ftxui::Event::ArrowRightCtrl) return "ctrl+right";
  const std::string& in = ev.input();
  if (in.size() == 1) {
    const unsigned char ch = static_cast<unsigned char>(in[0]);
    if (ch >= 1 && ch <= 26) {
      if (ch == 10) return "ctrl+j";
      return std::string("ctrl+") + static_cast<char>('a' + (ch - 1));
    }
  }
  if (in == "\x1b\r" || in == "\x1b\n") return "alt+enter";
  if (in == "\x1b[1;3A") return "alt+up";
  if (in == "\x1b[1;3B") return "alt+down";
  if (in == "\x1b[1;3D" || in == "\x1b[1;9D" || in == "\x1b\x1b[D") return "alt+left";
  if (in == "\x1b[1;3C" || in == "\x1b[1;9C" || in == "\x1b\x1b[C") return "alt+right";
  if (in ==
          "\x1b"
          "b" ||
      in ==
          "\x1b"
          "B")
    return "alt+b";
  if (in ==
          "\x1b"
          "f" ||
      in ==
          "\x1b"
          "F")
    return "alt+f";
  return parse_csi_key_spec(in);
}
