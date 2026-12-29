#include "core/extensibility.hpp"
#include "core/json_util.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <nlohmann/json.hpp>
#include <set>
#include <sstream>

struct FrontmatterResult {
  std::map<std::string, std::string> meta;
  std::string body;
};

static FrontmatterResult parse_frontmatter(const std::string& content) {
  FrontmatterResult res;
  std::istringstream iss(content);
  std::string line;
  if (!std::getline(iss, line)) return res;
  if (!line.empty() && line.back() == '\r') line.pop_back();
  if (line != "---") {
    res.body = content;
    return res;
  }
  while (std::getline(iss, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line == "---") break;
    if (const auto colon = line.find(':'); colon != std::string::npos) {
      std::string k = trim_str(line.substr(0, colon));
      std::string v = trim_str(line.substr(colon + 1));
      if (v.size() >= 2 && ((v.front() == '"' && v.back() == '"') || (v.front() == '\'' && v.back() == '\''))) {
        v = v.substr(1, v.size() - 2);
      }
      res.meta[k] = v;
    }
  }
  std::ostringstream rest;
  bool first = true;
  while (std::getline(iss, line)) {
    if (!first) rest << '\n';
    first = false;
    rest << line;
  }
  res.body = rest.str();
  return res;
}

static std::uint8_t clamp_u8(double x) {
  if (x <= 0.0) return 0;
  if (x >= 1.0) return 255;
  return static_cast<std::uint8_t>(std::lround(x * 255.0));
}

static double srgb_transfer(double c) {
  return (c <= 0.0031308) ? (12.92 * c) : (1.055 * std::pow(c, 1.0 / 2.4) - 0.055);
}

static RgbColor oklch_to_rgb(double lightness, double chroma, double h_deg) {
  const double h_rad = h_deg * (3.14159265358979323846 / 180.0);
  const double a = chroma * std::cos(h_rad);
  const double b = chroma * std::sin(h_rad);
  const double l_lms = lightness + 0.3963377774 * a + 0.2158037573 * b;
  const double m_lms = lightness - 0.1055613458 * a - 0.0638541728 * b;
  const double s_lms = lightness - 0.0894841775 * a - 1.2914855480 * b;
  const double l = l_lms * l_lms * l_lms;
  const double m = m_lms * m_lms * m_lms;
  const double s = s_lms * s_lms * s_lms;
  const double r = srgb_transfer(+4.0767416621 * l - 3.3077115913 * m + 0.2309699292 * s);
  const double g = srgb_transfer(-1.2684380046 * l + 2.6097574011 * m - 0.3413193965 * s);
  const double bl = srgb_transfer(-0.0041960863 * l - 0.7034186147 * m + 1.7076147010 * s);
  return {clamp_u8(r), clamp_u8(g), clamp_u8(bl), false};
}

static RgbColor okhsl_to_rgb(double h_deg, double s_pct, double l_pct) {
  // Approximate perceptual mapping to sRGB via OkLab/OkLCH
  const double lightness = std::clamp(l_pct / 100.0, 0.0, 1.0);
  const double sat = std::clamp(s_pct / 100.0, 0.0, 1.0);
  const double chroma = sat * 0.25 * (1.0 - std::abs(2.0 * lightness - 1.0));
  return oklch_to_rgb(lightness, chroma, h_deg);
}

