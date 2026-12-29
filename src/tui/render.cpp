#include "tui/render.hpp"
#include "core/json_util.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <memory>
#include <sstream>
#include <system_error>
#include <utility>

#include <ftxui/dom/node.hpp>
#include <ftxui/screen/screen.hpp>
#include <ftxui/screen/string.hpp>

namespace {

constexpr std::array<std::string_view, 10> SPINNER_FRAMES = {"⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"};

std::vector<std::string> split_lines(std::string_view text) {
  std::vector<std::string> lines;
  std::size_t start = 0;
  while (start <= text.size()) {
    const std::size_t nl = text.find('\n', start);
    if (nl == std::string_view::npos) {
      std::string line(text.substr(start));
      if (!line.empty() && line.back() == '\r') line.pop_back();
      lines.push_back(std::move(line));
      break;
    }
    std::string line(text.substr(start, nl - start));
    if (!line.empty() && line.back() == '\r') line.pop_back();
    lines.push_back(std::move(line));
    start = nl + 1;
  }
  return lines;
}

bool is_horizontal_rule(std::string_view line) {
  const std::string trimmed = trim_str(std::string(line));
  if (trimmed.size() < 3) return false;
  const char ch = trimmed.front();
  if (ch != '-' && ch != '*' && ch != '_') return false;
  return std::all_of(trimmed.begin(), trimmed.end(), [ch](char c) { return c == ch || c == ' '; });
}

std::optional<std::pair<std::string_view, std::string_view>> parse_ordered_list(std::string_view line) {
  std::size_t i = 0;
  while (i < line.size() && std::isdigit(static_cast<unsigned char>(line[i]))) ++i;
  if (i == 0 || i + 1 >= line.size()) return std::nullopt;
  if (line[i] != '.' || line[i + 1] != ' ') return std::nullopt;
  return std::pair{line.substr(0, i + 2), line.substr(i + 2)};
}

std::size_t count_heading_hashes(std::string_view line) {
  std::size_t count = 0;
  while (count < line.size() && line[count] == '#') ++count;
  if (count > 0 && count <= 6 && count < line.size() && line[count] == ' ') return count;
  return 0;
}

std::string replace_tabs(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (char c : text) {
    if (c == '\r') continue;
    if (c == '\t') out.append("   ");
    else out.push_back(c);
  }
  return out;
}

void trim_trailing_empty_lines(std::vector<std::string>& lines) {
  while (!lines.empty() && lines.back().empty()) {
    lines.pop_back();
  }
}

ftxui::Element render_tool_title_line(const TranscriptItem& item, const Theme& theme) {
  const auto title_col = to_ftxui_color(theme, "toolTitle");
  const auto accent_col = to_ftxui_color(theme, "accent");
  const auto output_col = to_ftxui_color(theme, "toolOutput");
  const auto muted_col = to_ftxui_color(theme, "muted");
  const auto warn_col = to_ftxui_color(theme, "warning");

  if (item.tool_name == "bash") {
    const std::string cmd_disp = item.tool_arg.empty() ? "..." : item.tool_arg;
    return ftxui::paragraph("$ " + cmd_disp) | ftxui::bold | ftxui::color(title_col);
  }
  if (item.tool_name == "read") {
    ftxui::Elements parts = {
        ftxui::text("read") | ftxui::bold | ftxui::color(title_col),
        ftxui::text(" "),
    };
    if (!item.tool_arg.empty()) {
      parts.push_back(ftxui::text(item.tool_arg) | ftxui::color(accent_col));
    } else {
      parts.push_back(ftxui::text("...") | ftxui::color(output_col));
    }
    if (!item.tool_range.empty()) {
      parts.push_back(ftxui::text(item.tool_range) | ftxui::color(warn_col));
    }
    return ftxui::hbox(std::move(parts));
  }
  if (item.tool_name == "edit" || item.tool_name == "write") {
    ftxui::Elements parts = {
        ftxui::text(item.tool_name) | ftxui::bold | ftxui::color(title_col),
        ftxui::text(" "),
    };
    if (!item.tool_arg.empty()) {
      parts.push_back(ftxui::text(item.tool_arg) | ftxui::color(accent_col));
    } else {
      parts.push_back(ftxui::text("...") | ftxui::color(output_col));
    }
    if (item.tool_name == "edit" && !item.tool_range.empty()) {
      parts.push_back(ftxui::text(item.tool_range) | ftxui::color(warn_col));
    }
    return ftxui::hbox(std::move(parts));
  }
  if (item.tool_name == "ls") {
    const std::string path_disp = item.tool_arg.empty() ? "." : item.tool_arg;
    ftxui::Elements parts = {
        ftxui::text("ls") | ftxui::bold | ftxui::color(title_col),
        ftxui::text(" "),
        ftxui::text(path_disp) | ftxui::color(accent_col),
    };
    if (!item.tool_range.empty()) {
      parts.push_back(ftxui::text(item.tool_range) | ftxui::color(output_col));
    }
    return ftxui::hbox(std::move(parts));
  }
  if (item.tool_name == "find" || item.tool_name == "grep") {
    ftxui::Elements parts = {
        ftxui::text(item.tool_name) | ftxui::bold | ftxui::color(title_col),
    };
    if (!item.tool_arg.empty()) {
      const std::string pat_disp = (item.tool_name == "grep") ? ("/" + item.tool_arg + "/") : item.tool_arg;
      parts.push_back(ftxui::text(" " + pat_disp) | ftxui::color(accent_col));
    }
    if (!item.tool_range.empty()) {
      parts.push_back(ftxui::text(item.tool_range) | ftxui::color(output_col));
    }
    return ftxui::hbox(std::move(parts));
  }
  if (!item.tool_name.empty()) {
    ftxui::Elements parts = {
        ftxui::text(item.tool_name) | ftxui::bold | ftxui::color(title_col),
    };
    if (!item.tool_arg.empty()) {
      parts.push_back(ftxui::text(" " + item.tool_arg) | ftxui::color(muted_col));
    }
    return ftxui::hbox(std::move(parts));
  }
  return ftxui::text(item.title) | ftxui::bold | ftxui::color(title_col);
}

ftxui::Element render_tool_output_line(std::string_view line, std::string_view tool_name, std::string_view tool_arg,
                                       const Theme& theme) {
  if (tool_name == "edit") {
    if (line.starts_with('+') && !line.starts_with("+++")) {
      return ftxui::text(std::string(line)) | ftxui::color(to_ftxui_color(theme, "toolDiffAdded"));
    }
    if (line.starts_with('-') && !line.starts_with("---")) {
      return ftxui::text(std::string(line)) | ftxui::color(to_ftxui_color(theme, "toolDiffRemoved"));
    }
    if (line.starts_with("@@")) {
      return ftxui::text(std::string(line)) | ftxui::color(to_ftxui_color(theme, "toolDiffContext"));
    }
  }
  if (tool_name == "write" || tool_name == "read") {
    const std::string lang = language_from_path(tool_arg);
    if (!lang.empty()) {
      return render_syntax_line(line, lang, theme);
    }
  }
  if (line.empty()) return ftxui::text("");
  return ftxui::paragraph(std::string(line)) | ftxui::color(to_ftxui_color(theme, "toolOutput"));
}

bool is_syntax_keyword(std::string_view word) {
  static constexpr std::array<std::string_view, 52> KEYWORDS = {
      "auto",   "await",     "async",     "bool",    "break",   "case",  "catch", "char",      "class",
      "const",  "constexpr", "continue",  "default", "def",     "defer", "do",    "double",    "elif",
      "else",   "enum",      "export",    "false",   "finally", "float", "fn",    "for",       "from",
      "func",   "function",  "if",        "impl",    "import",  "in",    "int",   "interface", "let",
      "match",  "mut",       "namespace", "nil",     "none",    "None",  "null",  "nullptr",   "pub",
      "return", "struct",    "switch",    "true",    "try",     "type",  "void",
  };
  return std::find(KEYWORDS.begin(), KEYWORDS.end(), word) != KEYWORDS.end();
}

} // namespace

std::string language_from_path(std::string_view path) {
  const auto dot = path.rfind('.');
  if (dot == std::string_view::npos) return "";
  const std::string ext = to_lower_str(std::string(path.substr(dot)));
  if (ext == ".cpp" || ext == ".cc" || ext == ".cxx" || ext == ".hpp" || ext == ".h" || ext == ".c") return "cpp";
  if (ext == ".ts" || ext == ".tsx") return "ts";
  if (ext == ".js" || ext == ".jsx" || ext == ".mjs") return "js";
  if (ext == ".py") return "py";
  if (ext == ".rs") return "rs";
  if (ext == ".go") return "go";
  if (ext == ".sh" || ext == ".bash" || ext == ".zsh") return "sh";
  if (ext == ".json") return "json";
  if (ext == ".yaml" || ext == ".yml") return "yaml";
  if (ext == ".md") return "md";
  return "";
}

ftxui::Element render_syntax_line(std::string_view line, std::string_view lang, const Theme& theme) {
  if (line.empty()) return ftxui::text("");
  if (lang.empty()) {
    return ftxui::text(std::string(line)) | ftxui::color(to_ftxui_color(theme, "mdCodeBlock"));
  }

  const auto text_col = to_ftxui_color(theme, "text");
  const auto kw_col = to_ftxui_color(theme, "syntaxKeyword");
  const auto fn_col = to_ftxui_color(theme, "syntaxFunction");
  const auto str_col = to_ftxui_color(theme, "syntaxString");
  const auto num_col = to_ftxui_color(theme, "syntaxNumber");
  const auto type_col = to_ftxui_color(theme, "syntaxType");
  const auto cmt_col = to_ftxui_color(theme, "syntaxComment");
  const auto op_col = to_ftxui_color(theme, "syntaxOperator");

  const bool hash_comment = (lang == "py" || lang == "sh" || lang == "bash" || lang == "zsh" || lang == "yaml");
  ftxui::Elements tokens;
  std::size_t i = 0;

  while (i < line.size()) {
    if ((i + 1 < line.size() && line[i] == '/' && line[i + 1] == '/') || (hash_comment && line[i] == '#')) {
      tokens.push_back(ftxui::text(std::string(line.substr(i))) | ftxui::color(cmt_col));
      break;
    }
    if (line[i] == '"' || line[i] == '\'' || line[i] == '`') {
      const char quote = line[i];
      std::size_t j = i + 1;
      while (j < line.size()) {
        if (line[j] == '\\' && j + 1 < line.size()) {
          j += 2;
          continue;
        }
        if (line[j] == quote) {
          ++j;
          break;
        }
        ++j;
      }
      tokens.push_back(ftxui::text(std::string(line.substr(i, j - i))) | ftxui::color(str_col));
      i = j;
      continue;
    }
    if (std::isdigit(static_cast<unsigned char>(line[i]))) {
      std::size_t j = i;
      while (j < line.size() && (std::isalnum(static_cast<unsigned char>(line[j])) || line[j] == '.' || line[j] == '_'))
        ++j;
      tokens.push_back(ftxui::text(std::string(line.substr(i, j - i))) | ftxui::color(num_col));
      i = j;
      continue;
    }
    if (std::isalpha(static_cast<unsigned char>(line[i])) || line[i] == '_') {
      std::size_t j = i;
      while (j < line.size() && (std::isalnum(static_cast<unsigned char>(line[j])) || line[j] == '_')) ++j;
      const std::string_view word = line.substr(i, j - i);
      ftxui::Color col = text_col;
      if (is_syntax_keyword(word)) col = kw_col;
      else if (j < line.size() && line[j] == '(') col = fn_col;
      else if (std::isupper(static_cast<unsigned char>(word.front())) || word.ends_with("_t")) col = type_col;
      tokens.push_back(ftxui::text(std::string(word)) | ftxui::color(col));
      i = j;
      continue;
    }
    if (std::isspace(static_cast<unsigned char>(line[i]))) {
      std::size_t j = i;
      while (j < line.size() && std::isspace(static_cast<unsigned char>(line[j]))) ++j;
      tokens.push_back(ftxui::text(std::string(line.substr(i, j - i))));
      i = j;
      continue;
    }
    tokens.push_back(ftxui::text(std::string(1, line[i])) | ftxui::color(op_col));
    ++i;
  }

  return (tokens.size() == 1) ? std::move(tokens.front()) : ftxui::hbox(std::move(tokens));
}

ftxui::Color to_ftxui_color(const Theme& theme, std::string_view token) {
  const RgbColor c = theme_color(theme, std::string(token));
  if (c.is_default) return ftxui::Color::Default;
  return ftxui::Color::RGB(c.r, c.g, c.b);
}

