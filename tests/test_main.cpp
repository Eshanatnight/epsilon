#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "cli/cli.hpp"
#include "core/acp.hpp"
#include "core/auth.hpp"
#include "core/clipboard.hpp"
#include "core/commands.hpp"
#include "core/compaction.hpp"
#include "core/extensibility.hpp"
#include "core/http.hpp"
#include "core/image.hpp"
#include "core/json_util.hpp"
#include "core/mcp.hpp"
#include "core/models.hpp"
#include "core/plugins.hpp"
#include "core/providers.hpp"
#include "core/session.hpp"
#include "core/settings.hpp"
#include "core/subagents.hpp"
#include "core/toml.hpp"
#include "core/tools.hpp"
#include "core/truncate.hpp"
#include "core/trust.hpp"
#include "httplib.h"
#include "tui/render.hpp"
#include "tui/tui.hpp"

#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/screen.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

static void set_env(const char* name, const std::string& value) {
#if defined(_WIN32)
  ::_putenv_s(name, value.c_str());
#else
  ::setenv(name, value.c_str(), 1);
#endif
}

static void unset_env(const char* name) {
#if defined(_WIN32)
  ::_putenv_s(name, "");
#else
  ::unsetenv(name);
#endif
}

struct TempDir {
  std::filesystem::path path;
  TempDir() {
    path = std::filesystem::temp_directory_path() / ("epsilon-test-" + generate_short_id());
    std::filesystem::create_directories(path);
  }
  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

struct ScopedHome {
  std::string prev;
  bool had_prev = false;
  explicit ScopedHome(const std::filesystem::path& p) {
    if (const char* h = std::getenv("HOME"); h != nullptr) {
      prev = h;
      had_prev = true;
    }
    set_env("HOME", p.string());
  }
  ~ScopedHome() {
    if (had_prev) set_env("HOME", prev);
    else unset_env("HOME");
  }
};

TEST_CASE("C++23 boundary behavior: usage totals and token formatting") {
  const auto usage = usage_from_json({{"input", 2}, {"output", 3}});
  CHECK(usage.total_tokens == 0);
  CHECK(usage_to_json(usage)["totalTokens"] == 5);
  CHECK(calculate_context_tokens(usage) == 5);
  CHECK(format_tokens_compact(1500) == "1.5k");
  CHECK(format_tokens_compact(1999) == "2.0k");
  CHECK(format_tokens_compact(2000) == "2.0k");
  CHECK(format_tokens_compact(999999) == "1000k");
  CHECK(format_tokens_compact(1000000) == "1.0M");
  CHECK(format_tokens_compact(std::numeric_limits<std::int64_t>::min()) == "-9223372036855M");
}

TEST_CASE("C++23 boundary behavior: session IDs export safely") {
  TempDir tmp;
  SessionState session = session_create(tmp.path / "agent", tmp.path.string(), std::nullopt, false, std::nullopt, "x");
  std::string written;
  CHECK(session_export_html(session, std::nullopt, written));
  CHECK(std::filesystem::exists(written));
  const auto shared = session_share(session, "radius", "");
  CHECK_FALSE(shared.first);
  CHECK(shared.second.find("Radius sharing requires") != std::string::npos);
}

TEST_CASE("Truncation head, tail, and line") {
  const auto h = truncate_head("line1\nline2\nline3\nline4", {.max_lines = 2, .max_bytes = 1024});
  CHECK(h.truncated);
  CHECK(h.truncated_by == "lines");
  CHECK(h.content == "line1\nline2");

  const auto t = truncate_tail("a\nb\nc\nd", {.max_lines = 2, .max_bytes = 1024});
  CHECK(t.truncated);
  CHECK(t.content == "c\nd");

  const auto [tl, was_trunc] = truncate_line("abcdefghij", 4);
  CHECK(was_trunc);
  CHECK(tl == "abcd... [truncated]");
}

TEST_CASE("Built-in tools: write, read, edit (CRLF + BOM), ls, find, grep, bash") {
  TempDir tmp;
  ToolContext ctx{.cwd = tmp.path.string()};

  const auto wr = tool_write({{"path", "hello.txt"}, {"content", "\xEF\xBB\xBFline1\r\nline2\r\nline3\r\n"}}, ctx);
  CHECK_FALSE(wr.is_error);

  const auto rd = tool_read({{"path", "hello.txt"}, {"offset", 2}, {"limit", 1}}, ctx);
  CHECK_FALSE(rd.is_error);
  CHECK(tool_result_plain_text(rd).find("line2") != std::string::npos);

  const auto ed = tool_edit(
      {{"path", "hello.txt"}, {"edits", nlohmann::json::array({{{"oldText", "line2"}, {"newText", "LINE_TWO"}}})}},
      ctx);
  CHECK_FALSE(ed.is_error);

  std::ifstream ifs(tmp.path / "hello.txt", std::ios::binary);
  const std::string raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
  CHECK(raw == "\xEF\xBB\xBFline1\r\nLINE_TWO\r\nline3\r\n");

  const auto ls_res = tool_ls({{"path", "."}}, ctx);
  CHECK_FALSE(ls_res.is_error);
  CHECK(tool_result_plain_text(ls_res).find("hello.txt") != std::string::npos);

  const auto find_res = tool_find({{"pattern", "*.txt"}}, ctx);
  CHECK_FALSE(find_res.is_error);
  CHECK(tool_result_plain_text(find_res).find("hello.txt") != std::string::npos);

  const auto grep_res = tool_grep({{"pattern", "LINE_TWO"}, {"literal", true}}, ctx);
  CHECK_FALSE(grep_res.is_error);
  CHECK(tool_result_plain_text(grep_res).find("LINE_TWO") != std::string::npos);

  const auto bash_res = tool_bash({{"command", "echo hi_epsilon"}}, ctx);
  CHECK_FALSE(bash_res.is_error);
  CHECK(tool_result_plain_text(bash_res).find("hi_epsilon") != std::string::npos);
}

TEST_CASE("Session tree, branching, fork, clone, and HTML export") {
  TempDir tmp;
  SessionState sess = session_create(tmp.path / "agent", tmp.path.string());

  sess = session_append_message(std::move(sess),
                                {.role = "user", .content = {{.type = "text", .text = "first"}}, .timestamp = 1});
  const std::string id1 = *sess.leaf_id;

  sess = session_append_message(std::move(sess),
                                {.role = "assistant", .content = {{.type = "text", .text = "reply1"}}, .timestamp = 2});
  auto [branched, ok] = session_branch_to(std::move(sess), id1);
  CHECK(ok);
  sess = session_append_message(std::move(branched),
                                {.role = "assistant", .content = {{.type = "text", .text = "reply2"}}, .timestamp = 3});

  const auto ctx = session_build_context(sess);
  REQUIRE(ctx.messages.size() == 2);
  CHECK(message_plain_text(ctx.messages[1]) == "reply2");

  std::string html_path;
  CHECK(session_export_html(sess, std::nullopt, html_path));
  CHECK(std::filesystem::exists(html_path));

  const auto forked = session_fork_from(sess, id1);
  REQUIRE(forked.has_value());
  CHECK(forked->second == "first");
}

TEST_CASE("Compaction serialization and threshold") {
  CHECK(should_compact(190000, 200000));
  CHECK_FALSE(should_compact(10000, 200000));

  const AgentMessage u{.role = "user", .content = {{.type = "text", .text = "Fix bug"}}};
  const AgentMessage a{.role = "assistant", .content = {{.type = "text", .text = "Checking file"}}};
  const std::string s = serialize_conversation({u, a});
  CHECK(s.find("[User]: Fix bug") != std::string::npos);
  CHECK(s.find("[Assistant]: Checking file") != std::string::npos);
}

TEST_CASE("Extensibility: Skills, Prompt Templates, Themes, Keybindings") {
  TempDir tmp;
  const ScopedHome scoped_home(tmp.path);
  const std::filesystem::path agent_dir = tmp.path / "agent";
  std::filesystem::create_directories(agent_dir / "skills" / "demo");
  {
    std::ofstream ofs(agent_dir / "skills" / "demo" / "SKILL.md");
    ofs << "---\nname: demo-skill\ndescription: Demo skill\n---\nFollow these steps.";
  }
  std::filesystem::create_directories(agent_dir / "prompts");
  {
    std::ofstream ofs(agent_dir / "prompts" / "review.md");
    ofs << "---\ndescription: Review code\n---\nReview $1 with ${2:-strict} mode. All: $@";
  }

  const ExtState ext = ext_load(agent_dir, tmp.path.string());
  REQUIRE(ext.skills.size() == 1);
  const auto sk_exp = ext_try_expand_input(ext, "/skill:demo-skill check main.cpp");
  REQUIRE(sk_exp.has_value());
  CHECK(sk_exp->find("Follow these steps.") != std::string::npos);
  CHECK(sk_exp->find("check main.cpp") != std::string::npos);

  const auto tpl_exp = ext_try_expand_input(ext, "/review \"my file.cpp\"");
  REQUIRE(tpl_exp.has_value());
  CHECK(*tpl_exp == "Review my file.cpp with strict mode. All: my file.cpp");
}

TEST_CASE("Provider payload builders") {
  CompletionRequest req;
  req.model = {"claude-sonnet-4-5-20250929",
               "Claude",
               "anthropic-messages",
               "anthropic",
               "",
               true,
               {"text"},
               200000,
               16384,
               {},
               {}};
  req.system_prompt = "You are helpful.";
  req.thinking_level = ThinkingLevel::Medium;
  req.messages.push_back({.role = "user", .content = {{.type = "text", .text = "Hi"}}});

  const auto ap = build_anthropic_payload(req);
  CHECK(ap["model"] == "claude-sonnet-4-5-20250929");
  CHECK(ap["thinking"]["type"] == "enabled");

  req.model.api = "openai-responses";
  req.model.id = "gpt-5";
  const auto rp = build_openai_responses_payload(req);
  CHECK(rp["model"] == "gpt-5");
  CHECK(rp["reasoning"]["effort"] == "medium");

  req.model.api = "google-generative-ai";
  req.model.id = "gemini-2.5-pro";
  const auto gp = build_google_payload(req);
  CHECK(gp["generationConfig"]["thinkingConfig"]["includeThoughts"] == true);
}

static std::string strip_ansi_for_test(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (std::size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '\x1b' && i + 1 < s.size() && s[i + 1] == '[') {
      i += 2;
      while (i < s.size() && (s[i] < '@' || s[i] > '~')) ++i;
      continue;
    }
    out.push_back(s[i]);
  }
  return out;
}

static std::string render_element_to_string(ftxui::Element el, int width = 100, int height = 20) {
  auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(width), ftxui::Dimension::Fixed(height));
  ftxui::Render(screen, el);
  return strip_ansi_for_test(screen.ToString());
}

TEST_CASE("TUI pure renderers match epsilon layout") {
  const Theme dark = theme_builtin_dark();

  SUBCASE("Header compact and expanded") {
    const std::string compact = render_element_to_string(render_header(dark, false, "0.1.0"), 100, 10);
    CHECK(compact.find("v0.1.0") != std::string::npos);
    CHECK(compact.find("esc interrupt") != std::string::npos);
    CHECK(compact.find("Press ctrl+o to show full startup help.") != std::string::npos);

    const std::string expanded = render_element_to_string(render_header(dark, true, "0.1.0"), 100, 22);
    CHECK(expanded.find("ctrl+c twice to exit") != std::string::npos);
    CHECK(expanded.find("shift+tab to cycle thinking level") != std::string::npos);
  }

  SUBCASE("Tool execution bash tail truncation and read range") {
    TranscriptItem bash_item;
    bash_item.role = "tool";
    bash_item.tool_name = "bash";
    bash_item.tool_arg = "ls -la";
    bash_item.text = "l1\nl2\nl3\nl4\nl5\nl6\nl7";
    const std::string collapsed = render_element_to_string(render_tool_execution(bash_item, dark, false), 80, 12);
    CHECK(collapsed.find("$ ls -la") != std::string::npos);
    CHECK(collapsed.find("2 earlier lines") != std::string::npos);
    CHECK(collapsed.find("l7") != std::string::npos);

    TranscriptItem bash_err = bash_item;
    bash_err.is_error = true;
    bash_err.duration_ms = 800;
    const std::string err_collapsed = render_element_to_string(render_tool_execution(bash_err, dark, false), 80, 14);
    CHECK(err_collapsed.find("2 earlier lines") != std::string::npos);
    CHECK(err_collapsed.find("l7") != std::string::npos);
    CHECK(err_collapsed.find("Took 0.8s") != std::string::npos);

    TranscriptItem read_item;
    read_item.role = "tool";
    read_item.tool_name = "read";
    read_item.tool_arg = "src/main.cpp";
    read_item.tool_range = ":1-50";
    read_item.text = "int main() {\n\treturn 0;\n}";
    const std::string read_out = render_element_to_string(render_tool_execution(read_item, dark, false), 80, 6);
    CHECK(read_out.find("read src/main.cpp:1-50") != std::string::npos);
    CHECK(read_out.find("int main()") == std::string::npos);

    const std::string read_expanded = render_element_to_string(render_tool_execution(read_item, dark, true), 80, 8);
    CHECK(read_expanded.find("int main()") != std::string::npos);
    CHECK(read_expanded.find("   return 0;") != std::string::npos);

    TranscriptItem read_err = read_item;
    read_err.is_error = true;
    read_err.text = "ENOENT: no such file";
    const std::string read_err_out = render_element_to_string(render_tool_execution(read_err, dark, false), 80, 6);
    CHECK(read_err_out.find("ENOENT: no such file") != std::string::npos);
  }

  SUBCASE("File IO rendering: write preview, full edit diff, ls/find/grep limits") {
    TranscriptItem write_item;
    write_item.role = "tool";
    write_item.tool_name = "write";
    write_item.tool_arg = "src/demo.cpp";
    write_item.text = "l1\nl2\nl3\nl4\nl5\nl6\nl7\nl8\nl9\nl10\nl11\nl12\n";
    const std::string write_collapsed =
        render_element_to_string(render_tool_execution(write_item, dark, false), 80, 18);
    CHECK(write_collapsed.find("write src/demo.cpp") != std::string::npos);
    CHECK(write_collapsed.find("l10") != std::string::npos);
    CHECK(write_collapsed.find("l11") == std::string::npos);
    CHECK(write_collapsed.find("2 more lines, 12 total") != std::string::npos);

    TranscriptItem edit_item;
    edit_item.role = "tool";
    edit_item.tool_name = "edit";
    edit_item.tool_arg = "src/demo.cpp";
    edit_item.text = "@@ -1,12 +1,12 @@\n-old1\n+new1\n c1\n c2\n c3\n c4\n c5\n c6\n c7\n c8\n c9\n c10\n c11";
    const std::string edit_collapsed = render_element_to_string(render_tool_execution(edit_item, dark, false), 80, 22);
    CHECK(edit_collapsed.find("c11") != std::string::npos);
    CHECK(edit_collapsed.find("more lines") == std::string::npos);

    TranscriptItem grep_item;
    grep_item.role = "tool";
    grep_item.tool_name = "grep";
    grep_item.tool_arg = "foo";
    grep_item.tool_range = " in src";
    std::string grep_lines;
    for (int i = 1; i <= 18; ++i) grep_lines += "m" + std::to_string(i) + "\n";
    grep_item.text = grep_lines;
    const std::string grep_collapsed = render_element_to_string(render_tool_execution(grep_item, dark, false), 80, 24);
    CHECK(grep_collapsed.find("grep /foo/ in src") != std::string::npos);
    CHECK(grep_collapsed.find("m15") != std::string::npos);
    CHECK(grep_collapsed.find("m16") == std::string::npos);
    CHECK(grep_collapsed.find("3 more lines") != std::string::npos);
  }

  SUBCASE("Editor working spinner in top border and footer") {
    const std::string ed_working = render_element_to_string(
        render_editor_box(ftxui::text("hello"), dark, ThinkingLevel::High, false, true, 0, ""), 80, 4);
    CHECK(ed_working.find("⠋ Working... (esc to interrupt)") != std::string::npos);

    const std::string ed_compacting =
        render_element_to_string(render_editor_box(ftxui::text("hello"), dark, ThinkingLevel::High, false, true, 1,
                                                   "Auto-compacting context..."),
                                 80, 4);
    CHECK(ed_compacting.find("⠙ Auto-compacting context... (esc to interrupt)") != std::string::npos);

    TempDir rtmp;
    SessionState resumed = session_create(rtmp.path, rtmp.path.string(), std::nullopt, false);
    AgentMessage u1;
    u1.role = "user";
    u1.content.push_back({.type = "text", .text = "First question"});
    resumed = session_append_message(std::move(resumed), u1);
    AgentMessage a1;
    a1.role = "assistant";
    a1.model = "claude-sonnet-4-5";
    a1.content.push_back({.type = "thinking", .thinking = "reasoning"});
    a1.content.push_back({.type = "text", .text = "First answer"});
    resumed = session_append_message(std::move(resumed), a1);
    const auto rebuilt = build_transcript_from_session(resumed, rtmp.path.string());
    REQUIRE(rebuilt.size() == 2);
    CHECK(rebuilt[0].role == "user");
    CHECK(rebuilt[0].text == "First question");
    CHECK(rebuilt[1].role == "assistant");
    CHECK(rebuilt[1].title == "claude-sonnet-4-5");
    CHECK(rebuilt[1].thinking == "reasoning");
    CHECK(rebuilt[1].text == "First answer");

    FooterView fv;
    fv.cwd = "/tmp/demo";
    fv.git_branch = "main";
    fv.tokens.input = 1500;
    fv.tokens.output = 250;
    fv.tokens.cost = 0.012;
    fv.estimated_context_tokens = 20000;
    fv.context_window = 200000;
    fv.provider = "anthropic";
    fv.model_id = "claude-sonnet-4-5";
    fv.model_reasoning = true;
    fv.thinking_level = ThinkingLevel::Medium;
    const std::string foot = render_element_to_string(render_footer(fv, dark), 100, 3);
    CHECK(foot.find("/tmp/demo (main)") != std::string::npos);
    CHECK(foot.find("↑1.5k ↓250") != std::string::npos);
    CHECK(foot.find("10.0%/200k (auto)") != std::string::npos);
    CHECK(foot.find("(anthropic) claude-sonnet-4-5 • medium") != std::string::npos);

    FooterView fv_unknown;
    fv_unknown.cwd = "/tmp/demo";
    fv_unknown.git_branch = "main";
    fv_unknown.tokens = Usage{.input = 579000, .output = 89000, .cache_read = 12000000, .cost = 2.437};
    fv_unknown.latest_cache_hit_rate = 98.0;
    fv_unknown.context_window = 1000000;
    fv_unknown.context_usage_known = false;
    fv_unknown.auto_compaction = true;
    const std::string foot_unknown = render_element_to_string(render_footer(fv_unknown, dark), 100, 3);
    CHECK(foot_unknown.find("/tmp/demo (main)") == 0);
    CHECK(foot_unknown.find("↑579k ↓89k R12M CH98.0% $2.437 ?/1.0M (auto)") != std::string::npos);
  }

  SUBCASE("Model selector panel and inline file autocomplete") {
    PickerView pv;
    pv.hint = "Only showing models from configured providers.";
    pv.items = {
        PickerItem{.value = "anthropic/claude-sonnet-4-5",
                   .primary = "claude-sonnet-4-5",
                   .secondary = "(Claude Sonnet 4.5)",
                   .badge = "[anthropic]",
                   .is_current = true},
        PickerItem{.value = "openai/gpt-5", .primary = "gpt-5", .badge = "[openai]", .is_current = false},
    };
    pv.selected = 0;
    const std::string sel_out =
        render_element_to_string(render_selector_panel(pv, ftxui::text("sonnet"), dark), 100, 14);
    CHECK(sel_out.find("> sonnet") != std::string::npos);
    CHECK(sel_out.find("→ ✓ claude-sonnet-4-5 (Claude Sonnet 4.5) [anthropic]") != std::string::npos);
    CHECK(sel_out.find("Enter to select · Esc to cancel") != std::string::npos);

    const std::vector<PickerItem> files = {
        PickerItem{.value = "src/main.cpp", .primary = "src/main.cpp"},
        PickerItem{.value = "src/tui/render.cpp", .primary = "src/tui/render.cpp"},
    };
    const std::string ac_out =
        render_element_to_string(render_inline_autocomplete(files, 1, "No matching files", dark), 80, 5);
    CHECK(ac_out.find("  src/main.cpp") != std::string::npos);
    CHECK(ac_out.find("→ src/tui/render.cpp") != std::string::npos);
  }

  SUBCASE("Code block syntax highlighting") {
    CHECK(language_from_path("src/main.cpp") == "cpp");
    CHECK(language_from_path("app.ts") == "ts");
    const std::string md = "```cpp\nint foo() { return 42; } // ok\n```";
    const std::string out = render_element_to_string(render_markdown(md, dark), 80, 5);
    CHECK(out.find("int foo() { return 42; } // ok") != std::string::npos);
  }

  SUBCASE("Markdown tables and nested lists") {
    const std::string md = "| Name    | Role  |\n| ------- | ----- |\n| epsilon | agent |\n\n- top\n  - nested";
    const std::string out = render_element_to_string(render_markdown(md, dark), 80, 10);
    CHECK(out.find("┌─────────┬───────┐") != std::string::npos);
    CHECK(out.find("│ Name    │ Role  │") != std::string::npos);
    CHECK(out.find("│ epsilon │ agent │") != std::string::npos);
    CHECK(out.find("• top") != std::string::npos);
    CHECK(out.find("  ◦ nested") != std::string::npos);
  }

  SUBCASE("Inline markdown wraps without overlapping spans") {
    const std::string md =
        "It documents `@earendil/pi-terminal`, `@earendil/pi-ai`, `@earendil/pi-agent-core` "
        "along with [epsilon](file:///Users/demo/epsilon/README.md) covering CMake build and test commands.";
    const std::string out = render_element_to_string(render_markdown(md, dark), 60, 8);
    CHECK(out.find("@earendil/pi-terminal") != std::string::npos);
    CHECK(out.find("@earendil/pi-ai") != std::string::npos);
    CHECK(out.find("@earendil/pi-agent-core") != std::string::npos);
    CHECK(out.find("epsilon") != std::string::npos);
    CHECK(out.find("file:///Users/demo/epsilon/README.md") != std::string::npos);
    CHECK(out.find("test commands.") != std::string::npos);
  }

  SUBCASE("Edit diff with line-number gutters and firstChangedLine") {
    TranscriptItem edit_item;
    edit_item.role = "tool";
    edit_item.tool_name = "edit";
    edit_item.tool_arg = "src/main.cpp";
    edit_item.tool_range = ":10";
    edit_item.text = "@@ -10,2 +10,2 @@\n-old line\n+new line\n ctx";
    const std::string out = render_element_to_string(render_tool_execution(edit_item, dark, false), 80, 10);
    CHECK(out.find("edit src/main.cpp:10") != std::string::npos);
    CHECK(out.find("...") != std::string::npos);
    CHECK(out.find("-   10 old line") != std::string::npos);
    CHECK(out.find("+   10 new line") != std::string::npos);
    CHECK(out.find("    11 ctx") != std::string::npos);

    const std::string multi =
        build_unified_diff("a1\na2\na3\na4\na5\na6\na7\na8\na9\na10\na11\na12\na13\na14\na15\n",
                           "a1-mod\na2\na3\na4\na5\na6\na7\na8\na9\na10\na11\na12\na13\na14\na15-mod\n", 2);
    CHECK(multi.find("@@ -1,3 +1,3 @@") != std::string::npos);
    CHECK(multi.find("@@ -13,3 +13,3 @@") != std::string::npos);
  }

  SUBCASE("Bash tool elapsed timer and expanded header resources") {
    TranscriptItem pending_bash;
    pending_bash.role = "tool";
    pending_bash.tool_name = "bash";
    pending_bash.tool_arg = "sleep 2";
    pending_bash.pending = true;
    pending_bash.start_ms = 1000;
    const std::string running = render_element_to_string(render_tool_execution(pending_bash, dark, false, 3500), 80, 6);
    CHECK(running.find("Elapsed 2.5s") != std::string::npos);

    HeaderResources hres{.skills = 2, .templates = 1, .context_files = 3};
    const std::string hdr = render_element_to_string(render_header(dark, true, "0.1.0", hres), 100, 24);
    CHECK(hdr.find("Skills: 2 · Templates: 1 · Context files: 3") != std::string::npos);

    const std::string overflow = render_element_to_string(
        render_editor_box(ftxui::text("a\nb\nc"), dark, ThinkingLevel::Low, false, false, 0, "", 3), 80, 5);
    CHECK(overflow.find("↑ 3 more") != std::string::npos);

    const std::vector<PickerItem> skills = {
        PickerItem{.value = "/skill:demo",
                   .primary = "/skill:demo",
                   .secondary = "Line one\nLine two with a very long description that should be truncated cleanly"},
    };
    const std::string sk_out =
        render_element_to_string(render_inline_autocomplete(skills, 0, "No matching commands", dark), 100, 3);
    CHECK(sk_out.find("→ /skill:demo") != std::string::npos);
    CHECK(sk_out.find("...") != std::string::npos);
  }
}

