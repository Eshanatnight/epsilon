#include "core/mcp.hpp"
#include "core/http.hpp"
#include "core/json_util.hpp"

#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>

static std::string resolve_mcp_env_expr(const std::string& val) {
  if (val.size() >= 4 && val.starts_with("${") && val.back() == '}') {
    if (const char* v = std::getenv(val.substr(2, val.size() - 3).c_str()); v) return std::string(v);
    return "";
  }
  if (!val.empty() && val.front() == '!') {
    FILE* pipe = ::popen(val.substr(1).c_str(), "r");
    if (!pipe) return "";
    std::string out;
    char buf[256];
    while (std::fgets(buf, sizeof(buf), pipe) != nullptr) out.append(buf);
    ::pclose(pipe);
    return trim_str(out);
  }
  return val;
}

static void mcp_save_auth(const McpState& state) {
  const std::filesystem::path p = state.agent_dir / "mcp-auth.json";
  std::error_code ec;
  if (p.has_parent_path()) std::filesystem::create_directories(p.parent_path(), ec);
  nlohmann::json j = nlohmann::json::object();
  for (const auto& [k, v] : state.auth_tokens) j[k] = v;
  std::ofstream ofs(p, std::ios::trunc);
  if (ofs) ofs << j.dump(2) << '\n';
}

