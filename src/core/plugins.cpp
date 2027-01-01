#include "core/plugins.hpp"
#include "core/json_util.hpp"
#include "core/lua_plugin.hpp"
#include "core/process.hpp"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <fstream>
#include <regex>
#include <set>
#include <sstream>

namespace {

std::filesystem::path home_dir_path() {
  if (const char* h = std::getenv("HOME"); h && *h) return std::filesystem::path(h);
#if defined(_WIN32)
  if (const char* u = std::getenv("USERPROFILE"); u && *u) return std::filesystem::path(u);
#endif
  return std::filesystem::current_path();
}

std::string expand_plugin_vars(std::string s, const std::string& plugin_root) {
  auto replace_all = [&](const std::string& needle, const std::string& repl) {
    std::size_t pos = 0;
    while ((pos = s.find(needle, pos)) != std::string::npos) {
      s.replace(pos, needle.size(), repl);
      pos += repl.size();
    }
  };
  replace_all("${PLUGIN_ROOT}", plugin_root);
  replace_all("${CLAUDE_PLUGIN_ROOT}", plugin_root);
  return s;
}

std::optional<std::filesystem::path> find_manifest_path(const std::filesystem::path& dir) {
  std::error_code ec;
  const std::filesystem::path candidates[] = {
      dir / "plugin.json",
      dir / ".plugin" / "plugin.json",
      dir / ".claude-plugin" / "plugin.json",
  };
  for (const auto& p : candidates) {
    if (std::filesystem::exists(p, ec) && std::filesystem::is_regular_file(p, ec)) return p;
  }
  return std::nullopt;
}

std::optional<nlohmann::json> read_json_file(const std::filesystem::path& p) {
  std::error_code ec;
  if (!std::filesystem::exists(p, ec) || !std::filesystem::is_regular_file(p, ec)) return std::nullopt;
  std::ifstream ifs(p);
  if (!ifs) return std::nullopt;
  try {
    return nlohmann::json::parse(ifs);
  } catch (const nlohmann::json::exception&) {
    return std::nullopt;
  }
}

void parse_plugin_mcp(const std::filesystem::path& root, const std::string& root_str, AgentPlugin& out) {
  const std::filesystem::path candidates[] = {root / "mcp.json", root / ".mcp.json"};
  for (const auto& p : candidates) {
    const auto j_opt = read_json_file(p);
    if (!j_opt || !j_opt->is_object()) continue;
    const auto& j = *j_opt;
    if (!j.contains("mcpServers") || !j["mcpServers"].is_object()) continue;

    for (const auto& [name, val] : j["mcpServers"].items()) {
      if (!val.is_object()) continue;
      McpServerConfig cfg;
      cfg.name = name;
      cfg.type = val.value("type", val.contains("url") ? "http" : "stdio");
      if (cfg.type == "streamable-http") cfg.type = "http";
      cfg.command = expand_plugin_vars(val.value("command", ""), root_str);
      if (val.contains("args") && val["args"].is_array()) {
        for (const auto& a : val["args"]) {
          if (a.is_string()) cfg.args.push_back(expand_plugin_vars(a.get<std::string>(), root_str));
        }
      }
      if (val.contains("env") && val["env"].is_object()) {
        for (const auto& [ek, ev] : val["env"].items()) {
          if (ev.is_string()) cfg.env[ek] = expand_plugin_vars(ev.get<std::string>(), root_str);
        }
      }
      cfg.cwd = expand_plugin_vars(val.value("cwd", ""), root_str);
      cfg.url = expand_plugin_vars(val.value("url", ""), root_str);
      if (val.contains("headers") && val["headers"].is_object()) {
        for (const auto& [hk, hv] : val["headers"].items()) {
          if (hv.is_string()) cfg.headers[hk] = expand_plugin_vars(hv.get<std::string>(), root_str);
        }
      }
      cfg.enabled = val.value("enabled", true);
      cfg.exposure = val.value("exposure", "direct");
      cfg.timeout_seconds = val.value("timeout", 60);
      cfg.description = val.value("description", "");
      out.mcp_servers[name] = std::move(cfg);
    }
    break;
  }
}

void parse_hook_entries(const nlohmann::json& arr, const std::string& event, const std::string& default_matcher,
                        const std::string& plugin_name, const std::string& root_str, std::vector<PluginHook>& out) {
  if (!arr.is_array()) return;
  for (const auto& item : arr) {
    if (!item.is_object()) continue;
    const std::string matcher = item.value("matcher", default_matcher);
    if (item.contains("hooks") && item["hooks"].is_array()) {
      parse_hook_entries(item["hooks"], event, matcher, plugin_name, root_str, out);
      continue;
    }
    const std::string cmd = expand_plugin_vars(item.value("command", ""), root_str);
    if (cmd.empty()) continue;
    PluginHook hk;
    hk.event = event;
    hk.matcher = matcher;
    hk.command = cmd;
    if (item.contains("args") && item["args"].is_array()) {
      for (const auto& a : item["args"]) {
        if (a.is_string()) hk.args.push_back(expand_plugin_vars(a.get<std::string>(), root_str));
      }
    }
    hk.timeout_seconds = item.value("timeout", 30);
    hk.plugin_name = plugin_name;
    hk.plugin_root = root_str;
    out.push_back(std::move(hk));
  }
}

void parse_plugin_hooks(const std::filesystem::path& root, const std::string& root_str, AgentPlugin& out) {
  const std::filesystem::path candidates[] = {root / "hooks.json", root / "hooks" / "hooks.json"};
  for (const auto& p : candidates) {
    const auto j_opt = read_json_file(p);
    if (!j_opt || !j_opt->is_object()) continue;
    const auto& j = *j_opt;
    const nlohmann::json& hooks_obj = (j.contains("hooks") && j["hooks"].is_object()) ? j["hooks"] : j;
    for (const auto& [event, val] : hooks_obj.items()) {
      if (event == "$schema") continue;
      parse_hook_entries(val, event, "", out.name, root_str, out.hooks);
    }
    break;
  }
}

bool matcher_matches(const std::string& matcher, const nlohmann::json& payload) {
  if (matcher.empty() || matcher == "*") return true;
  const std::string target = payload.value("toolName", "");
  if (target.empty()) return true;
  try {
    return std::regex_search(target, std::regex(matcher));
  } catch (const std::regex_error&) {
    return target.contains(matcher);
  }
}

struct ExecOutput {
  int exit_code = 0;
  std::string stdout_text;
  std::string stderr_text;
};

#if defined(_WIN32)
ExecOutput run_hook_process(const PluginHook& hk, const std::string& stdin_payload, const std::string& cwd) {
  ExecOutput res;
  HANDLE child_in, parent_in, child_out, parent_out, child_err, parent_err;
  if (!win_create_pipe(child_in, parent_in, true) || !win_create_pipe(child_out, parent_out, false) ||
      !win_create_pipe(child_err, parent_err, false)) {
    res.exit_code = -1;
    res.stderr_text = "pipe() failed";
    return res;
  }

  std::vector<std::string> argv;
  if (hk.args.empty()) {
    argv = {"cmd.exe", "/c", hk.command};
  } else {
    argv.push_back(hk.command);
    argv.insert(argv.end(), hk.args.begin(), hk.args.end());
  }
  std::wstring cmdline = win_build_command_line(argv);
  std::vector<wchar_t> env_block = win_build_environment_block(
      {{"PLUGIN_ROOT", hk.plugin_root}, {"CLAUDE_PLUGIN_ROOT", hk.plugin_root}, {"EPSILON_HOOK_EVENT", hk.event}});

  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdInput = child_in;
  si.hStdOutput = child_out;
  si.hStdError = child_err;
  PROCESS_INFORMATION pi{};
  const std::wstring wcwd = cwd.empty() ? std::wstring() : utf8_to_wide(cwd);
  const BOOL ok =
      ::CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
                       env_block.data(), cwd.empty() ? nullptr : wcwd.c_str(), &si, &pi);
  ::CloseHandle(child_in);
  ::CloseHandle(child_out);
  ::CloseHandle(child_err);
  if (!ok) {
    ::CloseHandle(parent_in);
    ::CloseHandle(parent_out);
    ::CloseHandle(parent_err);
    res.exit_code = -1;
    res.stderr_text = "CreateProcess failed";
    return res;
  }
  ::CloseHandle(pi.hThread);

