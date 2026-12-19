#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

struct Credential {
  std::string type; // "api_key" or "oauth"
  std::string key;
  std::string access;
  std::string refresh;
  std::int64_t expires = 0;
  std::map<std::string, std::string> env;
};

struct AuthState {
  std::filesystem::path auth_path;
  std::map<std::string, Credential> credentials;
  std::map<std::string, std::string> runtime_keys;
};

AuthState auth_load(const std::filesystem::path& agent_dir);
void auth_save(const AuthState& state);
AuthState auth_set_runtime_key(AuthState state, const std::string& provider, const std::string& key);
AuthState auth_set_api_key(AuthState state, const std::string& provider, const std::string& key);
std::pair<AuthState, bool> auth_remove_credential(AuthState state, const std::string& provider);
std::optional<std::string> auth_resolve_api_key(
    const AuthState& state,
    const std::string& provider,
    const std::optional<std::string>& models_json_key = std::nullopt);
