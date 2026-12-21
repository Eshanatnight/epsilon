#include "core/auth.hpp"
#include "core/http.hpp"
#include "core/json_util.hpp"
#include "core/process.hpp"
#include "core/types.hpp"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <limits>
#include <mutex>
#include <nlohmann/json.hpp>
#include <random>
#include <utility>

namespace {

struct AuthFileLock {
#if defined(_WIN32)
  HANDLE handle = INVALID_HANDLE_VALUE;
  explicit AuthFileLock(const std::filesystem::path& auth_path) {
    std::error_code ec;
    if (auth_path.has_parent_path()) std::filesystem::create_directories(auth_path.parent_path(), ec);
    const std::wstring lock_p = utf8_to_wide(auth_path.string() + ".lock");
    handle = ::CreateFileW(lock_p.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle != INVALID_HANDLE_VALUE) {
      OVERLAPPED ov{};
      ::LockFileEx(handle, LOCKFILE_EXCLUSIVE_LOCK, 0, MAXDWORD, MAXDWORD, &ov);
    }
  }
  ~AuthFileLock() {
    if (handle != INVALID_HANDLE_VALUE) {
      OVERLAPPED ov{};
      ::UnlockFileEx(handle, 0, MAXDWORD, MAXDWORD, &ov);
      ::CloseHandle(handle);
    }
  }
#else
  int fd = -1;
  explicit AuthFileLock(const std::filesystem::path& auth_path) {
    std::error_code ec;
    if (auth_path.has_parent_path()) std::filesystem::create_directories(auth_path.parent_path(), ec);
    const std::string lock_p = auth_path.string() + ".lock";
    fd = ::open(lock_p.c_str(), O_CREAT | O_RDWR, 0600);
    if (fd >= 0) ::flock(fd, LOCK_EX);
  }
  ~AuthFileLock() {
    if (fd >= 0) {
      ::flock(fd, LOCK_UN);
      ::close(fd);
    }
  }
#endif
};

std::string base64url_encode(const std::uint8_t* data, std::size_t len) {
  static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
  std::string out;
  out.reserve(len <= (std::numeric_limits<std::size_t>::max() - 2) ? ((len + 2) / 3) * 4 : len);
  for (std::size_t i = 0; i < len; i += 3) {
    const std::uint32_t b0 = data[i];
    const std::uint32_t b1 = (i + 1 < len) ? data[i + 1] : 0;
    const std::uint32_t b2 = (i + 2 < len) ? data[i + 2] : 0;
    const std::uint32_t triple = (b0 << 16) | (b1 << 8) | b2;
    out.push_back(tbl[(triple >> 18) & 0x3F]);
    out.push_back(tbl[(triple >> 12) & 0x3F]);
    if (i + 1 < len) out.push_back(tbl[(triple >> 6) & 0x3F]);
    if (i + 2 < len) out.push_back(tbl[triple & 0x3F]);
  }
  return out;
}

std::array<std::uint8_t, 32> sha256_bytes(const std::string& input) {
  static constexpr std::uint32_t K[64] = {
      0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
      0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
      0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
      0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
      0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
      0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
      0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
      0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
  };
  auto rotr = [](std::uint32_t x, std::uint32_t n) {
    return (x >> n) | (x << (32 - n));
  };
  std::uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};

  std::vector<std::uint8_t> msg(input.begin(), input.end());
  const std::uint64_t bit_len = static_cast<std::uint64_t>(msg.size()) * 8ULL;
  msg.push_back(0x80);
  while ((msg.size() % 64) != 56) msg.push_back(0x00);
  for (int i = 7; i >= 0; --i) msg.push_back(static_cast<std::uint8_t>((bit_len >> (i * 8)) & 0xFF));