  UniqueFd in_fd(::_open_osfhandle(reinterpret_cast<intptr_t>(parent_in), _O_WRONLY));
  UniqueFd out_fd(::_open_osfhandle(reinterpret_cast<intptr_t>(parent_out), _O_RDONLY));
  UniqueFd err_fd(::_open_osfhandle(reinterpret_cast<intptr_t>(parent_err), _O_RDONLY));

  if (!stdin_payload.empty()) {
    std::size_t off = 0;
    while (off < stdin_payload.size()) {
      const auto n = pipe_write(in_fd.get(), stdin_payload.data() + off, stdin_payload.size() - off);
      if (n <= 0) break;
      off += static_cast<std::size_t>(n);
    }
  }
  in_fd.reset();

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(std::max(1, hk.timeout_seconds));
  bool out_open = true, err_open = true;
  while ((out_open || err_open) && std::chrono::steady_clock::now() < deadline) {
    bool any = false;
    if (out_open) {
      const auto st = win_read_pipe_nonblocking(out_fd.get(), res.stdout_text);
      if (st == PipeReadStatus::Closed) out_open = false;
      else if (st == PipeReadStatus::Data) any = true;
    }
    if (err_open) {
      const auto st = win_read_pipe_nonblocking(err_fd.get(), res.stderr_text);
      if (st == PipeReadStatus::Closed) err_open = false;
      else if (st == PipeReadStatus::Data) any = true;
    }
    if (!any) ::Sleep(50);
  }
  out_fd.reset();
  err_fd.reset();

