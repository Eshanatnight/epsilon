#include "core/models.hpp"
#include "core/json_util.hpp"

#include <algorithm>
#include <fstream>
#include <ranges>
#include <utility>

static bool glob_match_ci(std::string_view pat, std::string_view txt) {
  const std::string p = to_lower_str(pat);
  const std::string t = to_lower_str(txt);
  std::size_t pi = 0, ti = 0, star = std::string::npos, match = 0;
  while (ti < t.size()) {
    if (pi < p.size() && (p[pi] == '?' || p[pi] == t[ti])) {
      ++pi;
      ++ti;
    } else if (pi < p.size() && p[pi] == '*') {
      star = pi++;
      match = ti;
    } else if (star != std::string::npos) {
      pi = star + 1;
      ti = ++match;
    } else return false;
  }
  while (pi < p.size() && p[pi] == '*') ++pi;
  return pi == p.size();
}

static std::vector<Model> builtin_models() {
  return {
      {"claude-sonnet-4-5-20250929",
       "Claude Sonnet 4.5",
       "anthropic-messages",
       "anthropic",
       "https://api.anthropic.com",
       true,
       {"text", "image"},
       200000,
       16384,
       {3.0, 15.0, 0.3, 3.75},
       {}},
      {"claude-opus-4-5-20251101",
       "Claude Opus 4.5",
       "anthropic-messages",
       "anthropic",
       "https://api.anthropic.com",
       true,
       {"text", "image"},
       200000,
       32000,
       {5.0, 25.0, 0.5, 6.25},
       {}},
      {"claude-haiku-4-5-20251001",
       "Claude Haiku 4.5",
       "anthropic-messages",
       "anthropic",
       "https://api.anthropic.com",
       true,
       {"text", "image"},
       200000,
       16384,
       {1.0, 5.0, 0.1, 1.25},
       {}},
      {"gpt-5",
       "GPT-5",
       "openai-responses",
       "openai",
       "https://api.openai.com/v1",
       true,
       {"text", "image"},
       400000,
       32768,
       {1.25, 10.0, 0.125, 0.0},
       {}},
      {"gpt-4.1",
       "GPT-4.1",
       "openai-completions",
       "openai",
       "https://api.openai.com/v1",
       false,
       {"text", "image"},
       1047576,
       32768,
       {2.0, 8.0, 0.5, 0.0},
       {}},
      {"o3",
       "o3",
       "openai-responses",
       "openai",
       "https://api.openai.com/v1",
       true,
       {"text", "image"},
       200000,
       100000,
       {2.0, 8.0, 0.5, 0.0},
       {}},
      {"o4-mini",
       "o4-mini",
       "openai-responses",
       "openai",
       "https://api.openai.com/v1",
       true,
       {"text", "image"},
       200000,
       100000,
       {1.1, 4.4, 0.275, 0.0},
       {}},
      {"gemini-2.5-pro",
       "Gemini 2.5 Pro",
       "google-generative-ai",
       "google",
       "https://generativelanguage.googleapis.com/v1beta",
       true,
       {"text", "image"},
       1048576,
       65536,
       {1.25, 10.0, 0.31, 0.0},
       {}},
      {"gemini-2.5-flash",
       "Gemini 2.5 Flash",
       "google-generative-ai",
       "google",
       "https://generativelanguage.googleapis.com/v1beta",
       true,
       {"text", "image"},
       1048576,
       65536,
       {0.30, 2.50, 0.075, 0.0},
       {}},
      {"agy",
       "Antigravity ACP (agy acp)",
       "acp",
       "acp",
       "stdio://agy acp",
       true,
       {"text", "image"},
       1000000,
       65536,
       {0.0, 0.0, 0.0, 0.0},
       {}},
  };
}