std::string thinking_border_token(ThinkingLevel lvl) {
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

std::string format_tokens_compact(std::int64_t count) {
  const double kilos = static_cast<double>(count) / 1000.0;
  const double millions = static_cast<double>(count) / 1000000.0;
  if (count >= 0 && count < 1000) return std::format("{}", count);
  if (millions >= 10.0 || millions <= -10.0) return std::format("{}M", std::round(millions));
  if (kilos >= -10.0 && kilos < 10.0) return std::format("{:.1f}k", kilos);
  if (kilos < 1000.0) return std::format("{}k", std::round(kilos));
  if (millions >= -10.0 && millions < 10.0) return std::format("{:.1f}M", millions);
  return std::format("{}M", std::round(millions));
}

std::string format_cwd_tilde(std::string_view cwd) {
  const std::string home = home_dir().string();
  if (cwd == home) return "~";
  if (cwd.size() > home.size() && cwd.starts_with(home) && cwd[home.size()] == '/') {
    return "~" + std::string(cwd.substr(home.size()));
  }
  return std::string(cwd);
}

std::string shorten_path_for_tool(std::string_view raw_path, std::string_view cwd) {
  if (raw_path.empty()) return "";
  std::error_code ec;
  const std::filesystem::path p(raw_path);
  const std::filesystem::path c(cwd);
  if (p.is_absolute()) {
    const std::filesystem::path rel = std::filesystem::relative(p, c, ec);
    if (!ec && !rel.empty() && !rel.generic_string().starts_with("..")) {
      return rel.generic_string();
    }
  }
  return format_cwd_tilde(raw_path);
}

std::string spinner_glyph(int frame) {
  const std::size_t idx = static_cast<std::size_t>(frame < 0 ? 0 : frame) % SPINNER_FRAMES.size();
  return std::string(SPINNER_FRAMES[idx]);
}

ftxui::Element render_epsilon_logo() {
  const auto coral = ftxui::Color::RGB(228, 138, 122);
  const auto blue = ftxui::Color::RGB(79, 142, 179);
  const auto yellow = ftxui::Color::RGB(234, 182, 93);
  // 5x5 half-block lowercase 'e':
  //   . C C C .
  //   C . . . C
  //   B B B B B
  //   B . . . .
  //   . Y Y Y Y
  return ftxui::vbox({
      ftxui::text("▄▀▀▀▄") | ftxui::color(coral),
      ftxui::text("█▀▀▀▀") | ftxui::color(blue),
      ftxui::text(" ▀▀▀▀") | ftxui::color(yellow),
  });
}

bool supports_epsilon_logo() {
  const char* term_prog = std::getenv("TERM_PROGRAM");
  return !(term_prog && std::string_view(term_prog) == "Apple_Terminal");
}

ftxui::Element render_epsilon_wordmark() {
  const auto coral = ftxui::Color::RGB(228, 138, 122);
  const auto yellow = ftxui::Color::RGB(234, 182, 93);
  return ftxui::hbox({
      ftxui::text("e") | ftxui::bold | ftxui::color(coral),
      ftxui::text("p") | ftxui::bold | ftxui::color(yellow),
  });
}

ftxui::Element render_key_hint(const Theme& theme, std::string_view key, std::string_view desc) {
  return ftxui::hbox({
      ftxui::text(std::string(key)) | ftxui::color(to_ftxui_color(theme, "dim")),
      ftxui::text(" " + std::string(desc)) | ftxui::color(to_ftxui_color(theme, "muted")),
  });
}

ftxui::Element render_header(const Theme& theme, bool expanded, std::string_view version,
                             const HeaderResources& resources) {
  const auto dim_col = to_ftxui_color(theme, "dim");
  const auto muted_col = to_ftxui_color(theme, "muted");
  const auto sep = [&] {
    return ftxui::text(" · ") | ftxui::color(muted_col);
  };
  const bool use_logo = supports_epsilon_logo();

  if (!expanded) {
    ftxui::Element top_block =
        use_logo ? ftxui::hbox({
                       ftxui::text(" "),
                       render_epsilon_logo(),
                       ftxui::text(" "),
                       ftxui::vbox({
                           ftxui::text("v" + std::string(version)) | ftxui::color(dim_col),
                           ftxui::hbox({
                               render_key_hint(theme, "esc", "interrupt"),
                               sep(),
                               render_key_hint(theme, "ctrl+c/ctrl+d", "clear/exit"),
                               sep(),
                               render_key_hint(theme, "/", "commands"),
                               sep(),
                               render_key_hint(theme, "!", "bash"),
                               sep(),
                               render_key_hint(theme, "ctrl+o", "more"),
                           }),
                       }),
                   })
                 : ftxui::vbox({
                       ftxui::hbox({ftxui::text(" "), render_epsilon_wordmark(),
                                    ftxui::text(" v" + std::string(version)) | ftxui::color(dim_col)}),
                       ftxui::hbox({
                           ftxui::text(" "),
                           render_key_hint(theme, "esc", "interrupt"),
                           sep(),
                           render_key_hint(theme, "ctrl+c/ctrl+d", "clear/exit"),
                           sep(),
                           render_key_hint(theme, "/", "commands"),
                           sep(),
                           render_key_hint(theme, "!", "bash"),
                           sep(),
                           render_key_hint(theme, "ctrl+o", "more"),
                       }),
                   });

    return ftxui::vbox({
        ftxui::text(""),
        std::move(top_block),
        ftxui::hbox({
            ftxui::text(" "),
            ftxui::text("Press ctrl+o to show full startup help.") | ftxui::color(dim_col),
        }),
        ftxui::text(""),
        ftxui::hbox({
            ftxui::text(" "),
            ftxui::paragraph(
                "Epsilon can explain its own features and look up its docs. Ask it how to use or extend Epsilon.") |
                ftxui::color(dim_col) | ftxui::flex,
        }),
        ftxui::text(""),
    });
  }

  ftxui::Elements res_parts;
  if (resources.skills > 0)
    res_parts.push_back(ftxui::text("Skills: " + std::to_string(resources.skills)) | ftxui::color(muted_col));
  if (resources.templates > 0) {
    if (!res_parts.empty()) res_parts.push_back(sep());
    res_parts.push_back(ftxui::text("Templates: " + std::to_string(resources.templates)) | ftxui::color(muted_col));
  }
  if (resources.context_files > 0) {
    if (!res_parts.empty()) res_parts.push_back(sep());
    res_parts.push_back(ftxui::text("Context files: " + std::to_string(resources.context_files)) |
                        ftxui::color(muted_col));
  }

  ftxui::Elements expanded_rows = {
      ftxui::text(""),
      use_logo ? ftxui::hbox({
                     ftxui::text(" "),
                     render_epsilon_logo(),
                     ftxui::text(" "),
                     ftxui::vbox({
                         ftxui::text("v" + std::string(version)) | ftxui::color(dim_col),
                         render_key_hint(theme, "esc", "to interrupt"),
                     }),
                 })
               : ftxui::vbox({
                     ftxui::hbox({ftxui::text(" "), render_epsilon_wordmark(),
                                  ftxui::text(" v" + std::string(version)) | ftxui::color(dim_col)}),
                     ftxui::hbox({ftxui::text(" "), render_key_hint(theme, "esc", "to interrupt")}),
                 }),
      ftxui::hbox({ftxui::text(" "), render_key_hint(theme, "ctrl+c", "to clear")}),
      ftxui::hbox({ftxui::text(" "), render_key_hint(theme, "ctrl+c twice", "to exit")}),
      ftxui::hbox({ftxui::text(" "), render_key_hint(theme, "ctrl+d", "to exit (empty)")}),
      ftxui::hbox({ftxui::text(" "), render_key_hint(theme, "shift+tab", "to cycle thinking level")}),
      ftxui::hbox({ftxui::text(" "), render_key_hint(theme, "ctrl+p", "to cycle models")}),
      ftxui::hbox({ftxui::text(" "), render_key_hint(theme, "ctrl+l", "to select model")}),
      ftxui::hbox({ftxui::text(" "), render_key_hint(theme, "ctrl+o", "to expand tools")}),
      ftxui::hbox({ftxui::text(" "), render_key_hint(theme, "ctrl+t", "to expand thinking")}),
      ftxui::hbox({ftxui::text(" "), render_key_hint(theme, "ctrl+g", "for external editor")}),
      ftxui::hbox({ftxui::text(" "), render_key_hint(theme, "/", "for commands")}),
      ftxui::hbox({ftxui::text(" "), render_key_hint(theme, "!", "to run bash")}),
      ftxui::hbox({ftxui::text(" "), render_key_hint(theme, "!!", "to run bash (no context)")}),
      ftxui::hbox({ftxui::text(" "), render_key_hint(theme, "alt+enter", "to queue follow-up")}),
      ftxui::hbox({ftxui::text(" "), render_key_hint(theme, "option+up", "to edit all queued messages")}),
      ftxui::text(""),
      ftxui::hbox({
          ftxui::text(" "),
          ftxui::paragraph(
              "Epsilon can explain its own features and look up its docs. Ask it how to use or extend Epsilon.") |
              ftxui::color(dim_col) | ftxui::flex,
      }),
  };
  if (!res_parts.empty()) {
    expanded_rows.push_back(ftxui::text(""));
    expanded_rows.push_back(ftxui::hbox({ftxui::text(" "), ftxui::hbox(std::move(res_parts))}));
  }
  expanded_rows.push_back(ftxui::text(""));
  return ftxui::vbox(std::move(expanded_rows));
}

std::string render_latex_text(std::string_view expr) {
  static const std::pair<const char*, const char*> cmds[] = {
      {"\\alpha", "α"},      {"\\beta", "β"},    {"\\gamma", "γ"},     {"\\delta", "δ"},  {"\\epsilon", "ε"},
      {"\\theta", "θ"},      {"\\lambda", "λ"},  {"\\mu", "μ"},        {"\\pi", "π"},     {"\\sigma", "σ"},
      {"\\phi", "φ"},        {"\\omega", "ω"},   {"\\Sigma", "Σ"},     {"\\Delta", "Δ"},  {"\\Omega", "Ω"},
      {"\\times", "×"},      {"\\div", "÷"},     {"\\pm", "±"},        {"\\leq", "≤"},    {"\\geq", "≥"},
      {"\\neq", "≠"},        {"\\approx", "≈"},  {"\\infty", "∞"},     {"\\sum", "∑"},    {"\\prod", "∏"},
      {"\\int", "∫"},        {"\\partial", "∂"}, {"\\nabla", "∇"},     {"\\sqrt", "√"},   {"\\in", "∈"},
      {"\\notin", "∉"},      {"\\subset", "⊂"},  {"\\forall", "∀"},    {"\\exists", "∃"}, {"\\Rightarrow", "⇒"},
      {"\\rightarrow", "→"}, {"\\to", "→"},      {"\\leftarrow", "←"}, {"\\cdot", "·"},
  };
  auto sup_char = [](char c) -> const char* {
    switch (c) {
      case '0': return "⁰";
      case '1': return "¹";
      case '2': return "²";
      case '3': return "³";
      case '4': return "⁴";
      case '5': return "⁵";
      case '6': return "⁶";
      case '7': return "⁷";
      case '8': return "⁸";
      case '9': return "⁹";
      case '+': return "⁺";
      case '-': return "⁻";
      case 'n': return "ⁿ";
      case 'i': return "ⁱ";
      default: return nullptr;
    }
  };
  auto sub_char = [](char c) -> const char* {
    switch (c) {
      case '0': return "₀";
      case '1': return "₁";
      case '2': return "₂";
      case '3': return "₃";
      case '4': return "₄";
      case '5': return "₅";
      case '6': return "₆";
      case '7': return "₇";
      case '8': return "₈";
      case '9': return "₉";
      case '+': return "₊";
      case '-': return "₋";
      case 'i': return "ᵢ";
      case 'j': return "ⱼ";
      case 'n': return "ₙ";
      default: return nullptr;
    }
  };

  std::string s(expr);
  // Handle \frac{a}{b}
  std::size_t fp = 0;
  while ((fp = s.find("\\frac{", fp)) != std::string::npos) {
    const std::size_t a_end = s.find('}', fp + 6);
    if (a_end == std::string::npos || a_end + 1 >= s.size() || s[a_end + 1] != '{') break;
    const std::size_t b_end = s.find('}', a_end + 2);
    if (b_end == std::string::npos) break;
    const std::string a = s.substr(fp + 6, a_end - (fp + 6));
    const std::string b = s.substr(a_end + 2, b_end - (a_end + 2));
    const std::string repl = "(" + a + ")/(" + b + ")";
    s.replace(fp, b_end - fp + 1, repl);
    fp += repl.size();
  }
  for (const auto& [cmd, uni] : cmds) {
    std::size_t pos = 0;
    const std::string cstr(cmd);
    while ((pos = s.find(cstr, pos)) != std::string::npos) {
      s.replace(pos, cstr.size(), uni);
      pos += std::string(uni).size();
    }
  }

  std::string out;
  for (std::size_t i = 0; i < s.size(); ++i) {
    if ((s[i] == '^' || s[i] == '_') && i + 1 < s.size()) {
      const bool is_sup = (s[i] == '^');
      if (s[i + 1] == '{') {
        const std::size_t end = s.find('}', i + 2);
        if (end != std::string::npos) {
          bool all_mapped = true;
          std::string mapped;
          for (std::size_t k = i + 2; k < end; ++k) {
            const char* m = is_sup ? sup_char(s[k]) : sub_char(s[k]);
            if (!m) {
              all_mapped = false;
              break;
            }
            mapped += m;
          }
          if (all_mapped) {
            out += mapped;
            i = end;
            continue;
          }
        }
      } else {
        if (const char* m = is_sup ? sup_char(s[i + 1]) : sub_char(s[i + 1])) {
          out += m;
          ++i;
          continue;
        }
      }
    }
    if (s[i] != '{' && s[i] != '}') out.push_back(s[i]);
  }
  return out;
}

std::vector<std::string> render_mermaid_ascii(std::string_view src) {
  const auto lines = split_lines(src);
  std::vector<std::string> out;
  auto parse_node = [](std::string raw) -> std::pair<std::string, std::string> {
    raw = trim_str(raw);
    for (const auto [open, close] : std::array<std::pair<char, char>, 3>{{{'[', ']'}, {'(', ')'}, {'{', '}'}}}) {
      const std::size_t p = raw.find(open);
      const std::size_t q = raw.rfind(close);
      if (p != std::string::npos && q != std::string::npos && q > p) {
        return {trim_str(raw.substr(0, p)), trim_str(raw.substr(p + 1, q - p - 1))};
      }
    }
    return {raw, raw};
  };

  struct Edge {
    std::string from, label, to;
  };
  std::vector<Edge> edges;
  for (const auto& raw_line : lines) {
    const std::string line = trim_str(raw_line);
    if (line.empty() || line.starts_with("%%") || line.starts_with("flowchart") || line.starts_with("graph") ||
        line.starts_with("sequenceDiagram")) {
      continue;
    }
    for (const char* arrow : {"-->", "-.->", "==>", "->>", "-->>"}) {
      const std::size_t ap = line.find(arrow);
      if (ap != std::string::npos) {
        std::string lhs = trim_str(line.substr(0, ap));
        std::string rhs = trim_str(line.substr(ap + std::string(arrow).size()));
        std::string lbl;
        if (rhs.starts_with("|")) {
          const std::size_t e2 = rhs.find('|', 1);
          if (e2 != std::string::npos) {
            lbl = trim_str(rhs.substr(1, e2 - 1));
            rhs = trim_str(rhs.substr(e2 + 1));
          }
        } else if (const std::size_t col = rhs.find(':');
                   col != std::string::npos && std::string(arrow).find(">>") != std::string::npos) {
          lbl = trim_str(rhs.substr(col + 1));
          rhs = trim_str(rhs.substr(0, col));
        }
        const auto [f_id, f_lbl] = parse_node(lhs);
        const auto [t_id, t_lbl] = parse_node(rhs);
        edges.push_back({f_lbl.empty() ? f_id : f_lbl, lbl, t_lbl.empty() ? t_id : t_lbl});
        break;
      }
    }
  }

  if (edges.empty()) {
    out.push_back("┌─ mermaid ─────────────────────────┐");
    for (const auto& l : lines) {
      if (!trim_str(l).empty()) out.push_back("│ " + l);
    }
    out.push_back("└───────────────────────────────────┘");
    return out;
  }

  for (const auto& e : edges) {
    const std::string arrow = e.label.empty() ? " ──▶ " : (" ──(" + e.label + ")──▶ ");
    out.push_back("[" + e.from + "]" + arrow + "[" + e.to + "]");
  }
  return out;
}

ftxui::Element render_inline_markdown(std::string_view line, const Theme& theme, std::string_view base_color_token) {
  if (line.empty()) return ftxui::text("");

  const auto base_col = to_ftxui_color(theme, base_color_token);
  const auto code_col = to_ftxui_color(theme, "mdCode");
  const auto link_col = to_ftxui_color(theme, "mdLink");
  const auto url_col = to_ftxui_color(theme, "mdLinkUrl");

  ftxui::Elements spans;
  std::size_t pos = 0;

  auto push_span = [&](std::string_view sv, ftxui::Decorator dec) {
    std::size_t s = 0;
    while (s < sv.size()) {
      std::size_t e = s;
      while (e < sv.size() && sv[e] != ' ') ++e;
      while (e < sv.size() && sv[e] == ' ') ++e;
      spans.push_back(ftxui::text(std::string(sv.substr(s, e - s))) | dec);
      s = e;
    }
  };

  auto flush_plain = [&](std::size_t end) {
    if (end > pos) {
      push_span(line.substr(pos, end - pos), ftxui::color(base_col));
      pos = end;
    }
  };

  std::size_t i = 0;
  while (i < line.size()) {
    if (line[i] == '`') {
      const std::size_t close = line.find('`', i + 1);
      if (close != std::string_view::npos) {
        flush_plain(i);
        push_span(line.substr(i + 1, close - i - 1), ftxui::color(code_col));
        i = close + 1;
        pos = i;
        continue;
      }
    }
    if (line[i] == '$' && (i + 1 < line.size() && line[i + 1] != '$')) {
      const std::size_t close = line.find('$', i + 1);
      if (close != std::string_view::npos && close > i + 1) {
        flush_plain(i);
        push_span(render_latex_text(line.substr(i + 1, close - i - 1)), ftxui::color(code_col));
        i = close + 1;
        pos = i;
        continue;
      }
    }
    if (i + 1 < line.size() && line[i] == '*' && line[i + 1] == '*') {
      const std::size_t close = line.find("**", i + 2);
      if (close != std::string_view::npos) {
        flush_plain(i);
        push_span(line.substr(i + 2, close - i - 2), ftxui::bold | ftxui::color(base_col));
        i = close + 2;
        pos = i;
        continue;
      }
    }
    if (line[i] == '*' && (i + 1 >= line.size() || line[i + 1] != '*')) {
      const std::size_t close = line.find('*', i + 1);
      if (close != std::string_view::npos && close > i + 1) {
        flush_plain(i);
        push_span(line.substr(i + 1, close - i - 1), ftxui::dim | ftxui::color(base_col));
        i = close + 1;
        pos = i;
        continue;
      }
    }
    if (line[i] == '[') {
      const std::size_t mid = line.find("](", i + 1);
      if (mid != std::string_view::npos) {
        const std::size_t close = line.find(')', mid + 2);
        if (close != std::string_view::npos) {
          flush_plain(i);
          const std::string_view label = line.substr(i + 1, mid - i - 1);
          const std::string_view url = line.substr(mid + 2, close - mid - 2);
          push_span(label, ftxui::underlined | ftxui::color(link_col));
          spans.push_back(ftxui::text(" ") | ftxui::color(url_col));
          push_span("(" + std::string(url) + ")", ftxui::color(url_col));
          i = close + 1;
          pos = i;
          continue;
        }
      }
    }
    ++i;
  }
  flush_plain(line.size());

  if (spans.empty()) return ftxui::text("");
  if (spans.size() == 1) return std::move(spans.front());
  ftxui::FlexboxConfig cfg;
  cfg.wrap = ftxui::FlexboxConfig::Wrap::Wrap;
  return ftxui::flexbox(std::move(spans), cfg);
}

std::vector<std::string> parse_table_row(std::string_view line) {
  std::vector<std::string> cells;
  std::string trimmed = trim_str(std::string(line));
  if (trimmed.empty() || trimmed.front() != '|') return cells;
  if (trimmed.size() > 1 && trimmed.back() == '|') trimmed.pop_back();
  std::size_t pos = 1;
  while (pos <= trimmed.size()) {
    const std::size_t bar = trimmed.find('|', pos);
    if (bar == std::string::npos) {
      cells.push_back(trim_str(trimmed.substr(pos)));
      break;
    }
    cells.push_back(trim_str(trimmed.substr(pos, bar - pos)));
    pos = bar + 1;
  }
  return cells;
}

bool is_table_separator_row(std::string_view line) {
  const auto cells = parse_table_row(line);
  return !cells.empty() && std::ranges::all_of(cells, [](const auto& c) {
    if (c.empty()) return false;
    bool has_dash = false;
    for (char ch : c) {
      if (ch == '-') has_dash = true;
      else if (ch != ':' && ch != ' ') return false;
    }
    return has_dash;
  });
}

std::string repeat_utf8(std::string_view s, std::size_t count) {
  std::string out;
  out.reserve(s.size() * count);
  for (std::size_t i = 0; i < count; ++i) out.append(s);
  return out;
}

ftxui::Element render_markdown_table(const std::vector<std::vector<std::string>>& rows, const Theme& theme,
                                     std::string_view base_color_token) {
  if (rows.empty()) return ftxui::emptyElement();
  std::size_t cols = 0;
  for (const auto& r : rows) cols = std::max(cols, r.size());
  if (cols == 0) return ftxui::emptyElement();

  std::vector<std::size_t> widths(cols, 1);
  for (const auto& r : rows) {
    for (std::size_t c = 0; c < r.size(); ++c) {
      widths[c] = std::max(widths[c], r[c].size());
    }
  }

  const auto border_col = to_ftxui_color(theme, "mdCodeBlockBorder");
  const auto head_col = to_ftxui_color(theme, "mdHeading");
  const auto text_col = to_ftxui_color(theme, base_color_token);

  auto make_border = [&](std::string_view left, std::string_view mid, std::string_view right) {
    std::string s(left);
    for (std::size_t c = 0; c < cols; ++c) {
      s += repeat_utf8("─", widths[c] + 2);
      s += (c + 1 < cols) ? mid : right;
    }
    return ftxui::text(std::move(s)) | ftxui::color(border_col);
  };

  ftxui::Elements out;
  out.push_back(make_border("┌", "┬", "┐"));
  for (std::size_t r_idx = 0; r_idx < rows.size(); ++r_idx) {
    ftxui::Elements line_els;
    line_els.push_back(ftxui::text("│") | ftxui::color(border_col));
    for (std::size_t c = 0; c < cols; ++c) {
      const std::string cell = (c < rows[r_idx].size()) ? rows[r_idx][c] : "";
      const std::size_t pad = (widths[c] > cell.size()) ? (widths[c] - cell.size()) : 0;
      auto cell_el = ftxui::text(" " + cell + std::string(pad + 1, ' '));
      if (r_idx == 0) cell_el = cell_el | ftxui::bold | ftxui::color(head_col);
      else cell_el = cell_el | ftxui::color(text_col);
      line_els.push_back(std::move(cell_el));
      line_els.push_back(ftxui::text("│") | ftxui::color(border_col));
    }
    out.push_back(ftxui::hbox(std::move(line_els)));
    if (r_idx == 0 && rows.size() > 1) {
      out.push_back(make_border("├", "┼", "┤"));
    }
  }
  out.push_back(make_border("└", "┴", "┘"));
  return ftxui::vbox(std::move(out));
}

ftxui::Element render_markdown(std::string_view text, const Theme& theme, std::string_view base_color_token) {
  const auto lines = split_lines(text);
  ftxui::Elements out;
  bool in_code_block = false;
  bool in_math_block = false;
  std::string code_lang;
  std::string mermaid_buf;
  std::string math_buf;

  for (std::size_t idx = 0; idx < lines.size(); ++idx) {
    const std::string& line = lines[idx];
    const std::string_view sv(line);
    if (!in_code_block && trim_str(line) == "$$") {
      in_math_block = !in_math_block;
      if (!in_math_block && !math_buf.empty()) {
        out.push_back(ftxui::text("  " + render_latex_text(trim_str(math_buf))) |
                      ftxui::color(to_ftxui_color(theme, "mdCode")));
        math_buf.clear();
      }
      continue;
    }
    if (in_math_block) {
      if (!math_buf.empty()) math_buf += ' ';
      math_buf += line;
      continue;
    }
    if (sv.starts_with("```")) {
      in_code_block = !in_code_block;
      if (in_code_block) {
        code_lang = to_lower_str(trim_str(std::string(sv.substr(3))));
        mermaid_buf.clear();
        if (code_lang != "mermaid") {
          out.push_back(ftxui::text(line) | ftxui::color(to_ftxui_color(theme, "mdCodeBlockBorder")));
        }
      } else {
        if (code_lang == "mermaid") {
          for (const auto& ml : render_mermaid_ascii(mermaid_buf)) {
            out.push_back(ftxui::text("  " + ml) | ftxui::color(to_ftxui_color(theme, "accent")));
          }
          mermaid_buf.clear();
        } else {
          out.push_back(ftxui::text(line) | ftxui::color(to_ftxui_color(theme, "mdCodeBlockBorder")));
        }
        code_lang.clear();
      }
      continue;
    }
    if (in_code_block) {
      if (code_lang == "mermaid") {
        mermaid_buf += line + "\n";
      } else {
        out.push_back(ftxui::hbox({ftxui::text("  "), render_syntax_line(sv, code_lang, theme)}));
      }
      continue;
    }
    if (idx + 1 < lines.size() && is_table_separator_row(lines[idx + 1])) {
      const auto header_cells = parse_table_row(sv);
      if (!header_cells.empty()) {
        std::vector<std::vector<std::string>> table_rows;
        table_rows.push_back(header_cells);
        idx += 2;
        while (idx < lines.size()) {
          const auto row_cells = parse_table_row(lines[idx]);
          if (row_cells.empty()) {
            --idx;
            break;
          }
          table_rows.push_back(row_cells);
          ++idx;
        }
        out.push_back(render_markdown_table(table_rows, theme, base_color_token));
        continue;
      }
    }
    if (const std::size_t h = count_heading_hashes(sv); h > 0) {
      out.push_back(ftxui::paragraph(std::string(sv.substr(h + 1))) | ftxui::bold |
                    ftxui::color(to_ftxui_color(theme, "mdHeading")));
      continue;
    }
    if (is_horizontal_rule(sv)) {
      out.push_back(ftxui::separatorLight() | ftxui::color(to_ftxui_color(theme, "mdHr")));
      continue;
    }
    if (sv.starts_with("> ")) {
      out.push_back(ftxui::hbox({
          ftxui::text("│ ") | ftxui::color(to_ftxui_color(theme, "mdQuoteBorder")),
          render_inline_markdown(sv.substr(2), theme, "mdQuote") | ftxui::flex,
      }));
      continue;
    }
    // Unordered list (supports indentation for nested lists)
    {
      std::size_t indent = 0;
      while (indent < sv.size() && sv[indent] == ' ') ++indent;
      const std::string_view rest = sv.substr(indent);
      if (rest.starts_with("- ") || rest.starts_with("* ")) {
        const std::size_t level = indent / 2;
        const std::string_view bullet = (level == 0) ? "• " : ((level == 1) ? "◦ " : "▪ ");
        out.push_back(ftxui::hbox({
            ftxui::text(std::string(indent, ' ') + std::string(bullet)) |
                ftxui::color(to_ftxui_color(theme, "mdListBullet")),
            render_inline_markdown(rest.substr(2), theme, base_color_token) | ftxui::flex,
        }));
        continue;
      }
      if (const auto ol = parse_ordered_list(rest)) {
        out.push_back(ftxui::hbox({
            ftxui::text(std::string(indent, ' ') + std::string(ol->first)) |
                ftxui::color(to_ftxui_color(theme, "mdListBullet")),
            render_inline_markdown(ol->second, theme, base_color_token) | ftxui::flex,
        }));
        continue;
      }
    }
    if (sv.find('`') != std::string_view::npos || sv.find('*') != std::string_view::npos ||
        sv.find('[') != std::string_view::npos || sv.find('$') != std::string_view::npos) {
      out.push_back(render_inline_markdown(sv, theme, base_color_token));
    } else {
      out.push_back(ftxui::paragraph(line) | ftxui::color(to_ftxui_color(theme, base_color_token)));
    }
  }

  if (out.empty()) out.push_back(ftxui::text(""));
  return ftxui::vbox(std::move(out));
}

ftxui::Element render_user_message(const TranscriptItem& item, const Theme& theme) {
  return ftxui::vbox({
             ftxui::text(""),
             ftxui::hbox({
                 ftxui::text(" "),
                 render_markdown(item.text, theme, "userMessageText") | ftxui::flex,
                 ftxui::text(" "),
             }),
             ftxui::text(""),
         }) |
         ftxui::bgcolor(to_ftxui_color(theme, "userMessageBg"));
}

namespace {

std::string format_tokens_commas(std::int64_t count) {
  const bool neg = count < 0;
  const std::string digits = neg ? std::to_string(count).substr(1) : std::to_string(count);
  std::string out;
  out.reserve(digits.size() + digits.size() / 3 + (neg ? 1 : 0));
  if (neg) out.push_back('-');
  for (std::size_t i = 0; i < digits.size(); ++i) {
    if (i > 0 && (digits.size() - i) % 3 == 0) out.push_back(',');
    out.push_back(digits[i]);
  }
  return out;
}

ftxui::Element render_custom_box(ftxui::Elements body_rows, const Theme& theme) {
  return ftxui::vbox({
             ftxui::text(""),
             ftxui::hbox({
                 ftxui::text(" "),
                 ftxui::vbox(std::move(body_rows)) | ftxui::flex,
                 ftxui::text(" "),
             }),
             ftxui::text(""),
         }) |
         ftxui::bgcolor(to_ftxui_color(theme, "customMessageBg"));
}

} // namespace

ftxui::Element render_skill_message(const TranscriptItem& item, const Theme& theme, bool expand_skills) {
  ftxui::Elements body_rows;
  body_rows.push_back(ftxui::hbox({
      ftxui::text("[skill]") | ftxui::bold | ftxui::color(to_ftxui_color(theme, "customMessageLabel")),
      ftxui::text(" " + item.title) | ftxui::color(to_ftxui_color(theme, "customMessageText")),
      ftxui::text(expand_skills ? " (ctrl+o to collapse)" : " (ctrl+o to expand)") |
          ftxui::color(to_ftxui_color(theme, "dim")),
  }));
  if (expand_skills && !item.text.empty()) {
    body_rows.push_back(ftxui::text(""));
    body_rows.push_back(render_markdown(item.text, theme, "customMessageText"));
  }
  return render_custom_box(std::move(body_rows), theme);
}

ftxui::Element render_compaction_message(const TranscriptItem& item, const Theme& theme, bool expand_compaction) {
  const std::string summary_prefix = (item.tokens_before > 0)
                                         ? ("Compacted from " + format_tokens_commas(item.tokens_before) + " tokens ")
                                         : "Context compacted ";
  ftxui::Elements body_rows;
  body_rows.push_back(ftxui::text("[compaction]") | ftxui::bold |
                      ftxui::color(to_ftxui_color(theme, "customMessageLabel")));
  body_rows.push_back(ftxui::text(""));
  body_rows.push_back(ftxui::hbox({
      ftxui::text(summary_prefix) | ftxui::color(to_ftxui_color(theme, "customMessageText")),
      ftxui::text(expand_compaction ? "(ctrl+o to collapse)" : "(ctrl+o to expand)") |
          ftxui::color(to_ftxui_color(theme, "dim")),
  }));
  if (expand_compaction && !item.text.empty()) {
    body_rows.push_back(ftxui::text(""));
    body_rows.push_back(render_markdown(item.text, theme, "customMessageText"));
  }
  return render_custom_box(std::move(body_rows), theme);
}

ThinkingPreview truncate_thinking_preview(std::string_view thinking, bool expand_thinking, std::size_t max_lines,
                                          std::size_t max_chars) {
  if (expand_thinking || thinking.empty()) {
    return {std::string(thinking), false, 0};
  }
  const auto lines = split_lines(thinking);
  std::string out;
  bool truncated = false;
  std::size_t shown_lines = 0;

  for (std::size_t i = 0; i < lines.size() && i < max_lines; ++i) {
    const std::size_t sep = (i > 0) ? 1 : 0;
    if (out.size() + sep + lines[i].size() <= max_chars) {
      if (sep) out.push_back('\n');
      out += lines[i];
      shown_lines = i + 1;
      continue;
    }
    std::size_t budget = (max_chars > out.size()) ? (max_chars - out.size()) : 0;
    if (sep && budget > 0) {
      out.push_back('\n');
      --budget;
    }
    std::size_t take = std::min(budget, lines[i].size());
    while (take > 0 && (static_cast<unsigned char>(lines[i][take]) & 0xC0) == 0x80) {
      --take;
    }
    out.append(lines[i].substr(0, take));
    shown_lines = i + 1;
    truncated = true;
    break;
  }

  if (!truncated && lines.size() > max_lines) {
    truncated = true;
  }
  const std::size_t remaining = (lines.size() > shown_lines) ? (lines.size() - shown_lines) : 0;
  if (truncated) {
    out += "...";
  }
  return {std::move(out), truncated, remaining};
}

static void append_thinking_elements(ftxui::Elements& parts, std::string_view thinking, const Theme& theme,
                                     bool show_thinking, bool expand_thinking) {
  const auto think_col = to_ftxui_color(theme, "thinkingText");
  if (!show_thinking) {
    parts.push_back(ftxui::text("Thinking...") | ftxui::dim | ftxui::color(think_col));
    return;
  }
  const ThinkingPreview preview = truncate_thinking_preview(thinking, expand_thinking);
  parts.push_back(ftxui::paragraph(preview.text) | ftxui::dim | ftxui::color(think_col));
  if (preview.truncated) {
    const std::string prefix =
        preview.remaining_lines > 0 ? ("... (" + std::to_string(preview.remaining_lines) + " more lines, ") : "... (";
    parts.push_back(ftxui::hbox({
        ftxui::text(prefix) | ftxui::color(to_ftxui_color(theme, "muted")),
        render_key_hint(theme, "ctrl+o", "to expand"),
        ftxui::text(")") | ftxui::color(to_ftxui_color(theme, "muted")),
    }));
  }
}

ftxui::Element render_assistant_message(const TranscriptItem& item, const Theme& theme, bool show_thinking,
                                        bool expand_thinking) {
  ftxui::Elements parts;
  if (!item.thinking.empty()) {
    append_thinking_elements(parts, item.thinking, theme, show_thinking, expand_thinking);
    if (!item.text.empty()) parts.push_back(ftxui::text(""));
  }
  if (!item.text.empty()) {
    if (item.is_error) {
      parts.push_back(ftxui::paragraph(item.text) | ftxui::color(to_ftxui_color(theme, "error")));
    } else {
      parts.push_back(render_markdown(item.text, theme, "text"));
    }
  }
  if (parts.empty()) parts.push_back(ftxui::text(""));
  return ftxui::hbox({
      ftxui::text(" "),
      ftxui::vbox(std::move(parts)) | ftxui::flex,
      ftxui::text(" "),
  });
}

ftxui::Elements render_diff_lines(const std::vector<std::string>& lines, const Theme& theme) {
  const auto add_col = to_ftxui_color(theme, "toolDiffAdded");
  const auto rem_col = to_ftxui_color(theme, "toolDiffRemoved");
  const auto ctx_col = to_ftxui_color(theme, "toolDiffContext");
  const auto dim_col = to_ftxui_color(theme, "dim");

  int old_ln = 1;
  int new_ln = 1;
  ftxui::Elements out;

  auto parse_ln = [](std::string_view text, int& value) {
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) text.remove_prefix(1);
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    return ec == std::errc{} && ptr != text.data();
  };
  auto fmt_ln = [](std::string_view prefix, int n) {
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%.*s%4d ", static_cast<int>(prefix.size()), prefix.data(), n);
    return std::string(buf);
  };

  for (const auto& line : lines) {
    if (line.starts_with("@@")) {
      int o = 1, n = 1;
      if (parse_ln(std::string_view(line).substr(4), o)) old_ln = o;
      if (const auto plus = line.find('+'); plus != std::string::npos) {
        if (parse_ln(std::string_view(line).substr(plus + 1), n)) new_ln = n;
      }
      out.push_back(ftxui::text("...") | ftxui::color(dim_col));
      continue;
    }
    if (line.starts_with("+++") || line.starts_with("---")) {
      continue;
    }
    if (line.starts_with("+")) {
      const std::string body = line.substr(1);
      out.push_back(ftxui::hbox({
          ftxui::text(fmt_ln("+ ", new_ln++)) | ftxui::color(add_col),
          (body.empty() ? ftxui::text("") : ftxui::paragraph(body)) | ftxui::color(add_col) | ftxui::flex,
      }));
      continue;
    }
    if (line.starts_with("-")) {
      const std::string body = line.substr(1);
      out.push_back(ftxui::hbox({
          ftxui::text(fmt_ln("- ", old_ln++)) | ftxui::color(rem_col),
          (body.empty() ? ftxui::text("") : ftxui::paragraph(body)) | ftxui::color(rem_col) | ftxui::flex,
      }));
      continue;
    }
    const std::string body = line.starts_with(" ") ? line.substr(1) : line;
    out.push_back(ftxui::hbox({
        ftxui::text(fmt_ln("  ", new_ln)) | ftxui::color(dim_col),
        (body.empty() ? ftxui::text("") : ftxui::paragraph(body)) | ftxui::color(ctx_col) | ftxui::flex,
    }));
    ++old_ln;
    ++new_ln;
  }
  return out;
}