TEST_CASE("CLI argument parsing: basics, unknown flags, missing values, --flag=value, --") {
  const std::filesystem::path def_dir = "/tmp/epsilon-agent";

  {
    const auto opts = parse_cli_args({"--model", "gpt-5", "--thinking", "high", "-c", "hello", "@a.txt"}, def_dir);
    CHECK_FALSE(opts.error.has_value());
    CHECK(opts.model == "gpt-5");
    CHECK(opts.thinking == ThinkingLevel::High);
    CHECK(opts.cont);
    CHECK(opts.positional == std::vector<std::string>{"hello", "@a.txt"});
  }

  {
    const auto opts = parse_cli_args({"--model=claude-sonnet", "--tools=read,grep", "--name=my session"}, def_dir);
    CHECK_FALSE(opts.error.has_value());
    CHECK(opts.model == "claude-sonnet");
    REQUIRE(opts.enabled_tools.has_value());
    CHECK(*opts.enabled_tools == std::vector<std::string>{"read", "grep"});
    CHECK(opts.name == "my session");
  }

  {
    const auto opts = parse_cli_args({"--unknown-flag", "prompt"}, def_dir);
    REQUIRE(opts.error.has_value());
    CHECK(opts.error->find("Unknown option") != std::string::npos);
  }

  {
    const auto opts = parse_cli_args({"--model"}, def_dir);
    REQUIRE(opts.error.has_value());
    CHECK(opts.error->find("Missing value") != std::string::npos);
  }

  {
    const auto opts = parse_cli_args({"--print=yes"}, def_dir);
    REQUIRE(opts.error.has_value());
    CHECK(opts.error->find("does not take a value") != std::string::npos);
  }

  {
    const auto opts = parse_cli_args({"-p", "--", "--not-a-flag", "-x"}, def_dir);
    CHECK_FALSE(opts.error.has_value());
    CHECK(opts.print);
    CHECK(opts.positional == std::vector<std::string>{"--not-a-flag", "-x"});
  }
}

TEST_CASE("CLI --mode and --tui-mode validation and execution mode resolution") {
  const std::filesystem::path def_dir = "/tmp/epsilon-agent";

  {
    const auto opts = parse_cli_args({"--mode", "text"}, def_dir);
    CHECK_FALSE(opts.error.has_value());
    CHECK(resolve_execution_mode(opts, true, true) == ExecutionMode::Print);
  }
  {
    const auto opts = parse_cli_args({"--mode=json"}, def_dir);
    CHECK_FALSE(opts.error.has_value());
    CHECK(resolve_execution_mode(opts, true, true) == ExecutionMode::Json);
  }
  {
    const auto opts = parse_cli_args({"--mode", "rpc"}, def_dir);
    CHECK_FALSE(opts.error.has_value());
    CHECK(resolve_execution_mode(opts, false, false) == ExecutionMode::Rpc);
  }
  {
    const auto opts = parse_cli_args({}, def_dir);
    CHECK(resolve_execution_mode(opts, true, true) == ExecutionMode::Interactive);
    CHECK(resolve_execution_mode(opts, false, true) == ExecutionMode::Print);
    CHECK(resolve_execution_mode(opts, true, false) == ExecutionMode::Print);
  }
  {
    const auto opts = parse_cli_args({"--mode", "bogus"}, def_dir);
    REQUIRE(opts.error.has_value());
    CHECK(opts.error->find("Invalid mode") != std::string::npos);
  }
  {
    const auto opts = parse_cli_args({"--tui-mode", "regular"}, def_dir);
    CHECK_FALSE(opts.error.has_value());
    CHECK(opts.tui_mode == TuiMode::Regular);
  }
  {
    const auto opts = parse_cli_args({"--tui-mode", "invalid"}, def_dir);
    REQUIRE(opts.error.has_value());
    CHECK(opts.error->find("Invalid tui-mode") != std::string::npos);
  }
}

TEST_CASE("CLI -r and --resume") {
  const std::filesystem::path def_dir = "/tmp/epsilon-agent";

  {
    const auto opts = parse_cli_args({"-r"}, def_dir);
    CHECK_FALSE(opts.error.has_value());
    CHECK(opts.resume);
  }
  {
    const auto opts = parse_cli_args({"--resume"}, def_dir);
    CHECK_FALSE(opts.error.has_value());
    CHECK(opts.resume);
  }
  {
    const auto opts = parse_cli_args({"--resume=yes"}, def_dir);
    REQUIRE(opts.error.has_value());
    CHECK(opts.error->find("does not take a value") != std::string::npos);
  }
}

TEST_CASE("CLI subcommands (auth, mcp) and mcp add parsing") {
  const std::filesystem::path def_dir = "/tmp/epsilon-agent";

  {
    const auto opts = parse_cli_args({"--agent-dir", "/tmp/custom", "auth", "check", "openai"}, def_dir);
    CHECK_FALSE(opts.error.has_value());
    CHECK(opts.subcommand == CliSubcommand::Auth);
    CHECK(opts.agent_dir == "/tmp/custom");
    CHECK(opts.subcommand_args == std::vector<std::string>{"check", "openai"});
  }
  {
    const auto opts = parse_cli_args({"mcp", "list", "--agent-dir=/tmp/custom2"}, def_dir);
    CHECK_FALSE(opts.error.has_value());
    CHECK(opts.subcommand == CliSubcommand::Mcp);
    CHECK(opts.agent_dir == "/tmp/custom2");
    CHECK(opts.subcommand_args == std::vector<std::string>{"list"});
  }
  {
    const auto add = parse_mcp_add_args({"fs", "--env", "FOO=bar", "--disabled", "--", "npx", "-y", "@mcp/fs"});
    CHECK_FALSE(add.error.has_value());
    CHECK(add.name == "fs");
    CHECK(add.type == "stdio");
    CHECK(add.command == "npx");
    CHECK(add.args == std::vector<std::string>{"-y", "@mcp/fs"});
    CHECK(add.env.at("FOO") == "bar");
    CHECK_FALSE(add.enabled);
  }
  {
    const auto add = parse_mcp_add_args({"remote", "--url", "https://mcp.example.com", "--header", "X-Key=123"});
    CHECK_FALSE(add.error.has_value());
    CHECK(add.name == "remote");
    CHECK(add.type == "http");
    CHECK(add.url == "https://mcp.example.com");
    CHECK(add.headers.at("X-Key") == "123");
  }
  {
    const auto add = parse_mcp_add_args({"broken"});
    REQUIRE(add.error.has_value());
    CHECK(add.error->find("requires --command") != std::string::npos);
  }
}

TEST_CASE("CLI --offline and --verbose flags") {
  const std::filesystem::path def_dir = "/tmp/epsilon-agent";

  {
    const auto opts = parse_cli_args({"--offline", "--verbose"}, def_dir);
    CHECK_FALSE(opts.error.has_value());
    CHECK(opts.offline);
    CHECK(opts.verbose);
  }
  {
    const auto opts = parse_cli_args({"--offline=1"}, def_dir);
    REQUIRE(opts.error.has_value());
    CHECK(opts.error->find("does not take a value") != std::string::npos);
  }
}

TEST_CASE("CLI --thinking, --provider, and --api-key validation") {
  const std::filesystem::path def_dir = "/tmp/epsilon-agent";

  {
    const auto opts = parse_cli_args({"--thinking", "turbo"}, def_dir);
    REQUIRE(opts.error.has_value());
    CHECK(opts.error->find("Invalid thinking level") != std::string::npos);
  }
  {
    const auto opts = parse_cli_args({"--provider", "anthropic"}, def_dir);
    REQUIRE(opts.error.has_value());
    CHECK(opts.error->find("--provider requires --model") != std::string::npos);
  }
  {
    const auto opts = parse_cli_args({"--api-key", "sk-123"}, def_dir);
    REQUIRE(opts.error.has_value());
    CHECK(opts.error->find("--api-key requires --model") != std::string::npos);
  }
  {
    const auto opts =
        parse_cli_args({"--provider", "anthropic", "--model", "claude-sonnet-4-5", "--api-key", "sk-123"}, def_dir);
    CHECK_FALSE(opts.error.has_value());
    CHECK(opts.provider == "anthropic");
    CHECK(opts.model == "claude-sonnet-4-5");
    CHECK(opts.api_key == "sk-123");
  }
}

TEST_CASE("CLI @image MIME type detection") {
  CHECK(detect_image_mime_type("a.png") == "image/png");
  CHECK(detect_image_mime_type("a.JPG") == "image/jpeg");
  CHECK(detect_image_mime_type("a.jpeg") == "image/jpeg");
  CHECK(detect_image_mime_type("a.gif") == "image/gif");
  CHECK(detect_image_mime_type("a.webp") == "image/webp");
  CHECK(detect_image_mime_type("a.bmp") == "image/bmp");
  CHECK_FALSE(detect_image_mime_type("a.txt").has_value());
}

TEST_CASE("MCP config persistence, sse type parsing, and cpp-mcp stdio failure handling") {
  TempDir tmp;
  const auto sse_add = parse_mcp_add_args({"events", "--type", "sse", "--url", "http://localhost:8080/sse"});
  CHECK_FALSE(sse_add.error.has_value());
  CHECK(sse_add.type == "sse");
  CHECK(sse_add.url == "http://localhost:8080/sse");

  McpState st = mcp_load(tmp.path, tmp.path.string());
  McpServerConfig cfg;
  cfg.name = "missing-stdio";
  cfg.type = "stdio";
  cfg.command = "/nonexistent-mcp-binary-12345";
  st = mcp_add_server(std::move(st), std::move(cfg));
  REQUIRE(st.servers.contains("missing-stdio"));
  CHECK_FALSE(st.servers.at("missing-stdio").connected);
  CHECK_FALSE(st.servers.at("missing-stdio").last_error.empty());

  const McpState reloaded = mcp_load(tmp.path, tmp.path.string());
  REQUIRE(reloaded.servers.contains("missing-stdio"));
  CHECK(reloaded.servers.at("missing-stdio").config.type == "stdio");
  CHECK(reloaded.servers.at("missing-stdio").config.command == "/nonexistent-mcp-binary-12345");
}

TEST_CASE("Agent Plugins: manifest, skills, mcp.json ${PLUGIN_ROOT}, and portable hooks") {
  TempDir tmp;
  const std::filesystem::path agent_dir = tmp.path / "agent";
  const std::filesystem::path cwd = tmp.path / "project";
  const std::filesystem::path pl_dir = cwd / ".epsilon" / "plugins" / "demo-plugin";
  std::filesystem::create_directories(pl_dir / "skills" / "plugin-skill");

  {
    std::ofstream ofs(pl_dir / "plugin.json");
    ofs << R"({"name":"demo-plugin","displayName":"Demo Plugin","version":"1.1.0"})";
  }
  {
    std::ofstream ofs(pl_dir / "skills" / "plugin-skill" / "SKILL.md");
    ofs << "---\nname: plugin-skill\ndescription: Skill from plugin\n---\nUse plugin workflow.\n";
  }
  {
    std::ofstream ofs(pl_dir / "mcp.json");
    ofs << R"({"mcpServers":{"demo-srv":{"type":"stdio","command":"node","args":["${PLUGIN_ROOT}/srv.js"],"env":{"ROOT":"${PLUGIN_ROOT}"}}}})";
  }
  {
    std::ofstream ofs(pl_dir / "hooks.json");
    ofs << R"({
      "hooks": {
        "UserPromptSubmit": [
          {"command": "printf '{\"additionalContext\":\"plugin context\"}'"}
        ],
        "PreToolUse": [
          {"matcher": "bash", "command": "printf '{\"decision\":\"block\",\"reason\":\"bash blocked by plugin\"}'"}
        ]
      }
    })";
  }

  const PluginState plugins = plugins_discover(agent_dir, cwd.string());
  REQUIRE(plugins.plugins.size() == 1);
  const auto& pl = plugins.plugins[0];
  CHECK(pl.name == "demo-plugin");
  CHECK(pl.version == "1.1.0");
  REQUIRE(pl.skills.size() == 1);
  CHECK(pl.skills[0].name == "plugin-skill");
  CHECK(pl.skills[0].source == "plugin:demo-plugin");

  REQUIRE(pl.mcp_servers.contains("demo-srv"));
  const auto& srv = pl.mcp_servers.at("demo-srv");
  REQUIRE(srv.args.size() == 1);
  CHECK(srv.args[0].find(pl.root_dir.string() + "/srv.js") == 0);
  CHECK(srv.env.at("ROOT") == pl.root_dir.string());

  const ExtState ext = plugins_merge_ext(ext_load(agent_dir, cwd.string()), plugins, true);
  CHECK(std::any_of(ext.skills.begin(), ext.skills.end(), [](const Skill& s) { return s.name == "plugin-skill"; }));

  const McpState mcp = plugins_merge_mcp(mcp_load(agent_dir, cwd.string()), plugins);
  CHECK(mcp.servers.contains("demo-srv"));

  const auto prompt_hook =
      plugins_run_hooks(plugins, "UserPromptSubmit", {{"event", "UserPromptSubmit"}}, cwd.string());
  CHECK_FALSE(prompt_hook.blocked);
  CHECK(prompt_hook.additional_context == "plugin context");

  const auto bash_hook =
      plugins_run_hooks(plugins, "PreToolUse", {{"event", "PreToolUse"}, {"toolName", "bash"}}, cwd.string());
  CHECK(bash_hook.blocked);
  CHECK(bash_hook.reason == "bash blocked by plugin");

  const auto read_hook =
      plugins_run_hooks(plugins, "PreToolUse", {{"event", "PreToolUse"}, {"toolName", "read"}}, cwd.string());
  CHECK_FALSE(read_hook.blocked);

  const auto cli_opts = parse_cli_args({"--plugin", pl_dir.string(), "--no-plugins"}, agent_dir);
  CHECK_FALSE(cli_opts.error.has_value());
  CHECK(cli_opts.extra_plugins == std::vector<std::string>{pl_dir.string()});
  CHECK(cli_opts.no_plugins);
}

TEST_CASE("Project Trust Gating: store, resource gating, CLI flags, and Trust UI") {
  TempDir tmp;
  const ScopedHome scoped_home(tmp.path);
  const std::filesystem::path agent_dir = tmp.path / "agent";
  const std::filesystem::path parent_dir = tmp.path / "workspace";
  const std::filesystem::path proj_dir = parent_dir / "repo";
  std::filesystem::create_directories(proj_dir / ".epsilon" / "skills" / "proj-skill");
  std::filesystem::create_directories(proj_dir / ".epsilon" / "plugins" / "proj-plugin");

  {
    std::ofstream ofs(proj_dir / ".epsilon" / "skills" / "proj-skill" / "SKILL.md");
    ofs << "---\nname: proj-skill\ndescription: Project skill\n---\nBody\n";
  }
  {
    std::ofstream ofs(proj_dir / ".epsilon" / "mcp.json");
    ofs << R"({"mcpServers":{"proj-mcp":{"type":"stdio","command":"echo"}}})";
  }
  {
    std::ofstream ofs(proj_dir / ".epsilon" / "plugins" / "proj-plugin" / "plugin.json");
    ofs << R"({"name":"proj-plugin"})";
  }

  CHECK(has_trust_requiring_project_resources(proj_dir.string()));

  // Untrusted: project skills, mcp.json, and plugins are ignored
  {
    const ExtState ext_untrusted = ext_load(agent_dir, proj_dir.string(), {.trust_project = false});
    CHECK(ext_untrusted.skills.empty());
    const McpState mcp_untrusted = mcp_load(agent_dir, proj_dir.string(), false);
    CHECK_FALSE(mcp_untrusted.servers.contains("proj-mcp"));
    const PluginState pl_untrusted = plugins_discover(agent_dir, proj_dir.string(), {}, false);
    CHECK(pl_untrusted.plugins.empty());
  }

  // Trusted: project resources are loaded
  {
    const ExtState ext_trusted = ext_load(agent_dir, proj_dir.string(), {.trust_project = true});
    CHECK(std::any_of(ext_trusted.skills.begin(), ext_trusted.skills.end(),
                      [](const Skill& s) { return s.name == "proj-skill"; }));
    const McpState mcp_trusted = mcp_load(agent_dir, proj_dir.string(), true);
    CHECK(mcp_trusted.servers.contains("proj-mcp"));
    const PluginState pl_trusted = plugins_discover(agent_dir, proj_dir.string(), {}, true);
    CHECK(pl_trusted.plugins.size() == 1);
  }

  // Store persistence, parent inheritance, and defaultProjectTrust setting
  ProjectTrustStore store(agent_dir);
  CHECK_FALSE(store.get(proj_dir.string()).has_value());
  store.set(proj_dir.string(), false);
  CHECK(store.get(proj_dir.string()) == false);

  const auto opts_parent = get_project_trust_options(proj_dir.string(), false);
  REQUIRE(opts_parent.size() == 3);
  store.set_many(opts_parent[1].updates); // Trust parent folder + clear child override
  const auto inherited = store.get_entry(proj_dir.string());
  REQUIRE(inherited.has_value());
  CHECK(inherited->decision == true);
  CHECK(inherited->path == opts_parent[1].saved_path);

  std::filesystem::create_directories(agent_dir);
  {
    std::ofstream ofs(agent_dir / "settings.json");
    ofs << R"({"defaultProjectTrust":"never"})";
  }
  CHECK(load_default_project_trust(agent_dir) == DefaultProjectTrust::Never);

  // CLI --approve / --no-approve
  {
    const auto a1 = parse_cli_args({"-a"}, agent_dir);
    CHECK_FALSE(a1.error.has_value());
    CHECK(a1.project_trust_override == true);
    const auto a2 = parse_cli_args({"--no-approve"}, agent_dir);
    CHECK_FALSE(a2.error.has_value());
    CHECK(a2.project_trust_override == false);
  }

  // Trust UI rendering matching pi
  {
    const Theme dark = theme_builtin_dark();
    const std::string sel_ui = render_element_to_string(
        render_trust_selector(proj_dir.string(), inherited, true, opts_parent, 1, dark), 100, 18);
    CHECK(sel_ui.find("Project trust") != std::string::npos);
    CHECK(sel_ui.find("Saved decision: trusted (inherited from") != std::string::npos);
    CHECK(sel_ui.find("Current session: trusted") != std::string::npos);
    CHECK(sel_ui.find("✓ ") != std::string::npos);
    CHECK(sel_ui.find("→ ") != std::string::npos);
    CHECK(sel_ui.find("↑↓ navigate  Enter save  Esc cancel") != std::string::npos);

    const auto prompt_opts = get_project_trust_options(proj_dir.string(), true);
    const std::string prompt_ui =
        render_element_to_string(render_trust_prompt(proj_dir.string(), prompt_opts, 0, dark), 100, 18);
    CHECK(prompt_ui.find("Trust project folder?") != std::string::npos);
    CHECK(prompt_ui.find("Trust (this session only)") != std::string::npos);
    CHECK(prompt_ui.find("Do not trust (this session only)") != std::string::npos);
  }
}