static std::optional<RgbColor> parse_color_val(const nlohmann::json& val,
                                               const std::map<std::string, std::string>& vars) {
  if (val.is_string()) {
    const std::string s = trim_str(val.get<std::string>());
    if (s.empty()) return RgbColor{0, 0, 0, true};
    if (auto it = vars.find(s); it != vars.end()) return parse_color_val(nlohmann::json(it->second), {});
    if (s.front() == '#') {
      std::string hex = s.substr(1);
      if (hex.size() == 3) hex = std::string{hex[0], hex[0], hex[1], hex[1], hex[2], hex[2]};
      if (hex.size() == 6) {
        auto parse_byte = [](std::string_view sv) -> std::optional<std::uint8_t> {
          unsigned int value = 0;
          const char* end = sv.data() + sv.size();
          const auto [ptr, ec] = std::from_chars(sv.data(), end, value, 16);
          if (ec != std::errc{} || ptr != end || value > 255) return std::nullopt;
          return static_cast<std::uint8_t>(value);
        };
        const auto r = parse_byte(std::string_view(hex).substr(0, 2));
        const auto g = parse_byte(std::string_view(hex).substr(2, 2));
        const auto b = parse_byte(std::string_view(hex).substr(4, 2));
        if (r && g && b) return RgbColor{*r, *g, *b, false};
      }
    }
    if (s.starts_with("okhsl(") && s.back() == ')') {
      std::string inner = s.substr(6, s.size() - 7);
      for (char& c : inner)
        if (c == '%' || c == ',') c = ' ';
      std::istringstream iss(inner);
      double h = 0, sat = 0, l = 0;
      if (iss >> h >> sat >> l) return okhsl_to_rgb(h, sat, l);
    }
    if (s.starts_with("oklch(") && s.back() == ')') {
      std::string inner = s.substr(6, s.size() - 7);
      for (char& c : inner)
        if (c == '%' || c == ',') c = ' ';
      std::istringstream iss(inner);
      double l = 0, c = 0, h = 0;
      if (iss >> l >> c >> h) return oklch_to_rgb(l > 1.0 ? l / 100.0 : l, c, h);
    }
  }
  return std::nullopt;
}

Theme theme_builtin_dark() {
  return Theme{.name = "dark",
               .appearance = "dark",
               .colors = {{"text", {226, 227, 230, false}},
                          {"muted", {156, 160, 174, false}},
                          {"dim", {128, 132, 146, false}},
                          {"accent", {199, 132, 214, false}},
                          {"border", {107, 128, 224, false}},
                          {"borderAccent", {196, 122, 214, false}},
                          {"borderMuted", {120, 124, 138, false}},
                          {"success", {107, 214, 166, false}},
                          {"error", {224, 126, 107, false}},
                          {"warning", {214, 214, 107, false}},
                          {"thinkingText", {155, 160, 174, false}},
                          {"selectedBg", {36, 44, 84, false}},
                          {"userMessageBg", {36, 44, 84, false}},
                          {"userMessageText", {226, 227, 230, false}},
                          {"toolPendingBg", {56, 58, 64, false}},
                          {"toolSuccessBg", {34, 78, 62, false}},
                          {"toolErrorBg", {84, 42, 34, false}},
                          {"toolTitle", {226, 227, 230, false}},
                          {"toolOutput", {156, 160, 174, false}},
                          {"mdHeading", {214, 214, 107, false}},
                          {"mdLink", {107, 134, 214, false}},
                          {"mdLinkUrl", {156, 160, 174, false}},
                          {"mdCode", {199, 132, 214, false}},
                          {"mdCodeBlock", {107, 214, 166, false}},
                          {"mdCodeBlockBorder", {156, 160, 174, false}},
                          {"mdQuote", {156, 160, 174, false}},
                          {"mdQuoteBorder", {156, 160, 174, false}},
                          {"mdHr", {156, 160, 174, false}},
                          {"mdListBullet", {199, 132, 214, false}},
                          {"toolDiffAdded", {107, 214, 166, false}},
                          {"toolDiffRemoved", {224, 126, 107, false}},
                          {"toolDiffContext", {156, 160, 174, false}},
                          {"customMessageBg", {78, 44, 84, false}},
                          {"customMessageText", {156, 160, 174, false}},
                          {"customMessageLabel", {199, 132, 214, false}},
                          {"syntaxComment", {156, 160, 174, false}},
                          {"syntaxKeyword", {107, 134, 214, false}},
                          {"syntaxFunction", {214, 214, 107, false}},
                          {"syntaxVariable", {112, 184, 214, false}},
                          {"syntaxString", {214, 196, 112, false}},
                          {"syntaxNumber", {107, 214, 166, false}},
                          {"syntaxType", {199, 132, 214, false}},
                          {"syntaxOperator", {156, 160, 174, false}},
                          {"syntaxPunctuation", {156, 160, 174, false}},
                          {"thinkingOff", {112, 116, 130, false}},
                          {"thinkingMinimal", {112, 124, 154, false}},
                          {"thinkingLow", {92, 124, 188, false}},
                          {"thinkingMedium", {134, 98, 204, false}},
                          {"thinkingHigh", {188, 92, 214, false}},
                          {"thinkingXhigh", {224, 82, 148, false}},
                          {"thinkingMax", {245, 118, 68, false}},
                          {"bashMode", {102, 218, 176, false}}}};
}