static std::string format_duration_ms(std::int64_t ms) {
  const double sec = static_cast<double>(std::max<std::int64_t>(0, ms)) / 1000.0;
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%.1fs", sec);
  return buf;
}

ftxui::Element render_tool_execution(const TranscriptItem& item, const Theme& theme, bool expand_tools,
                                     std::int64_t now_ms_val) {
  const std::string_view bg_tok = item.pending ? "toolPendingBg" : (item.is_error ? "toolErrorBg" : "toolSuccessBg");

  ftxui::Elements content;
  content.push_back(render_tool_title_line(item, theme));

  const bool is_read = (item.tool_name == "read");
  const bool is_write = (item.tool_name == "write");
  const bool is_edit = (item.tool_name == "edit");
  const bool is_bash = (item.tool_name == "bash");
  const bool show_read_body = !is_read || expand_tools || item.is_error;

  if (!item.text.empty() && show_read_body) {
    auto lines = split_lines(item.text);
    if (is_read || is_write || item.tool_name == "ls" || item.tool_name == "find" || item.tool_name == "grep") {
      trim_trailing_empty_lines(lines);
    }

    if (!lines.empty()) {
      std::size_t preview_limit = 10;
      if (is_bash) preview_limit = 5;
      else if (item.tool_name == "ls" || item.tool_name == "find") preview_limit = 20;
      else if (item.tool_name == "grep") preview_limit = 15;

      content.push_back(ftxui::text(""));
      if (is_edit && !item.is_error) {
        for (auto& el : render_diff_lines(lines, theme)) content.push_back(std::move(el));
      } else if (item.is_error && !is_bash) {
        const std::size_t limit = expand_tools ? lines.size() : std::min(lines.size(), preview_limit);
        for (std::size_t i = 0; i < limit; ++i) {
          const std::string clean = replace_tabs(lines[i]);
          content.push_back((clean.empty() ? ftxui::text("") : ftxui::paragraph(clean)) |
                            ftxui::color(to_ftxui_color(theme, "error")));
        }
        if (!expand_tools && lines.size() > preview_limit) {
          const std::size_t remaining = lines.size() - preview_limit;
          content.push_back(ftxui::hbox({
              ftxui::text("... (" + std::to_string(remaining) + " more lines, ") |
                  ftxui::color(to_ftxui_color(theme, "muted")),
              render_key_hint(theme, "ctrl+o", "to expand"),
              ftxui::text(")") | ftxui::color(to_ftxui_color(theme, "muted")),
          }));
        }
      } else if (expand_tools || lines.size() <= preview_limit) {
        for (const auto& l : lines) {
          const std::string clean = (is_read || is_write) ? replace_tabs(l) : l;
          content.push_back(render_tool_output_line(clean, item.tool_name, item.tool_arg, theme));
        }
      } else if (is_bash) {
        const std::size_t hidden = lines.size() - preview_limit;
        content.push_back(ftxui::hbox({
            ftxui::text("... (" + std::to_string(hidden) + " earlier lines, ") |
                ftxui::color(to_ftxui_color(theme, "muted")),
            render_key_hint(theme, "ctrl+o", "to expand"),
            ftxui::text(")") | ftxui::color(to_ftxui_color(theme, "muted")),
        }));
        for (std::size_t i = hidden; i < lines.size(); ++i) {
          content.push_back(render_tool_output_line(lines[i], item.tool_name, item.tool_arg, theme));
        }
      } else {
        for (std::size_t i = 0; i < preview_limit; ++i) {
          const std::string clean = (is_read || is_write) ? replace_tabs(lines[i]) : lines[i];
          content.push_back(render_tool_output_line(clean, item.tool_name, item.tool_arg, theme));
        }
        const std::size_t remaining = lines.size() - preview_limit;
        const std::string total_suffix = is_write ? (", " + std::to_string(lines.size()) + " total, ") : ", ";
        content.push_back(ftxui::hbox({
            ftxui::text("... (" + std::to_string(remaining) + " more lines" + total_suffix) |
                ftxui::color(to_ftxui_color(theme, "muted")),
            render_key_hint(theme, "ctrl+o", "to expand"),
            ftxui::text(")") | ftxui::color(to_ftxui_color(theme, "muted")),
        }));
      }
    }
  }

  if (item.tool_name == "bash") {
    if (item.pending && item.start_ms > 0 && now_ms_val >= item.start_ms) {
      content.push_back(ftxui::text(""));
      content.push_back(ftxui::text("Elapsed " + format_duration_ms(now_ms_val - item.start_ms)) |
                        ftxui::color(to_ftxui_color(theme, "muted")));
    } else if (!item.pending && item.duration_ms >= 0) {
      content.push_back(ftxui::text(""));
      content.push_back(ftxui::text("Took " + format_duration_ms(item.duration_ms)) |
                        ftxui::color(to_ftxui_color(theme, "muted")));
    }
  }

  return ftxui::vbox({
             ftxui::text(""),
             ftxui::hbox({
                 ftxui::text(" "),
                 ftxui::vbox(std::move(content)) | ftxui::flex,
                 ftxui::text(" "),
             }),
             ftxui::text(""),
         }) |
         ftxui::bgcolor(to_ftxui_color(theme, bg_tok));
}

