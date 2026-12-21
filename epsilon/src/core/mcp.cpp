#include "core/mcp.hpp"
#include "core/http.hpp"
#include "core/json_util.hpp"
#include "core/process.hpp"

#include "mcp_sse_client.h"
#include "mcp_stdio_client.h"

#include <csignal>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <stdexcept>

static std::string resolve_mcp_env_expr(const std::string& val) {
  if (val.size() >= 4 && val.starts_with("${") && val.back() == '}') {
    if (const char* v = std::getenv(val.substr(2, val.size() - 3).c_str()); v) return std::string(v);
    return "";
  }
  if (!val.empty() && val.front() == '!') {
    if (auto out = run_shell_capture(val.substr(1))) return trim_str(*out);
    return "";
  }
  return val;
}

static void mcp_save_auth(const McpState& state) {
  const std::filesystem::path p = state.agent_dir / "mcp-auth.json";
  std::error_code ec;
  if (p.has_parent_path()) std::filesystem::create_directories(p.parent_path(), ec);
  nlohmann::json j = nlohmann::json::object();
  for (const auto& [k, v] : state.auth_tokens) j[k] = v;
  for (const auto& [k, ot] : state.oauth_tokens) {
    nlohmann::json obj = {{"access_token", ot.access_token}};
    if (!ot.refresh_token.empty()) obj["refresh_token"] = ot.refresh_token;
    if (ot.expires_at > 0) obj["expires_at"] = ot.expires_at;
    if (!ot.token_endpoint.empty()) obj["token_endpoint"] = ot.token_endpoint;
    if (!ot.client_id.empty()) obj["client_id"] = ot.client_id;
    j[k] = std::move(obj);
  }
  std::ofstream ofs(p, std::ios::trunc);
  if (ofs) ofs << j.dump(2) << '\n';
}

static std::optional<std::string> mcp_resolve_auth_token(McpState& state, const std::string& server_name) {
  if (auto oit = state.oauth_tokens.find(server_name); oit != state.oauth_tokens.end()) {
    auto& ot = oit->second;
    if (ot.expires_at > 0 && now_ms() + 60000 >= ot.expires_at && !ot.refresh_token.empty() &&
        !ot.token_endpoint.empty()) {
      const std::string body = "grant_type=refresh_token&refresh_token=" + ot.refresh_token +
                               (ot.client_id.empty() ? "" : ("&client_id=" + ot.client_id));
      const auto resp =
          http_request("POST", ot.token_endpoint, {{"Content-Type", "application/x-www-form-urlencoded"}}, body, 30);
      if (resp.error.empty() && resp.status_code < 400) {
        try {
          const auto j = nlohmann::json::parse(resp.body);
          if (j.contains("access_token") && j["access_token"].is_string()) {
            ot.access_token = j["access_token"].get<std::string>();
            if (j.contains("refresh_token") && j["refresh_token"].is_string())
              ot.refresh_token = j["refresh_token"].get<std::string>();
            const auto expires_in = j.value("expires_in", std::int64_t{3600});
            const auto now = now_ms();
            ot.expires_at = expires_in > 0 && expires_in <= std::numeric_limits<std::int64_t>::max() / 1000 &&
                                    now <= std::numeric_limits<std::int64_t>::max() - expires_in * 1000
                                ? now + expires_in * 1000
                                : 0;
            mcp_save_auth(state);
          }
        } catch (const nlohmann::json::exception&) {}
      }
    }
    if (!ot.access_token.empty()) return ot.access_token;
  }
  if (auto it = state.auth_tokens.find(server_name); it != state.auth_tokens.end() && !it->second.empty()) {
    return it->second;
  }
  return std::nullopt;
}