TEST_CASE("Settings: global + project override, trust gating, and patching") {
  TempDir tmp;
  const std::filesystem::path agent_dir = tmp.path / "agent";
  const std::filesystem::path cwd = tmp.path / "proj";
  std::filesystem::create_directories(agent_dir);
  std::filesystem::create_directories(cwd / ".epsilon");

  {
    std::ofstream ofs(agent_dir / "settings.json");
    ofs << R"({
      "defaultProvider": "anthropic",
      "defaultModel": "claude-sonnet-4-5",
      "defaultThinkingLevel": "medium",
      "defaultTools": ["read", "grep"],
      "steeringMode": "one-at-a-time",
      "followUpMode": "all",
      "retry": {"enabled": true, "maxRetries": 5, "provider": {"timeoutMs": 90000}},
      "compaction": {"enabled": false, "reserveTokens": 8192},
      "sessionShareDestination": "radius",
      "defaultProjectTrust": "always"
    })";
  }
  {
    std::ofstream ofs(cwd / ".epsilon" / "settings.json");
    ofs << R"({"defaultThinkingLevel": "high", "theme": "light", "hideThinkingBlock": true})";
  }

  const EpsilonSettings untrusted = settings_load(agent_dir, cwd.string(), false);
  CHECK(untrusted.default_provider == "anthropic");
  CHECK(untrusted.default_thinking_level == ThinkingLevel::Medium);
  CHECK_FALSE(untrusted.theme.has_value());
  CHECK_FALSE(untrusted.hide_thinking_block);

  const EpsilonSettings trusted = settings_load(agent_dir, cwd.string(), true);
  CHECK(trusted.default_thinking_level == ThinkingLevel::High);
  CHECK(trusted.theme == "light");
  CHECK(trusted.hide_thinking_block);
  REQUIRE(trusted.default_tools.has_value());
  CHECK(*trusted.default_tools == std::vector<std::string>{"read", "grep"});
  CHECK(trusted.steering_mode == QueueMode::OneAtATime);
  CHECK(trusted.follow_up_mode == QueueMode::All);
  CHECK(trusted.retry.max_retries == 5);
  CHECK(trusted.retry.provider_timeout_ms == 90000);
  CHECK_FALSE(trusted.compaction.enabled);
  CHECK(trusted.compaction.reserve_tokens == 8192);
  CHECK(trusted.session_share_destination == "radius");
  CHECK(trusted.default_project_trust == DefaultProjectTrust::Always);

  settings_patch_global(agent_dir, {{"hideThinkingBlock", true}, {"tuiMode", "regular"}});
  const EpsilonSettings patched = settings_load(agent_dir, "", false);
  CHECK(patched.hide_thinking_block);
  CHECK(patched.tui_mode == TuiMode::Regular);
  CHECK(patched.default_provider == "anthropic");
}

TEST_CASE("Footer latest cache hit rate calculation and rendering") {
  std::vector<AgentMessage> msgs;
  CHECK(compute_latest_cache_hit_rate(msgs) == doctest::Approx(-1.0));

  AgentMessage a1;
  a1.role = "assistant";
  a1.usage = Usage{.input = 250, .output = 50, .cache_read = 750};
  msgs.push_back(a1);
  CHECK(compute_latest_cache_hit_rate(msgs) == doctest::Approx(75.0));

  FooterView fv;
  fv.cwd = "/tmp/demo";
  fv.tokens = a1.usage;
  fv.latest_cache_hit_rate = compute_latest_cache_hit_rate(msgs);
  const std::string out = render_element_to_string(render_footer(fv, theme_builtin_dark()), 120, 4);
  CHECK(out.find("CH75.0%") != std::string::npos);
}

TEST_CASE("OpenAI Completions and Responses thinking_delta streaming") {
  {
    OpenAIStreamState st;
    std::string thinking_deltas;
    std::string text_deltas;
    StreamCallbacks cb;
    cb.on_thinking_delta = [&](int, const std::string& d) {
      thinking_deltas += d;
    };
    cb.on_text_delta = [&](int, const std::string& d) {
      text_deltas += d;
    };

    process_openai_completions_sse_data(R"({"choices":[{"delta":{"reasoning_content":"step 1 "}}]})", st, cb);
    process_openai_completions_sse_data(R"({"choices":[{"delta":{"reasoning":"step 2"}}]})", st, cb);
    process_openai_completions_sse_data(R"({"choices":[{"delta":{"content":"answer"}}]})", st, cb);
    finalize_openai_stream_state(Model{.id = "o3", .api = "openai-completions"}, st, cb);

    CHECK(thinking_deltas == "step 1 step 2");
    CHECK(text_deltas == "answer");
    REQUIRE(st.out.content.size() == 2);
    CHECK(st.out.content[0].type == "thinking");
    CHECK(st.out.content[0].thinking == "step 1 step 2");
    CHECK(st.out.content[1].type == "text");
    CHECK(st.out.content[1].text == "answer");
  }

  {
    OpenAIStreamState st;
    std::string thinking_deltas;
    StreamCallbacks cb;
    cb.on_thinking_delta = [&](int, const std::string& d) {
      thinking_deltas += d;
    };

    process_openai_responses_sse_data("", R"({"type":"response.reasoning_summary_text.delta","delta":"plan "})", st,
                                      cb);
    process_openai_responses_sse_data("", R"({"type":"response.reasoning_text.delta","delta":"details"})", st, cb);
    process_openai_responses_sse_data("", R"({"type":"response.output_text.delta","delta":"ok"})", st, cb);
    finalize_openai_stream_state(Model{.id = "gpt-5", .api = "openai-responses"}, st, cb);

    CHECK(thinking_deltas == "plan details");
    REQUIRE(st.out.content.size() == 2);
    CHECK(st.out.content[0].type == "thinking");
    CHECK(st.out.content[0].thinking == "plan details");
  }
}

TEST_CASE("Auth: OAuth PKCE, authorize URL, expiration, and locked auth.json persistence") {
  // RFC 7636 Appendix B test vector for S256
  CHECK(auth_pkce_challenge_s256("dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk") ==
        "E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM");

  const auto cfg = auth_get_oauth_provider("anthropic");
  REQUIRE(cfg.has_value());
  const auto start = auth_start_oauth(*cfg);
  CHECK(start.authorize_url.find("code_challenge_method=S256") != std::string::npos);
  CHECK(start.authorize_url.find("response_type=code") != std::string::npos);
  CHECK_FALSE(start.verifier.empty());

  TempDir tmp;
  AuthState st = auth_load(tmp.path);
  Credential c;
  c.type = "oauth";
  c.access = "tok-123";
  c.refresh = "ref-456";
  c.expires = now_ms() + 3600000;
  st = auth_set_oauth_credential(std::move(st), "anthropic", c);
  CHECK_FALSE(auth_is_credential_expired(c));
  CHECK(auth_resolve_api_key(st, "anthropic") == "tok-123");

  const AuthState reloaded = auth_load(tmp.path);
  REQUIRE(reloaded.credentials.contains("anthropic"));
  CHECK(reloaded.credentials.at("anthropic").type == "oauth");
  CHECK(reloaded.credentials.at("anthropic").refresh == "ref-456");

  Credential expired = c;
  expired.expires = now_ms() - 1000;
  CHECK(auth_is_credential_expired(expired));
}

TEST_CASE("Providers: Bedrock Converse payload and custom streamSimple provider registration") {
  CompletionRequest req;
  req.model = Model{.id = "anthropic.claude-3-5-sonnet",
                    .api = "bedrock-converse-stream",
                    .provider = "amazon-bedrock",
                    .max_tokens = 4096};
  req.system_prompt = "Be concise.";
  AgentMessage umsg;
  umsg.role = "user";
  umsg.content.push_back({.type = "text", .text = "hello"});
  req.messages.push_back(std::move(umsg));
  req.tools.push_back(ToolDefinition{.name = "read", .description = "Read file", .parameters = {{"type", "object"}}});

  const auto payload = build_bedrock_converse_payload(req);
  REQUIRE(payload.contains("messages"));
  REQUIRE(payload.contains("system"));
  REQUIRE(payload.contains("toolConfig"));
  CHECK(payload["messages"][0]["role"] == "user");
  CHECK(payload["messages"][0]["content"][0]["text"] == "hello");

  providers_register_custom("my-custom-api", [](const CompletionRequest& r, const StreamCallbacks& cb) {
    if (cb.on_start) cb.on_start();
    if (cb.on_text_delta) cb.on_text_delta(0, "custom-ok");
    AgentMessage m;
    m.role = "assistant";
    m.model = r.model.id;
    m.content.push_back({.type = "text", .text = "custom-ok"});
    m.stop_reason = "stop";
    return m;
  });

  CompletionRequest creq;
  creq.model = Model{.id = "custom-1", .api = "my-custom-api", .provider = "custom"};
  std::string streamed;
  const auto resp = stream_completion(creq, {.on_text_delta = [&](int, const std::string& d) { streamed += d; }});
  CHECK(streamed == "custom-ok");
  CHECK(resp.content[0].text == "custom-ok");
  providers_unregister_custom("my-custom-api");
}

TEST_CASE("Virtual Models (pi-virtual): route resolution and session state persistence") {
  TempDir tmp;
  ModelCatalog cat = models_load(tmp.path);
  VirtualModelDefinition vdef;
  vdef.id = "auto-router";
  vdef.name = "Auto Router";
  vdef.routes["user"] = VirtualModelRoute{
      .provider = "anthropic", .model_id = "claude-sonnet-4-5-20250929", .thinking = ThinkingLevel::High};
  vdef.routes["continuation"] =
      VirtualModelRoute{.provider = "openai", .model_id = "gpt-5", .thinking = ThinkingLevel::Low};
  cat = models_register_virtual(std::move(cat), vdef);

  const auto vm = models_get(cat, "pi-virtual", "auto-router");
  REQUIRE(vm.has_value());
  CHECK(vm->api == "pi-virtual");

  const auto r_user = models_resolve_virtual_route(cat, "pi-virtual", "auto-router", "user");
  REQUIRE(r_user.has_value());
  CHECK(r_user->provider == "anthropic");
  CHECK(r_user->thinking == ThinkingLevel::High);

  const auto r_cont = models_resolve_virtual_route(cat, "pi-virtual", "auto-router", "continuation");
  REQUIRE(r_cont.has_value());
  CHECK(r_cont->provider == "openai");
  CHECK(r_cont->thinking == ThinkingLevel::Low);

  SessionState sess = session_create(tmp.path, tmp.path.string(), std::nullopt, true);
  sess = session_append_custom(std::move(sess), "pi.virtual-model-state", {{"resolvedModel", "gpt-5"}});
  const auto latest = session_latest_custom_data(sess, "pi.virtual-model-state");
  REQUIRE(latest.has_value());
  CHECK((*latest)["resolvedModel"] == "gpt-5");
}

TEST_CASE("Transports, proxy, provider retries, and cache warmer") {
  http_set_global_proxy("http://127.0.0.1:8888");
  CHECK(http_get_global_proxy() == "http://127.0.0.1:8888");
  http_set_global_proxy("");
  CHECK(http_get_global_proxy().empty());

  CHECK(is_retryable_http_status(429));
  CHECK(is_retryable_http_status(503));
  CHECK_FALSE(is_retryable_http_status(400));

  CHECK_FALSE(cache_warmer_should_warm("off", true));
  CHECK(cache_warmer_should_warm("streaming", true));
  CHECK_FALSE(cache_warmer_should_warm("streaming", false));
  CHECK(cache_warmer_should_warm("idle", false));

  CompletionRequest req;
  req.model = Model{.id = "claude-sonnet-4-5", .max_tokens = 16384};
  req.thinking_level = ThinkingLevel::High;
  const CompletionRequest warm = cache_warmer_build_request(req);
  CHECK(warm.model.max_tokens == 1);
  CHECK(warm.thinking_level == ThinkingLevel::Off);
}

TEST_CASE("MCP OAuth tokens, deferred/codemode exposure, tool_search, and resource tools") {
  TempDir tmp;
  McpState st = mcp_load(tmp.path, tmp.path.string(), true);
  st = mcp_set_oauth_token(std::move(st), "srv1",
                           McpOAuthToken{
                               .access_token = "mcp-acc-1",
                               .refresh_token = "mcp-ref-1",
                               .expires_at = now_ms() + 3600000,
                               .token_endpoint = "https://example.com/token",
                               .client_id = "cid-1",
                           });
  const McpState reloaded = mcp_load(tmp.path, tmp.path.string(), true);
  REQUIRE(reloaded.oauth_tokens.contains("srv1"));
  CHECK(reloaded.oauth_tokens.at("srv1").access_token == "mcp-acc-1");
  CHECK(reloaded.oauth_tokens.at("srv1").refresh_token == "mcp-ref-1");

  McpServerState s_def;
  s_def.config = McpServerConfig{.name = "def", .type = "stdio", .exposure = "deferred"};
  s_def.connected = true;
  s_def.tools.push_back({.server_name = "def",
                         .tool_name = "ping",
                         .registered_name = "mcp__def__ping",
                         .description = "Ping server",
                         .input_schema = {{"type", "object"}}});
  st.servers["def"] = s_def;

  McpServerState s_cm;
  s_cm.config = McpServerConfig{.name = "cm", .type = "stdio", .exposure = "codemode"};
  s_cm.connected = true;
  s_cm.tools.push_back({.server_name = "cm",
                        .tool_name = "eval",
                        .registered_name = "mcp__cm__eval",
                        .description = "Eval",
                        .input_schema = {{"type", "object"}}});
  st.servers["cm"] = s_cm;

  auto mtx = std::make_shared<std::mutex>();
  auto st_ptr = std::make_shared<McpState>(std::move(st));
  auto tools = mcp_registered_tools(mtx, st_ptr);
  auto has_tool = [&](const std::string& n) {
    return std::ranges::any_of(tools, [&](const RegisteredTool& rt) { return rt.definition.name == n; });
  };
  CHECK(has_tool("tool_search"));
  CHECK(has_tool("list_mcp_resources"));
  CHECK(has_tool("list_mcp_resource_templates"));
  CHECK(has_tool("read_mcp_resource"));
  CHECK_FALSE(has_tool("mcp__def__ping"));
  CHECK_FALSE(has_tool("mcp__cm__eval"));

  auto ts = std::ranges::find_if(tools, [](const RegisteredTool& rt) { return rt.definition.name == "tool_search"; });
  REQUIRE(ts != tools.end());
  ToolContext tctx;
  const auto res = ts->execute({{"query", "ping"}}, tctx);
  CHECK_FALSE(res.is_error);
  tools = mcp_registered_tools(mtx, st_ptr);
  CHECK(has_tool("mcp__def__ping"));
}

TEST_CASE("Cross-platform clipboard command selection") {
  const auto mac = clipboard_commands_for_env(true, "", "", "");
  CHECK(mac.copy_text_cmd.find("pbcopy") != std::string::npos);
  CHECK(mac.read_text_cmd.find("pbpaste") != std::string::npos);

  const auto wayland = clipboard_commands_for_env(false, "wayland-0", ":0", "");
  CHECK(wayland.copy_text_cmd.find("wl-copy") != std::string::npos);
  CHECK(wayland.read_image_png_cmd_template.find("wl-paste") != std::string::npos);

  const auto x11 = clipboard_commands_for_env(false, "", ":0", "");
  CHECK(x11.copy_text_cmd.find("xclip") != std::string::npos);
  CHECK(x11.read_image_png_cmd_template.find("xclip") != std::string::npos);

  const auto wsl = clipboard_commands_for_env(false, "", "", "Ubuntu");
  CHECK(wsl.copy_text_cmd.find("clip.exe") != std::string::npos);
  CHECK(wsl.read_text_cmd.find("powershell.exe") != std::string::npos);
}

TEST_CASE("Configurable keybindings event-to-spec mapping and dispatch") {
  const auto kb = keybindings_defaults();
  CHECK(ftxui_event_to_key_spec(ftxui::Event::Escape) == "escape");
  CHECK(ftxui_event_to_key_spec(ftxui::Event::TabReverse) == "shift+tab");
  CHECK(ftxui_event_to_key_spec(ftxui::Event::Special("\x18")) == "ctrl+x");
  CHECK(ftxui_event_to_key_spec(ftxui::Event::Special("\x0f")) == "ctrl+o");
  CHECK(ftxui_event_to_key_spec(ftxui::Event::Special("\x1b[111;5u")) == "ctrl+o");
  CHECK(ftxui_event_to_key_spec(ftxui::Event::Special("\x1b[79;5u")) == "ctrl+o");
  CHECK(ftxui_event_to_key_spec(ftxui::Event::Special("\x1b[27;5;111~")) == "ctrl+o");
  CHECK(ftxui_event_to_key_spec(ftxui::Event::Special("\x1b[111;5:3u")) == "");
  CHECK(ftxui_event_to_key_spec(ftxui::Event::Special("\x1b[112;6u")) == "shift+ctrl+p");
  CHECK(ftxui_event_to_key_spec(ftxui::Event::Special("\x1b[13;2u")) == "shift+enter");
  CHECK(ftxui_event_to_key_spec(ftxui::Event::Special("\x1b[27;2;13~")) == "shift+enter");
  CHECK(ftxui_event_to_key_spec(ftxui::Event::Special("\x1b[1;3A")) == "alt+up");
  CHECK(ftxui_event_to_key_spec(ftxui::Event::Special("\x1b[1;3D")) == "alt+left");
  CHECK(ftxui_event_to_key_spec(ftxui::Event::Special("\x1b[1;3C")) == "alt+right");
  CHECK(ftxui_event_to_key_spec(ftxui::Event::Special("\x1b[1;9D")) == "alt+left");
  CHECK(ftxui_event_to_key_spec(ftxui::Event::Special("\x1b[1;9C")) == "alt+right");
  CHECK(ftxui_event_to_key_spec(ftxui::Event::Special("\x1b\x1b[D")) == "alt+left");
  CHECK(ftxui_event_to_key_spec(ftxui::Event::Special("\x1b\x1b[C")) == "alt+right");
  CHECK(ftxui_event_to_key_spec(ftxui::Event::Special("\x1b"
                                                      "b")) == "alt+b");
  CHECK(ftxui_event_to_key_spec(ftxui::Event::Special("\x1b"
                                                      "f")) == "alt+f");
  CHECK(ftxui_event_to_key_spec(ftxui::Event::ArrowLeftCtrl) == "ctrl+left");
  CHECK(ftxui_event_to_key_spec(ftxui::Event::ArrowRightCtrl) == "ctrl+right");

  CHECK(keybindings_match(kb, "app.tools.expand", ftxui_event_to_key_spec(ftxui::Event::Special("\x0f"))));
  CHECK(keybindings_match(kb, "app.tools.expand", ftxui_event_to_key_spec(ftxui::Event::Special("\x1b[111;5u"))));
  CHECK(keybindings_match(kb, "app.tools.expand", ftxui_event_to_key_spec(ftxui::Event::Special("\x1b[27;5;111~"))));
  CHECK(keybindings_match(kb, "app.message.copy", ftxui_event_to_key_spec(ftxui::Event::Special("\x18"))));
  CHECK(keybindings_match(kb, "app.clear", ftxui_event_to_key_spec(ftxui::Event::Special("\x03"))));
  CHECK(keybindings_match(kb, "app.exit", ftxui_event_to_key_spec(ftxui::Event::Special("\x04"))));
  CHECK(keybindings_match(kb, "app.model.cycleReverse", ftxui_event_to_key_spec(ftxui::Event::Special("\x1b[112;6u"))));
  CHECK(keybindings_match(kb, "app.thinking.cycle", ftxui_event_to_key_spec(ftxui::Event::TabReverse)));
  CHECK(
      keybindings_match(kb, "tui.editor.cursorWordLeft", ftxui_event_to_key_spec(ftxui::Event::Special("\x1b[1;3D"))));
  CHECK(keybindings_match(kb, "tui.editor.cursorWordLeft",
                          ftxui_event_to_key_spec(ftxui::Event::Special("\x1b"
                                                                        "b"))));
  CHECK(
      keybindings_match(kb, "tui.editor.cursorWordRight", ftxui_event_to_key_spec(ftxui::Event::Special("\x1b[1;3C"))));
  CHECK(keybindings_match(kb, "tui.editor.cursorWordRight",
                          ftxui_event_to_key_spec(ftxui::Event::Special("\x1b"
                                                                        "f"))));

  KeybindingMap custom = kb;
  custom["app.message.copy"] = {"ctrl+y"};
  CHECK_FALSE(keybindings_match(custom, "app.message.copy", ftxui_event_to_key_spec(ftxui::Event::Special("\x18"))));
  CHECK(keybindings_match(custom, "app.message.copy", ftxui_event_to_key_spec(ftxui::Event::Special("\x19"))));
}

TEST_CASE("Editor Option+Left and Option+Right word jumping") {
  const auto kb = keybindings_defaults();
  std::string text = "hello world foo";
  int cursor = static_cast<int>(text.size());
  ftxui::InputOption opt;
  opt.cursor_position = &cursor;
  auto input = ftxui::Input(&text, "", opt);

  CHECK(dispatch_input_event(input, ftxui::Event::Special("\x1b[1;3D"), kb));
  CHECK(cursor == 12);
  CHECK(dispatch_input_event(input,
                             ftxui::Event::Special("\x1b"
                                                   "b"),
                             kb));
  CHECK(cursor == 6);
  CHECK(dispatch_input_event(input, ftxui::Event::Special("\x1b\x1b[D"), kb));
  CHECK(cursor == 0);

  CHECK(dispatch_input_event(input, ftxui::Event::Special("\x1b[1;3C"), kb));
  CHECK(cursor == 5);
  CHECK(dispatch_input_event(input,
                             ftxui::Event::Special("\x1b"
                                                   "f"),
                             kb));
  CHECK(cursor == 11);
  CHECK(dispatch_input_event(input, ftxui::Event::Special("\x1b[1;9C"), kb));
  CHECK(cursor == 15);
}