  if (::WaitForSingleObject(pi.hProcess, 0) != WAIT_OBJECT_0) {
    if (out_open || err_open) ::TerminateProcess(pi.hProcess, 1);
    ::WaitForSingleObject(pi.hProcess, INFINITE);
  }
  DWORD exit_code = 0;
  ::GetExitCodeProcess(pi.hProcess, &exit_code);
  ::CloseHandle(pi.hProcess);
  res.exit_code = static_cast<int>(exit_code);
  return res;
}
#else
ExecOutput run_hook_process(const PluginHook& hk, const std::string& stdin_payload, const std::string& cwd) {
  ExecOutput res;
  int in_pipe[2], out_pipe[2], err_pipe[2];
  if (::pipe(in_pipe) != 0 || ::pipe(out_pipe) != 0 || ::pipe(err_pipe) != 0) {
    res.exit_code = -1;
    res.stderr_text = "pipe() failed";
    return res;
  }

  std::vector<char*> argv;
  if (!hk.args.empty()) {
    argv.reserve(hk.args.size() + 2);
    argv.push_back(const_cast<char*>(hk.command.c_str()));
    for (const auto& a : hk.args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
  }

  const pid_t pid = ::fork();
  if (pid < 0) {
    ::close(in_pipe[0]);
    ::close(in_pipe[1]);
    ::close(out_pipe[0]);
    ::close(out_pipe[1]);
    ::close(err_pipe[0]);
    ::close(err_pipe[1]);
    res.exit_code = -1;
    res.stderr_text = "fork() failed";
    return res;
  }

  if (pid == 0) {
    ::close(in_pipe[1]);
    ::close(out_pipe[0]);
    ::close(err_pipe[0]);
    ::dup2(in_pipe[0], STDIN_FILENO);
    ::dup2(out_pipe[1], STDOUT_FILENO);
    ::dup2(err_pipe[1], STDERR_FILENO);
    ::close(in_pipe[0]);
    ::close(out_pipe[1]);
    ::close(err_pipe[1]);

    if (!cwd.empty()) ::chdir(cwd.c_str());
    ::setenv("PLUGIN_ROOT", hk.plugin_root.c_str(), 1);
    ::setenv("CLAUDE_PLUGIN_ROOT", hk.plugin_root.c_str(), 1);
    ::setenv("EPSILON_HOOK_EVENT", hk.event.c_str(), 1);

    if (hk.args.empty()) {
      ::execl("/bin/sh", "sh", "-c", hk.command.c_str(), nullptr);
    } else {
      ::execvp(hk.command.c_str(), argv.data());
    }
    _exit(127);
  }

  ::close(in_pipe[0]);
  ::close(out_pipe[1]);
  ::close(err_pipe[1]);

  if (!stdin_payload.empty()) {
    std::size_t off = 0;
    while (off < stdin_payload.size()) {
      const ssize_t n = ::write(in_pipe[1], stdin_payload.data() + off, stdin_payload.size() - off);
      if (n <= 0) break;
      off += static_cast<std::size_t>(n);
    }
  }
  ::close(in_pipe[1]);

  ::fcntl(out_pipe[0], F_SETFL, O_NONBLOCK);
  ::fcntl(err_pipe[0], F_SETFL, O_NONBLOCK);

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(std::max(1, hk.timeout_seconds));
  bool out_open = true;
  bool err_open = true;
  char buf[4096];

  while ((out_open || err_open) && std::chrono::steady_clock::now() < deadline) {
    struct pollfd pfds[2];
    nfds_t nfds = 0;
    if (out_open) pfds[nfds++] = {out_pipe[0], POLLIN, 0};
    if (err_open) pfds[nfds++] = {err_pipe[0], POLLIN, 0};
    if (::poll(pfds, nfds, 100) > 0) {
      if (out_open) {
        const ssize_t n = ::read(out_pipe[0], buf, sizeof(buf));
        if (n > 0) res.stdout_text.append(buf, static_cast<std::size_t>(n));
        else if (n == 0) out_open = false;
      }
      if (err_open) {
        const ssize_t n = ::read(err_pipe[0], buf, sizeof(buf));
        if (n > 0) res.stderr_text.append(buf, static_cast<std::size_t>(n));
        else if (n == 0) err_open = false;
      }
    }
  }

  ::close(out_pipe[0]);
  ::close(err_pipe[0]);

  int status = 0;
  if (::waitpid(pid, &status, WNOHANG) == 0) {
    if (out_open || err_open) {
      ::kill(pid, SIGKILL);
    }
    ::waitpid(pid, &status, 0);
  }
  res.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
  return res;
}
#endif

} // namespace

