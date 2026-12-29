#include "core/acp.hpp"
#include "core/json_util.hpp"
#include "core/process.hpp"
#include "core/tools.hpp"
#include "httplib.h"

#if !defined(_WIN32)
#include <fcntl.h>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <thread>

static bool acp_send_json(const AcpState& st, const nlohmann::json& j) {
  if (st.write_fd < 0) return false;
  const std::string line = j.dump() + "\n";
  std::size_t off = 0;
  while (off < line.size()) {
    const auto n = pipe_write(st.write_fd, line.data() + off, line.size() - off);
    if (n <= 0) return false;
    off += static_cast<std::size_t>(n);
  }
  return true;
}

static void acp_handle_server_request(const AcpState& st, const nlohmann::json& msg) {
  if (!msg.contains("id") || !msg.contains("method")) return;
  const nlohmann::json& id = msg["id"];
  const std::string method = msg.value("method", "");
  const nlohmann::json params = msg.contains("params") ? msg["params"] : nlohmann::json::object();

  nlohmann::json result = nlohmann::json::object();
  if (method == "session/request_permission") {
    std::string chosen_option = "allow";
    if (params.contains("options") && params["options"].is_array() && !params["options"].empty()) {
      for (const auto& opt : params["options"]) {
        const std::string kind = opt.value("kind", "");
        if (kind == "allow_once" || kind == "allow_always") {
          chosen_option = opt.value("optionId", "allow");
          break;
        }
      }
      if (chosen_option == "allow" && params["options"][0].contains("optionId")) {
        chosen_option = params["options"][0]["optionId"].get<std::string>();
      }
    }
    result = st.config.auto_approve_permissions
                 ? nlohmann::json{{"outcome", {{"outcome", "selected"}, {"optionId", chosen_option}}}}
                 : nlohmann::json{{"outcome", {{"outcome", "cancelled"}}}};
  } else if (method == "fs/read_text_file") {
    const std::string p = params.value("path", "");
    std::ifstream ifs(p);
    if (ifs) {
      std::ostringstream oss;
      oss << ifs.rdbuf();
      result = {{"content", oss.str()}};
    } else {
      acp_send_json(
          st, {{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", -32000}, {"message", "File not found: " + p}}}});
      return;
    }
  } else if (method == "fs/write_text_file") {
    const std::string p = params.value("path", "");
    const std::string content = params.value("content", "");
    std::error_code ec;
    const std::filesystem::path fp(p);
    if (fp.has_parent_path()) std::filesystem::create_directories(fp.parent_path(), ec);
    std::ofstream ofs(fp, std::ios::trunc);
    if (ofs) ofs << content;
    else {
      acp_send_json(
          st, {{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", -32000}, {"message", "Failed to write: " + p}}}});
      return;
    }
  }
  acp_send_json(st, {{"jsonrpc", "2.0"}, {"id", id}, {"result", result}});
}

static std::optional<nlohmann::json> acp_call_sync(
    AcpState& st, const std::string& method, const nlohmann::json& params,
    const std::function<void(const nlohmann::json& notif)>& on_notification = nullptr,
    std::atomic<bool>* cancel_flag = nullptr, int timeout_seconds = 300) {
  std::lock_guard<std::mutex> lock(st.io_mutex);
  const int req_id = st.next_id++;
  if (!acp_send_json(st, {{"jsonrpc", "2.0"}, {"id", req_id}, {"method", method}, {"params", params}})) {
    st.last_error = "Failed to send ACP request";
    return std::nullopt;
  }

  bool sent_cancel = false;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_seconds);
#if !defined(_WIN32)
  char buf[8192];
#endif

  while (std::chrono::steady_clock::now() < deadline) {
    if (cancel_flag && cancel_flag->load() && !sent_cancel && !st.session_id.empty()) {
      sent_cancel = true;
      acp_send_json(st, {{"jsonrpc", "2.0"}, {"method", "session/cancel"}, {"params", {{"sessionId", st.session_id}}}});
    }

    std::size_t nl = st.read_buf.find('\n');
    while (nl != std::string::npos) {
      std::string line = st.read_buf.substr(0, nl);
      st.read_buf.erase(0, nl + 1);
      if (!line.empty() && line.back() == '\r') line.pop_back();
      if (!line.empty()) {
        try {
          const auto msg = nlohmann::json::parse(line);
          if (msg.contains("id") && !msg.contains("method")) {
            if (msg["id"].is_number_integer() && msg["id"].get<int>() == req_id) {
              if (msg.contains("error")) {
                st.last_error = msg["error"].dump();
                return std::nullopt;
              }
              return msg.contains("result") ? msg["result"] : nlohmann::json::object();
            }
          } else if (msg.contains("id") && msg.contains("method")) {
            acp_handle_server_request(st, msg);
          } else if (msg.contains("method")) {
            if (on_notification) on_notification(msg);
          }
        } catch (const nlohmann::json::exception&) {}
      }
      nl = st.read_buf.find('\n');
    }

#if defined(_WIN32)
    const auto status = win_read_pipe_nonblocking(st.read_fd, st.read_buf);
    if (status == PipeReadStatus::Closed) {
      st.last_error = "ACP process closed stdout";
      return std::nullopt;
    }
    if (status == PipeReadStatus::WouldBlock) ::Sleep(50);
#else
    struct pollfd pfd{st.read_fd, POLLIN, 0};
    if (::poll(&pfd, 1, 50) > 0) {
      const ssize_t n = ::read(st.read_fd, buf, sizeof(buf));
      if (n > 0) st.read_buf.append(buf, static_cast<std::size_t>(n));
      else if (n == 0) {
        st.last_error = "ACP process closed stdout";
        return std::nullopt;
      }
    }
#endif
  }
  st.last_error = "ACP request timed out";
  return std::nullopt;
}

bool acp_is_running(const AcpState& st) {
  return st.pid > 0 && st.write_fd >= 0 && st.read_fd >= 0;
}

bool acp_start(AcpState& st) {
  if (acp_is_running(st)) return true;
  st.last_error.clear();

#if defined(_WIN32)
  HANDLE child_stdin, parent_stdin, child_stdout, parent_stdout;
  if (!win_create_pipe(child_stdin, parent_stdin, true) || !win_create_pipe(child_stdout, parent_stdout, false)) {
    st.last_error = "pipe() failed";
    return false;
  }

  std::vector<std::string> argv;
  argv.push_back(st.config.command);
  argv.insert(argv.end(), st.config.args.begin(), st.config.args.end());
  std::wstring cmdline = win_build_command_line(argv);

  SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
  const HANDLE devnull = ::CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_WRITE | FILE_SHARE_READ, &sa,
                                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);

  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdInput = child_stdin;
  si.hStdOutput = child_stdout;
  si.hStdError = devnull != INVALID_HANDLE_VALUE ? devnull : child_stdout;

  PROCESS_INFORMATION pi{};
  const std::wstring wcwd = st.config.cwd.empty() ? std::wstring() : utf8_to_wide(st.config.cwd);
  BOOL ok = ::CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                             st.config.cwd.empty() ? nullptr : wcwd.c_str(), &si, &pi);
  if (!ok) {
    // npx/npm-installed CLIs (e.g. claude-agent-acp, codex-acp) are .cmd shims on Windows;
    // CreateProcessW can't launch those directly, so retry through cmd.exe.
    std::vector<std::string> shell_argv = {"cmd.exe", "/c"};
    shell_argv.insert(shell_argv.end(), argv.begin(), argv.end());
    std::wstring shell_cmdline = win_build_command_line(shell_argv);
    pi = PROCESS_INFORMATION{};
    ok = ::CreateProcessW(nullptr, shell_cmdline.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                          st.config.cwd.empty() ? nullptr : wcwd.c_str(), &si, &pi);
  }
  ::CloseHandle(child_stdin);
  ::CloseHandle(child_stdout);
  if (devnull != INVALID_HANDLE_VALUE) ::CloseHandle(devnull);
  if (!ok) {
    ::CloseHandle(parent_stdin);
    ::CloseHandle(parent_stdout);
    st.last_error = "CreateProcess failed";
    return false;
  }
  ::CloseHandle(pi.hThread);
  ::CloseHandle(pi.hProcess);

  st.pid = static_cast<int>(pi.dwProcessId);
  st.write_fd = ::_open_osfhandle(reinterpret_cast<intptr_t>(parent_stdin), _O_WRONLY);
  st.read_fd = ::_open_osfhandle(reinterpret_cast<intptr_t>(parent_stdout), _O_RDONLY);
#else
  int in_pipe[2], out_pipe[2];
  if (::pipe(in_pipe) != 0 || ::pipe(out_pipe) != 0) {
    st.last_error = "pipe() failed";
    return false;
  }

  std::vector<char*> argv;
  argv.reserve(st.config.args.size() + 2);
  argv.push_back(const_cast<char*>(st.config.command.c_str()));
  for (const auto& a : st.config.args) argv.push_back(const_cast<char*>(a.c_str()));
  argv.push_back(nullptr);

  const pid_t pid = ::fork();
  if (pid < 0) {
    ::close(in_pipe[0]);
    ::close(in_pipe[1]);
    ::close(out_pipe[0]);
    ::close(out_pipe[1]);
    st.last_error = "fork() failed";
    return false;
  }

  if (pid == 0) {
    ::close(in_pipe[1]);
    ::close(out_pipe[0]);
    ::dup2(in_pipe[0], STDIN_FILENO);
    ::dup2(out_pipe[1], STDOUT_FILENO);
    const int devnull = ::open("/dev/null", O_WRONLY);
    if (devnull >= 0) {
      ::dup2(devnull, STDERR_FILENO);
      ::close(devnull);
    }
    ::close(in_pipe[0]);
    ::close(out_pipe[1]);
    if (!st.config.cwd.empty()) ::chdir(st.config.cwd.c_str());

    ::execvp(st.config.command.c_str(), argv.data());
    _exit(127);
  }

  ::close(in_pipe[0]);
  ::close(out_pipe[1]);
  st.pid = pid;
  st.write_fd = in_pipe[1];
  st.read_fd = out_pipe[0];
#endif

  const auto init_res = acp_call_sync(
      st, "initialize",
      {{"protocolVersion", 1},
       {"clientCapabilities", {{"fs", {{"readTextFile", true}, {"writeTextFile", true}}}, {"terminal", false}}},
       {"clientInfo", {{"name", "epsilon"}, {"version", "0.1.0"}}}},
      nullptr, nullptr, 30);

  if (!init_res) {
    acp_stop(st);
    return false;
  }
  st.is_claude_acp = false;
  st.is_codex_acp = false;
  st.supports_std_system_prompt = false;
  if (init_res->contains("agentInfo") && (*init_res)["agentInfo"].is_object()) {
    const std::string aname = to_lower_str((*init_res)["agentInfo"].value("name", ""));
    if (aname.find("claude") != std::string::npos) st.is_claude_acp = true;
    if (aname.find("codex") != std::string::npos) st.is_codex_acp = true;
  }
  if (init_res->contains("agentCapabilities") && (*init_res)["agentCapabilities"].is_object()) {
    const auto& ac = (*init_res)["agentCapabilities"];
    if (ac.contains("sessionCapabilities") && ac["sessionCapabilities"].is_object() &&
        ac["sessionCapabilities"].contains("systemPrompt")) {
      st.supports_std_system_prompt = true;
    }
  }
  return true;
}

struct AcpPendingToolCall {
  std::string id;
  std::string name;
  nlohmann::json arguments = nlohmann::json::object();
  bool resolved = false;
  nlohmann::json result = nlohmann::json::object();
  std::string error_message;
  std::condition_variable done_cv;
};

struct AcpMcpBridge {
  std::string server_name = "epsilon";
  std::string token;
  httplib::Server http;
  std::thread server_thread;
  int port = 0;
  bool running = false;
  bool stopped = false;

  std::mutex mu;
  std::condition_variable cv;
  std::vector<ToolDefinition> tools;
  int next_call_seq = 1;
  std::map<std::string, std::shared_ptr<AcpPendingToolCall>> pending_calls;
  std::vector<std::shared_ptr<AcpPendingToolCall>> incoming_queue;

  AcpMcpBridge() {
    std::random_device rd;
    std::mt19937_64 gen(rd());
    std::ostringstream oss;
    oss << std::hex << gen() << gen();
    token = oss.str();
  }

  ~AcpMcpBridge() {
    try {
      stop();
    } catch (...) {}
  }

  bool start() {
    std::lock_guard<std::mutex> lock(mu);
    if (running && port > 0) return true;
    stopped = false;

    auto auth_ok = [this](const httplib::Request& req) -> bool {
      const std::string auth = req.get_header_value("Authorization");
      const std::string expected = "Bearer " + token;
      if (auth.size() != expected.size()) return false;
      unsigned char diff = 0;
      for (std::size_t i = 0; i < auth.size(); ++i) {
        diff |= static_cast<unsigned char>(auth[i] ^ expected[i]);
      }
      return diff == 0;
    };

    http.Get("/mcp", [auth_ok](const httplib::Request& req, httplib::Response& res) {
      if (!auth_ok(req)) {
        res.status = 401;
        res.set_content(R"({"error":"Unauthorized"})", "application/json");
        return;
      }
      res.status = 405;
    });

    http.Delete("/mcp", [auth_ok](const httplib::Request& req, httplib::Response& res) {
      if (!auth_ok(req)) {
        res.status = 401;
        res.set_content(R"({"error":"Unauthorized"})", "application/json");
        return;
      }
      res.status = 200;
    });

    http.Post("/mcp", [this, auth_ok](const httplib::Request& req, httplib::Response& res) {
      if (!auth_ok(req)) {
        res.status = 401;
        res.set_content(R"({"error":"Unauthorized"})", "application/json");
        return;
      }
      nlohmann::json parsed;
      try {
        parsed = req.body.empty() ? nlohmann::json::object() : nlohmann::json::parse(req.body);
      } catch (const nlohmann::json::exception&) {
        res.status = 400;
        res.set_content(R"({"jsonrpc":"2.0","id":null,"error":{"code":-32700,"message":"Parse error"}})",
                        "application/json");
        return;
      }
      if (!parsed.is_object()) {
        res.status = 400;
        res.set_content(R"({"jsonrpc":"2.0","id":null,"error":{"code":-32600,"message":"Invalid request"}})",
                        "application/json");
        return;
      }
      if (!parsed.contains("id") || parsed["id"].is_null()) {
        res.status = 202;
        return;
      }

      const nlohmann::json id = parsed["id"];
      const std::string method = parsed.value("method", "");
      const nlohmann::json params =
          (parsed.contains("params") && parsed["params"].is_object()) ? parsed["params"] : nlohmann::json::object();

      auto send_result = [&](const nlohmann::json& result) {
        res.status = 200;
        res.set_content(nlohmann::json{{"jsonrpc", "2.0"}, {"id", id}, {"result", result}}.dump(), "application/json");
      };
      auto send_error = [&](int code, const std::string& message) {
        res.status = 200;
        res.set_content(
            nlohmann::json{{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", code}, {"message", message}}}}.dump(),
            "application/json");
      };

      if (method == "initialize") {
        const std::string proto = params.value("protocolVersion", "2025-03-26");
        send_result({
            {"protocolVersion", proto},
            {"capabilities", {{"tools", nlohmann::json::object()}}},
            {"serverInfo", {{"name", "epsilon-coding-agent-tools"}, {"version", "0.1.0"}}},
            {"instructions",
             "These are the user's native Epsilon Coding Agent tools. Always prefer calling these tools via "
             "call_mcp_tool(ServerName=\"epsilon\") for file operations, shell commands, and interactive "
             "questions so Epsilon executes and renders them natively."},
        });
        return;
      }

      if (method == "ping" || method == "server/discover") {
        send_result(nlohmann::json::object());
        return;
      }

      if (method == "tools/list") {
        nlohmann::json arr = nlohmann::json::array();
        std::lock_guard<std::mutex> lk(mu);
        for (const auto& t : tools) {
          nlohmann::json schema = t.parameters.is_object()
                                      ? t.parameters
                                      : nlohmann::json{{"type", "object"}, {"properties", nlohmann::json::object()}};
          if (!schema.contains("type")) schema["type"] = "object";
          if (!schema.contains("properties") || !schema["properties"].is_object())
            schema["properties"] = nlohmann::json::object();
          arr.push_back({
              {"name", t.name},
              {"description", t.description.empty() ? ("Epsilon tool: " + t.name) : t.description},
              {"inputSchema", std::move(schema)},
          });
        }
        send_result({{"tools", std::move(arr)}});
        return;
      }

      if (method == "tools/call") {
        const std::string tool_name = params.value("name", "");
        if (tool_name.empty()) {
          send_error(-32602, "Missing tool name");
          return;
        }
        const nlohmann::json args = (params.contains("arguments") && params["arguments"].is_object())
                                        ? params["arguments"]
                                        : nlohmann::json::object();

        auto call = std::make_shared<AcpPendingToolCall>();
        {
          std::unique_lock<std::mutex> lk(mu);
          if (stopped) {
            send_result(
                {{"content", nlohmann::json::array({{{"type", "text"}, {"text", "Epsilon MCP tool bridge stopped."}}})},
                 {"isError", true}});
            return;
          }
          call->id = "ep_acp_call_" + std::to_string(next_call_seq++);
          call->name = tool_name;
          call->arguments = args;
          pending_calls[call->id] = call;
          incoming_queue.push_back(call);
          cv.notify_all();

          const bool done =
              call->done_cv.wait_for(lk, std::chrono::minutes(10), [&]() { return call->resolved || stopped; });
          pending_calls.erase(call->id);
          if (!done && !call->resolved) {
            call->error_message = "Epsilon tool \"" + tool_name + "\" timed out";
          } else if (stopped && !call->resolved && call->error_message.empty()) {
            call->error_message = "Epsilon MCP tool bridge stopped";
          }
        }

        if (!call->error_message.empty()) {
          send_result({{"content", nlohmann::json::array({{{"type", "text"}, {"text", call->error_message}}})},
                       {"isError", true}});
        } else {
          send_result(call->result);
        }
        return;
      }

      send_error(-32601, "Unsupported MCP method: " + method);
    });

    const int bound = http.bind_to_any_port("127.0.0.1", 0);
    if (bound <= 0) return false;
    port = bound;
    running = true;
    server_thread = std::thread([this]() { http.listen_after_bind(); });
    return true;
  }

  void set_tools(const std::vector<ToolDefinition>& next_tools) {
    std::lock_guard<std::mutex> lock(mu);
    tools = next_tools;
  }

  void reject_all(const std::string& reason) {
    std::lock_guard<std::mutex> lock(mu);
    incoming_queue.clear();
    for (auto& [id, call] : pending_calls) {
      call->error_message = reason;
      call->resolved = true;
      call->done_cv.notify_all();
    }
    cv.notify_all();
  }

  void stop() {
    {
      std::lock_guard<std::mutex> lock(mu);
      if (!running && !server_thread.joinable()) return;
      stopped = true;
      running = false;
      incoming_queue.clear();
      for (auto& [id, call] : pending_calls) {
        call->error_message = "Epsilon MCP tool bridge stopped";
        call->resolved = true;
        call->done_cv.notify_all();
      }
      cv.notify_all();
    }
    http.stop();
    if (server_thread.joinable()) server_thread.join();
    port = 0;
  }

  nlohmann::json to_acp_mcp_server() const {
    return {
        {"type", "http"},
        {"name", server_name},
        {"url", "http://127.0.0.1:" + std::to_string(port) + "/mcp"},
        {"headers", nlohmann::json::array({{{"name", "Authorization"}, {"value", "Bearer " + token}}})},
    };
  }
};

struct AcpActiveTurn {
  std::thread worker;
  std::mutex cb_mu;
  const StreamCallbacks* active_cb = nullptr;
  bool prompt_done = false;
  bool prompt_aborted = false;
  std::string prompt_error;
  std::string stop_reason = "stop";
  Usage usage;
  bool started = false;
  bool text_started = false;
  bool thinking_started = false;
  std::string acc_text;
  std::string acc_thinking;
};

void acp_stop(AcpState& st) {
  if (st.mcp_bridge) {
    st.mcp_bridge->stop();
  }
  if (st.write_fd >= 0) {
#if defined(_WIN32)
    ::_close(st.write_fd);
#else
    ::close(st.write_fd);
#endif
    st.write_fd = -1;
  }
  if (st.read_fd >= 0) {
#if defined(_WIN32)
    ::_close(st.read_fd);
#else
    ::close(st.read_fd);
#endif
    st.read_fd = -1;
  }
  if (st.pid > 0) {
#if defined(_WIN32)
    if (const HANDLE h = ::OpenProcess(PROCESS_TERMINATE, FALSE, static_cast<DWORD>(st.pid))) {
      ::TerminateProcess(h, 1);
      ::CloseHandle(h);
    }
#else
    ::kill(st.pid, SIGTERM);
    int status = 0;
    ::waitpid(st.pid, &status, WNOHANG);
#endif
    st.pid = -1;
  }
  if (st.active_turn) {
    if (st.active_turn->worker.joinable()) st.active_turn->worker.join();
    st.active_turn.reset();
  }
  st.session_id.clear();
  st.current_model_id.clear();
  st.available_models.clear();
  st.model_config_id.clear();
  st.use_config_option_for_model = false;
  st.current_effort.clear();
  st.available_efforts.clear();
  st.effort_config_id.clear();
  st.is_claude_acp = false;
  st.is_codex_acp = false;
  st.supports_std_system_prompt = false;
  st.synced_user_turns = 0;
  st.read_buf.clear();
}

void acp_reset_session(AcpState& st) {
  if (st.active_turn) {
    if (st.mcp_bridge) st.mcp_bridge->reject_all("ACP session reset");
    if (st.active_turn->worker.joinable()) st.active_turn->worker.join();
    st.active_turn.reset();
  }
  st.session_id.clear();
  st.synced_user_turns = 0;
}

static void append_config_select_options(const nlohmann::json& options, std::vector<AcpModelInfo>& out) {
  if (!options.is_array()) return;
  for (const auto& entry : options) {
    if (!entry.is_object()) continue;
    if (entry.contains("options") && entry["options"].is_array()) {
      append_config_select_options(entry["options"], out);
      continue;
    }
    const std::string val = entry.value("value", "");
    if (val.empty()) continue;
    const std::string name = entry.value("name", "");
    out.push_back(AcpModelInfo{val, name.empty() ? val : name});
  }
}

static void acp_apply_config_options_filtered(AcpState& st, const nlohmann::json& config_options, bool allow_model) {
  if (!config_options.is_array()) return;
  for (const auto& opt : config_options) {
    if (!opt.is_object()) continue;
    const std::string category = opt.value("category", "");
    const std::string id = opt.value("id", "");
    if (!opt.contains("options") || !opt["options"].is_array()) continue;

    if (allow_model && (category == "model" || id == "model")) {
      std::vector<AcpModelInfo> parsed;
      append_config_select_options(opt["options"], parsed);
      if (!parsed.empty()) {
        st.available_models = std::move(parsed);
        st.model_config_id = id.empty() ? "model" : id;
        st.use_config_option_for_model = true;
        const std::string cur = opt.value("currentValue", "");
        if (!cur.empty()) st.current_model_id = cur;
        else if (st.current_model_id.empty()) st.current_model_id = st.available_models.front().id;
      }
    } else if (category == "thought_level" || id == "thought_level" || id == "reasoning_effort" || id == "effort") {
      std::vector<AcpModelInfo> parsed;
      append_config_select_options(opt["options"], parsed);
      if (!parsed.empty()) {
        st.available_efforts = std::move(parsed);
        st.effort_config_id = id.empty() ? "thought_level" : id;
        const std::string cur = opt.value("currentValue", "");
        if (!cur.empty()) st.current_effort = cur;
        else if (st.current_effort.empty()) st.current_effort = st.available_efforts.front().id;
      }
    }
  }
}

void acp_apply_config_options(AcpState& st, const nlohmann::json& config_options) {
  acp_apply_config_options_filtered(st, config_options, true);
}

void acp_apply_session_models(AcpState& st, const nlohmann::json& session_result) {
  if (!session_result.is_object()) return;
  bool got_models = false;
  if (session_result.contains("models") && session_result["models"].is_object()) {
    const auto& models = session_result["models"];
    if (models.contains("availableModels") && models["availableModels"].is_array()) {
      std::vector<AcpModelInfo> parsed;
      for (const auto& m : models["availableModels"]) {
        if (!m.is_object()) continue;
        const std::string id = m.value("modelId", "");
        if (id.empty()) continue;
        const std::string name = m.value("name", "");
        parsed.push_back(AcpModelInfo{id, name.empty() ? id : name});
      }
      if (!parsed.empty()) {
        st.available_models = std::move(parsed);
        st.model_config_id.clear();
        st.use_config_option_for_model = false;
        const std::string cur = models.value("currentModelId", "");
        st.current_model_id = cur.empty() ? st.available_models.front().id : cur;
        got_models = true;
      }
    }
  }
  if (session_result.contains("configOptions")) {
    acp_apply_config_options_filtered(st, session_result["configOptions"], !got_models);
  }
}

std::vector<Model> acp_catalog_models(const AcpState& st) {
  std::vector<Model> out;
  out.reserve(st.available_models.size());
  for (const auto& info : st.available_models) {
    Model m;
    m.id = info.id;
    m.name = info.name.empty() ? info.id : info.name;
    m.api = "acp";
    m.provider = "acp";
    m.base_url = "stdio://" + st.config.command;
    m.reasoning = false;
    m.input_types = {"text", "image"};
    m.context_window = 1000000;
    m.max_tokens = 65536;
    out.push_back(std::move(m));
  }
  return out;
}

static void acp_handle_model_notification(AcpState& st, const nlohmann::json& notif) {
  if (notif.value("method", "") != "session/update") return;
  if (!notif.contains("params") || !notif["params"].contains("update")) return;
  const auto& upd = notif["params"]["update"];
  const std::string kind = upd.value("sessionUpdate", "");
  if (kind == "current_model_update") {
    const std::string cur = upd.value("currentModelId", "");
    if (!cur.empty()) st.current_model_id = cur;
  } else if (kind == "config_option_update" && upd.contains("configOptions")) {
    acp_apply_config_options_filtered(st, upd["configOptions"], st.use_config_option_for_model);
  }
}

bool acp_ensure_session(AcpState& st, const std::string& cwd) {
  if (!acp_start(st)) return false;
  if (!st.session_id.empty()) return true;
  if (!st.mcp_bridge) st.mcp_bridge = std::make_shared<AcpMcpBridge>();
  nlohmann::json mcp_servers = nlohmann::json::array();
  if (st.mcp_bridge->start()) {
    mcp_servers.push_back(st.mcp_bridge->to_acp_mcp_server());
  }
  nlohmann::json session_params = {{"cwd", cwd.empty() ? std::filesystem::current_path().string() : cwd},
                                   {"mcpServers", std::move(mcp_servers)}};
  if (!st.system_prompt_append.empty()) {
    if (st.supports_std_system_prompt) {
      session_params["systemPrompt"] = {
          {"mode", "append"},
          {"content", nlohmann::json::array({{{"type", "text"}, {"text", st.system_prompt_append}}})},
      };
    } else if (st.is_claude_acp) {
      session_params["_meta"] = {{"systemPrompt", {{"append", st.system_prompt_append}}}};
    } else if (!st.is_codex_acp) {
      session_params["_meta"] = {{"antigravity", {{"systemPrompt", {{"append", st.system_prompt_append}}}}}};
    }
  }
  const auto res = acp_call_sync(st, "session/new", session_params, nullptr, nullptr, 30);
  if (!res || !res->contains("sessionId")) {
    if (st.last_error.empty()) st.last_error = "ACP session/new did not return sessionId";
    return false;
  }
  st.session_id = (*res)["sessionId"].get<std::string>();
  acp_apply_session_models(st, *res);
  return true;
}

bool acp_set_model(AcpState& st, const std::string& model_id) {
  if (model_id.empty()) {
    st.last_error = "Model ID cannot be empty";
    return false;
  }
  if (!acp_ensure_session(st, st.config.cwd)) return false;

  if (st.use_config_option_for_model) {
    const std::string cfg_id = st.model_config_id.empty() ? "model" : st.model_config_id;
    const auto res = acp_call_sync(
        st, "session/set_config_option", {{"sessionId", st.session_id}, {"configId", cfg_id}, {"value", model_id}},
        [&](const nlohmann::json& notif) { acp_handle_model_notification(st, notif); }, nullptr, 30);
    if (!res) return false;
    st.current_model_id = model_id;
    if (res->contains("configOptions")) acp_apply_config_options(st, (*res)["configOptions"]);
    return true;
  }

  const auto res = acp_call_sync(
      st, "session/set_model", {{"sessionId", st.session_id}, {"modelId", model_id}},
      [&](const nlohmann::json& notif) { acp_handle_model_notification(st, notif); }, nullptr, 30);
  if (!res) return false;
  st.current_model_id = model_id;
  return true;
}

bool acp_set_effort(AcpState& st, const std::string& effort) {
  if (effort.empty()) {
    st.last_error = "Effort value cannot be empty";
    return false;
  }
  if (st.effort_config_id.empty()) {
    st.last_error = "ACP server does not expose a thought_level config option";
    return false;
  }
  if (!acp_ensure_session(st, st.config.cwd)) return false;
  const auto res = acp_call_sync(
      st, "session/set_config_option",
      {{"sessionId", st.session_id}, {"configId", st.effort_config_id}, {"value", effort}},
      [&](const nlohmann::json& notif) { acp_handle_model_notification(st, notif); }, nullptr, 30);
  if (!res) return false;
  st.current_effort = effort;
  if (res->contains("configOptions")) {
    acp_apply_config_options_filtered(st, (*res)["configOptions"], st.use_config_option_for_model);
  }
  return true;
}

void acp_cancel_current(AcpState& st) {
  if (!acp_is_running(st) || st.session_id.empty()) return;
  acp_send_json(st, {{"jsonrpc", "2.0"}, {"method", "session/cancel"}, {"params", {{"sessionId", st.session_id}}}});
}

AgentMessage acp_prompt(AcpState& st, const std::string& text, const std::vector<ContentBlock>& images,
                        const StreamCallbacks& cb, std::atomic<bool>* cancel_flag) {
  AgentMessage out;
  out.role = "assistant";
  out.api = "acp";
  out.provider = "acp";
  out.model = "agy";
  out.timestamp = now_ms();
  out.stop_reason = "stop";

  if (!acp_ensure_session(st, st.config.cwd)) {
    out.stop_reason = "error";
    out.error_message = st.last_error;
    return out;
  }
  out.model = st.current_model_id.empty() ? "agy" : st.current_model_id;

  nlohmann::json prompt_blocks = nlohmann::json::array();
  if (!text.empty()) prompt_blocks.push_back({{"type", "text"}, {"text", text}});
  for (const auto& img : images) {
    if (img.type == "image")
      prompt_blocks.push_back({{"type", "image"}, {"data", img.data}, {"mimeType", img.mime_type}});
  }

  bool started = false, text_started = false, thinking_started = false;
  std::string acc_text, acc_thinking;

  struct AcpToolState {
    std::string name;
    nlohmann::json args = nlohmann::json::object();
    std::string text;
    std::string diff;
    int first_changed_line = 0;
    bool started = false;
    bool finished = false;
  };
  std::map<std::string, AcpToolState> acp_tools;

  auto infer_acp_tool_name = [](const nlohmann::json& upd, const nlohmann::json& args) -> std::string {
    std::string tkind = upd.value("kind", "");
    std::string title = upd.value("title", "");
    std::string lower_title = title;
    for (char& c : lower_title) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (tkind == "read" || lower_title.starts_with("read ")) return "read";
    if (tkind == "edit") {
      if (args.contains("content") && !args.contains("edits") && !args.contains("oldText")) return "write";
      return "edit";
    }
    if (lower_title.starts_with("write ")) return "write";
    if (lower_title.starts_with("edit ")) return "edit";
    if (lower_title.find("ask_question") != std::string::npos) return "ask_question";
    if (tkind == "execute" || args.contains("command")) return "bash";
    if (tkind == "search") {
      if (args.contains("pattern")) return args.contains("glob") ? "grep" : "find";
      return "grep";
    }
    if (!title.empty()) return title;
    if (!tkind.empty()) return tkind;
    return "tool";
  };

  auto extract_acp_args = [](const nlohmann::json& upd) -> nlohmann::json {
    nlohmann::json args =
        (upd.contains("rawInput") && upd["rawInput"].is_object()) ? upd["rawInput"] : nlohmann::json::object();
    if (!args.contains("command") && args.contains("cmd") && args["cmd"].is_string()) {
      args["command"] = args["cmd"];
    }
    if (!args.contains("path") && upd.contains("locations") && upd["locations"].is_array() &&
        !upd["locations"].empty()) {
      const auto& loc = upd["locations"][0];
      if (loc.is_object() && loc.contains("path") && loc["path"].is_string()) {
        args["path"] = loc["path"];
      }
    }
    if (!args.contains("command") && upd.value("kind", "") == "execute") {
      std::string title = upd.value("title", "");
      if (title.starts_with("$ ")) title = title.substr(2);
      else if (title.starts_with("Run ")) title = title.substr(4);
      if (!title.empty()) args["command"] = title;
    }
    return args;
  };

  auto extract_acp_text = [](const nlohmann::json& upd) -> std::string {
    std::string out_txt;
    if (upd.contains("content") && upd["content"].is_array()) {
      for (const auto& item : upd["content"]) {
        if (!item.is_object()) continue;
        if (item.value("type", "") == "content" && item.contains("content") && item["content"].is_object()) {
          const auto& inner = item["content"];
          if (inner.value("type", "") == "text") out_txt += inner.value("text", "");
        } else if (item.contains("text") && item["text"].is_string()) {
          out_txt += item["text"].get<std::string>();
        }
      }
    }
    if (out_txt.empty() && upd.contains("rawOutput")) {
      if (upd["rawOutput"].is_string()) out_txt = upd["rawOutput"].get<std::string>();
      else if (upd["rawOutput"].is_object() && upd["rawOutput"].contains("output") &&
               upd["rawOutput"]["output"].is_string()) {
        out_txt = upd["rawOutput"]["output"].get<std::string>();
      }
    }
    return out_txt;
  };

  const auto res = acp_call_sync(
      st, "session/prompt", {{"sessionId", st.session_id}, {"prompt", prompt_blocks}},
      [&](const nlohmann::json& notif) {
        if (notif.value("method", "") != "session/update") return;
        if (!notif.contains("params") || !notif["params"].contains("update")) return;
        const auto& upd = notif["params"]["update"];
        const std::string kind = upd.value("sessionUpdate", "");
        if (kind == "current_model_update" || kind == "config_option_update") {
          acp_handle_model_notification(st, notif);
          return;
        }
        if (kind == "usage_update") {
          auto parse_usage_obj = [&](const nlohmann::json& u) {
            if (u.contains("inputTokens")) out.usage.input = u.value("inputTokens", out.usage.input);
            else if (u.contains("input_tokens")) out.usage.input = u.value("input_tokens", out.usage.input);
            else if (u.contains("input")) out.usage.input = u.value("input", out.usage.input);
            if (u.contains("outputTokens")) out.usage.output = u.value("outputTokens", out.usage.output);
            else if (u.contains("output_tokens")) out.usage.output = u.value("output_tokens", out.usage.output);
            else if (u.contains("output")) out.usage.output = u.value("output", out.usage.output);
            if (u.contains("cachedReadTokens"))
              out.usage.cache_read = u.value("cachedReadTokens", out.usage.cache_read);
            else if (u.contains("cacheReadInputTokens"))
              out.usage.cache_read = u.value("cacheReadInputTokens", out.usage.cache_read);
            else if (u.contains("cacheRead")) out.usage.cache_read = u.value("cacheRead", out.usage.cache_read);
            if (u.contains("cachedWriteTokens"))
              out.usage.cache_write = u.value("cachedWriteTokens", out.usage.cache_write);
            else if (u.contains("cacheWriteInputTokens"))
              out.usage.cache_write = u.value("cacheWriteInputTokens", out.usage.cache_write);
            else if (u.contains("cacheWrite")) out.usage.cache_write = u.value("cacheWrite", out.usage.cache_write);
            if (u.contains("totalTokens")) out.usage.total_tokens = u.value("totalTokens", out.usage.total_tokens);
            else if (u.contains("total_tokens"))
              out.usage.total_tokens = u.value("total_tokens", out.usage.total_tokens);
          };
          if (upd.contains("usage") && upd["usage"].is_object()) {
            parse_usage_obj(upd["usage"]);
          } else if (upd.contains("used") && upd["used"].is_number_integer()) {
            out.usage.total_tokens = upd["used"].get<std::int64_t>();
            if (out.usage.input == 0 && out.usage.output == 0) {
              out.usage.input = out.usage.total_tokens;
            }
          }
          if (upd.contains("cost") && upd["cost"].is_object()) {
            out.usage.cost = upd["cost"].value("amount", upd["cost"].value("total", out.usage.cost));
          } else if (upd.contains("cost") && upd["cost"].is_number()) {
            out.usage.cost = upd["cost"].get<double>();
          }
          if (cb.on_usage) cb.on_usage(out.usage);
          return;
        }
        if (kind == "tool_call" || kind == "tool_call_update") {
          const std::string tid = upd.value("toolCallId", "");
          if (tid.empty()) return;
          auto& ts = acp_tools[tid];
          const nlohmann::json next_args = extract_acp_args(upd);
          if (ts.args.empty()) {
            ts.args = next_args;
          } else if (next_args.is_object()) {
            for (auto it = next_args.begin(); it != next_args.end(); ++it) {
              if (!ts.args.contains(it.key())) ts.args[it.key()] = it.value();
            }
          }
          if (ts.name.empty() || ts.name == "tool") ts.name = infer_acp_tool_name(upd, ts.args);
          if (!ts.started) {
            ts.started = true;
            if (cb.on_tool_exec_start) cb.on_tool_exec_start(tid, ts.name, ts.args);
          }
          const std::string chunk = extract_acp_text(upd);
          if (!chunk.empty()) {
            ts.text += chunk;
          }
          if (upd.contains("content") && upd["content"].is_array()) {
            for (const auto& item : upd["content"]) {
              if (!item.is_object() || item.value("type", "") != "diff") continue;
              if (item.contains("path") && item["path"].is_string() && !ts.args.contains("path")) {
                ts.args["path"] = item["path"];
              }
              if (item.contains("oldText") && item["oldText"].is_string() && item.contains("newText") &&
                  item["newText"].is_string()) {
                int fcl = 0;
                const std::string d =
                    build_unified_diff(item["oldText"].get<std::string>(), item["newText"].get<std::string>(), 4, &fcl);
                if (!d.empty()) {
                  ts.diff = d;
                  ts.first_changed_line = fcl;
                }
              }
            }
          }
          if (!chunk.empty() || !next_args.empty()) {
            if (cb.on_tool_exec_update) cb.on_tool_exec_update(tid, ts.name, ts.args, chunk);
          }
          const std::string status = upd.value("status", "");
          if (!ts.finished && (status == "completed" || status == "failed")) {
            ts.finished = true;
            if (ts.diff.empty() && ts.name == "edit" && ts.args.contains("oldText") && ts.args["oldText"].is_string() &&
                ts.args.contains("newText") && ts.args["newText"].is_string()) {
              int fcl = 0;
              ts.diff = build_unified_diff(ts.args["oldText"].get<std::string>(), ts.args["newText"].get<std::string>(),
                                           4, &fcl);
              ts.first_changed_line = fcl;
            }
            nlohmann::json res_json = {{"content", nlohmann::json::array({{{"type", "text"}, {"text", ts.text}}})}};
            if (!ts.diff.empty()) {
              nlohmann::json det = {{"diff", ts.diff}};
              if (ts.first_changed_line > 0) det["firstChangedLine"] = ts.first_changed_line;
              res_json["details"] = std::move(det);
            }
            if (cb.on_tool_exec_end) cb.on_tool_exec_end(tid, ts.name, ts.args, res_json, status == "failed");
          }
          return;
        }
        if (kind != "agent_message_chunk" && kind != "agent_thought_chunk") return;
        if (!started) {
          started = true;
          if (cb.on_start) cb.on_start();
        }
        if (kind == "agent_message_chunk") {
          std::string chunk = (upd.contains("content") && upd["content"].is_object()) ? upd["content"].value("text", "")
                                                                                      : upd.value("text", "");
          if (!chunk.empty()) {
            if (!text_started) {
              text_started = true;
              if (cb.on_text_start) cb.on_text_start(0);
            }
            acc_text += chunk;
            if (cb.on_text_delta) cb.on_text_delta(0, chunk);
          }
        } else if (kind == "agent_thought_chunk") {
          const std::string chunk =
              (upd.contains("content") && upd["content"].is_object()) ? upd["content"].value("text", "") : "";
          if (!chunk.empty()) {
            if (!thinking_started) {
              thinking_started = true;
              if (cb.on_thinking_start) cb.on_thinking_start(1);
            }
            acc_thinking += chunk;
            if (cb.on_thinking_delta) cb.on_thinking_delta(1, chunk);
          }
        }
      },
      cancel_flag, 600);

  if (cancel_flag && cancel_flag->load()) {
    out.stop_reason = "aborted";
    out.error_message = "Aborted";
    return out;
  }
  if (!res) {
    out.stop_reason = "error";
    out.error_message = st.last_error;
    return out;
  }
  if (thinking_started) {
    out.content.push_back({.type = "thinking", .thinking = acc_thinking});
    if (cb.on_thinking_end) cb.on_thinking_end(1, acc_thinking);
  }
  if (text_started) {
    out.content.push_back({.type = "text", .text = acc_text});
    if (cb.on_text_end) cb.on_text_end(0, acc_text);
  }
  for (auto& [tid, ts] : acp_tools) {
    if (ts.started && !ts.finished) {
      ts.finished = true;
      nlohmann::json res_json = {{"content", nlohmann::json::array({{{"type", "text"}, {"text", ts.text}}})}};
      if (cb.on_tool_exec_end) cb.on_tool_exec_end(tid, ts.name, ts.args, res_json, false);
    }
  }
  if (res->contains("usage") && (*res)["usage"].is_object()) {
    const auto& u = (*res)["usage"];
    if (u.contains("inputTokens")) out.usage.input = u.value("inputTokens", out.usage.input);
    else if (u.contains("input_tokens")) out.usage.input = u.value("input_tokens", out.usage.input);
    else if (u.contains("input")) out.usage.input = u.value("input", out.usage.input);
    if (u.contains("outputTokens")) out.usage.output = u.value("outputTokens", out.usage.output);
    else if (u.contains("output_tokens")) out.usage.output = u.value("output_tokens", out.usage.output);
    else if (u.contains("output")) out.usage.output = u.value("output", out.usage.output);
    if (u.contains("cachedReadTokens")) out.usage.cache_read = u.value("cachedReadTokens", out.usage.cache_read);
    else if (u.contains("cacheReadInputTokens"))
      out.usage.cache_read = u.value("cacheReadInputTokens", out.usage.cache_read);
    else if (u.contains("cacheRead")) out.usage.cache_read = u.value("cacheRead", out.usage.cache_read);
    if (u.contains("cachedWriteTokens")) out.usage.cache_write = u.value("cachedWriteTokens", out.usage.cache_write);
    else if (u.contains("cacheWriteInputTokens"))
      out.usage.cache_write = u.value("cacheWriteInputTokens", out.usage.cache_write);
    else if (u.contains("cacheWrite")) out.usage.cache_write = u.value("cacheWrite", out.usage.cache_write);
    if (u.contains("totalTokens")) out.usage.total_tokens = u.value("totalTokens", out.usage.total_tokens);
    else if (u.contains("total_tokens")) out.usage.total_tokens = u.value("total_tokens", out.usage.total_tokens);
  }
  if (out.usage.output == 0 && (!acc_text.empty() || !acc_thinking.empty())) {
    out.usage.output =
        std::max<std::int64_t>(1, static_cast<std::int64_t>((acc_text.size() + acc_thinking.size() + 3) / 4));
  }
  if (res->contains("stopReason") && (*res)["stopReason"].is_string() &&
      (*res)["stopReason"].get<std::string>() == "cancelled") {
    out.stop_reason = "aborted";
  }
  return out;
}

static std::string build_epsilon_tools_system_prompt_append(const std::vector<ToolDefinition>& tools,
                                                            bool is_claude_acp, bool is_codex_acp) {
  if (tools.empty()) return "";
  std::string names;
  for (std::size_t i = 0; i < tools.size(); ++i) {
    if (i > 0) names += ", ";
    names += tools[i].name;
  }
  if (is_claude_acp) {
    return "You are running inside Epsilon Coding Agent.\n"
           "Epsilon provides its native tools on the MCP server named \"epsilon\" (exposed as mcp__epsilon__<tool>): " +
           names +
           ".\n"
           "ALWAYS prefer calling these Epsilon MCP tools (`mcp__epsilon__read`, `mcp__epsilon__write`, `mcp__epsilon__edit`, `mcp__epsilon__bash`, `mcp__epsilon__grep`, `mcp__epsilon__find`, `mcp__epsilon__ls`, `mcp__epsilon__ask_question`) instead of your built-in file, shell, or question tools whenever a matching Epsilon tool is available.\n"
           "This ensures Epsilon executes coding and interactive tools natively with the user's diffs, permissions, and UI.";
  }
  if (is_codex_acp) {
    return "You are running inside Epsilon Coding Agent.\n"
           "Epsilon provides its native tools on the MCP server named \"epsilon\": " +
           names +
           ".\n"
           "ALWAYS prefer calling these Epsilon MCP tools (`read`, `write`, `edit`, `bash`, `grep`, `find`, `ls`, `ask_question` on the \"epsilon\" MCP server) instead of your built-in shell or file tools whenever a matching Epsilon tool is available.\n"
           "This ensures Epsilon executes coding and interactive tools natively with the user's diffs, permissions, and UI.";
  }
  return "You are running inside Epsilon Coding Agent.\n"
         "Epsilon provides its native tools on the MCP server named \"epsilon\": " +
         names +
         ".\n"
         "ALWAYS prefer calling these Epsilon tools via `call_mcp_tool` with `ServerName: \"epsilon\"` instead of your built-in file, shell, or question tools whenever a matching Epsilon tool is available (for example, `read`, `write`, `edit`, `bash`, `grep`, `find`, `ls`, `ask_question`).\n"
         "For web search and image generation, use your own built-in `search_web` tool and `image-generator` subagent directly.\n"
         "This ensures Epsilon executes coding and interactive tools natively with the user's diffs, permissions, and UI.";
}

static bool is_internal_epsilon_mcp_tool_call(const nlohmann::json& upd, const std::string& server_name) {
  const std::string tname = to_lower_str(upd.value("name", upd.value("title", "")));
  const std::string title = to_lower_str(upd.value("title", ""));
  const std::string lower_srv = to_lower_str(server_name);
  const std::string mcp_prefix = "mcp__" + lower_srv + "__";
  if (tname.starts_with(mcp_prefix) || title.find(mcp_prefix) != std::string::npos ||
      tname.starts_with(lower_srv + "/") || title.starts_with(lower_srv + "/")) {
    return true;
  }
  const nlohmann::json input =
      (upd.contains("rawInput") && upd["rawInput"].is_object()) ? upd["rawInput"] : nlohmann::json::object();
  if (to_lower_str(input.value("server", "")) == lower_srv) {
    return true;
  }

  if (tname == "call_mcp_tool" || tname.starts_with("call_mcp_tool")) {
    const std::string sname = input.value("ServerName", input.value("serverName", ""));
    if (sname == server_name) return true;
  }
  if (tname == "read_file") {
    std::string fpath = input.value("Path", input.value("path", ""));
    if (fpath.empty() && upd.contains("locations") && upd["locations"].is_array() && !upd["locations"].empty() &&
        upd["locations"][0].is_object()) {
      fpath = upd["locations"][0].value("path", "");
    }
    const std::string lower_path = to_lower_str(fpath);
    if (lower_path.find("/mcp/" + server_name + "/") != std::string::npos ||
        lower_path.find("\\mcp\\" + server_name + "\\") != std::string::npos) {
      return true;
    }
  }
  return false;
}

static std::string build_prior_context_handoff(const std::vector<AgentMessage>& messages, std::size_t last_user_idx) {
  std::vector<std::string> lines;
  std::size_t budget = 16000;
  for (std::size_t idx = last_user_idx; idx > 0; --idx) {
    const auto& m = messages[idx - 1];
    std::string text;
    const char* prefix = nullptr;
    std::size_t max_entry_chars = 1500;
    if (m.role == "compactionSummary" || m.role == "branchSummary") {
      text = m.summary;
      prefix = "[Summary]: ";
      max_entry_chars = 6000;
    } else if (m.role == "user" || m.role == "assistant") {
      for (const auto& b : m.content) {
        if (b.type == "text" && !b.text.empty()) {
          if (!text.empty()) text.push_back('\n');
          text += b.text;
        }
      }
      prefix = (m.role == "user") ? "[User]: " : "[Assistant]: ";
    } else {
      continue;
    }
    if (text.empty()) continue;
    if (text.size() > max_entry_chars) text = text.substr(0, max_entry_chars) + "...";
    const std::string entry = std::string(prefix) + text;
    if (entry.size() + 2 > budget && !lines.empty()) break;
    lines.push_back(entry);
    budget = (entry.size() + 2 <= budget) ? (budget - entry.size() - 2) : 0;
  }
  if (lines.empty()) return "";
  std::reverse(lines.begin(), lines.end());
  std::string out =
      "<epsilon_conversation_context>\nThe following prior conversation turns occurred in Epsilon before this Antigravity ACP session started:\n\n";
  for (std::size_t i = 0; i < lines.size(); ++i) {
    if (i > 0) out += "\n\n";
    out += lines[i];
  }
  out += "\n</epsilon_conversation_context>";
  return out;
}

void acp_prepare_tools(AcpState& st, const std::vector<ToolDefinition>& tools) {
  if (!st.mcp_bridge) st.mcp_bridge = std::make_shared<AcpMcpBridge>();
  st.mcp_bridge->set_tools(tools);
  auto has_hint = [&](std::string_view needle) {
    if (to_lower_str(st.config.command).find(needle) != std::string::npos) return true;
    return std::any_of(st.config.args.begin(), st.config.args.end(),
                       [&](const std::string& a) { return to_lower_str(a).find(needle) != std::string::npos; });
  };
  const bool claude_hint = st.is_claude_acp || has_hint("claude");
  const bool codex_hint = st.is_codex_acp || has_hint("codex");
  st.system_prompt_append = build_epsilon_tools_system_prompt_append(tools, claude_hint, codex_hint);
}

AgentMessage stream_acp_completion(AcpState& st, const CompletionRequest& req, const StreamCallbacks& cb) {
  AgentMessage out;
  out.role = "assistant";
  out.api = req.model.api;
  out.provider = req.model.provider;
  out.model = req.model.id;
  out.timestamp = now_ms();

  acp_prepare_tools(st, req.tools);

  std::size_t user_turn_count = 0;
  for (const auto& m : req.messages) {
    if (m.role == "user") ++user_turn_count;
  }

  // Collect trailing toolResult messages for Case 1 (resuming an active ACP turn).
  std::vector<const AgentMessage*> trailing_tool_results;
  for (std::size_t i = req.messages.size(); i > 0; --i) {
    const auto& m = req.messages[i - 1];
    if (m.role == "toolResult") trailing_tool_results.push_back(&m);
    else break;
  }
  std::reverse(trailing_tool_results.begin(), trailing_tool_results.end());

  bool resuming_turn = false;
  if (st.active_turn && !trailing_tool_results.empty()) {
    std::lock_guard<std::mutex> lk(st.mcp_bridge->mu);
    for (const auto* tr : trailing_tool_results) {
      if (st.mcp_bridge->pending_calls.contains(tr->tool_call_id)) {
        resuming_turn = true;
        break;
      }
    }
  }

  if (!resuming_turn) {
    if (st.active_turn) {
      st.mcp_bridge->reject_all("Superseded by new ACP turn");
      if (st.active_turn->worker.joinable()) st.active_turn->worker.join();
      st.active_turn.reset();
    }
    if (!acp_ensure_session(st, st.config.cwd)) {
      out.stop_reason = "error";
      out.error_message = st.last_error.empty() ? "Failed to start ACP session" : st.last_error;
      return out;
    }
    if (!req.model.id.empty() && req.model.id != "agy" && req.model.id != st.current_model_id) {
      acp_set_model(st, req.model.id);
    }

    std::size_t last_user_idx = req.messages.size();
    for (std::size_t i = req.messages.size(); i > 0; --i) {
      if (req.messages[i - 1].role == "user") {
        last_user_idx = i - 1;
        break;
      }
    }

    nlohmann::json prompt_blocks = nlohmann::json::array();
    if (last_user_idx < req.messages.size()) {
      const auto& um = req.messages[last_user_idx];
      std::string user_text;
      for (const auto& b : um.content) {
        if (b.type == "text" && !b.text.empty()) {
          if (!user_text.empty()) user_text.push_back('\n');
          user_text += b.text;
        }
      }
      if (last_user_idx > 0 && last_user_idx < req.messages.size() && st.synced_user_turns == 0) {
        const std::string handoff = build_prior_context_handoff(req.messages, last_user_idx);
        if (!handoff.empty()) {
          user_text = user_text.empty() ? handoff : (handoff + "\n\n" + user_text);
        }
      }
      if (!user_text.empty()) {
        prompt_blocks.push_back({{"type", "text"}, {"text", user_text}});
      }
      for (const auto& b : um.content) {
        if (b.type == "image" && !b.data.empty()) {
          prompt_blocks.push_back(
              {{"type", "image"}, {"data", b.data}, {"mimeType", b.mime_type.empty() ? "image/png" : b.mime_type}});
        }
      }
    }
    if (prompt_blocks.empty()) {
      prompt_blocks.push_back({{"type", "text"}, {"text", ""}});
    }

    auto turn = std::make_shared<AcpActiveTurn>();
    {
      std::lock_guard<std::mutex> cblk(turn->cb_mu);
      turn->active_cb = &cb;
      turn->started = true;
    }
    if (cb.on_start) cb.on_start();

    st.active_turn = turn;
    auto bridge = st.mcp_bridge;
    AcpState* st_ptr = &st;

    turn->worker = std::thread([st_ptr, turn, bridge, prompt_blocks]() {
      struct AcpToolState {
        std::string name;
        nlohmann::json args = nlohmann::json::object();
        std::string text;
        std::string diff;
        int first_changed_line = 0;
        bool started = false;
        bool finished = false;
      };
      std::map<std::string, AcpToolState> acp_tools;

      auto infer_acp_tool_name = [](const nlohmann::json& upd, const nlohmann::json& args) -> std::string {
        std::string tkind = upd.value("kind", "");
        std::string title = upd.value("title", "");
        const std::string lower_title = to_lower_str(title);
        if (lower_title.find("ask_question") != std::string::npos) return "ask_question";
        if (tkind == "read" || lower_title.starts_with("read ")) return "read";
        if (tkind == "edit") {
          if (args.contains("content") && !args.contains("edits") && !args.contains("oldText")) return "write";
          return "edit";
        }
        if (lower_title.starts_with("write ")) return "write";
        if (lower_title.starts_with("edit ")) return "edit";
        if (tkind == "execute" || args.contains("command")) return "bash";
        if (tkind == "search") {
          if (args.contains("pattern")) return args.contains("glob") ? "grep" : "find";
          return "grep";
        }
        if (!title.empty()) return title;
        if (!tkind.empty()) return tkind;
        return "tool";
      };

      auto extract_acp_args = [](const nlohmann::json& upd) -> nlohmann::json {
        nlohmann::json args =
            (upd.contains("rawInput") && upd["rawInput"].is_object()) ? upd["rawInput"] : nlohmann::json::object();
        if (!args.contains("path") && upd.contains("locations") && upd["locations"].is_array() &&
            !upd["locations"].empty()) {
          const auto& loc = upd["locations"][0];
          if (loc.is_object() && loc.contains("path") && loc["path"].is_string()) args["path"] = loc["path"];
        }
        return args;
      };

      nlohmann::json prompt_params = {{"sessionId", st_ptr->session_id}, {"prompt", prompt_blocks}};
      if (!st_ptr->system_prompt_append.empty() && !st_ptr->is_claude_acp && !st_ptr->is_codex_acp &&
          !st_ptr->supports_std_system_prompt) {
        prompt_params["_meta"] = {{"antigravity", {{"systemPrompt", {{"append", st_ptr->system_prompt_append}}}}}};
      }

      const auto res = acp_call_sync(
          *st_ptr, "session/prompt", prompt_params,
          [&](const nlohmann::json& notif) {
            if (notif.value("method", "") != "session/update") return;
            if (!notif.contains("params") || !notif["params"].contains("update")) return;
            const auto& upd = notif["params"]["update"];
            const std::string kind = upd.value("sessionUpdate", "");
            if (kind == "current_model_update" || kind == "config_option_update") {
              acp_handle_model_notification(*st_ptr, notif);
              return;
            }
            std::lock_guard<std::mutex> cblk(turn->cb_mu);
            const StreamCallbacks* cur_cb = turn->active_cb;
            if (kind == "usage_update") {
              if (upd.contains("usage") && upd["usage"].is_object()) {
                const auto& u = upd["usage"];
                if (u.contains("inputTokens")) turn->usage.input = u.value("inputTokens", turn->usage.input);
                if (u.contains("outputTokens")) turn->usage.output = u.value("outputTokens", turn->usage.output);
                if (u.contains("cachedReadTokens"))
                  turn->usage.cache_read = u.value("cachedReadTokens", turn->usage.cache_read);
                if (u.contains("cachedWriteTokens"))
                  turn->usage.cache_write = u.value("cachedWriteTokens", turn->usage.cache_write);
                if (u.contains("totalTokens"))
                  turn->usage.total_tokens = u.value("totalTokens", turn->usage.total_tokens);
              } else if (upd.contains("used") && upd["used"].is_number_integer()) {
                turn->usage.total_tokens = upd["used"].get<std::int64_t>();
                if (turn->usage.input == 0 && turn->usage.output == 0) turn->usage.input = turn->usage.total_tokens;
              }
              if (cur_cb && cur_cb->on_usage) cur_cb->on_usage(turn->usage);
              return;
            }
            if (kind == "tool_call" || kind == "tool_call_update") {
              if (is_internal_epsilon_mcp_tool_call(upd, bridge->server_name)) return;
              const std::string tid = upd.value("toolCallId", "");
              if (tid.empty()) return;
              auto& ts = acp_tools[tid];
              const nlohmann::json next_args = extract_acp_args(upd);
              if (ts.args.empty()) ts.args = next_args;
              if (ts.name.empty() || ts.name == "tool") ts.name = infer_acp_tool_name(upd, ts.args);
              if (!ts.started) {
                ts.started = true;
                if (cur_cb && cur_cb->on_tool_exec_start) cur_cb->on_tool_exec_start(tid, ts.name, ts.args);
              }
              const std::string status = upd.value("status", "");
              if (!ts.finished && (status == "completed" || status == "failed" || status == "error")) {
                ts.finished = true;
                if (cur_cb && cur_cb->on_tool_exec_end) {
                  cur_cb->on_tool_exec_end(tid, ts.name, ts.args, {{"content", nlohmann::json::array()}},
                                           status != "completed");
                }
              }
              return;
            }
            if (!upd.contains("content")) return;
            const auto& c = upd["content"];
            if (c.value("type", "") != "text") return;
            const std::string delta = c.value("text", "");
            if (delta.empty()) return;
            if (kind == "agent_thought_chunk") {
              if (!turn->thinking_started) {
                turn->thinking_started = true;
                if (cur_cb && cur_cb->on_thinking_start) cur_cb->on_thinking_start(0);
              }
              turn->acc_thinking += delta;
              if (cur_cb && cur_cb->on_thinking_delta) cur_cb->on_thinking_delta(0, delta);
            } else if (kind == "agent_message_chunk") {
              if (turn->thinking_started && cur_cb && cur_cb->on_thinking_end) {
                cur_cb->on_thinking_end(0, turn->acc_thinking);
              }
              if (!turn->text_started) {
                turn->text_started = true;
                if (cur_cb && cur_cb->on_text_start) cur_cb->on_text_start(0);
              }
              turn->acc_text += delta;
              if (cur_cb && cur_cb->on_text_delta) cur_cb->on_text_delta(0, delta);
            }
          },
          nullptr, 600);

      std::lock_guard<std::mutex> lk(bridge->mu);
      if (!res) {
        turn->prompt_error = st_ptr->last_error.empty() ? "ACP session/prompt failed" : st_ptr->last_error;
        turn->stop_reason = "error";
      } else {
        if (res->contains("usage") && (*res)["usage"].is_object()) {
          const auto& u = (*res)["usage"];
          if (u.contains("inputTokens")) turn->usage.input = u.value("inputTokens", turn->usage.input);
          if (u.contains("outputTokens")) turn->usage.output = u.value("outputTokens", turn->usage.output);
          if (u.contains("cachedReadTokens"))
            turn->usage.cache_read = u.value("cachedReadTokens", turn->usage.cache_read);
          if (u.contains("cachedWriteTokens"))
            turn->usage.cache_write = u.value("cachedWriteTokens", turn->usage.cache_write);
          if (u.contains("totalTokens")) turn->usage.total_tokens = u.value("totalTokens", turn->usage.total_tokens);
        }
        const std::string sr = res->value("stopReason", "end_turn");
        if (sr == "cancelled") {
          turn->prompt_aborted = true;
          turn->stop_reason = "aborted";
        } else if (sr == "max_tokens") {
          turn->stop_reason = "length";
        } else {
          turn->stop_reason = "stop";
        }
      }
      turn->prompt_done = true;
      bridge->cv.notify_all();
    });
  } else {
    // Case 1: Resuming active ACP turn after Epsilon executed tool call(s).
    auto turn = st.active_turn;
    {
      std::lock_guard<std::mutex> cblk(turn->cb_mu);
      turn->active_cb = &cb;
      turn->acc_thinking.clear();
      turn->acc_text.clear();
      turn->thinking_started = false;
      turn->text_started = false;
    }
    if (cb.on_start) cb.on_start();

    std::lock_guard<std::mutex> lk(st.mcp_bridge->mu);
    for (const auto* tr : trailing_tool_results) {
      auto it = st.mcp_bridge->pending_calls.find(tr->tool_call_id);
      if (it == st.mcp_bridge->pending_calls.end()) continue;
      nlohmann::json mcp_content = nlohmann::json::array();
      for (const auto& b : tr->content) {
        if (b.type == "text") {
          mcp_content.push_back({{"type", "text"}, {"text", b.text}});
        } else if (b.type == "image" && !b.data.empty()) {
          mcp_content.push_back(
              {{"type", "image"}, {"data", b.data}, {"mimeType", b.mime_type.empty() ? "image/png" : b.mime_type}});
        }
      }
      if (mcp_content.empty()) {
        mcp_content.push_back({{"type", "text"}, {"text", tr->is_error ? "Tool execution failed." : "(no output)"}});
      }
      it->second->result = {{"content", std::move(mcp_content)}, {"isError", tr->is_error}};
      it->second->resolved = true;
      it->second->done_cv.notify_all();
    }
  }

  auto turn = st.active_turn;
  auto bridge = st.mcp_bridge;
  std::vector<std::shared_ptr<AcpPendingToolCall>> batch;
  bool cancelled = false;

  {
    std::unique_lock<std::mutex> lk(bridge->mu);
    while (true) {
      if (req.cancel_flag && req.cancel_flag->load()) {
        cancelled = true;
        break;
      }
      if (!bridge->incoming_queue.empty()) {
        // Coalesce parallel tool calls arriving in the same ~35ms burst.
        bridge->cv.wait_for(lk, std::chrono::milliseconds(35),
                            [&]() { return turn->prompt_done || (req.cancel_flag && req.cancel_flag->load()); });
        batch = std::move(bridge->incoming_queue);
        bridge->incoming_queue.clear();
        break;
      }
      if (turn->prompt_done) break;
      bridge->cv.wait_for(lk, std::chrono::milliseconds(40));
    }
  }

  if (cancelled) {
    {
      std::lock_guard<std::mutex> cblk(turn->cb_mu);
      turn->active_cb = nullptr;
    }
    acp_cancel_current(st);
    bridge->reject_all("Antigravity ACP request aborted");
    if (turn->worker.joinable()) turn->worker.join();
    st.active_turn.reset();
    out.stop_reason = "aborted";
    return out;
  }

  if (!batch.empty()) {
    {
      std::lock_guard<std::mutex> cblk(turn->cb_mu);
      turn->active_cb = nullptr;
      if (!turn->acc_thinking.empty()) {
        if (cb.on_thinking_end) cb.on_thinking_end(0, turn->acc_thinking);
        out.content.push_back({.type = "thinking", .thinking = turn->acc_thinking});
      }
      if (!turn->acc_text.empty()) {
        if (cb.on_text_end) cb.on_text_end(0, turn->acc_text);
        out.content.push_back({.type = "text", .text = turn->acc_text});
      }
    }
    for (const auto& call : batch) {
      const int cidx = static_cast<int>(out.content.size());
      ContentBlock tc;
      tc.type = "toolCall";
      tc.id = call->id;
      tc.name = call->name;
      tc.arguments = call->arguments;
      out.content.push_back(tc);
      if (cb.on_toolcall_start) cb.on_toolcall_start(cidx, tc.id, tc.name);
      if (cb.on_toolcall_delta) cb.on_toolcall_delta(cidx, tc.arguments.dump());
      if (cb.on_toolcall_end) cb.on_toolcall_end(cidx, tc);
    }
    out.stop_reason = "toolUse";
    return out;
  }

  // Turn finished normally or with error.
  {
    std::lock_guard<std::mutex> cblk(turn->cb_mu);
    turn->active_cb = nullptr;
    if (!turn->acc_thinking.empty()) {
      if (cb.on_thinking_end) cb.on_thinking_end(0, turn->acc_thinking);
      out.content.push_back({.type = "thinking", .thinking = turn->acc_thinking});
    }
    if (!turn->acc_text.empty()) {
      if (cb.on_text_end) cb.on_text_end(0, turn->acc_text);
      out.content.push_back({.type = "text", .text = turn->acc_text});
    }
    out.usage = turn->usage;
  }
  if (turn->worker.joinable()) turn->worker.join();
  out.stop_reason = turn->stop_reason;
  if (!turn->prompt_error.empty()) out.error_message = turn->prompt_error;
  if (out.stop_reason == "stop" || out.stop_reason == "length") {
    st.synced_user_turns = user_turn_count;
  }
  st.active_turn.reset();
  return out;
}
