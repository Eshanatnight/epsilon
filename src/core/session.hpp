#pragma once

#include "core/types.hpp"

#include <cstddef>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

struct SessionHeader {
  std::string type = "session";
  int version = 3;
  std::string id;
  std::string timestamp;
  std::string cwd;
  std::optional<std::string> parent_session;
};

struct SessionEntry {
  std::string type;
  std::string id;
  std::optional<std::string> parent_id;
  std::string timestamp;
  nlohmann::json raw;

  std::optional<AgentMessage> message;
  std::string provider;
  std::string model_id;
  std::string thinking_level;
  std::string session_name;
  std::string summary;
  std::string first_kept_entry_id;
  std::int64_t tokens_before = 0;
  std::vector<std::string> read_files;
  std::vector<std::string> modified_files;
  std::string from_id;
  std::string target_id;
  std::optional<std::string> replacement_content;
  std::optional<std::string> label_text;
};

struct SessionTreeNode {
  SessionEntry entry;
  std::vector<SessionTreeNode> children;
};

struct SessionContext {
  std::vector<AgentMessage> messages;
  std::string provider;
  std::string model_id;
  ThinkingLevel thinking_level = ThinkingLevel::Off;
};

struct SessionInfoSummary {
  std::string path;
  std::string id;
  std::string cwd;
  std::string name;
  std::string timestamp;
  std::string first_message;
  std::size_t message_count = 0;
};

struct SessionSearchHit {
  SessionInfoSummary info;
  std::string snippet;
};

struct SessionStats {
  std::string session_file;
  std::string session_id;
  std::size_t user_messages = 0;
  std::size_t assistant_messages = 0;
  std::size_t tool_calls = 0;
  std::size_t tool_results = 0;
  std::size_t total_messages = 0;
  Usage tokens;
};

struct SessionState {
  std::filesystem::path agent_dir;
  std::string cwd;
  std::filesystem::path session_dir;
  bool persist = true;

  SessionHeader header;
  std::filesystem::path session_file;
  std::vector<SessionEntry> entries;
  std::set<std::string> used_ids;
  std::optional<std::string> leaf_id;
  std::string session_name;
};

nlohmann::json session_header_to_json(const SessionHeader& h);
SessionHeader session_header_from_json(const nlohmann::json& j);
std::string encode_cwd_dir(const std::string& cwd);

SessionState session_create(const std::filesystem::path& agent_dir, const std::string& cwd,
                            const std::optional<std::filesystem::path>& session_dir_override = std::nullopt,
                            bool persist = true, const std::optional<std::string>& parent_session = std::nullopt,
                            const std::optional<std::string>& explicit_id = std::nullopt);

std::optional<SessionState> session_load_file(const std::filesystem::path& agent_dir, const std::filesystem::path& path,
                                              bool persist = true);

std::optional<SessionState> session_import_file(const std::filesystem::path& agent_dir,
                                                const std::filesystem::path& source_path, bool persist = true);

std::optional<std::filesystem::path> session_find_latest_for_cwd(const std::filesystem::path& agent_dir,
                                                                 const std::string& cwd);

std::vector<SessionInfoSummary> session_list(const SessionState& state, bool all_dirs = false);
std::vector<SessionSearchHit> session_search(const SessionState& state, const std::string& query,
                                             bool all_dirs = false);

SessionState session_append_message(const SessionState& state, const AgentMessage& msg);
SessionState session_append_model_change(const SessionState& state, const std::string& provider,
                                         const std::string& model_id);
SessionState session_append_thinking_level_change(const SessionState& state, ThinkingLevel lvl);
SessionState session_append_compaction(const SessionState& state, const std::string& summary,
                                       const std::string& first_kept_entry_id, std::int64_t tokens_before,
                                       const std::vector<std::string>& read_files = {},
                                       const std::vector<std::string>& modified_files = {});
SessionState session_append_branch_summary(const SessionState& state, const std::string& from_id,
                                           const std::string& summary, const std::vector<std::string>& read_files = {},
                                           const std::vector<std::string>& modified_files = {});
SessionState session_append_session_info(const SessionState& state, const std::string& name);
SessionState session_append_label(const SessionState& state, const std::string& target_id,
                                  const std::optional<std::string>& label);
SessionState session_append_context_edit(const SessionState& state, const std::string& target_id,
                                         const std::optional<std::string>& replacement);
SessionState session_append_custom(const SessionState& state, const std::string& custom_type,
                                   const nlohmann::json& data);
std::optional<nlohmann::json> session_latest_custom_data(const SessionState& state, const std::string& custom_type);

std::pair<SessionState, bool> session_branch_to(const SessionState& state, const std::string& entry_id);
std::vector<SessionEntry> session_branch_path(const SessionState& state);
std::vector<SessionTreeNode> session_get_tree(const SessionState& state);
std::map<std::string, std::string> session_entry_labels(const SessionState& state);
std::vector<SessionEntry> session_filter_tree_entries(const SessionState& state, const std::string& filter_mode);
std::vector<std::pair<std::string, std::string>> session_get_fork_messages(const SessionState& state);

std::optional<std::pair<SessionState, std::string>> session_fork_from(const SessionState& state,
                                                                      const std::string& entry_id);
SessionState session_clone_current(const SessionState& state);

bool session_export_html(const SessionState& state, const std::optional<std::filesystem::path>& output_path,
                         std::string& out_written_path);
bool session_export_jsonl(const SessionState& state, const std::filesystem::path& output_path);
std::string session_resolve_share_destination(const std::string& configured_dest, const std::string& radius_token);
std::pair<bool, std::string> session_share(const SessionState& state, const std::string& destination = "auto",
                                           const std::string& radius_token = "");

SessionContext session_build_context(const SessionState& state);
SessionStats session_get_stats(const SessionState& state);
std::optional<std::string> session_last_assistant_text(const SessionState& state);

std::filesystem::path prompt_history_path(const std::filesystem::path& agent_dir, const std::string& cwd);
std::vector<std::string> prompt_history_load(const std::filesystem::path& path, std::size_t max_entries = 1000);
void prompt_history_append(const std::filesystem::path& path, const std::string& prompt);
