#include "core/trust.hpp"

#include <nlohmann/json.hpp>

#include <cstdlib>
#include <fstream>

namespace {

std::string normalize_cwd(const std::string& cwd) {
  std::error_code ec;
  const std::filesystem::path abs_p = std::filesystem::absolute(cwd, ec);
  const std::filesystem::path canon = std::filesystem::weakly_canonical(ec ? std::filesystem::path(cwd) : abs_p, ec);
  std::string s = (ec ? abs_p : canon).lexically_normal().string();
  while (s.size() > 1 && s.back() == '/') s.pop_back();
  return s;
}

nlohmann::json read_trust_file(const std::filesystem::path& path) {
  std::error_code ec;
  if (!std::filesystem::exists(path, ec) || !std::filesystem::is_regular_file(path, ec)) {
    return nlohmann::json::object();
  }
  std::ifstream ifs(path);
  if (!ifs) return nlohmann::json::object();
  try {
    auto j = nlohmann::json::parse(ifs);
    if (j.is_object()) return j;
  } catch (const nlohmann::json::exception&) {}
  return nlohmann::json::object();
}

void write_trust_file(const std::filesystem::path& path, const nlohmann::json& data) {
  std::error_code ec;
  if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path(), ec);
  std::ofstream ofs(path, std::ios::trunc);
  if (ofs) ofs << data.dump(2) << '\n';
}

bool dir_has_entries(const std::filesystem::path& dir) {
  std::error_code ec;
  if (!std::filesystem::exists(dir, ec) || !std::filesystem::is_directory(dir, ec)) return false;
  auto it = std::filesystem::directory_iterator(dir, ec);
  return !ec && it != std::filesystem::directory_iterator();
}

} // namespace

ProjectTrustStore::ProjectTrustStore(const std::filesystem::path& agent_dir) : trust_path_(agent_dir / "trust.json") {}

std::optional<ProjectTrustStoreEntry> ProjectTrustStore::get_entry(const std::string& cwd) const {
  const nlohmann::json data = read_trust_file(trust_path_);
  std::filesystem::path current(normalize_cwd(cwd));
  while (true) {
    const std::string key = current.string();
    if (data.contains(key) && data[key].is_boolean()) {
      return ProjectTrustStoreEntry{.path = key, .decision = data[key].get<bool>()};
    }
    const std::filesystem::path parent = current.parent_path();
    if (parent == current || parent.empty()) break;
    current = parent;
  }
  return std::nullopt;
}

std::optional<bool> ProjectTrustStore::get(const std::string& cwd) const {
  if (const auto entry = get_entry(cwd)) return entry->decision;
  return std::nullopt;
}

void ProjectTrustStore::set(const std::string& cwd, std::optional<bool> decision) {
  set_many({ProjectTrustUpdate{.path = normalize_cwd(cwd), .decision = decision}});
}

void ProjectTrustStore::set_many(const std::vector<ProjectTrustUpdate>& updates) {
  if (updates.empty()) return;
  nlohmann::json data = read_trust_file(trust_path_);
  for (const auto& u : updates) {
    const std::string key = normalize_cwd(u.path);
    if (!u.decision.has_value()) {
      data.erase(key);
    } else {
      data[key] = *u.decision;
    }
  }
  write_trust_file(trust_path_, data);
}

DefaultProjectTrust load_default_project_trust(const std::filesystem::path& agent_dir) {
  const std::filesystem::path p = agent_dir / "settings.json";
  std::error_code ec;
  if (!std::filesystem::exists(p, ec)) return DefaultProjectTrust::Ask;
  std::ifstream ifs(p);
  if (!ifs) return DefaultProjectTrust::Ask;
  try {
    const auto j = nlohmann::json::parse(ifs);
    if (j.is_object() && j.contains("defaultProjectTrust") && j["defaultProjectTrust"].is_string()) {
      const std::string v = j["defaultProjectTrust"].get<std::string>();
      if (v == "always") return DefaultProjectTrust::Always;
      if (v == "never") return DefaultProjectTrust::Never;
    }
  } catch (const nlohmann::json::exception&) {}
  return DefaultProjectTrust::Ask;
}

bool has_trust_requiring_project_resources(const std::string& cwd) {
  const std::string norm_cwd = normalize_cwd(cwd);
  std::error_code ec;

  const std::filesystem::path eps_dir = std::filesystem::path(norm_cwd) / ".epsilon";
  const char* config_entries[] = {
      "settings.json", "config.toml", "mcp.json", "extensions", "plugins",
      "skills",        "prompts",     "themes",   "SYSTEM.md",  "APPEND_SYSTEM.md",
  };
  for (const char* entry : config_entries) {
    const auto p = eps_dir / entry;
    if (std::filesystem::exists(p, ec)) {
      if (std::filesystem::is_directory(p, ec)) {
        if (dir_has_entries(p)) return true;
      } else {
        return true;
      }
    }
  }

  const char* home = std::getenv("HOME");
  const bool is_home = (home && *home && normalize_cwd(home) == norm_cwd);
  if (!is_home) {
    const std::filesystem::path agents_dir = std::filesystem::path(norm_cwd) / ".agents";
    if (dir_has_entries(agents_dir / "skills") || dir_has_entries(agents_dir / "plugins")) {
      return true;
    }
  }
  return false;
}

std::optional<std::string> get_project_trust_parent_path(const std::string& cwd) {
  const std::filesystem::path trust_path(normalize_cwd(cwd));
  const std::filesystem::path parent = trust_path.parent_path();
  if (parent == trust_path || parent.empty()) return std::nullopt;
  return parent.string();
}

std::vector<ProjectTrustOption> get_project_trust_options(const std::string& cwd, bool include_session_only) {
  const std::string trust_path = normalize_cwd(cwd);
  std::vector<ProjectTrustOption> opts;
  opts.push_back(ProjectTrustOption{
      .label = "Trust",
      .trusted = true,
      .updates = {ProjectTrustUpdate{.path = trust_path, .decision = true}},
      .saved_path = trust_path,
  });

  if (const auto parent = get_project_trust_parent_path(cwd)) {
    opts.push_back(ProjectTrustOption{
        .label = "Trust parent folder (" + *parent + ")",
        .trusted = true,
        .updates =
            {
                ProjectTrustUpdate{.path = *parent, .decision = true},
                ProjectTrustUpdate{.path = trust_path, .decision = std::nullopt},
            },
        .saved_path = parent,
    });
  }

  if (include_session_only) {
    opts.push_back(ProjectTrustOption{
        .label = "Trust (this session only)",
        .trusted = true,
        .updates = {},
        .saved_path = std::nullopt,
    });
  }

  opts.push_back(ProjectTrustOption{
      .label = "Do not trust",
      .trusted = false,
      .updates = {ProjectTrustUpdate{.path = trust_path, .decision = false}},
      .saved_path = trust_path,
  });

  if (include_session_only) {
    opts.push_back(ProjectTrustOption{
        .label = "Do not trust (this session only)",
        .trusted = false,
        .updates = {},
        .saved_path = std::nullopt,
    });
  }

  return opts;
}

std::string format_trust_decision(const std::optional<std::string>& trust_path,
                                  const std::optional<ProjectTrustStoreEntry>& decision) {
  if (!decision.has_value()) return "none";
  const std::string label = decision->decision ? "trusted" : "untrusted";
  if (trust_path.has_value() && decision->path != *trust_path) {
    return label + " (inherited from " + decision->path + ")";
  }
  return label + " (" + decision->path + ")";
}