TEST_CASE("Thinking text truncation and ctrl+o expansion") {
  const std::string short_think = "line 1\nline 2";
  const auto short_res = truncate_thinking_preview(short_think, false);
  CHECK_FALSE(short_res.truncated);
  CHECK(short_res.remaining_lines == 0);
  CHECK(short_res.text == short_think);

  const std::string many_lines = "l1\nl2\nl3\nl4\nl5\nl6\nl7";
  const auto collapsed_lines = truncate_thinking_preview(many_lines, false);
  CHECK(collapsed_lines.truncated);
  CHECK(collapsed_lines.remaining_lines == 2);
  CHECK(collapsed_lines.text == "l1\nl2\nl3\nl4\nl5...");

  const auto expanded_lines = truncate_thinking_preview(many_lines, true);
  CHECK_FALSE(expanded_lines.truncated);
  CHECK(expanded_lines.remaining_lines == 0);
  CHECK(expanded_lines.text == many_lines);

  const std::string long_single(600, 'a');
  const auto collapsed_chars = truncate_thinking_preview(long_single, false);
  CHECK(collapsed_chars.truncated);
  CHECK(collapsed_chars.remaining_lines == 0);
  CHECK(collapsed_chars.text.size() == 403);
  CHECK(collapsed_chars.text.ends_with("..."));

  const Theme theme = theme_builtin_dark();
  TranscriptItem item;
  item.role = "assistant";
  item.thinking = many_lines;
  item.text = "answer";

  auto render_to_str = [](ftxui::Element el) {
    auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(80), ftxui::Dimension::Fixed(20));
    ftxui::Render(screen, el);
    return screen.ToString();
  };

  const std::string collapsed_render = render_to_str(render_assistant_message(item, theme, true, false));
  CHECK(collapsed_render.find("ctrl+o") != std::string::npos);
  CHECK(collapsed_render.find("l6") == std::string::npos);

  const std::string expanded_render = render_to_str(render_assistant_message(item, theme, true, true));
  CHECK(expanded_render.find("ctrl+o") == std::string::npos);
  CHECK(expanded_render.find("l7") != std::string::npos);

  const std::string streaming_collapsed = render_to_str(render_streaming_block("", many_lines, theme, true, false));
  CHECK(streaming_collapsed.find("ctrl+o") != std::string::npos);
  CHECK(streaming_collapsed.find("l7") == std::string::npos);

  const std::string streaming_expanded = render_to_str(render_streaming_block("", many_lines, theme, true, true));
  CHECK(streaming_expanded.find("ctrl+o") == std::string::npos);
  CHECK(streaming_expanded.find("l7") != std::string::npos);
}

TEST_CASE("Image dimension detection, terminal protocol detection, and Kitty/iTerm2 escapes") {
  // Minimal 24-byte PNG header with 320x240 IHDR
  std::string png(24, '\0');
  png[0] = '\x89';
  png[1] = 'P';
  png[2] = 'N';
  png[3] = 'G';
  png[18] = '\x01';
  png[19] = '\x40'; // width = 320
  png[22] = '\x00';
  png[23] = '\xF0'; // height = 240
  const auto dims = detect_image_dimensions(png, "image/png");
  CHECK(dims.width == 320);
  CHECK(dims.height == 240);

  CHECK(detect_terminal_image_protocol("ghostty", "xterm-ghostty", "") == TerminalImageProtocol::Kitty);
  CHECK(detect_terminal_image_protocol("iTerm.app", "xterm-256color", "") == TerminalImageProtocol::ITerm2);
  CHECK(detect_terminal_image_protocol("Apple_Terminal", "xterm-256color", "") == TerminalImageProtocol::None);

  const std::string kitty = format_kitty_image_escape("AAAA", 20, 10);
  CHECK(kitty.find("\x1b_Ga=T,f=100,c=20,r=10,m=0;AAAA\x1b\\") != std::string::npos);

  const std::string iterm = format_iterm2_image_escape("AAAA", 20, 10);
  CHECK(iterm.find("\x1b]1337;File=inline=1;width=20;height=10;preserveAspectRatio=1:AAAA\x07") != std::string::npos);

  CHECK(format_inline_image_passthrough("AAAA", TerminalImageProtocol::Kitty, 20, 10) == kitty);
  CHECK(format_inline_image_passthrough("AAAA", TerminalImageProtocol::ITerm2, 20, 10) == iterm);
  CHECK(format_inline_image_passthrough("AAAA", TerminalImageProtocol::None, 20, 10).empty());
}

TEST_CASE("Mermaid and LaTeX rendering in markdown") {
  CHECK(render_latex_text("\\alpha + \\beta^2 = \\frac{1}{2}") == "α + β² = (1)/(2)");
  CHECK(render_latex_text("x_{i} \\to \\infty") == "xᵢ → ∞");

  const auto diag = render_mermaid_ascii("flowchart LR\n  A[Start] --> |ok| B[Done]\n");
  REQUIRE(diag.size() == 1);
  CHECK(diag[0] == "[Start] ──(ok)──▶ [Done]");

  const Theme dark = theme_builtin_dark();
  const std::string md_out = render_element_to_string(
      render_markdown("Inline $\\pi r^2$\n\n```mermaid\nA[Input] --> B[Output]\n```", dark), 80, 8);
  CHECK(md_out.find("π r²") != std::string::npos);
  CHECK(md_out.find("[Input] ──▶ [Output]") != std::string::npos);
}

TEST_CASE("Fullscreen ScrollView prompt navigation and scrollbar rendering") {
  std::vector<TranscriptItem> items = {
      {.role = "user", .text = "first"},
      {.role = "assistant", .text = "reply 1"},
      {.role = "user", .text = "second"},
      {.role = "assistant", .text = "reply 2"},
  };
  const float r1 = step_prompt_scroll_ratio(items, 1.0f, -1);
  CHECK(r1 < 1.0f);
  CHECK(r1 > 0.0f);
  const float r0 = step_prompt_scroll_ratio(items, r1, -1);
  CHECK(r0 == doctest::Approx(0.0f));
  const float r2 = step_prompt_scroll_ratio(items, 0.0f, 1);
  CHECK(r2 > 0.0f);

  const std::string sb = render_element_to_string(render_scrollbar(0.5f, 10, theme_builtin_dark()), 2, 12);
  CHECK(sb.find("┃") != std::string::npos);
  CHECK(sb.find("│") != std::string::npos);
}

TEST_CASE("Session tree filtering and entry labels") {
  TempDir tmp;
  SessionState st = session_create(tmp.path, tmp.path.string(), std::nullopt, false);
  AgentMessage u;
  u.role = "user";
  u.content.push_back({.type = "text", .text = "hello"});
  st = session_append_message(std::move(st), u);
  const std::string uid = st.entries.back().id;

  AgentMessage tr;
  tr.role = "toolResult";
  tr.tool_name = "read";
  tr.content.push_back({.type = "text", .text = "data"});
  st = session_append_message(std::move(st), tr);

  st = session_append_label(std::move(st), uid, "checkpoint-1");
  const auto labels = session_entry_labels(st);
  REQUIRE(labels.contains(uid));
  CHECK(labels.at(uid) == "checkpoint-1");

  CHECK(session_filter_tree_entries(st, "default").size() == 2);
  CHECK(session_filter_tree_entries(st, "no-tools").size() == 1);
  CHECK(session_filter_tree_entries(st, "user-only").size() == 1);
  CHECK(session_filter_tree_entries(st, "labeled-only").size() == 1);
  CHECK(session_filter_tree_entries(st, "all").size() == 3);
}

TEST_CASE("Session sharing destination resolution (auto, gist, radius)") {
  CHECK(session_resolve_share_destination("auto", "") == "gist");
  CHECK(session_resolve_share_destination("auto", "rad-tok") == "radius");
  CHECK(session_resolve_share_destination("gist", "rad-tok") == "gist");
  CHECK(session_resolve_share_destination("radius", "") == "radius");

  TempDir tmp;
  SessionState st = session_create(tmp.path, tmp.path.string(), std::nullopt, false);
  const auto [ok, msg] = session_share(st, "radius", "");
  CHECK_FALSE(ok);
  CHECK(msg.find("Radius sharing requires") != std::string::npos);
}

TEST_CASE("WebSocket URL conversion and CacheWarmer background timer lifecycle") {
  CHECK(http_to_ws_url("https://api.openai.com/v1/responses") == "wss://api.openai.com/v1/responses");
  CHECK(http_to_ws_url("http://localhost:8080/ws") == "ws://localhost:8080/ws");

  TempDir tmp;
  AgentConfig cfg;
  cfg.agent_dir = tmp.path;
  cfg.cwd = tmp.path.string();
  cfg.settings.cache_warming = "idle";
  auto agent = agent_create(std::move(cfg), auth_load(tmp.path), models_load(tmp.path),
                            session_create(tmp.path, tmp.path.string(), std::nullopt, false),
                            mcp_load(tmp.path, tmp.path.string(), false),
                            ext_load(tmp.path, tmp.path.string(), {.trust_project = false}));
  CHECK(agent->warmer_thread.joinable());
}

TEST_CASE("tool_find and @file respect .gitignore and tool_read streams large files") {
  TempDir tmp;
  {
    std::ofstream gi(tmp.path / ".gitignore");
    gi << "*.ignored\nignored_dir\n";
  }
  std::filesystem::create_directories(tmp.path / "ignored_dir");
  {
    std::ofstream f1(tmp.path / "keep.txt", std::ios::binary);
    f1 << "l1\nl2\nl3\nl4\nl5\n";
    std::ofstream f2(tmp.path / "skip.ignored", std::ios::binary);
    f2 << "secret";
    std::ofstream f3(tmp.path / "ignored_dir" / "hidden.txt", std::ios::binary);
    f3 << "secret";
  }

  ToolContext ctx{.cwd = tmp.path.string()};
  const auto fres = tool_find({{"pattern", "*"}}, ctx);
  CHECK_FALSE(fres.is_error);
  const std::string ftxt = tool_result_plain_text(fres);
  CHECK(ftxt.find("keep.txt") != std::string::npos);
  CHECK(ftxt.find("skip.ignored") == std::string::npos);
  CHECK(ftxt.find("hidden.txt") == std::string::npos);

  const auto ws_files = find_workspace_files(tmp.path.string(), "", 20);
  CHECK(std::find(ws_files.begin(), ws_files.end(), "keep.txt") != ws_files.end());
  CHECK(std::find(ws_files.begin(), ws_files.end(), "skip.ignored") == ws_files.end());

  const auto rres = tool_read({{"path", "keep.txt"}, {"offset", 2}, {"limit", 2}}, ctx);
  CHECK_FALSE(rres.is_error);
  const std::string rtxt = tool_result_plain_text(rres);
  CHECK(rtxt.find("l2\nl3") != std::string::npos);
  CHECK(rtxt.find("3 more lines in file") != std::string::npos);
}

TEST_CASE("ACP model parsing from session/new models and configOptions") {
  AcpState st;
  const nlohmann::json session_with_models = {
      {"sessionId", "s1"},
      {"models",
       {
           {"currentModelId", "gemini-helium-high"},
           {"availableModels", nlohmann::json::array({
                                   {{"modelId", "gemini-helium-high"}, {"name", "Gemini Helium (High)"}},
                                   {{"modelId", "gemini-4-hydrogen-medium"}, {"name", "Gemini Hydrogen (Medium)"}},
                               })},
       }},
      {"configOptions", nlohmann::json::array({
                            {{"id", "model"},
                             {"category", "model"},
                             {"currentValue", "gemini-helium"},
                             {"options", nlohmann::json::array({
                                             {{"value", "gemini-helium"}, {"name", "Gemini Helium"}},
                                         })}},
                        })},
  };
  acp_apply_session_models(st, session_with_models);
  REQUIRE(st.available_models.size() == 2);
  CHECK(st.current_model_id == "gemini-helium-high");
  CHECK_FALSE(st.use_config_option_for_model);

  const auto cat_models = acp_catalog_models(st);
  REQUIRE(cat_models.size() == 2);
  CHECK(cat_models[0].provider == "acp");
  CHECK(cat_models[0].api == "acp");
  CHECK(cat_models[0].id == "gemini-helium-high");
  CHECK(cat_models[1].name == "Gemini Hydrogen (Medium)");

  TempDir tmp;
  ModelCatalog cat = models_load(tmp.path);
  cat = models_set_acp_models(std::move(cat), cat_models);
  REQUIRE(cat.models.size() >= 2);
  CHECK(cat.models[0].provider == "acp");
  CHECK(cat.models[0].id == "gemini-helium-high");
  CHECK_FALSE(models_get(cat, "acp", "agy").has_value());
  CHECK(models_get(cat, "acp", "gemini-4-hydrogen-medium").has_value());

  AcpState st2;
  const nlohmann::json session_with_config_only = {
      {"sessionId", "s2"},
      {"configOptions", nlohmann::json::array({
                            {{"id", "model_sel"},
                             {"category", "model"},
                             {"currentValue", "claude-b"},
                             {"options", nlohmann::json::array({
                                             {{"group", "A"},
                                              {"name", "Group A"},
                                              {"options", nlohmann::json::array({
                                                              {{"value", "claude-a"}, {"name", "Claude A"}},
                                                              {{"value", "claude-b"}, {"name", "Claude B"}},
                                                          })}},
                                         })}},
                        })},
  };
  acp_apply_session_models(st2, session_with_config_only);
  REQUIRE(st2.available_models.size() == 2);
  CHECK(st2.current_model_id == "claude-b");
  CHECK(st2.use_config_option_for_model);
  CHECK(st2.model_config_id == "model_sel");

  AcpState st3;
  const nlohmann::json session_with_thought_level = {
      {"sessionId", "s3"},
      {"models",
       {
           {"currentModelId", "model-alpha"},
           {"availableModels", nlohmann::json::array({
                                   {{"modelId", "model-alpha"}, {"name", "Alpha"}},
                               })},
       }},
      {"configOptions", nlohmann::json::array({
                            {{"id", "model"},
                             {"category", "model"},
                             {"currentValue", "wrong-family"},
                             {"options", nlohmann::json::array({
                                             {{"value", "wrong-family"}, {"name", "Wrong"}},
                                         })}},
                            {{"id", "effort_lvl"},
                             {"category", "thought_level"},
                             {"currentValue", "medium"},
                             {"options", nlohmann::json::array({
                                             {{"value", "low"}, {"name", "Low"}},
                                             {{"value", "medium"}, {"name", "Medium"}},
                                             {{"value", "high"}, {"name", "High"}},
                                         })}},
                        })},
  };
  acp_apply_session_models(st3, session_with_thought_level);
  CHECK(st3.current_model_id == "model-alpha");
  CHECK_FALSE(st3.use_config_option_for_model);
  REQUIRE(st3.available_efforts.size() == 3);
  CHECK(st3.effort_config_id == "effort_lvl");
  CHECK(st3.current_effort == "medium");
  CHECK(st3.available_efforts[2].id == "high");
}

TEST_CASE("ACP model selection end-to-end with mock stdio server") {
  TempDir tmp;
  const auto script_path = tmp.path / "mock_acp.py";
  {
    std::ofstream ofs(script_path);
    ofs << R"(#!/usr/bin/env python3
import json, sys
mode = sys.argv[1] if len(sys.argv) > 1 else "models"
cur = "model-alpha"
for line in sys.stdin:
    msg = json.loads(line)
    mid = msg.get("id")
    method = msg.get("method", "")
    params = msg.get("params", {})
    if method == "initialize":
        resp = {"jsonrpc": "2.0", "id": mid, "result": {"protocolVersion": 1}}
    elif method == "session/new":
        if mode == "config":
            resp = {"jsonrpc": "2.0", "id": mid, "result": {
                "sessionId": "mock-sess",
                "configOptions": [{
                    "id": "model", "category": "model", "type": "select", "currentValue": cur,
                    "options": [
                        {"value": "model-alpha", "name": "Alpha"},
                        {"value": "model-beta", "name": "Beta"},
                    ]
                }]
            }}
        else:
            resp = {"jsonrpc": "2.0", "id": mid, "result": {
                "sessionId": "mock-sess",
                "models": {
                    "currentModelId": cur,
                    "availableModels": [
                        {"modelId": "model-alpha", "name": "Alpha"},
                        {"modelId": "model-beta", "name": "Beta"},
                    ]
                }
            }}
    elif method == "session/set_model":
        want = params.get("modelId", "")
        if want in ("model-alpha", "model-beta"):
            cur = want
            # Emit config_option_update with stripped family name to ensure it does not clobber currentModelId.
            notif = {"jsonrpc": "2.0", "method": "session/update", "params": {
                "sessionId": "mock-sess",
                "update": {"sessionUpdate": "config_option_update", "configOptions": [
                    {"id": "model", "category": "model", "currentValue": "family-only",
                     "options": [{"value": "family-only", "name": "Family"}]}
                ]}
            }}
            sys.stdout.write(json.dumps(notif) + "\n")
            sys.stdout.flush()
            resp = {"jsonrpc": "2.0", "id": mid, "result": {}}
        else:
            resp = {"jsonrpc": "2.0", "id": mid, "error": {"code": -32602, "message": "Unknown model ID: " + want}}
    elif method == "session/set_config_option":
        want = params.get("value", "")
        if want in ("model-alpha", "model-beta"):
            cur = want
            resp = {"jsonrpc": "2.0", "id": mid, "result": {"configOptions": [{
                "id": "model", "category": "model", "type": "select", "currentValue": cur,
                "options": [
                    {"value": "model-alpha", "name": "Alpha"},
                    {"value": "model-beta", "name": "Beta"},
                ]
            }]}}
        else:
            resp = {"jsonrpc": "2.0", "id": mid, "error": {"code": -32602, "message": "Invalid model option: " + want}}
    elif method == "session/prompt":
        notif = {"jsonrpc": "2.0", "method": "session/update", "params": {
            "sessionId": "mock-sess",
            "update": {"sessionUpdate": "agent_message_chunk", "content": {"type": "text", "text": "active=" + cur}}
        }}
        sys.stdout.write(json.dumps(notif) + "\n")
        sys.stdout.flush()
        resp = {"jsonrpc": "2.0", "id": mid, "result": {"stopReason": "end_turn"}}
    else:
        resp = {"jsonrpc": "2.0", "id": mid, "result": {}}
    sys.stdout.write(json.dumps(resp) + "\n")
    sys.stdout.flush()
)";
  }

  SUBCASE("models + session/set_model via AgentContext") {
    AgentConfig cfg;
    cfg.agent_dir = tmp.path;
    cfg.cwd = tmp.path.string();
    cfg.use_acp = true;
    cfg.acp_command = "python3";
    cfg.acp_args = {script_path.string(), "models"};
    auto agent = agent_create(std::move(cfg), auth_load(tmp.path), models_load(tmp.path),
                              session_create(tmp.path, tmp.path.string(), std::nullopt, false),
                              mcp_load(tmp.path, tmp.path.string(), false),
                              ext_load(tmp.path, tmp.path.string(), {.trust_project = false}));

    CHECK(agent->model.provider == "acp");
    CHECK(agent->model.id == "model-alpha");
    REQUIRE(models_get(agent->models, "acp", "model-beta").has_value());

    Model bad = agent->model;
    bad.id = "does-not-exist";
    CHECK_FALSE(agent_set_model(*agent, bad));
    CHECK(agent->model.id == "model-alpha");

    const auto beta = *models_get(agent->models, "acp", "model-beta");
    CHECK(agent_set_model(*agent, beta));
    CHECK(agent->model.id == "model-beta");
    CHECK(agent->acp.current_model_id == "model-beta");

    const AgentMessage reply = acp_prompt(agent->acp, "hi", {}, {});
    CHECK(reply.stop_reason == "stop");
    CHECK(reply.model == "model-beta");
    CHECK(message_plain_text(reply) == "active=model-beta");
  }

  SUBCASE("configOptions + session/set_config_option") {
    AcpState st;
    st.config.command = "python3";
    st.config.args = {script_path.string(), "config"};
    st.config.cwd = tmp.path.string();

    REQUIRE(acp_ensure_session(st, tmp.path.string()));
    CHECK(st.use_config_option_for_model);
    CHECK(st.current_model_id == "model-alpha");
    REQUIRE(acp_set_model(st, "model-beta"));
    CHECK(st.current_model_id == "model-beta");

    const AgentMessage reply = acp_prompt(st, "hi", {}, {});
    CHECK(reply.model == "model-beta");
    CHECK(message_plain_text(reply) == "active=model-beta");
    acp_stop(st);
  }
}

TEST_CASE("Context breakdown and /context formatting") {
  TempDir tmp;
  AgentConfig cfg;
  cfg.agent_dir = tmp.path / "agent";
  cfg.cwd = tmp.path.string();
  cfg.enabled_tools = {"read", "bash"};
  cfg.excluded_tools = {"bash"};
  cfg.custom_system_prompt = "Custom system prompt";
  cfg.auto_compaction = true;

  ExtState ext;
  ext.cwd = tmp.path.string();
  ext.context_files = {
      "# " + (tmp.path / "AGENTS.md").string() + "\nAlways write tests.",
  };
  ext.skills = {
      Skill{.name = "active-skill",
            .description = "Does useful stuff",
            .path = "/tmp/a/SKILL.md",
            .disable_model_invocation = false},
      Skill{.name = "hidden-skill",
            .description = "Manual only",
            .path = "/tmp/b/SKILL.md",
            .disable_model_invocation = true},
  };

  SessionState sess = session_create(cfg.agent_dir, cfg.cwd, std::nullopt, false);
  sess = session_append_message(std::move(sess),
                                {.role = "user", .content = {{.type = "text", .text = "Hello world"}}, .timestamp = 1});
  sess = session_append_message(
      std::move(sess),
      {.role = "assistant", .content = {{.type = "text", .text = "Hi there, let me check."}}, .timestamp = 2});
  sess = session_append_message(
      std::move(sess),
      {.role = "toolResult", .content = {{.type = "text", .text = "file contents here"}}, .timestamp = 3});

  auto agent = agent_create(cfg, AuthState{}, ModelCatalog{}, std::move(sess), McpState{}, std::move(ext));
  agent->model.provider = "anthropic";
  agent->model.id = "claude-sonnet-4-5";
  agent->model.context_window = 200000;

  const ContextBreakdown b = agent_context_breakdown(*agent);
  CHECK(b.model_provider == "anthropic");
  CHECK(b.model_id == "claude-sonnet-4-5");
  CHECK(b.context_window == 200000);
  CHECK(b.system_prompt_tokens > 0);
  CHECK(b.context_files.size() == 1);
  CHECK(b.context_files_tokens > 0);
  CHECK(b.active_skills_count == 1);
  CHECK(b.total_skills_count == 2);
  CHECK(b.skills_tokens > 0);
  CHECK(b.builtin_tools.size() == 1);
  CHECK(b.builtin_tools[0].first == "read");
  CHECK(b.tools_tokens > 0);
  CHECK(b.total_messages == 3);
  CHECK(b.user_messages == 1);
  CHECK(b.assistant_messages == 1);
  CHECK(b.tool_result_messages == 1);
  CHECK(b.messages_tokens > 0);
  CHECK(b.total_tokens() ==
        b.system_prompt_tokens + b.context_files_tokens + b.skills_tokens + b.tools_tokens + b.messages_tokens);

  const std::string report = format_context_breakdown(b, cfg.cwd);
  CHECK(report.find("Context Usage") != std::string::npos);
  CHECK(report.find("anthropic/claude-sonnet-4-5") != std::string::npos);
  CHECK(report.find("Auto-compaction: on") != std::string::npos);
  CHECK(report.find("AGENTS.md") != std::string::npos);
  CHECK(report.find("1 active / 2 loaded") != std::string::npos);
  CHECK(report.find("1 built-in, 0 MCP") != std::string::npos);
  CHECK(report.find("3 messages") != std::string::npos);
  CHECK(report.find("Free space:") != std::string::npos);

  const std::string visual = render_element_to_string(render_context_usage(b, theme_builtin_dark()), 120, 14);
  CHECK(visual.find("Context Usage") != std::string::npos);
  CHECK(visual.find("◉") != std::string::npos);
  CHECK(visual.find("□") != std::string::npos);
  CHECK(visual.find("Token usage by category") != std::string::npos);
  CHECK(visual.find("User messages:") != std::string::npos);
  CHECK(visual.find("Agent responses:") != std::string::npos);
  CHECK(visual.find("Tool calls:") != std::string::npos);
  CHECK(visual.find("System prompt:") != std::string::npos);
  CHECK(visual.find("System tools:") != std::string::npos);
  CHECK(visual.find("Context files:") != std::string::npos);
  CHECK(visual.find("Skills:") != std::string::npos);
  CHECK(visual.find("MCP tools:") != std::string::npos);
  CHECK(visual.find("Free space:") != std::string::npos);
}