std::optional<AgentPlugin> plugin_load_file(const std::filesystem::path& lua_file, const std::string& source) {
  std::error_code ec;
  if (!std::filesystem::exists(lua_file, ec) || !std::filesystem::is_regular_file(lua_file, ec)) return std::nullopt;
  const std::filesystem::path abs_file = std::filesystem::weakly_canonical(lua_file, ec);
  const std::filesystem::path entry = ec ? lua_file : abs_file;
  const std::filesystem::path root = entry.parent_path();
  const std::string default_name = entry.stem().string();
  if (default_name.empty()) return std::nullopt;

  auto loaded = lua_plugin_load(entry, root, default_name);
  AgentPlugin pl;
  pl.name = loaded.name;
  pl.display_name = loaded.display_name.empty() ? loaded.name : loaded.display_name;
  pl.version = std::move(loaded.version);
  pl.description = std::move(loaded.description);
  pl.root_dir = root;
  pl.source = source;
  pl.lua = std::move(loaded.runtime);
  pl.load_error = std::move(loaded.load_error);
  return pl;
}

std::optional<AgentPlugin> plugin_load_dir(const std::filesystem::path& plugin_dir, const std::string& source) {
  std::error_code ec;
  const std::filesystem::path abs_dir = std::filesystem::weakly_canonical(plugin_dir, ec);
  const std::filesystem::path root = ec ? plugin_dir : abs_dir;

  const auto manifest_p = find_manifest_path(root);
  std::optional<nlohmann::json> manifest;
  if (manifest_p) {
    manifest = read_json_file(*manifest_p);
    if (!manifest || !manifest->is_object()) return std::nullopt;
  }

  std::optional<std::filesystem::path> lua_entry;
  if (manifest) {
    const std::string main_field = trim_str(manifest->value("main", ""));
    if (!main_field.empty()) {
      const std::filesystem::path candidate = root / main_field;
      if (std::filesystem::exists(candidate, ec) && std::filesystem::is_regular_file(candidate, ec)) {
        lua_entry = candidate;
      }
    }
  }
  if (!lua_entry) {
    const std::filesystem::path init_lua = root / "init.lua";
    if (std::filesystem::exists(init_lua, ec) && std::filesystem::is_regular_file(init_lua, ec)) {
      lua_entry = init_lua;
    }
  }

  if (!manifest && !lua_entry) return std::nullopt;

  AgentPlugin pl;
  if (manifest) {
    pl.name = manifest->value("name", "");
    if (pl.name.empty()) return std::nullopt;
    pl.display_name = manifest->value("displayName", pl.name);
    pl.version = manifest->value("version", "");
    pl.description = manifest->value("description", "");
  } else {
    pl.name = root.filename().string();
    pl.display_name = pl.name;
  }
  pl.root_dir = root;
  pl.source = source;

  if (lua_entry) {
    auto loaded = lua_plugin_load(*lua_entry, root, pl.name);
    if (!manifest && !loaded.name.empty()) pl.name = loaded.name;
    if (pl.display_name.empty() || (!manifest && !loaded.display_name.empty())) {
      pl.display_name = loaded.display_name.empty() ? pl.name : loaded.display_name;
    }
    if (pl.version.empty()) pl.version = std::move(loaded.version);
    if (pl.description.empty()) pl.description = std::move(loaded.description);
    pl.lua = std::move(loaded.runtime);
    pl.load_error = std::move(loaded.load_error);
  }

  if (pl.name.empty()) return std::nullopt;

  const std::string root_str = root.string();
  pl.skills = load_skills_from_dir(root / "skills", "plugin:" + pl.name);
  parse_plugin_mcp(root, root_str, pl);
  parse_plugin_hooks(root, root_str, pl);
  return pl;
}