Theme theme_builtin_light() {
  return Theme{.name = "light",
               .appearance = "light",
               .colors = {{"text", {30, 32, 38, false}},
                          {"muted", {105, 110, 124, false}},
                          {"dim", {130, 135, 148, false}},
                          {"accent", {138, 60, 168, false}},
                          {"border", {78, 102, 198, false}},
                          {"borderAccent", {138, 60, 168, false}},
                          {"borderMuted", {172, 176, 186, false}},
                          {"success", {28, 148, 96, false}},
                          {"error", {198, 62, 48, false}},
                          {"warning", {168, 124, 20, false}},
                          {"thinkingText", {105, 110, 124, false}},
                          {"selectedBg", {218, 226, 248, false}},
                          {"userMessageBg", {226, 232, 248, false}},
                          {"userMessageText", {30, 32, 38, false}},
                          {"toolPendingBg", {234, 236, 240, false}},
                          {"toolSuccessBg", {218, 242, 230, false}},
                          {"toolErrorBg", {248, 224, 220, false}},
                          {"toolTitle", {30, 32, 38, false}},
                          {"toolOutput", {95, 100, 114, false}},
                          {"mdHeading", {168, 124, 20, false}},
                          {"mdLink", {54, 86, 184, false}},
                          {"mdLinkUrl", {105, 110, 124, false}},
                          {"mdCode", {138, 60, 168, false}},
                          {"mdCodeBlock", {28, 148, 96, false}},
                          {"mdCodeBlockBorder", {105, 110, 124, false}},
                          {"mdQuote", {105, 110, 124, false}},
                          {"mdQuoteBorder", {105, 110, 124, false}},
                          {"mdHr", {105, 110, 124, false}},
                          {"mdListBullet", {138, 60, 168, false}},
                          {"toolDiffAdded", {28, 148, 96, false}},
                          {"toolDiffRemoved", {198, 62, 48, false}},
                          {"toolDiffContext", {105, 110, 124, false}},
                          {"customMessageBg", {238, 224, 242, false}},
                          {"customMessageText", {95, 100, 114, false}},
                          {"customMessageLabel", {138, 60, 168, false}},
                          {"syntaxComment", {105, 110, 124, false}},
                          {"syntaxKeyword", {54, 86, 184, false}},
                          {"syntaxFunction", {168, 124, 20, false}},
                          {"syntaxVariable", {32, 124, 168, false}},
                          {"syntaxString", {158, 112, 16, false}},
                          {"syntaxNumber", {28, 148, 96, false}},
                          {"syntaxType", {138, 60, 168, false}},
                          {"syntaxOperator", {105, 110, 124, false}},
                          {"syntaxPunctuation", {105, 110, 124, false}},
                          {"thinkingOff", {150, 154, 166, false}},
                          {"thinkingMinimal", {120, 134, 172, false}},
                          {"thinkingLow", {78, 108, 188, false}},
                          {"thinkingMedium", {118, 76, 192, false}},
                          {"thinkingHigh", {168, 60, 198, false}},
                          {"thinkingXhigh", {208, 52, 128, false}},
                          {"thinkingMax", {224, 88, 38, false}},
                          {"bashMode", {24, 158, 118, false}}}};
}

Theme theme_builtin_system() {
  Theme t = theme_builtin_dark();
  t.name = "system";
  t.colors["text"] = {0, 0, 0, true};
  return t;
}

RgbColor theme_color(const Theme& theme, const std::string& token) {
  if (auto it = theme.colors.find(token); it != theme.colors.end()) return it->second;
  return {226, 227, 230, false};
}