  for (std::size_t off = 0; off < msg.size(); off += 64) {
    std::uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
      const std::size_t j = off + static_cast<std::size_t>(i) * 4;
      w[i] = (static_cast<std::uint32_t>(msg[j]) << 24) | (static_cast<std::uint32_t>(msg[j + 1]) << 16) |
             (static_cast<std::uint32_t>(msg[j + 2]) << 8) | static_cast<std::uint32_t>(msg[j + 3]);
    }
    for (int i = 16; i < 64; ++i) {
      const std::uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
      const std::uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    std::uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 64; ++i) {
      const std::uint32_t s1_hash = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
      const std::uint32_t ch = (e & f) ^ ((~e) & g);
      const std::uint32_t temp1 = hh + s1_hash + ch + K[i] + w[i];
      const std::uint32_t s0_hash = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
      const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
      const std::uint32_t temp2 = s0_hash + maj;
      hh = g;
      g = f;
      f = e;
      e = d + temp1;
      d = c;
      c = b;
      b = a;
      a = temp1 + temp2;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
    h[5] += f;
    h[6] += g;
    h[7] += hh;
  }

  std::array<std::uint8_t, 32> out{};
  for (int i = 0; i < 8; ++i) {
    out[static_cast<std::size_t>(i) * 4 + 0] = static_cast<std::uint8_t>((h[i] >> 24) & 0xFF);
    out[static_cast<std::size_t>(i) * 4 + 1] = static_cast<std::uint8_t>((h[i] >> 16) & 0xFF);
    out[static_cast<std::size_t>(i) * 4 + 2] = static_cast<std::uint8_t>((h[i] >> 8) & 0xFF);
    out[static_cast<std::size_t>(i) * 4 + 3] = static_cast<std::uint8_t>(h[i] & 0xFF);
  }
  return out;
}

std::string random_urlsafe(std::size_t num_bytes) {
  std::random_device rd;
  std::vector<std::uint8_t> buf(num_bytes);
  for (auto& b : buf) b = static_cast<std::uint8_t>(rd() & 0xFF);
  return base64url_encode(buf.data(), buf.size());
}

std::string url_encode(const std::string& s) {
  static const char hex[] = "0123456789ABCDEF";
  std::string out;
  for (unsigned char c : s) {
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
        c == '.' || c == '~') {
      out.push_back(static_cast<char>(c));
    } else {
      out.push_back('%');
      out.push_back(hex[(c >> 4) & 0xF]);
      out.push_back(hex[c & 0xF]);
    }
  }
  return out;
}

std::int64_t oauth_expiration_ms(std::int64_t expires_in) {
  if (expires_in <= 0 || expires_in > std::numeric_limits<std::int64_t>::max() / 1000) return 0;
  const std::int64_t expires_ms = expires_in * 1000;
  const std::int64_t now = now_ms();
  return now <= std::numeric_limits<std::int64_t>::max() - expires_ms ? now + expires_ms : 0;
}

std::string extract_oauth_code(const std::string& code_or_url) {
  std::string trimmed = trim_str(code_or_url);
  if (const std::size_t q = trimmed.find("code="); q != std::string::npos) {
    std::string rest = trimmed.substr(q + 5);
    const std::size_t amp = rest.find_first_of("&#");
    if (amp != std::string::npos) rest = rest.substr(0, amp);
    return rest;
  }
  if (const std::size_t hash = trimmed.find('#'); hash != std::string::npos) {
    return trimmed.substr(0, hash);
  }
  return trimmed;
}

} // namespace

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
    if (auto captured = run_shell_capture(cmd)) {
      const std::string out = trim_str(*captured);
      if (!out.empty()) {
        std::lock_guard<std::mutex> lock(cache_mtx);
        cmd_cache[cmd] = out;
        return out;
      }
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
  AuthFileLock lock(st.auth_path);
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
  } catch (const nlohmann::json::exception&) {}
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
  AuthFileLock lock(state.auth_path);
  std::ofstream ofs(state.auth_path, std::ios::trunc);
  if (ofs) {
    ofs << j.dump(2) << '\n';
    ofs.close();
#if defined(_WIN32)
    ::_chmod(state.auth_path.string().c_str(), _S_IREAD | _S_IWRITE);
#else
    ::chmod(state.auth_path.c_str(), 0600);
#endif
  }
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

AuthState auth_set_oauth_credential(AuthState state, const std::string& provider, Credential cred) {
  cred.type = "oauth";
  state.credentials[provider] = std::move(cred);
  auth_save(state);
  return state;
}