McpState mcp_load(const std::filesystem::path& agent_dir, const std::string& cwd, bool trust_project) {
  McpState st;
  st.agent_dir = agent_dir;
  st.cwd = cwd;

  std::error_code ec;
  const std::filesystem::path auth_p = agent_dir / "mcp-auth.json";
  if (std::filesystem::exists(auth_p, ec)) {
    std::ifstream ifs(auth_p);
    if (ifs) {
      try {
        const auto j = nlohmann::json::parse(ifs);
        if (j.is_object()) {
          for (const auto& [k, v] : j.items()) {
            if (v.is_string()) st.auth_tokens[k] = v.get<std::string>();
            else if (v.is_object() && v.contains("access_token") && v["access_token"].is_string()) {
              McpOAuthToken ot;
              ot.access_token = v["access_token"].get<std::string>();
              ot.refresh_token = v.value("refresh_token", "");
              ot.expires_at = v.value("expires_at", std::int64_t{0});
              ot.token_endpoint = v.value("token_endpoint", "");
              ot.client_id = v.value("client_id", "");
              st.auth_tokens[k] = ot.access_token;
              st.oauth_tokens[k] = std::move(ot);
            }
          }
        }
      } catch (const nlohmann::json::exception&) {}
    }
  }

  auto load_file = [&](const std::filesystem::path& p) {
    if (!std::filesystem::exists(p, ec)) return;
    std::ifstream ifs(p);
    if (!ifs) return;
    try {
      const auto j = nlohmann::json::parse(ifs);
      if (!j.contains("mcpServers") || !j["mcpServers"].is_object()) return;
      for (const auto& [name, val] : j["mcpServers"].items()) {
        if (!val.is_object()) continue;
        const bool is_override = !val.contains("command") && !val.contains("url") && !val.contains("type");
        if (is_override && st.servers.contains(name)) {
          auto& cfg = st.servers[name].config;
          if (val.contains("enabled") && val["enabled"].is_boolean()) cfg.enabled = val["enabled"].get<bool>();
          if (val.contains("exposure") && val["exposure"].is_string())
            cfg.exposure = val["exposure"].get<std::string>();
          continue;
        }
        McpServerConfig cfg;
        cfg.name = name;
        cfg.type = val.value("type", val.contains("url") ? "http" : "stdio");
        if (cfg.type == "streamable-http") cfg.type = "http";
        cfg.command = val.value("command", "");
        if (val.contains("args") && val["args"].is_array()) {
          for (const auto& a : val["args"])
            if (a.is_string()) cfg.args.push_back(a.get<std::string>());
        }
        if (val.contains("env") && val["env"].is_object()) {
          for (const auto& [ek, ev] : val["env"].items())
            if (ev.is_string()) cfg.env[ek] = ev.get<std::string>();
        }
        cfg.cwd = val.value("cwd", "");
        cfg.url = val.value("url", "");
        if (val.contains("headers") && val["headers"].is_object()) {
          for (const auto& [hk, hv] : val["headers"].items())
            if (hv.is_string()) cfg.headers[hk] = hv.get<std::string>();
        }
        cfg.enabled = val.value("enabled", true);
        cfg.exposure = val.value("exposure", "direct");
        cfg.timeout_seconds = val.value("timeout", 60);
        cfg.description = val.value("description", "");

        McpServerState srv;
        srv.config = std::move(cfg);
        st.servers[name] = std::move(srv);
      }
    } catch (const nlohmann::json::exception&) {}
  };

  load_file(agent_dir / "mcp.json");
  if (trust_project) {
    load_file(std::filesystem::path(cwd) / ".epsilon" / "mcp.json");
  }
  return st;
}

void mcp_save_user_config(const McpState& state) {
  const std::filesystem::path p = state.agent_dir / "mcp.json";
  std::error_code ec;
  if (p.has_parent_path()) std::filesystem::create_directories(p.parent_path(), ec);
  nlohmann::json mcp_servers = nlohmann::json::object();
  for (const auto& [name, st] : state.servers) {
    const auto& c = st.config;
    nlohmann::json item = {{"enabled", c.enabled}, {"exposure", c.exposure}};
    if (c.type == "http" || c.type == "sse") {
      item["type"] = c.type;
      item["url"] = c.url;
      if (!c.headers.empty()) item["headers"] = c.headers;
    } else {
      item["type"] = "stdio";
      item["command"] = c.command;
      if (!c.args.empty()) item["args"] = c.args;
      if (!c.env.empty()) item["env"] = c.env;
      if (!c.cwd.empty()) item["cwd"] = c.cwd;
    }
    mcp_servers[name] = std::move(item);
  }
  std::ofstream ofs(p, std::ios::trunc);
  if (ofs) ofs << nlohmann::json{{"mcpServers", mcp_servers}}.dump(2) << '\n';
}

static std::pair<std::string, std::string> split_sse_url(const std::string& url) {
  const std::size_t scheme_end = url.find("://");
  const std::size_t host_start = (scheme_end == std::string::npos) ? 0 : scheme_end + 3;
  const std::size_t path_start = url.find('/', host_start);
  if (path_start == std::string::npos) return {url, "/sse"};
  return {url.substr(0, path_start), url.substr(path_start)};
}

