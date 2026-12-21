#include "core/settings.hpp"
#include "core/json_util.hpp"
#include "core/toml.hpp"

#include <fstream>
#include <initializer_list>
#include <sstream>

namespace {

void merge_settings_json(const nlohmann::json& j, EpsilonSettings& s) {
  if (!j.is_object()) return;

  if (j.contains("defaultProvider") && j["defaultProvider"].is_string()) {
    s.default_provider = j["defaultProvider"].get<std::string>();
  }
  if (j.contains("defaultModel") && j["defaultModel"].is_string()) {
    s.default_model = j["defaultModel"].get<std::string>();
  }
  if (j.contains("subagentModel") && j["subagentModel"].is_string()) {
    s.subagent_model = j["subagentModel"].get<std::string>();
  }
  if (j.contains("defaultMode") && j["defaultMode"].is_string()) {
    const std::string mode = to_lower_str(trim_str(j["defaultMode"].get<std::string>()));
    if (mode == "acp" || mode == "api") s.default_mode = mode;
  }
  if (j.contains("acpMode") && j["acpMode"].is_string()) {
    std::string m = to_lower_str(trim_str(j["acpMode"].get<std::string>()));
    if (m == "agy") m = "antigravity";
    if (m == "antigravity" || m == "claude" || m == "codex") s.acp_mode = m;
  }
  if (j.contains("acpCommand") && j["acpCommand"].is_string()) {
    s.acp_command = j["acpCommand"].get<std::string>();
  }
  if (j.contains("defaultThinkingLevel") && j["defaultThinkingLevel"].is_string()) {
    if (auto lvl = parse_thinking_level(j["defaultThinkingLevel"].get<std::string>())) {
      s.default_thinking_level = lvl;
    }
  }
  if (j.contains("modelThinkingLevels") && j["modelThinkingLevels"].is_object()) {
    for (const auto& [k, v] : j["modelThinkingLevels"].items()) {
      if (v.is_string()) {
        if (auto lvl = parse_thinking_level(v.get<std::string>())) s.model_thinking_levels[k] = *lvl;
      }
    }
  }
  if (j.contains("thinkingBudgets") && j["thinkingBudgets"].is_object()) {
    for (const auto& [k, v] : j["thinkingBudgets"].items()) {
      if (v.is_number_integer()) s.thinking_budgets[k] = v.get<int>();
    }
  }
  if (j.contains("defaultTools") && j["defaultTools"].is_array()) {
    std::vector<std::string> tools;
    for (const auto& t : j["defaultTools"]) {
      if (t.is_string()) tools.push_back(t.get<std::string>());
    }
    s.default_tools = std::move(tools);
  }
  if (j.contains("enabledModels") && j["enabledModels"].is_array()) {
    s.enabled_models.clear();
    for (const auto& m : j["enabledModels"]) {
      if (m.is_string()) s.enabled_models.push_back(m.get<std::string>());
    }
  }
  if (j.contains("theme") && j["theme"].is_string()) {
    s.theme = j["theme"].get<std::string>();
  }
  if (j.contains("steeringMode") && j["steeringMode"].is_string()) {
    s.steering_mode =
        (j["steeringMode"].get<std::string>() == "one-at-a-time") ? QueueMode::OneAtATime : QueueMode::All;
  }
  if (j.contains("followUpMode") && j["followUpMode"].is_string()) {
    s.follow_up_mode = (j["followUpMode"].get<std::string>() == "all") ? QueueMode::All : QueueMode::OneAtATime;
  }
  if (j.contains("transport") && j["transport"].is_string()) {
    s.transport = j["transport"].get<std::string>();
  }
  if (j.contains("httpProxy") && j["httpProxy"].is_string()) {
    s.http_proxy = j["httpProxy"].get<std::string>();
  }
  if (j.contains("shellPath") && j["shellPath"].is_string()) {
    s.shell_path = j["shellPath"].get<std::string>();
  }
  if (j.contains("shellCommandPrefix") && j["shellCommandPrefix"].is_string()) {
    s.shell_command_prefix = j["shellCommandPrefix"].get<std::string>();
  }
  if (j.contains("retry") && j["retry"].is_object()) {
    const auto& r = j["retry"];
    if (r.contains("enabled") && r["enabled"].is_boolean()) s.retry.enabled = r["enabled"].get<bool>();
    if (r.contains("maxRetries") && r["maxRetries"].is_number_integer())
      s.retry.max_retries = r["maxRetries"].get<int>();
    if (r.contains("baseDelayMs") && r["baseDelayMs"].is_number_integer())
      s.retry.base_delay_ms = r["baseDelayMs"].get<int>();
    if (r.contains("maxAgentDelayMs") && r["maxAgentDelayMs"].is_number_integer())
      s.retry.max_agent_delay_ms = r["maxAgentDelayMs"].get<int>();
    if (r.contains("provider") && r["provider"].is_object()) {
      const auto& p = r["provider"];
      if (p.contains("timeoutMs") && p["timeoutMs"].is_number_integer())
        s.retry.provider_timeout_ms = p["timeoutMs"].get<int>();
      if (p.contains("maxRetries") && p["maxRetries"].is_number_integer())
        s.retry.provider_max_retries = p["maxRetries"].get<int>();
      if (p.contains("maxRetryDelayMs") && p["maxRetryDelayMs"].is_number_integer())
        s.retry.provider_max_delay_ms = p["maxRetryDelayMs"].get<int>();
    }
  }
  if (j.contains("compaction") && j["compaction"].is_object()) {
    const auto& c = j["compaction"];
    if (c.contains("enabled") && c["enabled"].is_boolean()) s.compaction.enabled = c["enabled"].get<bool>();
    if (c.contains("reserveTokens") && c["reserveTokens"].is_number_integer())
      s.compaction.reserve_tokens = c["reserveTokens"].get<int>();
    if (c.contains("keepRecentTokens") && c["keepRecentTokens"].is_number_integer())
      s.compaction.keep_recent_tokens = c["keepRecentTokens"].get<int>();
  }
  if (j.contains("cacheWarming") && j["cacheWarming"].is_string()) {
    s.cache_warming = j["cacheWarming"].get<std::string>();
  }
  if (j.contains("tuiMode") && j["tuiMode"].is_string()) {
    s.tui_mode = (j["tuiMode"].get<std::string>() == "regular") ? TuiMode::Regular : TuiMode::Fullscreen;
  }
  if (j.contains("hideThinkingBlock") && j["hideThinkingBlock"].is_boolean()) {
    s.hide_thinking_block = j["hideThinkingBlock"].get<bool>();
  }
  if (j.contains("treeFilterMode") && j["treeFilterMode"].is_string()) {
    s.tree_filter_mode = j["treeFilterMode"].get<std::string>();
  }
  if (j.contains("sessionShareDestination") && j["sessionShareDestination"].is_string()) {
    s.session_share_destination = j["sessionShareDestination"].get<std::string>();
  }
  if (j.contains("defaultProjectTrust") && j["defaultProjectTrust"].is_string()) {
    const std::string v = j["defaultProjectTrust"].get<std::string>();
    if (v == "always") s.default_project_trust = DefaultProjectTrust::Always;
    else if (v == "never") s.default_project_trust = DefaultProjectTrust::Never;
    else s.default_project_trust = DefaultProjectTrust::Ask;
  }
  if (j.contains("images") && j["images"].is_object()) {
    const auto& im = j["images"];
    if (im.contains("autoResize") && im["autoResize"].is_boolean()) s.images_auto_resize = im["autoResize"].get<bool>();
    if (im.contains("blockImages") && im["blockImages"].is_boolean()) s.images_block = im["blockImages"].get<bool>();
  }
}

void merge_settings_toml(const nlohmann::json& j, EpsilonSettings& s) {
  if (!j.is_object()) return;

  auto get_str = [&](const nlohmann::json& obj, const char* k1,
                     const char* k2 = nullptr) -> std::optional<std::string> {
    if (obj.contains(k1) && obj[k1].is_string()) return obj[k1].get<std::string>();
    if (k2 && obj.contains(k2) && obj[k2].is_string()) return obj[k2].get<std::string>();
    return std::nullopt;
  };

  if (auto v = get_str(j, "default_provider", "provider")) s.default_provider = *v;
  if (auto v = get_str(j, "default_model", "model")) s.default_model = *v;
  if (auto v = get_str(j, "subagent_model")) s.subagent_model = *v;
  if (j.contains("subagent") && j["subagent"].is_object()) {
    if (auto v = get_str(j["subagent"], "model")) s.subagent_model = *v;
  }

  if (auto v = get_str(j, "thinking_level", "default_thinking_level")) {
    if (auto lvl = parse_thinking_level(to_lower_str(trim_str(*v)))) s.default_thinking_level = lvl;
  }
  if (auto v = get_str(j, "default_mode", "mode")) {
    const std::string mode = to_lower_str(trim_str(*v));
    if (mode == "acp" || mode == "api") s.default_mode = mode;
  }
  auto apply_acp_mode = [&](std::string m) {
    m = to_lower_str(trim_str(m));
    if (m == "agy") m = "antigravity";
    if (m == "antigravity" || m == "claude" || m == "codex") s.acp_mode = m;
  };
  if (auto v = get_str(j, "acp_mode", "acp_backend")) apply_acp_mode(*v);
  if (auto v = get_str(j, "acp_command")) s.acp_command = *v;
  if (j.contains("acp") && j["acp"].is_object()) {
    if (auto v = get_str(j["acp"], "mode", "backend")) apply_acp_mode(*v);
    if (auto v = get_str(j["acp"], "command")) s.acp_command = *v;
  }

  if (j.contains("model_thinking_levels") && j["model_thinking_levels"].is_object()) {
    for (const auto& [k, v] : j["model_thinking_levels"].items()) {
      if (v.is_string()) {
        if (auto lvl = parse_thinking_level(to_lower_str(trim_str(v.get<std::string>())))) {
          s.model_thinking_levels[k] = *lvl;
        }
      }
    }
  }
  if (j.contains("thinking_budgets") && j["thinking_budgets"].is_object()) {
    for (const auto& [k, v] : j["thinking_budgets"].items()) {
      if (v.is_number_integer()) s.thinking_budgets[k] = v.get<int>();
    }
  }
  if (j.contains("default_tools") && j["default_tools"].is_array()) {
    std::vector<std::string> tools;
    for (const auto& t : j["default_tools"]) {
      if (t.is_string()) tools.push_back(t.get<std::string>());
    }
    s.default_tools = std::move(tools);
  }
  if (j.contains("enabled_models") && j["enabled_models"].is_array()) {
    s.enabled_models.clear();
    for (const auto& m : j["enabled_models"]) {
      if (m.is_string()) s.enabled_models.push_back(m.get<std::string>());
    }
  }
  if (auto v = get_str(j, "theme")) s.theme = *v;
  if (auto v = get_str(j, "steering_mode")) {
    s.steering_mode = (*v == "one-at-a-time") ? QueueMode::OneAtATime : QueueMode::All;
  }
  if (auto v = get_str(j, "follow_up_mode")) {
    s.follow_up_mode = (*v == "all") ? QueueMode::All : QueueMode::OneAtATime;
  }
  if (auto v = get_str(j, "transport")) s.transport = *v;
  if (auto v = get_str(j, "http_proxy")) s.http_proxy = *v;
  if (auto v = get_str(j, "shell_path")) s.shell_path = *v;
  if (auto v = get_str(j, "shell_command_prefix")) s.shell_command_prefix = *v;

  if (j.contains("retry") && j["retry"].is_object()) {
    const auto& r = j["retry"];
    if (r.contains("enabled") && r["enabled"].is_boolean()) s.retry.enabled = r["enabled"].get<bool>();
    if (r.contains("max_retries") && r["max_retries"].is_number_integer())
      s.retry.max_retries = r["max_retries"].get<int>();
    if (r.contains("base_delay_ms") && r["base_delay_ms"].is_number_integer())
      s.retry.base_delay_ms = r["base_delay_ms"].get<int>();
    if (r.contains("max_agent_delay_ms") && r["max_agent_delay_ms"].is_number_integer())
      s.retry.max_agent_delay_ms = r["max_agent_delay_ms"].get<int>();
    if (r.contains("provider_timeout_ms") && r["provider_timeout_ms"].is_number_integer())
      s.retry.provider_timeout_ms = r["provider_timeout_ms"].get<int>();
    if (r.contains("provider_max_retries") && r["provider_max_retries"].is_number_integer())
      s.retry.provider_max_retries = r["provider_max_retries"].get<int>();
    if (r.contains("provider_max_delay_ms") && r["provider_max_delay_ms"].is_number_integer())
      s.retry.provider_max_delay_ms = r["provider_max_delay_ms"].get<int>();
  }
  if (j.contains("compaction") && j["compaction"].is_object()) {
    const auto& c = j["compaction"];
    if (c.contains("enabled") && c["enabled"].is_boolean()) s.compaction.enabled = c["enabled"].get<bool>();
    if (c.contains("reserve_tokens") && c["reserve_tokens"].is_number_integer())
      s.compaction.reserve_tokens = c["reserve_tokens"].get<int>();
    if (c.contains("keep_recent_tokens") && c["keep_recent_tokens"].is_number_integer())
      s.compaction.keep_recent_tokens = c["keep_recent_tokens"].get<int>();
  }
  if (auto v = get_str(j, "cache_warming")) s.cache_warming = *v;
  if (auto v = get_str(j, "tui_mode")) {
    s.tui_mode = (*v == "regular") ? TuiMode::Regular : TuiMode::Fullscreen;
  }
  if (j.contains("hide_thinking_block") && j["hide_thinking_block"].is_boolean()) {
    s.hide_thinking_block = j["hide_thinking_block"].get<bool>();
  }
  if (auto v = get_str(j, "tree_filter_mode")) s.tree_filter_mode = *v;
  if (j.contains("tui") && j["tui"].is_object()) {
    const auto& t = j["tui"];
    if (auto v = get_str(t, "mode")) s.tui_mode = (*v == "regular") ? TuiMode::Regular : TuiMode::Fullscreen;
    if (t.contains("hide_thinking_block") && t["hide_thinking_block"].is_boolean()) {
      s.hide_thinking_block = t["hide_thinking_block"].get<bool>();
    }
    if (auto v = get_str(t, "tree_filter_mode")) s.tree_filter_mode = *v;
  }
  if (auto v = get_str(j, "session_share_destination")) s.session_share_destination = *v;
  if (auto v = get_str(j, "default_project_trust")) {
    if (*v == "always") s.default_project_trust = DefaultProjectTrust::Always;
    else if (*v == "never") s.default_project_trust = DefaultProjectTrust::Never;
    else s.default_project_trust = DefaultProjectTrust::Ask;
  }
  if (j.contains("images") && j["images"].is_object()) {
    const auto& im = j["images"];
    if (im.contains("auto_resize") && im["auto_resize"].is_boolean())
      s.images_auto_resize = im["auto_resize"].get<bool>();
    if (im.contains("block_images") && im["block_images"].is_boolean()) s.images_block = im["block_images"].get<bool>();
  }
}

void load_file_into(const std::filesystem::path& p, EpsilonSettings& s) {
  std::error_code ec;
  if (!std::filesystem::exists(p, ec) || !std::filesystem::is_regular_file(p, ec)) return;
  std::ifstream ifs(p);
  if (!ifs) return;
  try {
    const auto j = nlohmann::json::parse(ifs);
    merge_settings_json(j, s);
  } catch (const nlohmann::json::exception&) {}
}

void load_toml_file_into(const std::filesystem::path& p, EpsilonSettings& s) {
  std::error_code ec;
  if (!std::filesystem::exists(p, ec) || !std::filesystem::is_regular_file(p, ec)) return;
  std::ifstream ifs(p);
  if (!ifs) return;
  std::ostringstream oss;
  oss << ifs.rdbuf();
  if (auto parsed = toml_parse(oss.str())) {
    merge_settings_toml(*parsed, s);
  }
}

std::string toml_quote_str(std::string_view s) {
  std::string out = "\"";
  for (char c : s) {
    switch (c) {
      case '\\': out += "\\\\"; break;
      case '"': out += "\\\""; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default: out.push_back(c); break;
    }
  }
  out.push_back('"');
  return out;
}

bool raw_toml_mentions_key(std::string_view raw, std::initializer_list<const char*> keys) {
  std::size_t pos = 0;
  while (pos < raw.size()) {
    std::size_t nl = raw.find('\n', pos);
    if (nl == std::string_view::npos) nl = raw.size();
    std::string_view line = raw.substr(pos, nl - pos);
    pos = nl + 1;
    std::string trimmed = trim_str(line);
    if (trimmed.empty()) continue;
    if (trimmed[0] == '#') trimmed = trim_str(std::string_view(trimmed).substr(1));
    for (const char* k : keys) {
      const std::string_view ks(k);
      if (trimmed.starts_with(ks)) {
        std::string_view rest = std::string_view(trimmed).substr(ks.size());
        std::string r = trim_str(rest);
        if (!r.empty() && r[0] == '=') return true;
      }
    }
  }
  return false;
}

bool has_toml_setting(const nlohmann::json& parsed, std::string_view raw, std::initializer_list<const char*> top_keys,
                      const char* table_name = nullptr, std::initializer_list<const char*> table_keys = {}) {
  if (parsed.is_object()) {
    for (const char* k : top_keys) {
      if (parsed.contains(k)) return true;
    }
    if (table_name && parsed.contains(table_name) && parsed[table_name].is_object()) {
      for (const char* k : table_keys) {
        if (parsed[table_name].contains(k)) return true;
      }
    }
  }
  return raw_toml_mentions_key(raw, top_keys);
}

std::optional<EpsilonSettings> load_json_settings_only(const std::filesystem::path& p) {
  std::error_code ec;
  if (!std::filesystem::exists(p, ec) || !std::filesystem::is_regular_file(p, ec)) return std::nullopt;
  std::ifstream ifs(p);
  if (!ifs) return std::nullopt;
  try {
    const auto j = nlohmann::json::parse(ifs);
    EpsilonSettings s;
    merge_settings_json(j, s);
    return s;
  } catch (const nlohmann::json::exception&) {
    return std::nullopt;
  }
}

} // namespace