std::string auth_pkce_challenge_s256(const std::string& verifier) {
  const auto digest = sha256_bytes(verifier);
  return base64url_encode(digest.data(), digest.size());
}

bool auth_is_credential_expired(const Credential& c, std::int64_t skew_ms) {
  if (c.type != "oauth" || c.expires <= 0) return false;
  return skew_ms >= 0 && now_ms() <= std::numeric_limits<std::int64_t>::max() - skew_ms
             ? now_ms() + skew_ms >= c.expires
             : now_ms() >= c.expires;
}

std::optional<OAuthProviderConfig> auth_get_oauth_provider(const std::string& provider) {
  if (provider == "anthropic") {
    return OAuthProviderConfig{
        .id = "anthropic",
        .name = "Anthropic (Claude Pro/Max)",
        .authorize_url = "https://claude.ai/oauth/authorize",
        .token_url = "https://console.anthropic.com/v1/oauth/token",
        .client_id = "9d1c250a-e61b-44d9-88ed-5944d1962f5e",
        .scope = "org:create_api_key user:profile user:inference",
        .redirect_uri = "https://console.anthropic.com/oauth/code/callback",
    };
  }
  if (provider == "openai-codex") {
    return OAuthProviderConfig{
        .id = "openai-codex",
        .name = "OpenAI Codex (ChatGPT Plus/Pro)",
        .authorize_url = "https://auth.openai.com/oauth/authorize",
        .token_url = "https://auth.openai.com/oauth/token",
        .client_id = "app_EMoamEEZ73f0CkXaXp7hrann",
        .scope = "openid profile email offline_access",
        .redirect_uri = "http://localhost:1455/auth/callback",
    };
  }
  if (provider == "google-gemini-cli") {
    return OAuthProviderConfig{
        .id = "google-gemini-cli",
        .name = "Google Gemini CLI",
        .authorize_url = "https://accounts.google.com/o/oauth2/v2/auth",
        .token_url = "https://oauth2.googleapis.com/token",
        .client_id = "681255809395-oo8ft2oprdrnp9e3aqf6av3hmdib135j.apps.googleusercontent.com",
        .scope = "https://www.googleapis.com/auth/cloud-platform https://www.googleapis.com/auth/userinfo.email",
        .redirect_uri = "http://localhost:8085/oauth2callback",
    };
  }
  return std::nullopt;
}

OAuthStartResult auth_start_oauth(const OAuthProviderConfig& cfg) {
  const std::string verifier = random_urlsafe(32);
  const std::string state = random_urlsafe(16);
  const std::string challenge = auth_pkce_challenge_s256(verifier);
  const std::string sep = cfg.authorize_url.contains('?') ? "&" : "?";
  const std::string url = cfg.authorize_url + sep + "response_type=code" + "&client_id=" + url_encode(cfg.client_id) +
                          "&redirect_uri=" + url_encode(cfg.redirect_uri) + "&scope=" + url_encode(cfg.scope) +
                          "&code_challenge=" + url_encode(challenge) + "&code_challenge_method=S256" +
                          "&state=" + url_encode(state);
  return {.authorize_url = url, .verifier = verifier, .state = state};
}

std::optional<Credential> auth_exchange_oauth_code(const OAuthProviderConfig& cfg, const std::string& code_or_url,
                                                   const std::string& verifier, std::string& error_out) {
  const std::string code = extract_oauth_code(code_or_url);
  if (code.empty()) {
    error_out = "Empty OAuth authorization code";
    return std::nullopt;
  }
  const std::string body =
      "grant_type=authorization_code"
      "&client_id=" +
      url_encode(cfg.client_id) + "&code=" + url_encode(code) + "&redirect_uri=" + url_encode(cfg.redirect_uri) +
      "&code_verifier=" + url_encode(verifier);
  const auto resp =
      http_request("POST", cfg.token_url, {{"Content-Type", "application/x-www-form-urlencoded"}}, body, 30);
  if (!resp.error.empty() || resp.status_code >= 400) {
    error_out = !resp.error.empty() ? resp.error : ("HTTP " + std::to_string(resp.status_code) + ": " + resp.body);
    return std::nullopt;
  }
  try {
    const auto j = nlohmann::json::parse(resp.body);
    const std::string access = j.value("access_token", "");
    if (access.empty()) {
      error_out = "Missing access_token in OAuth response";
      return std::nullopt;
    }
    Credential c;
    c.type = "oauth";
    c.access = access;
    c.refresh = j.value("refresh_token", "");
    const std::int64_t expires_in = j.value("expires_in", std::int64_t{3600});
    c.expires = oauth_expiration_ms(expires_in);
    if (c.expires == 0) {
      error_out = "Invalid expires_in in OAuth response";
      return std::nullopt;
    }
    return c;
  } catch (const std::exception& e) {
    error_out = e.what();
    return std::nullopt;
  }
}

