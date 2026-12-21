#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <utility>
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

struct OAuthProviderConfig {
  std::string id;
  std::string name;
  std::string authorize_url;
  std::string token_url;
  std::string client_id;
  std::string scope;
  std::string redirect_uri;
};

struct OAuthStartResult {
  std::string authorize_url;
  std::string verifier;
  std::string state;
};

AuthState auth_load(const std::filesystem::path& agent_dir);
void auth_save(const AuthState& state);
AuthState auth_set_runtime_key(AuthState state, const std::string& provider, const std::string& key);
AuthState auth_set_api_key(AuthState state, const std::string& provider, const std::string& key);
AuthState auth_set_oauth_credential(AuthState state, const std::string& provider, Credential cred);
std::pair<AuthState, bool> auth_remove_credential(AuthState state, const std::string& provider);

std::optional<OAuthProviderConfig> auth_get_oauth_provider(const std::string& provider);
OAuthStartResult auth_start_oauth(const OAuthProviderConfig& cfg);
std::optional<Credential> auth_exchange_oauth_code(const OAuthProviderConfig& cfg, const std::string& code_or_url,
                                                   const std::string& verifier, std::string& error_out);
std::optional<Credential> auth_refresh_oauth_credential(const OAuthProviderConfig& cfg, const Credential& existing,
                                                        std::string& error_out);
bool auth_is_credential_expired(const Credential& c, std::int64_t skew_ms = 60000);
std::string auth_pkce_challenge_s256(const std::string& verifier);

std::optional<std::string> auth_resolve_api_key(const AuthState& state, const std::string& provider,
                                                const std::optional<std::string>& models_json_key = std::nullopt);
std::optional<std::string> auth_resolve_api_key_mut(AuthState& state, const std::string& provider,
                                                    const std::optional<std::string>& models_json_key = std::nullopt);