TEST_CASE("Context tokens: calculate_context_tokens, estimate_context_tokens, and post-compaction invalidation") {
  Usage u1{.input = 1000, .output = 200, .cache_read = 500, .cache_write = 100};
  CHECK(calculate_context_tokens(u1) == 1800);
  Usage u2{.input = 1000, .output = 200, .cache_read = 500, .total_tokens = 1200};
  CHECK(calculate_context_tokens(u2) == 1200);

  constexpr Usage U_SAT{.input = std::numeric_limits<std::int64_t>::max(), .output = 10};
  static_assert(usage_sum_tokens(U_SAT) == std::numeric_limits<std::int64_t>::max());
  CHECK(calculate_context_tokens(U_SAT) == std::numeric_limits<std::int64_t>::max());

  AgentMessage user1;
  user1.role = "user";
  user1.content.push_back({.type = "text", .text = "hello"});

  AgentMessage asst_ok;
  asst_ok.role = "assistant";
  asst_ok.stop_reason = "stop";
  asst_ok.usage = Usage{.input = 2000, .output = 100, .cache_read = 3000};
  asst_ok.content.push_back({.type = "text", .text = "world"});

  AgentMessage asst_err;
  asst_err.role = "assistant";
  asst_err.stop_reason = "error";
  asst_err.usage = Usage{.input = 99999};

  AgentMessage trailing_user;
  trailing_user.role = "user";
  trailing_user.content.push_back({.type = "text", .text = std::string(40, 'a')});

  CHECK(estimate_context_tokens({user1, asst_ok, asst_err, trailing_user}) ==
        5100 + estimate_message_tokens(asst_err) + estimate_message_tokens(trailing_user));

  // Post-compaction invalidation: kept pre-compaction assistant usage must not be trusted.
  TempDir tmp;
  SessionState sess = session_create(tmp.path / "agent", tmp.path.string(), std::nullopt, false);
  sess = session_append_message(std::move(sess), user1);
  sess = session_append_message(std::move(sess), asst_ok);
  CHECK(estimate_session_context_tokens(sess) == 5100);

  const std::string kept_id = sess.leaf_id.value_or("");
  sess = session_append_compaction(std::move(sess), "summary", kept_id, 5100);
  const std::int64_t post_compact_est = estimate_session_context_tokens(sess);
  CHECK(post_compact_est < 5100);

  AgentMessage post_asst;
  post_asst.role = "assistant";
  post_asst.stop_reason = "stop";
  post_asst.usage = Usage{.input = 800, .output = 50};
  sess = session_append_message(std::move(sess), post_asst);
  CHECK(estimate_session_context_tokens(sess) == 850);
}

TEST_CASE("Real-time LLM context usage updates during streaming") {
  const std::string custom_api = "test-realtime-ctx-api";
  std::atomic<bool> hold_stream{true};
  std::atomic<bool> stream_entered{false};

  providers_register_custom(custom_api, [&](const CompletionRequest& req, const StreamCallbacks& cb) {
    if (cb.on_start) cb.on_start();
    if (cb.on_usage) {
      cb.on_usage(Usage{.input = 1000, .output = 0, .cache_read = 500, .cache_write = 0});
    }
    if (cb.on_text_start) cb.on_text_start(0);
    if (cb.on_text_delta) cb.on_text_delta(0, std::string(40, 'x'));
    stream_entered.store(true);
    while (hold_stream.load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    AgentMessage out;
    out.role = "assistant";
    out.api = req.model.api;
    out.provider = req.model.provider;
    out.model = req.model.id;
    out.stop_reason = "stop";
    out.content.push_back({.type = "text", .text = std::string(40, 'x')});
    out.usage = Usage{.input = 1000, .output = 25, .cache_read = 500, .total_tokens = 1525};
    if (cb.on_text_end) cb.on_text_end(0, std::string(40, 'x'));
    if (cb.on_usage) cb.on_usage(out.usage);
    return out;
  });

  TempDir tmp;
  AgentConfig cfg;
  cfg.agent_dir = tmp.path / "agent";
  cfg.cwd = tmp.path.string();
  cfg.auto_compaction = false;

  AuthState auth = auth_set_runtime_key(AuthState{}, "testprov", "test-key");

  auto agent = agent_create(cfg, auth, ModelCatalog{}, session_create(cfg.agent_dir, cfg.cwd, std::nullopt, false),
                            McpState{}, ExtState{});
  agent->model =
      Model{.id = "test-model", .name = "Test", .api = custom_api, .provider = "testprov", .context_window = 10000};

  int usage_events = 0;
  agent_add_listener(*agent, [&](const nlohmann::json& ev) {
    if (ev.value("type", "") == "message_update" && ev.contains("assistantMessageEvent") &&
        ev["assistantMessageEvent"].value("type", "") == "usage_update") {
      ++usage_events;
    }
  });

  std::thread t([&]() { agent_prompt(*agent, "hello"); });
  while (!stream_entered.load()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }

  const ContextUsageSnapshot mid = agent_context_usage(*agent);
  CHECK(mid.tokens == 1510); // 1000 input + 500 cache_read + 40/4 streaming output chars
  CHECK(mid.context_window == 10000);
  CHECK(mid.percent == doctest::Approx(15.1));
  CHECK(mid.session_tokens.input == 1000);
  CHECK(mid.session_tokens.output == 10);
  CHECK(mid.session_tokens.cache_read == 500);
  CHECK(mid.latest_cache_hit_rate == doctest::Approx(33.3333).epsilon(0.01));
  CHECK(usage_events >= 1);

  hold_stream.store(false);
  t.join();
  providers_unregister_custom(custom_api);

  const ContextUsageSnapshot done = agent_context_usage(*agent);
  CHECK(done.tokens == 1525);
  CHECK(done.percent == doctest::Approx(15.25));
  CHECK(done.session_tokens.output == 25);
}

TEST_CASE("OpenAI SSE usage emits on_usage callback") {
  OpenAIStreamState st;
  StreamCallbacks cb;
  Usage captured;
  int calls = 0;
  cb.on_usage = [&](const Usage& u) {
    captured = u;
    ++calls;
  };
  process_openai_completions_sse_data(
      R"({"choices":[],"usage":{"prompt_tokens":120,"completion_tokens":30,"total_tokens":150}})", st, cb);
  CHECK(calls == 1);
  CHECK(captured.input == 120);
  CHECK(captured.output == 30);
  CHECK(captured.total_tokens == 150);
}

TEST_CASE("Per-project prompt history: persistence, project isolation, deduplication, and cap") {
  TempDir tmp;
  const auto agent_dir = tmp.path / "agent";
  const std::string proj_a = (tmp.path / "proj-a").string();
  const std::string proj_b = (tmp.path / "proj-b").string();

  const auto path_a = prompt_history_path(agent_dir, proj_a);
  const auto path_b = prompt_history_path(agent_dir, proj_b);
  CHECK(path_a != path_b);
  CHECK(prompt_history_load(path_a).empty());

  prompt_history_append(path_a, "first prompt");
  prompt_history_append(path_a, "first prompt"); // consecutive duplicate ignored on load
  prompt_history_append(path_a, "line one\nline two");
  prompt_history_append(path_a, "third prompt");
  prompt_history_append(path_b, "other project prompt");

  const auto loaded_a = prompt_history_load(path_a);
  REQUIRE(loaded_a.size() == 3);
  CHECK(loaded_a[0] == "first prompt");
  CHECK(loaded_a[1] == "line one\nline two");
  CHECK(loaded_a[2] == "third prompt");

  const auto loaded_b = prompt_history_load(path_b);
  REQUIRE(loaded_b.size() == 1);
  CHECK(loaded_b[0] == "other project prompt");

  const auto capped = prompt_history_load(path_a, 2);
  REQUIRE(capped.size() == 2);
  CHECK(capped[0] == "line one\nline two");
  CHECK(capped[1] == "third prompt");
}

TEST_CASE("ask_question tool and TUI panel rendering") {
  ToolContext no_ui_ctx;
  const ToolResult no_ui = tool_ask_question({{"question", "Continue?"}}, no_ui_ctx);
  CHECK(no_ui.is_error);

  ToolContext ui_ctx;
  ui_ctx.on_ask_question = [](const nlohmann::json& req) -> nlohmann::json {
    REQUIRE(req.contains("questions"));
    REQUIRE(req["questions"].size() == 2);
    return {
        {"cancelled", false},
        {"answers", nlohmann::json::array({
                        {{"question", "Framework?"}, {"answer", "FTXUI"}},
                        {{"question", "Features?"}, {"answers", nlohmann::json::array({"Diff", "History"})}},
                    })},
    };
  };

  const ToolResult ok = tool_ask_question(
      {{"questions", nlohmann::json::array({
                         {{"question", "Framework?"}, {"options", nlohmann::json::array({"FTXUI", "ncurses"})}},
                         {{"question", "Features?"},
                          {"options", nlohmann::json::array({"Diff", "History"})},
                          {"is_multi_select", true}},
                     })}},
      ui_ctx);
  CHECK_FALSE(ok.is_error);
  REQUIRE(!ok.content.empty());
  CHECK(ok.content[0].text.find("Q: Framework?") != std::string::npos);
  CHECK(ok.content[0].text.find("A: FTXUI") != std::string::npos);
  CHECK(ok.content[0].text.find("A: Diff, History") != std::string::npos);

  ToolContext cancel_ctx;
  cancel_ctx.on_ask_question = [](const nlohmann::json&) -> nlohmann::json {
    return {{"cancelled", true}, {"answers", nlohmann::json::array()}};
  };
  const ToolResult cancelled = tool_ask_question({{"question", "Proceed?"}}, cancel_ctx);
  CHECK(cancelled.is_error);

  AskQuestionView av;
  av.question = "Pick options";
  av.options = {"Alpha", "Beta"};
  av.descriptions = {"First choice", "Second choice"};
  av.checked = {true, false};
  av.multi_select = true;
  av.index = 0;
  av.total = 2;
  const std::string rendered =
      render_element_to_string(render_ask_question_panel(av, ftxui::text("custom"), theme_builtin_dark()), 80, 14);
  CHECK(rendered.find("Question 1/2") != std::string::npos);
  CHECK(rendered.find("Pick options") != std::string::npos);
  CHECK(rendered.find("[x] Alpha") != std::string::npos);
  CHECK(rendered.find("First choice") != std::string::npos);
  CHECK(rendered.find("[ ] Beta") != std::string::npos);
  CHECK(rendered.find("3. Type something.") != std::string::npos);
  CHECK(rendered.find("↑↓ navigate • Space to toggle • Enter to submit • Esc to cancel") != std::string::npos);
}

TEST_CASE("ACP provider bridges native epsilon tools over local HTTP MCP") {
  TempDir tmp;
  const auto script_path = tmp.path / "mock_acp_mcp.py";
  {
    std::ofstream ofs(script_path);
    ofs << R"PY(
import json, sys, urllib.request

mcp_url = None
mcp_headers = {}

def send(obj):
    sys.stdout.write(json.dumps(obj) + "\n")
    sys.stdout.flush()

def mcp_call(method, params):
    body = json.dumps({"jsonrpc": "2.0", "id": 1, "method": method, "params": params}).encode("utf-8")
    req = urllib.request.Request(mcp_url, data=body, method="POST")
    req.add_header("Content-Type", "application/json")
    for k, v in mcp_headers.items():
        req.add_header(k, v)
    with urllib.request.urlopen(req, timeout=10) as resp:
        return json.loads(resp.read().decode("utf-8"))

for raw in sys.stdin:
    raw = raw.strip()
    if not raw:
        continue
    msg = json.loads(raw)
    mid = msg.get("id")
    method = msg.get("method", "")
    params = msg.get("params") or {}
    if method == "initialize":
        send({"jsonrpc": "2.0", "id": mid, "result": {"protocolVersion": 1}})
    elif method == "session/new":
        append_txt = (((params.get("_meta") or {}).get("antigravity") or {}).get("systemPrompt") or {}).get("append", "")
        assert "ask_question" in append_txt and "epsilon" in append_txt, f"missing systemPrompt.append: {append_txt}"
        for srv in params.get("mcpServers", []):
            if srv.get("name") == "epsilon":
                mcp_url = srv.get("url")
                for h in srv.get("headers", []):
                    mcp_headers[h["name"]] = h["value"]
        send({
            "jsonrpc": "2.0",
            "id": mid,
            "result": {
                "sessionId": "sess-mcp-1",
                "models": {
                    "currentModelId": "model-alpha",
                    "availableModels": [{"modelId": "model-alpha", "name": "Alpha"}],
                },
            },
        })
    elif method == "session/prompt":
        listed = mcp_call("tools/list", {})
        tool_names = [t["name"] for t in listed.get("result", {}).get("tools", [])]
        assert "ask_question" in tool_names, f"missing ask_question in {tool_names}"
        call_res = mcp_call("tools/call", {
            "name": "ask_question",
            "arguments": {"question": "Pick a color", "options": ["Red", "Blue"]},
        })
        text_out = call_res["result"]["content"][0]["text"]
        chosen = "Blue" if "Blue" in text_out else "Unknown"
        send({
            "jsonrpc": "2.0",
            "method": "session/update",
            "params": {
                "sessionId": "sess-mcp-1",
                "update": {
                    "sessionUpdate": "agent_message_chunk",
                    "content": {"type": "text", "text": f"Chosen: {chosen}"},
                },
            },
        })
        send({"jsonrpc": "2.0", "id": mid, "result": {"stopReason": "end_turn"}})
)PY";
  }

  AgentConfig cfg;
  cfg.cwd = tmp.path.string();
  cfg.agent_dir = tmp.path;
  cfg.use_acp = true;
  cfg.acp_command = "python3";
  cfg.acp_args = {script_path.string()};

  auto agent = agent_create(std::move(cfg), auth_load(tmp.path), models_load(tmp.path),
                            session_create(tmp.path, tmp.path.string(), std::nullopt, false),
                            mcp_load(tmp.path, tmp.path.string(), false),
                            ext_load(tmp.path, tmp.path.string(), {.trust_project = false}));
  REQUIRE(agent != nullptr);

  bool asked = false;
  agent->on_ask_question = [&](const nlohmann::json& req) -> nlohmann::json {
    asked = true;
    REQUIRE(req.contains("questions"));
    REQUIRE(req["questions"].size() == 1);
    CHECK(req["questions"][0].value("question", "") == "Pick a color");
    return {
        {"cancelled", false},
        {"answers", nlohmann::json::array({{{"question", "Pick a color"}, {"answer", "Blue"}}})},
    };
  };

  agent_prompt(*agent, "Ask me a color");
  CHECK(asked);
  const auto msgs = session_build_context(agent->session).messages;
  REQUIRE(!msgs.empty());
  const std::string reply_txt = message_plain_text(msgs.back());
  CHECK(reply_txt.find("Chosen: Blue") != std::string::npos);

  acp_stop(agent->acp);
}

TEST_CASE("Claude Code ACP CLI flags and protocol negotiation") {
  TempDir tmp;
  const auto o0 = parse_cli_args({"--agy-acp"}, tmp.path);
  CHECK_FALSE(o0.error.has_value());
  CHECK(o0.use_acp);
  CHECK_FALSE(o0.use_claude_acp);

  const auto o_old = parse_cli_args({"--acp"}, tmp.path);
  CHECK(o_old.error.has_value());

  const auto o1 = parse_cli_args({"--claude-acp", "hello"}, tmp.path);
  CHECK_FALSE(o1.error.has_value());
  CHECK(o1.use_acp);
  CHECK(o1.use_claude_acp);

  const auto o3 = parse_cli_args({"--codex-acp", "hello"}, tmp.path);
  CHECK_FALSE(o3.error.has_value());
  CHECK(o3.use_acp);
  CHECK(o3.use_codex_acp);
  CHECK_FALSE(o3.use_claude_acp);

  const auto o2 = parse_cli_args({"--acp-command", "/tmp/claude-agent-acp"}, tmp.path);
  CHECK_FALSE(o2.error.has_value());
  CHECK(o2.use_acp);
  REQUIRE(o2.acp_command.has_value());
  CHECK(*o2.acp_command == "/tmp/claude-agent-acp");

  const auto script_path = tmp.path / "mock_claude_acp.py";
  {
    std::ofstream ofs(script_path);
    ofs << R"PY(
import json, sys, urllib.request

mcp_url = None
mcp_headers = {}

def send(obj):
    sys.stdout.write(json.dumps(obj) + "\n")
    sys.stdout.flush()

def mcp_call(method, params):
    body = json.dumps({"jsonrpc": "2.0", "id": 1, "method": method, "params": params}).encode("utf-8")
    req = urllib.request.Request(mcp_url, data=body, method="POST")
    req.add_header("Content-Type", "application/json")
    for k, v in mcp_headers.items():
        req.add_header(k, v)
    with urllib.request.urlopen(req, timeout=10) as resp:
        return json.loads(resp.read().decode("utf-8"))

for raw in sys.stdin:
    raw = raw.strip()
    if not raw:
        continue
    msg = json.loads(raw)
    mid = msg.get("id")
    method = msg.get("method", "")
    params = msg.get("params") or {}
    if method == "initialize":
        send({
            "jsonrpc": "2.0",
            "id": mid,
            "result": {
                "protocolVersion": 1,
                "agentInfo": {"name": "claude-agent-acp", "version": "0.118.1"},
                "agentCapabilities": {
                    "sessionCapabilities": {"systemPrompt": {"mode": {"override": {}}}}
                },
            },
        })
    elif method == "session/new":
        sp = params.get("systemPrompt") or {}
        assert sp.get("mode") == "append", f"expected standard systemPrompt append, got {params}"
        assert "mcp__epsilon__ask_question" in sp["content"][0]["text"]
        assert "_meta" not in params
        for srv in params.get("mcpServers", []):
            if srv.get("name") == "epsilon":
                mcp_url = srv.get("url")
                for h in srv.get("headers", []):
                    mcp_headers[h["name"]] = h["value"]
        send({
            "jsonrpc": "2.0",
            "id": mid,
            "result": {
                "sessionId": "claude-sess-1",
                "models": {
                    "currentModelId": "claude-sonnet-4-5",
                    "availableModels": [{"modelId": "claude-sonnet-4-5", "name": "Claude Sonnet 4.5"}],
                },
            },
        })
    elif method == "session/prompt":
        assert "_meta" not in params
        send({
            "jsonrpc": "2.0",
            "method": "session/update",
            "params": {
                "sessionId": "claude-sess-1",
                "update": {
                    "sessionUpdate": "tool_call",
                    "toolCallId": "wrap-1",
                    "name": "mcp__epsilon__ask_question",
                    "title": "mcp__epsilon__ask_question",
                },
            },
        })
        call_res = mcp_call("tools/call", {
            "name": "ask_question",
            "arguments": {"question": "Use Claude ACP?", "options": ["Yes", "No"]},
        })
        text_out = call_res["result"]["content"][0]["text"]
        send({
            "jsonrpc": "2.0",
            "method": "session/update",
            "params": {
                "sessionId": "claude-sess-1",
                "update": {
                    "sessionUpdate": "agent_message_chunk",
                    "content": {"type": "text", "text": f"Done: {text_out}"},
                },
            },
        })
        send({"jsonrpc": "2.0", "id": mid, "result": {"stopReason": "end_turn"}})
)PY";
  }

  AgentConfig cfg;
  cfg.cwd = tmp.path.string();
  cfg.agent_dir = tmp.path;
  cfg.use_acp = true;
  cfg.acp_command = "python3";
  cfg.acp_args = {script_path.string()};

  auto agent = agent_create(std::move(cfg), auth_load(tmp.path), models_load(tmp.path),
                            session_create(tmp.path, tmp.path.string(), std::nullopt, false),
                            mcp_load(tmp.path, tmp.path.string(), false),
                            ext_load(tmp.path, tmp.path.string(), {.trust_project = false}));
  REQUIRE(agent != nullptr);
  CHECK(agent->acp.is_claude_acp);
  CHECK(agent->acp.supports_std_system_prompt);

  std::vector<std::string> started_tools;
  agent_add_listener(*agent, [&](const nlohmann::json& ev) {
    if (ev.value("type", "") == "tool_execution_start") {
      started_tools.push_back(ev.value("toolName", ""));
    }
  });

  agent->on_ask_question = [](const nlohmann::json&) -> nlohmann::json {
    return {
        {"cancelled", false},
        {"answers", nlohmann::json::array({{{"question", "Use Claude ACP?"}, {"answer", "Yes"}}})},
    };
  };

  agent_prompt(*agent, "Ask via Claude ACP");
  REQUIRE(started_tools.size() == 1);
  CHECK(started_tools[0] == "ask_question");

  const auto msgs = session_build_context(agent->session).messages;
  REQUIRE(!msgs.empty());
  CHECK(message_plain_text(msgs.back()).find("Done: Q: Use Claude ACP?") != std::string::npos);

  acp_stop(agent->acp);
}