KeybindingMap keybindings_defaults() {
  return {{"app.interrupt", {"escape"}},
          {"app.clear", {"ctrl+c"}},
          {"app.exit", {"ctrl+d"}},
          {"app.suspend", {"ctrl+z"}},
          {"app.editor.external", {"ctrl+g"}},
          {"app.clipboard.pasteImage", {"ctrl+v"}},
          {"app.model.select", {"ctrl+l"}},
          {"app.model.cycle", {"ctrl+p"}},
          {"app.model.cycleReverse", {"shift+ctrl+p"}},
          {"app.thinking.cycle", {"shift+tab"}},
          {"app.tools.expand", {"ctrl+o"}},
          {"app.thinking.toggle", {"ctrl+t"}},
          {"app.message.copy", {"ctrl+x"}},
          {"app.message.followUp", {"alt+enter"}},
          {"app.message.dequeue", {"alt+up"}},
          {"tui.editor.submit", {"enter"}},
          {"tui.editor.newline", {"shift+enter", "ctrl+j"}},
          {"tui.editor.complete", {"tab"}},
          {"tui.editor.cursorWordLeft", {"alt+left", "ctrl+left", "alt+b"}},
          {"tui.editor.cursorWordRight", {"alt+right", "ctrl+right", "alt+f"}}};
}

KeybindingMap keybindings_load(const std::filesystem::path& agent_dir) {
  KeybindingMap kb = keybindings_defaults();
  const std::filesystem::path p = agent_dir / "keybindings.json";
  std::error_code ec;
  if (!std::filesystem::exists(p, ec)) return kb;
  std::ifstream ifs(p);
  if (!ifs) return kb;
  try {
    const auto j = nlohmann::json::parse(ifs);
    if (!j.is_object()) return kb;
    for (const auto& [k, v] : j.items()) {
      if (k == "$schema") continue;
      if (v.is_string()) kb[k] = {to_lower_str(v.get<std::string>())};
      else if (v.is_array()) {
        std::vector<std::string> arr;
        for (const auto& item : v)
          if (item.is_string()) arr.push_back(to_lower_str(item.get<std::string>()));
        kb[k] = std::move(arr);
      }
    }
  } catch (const nlohmann::json::exception&) {}
  return kb;
}

bool keybindings_match(const KeybindingMap& kb, const std::string& action_id, const std::string& key_spec) {
  auto it = kb.find(action_id);
  if (it == kb.end()) return false;
  const std::string norm = to_lower_str(key_spec);
  return std::ranges::find(it->second, norm) != it->second.end();
}

std::vector<Skill> load_skills_from_dir(const std::filesystem::path& dir, const std::string& source) {
  std::vector<Skill> out;
  std::error_code ec;
  if (!std::filesystem::exists(dir, ec) || !std::filesystem::is_directory(dir, ec)) return out;
  for (auto it = std::filesystem::recursive_directory_iterator(
           dir, std::filesystem::directory_options::skip_permission_denied, ec);
       it != std::filesystem::recursive_directory_iterator(); ++it) {
    if (it->is_regular_file(ec) && it->path().filename() == "SKILL.md") {
      std::ifstream ifs(it->path());
      if (!ifs) continue;
      std::ostringstream oss;
      oss << ifs.rdbuf();
      const auto fm = parse_frontmatter(oss.str());
      Skill sk;
      sk.path = it->path().string();
      sk.base_dir = it->path().parent_path().string();
      sk.body = fm.body;
      sk.source = source;
      sk.name = fm.meta.contains("name") ? fm.meta.at("name") : it->path().parent_path().filename().string();
      sk.description = fm.meta.contains("description") ? fm.meta.at("description") : "";
      if (fm.meta.contains("disable-model-invocation") && fm.meta.at("disable-model-invocation") == "true") {
        sk.disable_model_invocation = true;
      }
      if (!sk.name.empty()) out.push_back(std::move(sk));
    }
  }
  return out;
}