std::filesystem::path settings_config_toml_path(const std::filesystem::path& agent_dir) {
  if (!agent_dir.empty() && agent_dir.has_parent_path()) {
    return agent_dir.parent_path() / "config.toml";
  }
  return home_dir() / ".epsilon" / "config.toml";
}

bool settings_ensure_config_toml(const std::filesystem::path& agent_dir) {
  const std::filesystem::path p = settings_config_toml_path(agent_dir);
  const auto legacy = load_json_settings_only(agent_dir / "settings.json");
  std::error_code ec;

  if (!std::filesystem::exists(p, ec)) {
    if (p.has_parent_path()) std::filesystem::create_directories(p.parent_path(), ec);
    std::ofstream ofs(p, std::ios::trunc);
    if (!ofs) return false;
    ofs << "# Epsilon configuration (~/.epsilon/config.toml)\n\n";
    if (legacy && legacy->default_provider) {
      ofs << "default_provider = " << toml_quote_str(*legacy->default_provider) << "\n";
    }
    ofs << "default_mode = " << toml_quote_str(legacy ? legacy->default_mode : std::string("api"))
        << " # \"api\" or \"acp\"\n";
    if (legacy && legacy->acp_mode != "antigravity") {
      ofs << "acp_mode = " << toml_quote_str(legacy->acp_mode) << " # \"antigravity\" | \"claude\" | \"codex\"\n";
    } else {
      ofs << "# acp_mode = \"antigravity\" # \"antigravity\" | \"claude\" | \"codex\"\n";
    }
    if (legacy && legacy->default_model) {
      ofs << "default_model = " << toml_quote_str(*legacy->default_model) << "\n";
    } else {
      ofs << "# default_model = \"anthropic/claude-sonnet-4-5\"\n";
    }
    if (legacy && legacy->default_thinking_level) {
      ofs << "thinking_level = " << toml_quote_str(thinking_to_string(*legacy->default_thinking_level))
          << " # off | minimal | low | medium | high | xhigh | max\n";
    } else {
      ofs << "# thinking_level = \"medium\" # off | minimal | low | medium | high | xhigh | max\n";
    }
    if (legacy && legacy->subagent_model) {
      ofs << "subagent_model = " << toml_quote_str(*legacy->subagent_model) << "\n";
    } else {
      ofs << "# subagent_model = \"openai/gpt-5.4-mini\"\n";
    }
    if (legacy && legacy->acp_command) {
      ofs << "acp_command = " << toml_quote_str(*legacy->acp_command) << "\n";
    } else {
      ofs << "# acp_command = \"\" # optional custom ACP command override\n";
    }
    if (legacy && legacy->theme) {
      ofs << "theme = " << toml_quote_str(*legacy->theme) << "\n";
    }
    if (legacy && legacy->default_tools) {
      ofs << "default_tools = [";
      for (std::size_t i = 0; i < legacy->default_tools->size(); ++i) {
        if (i > 0) ofs << ", ";
        ofs << toml_quote_str((*legacy->default_tools)[i]);
      }
      ofs << "]\n";
    }
    return static_cast<bool>(ofs);
  }

  // Migrate existing config.toml on restart by appending any newly added options that are absent.
  std::ifstream ifs(p);
  if (!ifs) return false;
  std::ostringstream oss;
  oss << ifs.rdbuf();
  const std::string raw = oss.str();
  const nlohmann::json parsed = toml_parse(raw).value_or(nlohmann::json::object());

  std::string additions;
  if (!has_toml_setting(parsed, raw, {"default_mode", "mode"})) {
    additions += "default_mode = " + toml_quote_str(legacy ? legacy->default_mode : std::string("api")) +
                 " # \"api\" or \"acp\"\n";
  }
  if (!has_toml_setting(parsed, raw, {"acp_mode", "acp_backend"}, "acp", {"mode", "backend"})) {
    if (legacy && legacy->acp_mode != "antigravity") {
      additions += "acp_mode = " + toml_quote_str(legacy->acp_mode) + " # \"antigravity\" | \"claude\" | \"codex\"\n";
    } else {
      additions += "# acp_mode = \"antigravity\" # \"antigravity\" | \"claude\" | \"codex\"\n";
    }
  }
  if (!has_toml_setting(parsed, raw, {"default_model", "model"})) {
    if (legacy && legacy->default_model) {
      additions += "default_model = " + toml_quote_str(*legacy->default_model) + "\n";
    } else {
      additions += "# default_model = \"anthropic/claude-sonnet-4-5\"\n";
    }
  }
  if (!has_toml_setting(parsed, raw, {"thinking_level", "default_thinking_level"})) {
    if (legacy && legacy->default_thinking_level) {
      additions += "thinking_level = " + toml_quote_str(thinking_to_string(*legacy->default_thinking_level)) + "\n";
    } else {
      additions += "# thinking_level = \"medium\" # off | minimal | low | medium | high | xhigh | max\n";
    }
  }
  if (!has_toml_setting(parsed, raw, {"subagent_model"}, "subagent", {"model"})) {
    if (legacy && legacy->subagent_model) {
      additions += "subagent_model = " + toml_quote_str(*legacy->subagent_model) + "\n";
    } else {
      additions += "# subagent_model = \"openai/gpt-5.4-mini\"\n";
    }
  }
  if (!has_toml_setting(parsed, raw, {"acp_command"}, "acp", {"command"})) {
    if (legacy && legacy->acp_command) {
      additions += "acp_command = " + toml_quote_str(*legacy->acp_command) + "\n";
    } else {
      additions += "# acp_command = \"\" # optional custom ACP command override\n";
    }
  }

  if (additions.empty()) return false;
  std::ofstream ofs(p, std::ios::app);
  if (!ofs) return false;
  if (!raw.empty() && raw.back() != '\n') ofs << '\n';
  ofs << additions;
  return static_cast<bool>(ofs);
}