ModelCatalog models_load(const std::filesystem::path& agent_dir) {
  ModelCatalog cat;
  cat.agent_dir = agent_dir;
  cat.models = builtin_models();

  std::error_code ec;
  const std::filesystem::path models_path = agent_dir / "models.json";
  if (std::filesystem::exists(models_path, ec)) {
    std::ifstream ifs(models_path);
    if (ifs) {
      try {
        const nlohmann::json j = nlohmann::json::parse(ifs);
        if (j.contains("providers") && j["providers"].is_object()) {
          for (const auto& [prov_name, pcfg] : j["providers"].items()) {
            if (!pcfg.is_object()) continue;
            ProviderExtra extra;
            if (pcfg.contains("apiKey") && pcfg["apiKey"].is_string())
              extra.api_key = pcfg["apiKey"].get<std::string>();
            if (pcfg.contains("headers") && pcfg["headers"].is_object()) {
              for (const auto& [hk, hv] : pcfg["headers"].items()) {
                if (hv.is_string()) extra.headers[hk] = hv.get<std::string>();
              }
            }
            cat.provider_extras[prov_name] = extra;

            const std::string default_api = pcfg.value("api", "openai-completions");
            const std::string default_base = pcfg.value("baseUrl", "");
            if (pcfg.contains("models") && pcfg["models"].is_array()) {
              for (const auto& mcfg : pcfg["models"]) {
                if (!mcfg.is_object() || !mcfg.contains("id")) continue;
                Model m;
                m.id = mcfg["id"].get<std::string>();
                m.name = mcfg.value("name", m.id);
                m.provider = prov_name;
                m.api = mcfg.value("api", default_api);
                m.base_url = mcfg.value("baseUrl", default_base);
                m.reasoning = mcfg.value("reasoning", false);
                m.context_window = mcfg.value("contextWindow", 128000);
                m.max_tokens = mcfg.value("maxTokens", 16384);
                m.headers = extra.headers;
                auto it = std::ranges::find_if(
                    cat.models, [&](const Model& x) { return x.provider == m.provider && x.id == m.id; });
                if (it != cat.models.end()) *it = std::move(m);
                else cat.models.push_back(std::move(m));
              }
            }
          }
        }
      } catch (const nlohmann::json::exception&) {}
    }
  }

  const std::filesystem::path settings_path = agent_dir / "settings.json";
  if (std::filesystem::exists(settings_path, ec)) {
    std::ifstream ifs(settings_path);
    if (ifs) {
      try {
        const nlohmann::json j = nlohmann::json::parse(ifs);
        if (j.contains("enabledModels") && j["enabledModels"].is_array()) {
          for (const auto& item : j["enabledModels"]) {
            if (item.is_string()) cat.scoped_patterns.push_back(item.get<std::string>());
          }
        }
      } catch (const nlohmann::json::exception&) {}
    }
  }
  return cat;
}

std::vector<Model> models_find(const ModelCatalog& cat, const std::string& filter) {
  if (filter.empty()) return cat.models;
  const std::string f = to_lower_str(filter);
  return cat.models | std::views::filter([&](const Model& m) {
           const std::string combined = to_lower_str(m.provider + "/" + m.id + " " + m.name);
           return combined.contains(f) || glob_match_ci(f, m.id) || glob_match_ci(f, m.provider + "/" + m.id);
         }) |
         std::ranges::to<std::vector>();
}

std::optional<Model> models_get(const ModelCatalog& cat, const std::string& provider, const std::string& id) {
  for (const auto& m : cat.models) {
    if (m.provider == provider && m.id == id) return m;
  }
  return std::nullopt;
}

std::optional<ModelMatch> models_resolve_pattern(const ModelCatalog& cat, const std::string& raw) {
  std::string pattern = raw;
  std::optional<ThinkingLevel> suffix_thinking;
  if (const auto colon = pattern.rfind(':'); colon != std::string::npos) {
    if (auto lvl = parse_thinking_level(pattern.substr(colon + 1))) {
      suffix_thinking = lvl;
      pattern = pattern.substr(0, colon);
    }
  }
  std::string prov_filter;
  std::string id_filter = pattern;
  if (const auto slash = pattern.find('/'); slash != std::string::npos) {
    prov_filter = pattern.substr(0, slash);
    id_filter = pattern.substr(slash + 1);
  }
  for (const auto& m : cat.models) {
    if (!prov_filter.empty() && to_lower_str(m.provider) != to_lower_str(prov_filter)) continue;
    if (to_lower_str(m.id) == to_lower_str(id_filter)) return ModelMatch{m, suffix_thinking};
  }
  for (const auto& m : cat.models) {
    if (!prov_filter.empty() && to_lower_str(m.provider) != to_lower_str(prov_filter)) continue;
    if (glob_match_ci(id_filter, m.id) || to_lower_str(m.id).contains(to_lower_str(id_filter))) {
      return ModelMatch{m, suffix_thinking};
    }
  }
  return std::nullopt;
}

Model models_default(const ModelCatalog& cat) {
  if (!cat.models.empty()) return cat.models.front();
  return {"claude-sonnet-4-5-20250929",
          "Claude Sonnet 4.5",
          "anthropic-messages",
          "anthropic",
          "https://api.anthropic.com",
          true,
          {"text", "image"},
          200000,
          16384,
          {},
          {}};
}

std::optional<std::string> models_provider_api_key(const ModelCatalog& cat, const std::string& provider) {
  if (auto it = cat.provider_extras.find(provider); it != cat.provider_extras.end()) return it->second.api_key;
  return std::nullopt;
}