static std::vector<Skill> discover_skills(const std::filesystem::path& agent_dir, const std::string& cwd,
                                          const std::vector<std::string>& extra, bool trust_project) {
  std::vector<Skill> out;
  std::set<std::string> seen;
  auto add_skill = [&](Skill sk) {
    if (!sk.name.empty() && !seen.contains(sk.name)) {
      seen.insert(sk.name);
      out.push_back(std::move(sk));
    }
  };
  auto load_skill_file = [&](const std::filesystem::path& p, const std::string& source) {
    std::ifstream ifs(p);
    if (!ifs) return;
    std::ostringstream oss;
    oss << ifs.rdbuf();
    const auto fm = parse_frontmatter(oss.str());
    Skill sk;
    sk.path = p.string();
    sk.base_dir = p.parent_path().string();
    sk.body = fm.body;
    sk.source = source;
    sk.name = fm.meta.contains("name") ? fm.meta.at("name") : p.parent_path().filename().string();
    sk.description = fm.meta.contains("description") ? fm.meta.at("description") : "";
    if (fm.meta.contains("disable-model-invocation") && fm.meta.at("disable-model-invocation") == "true") {
      sk.disable_model_invocation = true;
    }
    add_skill(std::move(sk));
  };
  auto scan_dir = [&](const std::filesystem::path& dir, const std::string& source) {
    for (auto& sk : load_skills_from_dir(dir, source)) add_skill(std::move(sk));
  };
  scan_dir(agent_dir / "skills", "user");
  scan_dir(home_dir() / ".agents" / "skills", "user");
  if (trust_project) {
    scan_dir(std::filesystem::path(cwd) / ".epsilon" / "skills", "project");
    scan_dir(std::filesystem::path(cwd) / ".agents" / "skills", "project");
  }
  for (const auto& p : extra) {
    const std::filesystem::path fp(expand_tilde(p));
    std::error_code ec;
    if (std::filesystem::is_directory(fp, ec)) scan_dir(fp, "cli");
    else if (std::filesystem::is_regular_file(fp, ec)) load_skill_file(fp, "cli");
  }
  return out;
}

static std::vector<PromptTemplate> discover_templates(const std::filesystem::path& agent_dir, const std::string& cwd,
                                                      const std::vector<std::string>& extra, bool trust_project) {
  std::vector<PromptTemplate> out;
  std::set<std::string> seen;
  auto load_tpl = [&](const std::filesystem::path& p, const std::string& source) {
    if (p.extension() != ".md") return;
    std::ifstream ifs(p);
    if (!ifs) return;
    std::ostringstream oss;
    oss << ifs.rdbuf();
    const auto fm = parse_frontmatter(oss.str());
    PromptTemplate pt;
    pt.name = p.stem().string();
    pt.path = p.string();
    pt.body = fm.body;
    pt.source = source;
    pt.description = fm.meta.contains("description") ? fm.meta.at("description") : "";
    pt.argument_hint = fm.meta.contains("argument-hint") ? fm.meta.at("argument-hint") : "";
    if (pt.description.empty()) {
      std::istringstream bss(pt.body);
      std::string line;
      while (std::getline(bss, line)) {
        const std::string t = trim_str(line);
        if (!t.empty()) {
          pt.description = t;
          break;
        }
      }
    }
    if (!seen.contains(pt.name)) {
      seen.insert(pt.name);
      out.push_back(std::move(pt));
    }
  };
  auto scan_dir = [&](const std::filesystem::path& dir, const std::string& source) {
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec) || !std::filesystem::is_directory(dir, ec)) return;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
      if (entry.is_regular_file(ec)) load_tpl(entry.path(), source);
    }
  };
  scan_dir(agent_dir / "prompts", "user");
  if (trust_project) {
    scan_dir(std::filesystem::path(cwd) / ".epsilon" / "prompts", "project");
  }
  for (const auto& p : extra) {
    const std::filesystem::path fp(expand_tilde(p));
    std::error_code ec;
    if (std::filesystem::is_directory(fp, ec)) scan_dir(fp, "cli");
    else if (std::filesystem::is_regular_file(fp, ec)) load_tpl(fp, "cli");
  }
  return out;
}

