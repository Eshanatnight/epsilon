#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

enum class DefaultProjectTrust { Ask, Always, Never };

struct ProjectTrustStoreEntry {
  std::string path;
  bool decision = false;
};

struct ProjectTrustUpdate {
  std::string path;
  std::optional<bool> decision;
};

struct ProjectTrustOption {
  std::string label;
  bool trusted = false;
  std::vector<ProjectTrustUpdate> updates;
  std::optional<std::string> saved_path;
};

class ProjectTrustStore {
 public:
  explicit ProjectTrustStore(const std::filesystem::path& agent_dir);

  std::optional<ProjectTrustStoreEntry> get_entry(const std::string& cwd) const;
  std::optional<bool> get(const std::string& cwd) const;
  void set(const std::string& cwd, std::optional<bool> decision);
  void set_many(const std::vector<ProjectTrustUpdate>& updates);

  const std::filesystem::path& path() const { return trust_path_; }

 private:
  std::filesystem::path trust_path_;
};

DefaultProjectTrust load_default_project_trust(const std::filesystem::path& agent_dir);
bool has_trust_requiring_project_resources(const std::string& cwd);
std::optional<std::string> get_project_trust_parent_path(const std::string& cwd);
std::vector<ProjectTrustOption> get_project_trust_options(const std::string& cwd, bool include_session_only = false);
std::string format_trust_decision(const std::optional<std::string>& trust_path,
                                  const std::optional<ProjectTrustStoreEntry>& decision);