static std::optional<nlohmann::json> mcp_http_rpc_call(McpState& state, McpServerState& st, const std::string& method,
                                                       const nlohmann::json& params) {
  const int id = st.http_next_id++;
  const nlohmann::json req = {{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", params}};
  std::map<std::string, std::string> hdrs = {{"Content-Type", "application/json"},
                                             {"Accept", "application/json, text/event-stream"}};
  for (const auto& [hk, hv] : st.config.headers) hdrs[hk] = resolve_mcp_env_expr(hv);
  if (const auto tok = mcp_resolve_auth_token(state, st.config.name)) {
    hdrs["Authorization"] = "Bearer " + *tok;
  }
  if (!st.http_session_id.empty()) hdrs["Mcp-Session-Id"] = st.http_session_id;

  const auto resp = http_request("POST", st.config.url, hdrs, req.dump(), st.config.timeout_seconds);
  if (!resp.error.empty() || resp.status_code >= 400) {
    st.last_error = !resp.error.empty() ? resp.error : ("HTTP " + std::to_string(resp.status_code));
    return std::nullopt;
  }
  if (auto it = resp.headers.find("mcp-session-id"); it != resp.headers.end()) st.http_session_id = it->second;
  try {
    const auto j = nlohmann::json::parse(resp.body);
    if (j.contains("error")) {
      st.last_error = j["error"].dump();
      return std::nullopt;
    }
    return j.contains("result") ? j["result"] : nlohmann::json::object();
  } catch (const nlohmann::json::exception&) {
    st.last_error = "Invalid JSON response from MCP server";
    return std::nullopt;
  }
}

McpState mcp_disconnect_server(McpState state, const std::string& name) {
  auto it = state.servers.find(name);
  if (it == state.servers.end()) return state;
  auto& st = it->second;
  st.client.reset();
  st.connected = false;
  st.tools.clear();
  return state;
}

McpState mcp_disconnect_all(McpState state) {
  std::vector<std::string> names;
  for (const auto& [k, _] : state.servers) names.push_back(k);
  for (const auto& n : names) state = mcp_disconnect_server(std::move(state), n);
  return state;
}

McpState mcp_connect_server(McpState state, const std::string& name) {
  state = mcp_disconnect_server(std::move(state), name);
  auto it = state.servers.find(name);
  if (it == state.servers.end()) return state;
  auto& st = it->second;
  st.last_error.clear();
  st.tools.clear();
  if (!st.config.enabled) return state;

  if (st.config.type == "stdio") {
#if !defined(_WIN32)
    std::signal(SIGPIPE, SIG_IGN);
#endif
    if (st.config.command.empty()) {
      st.last_error = "Missing command";
      return state;
    }
    std::string cmd = st.config.command;
    for (const auto& a : st.config.args) {
      cmd += " ";
      cmd += a;
    }
    mcp::json env_json = mcp::json::object();
    for (const auto& [ek, ev] : st.config.env) env_json[ek] = resolve_mcp_env_expr(ev);

    try {
      auto client = std::make_shared<mcp::stdio_client>(cmd, env_json);
      if (!client->initialize("epsilon", "0.1.0")) {
        st.last_error = "Failed to initialize stdio MCP server";
        return state;
      }
      for (const auto& t : client->get_tools()) {
        McpToolInfo info;
        info.server_name = name;
        info.tool_name = t.name;
        info.registered_name = "mcp__" + name + "__" + t.name;
        info.description = t.description;
        info.input_schema = t.parameters_schema.is_object() ? nlohmann::json::parse(t.parameters_schema.dump())
                                                            : nlohmann::json{{"type", "object"}};
        if (!info.tool_name.empty()) st.tools.push_back(std::move(info));
      }
      st.client = std::move(client);
      st.connected = true;
    } catch (const std::exception& e) {
      st.last_error = e.what();
    }
    return state;
  }

  if (st.config.type == "sse") {
    if (st.config.url.empty()) {
      st.last_error = "Missing URL";
      return state;
    }
    try {
      const auto [scheme_host_port, endpoint] = split_sse_url(st.config.url);
      auto client = std::make_shared<mcp::sse_client>(scheme_host_port, endpoint);
      client->set_timeout(st.config.timeout_seconds);
      for (const auto& [hk, hv] : st.config.headers) client->set_header(hk, resolve_mcp_env_expr(hv));
      if (const auto tok = mcp_resolve_auth_token(state, st.config.name)) {
        client->set_auth_token(*tok);
      }
      if (!client->initialize("epsilon", "0.1.0")) {
        st.last_error = "Failed to initialize SSE MCP server";
        return state;
      }
      for (const auto& t : client->get_tools()) {
        McpToolInfo info;
        info.server_name = name;
        info.tool_name = t.name;
        info.registered_name = "mcp__" + name + "__" + t.name;
        info.description = t.description;
        info.input_schema = t.parameters_schema.is_object() ? nlohmann::json::parse(t.parameters_schema.dump())
                                                            : nlohmann::json{{"type", "object"}};
        if (!info.tool_name.empty()) st.tools.push_back(std::move(info));
      }
      st.client = std::move(client);
      st.connected = true;
    } catch (const std::exception& e) {
      st.last_error = e.what();
    }
    return state;
  }

  const auto init_res = mcp_http_rpc_call(state, st, "initialize",
                                          {{"protocolVersion", "2024-11-05"},
                                           {"capabilities", nlohmann::json::object()},
                                           {"clientInfo", {{"name", "epsilon"}, {"version", "0.1.0"}}}});
  if (!init_res) return state;

  const auto list_res = mcp_http_rpc_call(state, st, "tools/list", nlohmann::json::object());
  if (list_res && list_res->contains("tools") && (*list_res)["tools"].is_array()) {
    for (const auto& t : (*list_res)["tools"]) {
      McpToolInfo info;
      info.server_name = name;
      info.tool_name = t.value("name", "");
      info.registered_name = "mcp__" + name + "__" + info.tool_name;
      info.description = t.value("description", "");
      info.input_schema = t.contains("inputSchema") ? t["inputSchema"] : nlohmann::json{{"type", "object"}};
      if (!info.tool_name.empty()) st.tools.push_back(std::move(info));
    }
  }
  st.connected = true;
  return state;
}

McpState mcp_connect_all(McpState state) {
  std::vector<std::string> names;
  for (const auto& [name, st] : state.servers)
    if (st.config.enabled) names.push_back(name);
  for (const auto& n : names) state = mcp_connect_server(std::move(state), n);
  return state;
}

McpState mcp_set_enabled(McpState state, const std::string& name, bool enabled) {
  auto it = state.servers.find(name);
  if (it == state.servers.end()) return state;
  it->second.config.enabled = enabled;
  mcp_save_user_config(state);
  return enabled ? mcp_connect_server(std::move(state), name) : mcp_disconnect_server(std::move(state), name);
}

McpState mcp_set_exposure(McpState state, const std::string& name, const std::string& exposure) {
  if (auto it = state.servers.find(name); it != state.servers.end()) {
    it->second.config.exposure = exposure;
    mcp_save_user_config(state);
  }
  return state;
}

McpState mcp_add_server(McpState state, const McpServerConfig& cfg) {
  const std::string name = cfg.name;
  state.servers[name] = McpServerState{.config = cfg};
  mcp_save_user_config(state);
  return mcp_connect_server(std::move(state), name);
}

std::pair<McpState, bool> mcp_remove_server(McpState state, const std::string& name) {
  state = mcp_disconnect_server(std::move(state), name);
  const bool erased = state.servers.erase(name) > 0;
  if (erased) mcp_save_user_config(state);
  return {std::move(state), erased};
}

McpState mcp_set_bearer_token(McpState state, const std::string& server_name, const std::string& token) {
  state.auth_tokens[server_name] = token;
  state.oauth_tokens.erase(server_name);
  mcp_save_auth(state);
  return state;
}

McpState mcp_set_oauth_token(McpState state, const std::string& server_name, const McpOAuthToken& token) {
  state.auth_tokens[server_name] = token.access_token;
  state.oauth_tokens[server_name] = token;
  mcp_save_auth(state);
  return state;
}

McpState mcp_clear_bearer_token(McpState state, const std::string& server_name) {
  const bool a = state.auth_tokens.erase(server_name) > 0;
  const bool b = state.oauth_tokens.erase(server_name) > 0;
  if (a || b) mcp_save_auth(state);
  return state;
}

ToolResult mcp_call_tool(McpState& state, const std::string& server_name, const std::string& tool_name,
                         const nlohmann::json& args) {
  auto it = state.servers.find(server_name);
  if (it == state.servers.end() || !it->second.connected) {
    return {.content = {{.type = "text", .text = "MCP server not connected: " + server_name}}, .is_error = true};
  }
  std::optional<nlohmann::json> res;
  if (it->second.client) {
    try {
      const mcp::json mcp_args = mcp::json::parse(args.dump());
      const mcp::json mcp_res = it->second.client->call_tool(tool_name, mcp_args);
      res = nlohmann::json::parse(mcp_res.dump());
    } catch (const std::exception& e) {
      it->second.last_error = e.what();
      return {.content = {{.type = "text", .text = "MCP tool error: " + it->second.last_error}}, .is_error = true};
    }
  } else {
    res = mcp_http_rpc_call(state, it->second, "tools/call", {{"name", tool_name}, {"arguments", args}});
  }
  if (!res) {
    return {.content = {{.type = "text", .text = "MCP tool error: " + it->second.last_error}}, .is_error = true};
  }
  ToolResult out;
  out.is_error = res->value("isError", false);
  if (res->contains("content") && (*res)["content"].is_array()) {
    for (const auto& item : (*res)["content"]) out.content.push_back(content_block_from_json(item));
  }
  if (out.content.empty()) out.content.push_back({.type = "text", .text = res->dump()});
  return out;
}

ToolResult mcp_list_resources(McpState& state, const std::string& server_name, const std::string& cursor) {
  auto it = state.servers.find(server_name);
  if (it == state.servers.end() || !it->second.connected) {
    return {.content = {{.type = "text", .text = "MCP server not connected: " + server_name}}, .is_error = true};
  }
  if (it->second.client) {
    try {
      const mcp::json res = it->second.client->list_resources(cursor);
      return {.content = {{.type = "text", .text = res.dump(2)}}};
    } catch (const std::exception& e) {
      return {.content = {{.type = "text", .text = e.what()}}, .is_error = true};
    }
  }
  nlohmann::json params = nlohmann::json::object();
  if (!cursor.empty()) params["cursor"] = cursor;
  const auto res = mcp_http_rpc_call(state, it->second, "resources/list", params);
  if (!res) return {.content = {{.type = "text", .text = it->second.last_error}}, .is_error = true};
  return {.content = {{.type = "text", .text = res->dump(2)}}};
}

ToolResult mcp_list_resource_templates(McpState& state, const std::string& server_name) {
  auto it = state.servers.find(server_name);
  if (it == state.servers.end() || !it->second.connected) {
    return {.content = {{.type = "text", .text = "MCP server not connected: " + server_name}}, .is_error = true};
  }
  if (it->second.client) {
    try {
      const mcp::json res = it->second.client->list_resource_templates();
      return {.content = {{.type = "text", .text = res.dump(2)}}};
    } catch (const std::exception& e) {
      return {.content = {{.type = "text", .text = e.what()}}, .is_error = true};
    }
  }
  const auto res = mcp_http_rpc_call(state, it->second, "resources/templates/list", nlohmann::json::object());
  if (!res) return {.content = {{.type = "text", .text = it->second.last_error}}, .is_error = true};
  return {.content = {{.type = "text", .text = res->dump(2)}}};
}

ToolResult mcp_read_resource(McpState& state, const std::string& server_name, const std::string& uri) {
  auto it = state.servers.find(server_name);
  if (it == state.servers.end() || !it->second.connected) {
    return {.content = {{.type = "text", .text = "MCP server not connected: " + server_name}}, .is_error = true};
  }
  if (it->second.client) {
    try {
      const mcp::json res = it->second.client->read_resource(uri);
      return {.content = {{.type = "text", .text = res.dump(2)}}};
    } catch (const std::exception& e) {
      return {.content = {{.type = "text", .text = e.what()}}, .is_error = true};
    }
  }
  const auto res = mcp_http_rpc_call(state, it->second, "resources/read", {{"uri", uri}});
  if (!res) return {.content = {{.type = "text", .text = it->second.last_error}}, .is_error = true};
  return {.content = {{.type = "text", .text = res->dump(2)}}};
}

std::vector<RegisteredTool> mcp_registered_tools(std::shared_ptr<std::mutex> state_mtx,
                                                 std::shared_ptr<McpState> state_ptr) {
  if (!state_mtx || !state_ptr) return {};
  std::lock_guard<std::mutex> lock(*state_mtx);
  std::vector<RegisteredTool> out;
  bool any_connected = false;
  bool any_deferred = false;
  for (const auto& [name, st] : state_ptr->servers) {
    if (!st.connected) continue;
    any_connected = true;
    if (st.config.exposure == "hidden" || st.config.exposure == "codemode") continue;
    if (st.config.exposure == "deferred") {
      any_deferred = true;
      for (const auto& t : st.tools) {
        if (!state_ptr->activated_deferred_tools.contains(t.registered_name)) continue;
        const std::string sname = t.server_name;
        const std::string tname = t.tool_name;
        out.push_back({{t.registered_name, t.description, t.input_schema},
                       [state_mtx, state_ptr, sname, tname](const nlohmann::json& args, ToolContext&) -> ToolResult {
                         std::lock_guard<std::mutex> lk(*state_mtx);
                         return mcp_call_tool(*state_ptr, sname, tname, args);
                       }});
      }
      continue;
    }
    for (const auto& t : st.tools) {
      const std::string sname = t.server_name;
      const std::string tname = t.tool_name;
      out.push_back({{t.registered_name, t.description, t.input_schema},
                     [state_mtx, state_ptr, sname, tname](const nlohmann::json& args, ToolContext&) -> ToolResult {
                       std::lock_guard<std::mutex> lk(*state_mtx);
                       return mcp_call_tool(*state_ptr, sname, tname, args);
                     }});
    }
  }
  if (any_deferred) {
    out.push_back({{"tool_search",
                    "Search and activate deferred MCP tools by keyword",
                    {{"type", "object"},
                     {"properties", {{"query", {{"type", "string"}, {"description", "Search query"}}}}},
                     {"required", {"query"}}}},
                   [state_mtx, state_ptr](const nlohmann::json& args, ToolContext&) -> ToolResult {
                     std::lock_guard<std::mutex> lk(*state_mtx);
                     const std::string q = to_lower_str(args.value("query", ""));
                     nlohmann::json matched = nlohmann::json::array();
                     for (const auto& [name, st] : state_ptr->servers) {
                       if (!st.connected || st.config.exposure != "deferred") continue;
                       for (const auto& t : st.tools) {
                         if (q.empty() || to_lower_str(t.registered_name).find(q) != std::string::npos ||
                             to_lower_str(t.description).find(q) != std::string::npos) {
                           state_ptr->activated_deferred_tools.insert(t.registered_name);
                           matched.push_back({{"name", t.registered_name}, {"description", t.description}});
                         }
                       }
                     }
                     return {.content = {{.type = "text", .text = matched.dump(2)}}};
                   }});
  }
  if (any_connected) {
    out.push_back({{"list_mcp_resources",
                    "List resources exposed by a connected MCP server",
                    {{"type", "object"},
                     {"properties", {{"server", {{"type", "string"}}}, {"cursor", {{"type", "string"}}}}},
                     {"required", {"server"}}}},
                   [state_mtx, state_ptr](const nlohmann::json& args, ToolContext&) -> ToolResult {
                     std::lock_guard<std::mutex> lk(*state_mtx);
                     return mcp_list_resources(*state_ptr, args.value("server", ""), args.value("cursor", ""));
                   }});
    out.push_back({{"list_mcp_resource_templates",
                    "List resource templates exposed by a connected MCP server",
                    {{"type", "object"}, {"properties", {{"server", {{"type", "string"}}}}}, {"required", {"server"}}}},
                   [state_mtx, state_ptr](const nlohmann::json& args, ToolContext&) -> ToolResult {
                     std::lock_guard<std::mutex> lk(*state_mtx);
                     return mcp_list_resource_templates(*state_ptr, args.value("server", ""));
                   }});
    out.push_back({{"read_mcp_resource",
                    "Read a resource URI from a connected MCP server",
                    {{"type", "object"},
                     {"properties", {{"server", {{"type", "string"}}}, {"uri", {{"type", "string"}}}}},
                     {"required", {"server", "uri"}}}},
                   [state_mtx, state_ptr](const nlohmann::json& args, ToolContext&) -> ToolResult {
                     std::lock_guard<std::mutex> lk(*state_mtx);
                     return mcp_read_resource(*state_ptr, args.value("server", ""), args.value("uri", ""));
                   }});
  }
  return out;
}