static std::vector<Theme> discover_themes(const std::filesystem::path& agent_dir, const std::string& cwd,
                                          const std::vector<std::string>& extra, bool trust_project) {
  std::vector<Theme> out = {theme_builtin_dark(), theme_builtin_light(), theme_builtin_system()};
  auto load_theme_file = [&](const std::filesystem::path& p) {
    if (p.extension() != ".json") return;
    std::ifstream ifs(p);
    if (!ifs) return;
    try {
      const auto j = nlohmann::json::parse(ifs);
      if (!j.is_object() || !j.contains("name") || !j["name"].is_string()) return;
      Theme t = (j.value("appearance", "dark") == "light") ? theme_builtin_light() : theme_builtin_dark();
      t.name = j["name"].get<std::string>();
      t.appearance = j.value("appearance", "dark");
      std::map<std::string, std::string> vars;
      if (j.contains("vars") && j["vars"].is_object()) {
        for (const auto& [vk, vv] : j["vars"].items())
          if (vv.is_string()) vars[vk] = vv.get<std::string>();
      }
      if (j.contains("colors") && j["colors"].is_object()) {
        for (const auto& [ck, cv] : j["colors"].items()) {
          if (auto col = parse_color_val(cv, vars)) t.colors[ck] = *col;
        }
      }
      out.push_back(std::move(t));
    } catch (const nlohmann::json::exception&) {}
  };
  auto scan_dir = [&](const std::filesystem::path& dir) {
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec) || !std::filesystem::is_directory(dir, ec)) return;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
      if (entry.is_regular_file(ec)) load_theme_file(entry.path());
    }
  };
  scan_dir(agent_dir / "themes");
  if (trust_project) {
    scan_dir(std::filesystem::path(cwd) / ".epsilon" / "themes");
  }
  for (const auto& p : extra) load_theme_file(expand_tilde(p));
  return out;
}

static std::vector<std::string> discover_context_files(const std::filesystem::path& agent_dir, const std::string& cwd) {
  std::vector<std::string> out;
  for (const auto& p :
       {agent_dir / "AGENTS.md", std::filesystem::path(cwd) / "AGENTS.md", std::filesystem::path(cwd) / "CLAUDE.md"}) {
    std::error_code ec;
    if (std::filesystem::exists(p, ec) && std::filesystem::is_regular_file(p, ec)) {
      std::ifstream ifs(p);
      if (ifs) {
        std::ostringstream oss;
        oss << ifs.rdbuf();
        const std::string txt = trim_str(oss.str());
        if (!txt.empty()) out.push_back("# " + p.string() + "\n" + txt);
      }
    }
  }
  return out;
}

ExtState ext_load(const std::filesystem::path& agent_dir, const std::string& cwd, const ExtOptions& opts) {
  ExtState st;
  st.agent_dir = agent_dir;
  st.cwd = cwd;
  st.active_theme = theme_builtin_dark();
  st.keybindings = keybindings_load(agent_dir);
  if (opts.load_skills) st.skills = discover_skills(agent_dir, cwd, opts.extra_skills, opts.trust_project);
  if (opts.load_templates) st.templates = discover_templates(agent_dir, cwd, opts.extra_templates, opts.trust_project);
  if (opts.load_themes) st.themes = discover_themes(agent_dir, cwd, opts.extra_themes, opts.trust_project);
  if (opts.load_context_files) st.context_files = discover_context_files(agent_dir, cwd);

  if (!opts.use_theme.empty()) {
    std::string chosen = opts.use_theme;
    if (const auto slash = chosen.find('/'); slash != std::string::npos) chosen = chosen.substr(slash + 1);
    st = ext_set_active_theme(std::move(st), chosen).first;
  }
  return st;
}

std::pair<ExtState, bool> ext_set_active_theme(ExtState state, const std::string& name) {
  for (const auto& t : state.themes) {
    if (t.name == name) {
      state.active_theme = t;
      return {std::move(state), true};
    }
  }
  return {std::move(state), false};
}

std::vector<std::string> split_shell_args(const std::string& raw_args) {
  std::vector<std::string> args;
  std::string cur;
  bool in_single = false, in_double = false, token_started = false;
  for (std::size_t i = 0; i < raw_args.size(); ++i) {
    const char c = raw_args[i];
    if (!in_single && !in_double) {
      if (c == ' ' || c == '\t') {
        if (token_started) {
          args.push_back(cur);
          cur.clear();
          token_started = false;
        }
      } else if (!token_started && (c == '"' || c == '\'')) {
        token_started = true;
        if (c == '"') in_double = true;
        else in_single = true;
      } else {
        token_started = true;
        cur.push_back(c);
      }
    } else if (in_double) {
      if (c == '\\' && i + 1 < raw_args.size() && raw_args[i + 1] == '"') {
        cur.push_back('"');
        ++i;
      } else if (c == '"') in_double = false;
      else cur.push_back(c);
    } else {
      if (c == '\'') in_single = false;
      else cur.push_back(c);
    }
  }
  if (token_started) args.push_back(cur);
  return args;
}