ftxui::Element render_bash_execution(const TranscriptItem& item, const Theme& theme, bool expand_tools) {
  const std::string_view border_tok = item.exclude_from_context ? "dim" : "bashMode";
  const auto border_col = to_ftxui_color(theme, border_tok);

  ftxui::Elements inner;
  inner.push_back(ftxui::text(item.title) | ftxui::bold | ftxui::color(border_col));

  if (!item.text.empty()) {
    const auto lines = split_lines(item.text);
    constexpr std::size_t BASH_PREVIEW = 20;
    inner.push_back(ftxui::text(""));
    if (expand_tools || lines.size() <= BASH_PREVIEW) {
      for (const auto& l : lines) {
        inner.push_back(ftxui::text(l) | ftxui::color(to_ftxui_color(theme, "toolOutput")));
      }
    } else {
      const std::size_t hidden = lines.size() - BASH_PREVIEW;
      for (std::size_t i = hidden; i < lines.size(); ++i) {
        inner.push_back(ftxui::text(lines[i]) | ftxui::color(to_ftxui_color(theme, "toolOutput")));
      }
      inner.push_back(ftxui::hbox({
          ftxui::text("... " + std::to_string(hidden) + " more lines (") | ftxui::color(to_ftxui_color(theme, "muted")),
          render_key_hint(theme, "ctrl+o", "to expand"),
          ftxui::text(")") | ftxui::color(to_ftxui_color(theme, "muted")),
      }));
    }
  }

  return ftxui::vbox({
      ftxui::separatorLight() | ftxui::color(border_col),
      ftxui::hbox({ftxui::text(" "), ftxui::vbox(std::move(inner)) | ftxui::flex, ftxui::text(" ")}),
      ftxui::separatorLight() | ftxui::color(border_col),
  });
}