PluginState plugins_discover(const std::filesystem::path& agent_dir, const std::string& cwd,
                             const std::vector<std::string>& extra_plugins, bool trust_project) {
  PluginState st;
  std::set<std::string> seen;

  auto add_plugin = [&](std::optional<AgentPlugin> pl) {
    if (!pl || seen.contains(pl->name)) return;
    seen.insert(pl->name);
    st.plugins.push_back(std::move(*pl));
  };

  auto scan_parent = [&](const std::filesystem::path& dir, const std::string& source) {
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec) || !std::filesystem::is_directory(dir, ec)) return;
    std::vector<std::filesystem::directory_entry> entries;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
      entries.push_back(entry);
    }
    std::ranges::sort(entries, [](const auto& a, const auto& b) { return a.path() < b.path(); });
    for (const auto& entry : entries) {
      if (entry.is_directory(ec)) {
        add_plugin(plugin_load_dir(entry.path(), source));
      } else if (entry.is_regular_file(ec) && entry.path().extension() == ".lua") {
        add_plugin(plugin_load_file(entry.path(), source));
      }
    }
  };

  scan_parent(agent_dir / "plugins", "user");
  scan_parent(home_dir_path() / ".agents" / "plugins", "user");
  if (trust_project) {
    scan_parent(std::filesystem::path(cwd) / ".epsilon" / "plugins", "project");
    scan_parent(std::filesystem::path(cwd) / ".agents" / "plugins", "project");
  }

  for (const auto& raw_p : extra_plugins) {
    const std::filesystem::path p(expand_tilde(raw_p));
    std::error_code ec;
    if (std::filesystem::is_regular_file(p, ec) && p.extension() == ".lua") {
      add_plugin(plugin_load_file(p, "cli"));
    } else if (auto pl = plugin_load_dir(p, "cli")) {
      add_plugin(std::move(pl));
    } else {
      scan_parent(p, "cli");
    }
  }

  return st;
}

ExtState plugins_merge_ext(ExtState ext, const PluginState& plugins, bool load_skills) {
  if (!load_skills) return ext;
  std::set<std::string> seen;
  for (const auto& sk : ext.skills) seen.insert(sk.name);
  for (const auto& pl : plugins.plugins) {
    for (const auto& sk : pl.skills) {
      if (!seen.contains(sk.name)) {
        seen.insert(sk.name);
        ext.skills.push_back(sk);
      }
    }
  }
  return ext;
}

McpState plugins_merge_mcp(McpState mcp, const PluginState& plugins) {
  for (const auto& pl : plugins.plugins) {
    for (const auto& [name, cfg] : pl.mcp_servers) {
      if (!mcp.servers.contains(name)) {
        mcp.servers[name] = McpServerState{.config = cfg};
      }
    }
  }
  return mcp;
}

std::vector<RegisteredTool> plugins_create_tools(const PluginState& plugins) {
  std::vector<RegisteredTool> out;
  std::set<std::string> seen;
  for (const auto& pl : plugins.plugins) {
    if (!pl.lua) continue;
    auto tools = lua_plugin_create_tools(pl.lua);
    for (auto& t : tools) {
      if (!seen.contains(t.definition.name)) {
        seen.insert(t.definition.name);
        out.push_back(std::move(t));
      }
    }
  }
  return out;
}