std::optional<Credential> auth_refresh_oauth_credential(const OAuthProviderConfig& cfg, const Credential& existing,
                                                        std::string& error_out) {
  if (existing.refresh.empty()) {
    error_out = "Missing refresh_token";
    return std::nullopt;
  }
  const std::string body =
      "grant_type=refresh_token"
      "&client_id=" +
      url_encode(cfg.client_id) + "&refresh_token=" + url_encode(existing.refresh);
  const auto resp =
      http_request("POST", cfg.token_url, {{"Content-Type", "application/x-www-form-urlencoded"}}, body, 30);
  if (!resp.error.empty() || resp.status_code >= 400) {
    error_out = !resp.error.empty() ? resp.error : ("HTTP " + std::to_string(resp.status_code));
    return std::nullopt;
  }
  try {
    const auto j = nlohmann::json::parse(resp.body);
    const std::string access = j.value("access_token", "");
    if (access.empty()) {
      error_out = "Missing access_token in refresh response";
      return std::nullopt;
    }
    Credential c = existing;
    c.type = "oauth";
    c.access = access;
    if (j.contains("refresh_token") && j["refresh_token"].is_string() &&
        !j["refresh_token"].get<std::string>().empty()) {
      c.refresh = j["refresh_token"].get<std::string>();
    }
    const std::int64_t expires_in = j.value("expires_in", std::int64_t{3600});
    c.expires = oauth_expiration_ms(expires_in);
    if (c.expires == 0) {
      error_out = "Invalid expires_in in OAuth response";
      return std::nullopt;
    }
    return c;
  } catch (const std::exception& e) {
    error_out = e.what();
    return std::nullopt;
  }
}

std::pair<AuthState, bool> auth_remove_credential(AuthState state, const std::string& provider) {
  const bool removed = state.credentials.erase(provider) > 0;
  if (removed) auth_save(state);
  return {std::move(state), removed};
}

std::optional<std::string> auth_resolve_api_key(const AuthState& state, const std::string& provider,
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
  if (provider == "azure-openai-responses") return env_or("AZURE_OPENAI_API_KEY");
  if (provider == "mistral") return env_or("MISTRAL_API_KEY");
  if (provider == "amazon-bedrock") return env_or("AWS_BEARER_TOKEN_BEDROCK");
  if (provider == "anthropic") return env_or("ANTHROPIC_API_KEY");
  if (provider == "google" || provider == "google-vertex") {
    if (auto k = env_or("GEMINI_API_KEY")) return k;
    if (auto k = env_or("GOOGLE_API_KEY")) return k;
    return env_or("GOOGLE_CLOUD_API_KEY");
  }
  if (provider == "acp") return std::string("acp-local");
  return std::nullopt;
}

std::optional<std::string> auth_resolve_api_key_mut(AuthState& state, const std::string& provider,
                                                    const std::optional<std::string>& models_json_key) {
  if (auto it = state.credentials.find(provider); it != state.credentials.end()) {
    if (it->second.type == "oauth" && auth_is_credential_expired(it->second) && !it->second.refresh.empty()) {
      if (const auto cfg = auth_get_oauth_provider(provider)) {
        std::string err;
        if (auto refreshed = auth_refresh_oauth_credential(*cfg, it->second, err)) {
          state = auth_set_oauth_credential(std::move(state), provider, std::move(*refreshed));
        }
      }
    }
  }
  return auth_resolve_api_key(state, provider, models_json_key);
}
