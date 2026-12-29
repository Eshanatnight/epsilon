#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

struct Skill {
  std::string name;
  std::string description;
  std::string path;
  std::string base_dir;
  std::string body;
  bool disable_model_invocation = false;
  std::string source;
};

struct PromptTemplate {
  std::string name;
  std::string description;
  std::string argument_hint;
  std::string path;
  std::string body;
  std::string source;
};

struct RgbColor {
  std::uint8_t r = 225;
  std::uint8_t g = 226;
  std::uint8_t b = 228;
  bool is_default = false;
};

struct Theme {
  std::string name = "dark";
  std::string appearance = "dark";
  std::map<std::string, RgbColor> colors;
};

using KeybindingMap = std::map<std::string, std::vector<std::string>>;

struct ExtOptions {
  std::vector<std::string> extra_skills;
  std::vector<std::string> extra_templates;
  std::vector<std::string> extra_themes;
  std::string use_theme;
  bool load_skills = true;
  bool load_templates = true;
  bool load_themes = true;
  bool load_context_files = true;
  bool trust_project = true;
};

struct ExtState {
  std::filesystem::path agent_dir;
  std::string cwd;
  std::vector<Skill> skills;
  std::vector<PromptTemplate> templates;
  std::vector<Theme> themes;
  Theme active_theme;
  KeybindingMap keybindings;
  std::vector<std::string> context_files;
};

ExtState ext_load(const std::filesystem::path& agent_dir, const std::string& cwd, const ExtOptions& opts = {});
std::vector<Skill> load_skills_from_dir(const std::filesystem::path& dir, const std::string& source);
Theme theme_builtin_dark();
Theme theme_builtin_light();
Theme theme_builtin_system();
RgbColor theme_color(const Theme& theme, const std::string& token);
std::pair<ExtState, bool> ext_set_active_theme(ExtState state, const std::string& name);

KeybindingMap keybindings_defaults();
KeybindingMap keybindings_load(const std::filesystem::path& agent_dir);
bool keybindings_match(const KeybindingMap& kb, const std::string& action_id, const std::string& key_spec);

std::vector<std::string> split_shell_args(const std::string& raw_args);
std::string expand_template_body(const std::string& body, const std::string& raw_args);
std::optional<std::string> ext_try_expand_input(const ExtState& state, const std::string& input);