ftxui::Element render_system_message(const TranscriptItem& item, const Theme& theme) {
  return ftxui::hbox({
      ftxui::text(" "),
      ftxui::paragraph(item.text) | ftxui::color(to_ftxui_color(theme, item.is_error ? "error" : "muted")) |
          ftxui::flex,
      ftxui::text(" "),
  });
}

ftxui::Element render_context_usage(const ContextBreakdown& b, const Theme& theme) {
  const auto text_col = to_ftxui_color(theme, "text");
  const auto dim_col = to_ftxui_color(theme, "dim");
  const auto muted_col = to_ftxui_color(theme, "muted");
  const auto user_col = to_ftxui_color(theme, "accent");
  const auto agent_col = to_ftxui_color(theme, "toolDiffAdded");
  const auto tool_col = to_ftxui_color(theme, "warning");

  std::int64_t builtin_tools_tokens = 0;
  for (const auto& [name, tok] : b.builtin_tools) builtin_tools_tokens += tok;
  std::int64_t mcp_tools_tokens = 0;
  for (const auto& [name, tok] : b.mcp_tools) mcp_tools_tokens += tok;

  const std::int64_t total = b.total_tokens();
  const std::int64_t denom =
      (b.context_window > 0) ? static_cast<std::int64_t>(b.context_window) : std::max<std::int64_t>(1, total);
  const std::int64_t free_tok =
      (b.context_window > 0) ? std::max<std::int64_t>(0, static_cast<std::int64_t>(b.context_window) - total) : 0;

  constexpr int ROWS = 10;
  constexpr int COLS = 32;
  constexpr int TOTAL_CELLS = ROWS * COLS;

  auto to_cells = [&](std::int64_t tok) -> int {
    if (tok <= 0 || denom <= 0) return 0;
    const long double cells = static_cast<long double>(tok) * TOTAL_CELLS / static_cast<long double>(denom);
    if (cells >= TOTAL_CELLS) return TOTAL_CELLS;
    return std::max(1, static_cast<int>(std::round(cells)));
  };

  int user_cells = to_cells(b.user_tokens);
  int agent_cells = to_cells(b.assistant_tokens);
  int tool_cells = to_cells(b.tool_result_tokens);
  const std::int64_t overhead_tok = b.system_prompt_tokens + builtin_tools_tokens + b.context_files_tokens +
                                    b.skills_tokens + mcp_tools_tokens + b.summary_tokens;
  int overhead_cells = to_cells(overhead_tok);

  // Clamp total filled cells to TOTAL_CELLS while preserving proportions.
  int filled_sum = user_cells + agent_cells + tool_cells + overhead_cells;
  while (filled_sum > TOTAL_CELLS) {
    if (tool_cells >= agent_cells && tool_cells >= user_cells && tool_cells >= overhead_cells && tool_cells > 0)
      --tool_cells;
    else if (user_cells >= agent_cells && user_cells >= overhead_cells && user_cells > 0) --user_cells;
    else if (agent_cells >= overhead_cells && agent_cells > 0) --agent_cells;
    else if (overhead_cells > 0) --overhead_cells;
    else break;
    --filled_sum;
  }

  ftxui::Elements grid_rows;
  int cell_idx = 0;
  for (int r = 0; r < ROWS; ++r) {
    ftxui::Elements row_els;
    for (int c = 0; c < COLS; ++c) {
      if (c > 0) row_els.push_back(ftxui::text(" "));
      if (cell_idx < user_cells) {
        row_els.push_back(ftxui::text("◉") | ftxui::color(user_col));
      } else if (cell_idx < user_cells + agent_cells) {
        row_els.push_back(ftxui::text("◉") | ftxui::color(agent_col));
      } else if (cell_idx < user_cells + agent_cells + tool_cells) {
        row_els.push_back(ftxui::text("◉") | ftxui::color(tool_col));
      } else if (cell_idx < user_cells + agent_cells + tool_cells + overhead_cells) {
        row_els.push_back(ftxui::text("◉") | ftxui::color(muted_col));
      } else {
        row_els.push_back(ftxui::text("□") | ftxui::color(dim_col));
      }
      ++cell_idx;
    }
    grid_rows.push_back(ftxui::hbox(std::move(row_els)));
  }

  auto fmt_pct = [&](std::int64_t tok) {
    const double p = (denom > 0) ? (100.0 * static_cast<double>(tok) / static_cast<double>(denom)) : 0.0;
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.1f%%", p);
    return std::string(buf);
  };

  auto make_cat_row = [&](std::string_view glyph, ftxui::Color col, std::string_view label, std::int64_t tok,
                          bool suffix_tokens = true) {
    std::string txt = std::string(label) + ": " + format_tokens_compact(tok) + (suffix_tokens ? " tokens (" : " (") +
                      fmt_pct(tok) + ")";
    return ftxui::hbox({
        ftxui::text(std::string(glyph) + " ") | ftxui::color(col),
        ftxui::text(txt) | ftxui::color(text_col),
    });
  };

  std::string model_label = b.model_provider.empty() ? b.model_id : (b.model_provider + "/" + b.model_id);
  if (model_label.empty()) model_label = "model";
  const std::string summary_line = model_label + " · " + format_tokens_compact(total) + "/" +
                                   format_tokens_compact(b.context_window) + " tokens (" + fmt_pct(total) + ")";

  std::string compact_line;
  if (b.auto_compaction && b.context_window > 0) {
    const std::int64_t threshold =
        std::max<std::int64_t>(0, static_cast<std::int64_t>(b.context_window) - b.reserve_tokens);
    compact_line = "Auto-compact at " + format_tokens_compact(threshold) +
                   " tokens (reserve: " + format_tokens_compact(b.reserve_tokens) + ")";
  } else {
    compact_line = "Auto-compaction: off";
  }

  ftxui::Elements legend = {
      ftxui::text(summary_line) | ftxui::color(text_col),
      ftxui::text(compact_line) | ftxui::color(muted_col),
      ftxui::text("Token usage by category") | ftxui::bold | ftxui::color(text_col),
      make_cat_row("◉", user_col, "User messages", b.user_tokens),
      make_cat_row("◉", agent_col, "Agent responses", b.assistant_tokens),
      make_cat_row("◉", tool_col, "Tool calls", b.tool_result_tokens),
      make_cat_row("⛁", muted_col, "System prompt", b.system_prompt_tokens),
      make_cat_row("⛁", muted_col, "System tools", builtin_tools_tokens),
      make_cat_row("⛁", muted_col, "Context files", b.context_files_tokens),
      make_cat_row("⛁", muted_col, "Skills", b.skills_tokens),
      make_cat_row("⛁", muted_col, "MCP tools", mcp_tools_tokens),
  };
  if (b.summary_tokens > 0) {
    legend.push_back(make_cat_row("⛁", muted_col, "Summaries", b.summary_tokens));
  }
  if (b.context_window > 0) {
    legend.push_back(make_cat_row("□", dim_col, "Free space", free_tok, false));
  }

  return ftxui::vbox({
      ftxui::hbox({
          ftxui::text("└ ") | ftxui::color(dim_col),
          ftxui::text("Context Usage") | ftxui::bold | ftxui::color(text_col),
      }),
      ftxui::hbox({
          ftxui::vbox(std::move(grid_rows)),
          ftxui::text("   "),
          ftxui::vbox(std::move(legend)),
      }),
  });
}

