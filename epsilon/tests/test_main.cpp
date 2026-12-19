#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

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