McpState mcp_load(const std::filesystem::path& agent_dir, const std::string& cwd) {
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
              st.auth_tokens[k] = v["access_token"].get<std::string>();
            }
          }
        }
      } catch (...) {}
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
          if (val.contains("exposure") && val["exposure"].is_string()) cfg.exposure = val["exposure"].get<std::string>();
          continue;
        }
        McpServerConfig cfg;
        cfg.name = name;
        cfg.type = val.value("type", val.contains("url") ? "http" : "stdio");
        if (cfg.type == "streamable-http") cfg.type = "http";
        cfg.command = val.value("command", "");
        if (val.contains("args") && val["args"].is_array()) {
          for (const auto& a : val["args"]) if (a.is_string()) cfg.args.push_back(a.get<std::string>());
        }
        if (val.contains("env") && val["env"].is_object()) {
          for (const auto& [ek, ev] : val["env"].items()) if (ev.is_string()) cfg.env[ek] = ev.get<std::string>();
        }
        cfg.cwd = val.value("cwd", "");
        cfg.url = val.value("url", "");
        if (val.contains("headers") && val["headers"].is_object()) {
          for (const auto& [hk, hv] : val["headers"].items()) if (hv.is_string()) cfg.headers[hk] = hv.get<std::string>();
        }
        cfg.enabled = val.value("enabled", true);
        cfg.exposure = val.value("exposure", "direct");
        cfg.timeout_seconds = val.value("timeout", 60);
        cfg.description = val.value("description", "");

        McpServerState srv;
        srv.config = std::move(cfg);
        st.servers[name] = std::move(srv);
      }
    } catch (...) {}
  };

  load_file(agent_dir / "mcp.json");
  load_file(std::filesystem::path(cwd) / ".epsilon" / "mcp.json");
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
    if (c.type == "http") {
      item["type"] = "http";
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

static std::optional<nlohmann::json> mcp_rpc_call(
    const McpState& state, McpServerState& st, const std::string& method, const nlohmann::json& params) {
  if (st.config.type == "http") {
    const int id = st.http_next_id++;
    const nlohmann::json req = {{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", params}};
    std::map<std::string, std::string> hdrs = {{"Content-Type", "application/json"}, {"Accept", "application/json, text/event-stream"}};
    for (const auto& [hk, hv] : st.config.headers) hdrs[hk] = resolve_mcp_env_expr(hv);
    if (auto it = state.auth_tokens.find(st.config.name); it != state.auth_tokens.end() && !it->second.empty()) {
      hdrs["Authorization"] = "Bearer " + it->second;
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
      if (j.contains("error")) { st.last_error = j["error"].dump(); return std::nullopt; }
      return j.contains("result") ? j["result"] : nlohmann::json::object();
    } catch (...) {
      st.last_error = "Invalid JSON response from MCP server";
      return std::nullopt;
    }
  }

  if (!st.stdio || st.stdio->write_fd < 0) {
    st.last_error = "Stdio process not running";
    return std::nullopt;
  }
  std::lock_guard<std::mutex> io_lock(st.stdio->io_mutex);
  const int id = st.stdio->next_id++;
  const std::string line = nlohmann::json{{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", params}}.dump() + "\n";
  if (::write(st.stdio->write_fd, line.data(), line.size()) < 0) {
    st.last_error = "Failed to write to MCP stdio";
    return std::nullopt;
  }

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(st.config.timeout_seconds);
  char buf[4096];
  while (std::chrono::steady_clock::now() < deadline) {
    size_t nl = st.stdio->read_buf.find('\n');
    while (nl != std::string::npos) {
      std::string msg_line = st.stdio->read_buf.substr(0, nl);
      st.stdio->read_buf.erase(0, nl + 1);
      if (!msg_line.empty() && msg_line.back() == '\r') msg_line.pop_back();
      if (!msg_line.empty()) {
        try {
          const auto j = nlohmann::json::parse(msg_line);
          if (j.contains("id") && j["id"].is_number_integer() && j["id"].get<int>() == id) {
            if (j.contains("error")) { st.last_error = j["error"].dump(); return std::nullopt; }
            return j.contains("result") ? j["result"] : nlohmann::json::object();
          }
        } catch (...) {}
      }
      nl = st.stdio->read_buf.find('\n');
    }
    struct pollfd pfd{st.stdio->read_fd, POLLIN, 0};
    if (::poll(&pfd, 1, 100) > 0) {
      const ssize_t n = ::read(st.stdio->read_fd, buf, sizeof(buf));
      if (n > 0) st.stdio->read_buf.append(buf, static_cast<size_t>(n));
      else if (n == 0) { st.last_error = "MCP server closed stdout"; return std::nullopt; }
    }
  }
  st.last_error = "MCP request timed out";
  return std::nullopt;
}

McpState mcp_disconnect_server(McpState state, const std::string& name) {
  auto it = state.servers.find(name);
  if (it == state.servers.end()) return state;
  auto& st = it->second;
  if (st.stdio) {
    if (st.stdio->write_fd >= 0) ::close(st.stdio->write_fd);
    if (st.stdio->read_fd >= 0) ::close(st.stdio->read_fd);
    if (st.stdio->pid > 0) {
      ::kill(st.stdio->pid, SIGTERM);
      int status = 0;
      ::waitpid(st.stdio->pid, &status, WNOHANG);
    }
    st.stdio.reset();
  }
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
    if (st.config.command.empty()) { st.last_error = "Missing command"; return state; }
    int in_pipe[2], out_pipe[2];
    if (::pipe(in_pipe) != 0 || ::pipe(out_pipe) != 0) { st.last_error = "pipe() failed"; return state; }
    const pid_t pid = ::fork();
    if (pid < 0) {
      ::close(in_pipe[0]); ::close(in_pipe[1]);
      ::close(out_pipe[0]); ::close(out_pipe[1]);
      st.last_error = "fork() failed";
      return state;
    }
    if (pid == 0) {
      ::close(in_pipe[1]);
      ::close(out_pipe[0]);
      ::dup2(in_pipe[0], STDIN_FILENO);
      ::dup2(out_pipe[1], STDOUT_FILENO);
      const int devnull = ::open("/dev/null", O_WRONLY);
      if (devnull >= 0) { ::dup2(devnull, STDERR_FILENO); ::close(devnull); }
      ::close(in_pipe[0]);
      ::close(out_pipe[1]);
      if (!st.config.cwd.empty()) ::chdir(st.config.cwd.c_str());
      else if (!state.cwd.empty()) ::chdir(state.cwd.c_str());
      for (const auto& [ek, ev] : st.config.env) ::setenv(ek.c_str(), resolve_mcp_env_expr(ev).c_str(), 1);
      std::vector<char*> argv;
      argv.push_back(const_cast<char*>(st.config.command.c_str()));
      for (const auto& a : st.config.args) argv.push_back(const_cast<char*>(a.c_str()));
      argv.push_back(nullptr);
      ::execvp(st.config.command.c_str(), argv.data());
      _exit(127);
    }
    ::close(in_pipe[0]);
    ::close(out_pipe[1]);
    auto conn = std::make_shared<McpStdioConn>();
    conn->pid = pid;
    conn->write_fd = in_pipe[1];
    conn->read_fd = out_pipe[0];
    st.stdio = std::move(conn);
  }

  const auto init_res = mcp_rpc_call(state, st, "initialize", {
      {"protocolVersion", "2024-11-05"},
      {"capabilities", nlohmann::json::object()},
      {"clientInfo", {{"name", "epsilon"}, {"version", "0.1.0"}}}
  });
  if (!init_res) return state;

  if (st.config.type == "stdio" && st.stdio) {
    const std::string line = nlohmann::json{{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}}.dump() + "\n";
    ::write(st.stdio->write_fd, line.data(), line.size());
  }

  const auto list_res = mcp_rpc_call(state, st, "tools/list", nlohmann::json::object());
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
  for (const auto& [name, st] : state.servers) if (st.config.enabled) names.push_back(name);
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

McpState mcp_add_server(McpState state, McpServerConfig cfg) {
  const std::string name = cfg.name;
  state.servers[name] = McpServerState{.config = std::move(cfg)};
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
  mcp_save_auth(state);
  return state;
}

McpState mcp_clear_bearer_token(McpState state, const std::string& server_name) {
  if (state.auth_tokens.erase(server_name) > 0) mcp_save_auth(state);
  return state;
}

ToolResult mcp_call_tool(McpState& state, const std::string& server_name, const std::string& tool_name, const nlohmann::json& args) {
  auto it = state.servers.find(server_name);
  if (it == state.servers.end() || !it->second.connected) {
    return {.content = {{.type = "text", .text = "MCP server not connected: " + server_name}}, .is_error = true};
  }
  const auto res = mcp_rpc_call(state, it->second, "tools/call", {{"name", tool_name}, {"arguments", args}});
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

std::vector<RegisteredTool> mcp_registered_tools(std::shared_ptr<std::mutex> state_mtx, McpState* state_ptr) {
  std::lock_guard<std::mutex> lock(*state_mtx);
  std::vector<RegisteredTool> out;
  for (const auto& [name, st] : state_ptr->servers) {
    if (!st.connected || st.config.exposure == "hidden") continue;
    for (const auto& t : st.tools) {
      const std::string sname = t.server_name;
      const std::string tname = t.tool_name;
      out.push_back({
          {t.registered_name, t.description, t.input_schema},
          [state_mtx, state_ptr, sname, tname](const nlohmann::json& args, ToolContext&) -> ToolResult {
            std::lock_guard<std::mutex> lk(*state_mtx);
            return mcp_call_tool(*state_ptr, sname, tname, args);
          }
      });
    }
  }
  return out;
}
