#include "core/auth.hpp"
#include "core/json_util.hpp"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <nlohmann/json.hpp>

static std::optional<std::string> resolve_key_expr(const std::string& expr) {
  if (expr.empty()) return std::nullopt;
  if (expr.front() == '!') {
    static std::mutex cache_mtx;
    static std::map<std::string, std::string> cmd_cache;
    const std::string cmd = expr.substr(1);
    {
      std::lock_guard<std::mutex> lock(cache_mtx);
      if (auto it = cmd_cache.find(cmd); it != cmd_cache.end()) return it->second;
    }
    FILE* pipe = ::popen(cmd.c_str(), "r");
    if (!pipe) return std::nullopt;
    std::string out;
    char buf[512];
    while (std::fgets(buf, sizeof(buf), pipe) != nullptr) out.append(buf);
    const int rc = ::pclose(pipe);
    out = trim_str(out);
    if (rc == 0 && !out.empty()) {
      std::lock_guard<std::mutex> lock(cache_mtx);
      cmd_cache[cmd] = out;
      return out;
    }
    return std::nullopt;
  }
  if (expr.front() == '$') {
    if (const char* v = std::getenv(expr.substr(1).c_str()); v && *v) return std::string(v);
    return std::nullopt;
  }
  if (const char* v = std::getenv(expr.c_str()); v && *v) return std::string(v);
  return expr;
}

AuthState auth_load(const std::filesystem::path& agent_dir) {
  AuthState st;
  st.auth_path = agent_dir / "auth.json";
  std::error_code ec;
  if (!std::filesystem::exists(st.auth_path, ec)) return st;
  std::ifstream ifs(st.auth_path);
  if (!ifs) return st;
  try {
    const nlohmann::json j = nlohmann::json::parse(ifs);
    if (!j.is_object()) return st;
    for (const auto& [prov, val] : j.items()) {
      if (!val.is_object()) continue;
      Credential c;
      c.type = val.value("type", "api_key");
      c.key = val.value("key", "");
      c.access = val.value("access", "");
      c.refresh = val.value("refresh", "");
      c.expires = val.value("expires", std::int64_t{0});
      if (val.contains("env") && val["env"].is_object()) {
        for (const auto& [ek, ev] : val["env"].items()) {
          if (ev.is_string()) c.env[ek] = ev.get<std::string>();
        }
      }
      st.credentials[prov] = std::move(c);
    }
  } catch (...) {}
  return st;
}

void auth_save(const AuthState& state) {
  std::error_code ec;
  if (state.auth_path.has_parent_path()) {
    std::filesystem::create_directories(state.auth_path.parent_path(), ec);
  }
  nlohmann::json j = nlohmann::json::object();
  for (const auto& [prov, c] : state.credentials) {
    nlohmann::json item = {{"type", c.type}};
    if (!c.key.empty()) item["key"] = c.key;
    if (!c.access.empty()) item["access"] = c.access;
    if (!c.refresh.empty()) item["refresh"] = c.refresh;
    if (c.expires > 0) item["expires"] = c.expires;
    if (!c.env.empty()) item["env"] = c.env;
    j[prov] = std::move(item);
  }
  std::ofstream ofs(state.auth_path, std::ios::trunc);
  if (ofs) ofs << j.dump(2) << '\n';
}

AuthState auth_set_runtime_key(AuthState state, const std::string& provider, const std::string& key) {
  state.runtime_keys[provider] = key;
  return state;
}

AuthState auth_set_api_key(AuthState state, const std::string& provider, const std::string& key) {
  state.credentials[provider] = Credential{.type = "api_key", .key = key};
  auth_save(state);
  return state;
}

std::pair<AuthState, bool> auth_remove_credential(AuthState state, const std::string& provider) {
  const bool removed = state.credentials.erase(provider) > 0;
  if (removed) auth_save(state);
  return {std::move(state), removed};
}

std::optional<std::string> auth_resolve_api_key(
    const AuthState& state,
    const std::string& provider,
    const std::optional<std::string>& models_json_key) {
  if (auto it = state.runtime_keys.find(provider); it != state.runtime_keys.end() && !it->second.empty()) {
    return it->second;
  }
  if (auto it = state.credentials.find(provider); it != state.credentials.end()) {
    if (it->second.type == "oauth" && !it->second.access.empty()) return it->second.access;
    if (!it->second.key.empty()) {
      if (auto resolved = resolve_key_expr(it->second.key)) return resolved;
    }
  }
  if (models_json_key && !models_json_key->empty()) {
    if (auto resolved = resolve_key_expr(*models_json_key)) return resolved;
  }
  auto env_or = [](const char* name) -> std::optional<std::string> {
    if (const char* v = std::getenv(name); v && *v) return std::string(v);
    return std::nullopt;
  };
  if (provider == "openai") return env_or("OPENAI_API_KEY");
  if (provider == "anthropic") return env_or("ANTHROPIC_API_KEY");
  if (provider == "google") {
    if (auto k = env_or("GEMINI_API_KEY")) return k;
    return env_or("GOOGLE_API_KEY");
  }
  if (provider == "acp") return std::string("acp-local");
  return std::nullopt;
}
