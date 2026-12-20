#include "core/settings.hpp"

#include <fstream>

namespace {

void merge_settings_json(const nlohmann::json& j, EpsilonSettings& s) {
  if (!j.is_object()) return;

  if (j.contains("defaultProvider") && j["defaultProvider"].is_string()) {
    s.default_provider = j["defaultProvider"].get<std::string>();
  }
  if (j.contains("defaultModel") && j["defaultModel"].is_string()) {
    s.default_model = j["defaultModel"].get<std::string>();
  }
  if (j.contains("defaultThinkingLevel") && j["defaultThinkingLevel"].is_string()) {
    if (auto lvl = parse_thinking_level(j["defaultThinkingLevel"].get<std::string>())) {
      s.default_thinking_level = *lvl;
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
    s.steering_mode = (j["steeringMode"].get<std::string>() == "one-at-a-time") ? QueueMode::OneAtATime : QueueMode::All;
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
    if (r.contains("maxRetries") && r["maxRetries"].is_number_integer()) s.retry.max_retries = r["maxRetries"].get<int>();
    if (r.contains("baseDelayMs") && r["baseDelayMs"].is_number_integer()) s.retry.base_delay_ms = r["baseDelayMs"].get<int>();
    if (r.contains("maxAgentDelayMs") && r["maxAgentDelayMs"].is_number_integer()) s.retry.max_agent_delay_ms = r["maxAgentDelayMs"].get<int>();
    if (r.contains("provider") && r["provider"].is_object()) {
      const auto& p = r["provider"];
      if (p.contains("timeoutMs") && p["timeoutMs"].is_number_integer()) s.retry.provider_timeout_ms = p["timeoutMs"].get<int>();
      if (p.contains("maxRetries") && p["maxRetries"].is_number_integer()) s.retry.provider_max_retries = p["maxRetries"].get<int>();
      if (p.contains("maxRetryDelayMs") && p["maxRetryDelayMs"].is_number_integer()) s.retry.provider_max_delay_ms = p["maxRetryDelayMs"].get<int>();
    }
  }
  if (j.contains("compaction") && j["compaction"].is_object()) {
    const auto& c = j["compaction"];
    if (c.contains("enabled") && c["enabled"].is_boolean()) s.compaction.enabled = c["enabled"].get<bool>();
    if (c.contains("reserveTokens") && c["reserveTokens"].is_number_integer()) s.compaction.reserve_tokens = c["reserveTokens"].get<int>();
    if (c.contains("keepRecentTokens") && c["keepRecentTokens"].is_number_integer()) s.compaction.keep_recent_tokens = c["keepRecentTokens"].get<int>();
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

} // namespace

EpsilonSettings settings_load(
    const std::filesystem::path& agent_dir,
    const std::string& cwd,
    bool trust_project) {
  EpsilonSettings s;
  load_file_into(agent_dir / "settings.json", s);
  if (trust_project && !cwd.empty()) {
    load_file_into(std::filesystem::path(cwd) / ".epsilon" / "settings.json", s);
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