ftxui::Element render_transcript_item(const TranscriptItem& item, const Theme& theme, bool show_thinking,
                                      bool expand_tools, std::int64_t now_ms_val) {
  if (item.role == "user") return render_user_message(item, theme);
  if (item.role == "skill") return render_skill_message(item, theme, expand_tools);
  if (item.role == "compaction") return render_compaction_message(item, theme, expand_tools);
  if (item.role == "assistant") return render_assistant_message(item, theme, show_thinking, expand_tools);
  if (item.role == "tool") return render_tool_execution(item, theme, expand_tools, now_ms_val);
  if (item.role == "bash") return render_bash_execution(item, theme, expand_tools);
  if (item.role == "context" && item.context_breakdown) return render_context_usage(*item.context_breakdown, theme);
  return render_system_message(item, theme);
}

ftxui::Element render_streaming_block(std::string_view streaming_text, std::string_view streaming_thinking,
                                      const Theme& theme, bool show_thinking, bool expand_thinking) {
  ftxui::Elements parts;
  if (!streaming_thinking.empty()) {
    append_thinking_elements(parts, streaming_thinking, theme, show_thinking, expand_thinking);
    if (!streaming_text.empty()) parts.push_back(ftxui::text(""));
  }
  if (!streaming_text.empty()) {
    parts.push_back(render_markdown(streaming_text, theme, "text"));
  }
  if (parts.empty()) return ftxui::text("");
  return ftxui::hbox({
      ftxui::text(" "),
      ftxui::vbox(std::move(parts)) | ftxui::flex,
      ftxui::text(" "),
  });
}

ftxui::Element render_pending_messages(const std::vector<std::string>& steering,
                                       const std::vector<std::string>& follow_up, const Theme& theme) {
  if (steering.empty() && follow_up.empty()) return ftxui::emptyElement();
  const auto dim_col = to_ftxui_color(theme, "dim");
  ftxui::Elements lines;
  lines.push_back(ftxui::text(""));
  for (const auto& s : steering) {
    lines.push_back(ftxui::text(" Steering: " + s) | ftxui::color(dim_col));
  }
  for (const auto& f : follow_up) {
    lines.push_back(ftxui::text(" Follow-up: " + f) | ftxui::color(dim_col));
  }
  lines.push_back(ftxui::text(" ↳ option+up to edit all queued messages") | ftxui::color(dim_col));
  return ftxui::vbox(std::move(lines));
}

ftxui::Element render_editor_box(ftxui::Element editor_el, const Theme& theme, ThinkingLevel thinking_level,
                                 bool is_bash_mode, bool is_streaming, int spinner_frame,
                                 std::string_view status_notice, int hidden_lines, std::string_view toast_notice) {
  const std::string border_tok = is_bash_mode ? "bashMode" : thinking_border_token(thinking_level);
  const auto border_col = to_ftxui_color(theme, border_tok);

  ftxui::Elements top_parts;
  if (is_streaming || !status_notice.empty()) {
    const std::string msg =
        status_notice.empty() ? "Working... (esc to interrupt)" : (std::string(status_notice) + " (esc to interrupt)");
    top_parts.push_back(ftxui::text("── ") | ftxui::color(border_col));
    top_parts.push_back(ftxui::text(spinner_glyph(spinner_frame) + " ") |
                        ftxui::color(to_ftxui_color(theme, "accent")));
    top_parts.push_back(ftxui::text(msg) | ftxui::color(to_ftxui_color(theme, "muted")));
    top_parts.push_back(ftxui::text(" ") | ftxui::color(border_col));
  } else if (!toast_notice.empty()) {
    top_parts.push_back(ftxui::text("── ") | ftxui::color(border_col));
    top_parts.push_back(ftxui::text(std::string(toast_notice)) | ftxui::color(to_ftxui_color(theme, "muted")));
    top_parts.push_back(ftxui::text(" ") | ftxui::color(border_col));
  }
  top_parts.push_back(ftxui::separatorLight() | ftxui::color(border_col) | ftxui::flex);
  if (hidden_lines > 0) {
    top_parts.push_back(ftxui::text(" ↑ " + std::to_string(hidden_lines) + " more ") |
                        ftxui::color(to_ftxui_color(theme, "dim")));
    top_parts.push_back(ftxui::text("──") | ftxui::color(border_col));
  }
  auto top_border = ftxui::hbox(std::move(top_parts));

  auto body = std::move(editor_el) | ftxui::flex;
  if (hidden_lines > 0) {
    body = std::move(body) | ftxui::yframe | ftxui::size(ftxui::HEIGHT, ftxui::LESS_THAN, 7);
  }

  return ftxui::vbox({
      top_border,
      ftxui::hbox({ftxui::text(" "), std::move(body), ftxui::text(" ")}),
      ftxui::separatorLight() | ftxui::color(border_col),
  });
}

float step_prompt_scroll_ratio(const std::vector<TranscriptItem>& items, float current_ratio, int direction) {
  if (items.empty()) return current_ratio;
  std::vector<int> user_indices;
  for (int i = 0; i < static_cast<int>(items.size()); ++i) {
    if (items[static_cast<std::size_t>(i)].role == "user") user_indices.push_back(i);
  }
  if (user_indices.empty()) {
    return std::clamp(current_ratio + (direction > 0 ? 0.15f : -0.15f), 0.0f, 1.0f);
  }
  const int cur_idx = static_cast<int>(std::round(current_ratio * static_cast<float>(items.size() - 1)));
  if (direction < 0) {
    for (auto it = user_indices.rbegin(); it != user_indices.rend(); ++it) {
      if (*it < cur_idx) return static_cast<float>(*it) / std::max(1, static_cast<int>(items.size()) - 1);
    }
    return 0.0f;
  }
  for (int idx : user_indices) {
    if (idx > cur_idx) return static_cast<float>(idx) / std::max(1, static_cast<int>(items.size()) - 1);
  }
  return 1.0f;
}

ftxui::Element render_scrollbar(float scroll_ratio, int total_items, const Theme& theme) {
  const auto track_col = to_ftxui_color(theme, "border");
  const auto thumb_col = to_ftxui_color(theme, "accent");
  if (total_items <= 1) return ftxui::text("│") | ftxui::color(track_col);
  constexpr int HEIGHT = 12;
  const int thumb_pos = std::clamp(static_cast<int>(std::round(scroll_ratio * (HEIGHT - 1))), 0, HEIGHT - 1);
  ftxui::Elements cols;
  for (int i = 0; i < HEIGHT; ++i) {
    if (i == thumb_pos) cols.push_back(ftxui::text("┃") | ftxui::color(thumb_col));
    else cols.push_back(ftxui::text("│") | ftxui::color(track_col));
  }
  return ftxui::vbox(std::move(cols));
}

double compute_latest_cache_hit_rate(const std::vector<AgentMessage>& messages) {
  for (auto it = messages.rbegin(); it != messages.rend(); ++it) {
    if (it->role != "assistant") continue;
    const auto& u = it->usage;
    const std::int64_t denom = u.input + u.cache_read;
    if (denom > 0) {
      return 100.0 * static_cast<double>(u.cache_read) / static_cast<double>(denom);
    }
  }
  return -1.0;
}

ftxui::Element render_footer(const FooterView& view, const Theme& theme) {
  const auto dim_col = to_ftxui_color(theme, "dim");

  std::string left_loc = format_cwd_tilde(view.cwd);
  if (!view.git_branch.empty()) left_loc += " (" + view.git_branch + ")";
  if (!view.session_name.empty()) left_loc += " • " + view.session_name;

  std::ostringstream stats_ss;
  if (view.tokens.input > 0) stats_ss << "↑" << format_tokens_compact(view.tokens.input) << " ";
  if (view.tokens.output > 0) stats_ss << "↓" << format_tokens_compact(view.tokens.output) << " ";
  if (view.tokens.cache_read > 0) stats_ss << "R" << format_tokens_compact(view.tokens.cache_read) << " ";
  if (view.tokens.cache_write > 0) stats_ss << "W" << format_tokens_compact(view.tokens.cache_write) << " ";
  if ((view.tokens.cache_read > 0 || view.tokens.cache_write > 0) && view.latest_cache_hit_rate >= 0.0) {
    stats_ss << std::format("CH{:.1f}% ", view.latest_cache_hit_rate);
  }
  if (view.tokens.cost > 0.0) {
    stats_ss << std::format("${:.3f} ", view.tokens.cost);
  }

  const double ctx_pct =
      (view.context_usage_known && view.context_window > 0)
          ? (100.0 * static_cast<double>(view.estimated_context_tokens) / static_cast<double>(view.context_window))
          : 0.0;
  const std::string pct_buf =
      !view.context_usage_known
          ? std::format("?/{}{}", format_tokens_compact(view.context_window), view.auto_compaction ? " (auto)" : "")
          : std::format("{:.1f}%/{}{}", ctx_pct, format_tokens_compact(view.context_window),
                        view.auto_compaction ? " (auto)" : "");

  const std::string ctx_tok =
      (!view.context_usage_known) ? "dim" : ((ctx_pct > 90.0) ? "error" : ((ctx_pct > 70.0) ? "warning" : "dim"));
  const std::string_view think_str = (view.thinking_level == ThinkingLevel::Off)
                                         ? std::string_view("thinking off")
                                         : thinking_to_string(view.thinking_level);
  const std::string right_model = std::format("({}) {}{}", view.provider, view.model_id,
                                              view.model_reasoning ? std::format(" • {}", think_str) : "");

  ftxui::Elements right_top;
  if (view.attached_images > 0) {
    right_top.push_back(ftxui::text("[Images: " + std::to_string(view.attached_images) + "]") |
                        ftxui::color(to_ftxui_color(theme, "warning")));
  }

  return ftxui::vbox({
      ftxui::hbox({
          ftxui::text(left_loc) | ftxui::color(dim_col),
          ftxui::filler(),
          ftxui::hbox(std::move(right_top)),
      }),
      ftxui::hbox({
          ftxui::text(stats_ss.str()) | ftxui::color(dim_col),
          ftxui::text(pct_buf) | ftxui::color(to_ftxui_color(theme, ctx_tok)),
          ftxui::filler(),
          ftxui::text(right_model) | ftxui::color(dim_col),
      }),
  });
}

ftxui::Element render_inline_autocomplete(const std::vector<PickerItem>& items, int selected,
                                          std::string_view empty_text, const Theme& theme) {
  const auto accent_col = to_ftxui_color(theme, "accent");
  const auto text_col = to_ftxui_color(theme, "text");
  const auto muted_col = to_ftxui_color(theme, "muted");

  if (items.empty()) {
    return ftxui::text("  " + std::string(empty_text)) | ftxui::color(muted_col);
  }

  constexpr int MAX_VISIBLE = 6;
  const int total = static_cast<int>(items.size());
  const int clamped = std::clamp(selected, 0, total - 1);
  const int start = std::max(0, std::min(clamped - MAX_VISIBLE / 2, total - MAX_VISIBLE));
  const int end = std::min(start + MAX_VISIBLE, total);

  ftxui::Elements rows;
  for (int i = start; i < end; ++i) {
    const auto& it = items[static_cast<std::size_t>(i)];
    const bool is_sel = (i == clamped);
    ftxui::Elements row;
    row.push_back(ftxui::text(is_sel ? "→ " : "  ") | ftxui::color(is_sel ? accent_col : text_col));
    row.push_back(ftxui::text(it.primary) | ftxui::color(is_sel ? accent_col : text_col));
    if (!it.secondary.empty()) {
      std::string sec = it.secondary;
      for (char& ch : sec) {
        if (ch == '\n' || ch == '\r' || ch == '\t') ch = ' ';
      }
      if (sec.size() > 56) sec = sec.substr(0, 53) + "...";
      row.push_back(ftxui::text("  " + sec) | ftxui::color(muted_col));
    }
    rows.push_back(ftxui::hbox(std::move(row)));
  }

  if (start > 0 || end < total) {
    rows.push_back(ftxui::text("  (" + std::to_string(clamped + 1) + "/" + std::to_string(total) + ")") |
                   ftxui::color(muted_col));
  }

  return ftxui::vbox(std::move(rows));
}