ModelCatalog models_set_scoped(ModelCatalog cat, std::vector<std::string> patterns) {
  cat.scoped_patterns = std::move(patterns);
  const std::filesystem::path p = cat.agent_dir / "settings.json";
  nlohmann::json j = nlohmann::json::object();
  std::error_code ec;
  if (std::filesystem::exists(p, ec)) {
    std::ifstream ifs(p);
    if (ifs) {
      try {
        j = nlohmann::json::parse(ifs);
      } catch (const nlohmann::json::exception&) {}
    }
  } else if (p.has_parent_path()) {
    std::filesystem::create_directories(p.parent_path(), ec);
  }
  j["enabledModels"] = cat.scoped_patterns;
  std::ofstream ofs(p, std::ios::trunc);
  if (ofs) ofs << j.dump(2) << '\n';
  return cat;
}

std::vector<ModelMatch> models_resolved_scoped(const ModelCatalog& cat) {
  std::vector<ModelMatch> out;
  for (const auto& pat : cat.scoped_patterns) {
    if (auto m = models_resolve_pattern(cat, pat)) out.push_back(*m);
  }
  return out;
}

ModelCatalog models_set_acp_models(ModelCatalog cat, const std::vector<Model>& acp_models) {
  if (acp_models.empty()) return cat;
  std::vector<Model> next;
  next.reserve(acp_models.size() + cat.models.size());
  for (const auto& m : acp_models) next.push_back(m);
  for (auto& m : cat.models) {
    if (m.provider != "acp") next.push_back(std::move(m));
  }
  cat.models = std::move(next);
  return cat;
}

std::vector<ThinkingLevel> available_thinking_levels(const Model& m) {
  if (!m.reasoning) return {ThinkingLevel::Off};
  if (m.api == "anthropic-messages") {
    return {ThinkingLevel::Off, ThinkingLevel::Low, ThinkingLevel::Medium, ThinkingLevel::High, ThinkingLevel::Max};
  }
  if (m.api == "openai-responses" || m.api == "openai-completions") {
    return {ThinkingLevel::Off,    ThinkingLevel::Minimal, ThinkingLevel::Low,
            ThinkingLevel::Medium, ThinkingLevel::High,    ThinkingLevel::XHigh};
  }
  return {ThinkingLevel::Off, ThinkingLevel::Low, ThinkingLevel::Medium, ThinkingLevel::High};
}

ThinkingLevel clamp_thinking_level(const Model& m, ThinkingLevel lvl) {
  const auto avail = available_thinking_levels(m);
  if (std::find(avail.begin(), avail.end(), lvl) != avail.end()) return lvl;
  if (lvl == ThinkingLevel::Max || lvl == ThinkingLevel::XHigh) return avail.back();
  if (lvl == ThinkingLevel::Minimal && avail.size() > 1) return avail[1];
  return avail.front();
}

ThinkingLevel next_thinking_level(const Model& m, ThinkingLevel current) {
  const auto avail = available_thinking_levels(m);
  for (std::size_t i = 0; i < avail.size(); ++i) {
    if (avail[i] == current) return avail[(i + 1) % avail.size()];
  }
  return avail.front();
}

ModelCatalog models_register_virtual(ModelCatalog cat, VirtualModelDefinition def) {
  const std::string key = def.provider + "/" + def.id;
  Model vm;
  vm.id = def.id;
  vm.name = def.name.empty() ? def.id : def.name;
  vm.api = "pi-virtual";
  vm.provider = def.provider;
  vm.reasoning = true;
  vm.context_window = 200000;
  vm.max_tokens = 32000;
  auto it = std::find_if(cat.models.begin(), cat.models.end(),
                         [&](const Model& m) { return m.provider == vm.provider && m.id == vm.id; });
  if (it != cat.models.end()) *it = std::move(vm);
  else cat.models.push_back(std::move(vm));
  cat.virtual_models[key] = std::move(def);
  return cat;
}

std::optional<VirtualModelRoute> models_resolve_virtual_route(const ModelCatalog& cat, const std::string& provider,
                                                              const std::string& model_id,
                                                              const std::string& request_kind) {
  const auto it = cat.virtual_models.find(provider + "/" + model_id);
  if (it == cat.virtual_models.end()) return std::nullopt;
  const auto& routes = it->second.routes;
  if (auto r = routes.find(request_kind); r != routes.end()) return r->second;
  if (auto r = routes.find("default"); r != routes.end()) return r->second;
  if (auto r = routes.find("user"); r != routes.end()) return r->second;
  if (!routes.empty()) return routes.begin()->second;
  return std::nullopt;
}
