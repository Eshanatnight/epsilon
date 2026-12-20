#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "cli/cli.hpp"
#include "core/acp.hpp"
#include "core/auth.hpp"
#include "core/compaction.hpp"
#include "core/extensibility.hpp"
#include "core/json_util.hpp"
#include "core/models.hpp"
#include "core/providers.hpp"
#include "core/session.hpp"
#include "core/tools.hpp"
#include "core/truncate.hpp"
#include "tui/render.hpp"

#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/screen.hpp>

#include <filesystem>
#include <fstream>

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

  const auto ed = tool_edit({
      {"path", "hello.txt"},
      {"edits", nlohmann::json::array({{{"oldText", "line2"}, {"newText", "LINE_TWO"}}})}
  }, ctx);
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

  sess = session_append_message(std::move(sess), {.role = "user", .content = {{.type = "text", .text = "first"}}, .timestamp = 1});
  const std::string id1 = *sess.leaf_id;

  sess = session_append_message(std::move(sess), {.role = "assistant", .content = {{.type = "text", .text = "reply1"}}, .timestamp = 2});
  auto [branched, ok] = session_branch_to(std::move(sess), id1);
  CHECK(ok);
  sess = session_append_message(std::move(branched), {.role = "assistant", .content = {{.type = "text", .text = "reply2"}}, .timestamp = 3});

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
  req.model = {"claude-sonnet-4-5-20250929", "Claude", "anthropic-messages", "anthropic", "", true, {"text"}, 200000, 16384, {}, {}};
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

    TranscriptItem read_item;
    read_item.role = "tool";
    read_item.tool_name = "read";
    read_item.tool_arg = "src/main.cpp";
    read_item.tool_range = ":1-50";
    const std::string read_out = render_element_to_string(render_tool_execution(read_item, dark, false), 80, 6);
    CHECK(read_out.find("read src/main.cpp:1-50") != std::string::npos);
  }

  SUBCASE("Editor working spinner in top border and footer") {
    const std::string ed_working = render_element_to_string(
        render_editor_box(ftxui::text("hello"), dark, ThinkingLevel::High, false, true, 0, ""),
        80, 4);
    CHECK(ed_working.find("⠋ Working... (esc to interrupt)") != std::string::npos);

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
  }

  SUBCASE("Model selector panel and inline file autocomplete") {
    PickerView pv;
    pv.hint = "Only showing models from configured providers.";
    pv.items = {
        PickerItem{.value = "anthropic/claude-sonnet-4-5", .primary = "claude-sonnet-4-5", .secondary = "(Claude Sonnet 4.5)", .badge = "[anthropic]", .is_current = true},
        PickerItem{.value = "openai/gpt-5", .primary = "gpt-5", .badge = "[openai]", .is_current = false},
    };
    pv.selected = 0;
    const std::string sel_out = render_element_to_string(render_selector_panel(pv, ftxui::text("sonnet"), dark), 100, 14);
    CHECK(sel_out.find("> sonnet") != std::string::npos);
    CHECK(sel_out.find("→ ✓ claude-sonnet-4-5 (Claude Sonnet 4.5) [anthropic]") != std::string::npos);
    CHECK(sel_out.find("Enter to select · Esc to cancel") != std::string::npos);

    const std::vector<PickerItem> files = {
        PickerItem{.value = "src/main.cpp", .primary = "src/main.cpp"},
        PickerItem{.value = "src/tui/render.cpp", .primary = "src/tui/render.cpp"},
    };
    const std::string ac_out = render_element_to_string(render_inline_autocomplete(files, 1, "No matching files", dark), 80, 5);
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

  SUBCASE("Edit diff with line-number gutters and firstChangedLine") {
    TranscriptItem edit_item;
    edit_item.role = "tool";
    edit_item.tool_name = "edit";
    edit_item.tool_arg = "src/main.cpp";
    edit_item.tool_range = ":10";
    edit_item.text = "@@ -10,2 +10,2 @@\n-old line\n+new line\n ctx";
    const std::string out = render_element_to_string(render_tool_execution(edit_item, dark, false), 80, 10);
    CHECK(out.find("edit src/main.cpp:10") != std::string::npos);
    CHECK(out.find("  10 │ -old line") != std::string::npos);
    CHECK(out.find("  10 │ +new line") != std::string::npos);
    CHECK(out.find("  11 │  ctx") != std::string::npos);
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
        render_editor_box(ftxui::text("a\nb\nc"), dark, ThinkingLevel::Low, false, false, 0, "", 3),
        80, 5);
    CHECK(overflow.find("↑ 3 more") != std::string::npos);

    const std::vector<PickerItem> skills = {
        PickerItem{.value = "/skill:demo", .primary = "/skill:demo", .secondary = "Line one\nLine two with a very long description that should be truncated cleanly"},
    };
    const std::string sk_out = render_element_to_string(render_inline_autocomplete(skills, 0, "No matching commands", dark), 100, 3);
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
    const auto opts = parse_cli_args({"--provider", "anthropic", "--model", "claude-sonnet-4-5", "--api-key", "sk-123"}, def_dir);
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