std::string expand_template_body(const std::string& body, const std::string& raw_args) {
  const auto args = split_shell_args(raw_args);
  std::string all_joined;
  for (std::size_t i = 0; i < args.size(); ++i) {
    if (i > 0) all_joined.push_back(' ');
    all_joined += args[i];
  }
  std::string out;
  out.reserve(body.size());
  for (std::size_t i = 0; i < body.size(); ++i) {
    if (body[i] != '$') {
      out.push_back(body[i]);
      continue;
    }
    if (i + 1 < body.size() && body[i + 1] == '{') {
      if (const std::size_t close = body.find('}', i + 2); close != std::string::npos) {
        const std::string expr = body.substr(i + 2, close - (i + 2));
        i = close;
        if (expr.starts_with("@:-")) out += all_joined.empty() ? expr.substr(3) : all_joined;
        else if (expr.starts_with("@:")) {
          const std::string_view spec = std::string_view(expr).substr(2);
          const auto colon = spec.find(':');
          auto parse_int = [](std::string_view sv) {
            int val = 0;
            std::from_chars(sv.data(), sv.data() + sv.size(), val);
            return val;
          };
          const int start_idx = std::max(1, parse_int(spec)) - 1;
          const int count = (colon != std::string_view::npos) ? std::max(0, parse_int(spec.substr(colon + 1))) : -1;
          std::string slice;
          int taken = 0;
          for (std::size_t ai = static_cast<std::size_t>(start_idx); ai < args.size(); ++ai) {
            if (count >= 0 && taken >= count) break;
            if (taken > 0) slice.push_back(' ');
            slice += args[ai];
            ++taken;
          }
          out += slice;
        } else if (const auto def = expr.find(":-"); def != std::string::npos) {
          int idx = 0;
          const std::string_view idx_sv(expr.data(), def);
          std::from_chars(idx_sv.data(), idx_sv.data() + idx_sv.size(), idx);
          if (idx >= 1 && static_cast<std::size_t>(idx) <= args.size() &&
              !args[static_cast<std::size_t>(idx - 1)].empty()) {
            out += args[static_cast<std::size_t>(idx - 1)];
          } else {
            out += expr.substr(def + 2);
          }
        }
        continue;
      }
    }
    if (body.compare(i, 10, "$ARGUMENTS") == 0) {
      out += all_joined;
      i += 9;
      continue;
    }
    if (i + 1 < body.size() && body[i + 1] == '@') {
      out += all_joined;
      ++i;
      continue;
    }
    if (i + 1 < body.size() && std::isdigit(static_cast<unsigned char>(body[i + 1]))) {
      std::size_t j = i + 1;
      while (j < body.size() && std::isdigit(static_cast<unsigned char>(body[j]))) ++j;
      int idx = 0;
      std::from_chars(body.data() + i + 1, body.data() + j, idx);
      if (idx >= 1 && static_cast<std::size_t>(idx) <= args.size()) out += args[static_cast<std::size_t>(idx - 1)];
      i = j - 1;
      continue;
    }
    out.push_back('$');
  }
  return out;
}

std::optional<std::string> ext_try_expand_input(const ExtState& state, const std::string& input) {
  if (input.empty() || input[0] != '/') return std::nullopt;
  const std::size_t sp = input.find_first_of(" \t\n");
  const std::string cmd = (sp == std::string::npos) ? input.substr(1) : input.substr(1, sp - 1);
  const std::string rest = (sp == std::string::npos) ? "" : trim_str(input.substr(sp + 1));

  if (cmd.starts_with("skill:")) {
    const std::string sname = cmd.substr(6);
    for (const auto& sk : state.skills) {
      if (sk.name == sname) {
        std::string out = "<skill name=\"" + sk.name + "\" location=\"" + sk.path + "\">\n" +
                          "References are relative to " + sk.base_dir + ".\n\n" + sk.body + "\n</skill>";
        if (!rest.empty()) out += "\n\n" + rest;
        return out;
      }
    }
  }
  for (const auto& tpl : state.templates) {
    if (tpl.name == cmd) return expand_template_body(tpl.body, rest);
  }
  return std::nullopt;
}