ftxui::Element render_selector_panel(const PickerView& view, ftxui::Element search_el, const Theme& theme) {
  const auto border_col = to_ftxui_color(theme, "border");
  const auto accent_col = to_ftxui_color(theme, "accent");
  const auto text_col = to_ftxui_color(theme, "text");
  const auto muted_col = to_ftxui_color(theme, "muted");
  const auto warn_col = to_ftxui_color(theme, "warning");
  const auto dim_col = to_ftxui_color(theme, "dim");

  ftxui::Elements rows;
  rows.push_back(ftxui::separatorLight() | ftxui::color(border_col));
  rows.push_back(ftxui::text(""));

  if (!view.hint.empty()) {
    rows.push_back(ftxui::text(" " + view.hint) | ftxui::color(warn_col));
    rows.push_back(ftxui::text(""));
  } else if (!view.title.empty()) {
    rows.push_back(ftxui::text(" " + view.title) | ftxui::bold | ftxui::color(accent_col));
    rows.push_back(ftxui::text(""));
  }

  if (view.show_search) {
    rows.push_back(ftxui::hbox({
        ftxui::text(" > ") | ftxui::color(accent_col),
        std::move(search_el) | ftxui::flex,
    }));
    rows.push_back(ftxui::text(""));
  }

  if (view.items.empty()) {
    rows.push_back(ftxui::text("  " + view.empty_text) | ftxui::color(muted_col));
  } else {
    constexpr int MAX_VISIBLE = 10;
    const int total = static_cast<int>(view.items.size());
    const int clamped = std::clamp(view.selected, 0, total - 1);
    const int start = std::max(0, std::min(clamped - MAX_VISIBLE / 2, total - MAX_VISIBLE));
    const int end = std::min(start + MAX_VISIBLE, total);

    for (int i = start; i < end; ++i) {
      const auto& it = view.items[static_cast<std::size_t>(i)];
      const bool is_sel = (i == clamped);

      ftxui::Elements line;
      line.push_back(ftxui::text(is_sel ? " → " : "   ") | ftxui::color(is_sel ? accent_col : text_col));
      line.push_back(ftxui::text(it.is_current ? "✓ " : "  ") | ftxui::color(accent_col));
      line.push_back(ftxui::text(it.primary) | ftxui::color(is_sel ? accent_col : text_col));
      if (!it.secondary.empty()) {
        line.push_back(ftxui::text(" " + it.secondary) | ftxui::color(muted_col));
      }
      if (!it.badge.empty()) {
        line.push_back(ftxui::text(" " + it.badge) | ftxui::color(muted_col));
      }
      rows.push_back(ftxui::hbox(std::move(line)));
    }

    if (start > 0 || end < total) {
      rows.push_back(ftxui::text("  (" + std::to_string(clamped + 1) + "/" + std::to_string(total) + ")") |
                     ftxui::color(muted_col));
    }
  }

  rows.push_back(ftxui::text(""));
  rows.push_back(ftxui::text("  Enter to select · Esc to cancel") | ftxui::color(dim_col));
  rows.push_back(ftxui::separatorLight() | ftxui::color(border_col));

  return ftxui::vbox(std::move(rows));
}

namespace {

std::string single_line_preview(std::string_view text, std::size_t max_chars = 160) {
  std::string out;
  out.reserve(std::min(text.size(), max_chars + 4));
  bool prev_space = true;
  for (const unsigned char ch : text) {
    if (ch == '\n' || ch == '\r' || ch == '\t' || ch == ' ') {
      if (!prev_space && !out.empty()) {
        out.push_back(' ');
        prev_space = true;
      }
      continue;
    }
    if (out.size() >= max_chars) {
      out += "...";
      break;
    }
    out.push_back(static_cast<char>(ch));
    prev_space = false;
  }
  while (!out.empty() && out.back() == ' ') out.pop_back();
  return out;
}

std::string format_tool_call_summary(const std::string& name, const nlohmann::json& args, const std::string& cwd) {
  if (!args.is_object()) return name;
  if (name == "bash") {
    return name + ": " + single_line_preview(args.value("command", ""), 72);
  }
  if (name == "read" || name == "edit" || name == "write") {
    const std::string raw_p = args.value("path", args.value("file_path", ""));
    std::string arg = shorten_path_for_tool(raw_p, cwd);
    if (name == "read") {
      const std::int64_t off = args.value("offset", std::int64_t{0});
      const std::int64_t lim = args.value("limit", std::int64_t{0});
      if (off > 0 && lim > 0) arg += ":" + std::to_string(off) + "-" + std::to_string(off + lim - 1);
      else if (off > 0) arg += ":" + std::to_string(off);
    }
    return name + ": " + arg;
  }
  if (args.contains("pattern") && args["pattern"].is_string()) {
    return name + ": " + single_line_preview(args["pattern"].get<std::string>(), 60);
  }
  if (args.contains("command") && args["command"].is_string()) {
    return name + ": " + single_line_preview(args["command"].get<std::string>(), 60);
  }
  return name;
}

} // namespace

std::vector<SessionTreeRow> build_session_tree_rows(const SessionState& session, const std::string& filter_mode,
                                                    const std::string& cwd) {
  const auto entries = session_filter_tree_entries(session, filter_mode);
  const auto labels = session_entry_labels(session);
  std::vector<SessionTreeRow> rows;

  for (const auto& e : entries) {
    const std::string lbl = labels.contains(e.id) ? labels.at(e.id) : "";
    const bool is_cur = (session.leaf_id && *session.leaf_id == e.id);

    if (e.type == "message" && e.message) {
      const auto& m = *e.message;
      if (m.role == "toolResult") {
        if (filter_mode == "all") {
          const std::string txt = tool_result_plain_text({m.content, m.details, m.is_error});
          rows.push_back(SessionTreeRow{
              .entry_id = e.id,
              .role = "tool",
              .summary = "[" + m.tool_name + " result: " + single_line_preview(txt, 80) + "]",
              .label = lbl,
              .copy_text = txt,
              .timestamp = e.timestamp,
              .is_current = is_cur,
          });
        }
        continue;
      }
      if (m.role == "user") {
        const std::string full = message_plain_text(m);
        rows.push_back(SessionTreeRow{
            .entry_id = e.id,
            .role = "user",
            .summary = single_line_preview(full),
            .label = lbl,
            .copy_text = full,
            .timestamp = e.timestamp,
            .is_current = is_cur,
        });
        continue;
      }
      if (m.role == "assistant") {
        const std::string full = message_plain_text(m);
        if (!full.empty()) {
          rows.push_back(SessionTreeRow{
              .entry_id = e.id,
              .role = "assistant",
              .summary = single_line_preview(full),
              .label = lbl,
              .copy_text = full,
              .timestamp = e.timestamp,
              .is_current = is_cur,
          });
        }
        for (const auto& b : m.content) {
          if (b.type == "toolCall") {
            rows.push_back(SessionTreeRow{
                .entry_id = e.id,
                .role = "tool",
                .summary = "[" + format_tool_call_summary(b.name, b.arguments, cwd) + "]",
                .label = full.empty() ? lbl : "",
                .copy_text = b.arguments.dump(2),
                .timestamp = e.timestamp,
                .is_current = is_cur && full.empty(),
            });
          }
        }
        continue;
      }
    }

    if (e.type == "compaction") {
      rows.push_back(SessionTreeRow{
          .entry_id = e.id,
          .role = "compaction",
          .summary = "[compaction: " + format_tokens_compact(e.tokens_before) + " tokens]",
          .label = lbl,
          .copy_text = e.summary,
          .timestamp = e.timestamp,
          .is_current = is_cur,
      });
      continue;
    }

    std::string detail = e.summary.empty() ? e.id : single_line_preview(e.summary, 100);
    rows.push_back(SessionTreeRow{
        .entry_id = e.id,
        .role = "system",
        .summary = "[" + e.type + ": " + detail + "]",
        .label = lbl,
        .copy_text = e.summary.empty() ? e.id : e.summary,
        .timestamp = e.timestamp,
        .is_current = is_cur,
    });
  }
  return rows;
}

ftxui::Element render_session_tree(const SessionTreeView& view, ftxui::Element search_el, ftxui::Element label_el,
                                   const Theme& theme) {
  const auto border_col = to_ftxui_color(theme, "border");
  const auto accent_col = to_ftxui_color(theme, "accent");
  const auto text_col = to_ftxui_color(theme, "text");
  const auto muted_col = to_ftxui_color(theme, "muted");
  const auto dim_col = to_ftxui_color(theme, "dim");
  const auto success_col = to_ftxui_color(theme, "success");
  const auto warn_col = to_ftxui_color(theme, "warning");
  const auto sel_bg = to_ftxui_color(theme, "selectedBg");

  ftxui::Elements header_rows;
  header_rows.push_back(ftxui::separatorLight() | ftxui::color(border_col));
  header_rows.push_back(ftxui::text(" Session Tree") | ftxui::bold | ftxui::color(text_col));
  header_rows.push_back(
      ftxui::text("↑/↓ move · ←/→ page · option+←/→ branch · ctrl+x copy · shift+l label · shift+t label time · "
                  "filters ctrl+d/t/u/l/a") |
      ftxui::color(dim_col));
  const std::string filter_suffix = (view.filter_mode == "default") ? "" : ("  [" + view.filter_mode + "]");
  header_rows.push_back(ftxui::text("cycle ctrl+o/shift+ctrl+o" + filter_suffix) | ftxui::color(dim_col));
  if (view.labeling) {
    header_rows.push_back(ftxui::hbox({
        ftxui::text("Label (Enter to save · Esc to cancel): ") | ftxui::color(accent_col),
        std::move(label_el) | ftxui::flex,
    }));
  } else {
    header_rows.push_back(ftxui::hbox({
        ftxui::text("Type to search: ") | ftxui::color(dim_col),
        std::move(search_el) | ftxui::flex,
    }));
  }
  header_rows.push_back(ftxui::separatorLight() | ftxui::color(border_col));

  ftxui::Elements tree_rows;
  const int total = static_cast<int>(view.rows.size());
  const int clamped = (total > 0) ? std::clamp(view.selected, 0, total - 1) : 0;

  if (view.rows.empty()) {
    tree_rows.push_back(ftxui::text("  No matching entries") | ftxui::color(muted_col));
  } else {
    for (int i = 0; i < total; ++i) {
      const auto& row = view.rows[static_cast<std::size_t>(i)];
      const bool is_sel = (i == clamped);

      ftxui::Elements line;
      line.push_back(ftxui::text(is_sel ? "› " : "  ") | ftxui::color(is_sel ? accent_col : dim_col));
      line.push_back(ftxui::text(std::string(static_cast<std::size_t>(row.depth) * 2, ' ') + "• ") |
                     ftxui::color(accent_col));
      if (row.role == "user") {
        line.push_back(ftxui::text("user: ") | ftxui::color(accent_col));
        line.push_back(ftxui::text(row.summary) | ftxui::color(text_col));
      } else if (row.role == "assistant") {
        line.push_back(ftxui::text("assistant: ") | ftxui::color(success_col));
        line.push_back(ftxui::text(row.summary) | ftxui::color(text_col));
      } else if (row.role == "compaction") {
        line.push_back(ftxui::text(row.summary) | ftxui::color(accent_col));
      } else {
        line.push_back(ftxui::text(row.summary) | ftxui::color(muted_col));
      }
      if (!row.label.empty()) {
        line.push_back(ftxui::text(" [" + row.label + "]") | ftxui::color(warn_col));
      }
      if (view.show_label_time && !row.timestamp.empty()) {
        line.push_back(ftxui::text(" " + row.timestamp) | ftxui::color(dim_col));
      }
      auto row_el = ftxui::hbox(std::move(line));
      if (is_sel) {
        row_el = std::move(row_el) | ftxui::bgcolor(sel_bg) | ftxui::focus;
      }
      tree_rows.push_back(std::move(row_el));
    }
  }

  const std::string count_line =
      total > 0 ? ("(" + std::to_string(clamped + 1) + "/" + std::to_string(total) + ")") : "(0/0)";

  return ftxui::vbox({
      ftxui::vbox(std::move(header_rows)),
      ftxui::vbox(std::move(tree_rows)) | ftxui::yframe | ftxui::flex,
      ftxui::text(count_line) | ftxui::color(dim_col),
  });
}