EpsilonSettings settings_load(const std::filesystem::path& agent_dir, const std::string& cwd, bool trust_project) {
  EpsilonSettings s;
  load_file_into(agent_dir / "settings.json", s);
  load_toml_file_into(settings_config_toml_path(agent_dir), s);
  if (trust_project && !cwd.empty()) {
    load_file_into(std::filesystem::path(cwd) / ".epsilon" / "settings.json", s);
    load_toml_file_into(std::filesystem::path(cwd) / ".epsilon" / "config.toml", s);
  }
  return s;
}

void settings_patch_global(const std::filesystem::path& agent_dir, const nlohmann::json& patch) {
  if (!patch.is_object()) return;
  const std::filesystem::path p = agent_dir / "settings.json";
  std::error_code ec;
  if (p.has_parent_path()) std::filesystem::create_directories(p.parent_path(), ec);

  nlohmann::json root = nlohmann::json::object();
  if (std::filesystem::exists(p, ec)) {
    std::ifstream ifs(p);
    if (ifs) {
      try {
        auto parsed = nlohmann::json::parse(ifs);
        if (parsed.is_object()) root = std::move(parsed);
      } catch (const nlohmann::json::exception&) {}
    }
  }
  for (const auto& [k, v] : patch.items()) {
    root[k] = v;
  }
  std::ofstream ofs(p, std::ios::trunc);
  if (ofs) ofs << root.dump(2) << '\n';
}