TEST_CASE("Codex ACP protocol negotiation and tool bridge") {
  TempDir tmp;
  const auto script_path = tmp.path / "mock_codex_acp.py";
  {
    std::ofstream ofs(script_path);
    ofs << R"PY(
import json, sys, urllib.request

mcp_url = None
mcp_headers = {}

def send(obj):
    sys.stdout.write(json.dumps(obj) + "\n")
    sys.stdout.flush()

def mcp_call(method, params):
    body = json.dumps({"jsonrpc": "2.0", "id": 1, "method": method, "params": params}).encode("utf-8")
    req = urllib.request.Request(mcp_url, data=body, method="POST")
    req.add_header("Content-Type", "application/json")
    for k, v in mcp_headers.items():
        req.add_header(k, v)
    with urllib.request.urlopen(req, timeout=10) as resp:
        return json.loads(resp.read().decode("utf-8"))

for raw in sys.stdin:
    raw = raw.strip()
    if not raw:
        continue
    msg = json.loads(raw)
    mid = msg.get("id")
    method = msg.get("method", "")
    params = msg.get("params") or {}
    if method == "initialize":
        send({
            "jsonrpc": "2.0",
            "id": mid,
            "result": {
                "protocolVersion": 1,
                "agentInfo": {"name": "codex-acp", "version": "2.16.1"},
                "agentCapabilities": {
                    "sessionCapabilities": {"systemPrompt": {"mode": {"append": {}}}}
                },
            },
        })
    elif method == "session/new":
        sp = params.get("systemPrompt") or {}
        assert sp.get("mode") == "append", f"expected standard systemPrompt append, got {params}"
        assert "ask_question" in sp["content"][0]["text"]
        assert "_meta" not in params
        for srv in params.get("mcpServers", []):
            if srv.get("name") == "epsilon":
                mcp_url = srv.get("url")
                for h in srv.get("headers", []):
                    mcp_headers[h["name"]] = h["value"]
        send({
            "jsonrpc": "2.0",
            "id": mid,
            "result": {
                "sessionId": "codex-sess-1",
                "models": {
                    "currentModelId": "gpt-5.3-codex",
                    "availableModels": [{"modelId": "gpt-5.3-codex", "name": "GPT-5.3 Codex"}],
                },
            },
        })
    elif method == "session/prompt":
        assert "_meta" not in params
        send({
            "jsonrpc": "2.0",
            "method": "session/update",
            "params": {
                "sessionId": "codex-sess-1",
                "update": {
                    "sessionUpdate": "tool_call",
                    "toolCallId": "codex-wrap-1",
                    "name": "epsilon/ask_question",
                    "title": "epsilon/ask_question",
                    "rawInput": {"server": "epsilon"},
                },
            },
        })
        call_res = mcp_call("tools/call", {
            "name": "ask_question",
            "arguments": {"question": "Use Codex ACP?", "options": ["Yes", "No"]},
        })
        text_out = call_res["result"]["content"][0]["text"]
        send({
            "jsonrpc": "2.0",
            "method": "session/update",
            "params": {
                "sessionId": "codex-sess-1",
                "update": {
                    "sessionUpdate": "agent_message_chunk",
                    "content": {"type": "text", "text": f"Codex done: {text_out}"},
                },
            },
        })
        send({"jsonrpc": "2.0", "id": mid, "result": {"stopReason": "end_turn"}})
)PY";
  }

  AgentConfig cfg;
  cfg.cwd = tmp.path.string();
  cfg.agent_dir = tmp.path;
  cfg.use_acp = true;
  cfg.acp_command = "python3";
  cfg.acp_args = {script_path.string()};

  auto agent = agent_create(std::move(cfg), auth_load(tmp.path), models_load(tmp.path),
                            session_create(tmp.path, tmp.path.string(), std::nullopt, false),
                            mcp_load(tmp.path, tmp.path.string(), false),
                            ext_load(tmp.path, tmp.path.string(), {.trust_project = false}));
  REQUIRE(agent != nullptr);
  CHECK(agent->acp.is_codex_acp);
  CHECK_FALSE(agent->acp.is_claude_acp);
  CHECK(agent->acp.supports_std_system_prompt);

  std::vector<std::string> started_tools;
  agent_add_listener(*agent, [&](const nlohmann::json& ev) {
    if (ev.value("type", "") == "tool_execution_start") {
      started_tools.push_back(ev.value("toolName", ""));
    }
  });

  agent->on_ask_question = [](const nlohmann::json&) -> nlohmann::json {
    return {
        {"cancelled", false},
        {"answers", nlohmann::json::array({{{"question", "Use Codex ACP?"}, {"answer", "Yes"}}})},
    };
  };

  agent_prompt(*agent, "Ask via Codex ACP");
  REQUIRE(started_tools.size() == 1);
  CHECK(started_tools[0] == "ask_question");

  const auto msgs = session_build_context(agent->session).messages;
  REQUIRE(!msgs.empty());
  CHECK(message_plain_text(msgs.back()).find("Codex done: Q: Use Codex ACP?") != std::string::npos);

  acp_stop(agent->acp);
}

TEST_CASE("ACP compaction: auto-compaction and manual compaction") {
  TempDir tmp;
  const auto script_path = tmp.path / "mock_acp_compact.py";
  const auto log_path = tmp.path / "acp_calls.jsonl";
  {
    std::ofstream ofs(script_path);
    ofs << R"PY(import json, sys

log_path = sys.argv[1]
session_counter = 0

def write_msg(obj):
    sys.stdout.write(json.dumps(obj) + "\n")
    sys.stdout.flush()

def log_event(obj):
    with open(log_path, "a", encoding="utf-8") as f:
        f.write(json.dumps(obj) + "\n")

for line in sys.stdin:
    line = line.strip()
    if not line:
        continue
    msg = json.loads(line)
    mid = msg.get("id")
    method = msg.get("method", "")
    params = msg.get("params", {})
    if method == "initialize":
        write_msg({"jsonrpc": "2.0", "id": mid, "result": {"protocolVersion": 1, "agentInfo": {"name": "mock-acp", "version": "1.0"}}})
    elif method == "session/new":
        session_counter += 1
        sid = f"sess-{session_counter}"
        log_event({"method": "session/new", "sessionId": sid})
        write_msg({"jsonrpc": "2.0", "id": mid, "result": {"sessionId": sid}})
    elif method == "session/prompt":
        sid = params.get("sessionId", "")
        blocks = params.get("prompt", [])
        text = "\n".join(b.get("text", "") for b in blocks if b.get("type") == "text")
        log_event({"method": "session/prompt", "sessionId": sid, "text": text})
        if "Summarize the following coding session conversation" in text:
            reply = "## Goal\nCompacted ACP goal\n## Progress\n### Done\nStep 1"
        else:
            reply = f"ack {sid}"
        write_msg({
            "jsonrpc": "2.0",
            "method": "session/update",
            "params": {"sessionId": sid, "update": {"sessionUpdate": "agent_message_chunk", "content": {"type": "text", "text": reply}}},
        })
        write_msg({"jsonrpc": "2.0", "id": mid, "result": {"stopReason": "end_turn"}})
)PY";
  }

  auto make_acp_agent = [&]() {
    AgentConfig cfg;
    cfg.agent_dir = tmp.path / "agent";
    cfg.cwd = tmp.path.string();
    cfg.use_acp = true;
    cfg.auto_compaction = true;
    cfg.acp_command = "python3";
    cfg.acp_args = {script_path.string(), log_path.string()};
    auto agent = agent_create(std::move(cfg), auth_load(tmp.path / "agent"), models_load(tmp.path / "agent"),
                              session_create(tmp.path / "agent", tmp.path.string(), std::nullopt, false),
                              mcp_load(tmp.path / "agent", tmp.path.string(), false),
                              ext_load(tmp.path / "agent", tmp.path.string(), {.trust_project = false}));
    agent->model.context_window = 20000;
    return agent;
  };

  auto seed_large_history = [](AgentContext& agent) {
    for (int i = 0; i < 6; ++i) {
      AgentMessage um;
      um.role = "user";
      um.content.push_back({.type = "text", .text = std::string(2000, 'u')});
      agent.session = session_append_message(std::move(agent.session), um);
      AgentMessage am;
      am.role = "assistant";
      am.api = "acp";
      am.provider = "acp";
      am.model = "agy";
      am.stop_reason = "stop";
      am.content.push_back({.type = "text", .text = std::string(2000, 'a')});
      agent.session = session_append_message(std::move(agent.session), am);
    }
  };

  SUBCASE("auto-compaction triggers on threshold and hands off summary to fresh ACP session") {
    auto agent = make_acp_agent();
    seed_large_history(*agent);

    bool saw_start = false;
    bool saw_end = false;
    std::string end_summary;
    std::string end_error;
    agent_add_listener(*agent, [&](const nlohmann::json& ev) {
      if (ev.value("type", "") == "compaction_start" && ev.value("reason", "") == "threshold") {
        saw_start = true;
      } else if (ev.value("type", "") == "compaction_end" && ev.value("reason", "") == "threshold") {
        saw_end = true;
        if (ev.contains("result")) end_summary = ev["result"].value("summary", "");
        end_error = ev.value("errorMessage", "");
      }
    });

    agent_prompt(*agent, "continue work");
    CHECK(saw_start);
    CHECK(saw_end);
    CHECK(end_error.empty());
    CHECK(end_summary.find("Compacted ACP goal") != std::string::npos);

    bool has_compaction_entry = false;
    for (const auto& e : agent->session.entries) {
      if (e.type == "compaction") has_compaction_entry = true;
    }
    CHECK(has_compaction_entry);

    std::vector<nlohmann::json> events;
    {
      std::ifstream ifs(log_path);
      std::string line;
      while (std::getline(ifs, line)) {
        if (!line.empty()) events.push_back(nlohmann::json::parse(line));
      }
    }
    std::vector<nlohmann::json> prompts;
    for (const auto& ev : events) {
      if (ev.value("method", "") == "session/prompt") prompts.push_back(ev);
    }
    REQUIRE(prompts.size() == 2);
    CHECK(prompts[0].value("sessionId", "") != prompts[1].value("sessionId", ""));
    CHECK(prompts[0].value("text", "").find("Summarize the following coding session conversation") !=
          std::string::npos);
    const std::string followup_text = prompts[1].value("text", "");
    CHECK(followup_text.find("<epsilon_conversation_context>") != std::string::npos);
    CHECK(followup_text.find("[Summary]: ## Goal\nCompacted ACP goal") != std::string::npos);
    CHECK(followup_text.find("continue work") != std::string::npos);

    acp_stop(agent->acp);
  }

  SUBCASE("manual compaction via agent_compact works in ACP mode") {
    auto agent = make_acp_agent();
    seed_large_history(*agent);

    const CompactionResult res = agent_compact(*agent, "focus on tests");
    CHECK(res.error.empty());
    CHECK(res.success);
    CHECK(res.summary.find("Compacted ACP goal") != std::string::npos);
    CHECK(agent->acp.session_id.empty());
    CHECK(agent->acp.synced_user_turns == 0);

    acp_stop(agent->acp);
  }
}

TEST_CASE("Subagents: discovery, async delegation, truncation, artifacts, and session sharing") {
  TempDir tmp;
  const auto agent_dir = tmp.path / "agent";
  const auto proj_dir = tmp.path / "proj";
  std::filesystem::create_directories(agent_dir / "agents");
  std::filesystem::create_directories(proj_dir / ".epsilon" / "agents");

  {
    std::ofstream ofs(agent_dir / "agents" / "custom.md");
    ofs << "---\nname: custom\ndescription: Custom user agent\ntools: read, grep\naliases: helper\n---\nYou are custom.\n";
  }
  {
    std::ofstream ofs(proj_dir / ".epsilon" / "agents" / "scout.md");
    ofs << "---\nname: scout\ndescription: Project overridden scout\ntools: read\n---\nProject scout prompt.\n";
  }

  const auto untrusted = subagent_discover_agents(agent_dir, proj_dir.string(), false);
  const auto scout_u = subagent_find_agent(untrusted, "scout");
  REQUIRE(scout_u.has_value());
  CHECK(scout_u->scope == "builtin");
  CHECK(subagent_find_agent(untrusted, "helper").has_value());

  const auto trusted = subagent_discover_agents(agent_dir, proj_dir.string(), true);
  const auto scout_t = subagent_find_agent(trusted, "scout");
  REQUIRE(scout_t.has_value());
  CHECK(scout_t->scope == "project");
  CHECK(scout_t->description == "Project overridden scout");

  const std::string custom_api = "test-subagent-api";
  providers_register_custom(custom_api, [&](const CompletionRequest& req, const StreamCallbacks& cb) {
    if (cb.on_start) cb.on_start();
    // Ensure child does not receive nested subagent tools (recursion guard).
    bool has_subagent_tool = false;
    for (const auto& t : req.tools) {
      if (t.name == "subagent") has_subagent_tool = true;
    }
    CHECK_FALSE(has_subagent_tool);

    std::ostringstream oss;
    if (req.messages.size() > 1) {
      oss << "saw_fork=" << message_plain_text(req.messages.front()) << "\n";
    }
    for (int i = 1; i <= 30; ++i) {
      oss << "line " << i << ": " << message_plain_text(req.messages.back()) << "\n";
    }
    const std::string out_txt = oss.str();
    if (cb.on_text_start) cb.on_text_start(0);
    if (cb.on_text_delta) cb.on_text_delta(0, out_txt);
    if (cb.on_text_end) cb.on_text_end(0, out_txt);

    AgentMessage out;
    out.role = "assistant";
    out.api = req.model.api;
    out.provider = req.model.provider;
    out.model = req.model.id;
    out.stop_reason = "stop";
    out.content.push_back({.type = "text", .text = out_txt});
    out.timestamp = now_ms();
    return out;
  });

  ModelCatalog cat = models_load(agent_dir);
  Model m{"sub-test", "Sub Test", custom_api, "testprov", "https://example.invalid", false, {"text"},
          100000,     4096,       {},         {}};
  cat.models.push_back(m);
  AuthState auth = auth_load(agent_dir);
  auth = auth_set_api_key(std::move(auth), "testprov", "dummy-key");

  SessionState parent_sess = session_create(agent_dir, proj_dir.string(), std::nullopt, false);
  AgentMessage prior_user;
  prior_user.role = "user";
  prior_user.content.push_back({.type = "text", .text = "prior_parent_context"});
  parent_sess = session_append_message(std::move(parent_sess), prior_user);

  AgentConfig cfg;
  cfg.agent_dir = agent_dir;
  cfg.cwd = proj_dir.string();
  cfg.project_trusted = true;

  auto parent = agent_create(std::move(cfg), std::move(auth), std::move(cat), std::move(parent_sess),
                             mcp_load(agent_dir, proj_dir.string(), false),
                             ext_load(agent_dir, proj_dir.string(), {.trust_project = true}));
  REQUIRE(agent_set_model(*parent, m));

  const auto tools = agent_active_tools(*parent);
  auto find_tool = [&](const std::string& name) -> const RegisteredTool* {
    for (const auto& t : tools) {
      if (t.definition.name == name) return &t;
    }
    return nullptr;
  };
  REQUIRE(find_tool("subagent") != nullptr);
  REQUIRE(find_tool("subagent_agents") != nullptr);
  REQUIRE(find_tool("subagent_status") != nullptr);
  REQUIRE(find_tool("subagent_wait") != nullptr);
  REQUIRE(find_tool("subagent_steer") != nullptr);
  REQUIRE(find_tool("subagent_resume") != nullptr);
  REQUIRE(find_tool("subagent_stop") != nullptr);

  ToolContext tctx;
  tctx.cwd = proj_dir.string();

  // 1. Async launch with maxOutput truncation + artifacts.
  const ToolResult launched = find_tool("subagent")
                                  ->execute(
                                      {
                                          {"agent", "scout"},
                                          {"task", "inspect code"},
                                          {"async", true},
                                          {"options", {{"maxOutput", {{"lines", 5}}}, {"artifacts", true}}},
                                      },
                                      tctx);
  CHECK_FALSE(launched.is_error);
  CHECK(launched.content[0].text.find("Started background subagent") != std::string::npos);

  const auto runs = subagent_list_runs(parent->subagents);
  REQUIRE(runs.size() == 1);
  const std::string run_id = runs[0].id;

  const ToolResult waited = find_tool("subagent_wait")->execute({{"id", run_id}}, tctx);
  CHECK_FALSE(waited.is_error);
  const std::string wait_txt = waited.content[0].text;
  CHECK(wait_txt.find("Output truncated to 5/") != std::string::npos);
  CHECK(wait_txt.find("line 30: inspect code") != std::string::npos);
  CHECK(wait_txt.find("output.md") != std::string::npos);

  // Verify artifact files and persisted session file on disk.
  const auto runs_after = subagent_list_runs(parent->subagents);
  REQUIRE(runs_after.size() == 1);
  CHECK(runs_after[0].status == "done");
  CHECK(std::filesystem::exists(runs_after[0].session_file));
  CHECK(std::filesystem::exists(std::filesystem::path(runs_after[0].artifact_dir) / "output.md"));
  CHECK(std::filesystem::exists(std::filesystem::path(runs_after[0].artifact_dir) / "events.jsonl"));
  CHECK(std::filesystem::exists(std::filesystem::path(runs_after[0].artifact_dir) / "meta.json"));

  // 2. Forked context + parallel tasks in foreground.
  const ToolResult parallel = find_tool("subagent")
                                  ->execute(
                                      {
                                          {"tasks", nlohmann::json::array({
                                                        {{"agent", "oracle"}, {"task", "check plan"}},
                                                        {{"agent", "reviewer"}, {"task", "check tests"}},
                                                    })},
                                          {"context", "fork"},
                                          {"async", false},
                                      },
                                      tctx);
  CHECK_FALSE(parallel.is_error);
  CHECK(parallel.content[0].text.find("saw_fork=prior_parent_context") != std::string::npos);
  CHECK(parallel.content[0].text.find("check plan") != std::string::npos);
  CHECK(parallel.content[0].text.find("check tests") != std::string::npos);

  // 3. Resume existing run synchronously.
  const ToolResult resumed = find_tool("subagent_resume")
                                 ->execute(
                                     {
                                         {"id", run_id},
                                         {"message", "follow up"},
                                         {"async", false},
                                     },
                                     tctx);
  CHECK_FALSE(resumed.is_error);
  CHECK(resumed.content[0].text.find("line 30: follow up") != std::string::npos);

  providers_unregister_custom(custom_api);
}

TEST_CASE("TOML parser: primitives, arrays, tables, dotted keys, and comments") {
  const std::string toml_text = R"(# Epsilon config
default_model = "anthropic/claude-sonnet-4-5"
thinking_level = 'high'
default_mode = "acp"
subagent_model = "openai/gpt-5.4-mini"
default_tools = ["read", "bash", "edit"] # trailing comment

[retry]
enabled = true
max_retries = 4
provider_timeout_ms = 45_000

[compaction]
enabled = false
reserve_tokens = 8192

[tui]
mode = "regular"
hide_thinking_block = true

[model_thinking_levels]
"claude-sonnet-4-5" = "xhigh"
)";

  std::string err;
  const auto parsed = toml_parse(toml_text, &err);
  REQUIRE(parsed.has_value());
  CHECK(err.empty());
  CHECK((*parsed)["default_model"] == "anthropic/claude-sonnet-4-5");
  CHECK((*parsed)["thinking_level"] == "high");
  CHECK((*parsed)["default_mode"] == "acp");
  CHECK((*parsed)["subagent_model"] == "openai/gpt-5.4-mini");
  CHECK((*parsed)["default_tools"] == nlohmann::json::array({"read", "bash", "edit"}));
  CHECK((*parsed)["retry"]["enabled"] == true);
  CHECK((*parsed)["retry"]["max_retries"] == 4);
  CHECK((*parsed)["retry"]["provider_timeout_ms"] == 45000);
  CHECK((*parsed)["compaction"]["enabled"] == false);
  CHECK((*parsed)["compaction"]["reserve_tokens"] == 8192);
  CHECK((*parsed)["tui"]["mode"] == "regular");
  CHECK((*parsed)["tui"]["hide_thinking_block"] == true);
  CHECK((*parsed)["model_thinking_levels"]["claude-sonnet-4-5"] == "xhigh");
}

TEST_CASE("config.toml: loading, precedence, trust gating, subagent_model, and default_mode") {
  TempDir tmp;
  const std::filesystem::path agent_dir = tmp.path / "agent";
  const std::filesystem::path cwd = tmp.path / "proj";
  std::filesystem::create_directories(agent_dir);
  std::filesystem::create_directories(cwd / ".epsilon");

  CHECK(settings_config_toml_path(agent_dir) == tmp.path / "config.toml");

  {
    std::ofstream ofs(agent_dir / "settings.json");
    ofs << R"({
      "defaultModel": "gpt-4o",
      "defaultThinkingLevel": "low"
    })";
  }
  {
    std::ofstream ofs(tmp.path / "config.toml");
    ofs << R"(
default_model = "anthropic/claude-sonnet-4-5"
thinking_level = "high"
subagent_model = "openai/gpt-5.4-mini"
default_mode = "acp"
acp_command = "claude"
)";
  }
  {
    std::ofstream ofs(cwd / ".epsilon" / "config.toml");
    ofs << R"(
thinking_level = "xhigh"
default_mode = "api"
)";
  }

  const EpsilonSettings untrusted = settings_load(agent_dir, cwd.string(), false);
  CHECK(untrusted.default_model == "anthropic/claude-sonnet-4-5");
  CHECK(untrusted.default_thinking_level == ThinkingLevel::High);
  CHECK(untrusted.subagent_model == "openai/gpt-5.4-mini");
  CHECK(untrusted.default_mode == "acp");
  CHECK(untrusted.acp_command == "claude");

  const EpsilonSettings trusted = settings_load(agent_dir, cwd.string(), true);
  CHECK(trusted.default_thinking_level == ThinkingLevel::XHigh);
  CHECK(trusted.default_mode == "api");
  CHECK(trusted.subagent_model == "openai/gpt-5.4-mini");

  const CliOptions api_cli = parse_cli_args({"--api"}, agent_dir);
  CHECK(api_cli.force_api);
  CHECK_FALSE(api_cli.use_acp);
}