ftxui::Element render_trust_selector(const std::string& cwd,
                                     const std::optional<ProjectTrustStoreEntry>& saved_decision, bool project_trusted,
                                     const std::vector<ProjectTrustOption>& options, int selected, const Theme& theme) {
  const auto border_col = to_ftxui_color(theme, "border");
  const auto accent_col = to_ftxui_color(theme, "accent");
  const auto text_col = to_ftxui_color(theme, "text");
  const auto muted_col = to_ftxui_color(theme, "muted");
  const auto dim_col = to_ftxui_color(theme, "dim");

  const std::optional<std::string> primary_saved_path = options.empty() ? std::nullopt : options.front().saved_path;

  ftxui::Elements rows;
  rows.push_back(ftxui::separatorLight() | ftxui::color(border_col));
  rows.push_back(ftxui::text(""));
  rows.push_back(ftxui::text(" Project trust") | ftxui::bold | ftxui::color(accent_col));
  rows.push_back(ftxui::text(" " + cwd) | ftxui::color(muted_col));
  rows.push_back(ftxui::text(""));
  rows.push_back(ftxui::text(" Saved decision: " + format_trust_decision(primary_saved_path, saved_decision)) |
                 ftxui::color(muted_col));
  rows.push_back(ftxui::text(std::string(" Current session: ") + (project_trusted ? "trusted" : "untrusted")) |
                 ftxui::color(muted_col));
  rows.push_back(ftxui::text(""));

  const int total = static_cast<int>(options.size());
  const int clamped = total > 0 ? std::clamp(selected, 0, total - 1) : 0;
  for (int i = 0; i < total; ++i) {
    const auto& opt = options[static_cast<std::size_t>(i)];
    const bool is_sel = (i == clamped);
    const bool is_current = opt.saved_path.has_value() && saved_decision.has_value() &&
                            saved_decision->decision == opt.trusted && saved_decision->path == *opt.saved_path;
    ftxui::Elements line;
    line.push_back(ftxui::text(is_sel ? " → " : "   ") | ftxui::color(is_sel ? accent_col : text_col));
    line.push_back(ftxui::text(is_current ? "✓ " : "  ") | ftxui::color(accent_col));
    line.push_back(ftxui::text(opt.label) | ftxui::color(is_sel ? accent_col : text_col));
    rows.push_back(ftxui::hbox(std::move(line)));
  }

  rows.push_back(ftxui::text(""));
  rows.push_back(ftxui::text(" ↑↓ navigate  Enter save  Esc cancel") | ftxui::color(dim_col));
  rows.push_back(ftxui::text(""));
  rows.push_back(ftxui::separatorLight() | ftxui::color(border_col));

  return ftxui::vbox(std::move(rows));
}

ftxui::Element render_trust_prompt(const std::string& cwd, const std::vector<ProjectTrustOption>& options, int selected,
                                   const Theme& theme) {
  const auto border_col = to_ftxui_color(theme, "border");
  const auto accent_col = to_ftxui_color(theme, "accent");
  const auto text_col = to_ftxui_color(theme, "text");
  const auto muted_col = to_ftxui_color(theme, "muted");
  const auto dim_col = to_ftxui_color(theme, "dim");

  ftxui::Elements rows;
  rows.push_back(ftxui::separatorLight() | ftxui::color(border_col));
  rows.push_back(ftxui::text(""));
  rows.push_back(ftxui::text(" Trust project folder?") | ftxui::bold | ftxui::color(accent_col));
  rows.push_back(ftxui::text(" " + cwd) | ftxui::color(muted_col));
  rows.push_back(ftxui::text(""));
  rows.push_back(
      ftxui::paragraph(
          " This allows epsilon to load .epsilon settings and resources, install missing project packages, and execute project extensions.") |
      ftxui::color(text_col));
  rows.push_back(ftxui::text(""));

  const int total = static_cast<int>(options.size());
  const int clamped = total > 0 ? std::clamp(selected, 0, total - 1) : 0;
  for (int i = 0; i < total; ++i) {
    const auto& opt = options[static_cast<std::size_t>(i)];
    const bool is_sel = (i == clamped);
    ftxui::Elements line;
    line.push_back(ftxui::text(is_sel ? " → " : "   ") | ftxui::color(is_sel ? accent_col : text_col));
    line.push_back(ftxui::text(opt.label) | ftxui::color(is_sel ? accent_col : text_col));
    rows.push_back(ftxui::hbox(std::move(line)));
  }

  rows.push_back(ftxui::text(""));
  rows.push_back(ftxui::text(" ↑↓ navigate  Enter select  Esc cancel") | ftxui::color(dim_col));
  rows.push_back(ftxui::text(""));
  rows.push_back(ftxui::separatorLight() | ftxui::color(border_col));

  return ftxui::vbox(std::move(rows));
}

ftxui::Element render_ask_question_panel(const AskQuestionView& view, ftxui::Element input_el, const Theme& theme) {
  const auto border_col = to_ftxui_color(theme, "accent");
  const auto accent_col = to_ftxui_color(theme, "accent");
  const auto text_col = to_ftxui_color(theme, "text");
  const auto muted_col = to_ftxui_color(theme, "muted");
  const auto dim_col = to_ftxui_color(theme, "dim");

  ftxui::Elements rows;
  rows.push_back(ftxui::separatorLight() | ftxui::color(border_col));

  if (view.total > 1) {
    rows.push_back(ftxui::text(" Question " + std::to_string(view.index + 1) + "/" + std::to_string(view.total)) |
                   ftxui::bold | ftxui::color(accent_col));
  }
  rows.push_back(
      ftxui::hbox({ftxui::text(" "), ftxui::paragraph(view.question) | ftxui::color(text_col) | ftxui::flex}));
  rows.push_back(ftxui::text(""));

  if (!view.options.empty()) {
    const int n_opts = static_cast<int>(view.options.size());
    const int total_rows = n_opts + (view.allow_other ? 1 : 0);
    const int clamped = total_rows > 0 ? std::clamp(view.cursor, 0, total_rows - 1) : 0;

    for (int i = 0; i < n_opts; ++i) {
      const bool is_sel = (!view.typing_other && i == clamped);
      ftxui::Elements line;
      line.push_back(ftxui::text(is_sel ? "> " : "  ") | ftxui::color(is_sel ? accent_col : text_col));
      if (view.multi_select) {
        const bool is_chk =
            (static_cast<std::size_t>(i) < view.checked.size()) && view.checked[static_cast<std::size_t>(i)];
        line.push_back(ftxui::text(is_chk ? "[x] " : "[ ] ") | ftxui::color(is_chk ? accent_col : dim_col));
      } else {
        line.push_back(ftxui::text(std::to_string(i + 1) + ". ") | ftxui::color(is_sel ? accent_col : text_col));
      }
      line.push_back(ftxui::text(view.options[static_cast<std::size_t>(i)]) |
                     ftxui::color(is_sel ? accent_col : text_col));
      rows.push_back(ftxui::hbox(std::move(line)));

      if (static_cast<std::size_t>(i) < view.descriptions.size() &&
          !view.descriptions[static_cast<std::size_t>(i)].empty()) {
        rows.push_back(ftxui::hbox({
            ftxui::text("     "),
            ftxui::paragraph(view.descriptions[static_cast<std::size_t>(i)]) | ftxui::color(muted_col) | ftxui::flex,
        }));
      }
    }

    if (view.allow_other) {
      const bool is_sel = (!view.typing_other && clamped == n_opts);
      rows.push_back(ftxui::hbox({
          ftxui::text(is_sel ? "> " : "  ") | ftxui::color(is_sel ? accent_col : text_col),
          ftxui::text(std::to_string(n_opts + 1) + ". Type something.") | ftxui::color(is_sel ? accent_col : text_col),
      }));
    }
  }

  if (view.options.empty() || view.typing_other) {
    rows.push_back(ftxui::text(""));
    rows.push_back(ftxui::hbox({
        ftxui::text(" > ") | ftxui::color(accent_col),
        std::move(input_el) | ftxui::flex,
    }));
  }

  rows.push_back(ftxui::text(""));
  std::string hint;
  if (view.options.empty()) {
    hint = " Enter to submit • Esc to cancel";
  } else if (view.typing_other) {
    hint = " Enter to submit • Esc back to options";
  } else if (view.multi_select) {
    hint = " ↑↓ navigate • Space to toggle • Enter to submit • Esc to cancel";
  } else {
    hint = " ↑↓ navigate • Enter to select • Esc to cancel";
  }
  rows.push_back(ftxui::text(hint) | ftxui::color(dim_col));
  rows.push_back(ftxui::separatorLight() | ftxui::color(border_col));

  return ftxui::vbox(std::move(rows));
}

namespace {

std::pair<ScreenPoint, ScreenPoint> normalize_selection_points(ScreenPoint a, ScreenPoint b) {
  if (b.y < a.y || (b.y == a.y && b.x < a.x)) std::swap(a, b);
  return {a, b};
}

bool box_contains(const ftxui::Box& box, int x, int y) {
  return box.x_max >= box.x_min && box.y_max >= box.y_min && box.Contain(x, y);
}

class SelectionNode final : public ftxui::Node {
 public:
  SelectionNode(ftxui::Element child, TextSelection sel, const ftxui::Box* exclude_box,
                std::vector<std::vector<std::string>>* captured_cells)
      : Node({std::move(child)}), sel_(sel), exclude_box_(exclude_box), captured_cells_(captured_cells) {}

  void ComputeRequirement() override {
    children_[0]->ComputeRequirement();
    requirement_ = children_[0]->requirement();
  }

  void SetBox(ftxui::Box box) override {
    Node::SetBox(box);
    children_[0]->SetBox(box);
  }

  void Render(ftxui::Screen& screen) override {
    children_[0]->Render(screen);
    const int w = screen.dimx();
    const int h = screen.dimy();
    if (captured_cells_) {
      captured_cells_->assign(static_cast<std::size_t>(h), std::vector<std::string>(static_cast<std::size_t>(w)));
      for (int y = 0; y < h; ++y) {
        bool prev_fullwidth = false;
        for (int x = 0; x < w; ++x) {
          const auto& px = screen.PixelAt(x, y);
          if (!prev_fullwidth) {
            (*captured_cells_)[static_cast<std::size_t>(y)][static_cast<std::size_t>(x)] = px.character;
          }
          prev_fullwidth = (ftxui::string_width(px.character) == 2);
        }
      }
    }
    if (sel_.active && sel_.start != sel_.end) {
      for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
          if ((!exclude_box_ || !box_contains(*exclude_box_, x, y)) && is_cell_selected(sel_, x, y)) {
            screen.PixelAt(x, y).inverted = !screen.PixelAt(x, y).inverted;
          }
        }
      }
    }
  }

 private:
  TextSelection sel_;
  const ftxui::Box* exclude_box_;
  std::vector<std::vector<std::string>>* captured_cells_;
};

} // namespace

bool is_cell_selected(const TextSelection& sel, int x, int y) {
  if (!sel.active || sel.start == sel.end) return false;
  const auto [p1, p2] = normalize_selection_points(sel.start, sel.end);
  if (y < p1.y || y > p2.y) return false;
  if (p1.y == p2.y) return x >= p1.x && x <= p2.x;
  if (y == p1.y) return x >= p1.x;
  if (y == p2.y) return x <= p2.x;
  return true;
}

std::string extract_selected_text(const std::vector<std::vector<std::string>>& cells, const TextSelection& sel,
                                  const ftxui::Box& exclude_box) {
  if (!sel.active || sel.start == sel.end || cells.empty() || cells[0].empty()) return "";
  const int h = static_cast<int>(cells.size());
  const int w = static_cast<int>(cells[0].size());
  const ScreenPoint clamped_start{std::clamp(sel.start.x, 0, w - 1), std::clamp(sel.start.y, 0, h - 1)};
  const ScreenPoint clamped_end{std::clamp(sel.end.x, 0, w - 1), std::clamp(sel.end.y, 0, h - 1)};
  if (clamped_start == clamped_end) return "";

  const auto [p1, p2] = normalize_selection_points(clamped_start, clamped_end);
  std::string out;
  for (int y = p1.y; y <= p2.y; ++y) {
    const int x_begin = (y == p1.y) ? p1.x : 0;
    const int x_end = (y == p2.y) ? p2.x : (w - 1);
    std::string line;
    for (int x = x_begin; x <= x_end; ++x) {
      if (box_contains(exclude_box, x, y)) continue;
      line += cells[static_cast<std::size_t>(y)][static_cast<std::size_t>(x)];
    }
    while (!line.empty() && line.back() == ' ') line.pop_back();
    if (y > p1.y) out.push_back('\n');
    out += line;
  }
  const bool has_non_space =
      std::any_of(out.begin(), out.end(), [](unsigned char ch) { return std::isspace(ch) == 0; });
  return has_non_space ? out : "";
}

ftxui::Element with_text_selection(ftxui::Element child, const TextSelection& sel, const ftxui::Box* exclude_box,
                                   std::vector<std::vector<std::string>>* captured_cells) {
  return std::make_shared<SelectionNode>(std::move(child), sel, exclude_box, captured_cells);
}