std::vector<PluginCommandInfo> plugins_list_commands(const PluginState& plugins) {
  std::vector<PluginCommandInfo> out;
  std::set<std::string> seen;
  for (const auto& pl : plugins.plugins) {
    if (!pl.lua) continue;
    for (auto& cmd : lua_plugin_list_commands(pl.lua)) {
      if (!seen.contains(cmd.name)) {
        seen.insert(cmd.name);
        out.push_back(std::move(cmd));
      }
    }
  }
  return out;
}

std::optional<PluginCommandResult> plugins_run_command(const PluginState& plugins, const std::string& command_name,
                                                       const std::string& args, const nlohmann::json& ctx_json) {
  for (const auto& pl : plugins.plugins) {
    if (!pl.lua) continue;
    if (auto res = lua_plugin_run_command(pl.lua, command_name, args, ctx_json)) {
      return res;
    }
  }
  return std::nullopt;
}

HookResult plugins_run_hooks(const PluginState& plugins, const std::string& event, const nlohmann::json& payload,
                             const std::string& cwd) {
  HookResult out;
  const std::string payload_str = payload.dump();

  auto append_context = [&](const std::string& ctx) {
    if (ctx.empty()) return;
    if (!out.additional_context.empty()) out.additional_context += '\n';
    out.additional_context += ctx;
  };

  for (const auto& pl : plugins.plugins) {
    if (pl.lua && lua_plugin_has_hook_for(pl.lua, event)) {
      const HookResult lua_res = lua_plugin_run_hooks(pl.lua, event, payload);
      if (lua_res.blocked) return lua_res;
      append_context(lua_res.additional_context);
    }

    for (const auto& hk : pl.hooks) {
      if (hk.event != event) continue;
      if (!matcher_matches(hk.matcher, payload)) continue;

      const ExecOutput exec_res = run_hook_process(hk, payload_str, cwd);
      const std::string stdout_trimmed = trim_str(exec_res.stdout_text);
      const std::string stderr_trimmed = trim_str(exec_res.stderr_text);

      bool parsed_json = false;
      if (!stdout_trimmed.empty() && stdout_trimmed.front() == '{') {
        try {
          const auto j = nlohmann::json::parse(stdout_trimmed);
          parsed_json = true;
          if (j.value("decision", "") == "block" ||
              (j.contains("continue") && j["continue"].is_boolean() && !j["continue"].get<bool>())) {
            out.blocked = true;
            out.reason = j.value("reason", j.value("stopReason", stderr_trimmed));
            if (out.reason.empty()) out.reason = "Blocked by plugin hook (" + pl.name + ")";
            return out;
          }
          if (j.contains("additionalContext") && j["additionalContext"].is_string()) {
            append_context(trim_str(j["additionalContext"].get<std::string>()));
          }
        } catch (const nlohmann::json::exception&) {}
      }

      if (exec_res.exit_code != 0) {
        out.blocked = true;
        out.reason = !stderr_trimmed.empty()
                         ? stderr_trimmed
                         : (!stdout_trimmed.empty() ? stdout_trimmed : ("Blocked by plugin hook (" + pl.name + ")"));
        return out;
      }

      if (!parsed_json && !stdout_trimmed.empty()) {
        append_context(stdout_trimmed);
      }
    }
  }
  return out;
}

std::string plugins_format_summary(const PluginState& plugins) {
  if (plugins.plugins.empty()) {
    return "No plugins loaded. Add .lua files or plugin directories under ~/.epsilon/agent/plugins or .epsilon/plugins.";
  }
  std::ostringstream oss;
  for (std::size_t i = 0; i < plugins.plugins.size(); ++i) {
    const auto& pl = plugins.plugins[i];
    if (i > 0) oss << '\n';
    oss << pl.name;
    if (!pl.version.empty()) oss << " v" << pl.version;
    oss << " [" << pl.source;
    if (pl.lua) oss << ", lua";
    oss << "]";
    const std::size_t tool_count = lua_plugin_tool_count(pl.lua);
    const std::size_t hook_count = pl.hooks.size() + lua_plugin_hook_count(pl.lua);
    const std::size_t cmd_count = lua_plugin_command_count(pl.lua);
    oss << " (tools=" << tool_count << ", hooks=" << hook_count << ", cmds=" << cmd_count
        << ", skills=" << pl.skills.size() << ", mcp=" << pl.mcp_servers.size() << ")";
    if (!pl.description.empty()) oss << " — " << pl.description;
    if (!pl.load_error.empty()) oss << "\n  error: " << pl.load_error;
  }
  return oss.str();
}