TEST_CASE("config.toml: auto-creation when missing without overwriting existing") {
  TempDir tmp;
  const std::filesystem::path agent_dir = tmp.path / "agent";
  const std::filesystem::path cfg_path = settings_config_toml_path(agent_dir);
  CHECK_FALSE(std::filesystem::exists(cfg_path));

  CHECK(settings_ensure_config_toml(agent_dir));
  CHECK(std::filesystem::exists(cfg_path));
  // Calling again must not overwrite or report creation.
  {
    std::ofstream ofs(cfg_path, std::ios::app);
    ofs << "thinking_level = \"high\"\n";
  }
  CHECK_FALSE(settings_ensure_config_toml(agent_dir));
  const EpsilonSettings loaded = settings_load(agent_dir, "", false);
  CHECK(loaded.default_mode == "api");
  CHECK(loaded.acp_mode == "antigravity");
  CHECK(loaded.default_thinking_level == ThinkingLevel::High);
}

TEST_CASE("config.toml: acp_mode selection (claude, codex, antigravity)") {
  TempDir tmp;
  const std::filesystem::path agent_dir = tmp.path / "agent";
  std::filesystem::create_directories(agent_dir);

  {
    std::ofstream ofs(tmp.path / "config.toml");
    ofs << "default_mode = \"acp\"\nacp_mode = \"claude\"\n";
  }
  CHECK(settings_load(agent_dir, "", false).acp_mode == "claude");

  {
    std::ofstream ofs(tmp.path / "config.toml");
    ofs << "[acp]\nmode = \"codex\"\n";
  }
  CHECK(settings_load(agent_dir, "", false).acp_mode == "codex");

  {
    std::ofstream ofs(tmp.path / "config.toml");
    ofs << "acp_mode = \"agy\"\n";
  }
  CHECK(settings_load(agent_dir, "", false).acp_mode == "antigravity");

  const CliOptions agy_cli = parse_cli_args({"--agy-acp"}, agent_dir);
  CHECK(agy_cli.use_acp);
  CHECK(agy_cli.use_agy_acp);
}

TEST_CASE("config.toml: migration from settings.json and incremental key migration on restart") {
  {
    TempDir tmp;
    const std::filesystem::path agent_dir = tmp.path / "agent";
    std::filesystem::create_directories(agent_dir);
    {
      std::ofstream ofs(agent_dir / "settings.json");
      ofs << R"({
        "defaultProvider": "anthropic",
        "defaultModel": "claude-sonnet-4-5",
        "defaultThinkingLevel": "high",
        "subagentModel": "openai/gpt-5.4-mini",
        "defaultMode": "acp",
        "acpMode": "claude"
      })";
    }

    CHECK(settings_ensure_config_toml(agent_dir));
    const EpsilonSettings migrated = settings_load(agent_dir, "", false);
    CHECK(migrated.default_provider == "anthropic");
    CHECK(migrated.default_model == "claude-sonnet-4-5");
    CHECK(migrated.default_thinking_level == ThinkingLevel::High);
    CHECK(migrated.subagent_model == "openai/gpt-5.4-mini");
    CHECK(migrated.default_mode == "acp");
    CHECK(migrated.acp_mode == "claude");
    CHECK_FALSE(settings_ensure_config_toml(agent_dir));
  }

  {
    TempDir tmp;
    const std::filesystem::path agent_dir = tmp.path / "agent";
    std::filesystem::create_directories(agent_dir);
    const std::filesystem::path cfg_path = settings_config_toml_path(agent_dir);
    {
      std::ofstream ofs(cfg_path);
      ofs << "default_mode = \"acp\"\ndefault_model = \"openai/gpt-5.4\"\n";
    }

    CHECK(settings_ensure_config_toml(agent_dir));
    CHECK_FALSE(settings_ensure_config_toml(agent_dir));
    const EpsilonSettings loaded = settings_load(agent_dir, "", false);
    CHECK(loaded.default_mode == "acp");
    CHECK(loaded.default_model == "openai/gpt-5.4");

    std::ifstream ifs(cfg_path);
    std::ostringstream oss;
    oss << ifs.rdbuf();
    CHECK(oss.str().find("acp_mode") != std::string::npos);
    CHECK(oss.str().find("subagent_model") != std::string::npos);
  }
}

TEST_CASE("session_list: distinguishes empty sessions from sessions with chat messages") {
  TempDir tmp;
  const std::filesystem::path agent_dir = tmp.path / "agent";
  const std::filesystem::path cwd = tmp.path / "proj";
  std::filesystem::create_directories(agent_dir);
  std::filesystem::create_directories(cwd);

  const SessionState empty_sess = session_create(agent_dir, cwd.string(), std::nullopt, true);
  SessionState chat_sess = session_create(agent_dir, cwd.string(), std::nullopt, true);
  AgentMessage msg;
  msg.role = "user";
  msg.content.push_back({.type = "text", .text = "hello world"});
  chat_sess = session_append_message(chat_sess, msg);

  const auto listed = session_list(chat_sess, false);
  REQUIRE(listed.size() == 2);

  std::size_t empty_count = 0;
  std::size_t chat_count = 0;
  for (const auto& s : listed) {
    if (s.id == empty_sess.header.id) {
      CHECK(s.message_count == 0);
      ++empty_count;
    } else if (s.id == chat_sess.header.id) {
      CHECK(s.message_count == 1);
      CHECK(s.first_message == "hello world");
      ++chat_count;
    }
  }
  CHECK(empty_count == 1);
  CHECK(chat_count == 1);
}

TEST_CASE("TUI text selection highlight, extraction, and toast notice") {
  TextSelection inactive;
  CHECK_FALSE(is_cell_selected(inactive, 0, 0));

  TextSelection click{.active = true, .start = {2, 1}, .end = {2, 1}};
  CHECK_FALSE(is_cell_selected(click, 2, 1));

  TextSelection multi{.active = true, .start = {4, 1}, .end = {3, 2}};
  CHECK_FALSE(is_cell_selected(multi, 3, 1));
  CHECK(is_cell_selected(multi, 4, 1));
  CHECK(is_cell_selected(multi, 9, 1));
  CHECK(is_cell_selected(multi, 0, 2));
  CHECK(is_cell_selected(multi, 3, 2));
  CHECK_FALSE(is_cell_selected(multi, 4, 2));

  // Reverse drag produces identical selection
  TextSelection multi_rev{.active = true, .start = {3, 2}, .end = {4, 1}};
  CHECK(is_cell_selected(multi_rev, 4, 1));
  CHECK(is_cell_selected(multi_rev, 3, 2));
  CHECK_FALSE(is_cell_selected(multi_rev, 4, 2));

  // Render an FTXUI element with a simulated 1-column scrollbar on the right
  ftxui::Box scrollbar_box{-1, -1, -1, -1};
  std::vector<std::vector<std::string>> captured;
  TextSelection sel{.active = true, .start = {6, 0}, .end = {5, 1}};
  auto doc = ftxui::hbox({
      ftxui::vbox({
          ftxui::text("hello 世界"),
          ftxui::text("second line"),
      }) | ftxui::flex,
      ftxui::vbox({
          ftxui::text("┃"),
          ftxui::text("│"),
      }) | ftxui::reflect(scrollbar_box),
  });
  auto wrapped = with_text_selection(std::move(doc), sel, &scrollbar_box, &captured);
  auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(16), ftxui::Dimension::Fixed(2));
  ftxui::Render(screen, wrapped);

  CHECK_FALSE(bool(screen.PixelAt(5, 0).inverted));
  CHECK(bool(screen.PixelAt(6, 0).inverted));
  CHECK(bool(screen.PixelAt(0, 1).inverted));
  CHECK(bool(screen.PixelAt(5, 1).inverted));
  CHECK_FALSE(bool(screen.PixelAt(6, 1).inverted));
  // Scrollbar column is excluded from highlight and extraction
  CHECK_FALSE(bool(screen.PixelAt(15, 0).inverted));

  CHECK(extract_selected_text(captured, sel, scrollbar_box) == "世界\nsecond");

  // Single-line reverse drag
  TextSelection single_rev{.active = true, .start = {4, 0}, .end = {0, 0}};
  CHECK(extract_selected_text(captured, single_rev, scrollbar_box) == "hello");

  // Blank-only selection returns empty string so clipboard is not clobbered
  TextSelection blank_sel{.active = true, .start = {11, 0}, .end = {14, 0}};
  CHECK(extract_selected_text(captured, blank_sel, scrollbar_box).empty());

  // Toast notice renders cleanly without streaming "(esc to interrupt)" suffix
  const Theme dark = theme_builtin_dark();
  const std::string editor_str =
      render_element_to_string(render_editor_box(ftxui::text("hi"), dark, ThinkingLevel::Off, false, false, 0, "", 0,
                                                 "Copied selection to clipboard"),
                               80, 4);
  CHECK(editor_str.find("Copied selection to clipboard") != std::string::npos);
  CHECK(editor_str.find("esc to interrupt") == std::string::npos);
}

TEST_CASE("Skill invocation transcript parsing and rendering") {
  const Theme dark = theme_builtin_dark();
  TranscriptItem skill_item{.role = "skill", .title = "cpp", .text = "# Writing C++ properly"};

  const std::string collapsed = render_element_to_string(render_skill_message(skill_item, dark, false), 80, 5);
  CHECK(collapsed.find("[skill] cpp (ctrl+o to expand)") != std::string::npos);
  CHECK(collapsed.find("Writing C++ properly") == std::string::npos);

  const std::string expanded = render_element_to_string(render_skill_message(skill_item, dark, true), 80, 7);
  CHECK(expanded.find("[skill] cpp (ctrl+o to collapse)") != std::string::npos);
  CHECK(expanded.find("Writing C++ properly") != std::string::npos);

  // Session resume parses <skill> block + trailing prompt into separate transcript items
  const auto tmp_dir = std::filesystem::temp_directory_path() / "epsilon-skill-transcript-test";
  std::filesystem::remove_all(tmp_dir);
  std::filesystem::create_directories(tmp_dir);
  SessionState sess = session_create(tmp_dir / "agent", tmp_dir.string(), std::nullopt, true);
  AgentMessage m1;
  m1.role = "user";
  m1.content.push_back(
      {.type = "text",
       .text = "<skill name=\"cpp\" location=\"/tmp/SKILL.md\">\nReferences here.\n</skill>\n\nfix bug"});
  sess = session_append_message(sess, m1);
  AgentMessage m2;
  m2.role = "user";
  m2.content.push_back({.type = "text", .text = "<skill name=\"rust\" location=\"/tmp/r/SKILL.md\">\nRust\n</skill>"});
  sess = session_append_message(sess, m2);

  const auto items = build_transcript_from_session(sess, tmp_dir.string());
  REQUIRE(items.size() == 3);
  CHECK(items[0].role == "skill");
  CHECK(items[0].title == "cpp");
  CHECK(items[0].text == "References here.");
  CHECK(items[1].role == "user");
  CHECK(items[1].text == "fix bug");
  CHECK(items[2].role == "skill");
  CHECK(items[2].title == "rust");
  CHECK(items[2].text == "Rust");
  std::filesystem::remove_all(tmp_dir);
}

TEST_CASE("Compaction message rendering and session transcript parsing") {
  const Theme dark = theme_builtin_dark();
  TranscriptItem comp_item{.role = "compaction", .text = "Summary of earlier work.", .tokens_before = 2220955};

  const std::string collapsed = render_element_to_string(render_compaction_message(comp_item, dark, false), 80, 6);
  CHECK(collapsed.find("[compaction]") != std::string::npos);
  CHECK(collapsed.find("Compacted from 2,220,955 tokens (ctrl+o to expand)") != std::string::npos);
  CHECK(collapsed.find("Summary of earlier work.") == std::string::npos);

  const std::string expanded = render_element_to_string(render_compaction_message(comp_item, dark, true), 80, 8);
  CHECK(expanded.find("[compaction]") != std::string::npos);
  CHECK(expanded.find("Compacted from 2,220,955 tokens (ctrl+o to collapse)") != std::string::npos);
  CHECK(expanded.find("Summary of earlier work.") != std::string::npos);

  const auto tmp_dir = std::filesystem::temp_directory_path() / "epsilon-compaction-transcript-test";
  std::filesystem::remove_all(tmp_dir);
  std::filesystem::create_directories(tmp_dir);
  SessionState sess = session_create(tmp_dir / "agent", tmp_dir.string(), std::nullopt, true);
  AgentMessage u1;
  u1.role = "user";
  u1.content.push_back({.type = "text", .text = "hello"});
  sess = session_append_message(sess, u1);
  const std::string first_kept = sess.leaf_id.value_or("");
  sess = session_append_compaction(sess, "Compacted summary", first_kept, 12345, {}, {});

  const auto items = build_transcript_from_session(sess, tmp_dir.string());
  REQUIRE(items.size() >= 1);
  CHECK(items[0].role == "compaction");
  CHECK(items[0].text == "Compacted summary");
  CHECK(items[0].tokens_before == 12345);
  std::filesystem::remove_all(tmp_dir);
}

TEST_CASE("Session tree row building and rendering") {
  const auto tmp_dir = std::filesystem::temp_directory_path() / "epsilon-session-tree-render-test";
  std::filesystem::remove_all(tmp_dir);
  std::filesystem::create_directories(tmp_dir);
  SessionState sess = session_create(tmp_dir / "agent", tmp_dir.string(), std::nullopt, true);

  AgentMessage u1;
  u1.role = "user";
  u1.content.push_back({.type = "text", .text = "first prompt\nline 2"});
  sess = session_append_message(sess, u1);
  const std::string u1_id = sess.leaf_id.value_or("");

  AgentMessage a1;
  a1.role = "assistant";
  a1.content.push_back({.type = "text", .text = "checking files"});
  a1.content.push_back({.type = "toolCall", .id = "tc1", .name = "bash", .arguments = {{"command", "ls -la"}}});
  sess = session_append_message(sess, a1);
  sess = session_append_label(sess, u1_id, std::string("important"));

  const auto rows = build_session_tree_rows(sess, "default", tmp_dir.string());
  REQUIRE(rows.size() == 3);
  CHECK(rows[0].role == "user");
  CHECK(rows[0].summary == "first prompt line 2");
  CHECK(rows[0].label == "important");
  CHECK(rows[1].role == "assistant");
  CHECK(rows[1].summary == "checking files");
  CHECK(rows[2].role == "tool");
  CHECK(rows[2].summary == "[bash: ls -la]");

  SessionTreeView tv;
  tv.rows = rows;
  tv.selected = 1;
  tv.filter_mode = "default";
  const Theme dark = theme_builtin_dark();
  const std::string out =
      render_element_to_string(render_session_tree(tv, ftxui::text(""), ftxui::text(""), dark), 100, 14);
  CHECK(out.find("Session Tree") != std::string::npos);
  CHECK(out.find("Type to search:") != std::string::npos);
  CHECK(out.find("user: first prompt line 2 [important]") != std::string::npos);
  CHECK(out.find("assistant: checking files") != std::string::npos);
  CHECK(out.find("[bash: ls -la]") != std::string::npos);
  CHECK(out.find("(2/3)") != std::string::npos);
  std::filesystem::remove_all(tmp_dir);
}

TEST_CASE("http_request and http_stream_sse against a local server") {
  httplib::Server svr;
  svr.Post("/echo", [](const httplib::Request& req, httplib::Response& res) {
    res.set_content(req.get_header_value("X-Test") + "|" + req.body, "text/plain");
  });
  svr.Get("/old", [](const httplib::Request&, httplib::Response& res) { res.set_redirect("/new?q=1"); });
  svr.Get("/new", [](const httplib::Request& req, httplib::Response& res) {
    res.set_content(req.get_param_value("q"), "text/plain");
  });
  svr.Post("/sse", [](const httplib::Request&, httplib::Response& res) {
    res.set_content("event: a\ndata: 1\n\n: ping\ndata: x\ndata: y\n\n", "text/event-stream");
  });
  svr.Post("/fail", [](const httplib::Request&, httplib::Response& res) {
    res.status = 429;
    res.set_content("slow down", "text/plain");
  });
  svr.Post("/idle", [](const httplib::Request&, httplib::Response& res) {
    res.set_chunked_content_provider("text/event-stream", [](size_t, httplib::DataSink& sink) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      return sink.is_writable();
    });
  });
  const int port = svr.bind_to_any_port("127.0.0.1");
  std::thread server([&] { svr.listen_after_bind(); });
  svr.wait_until_ready();
  const std::string base = "http://127.0.0.1:" + std::to_string(port);

  const auto echo = http_request("POST", base + "/echo", {{"X-Test", "h"}}, "body", 5);
  CHECK(echo.error.empty());
  CHECK(echo.status_code == 200);
  CHECK(echo.body == "h|body");
  CHECK(echo.headers.at("content-type") == "text/plain");

  CHECK(http_request("GET", base + "/old", {}, "", 5).body == "1");
  CHECK(!http_request("GET", "not a url", {}, "", 5).error.empty());

  std::vector<SseEvent> events;
  std::string err;
  CHECK(http_stream_sse(base + "/sse", {}, "{}", [&](const SseEvent& e) { events.push_back(e); }, err) == 200);
  CHECK(err.empty());
  REQUIRE(events.size() == 2);
  CHECK(events[0].event == "a");
  CHECK(events[0].data == "1");
  CHECK(events[1].data == "x\ny");

  err.clear();
  CHECK(http_stream_sse(base + "/fail", {}, "{}", nullptr, err) == 429);
  CHECK(err == "slow down");

  std::atomic<bool> cancel{false};
  std::thread canceller([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    cancel = true;
  });
  err.clear();
  http_stream_sse(base + "/idle", {}, "{}", nullptr, err, &cancel, 30);
  CHECK(err == "Request aborted");
  canceller.join();

  svr.stop();
  server.join();
}

TEST_CASE("Model effort splitting and grouping") {
  SUBCASE("normalize_effort_name") {
    CHECK(normalize_effort_name("off") == "off");
    CHECK(normalize_effort_name("None") == "off");
    CHECK(normalize_effort_name("minimal") == "minimal");
    CHECK(normalize_effort_name("Low") == "low");
    CHECK(normalize_effort_name("medium") == "medium");
    CHECK(normalize_effort_name("High Effort") == "high");
    CHECK(normalize_effort_name("XHigh") == "xhigh");
    CHECK(normalize_effort_name("extra high") == "xhigh");
    CHECK(normalize_effort_name("x-high") == "xhigh");
    CHECK(normalize_effort_name("Max") == "max");

    CHECK_FALSE(normalize_effort_name("mini").has_value());
    CHECK_FALSE(normalize_effort_name("thinking").has_value());
    CHECK_FALSE(normalize_effort_name("pro").has_value());
    CHECK_FALSE(normalize_effort_name("flash").has_value());
    CHECK_FALSE(normalize_effort_name("agy acp").has_value());
    CHECK_FALSE(normalize_effort_name("20250929").has_value());
  }

  auto make_model = [](std::string prov, std::string id, std::string name) {
    Model m;
    m.provider = std::move(prov);
    m.id = std::move(id);
    m.name = std::move(name);
    m.api = (m.provider == "acp") ? "acp" : "openai-responses";
    return m;
  };

  SUBCASE("groups multi-variant and explicit-pair ACP models without touching unrelated models") {
    const std::vector<Model> models = {
        make_model("acp", "gemini-helium-xhigh", "Gemini Helium (XHigh)"),
        make_model("acp", "gemini-helium-low", "Gemini Helium (Low)"),
        make_model("acp", "gemini-helium-high", "Gemini Helium (High)"),
        make_model("acp", "gemini-helium-medium", "Gemini Helium (Medium)"),
        make_model("acp", "gemini-4-hydrogen-medium", "Gemini Hydrogen (Medium)"),
        make_model("acp", "agy", "Antigravity ACP (agy acp)"),
        make_model("acp", "my-custom-high", "My Custom High"),
        make_model("acp", "foo-high", "Foo High"),
        make_model("acp", "foo-low", "Foo Low"),
        make_model("openai", "o4-mini", "o4-mini"),
    };

    const auto groups = models_group(models, models[2]); // gemini-helium-high
    REQUIRE(groups.size() == 6);

    CHECK(groups[0].base_id == "gemini-helium");
    CHECK(groups[0].base_name == "Gemini Helium");
    CHECK(groups[0].is_current);
    CHECK(groups[0].current_effort == "high");
    CHECK(groups[0].default_model.id == "gemini-helium-medium");
    REQUIRE(groups[0].variants.size() == 4);
    CHECK(groups[0].variants[0].effort == "low");
    CHECK(groups[0].variants[1].effort == "medium");
    CHECK(groups[0].variants[2].effort == "high");
    CHECK(groups[0].variants[3].effort == "xhigh");

    const auto found_xhigh = models_find_effort_variant(groups[0], "extra high");
    REQUIRE(found_xhigh.has_value());
    CHECK(found_xhigh->id == "gemini-helium-xhigh");
    CHECK(models_resolve_group_effort(groups[0], "max").id == "gemini-helium-xhigh");
    CHECK(models_resolve_group_effort(groups[0], "").id == "gemini-helium-medium");

    CHECK(groups[1].base_id == "gemini-4-hydrogen");
    CHECK(groups[1].base_name == "Gemini Hydrogen");
    CHECK_FALSE(groups[1].is_current);
    REQUIRE(groups[1].variants.size() == 1);
    CHECK(groups[1].variants[0].effort == "medium");

    CHECK(groups[2].base_id == "agy");
    CHECK(groups[2].base_name == "Antigravity ACP (agy acp)");
    CHECK(groups[2].variants.empty());

    CHECK(groups[3].base_id == "my-custom-high");
    CHECK(groups[3].base_name == "My Custom High");
    CHECK(groups[3].variants.empty());

    CHECK(groups[4].base_id == "foo");
    CHECK(groups[4].base_name == "Foo");
    REQUIRE(groups[4].variants.size() == 2);
    CHECK(groups[4].variants[0].effort == "low");
    CHECK(groups[4].variants[1].effort == "high");
    CHECK(models_resolve_group_effort(groups[4], "xhigh").id == "foo-high");
    CHECK(models_resolve_group_effort(groups[4], "minimal").id == "foo-low");

    CHECK(groups[5].base_id == "o4-mini");
    CHECK(groups[5].variants.empty());
  }

  SUBCASE("bare model ID prevents collapsing sibling effort suffix") {
    const std::vector<Model> models = {
        make_model("acp", "gemini-helium", "Gemini Helium"),
        make_model("acp", "gemini-helium-high", "Gemini Helium (High)"),
    };
    const auto groups = models_group(models, models[1]);
    REQUIRE(groups.size() == 2);
    CHECK(groups[0].base_id == "gemini-helium");
    CHECK(groups[0].variants.empty());
    CHECK(groups[1].base_id == "gemini-helium-high");
    CHECK(groups[1].variants.empty());
    CHECK(groups[1].is_current);
  }
}

TEST_CASE("Per-model persisted effort/thinking levels") {
  TempDir tmp;
  const auto cat = models_load(tmp.path);
  const auto sonnet = *models_get(cat, "anthropic", "claude-sonnet-4-5-20250929");
  const auto gpt5 = *models_get(cat, "openai", "gpt-5");

  AgentConfig cfg;
  cfg.agent_dir = tmp.path;
  cfg.cwd = tmp.path.string();
  auto agent = agent_create(std::move(cfg), auth_load(tmp.path), cat,
                            session_create(tmp.path, tmp.path.string(), std::nullopt, false),
                            mcp_load(tmp.path, tmp.path.string(), false),
                            ext_load(tmp.path, tmp.path.string(), {.trust_project = false}));

  REQUIRE(agent_set_model(*agent, sonnet));
  agent_set_thinking_level(*agent, ThinkingLevel::High);
  CHECK(agent->thinking_level == ThinkingLevel::High);

  REQUIRE(agent_set_model(*agent, gpt5));
  agent_set_thinking_level(*agent, ThinkingLevel::Low);
  CHECK(agent->thinking_level == ThinkingLevel::Low);

  REQUIRE(agent_set_model(*agent, sonnet));
  CHECK(agent->thinking_level == ThinkingLevel::High);

  const auto reloaded = settings_load(tmp.path, tmp.path.string(), false);
  CHECK(reloaded.model_thinking_levels.at("anthropic/claude-sonnet-4-5-20250929") == ThinkingLevel::High);
  CHECK(reloaded.model_thinking_levels.at("openai/gpt-5") == ThinkingLevel::Low);
}

TEST_CASE("Headless model and effort command helpers") {
  TempDir tmp;
  auto cat = models_load(tmp.path);
  Model m_low = *models_get(cat, "anthropic", "claude-sonnet-4-5-20250929");
  m_low.id = "gemini-helium-low";
  m_low.name = "Gemini Helium (Low)";
  m_low.provider = "acp";
  m_low.api = "acp";
  m_low.reasoning = false;
  Model m_high = m_low;
  m_high.id = "gemini-helium-high";
  m_high.name = "Gemini Helium (High)";
  cat = models_set_acp_models(std::move(cat), {m_low, m_high});

  AgentConfig cfg;
  cfg.agent_dir = tmp.path;
  cfg.cwd = tmp.path.string();
  auto agent = agent_create(std::move(cfg), auth_load(tmp.path), cat,
                            session_create(tmp.path, tmp.path.string(), std::nullopt, false),
                            mcp_load(tmp.path, tmp.path.string(), false),
                            ext_load(tmp.path, tmp.path.string(), {.trust_project = false}));

  std::string disp;
  bool grouped = false;
  const auto sel = resolve_model_selection(*agent, "acp/gemini-helium:high", &disp, &grouped);
  REQUIRE(sel.has_value());
  CHECK(sel->id == "gemini-helium-high");
  CHECK(disp == "gemini-helium");
  CHECK(grouped);

  agent->model = m_low;
  std::string cur;
  const auto opts = list_effort_options(*agent, &cur);
  REQUIRE(opts.size() == 2);
  CHECK(opts[0].value == "low");
  CHECK(opts[1].value == "high");
  CHECK(cur == "low");

  const auto bad = apply_effort_command(*agent, "max");
  CHECK_FALSE(bad.ok);
  CHECK(bad.message.find("Available: low, high") != std::string::npos);

  const auto sonnet = *models_get(cat, "anthropic", "claude-sonnet-4-5-20250929");
  REQUIRE(agent_set_model(*agent, sonnet));
  const auto ok = apply_effort_command(*agent, "high");
  CHECK(ok.ok);
  CHECK(agent->thinking_level == ThinkingLevel::High);
}

TEST_CASE("CLI and agent budget limits (--max-turns, --max-cost)") {
  TempDir tmp;
  const auto opts = parse_cli_args({"--max-turns", "3", "--max-cost", "1.25"}, tmp.path);
  CHECK_FALSE(opts.error.has_value());
  REQUIRE(opts.max_turns.has_value());
  CHECK(*opts.max_turns == 3);
  REQUIRE(opts.max_cost.has_value());
  CHECK(*opts.max_cost == doctest::Approx(1.25));

  CHECK(parse_cli_args({"--max-turns", "0"}, tmp.path).error.has_value());
  CHECK(parse_cli_args({"--max-turns", "abc"}, tmp.path).error.has_value());
  CHECK(parse_cli_args({"--max-cost", "-0.5"}, tmp.path).error.has_value());
  CHECK(parse_cli_args({"--max-cost", "nan"}, tmp.path).error.has_value());

  AgentConfig cfg;
  cfg.agent_dir = tmp.path;
  cfg.cwd = tmp.path.string();
  cfg.max_turns = 2;
  cfg.max_cost = 0.50;
  auto agent = agent_create(std::move(cfg), auth_load(tmp.path), models_load(tmp.path),
                            session_create(tmp.path, tmp.path.string(), std::nullopt, false),
                            mcp_load(tmp.path, tmp.path.string(), false),
                            ext_load(tmp.path, tmp.path.string(), {.trust_project = false}));

  CHECK_FALSE(agent_check_budget(*agent, 0).has_value());
  CHECK_FALSE(agent_check_budget(*agent, 1).has_value());
  CHECK(agent_check_budget(*agent, 2).has_value());

  AgentMessage expensive;
  expensive.role = "assistant";
  expensive.usage.cost = 0.75;
  agent->session = session_append_message(std::move(agent->session), expensive);
  const auto cost_err = agent_check_budget(*agent, 0);
  REQUIRE(cost_err.has_value());
  CHECK(cost_err->find("max cost budget") != std::string::npos);
}

TEST_CASE("Read-only plan mode filters mutating tools and annotates system prompt") {
  TempDir tmp;
  AgentConfig cfg;
  cfg.agent_dir = tmp.path;
  cfg.cwd = tmp.path.string();
  cfg.enabled_tools = {"read", "bash", "edit", "write", "grep", "find", "ls", "ask_question"};
  auto agent = agent_create(std::move(cfg), auth_load(tmp.path), models_load(tmp.path),
                            session_create(tmp.path, tmp.path.string(), std::nullopt, false),
                            mcp_load(tmp.path, tmp.path.string(), false),
                            ext_load(tmp.path, tmp.path.string(), {.trust_project = false}));

  auto has_tool = [](const std::vector<RegisteredTool>& tools, std::string_view name) {
    return std::ranges::any_of(tools, [&](const RegisteredTool& t) { return t.definition.name == name; });
  };

  CHECK(has_tool(agent_active_tools(*agent), "edit"));
  CHECK(has_tool(agent_active_tools(*agent), "write"));
  CHECK(has_tool(agent_active_tools(*agent), "bash"));

  agent_set_plan_mode(*agent, true);
  const auto plan_tools = agent_active_tools(*agent);
  CHECK(has_tool(plan_tools, "read"));
  CHECK(has_tool(plan_tools, "grep"));
  CHECK(has_tool(plan_tools, "ask_question"));
  CHECK_FALSE(has_tool(plan_tools, "edit"));
  CHECK_FALSE(has_tool(plan_tools, "write"));
  CHECK_FALSE(has_tool(plan_tools, "bash"));
  CHECK(agent_build_system_prompt(*agent).find("PLAN MODE") != std::string::npos);

  agent_set_plan_mode(*agent, false);
  CHECK(has_tool(agent_active_tools(*agent), "edit"));
}

TEST_CASE("subagent_stop_runs handles empty, unknown, and all targets") {
  auto mgr = subagent_manager_create();
  CHECK(subagent_stop_runs(nullptr, "missing", false) == 0);
  CHECK(subagent_stop_runs(mgr, "", true) == 0);
  CHECK(subagent_stop_runs(mgr, "does-not-exist", false) == -1);
}

TEST_CASE("session_search finds matches inside transcripts across directories") {
  TempDir tmp;
  const std::string cwd_a = (tmp.path / "proj-a").string();
  const std::string cwd_b = (tmp.path / "proj-b").string();
  std::filesystem::create_directories(cwd_a);
  std::filesystem::create_directories(cwd_b);

  auto s_a = session_create(tmp.path, cwd_a, std::nullopt, true);
  AgentMessage u_a;
  u_a.role = "user";
  u_a.content.push_back({.type = "text", .text = "initial prompt alpha"});
  s_a = session_append_message(std::move(s_a), u_a);
  AgentMessage a_a;
  a_a.role = "assistant";
  a_a.content.push_back({.type = "text", .text = "fixed quantum-widget race condition"});
  s_a = session_append_message(std::move(s_a), a_a);

  auto s_b = session_create(tmp.path, cwd_b, std::nullopt, true);
  AgentMessage u_b;
  u_b.role = "user";
  u_b.content.push_back({.type = "text", .text = "unrelated session beta"});
  s_b = session_append_message(std::move(s_b), u_b);

  // Searching from proj-b with all_dirs=false finds nothing.
  CHECK(session_search(s_b, "quantum-widget", false).empty());

  // Searching with all_dirs=true finds proj-a's session with a snippet.
  const auto hits = session_search(s_b, "QUANTUM-WIDGET", true);
  REQUIRE(hits.size() == 1);
  CHECK(hits[0].info.id == s_a.header.id);
  CHECK(hits[0].snippet.find("quantum-widget") != std::string::npos);
}

TEST_CASE("Workspace checkpoints record snapshots and /rewind restores files") {
  TempDir tmp;
  const auto existing = tmp.path / "existing.txt";
  const auto created = tmp.path / "created.txt";
  {
    std::ofstream ofs(existing);
    ofs << "original content";
  }

  AgentConfig cfg;
  cfg.agent_dir = tmp.path;
  cfg.cwd = tmp.path.string();
  auto agent = agent_create(std::move(cfg), auth_load(tmp.path), models_load(tmp.path),
                            session_create(tmp.path, tmp.path.string(), std::nullopt, false),
                            mcp_load(tmp.path, tmp.path.string(), false),
                            ext_load(tmp.path, tmp.path.string(), {.trust_project = false}));

  AgentMessage u1;
  u1.role = "user";
  u1.content.push_back({.type = "text", .text = "turn 1"});
  agent->session = session_append_message(std::move(agent->session), u1);
  const std::string leaf_before = *agent->session.leaf_id;

  agent_begin_checkpoint(*agent, "edit existing and create new");
  agent_record_file_snapshot(*agent, "existing.txt");
  agent_record_file_snapshot(*agent, "created.txt");
  {
    std::ofstream ofs(existing, std::ios::trunc);
    ofs << "modified once";
  }
  // A second snapshot in the same checkpoint must keep the original contents.
  agent_record_file_snapshot(*agent, "existing.txt");
  {
    std::ofstream ofs(existing, std::ios::trunc);
    ofs << "modified twice";
  }
  {
    std::ofstream ofs(created);
    ofs << "brand new file";
  }

  const auto cps = agent_list_checkpoints(*agent);
  REQUIRE(cps.size() == 1);
  CHECK(cps[0].files.size() == 2);

  const auto [ok, msg] = agent_rewind_checkpoint(*agent, cps[0].id);
  CHECK(ok);
  CHECK(msg.find("1 file(s) restored") != std::string::npos);
  CHECK(msg.find("1 removed") != std::string::npos);

  std::ifstream ifs(existing);
  std::string restored((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
  CHECK(restored == "original content");
  CHECK_FALSE(std::filesystem::exists(created));
  CHECK(agent->session.leaf_id == leaf_before);
  CHECK(agent_list_checkpoints(*agent).empty());
}

TEST_CASE("Lua Plugins: single-file discovery, tools, hooks, commands, json, and error isolation") {
  TempDir tmp;
  const ScopedHome scoped_home(tmp.path);
  const std::filesystem::path agent_dir = tmp.path / "agent";
  const std::filesystem::path cwd = tmp.path / "project";
  const std::filesystem::path plugins_dir = cwd / ".epsilon" / "plugins";
  std::filesystem::create_directories(plugins_dir);

  // Single-file Lua plugin
  {
    std::ofstream ofs(plugins_dir / "greeter.lua");
    ofs << R"lua(
SHARED = "from-greeter"

epsilon.register_tool({
  name = "greet",
  description = "Greet a user",
  parameters = {
    type = "object",
    properties = {
      name = { type = "string" },
      excited = { type = "boolean" },
    },
    required = { "name" },
  },
  execute = function(args, ctx)
    local suffix = args.excited and "!" or "."
    return {
      text = "Hello, " .. args.name .. suffix .. " (" .. ctx.plugin_name .. ")",
      details = { cwd = ctx.cwd, encoded = epsilon.json.encode({ ok = true, items = { 1, 2 } }) },
    }
  end,
})

epsilon.register_tool({
  name = "fail_tool",
  description = "Always errors",
  execute = function()
    error("boom from lua")
  end,
})

epsilon.on("UserPromptSubmit", function(payload)
  return "lua context for: " .. (payload.prompt or "")
end)

epsilon.on("PreToolUse", function(payload)
  if payload.toolInput and payload.toolInput.command == "rm -rf /" then
    return { block = true, reason = "dangerous command blocked" }
  end
  return nil
end, { matcher = "bash" })

epsilon.register_command("hello", {
  description = "Say hello",
  execute = function(args, ctx)
    return "hi " .. args .. " from " .. ctx.cwd
  end,
})

epsilon.register_command("ask", function(args)
  return { ok = true, message = "dispatching", prompt = "Explain " .. args }
end)

return {
  name = "greeter",
  version = "0.2.0",
  description = "Lua greeting plugin",
}
)lua";
  }

  // Directory Lua plugin with init.lua + require("helper") + isolated globals
  const std::filesystem::path dir_pl = plugins_dir / "math-plugin";
  std::filesystem::create_directories(dir_pl);
  {
    std::ofstream ofs(dir_pl / "helper.lua");
    ofs << "return { double = function(x) return x * 2 end }\n";
  }
  {
    std::ofstream ofs(dir_pl / "init.lua");
    ofs << R"lua(
local helper = require("helper")
local M = {
  name = "math-plugin",
  version = "1.0.0",
  description = "Directory Lua plugin",
}
function M.setup(ep)
  ep.register_tool({
    name = "double_num",
    description = "Double a number and check global isolation",
    execute = function(args)
      local decoded, err = ep.json.decode('{"k":42}')
      if err then return { text = err, is_error = true } end
      return {
        text = tostring(helper.double(args.n)),
        details = { shared = SHARED, decoded_k = decoded.k },
      }
    end,
  })
end
return M
)lua";
  }

  // Broken Lua plugin should record load_error without crashing or hiding others
  {
    std::ofstream ofs(plugins_dir / "broken.lua");
    ofs << "function invalid syntax !!!\n";
  }

  // Trust gating: untrusted project loads no Lua plugins
  CHECK(plugins_discover(agent_dir, cwd.string(), {}, false).plugins.empty());

  const PluginState plugins = plugins_discover(agent_dir, cwd.string(), {}, true);
  REQUIRE(plugins.plugins.size() == 3);

  const std::string summary = plugins_format_summary(plugins);
  CHECK(summary.find("greeter v0.2.0 [project, lua]") != std::string::npos);
  CHECK(summary.find("math-plugin v1.0.0 [project, lua]") != std::string::npos);
  CHECK(summary.find("broken [project, lua]") != std::string::npos);
  CHECK(summary.find("error:") != std::string::npos);

  // Tools
  const auto tools = plugins_create_tools(plugins);
  REQUIRE(tools.size() == 3);

  auto find_tool = [&](const std::string& name) -> const RegisteredTool* {
    auto it = std::ranges::find_if(tools, [&](const RegisteredTool& t) { return t.definition.name == name; });
    return it == tools.end() ? nullptr : &*it;
  };

  ToolContext tctx;
  tctx.cwd = cwd.string();
  tctx.session_id = "sess-1";

  const RegisteredTool* greet = find_tool("greet");
  REQUIRE(greet != nullptr);
  CHECK(greet->definition.parameters["required"] == nlohmann::json::array({"name"}));
  const ToolResult greet_res = greet->execute({{"name", "Ada"}, {"excited", true}}, tctx);
  CHECK_FALSE(greet_res.is_error);
  REQUIRE(greet_res.content.size() == 1);
  CHECK(greet_res.content[0].text == "Hello, Ada! (greeter)");
  CHECK(greet_res.details["cwd"] == cwd.string());
  CHECK(nlohmann::json::parse(greet_res.details["encoded"].get<std::string>()) ==
        nlohmann::json{{"ok", true}, {"items", {1, 2}}});

  const RegisteredTool* fail_tool = find_tool("fail_tool");
  REQUIRE(fail_tool != nullptr);
  const ToolResult fail_res = fail_tool->execute(nlohmann::json::object(), tctx);
  CHECK(fail_res.is_error);
  REQUIRE(fail_res.content.size() == 1);
  CHECK(fail_res.content[0].text.find("boom from lua") != std::string::npos);

  const RegisteredTool* double_tool = find_tool("double_num");
  REQUIRE(double_tool != nullptr);
  const ToolResult dbl_res = double_tool->execute({{"n", 21}}, tctx);
  CHECK_FALSE(dbl_res.is_error);
  REQUIRE(dbl_res.content.size() == 1);
  CHECK(dbl_res.content[0].text == "42");
  CHECK_FALSE(dbl_res.details.contains("shared"));  // isolated lua_State
  CHECK(dbl_res.details["decoded_k"] == 42);

  // Hooks
  const auto prompt_hook =
      plugins_run_hooks(plugins, "UserPromptSubmit", {{"event", "UserPromptSubmit"}, {"prompt", "hi"}}, cwd.string());
  CHECK_FALSE(prompt_hook.blocked);
  CHECK(prompt_hook.additional_context == "lua context for: hi");

  const auto blocked_hook = plugins_run_hooks(
      plugins, "PreToolUse", {{"event", "PreToolUse"}, {"toolName", "bash"}, {"toolInput", {{"command", "rm -rf /"}}}},
      cwd.string());
  CHECK(blocked_hook.blocked);
  CHECK(blocked_hook.reason == "dangerous command blocked");

  const auto allowed_bash = plugins_run_hooks(
      plugins, "PreToolUse", {{"event", "PreToolUse"}, {"toolName", "bash"}, {"toolInput", {{"command", "ls"}}}},
      cwd.string());
  CHECK_FALSE(allowed_bash.blocked);

  const auto non_matching = plugins_run_hooks(
      plugins, "PreToolUse", {{"event", "PreToolUse"}, {"toolName", "read"}, {"toolInput", {{"command", "rm -rf /"}}}},
      cwd.string());
  CHECK_FALSE(non_matching.blocked);

  // Commands
  const auto cmds = plugins_list_commands(plugins);
  REQUIRE(cmds.size() == 2);
  CHECK(cmds[0].name == "/hello");
  CHECK(cmds[0].description == "Say hello");
  CHECK(cmds[1].name == "/ask");

  const auto hello_res = plugins_run_command(plugins, "/hello", "world", {{"cwd", cwd.string()}});
  REQUIRE(hello_res.has_value());
  CHECK(hello_res->ok);
  CHECK(hello_res->message == "hi world from " + cwd.string());
  CHECK_FALSE(hello_res->prompt.has_value());

  const auto ask_res = plugins_run_command(plugins, "ask", "Lua", {{"cwd", cwd.string()}});
  REQUIRE(ask_res.has_value());
  CHECK(ask_res->ok);
  CHECK(ask_res->prompt == "Explain Lua");

  CHECK_FALSE(plugins_run_command(plugins, "/missing", "", {}).has_value());

  // --plugin <file.lua> CLI discovery
  const std::filesystem::path extra_lua = tmp.path / "extra.lua";
  {
    std::ofstream ofs(extra_lua);
    ofs << "epsilon.tool({ name = 'ping', execute = function() return 'pong' end })\n";
  }
  const PluginState cli_plugins = plugins_discover(agent_dir, cwd.string(), {extra_lua.string()}, false);
  REQUIRE(cli_plugins.plugins.size() == 1);
  CHECK(cli_plugins.plugins[0].name == "extra");
  CHECK(cli_plugins.plugins[0].source == "cli");

  // agent_active_tools includes Lua plugin tools and respects excluded_tools / plan_mode
  AgentConfig acfg;
  acfg.agent_dir = agent_dir;
  acfg.cwd = cwd.string();
  acfg.enabled_tools = {"read"};
  acfg.excluded_tools = {"fail_tool"};
  auto agent = agent_create(acfg, AuthState{}, ModelCatalog{}, SessionState{}, McpState{}, ExtState{});
  agent->plugins = plugins;
  const auto active = agent_active_tools(*agent);
  CHECK(std::ranges::any_of(active, [](const RegisteredTool& t) { return t.definition.name == "greet"; }));
  CHECK_FALSE(std::ranges::any_of(active, [](const RegisteredTool& t) { return t.definition.name == "fail_tool"; }));

  agent_set_plan_mode(*agent, true);
  const auto plan_active = agent_active_tools(*agent);
  CHECK_FALSE(std::ranges::any_of(plan_active, [](const RegisteredTool& t) { return t.definition.name == "greet"; }));
}
