#include "core/acp.hpp"
#include "core/json_util.hpp"

#include <csignal>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <poll.h>
#include <sstream>
#include <sys/wait.h>
#include <unistd.h>

static bool acp_send_json(const AcpState& st, const nlohmann::json& j) {
  if (st.write_fd < 0) return false;
  const std::string line = j.dump() + "\n";
  size_t off = 0;
  while (off < line.size()) {
    const ssize_t n = ::write(st.write_fd, line.data() + off, line.size() - off);
    if (n <= 0) return false;
    off += static_cast<size_t>(n);
  }
  return true;
}

static void acp_handle_server_request(const AcpState& st, const nlohmann::json& msg) {
  if (!msg.contains("id") || !msg.contains("method")) return;
  const nlohmann::json id = msg["id"];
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
      acp_send_json(st, {{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", -32000}, {"message", "File not found: " + p}}}});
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
      acp_send_json(st, {{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", -32000}, {"message", "Failed to write: " + p}}}});
      return;
    }
  }
  acp_send_json(st, {{"jsonrpc", "2.0"}, {"id", id}, {"result", result}});
}

static std::optional<nlohmann::json> acp_call_sync(
    AcpState& st,
    const std::string& method,
    const nlohmann::json& params,
    const std::function<void(const nlohmann::json& notif)>& on_notification = nullptr,
    std::atomic<bool>* cancel_flag = nullptr,
    int timeout_seconds = 300) {
  std::lock_guard<std::mutex> lock(st.io_mutex);
  const int req_id = st.next_id++;
  if (!acp_send_json(st, {{"jsonrpc", "2.0"}, {"id", req_id}, {"method", method}, {"params", params}})) {
    st.last_error = "Failed to send ACP request";
    return std::nullopt;
  }

  bool sent_cancel = false;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_seconds);
  char buf[8192];

  while (std::chrono::steady_clock::now() < deadline) {
    if (cancel_flag && cancel_flag->load() && !sent_cancel && !st.session_id.empty()) {
      sent_cancel = true;
      acp_send_json(st, {{"jsonrpc", "2.0"}, {"method", "session/cancel"}, {"params", {{"sessionId", st.session_id}}}});
    }

    size_t nl = st.read_buf.find('\n');
    while (nl != std::string::npos) {
      std::string line = st.read_buf.substr(0, nl);
      st.read_buf.erase(0, nl + 1);
      if (!line.empty() && line.back() == '\r') line.pop_back();
      if (!line.empty()) {
        try {
          const auto msg = nlohmann::json::parse(line);
          if (msg.contains("id") && !msg.contains("method")) {
            if (msg["id"].is_number_integer() && msg["id"].get<int>() == req_id) {
              if (msg.contains("error")) { st.last_error = msg["error"].dump(); return std::nullopt; }
              return msg.contains("result") ? msg["result"] : nlohmann::json::object();
            }
          } else if (msg.contains("id") && msg.contains("method")) {
            acp_handle_server_request(st, msg);
          } else if (msg.contains("method")) {
            if (on_notification) on_notification(msg);
          }
        } catch (...) {}
      }
      nl = st.read_buf.find('\n');
    }

    struct pollfd pfd{st.read_fd, POLLIN, 0};
    if (::poll(&pfd, 1, 50) > 0) {
      const ssize_t n = ::read(st.read_fd, buf, sizeof(buf));
      if (n > 0) st.read_buf.append(buf, static_cast<size_t>(n));
      else if (n == 0) { st.last_error = "ACP process closed stdout"; return std::nullopt; }
    }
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

  int in_pipe[2], out_pipe[2];
  if (::pipe(in_pipe) != 0 || ::pipe(out_pipe) != 0) { st.last_error = "pipe() failed"; return false; }

  const pid_t pid = ::fork();
  if (pid < 0) {
    ::close(in_pipe[0]); ::close(in_pipe[1]);
    ::close(out_pipe[0]); ::close(out_pipe[1]);
    st.last_error = "fork() failed";
    return false;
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

    std::vector<char*> argv;
    argv.push_back(const_cast<char*>(st.config.command.c_str()));
    for (const auto& a : st.config.args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    ::execvp(st.config.command.c_str(), argv.data());
    _exit(127);
  }

  ::close(in_pipe[0]);
  ::close(out_pipe[1]);
  st.pid = pid;
  st.write_fd = in_pipe[1];
  st.read_fd = out_pipe[0];

  const auto init_res = acp_call_sync(st, "initialize", {
      {"protocolVersion", 1},
      {"clientCapabilities", {{"fs", {{"readTextFile", true}, {"writeTextFile", true}}}, {"terminal", false}}},
      {"clientInfo", {{"name", "epsilon"}, {"version", "0.1.0"}}}
  }, nullptr, nullptr, 30);

  if (!init_res) { acp_stop(st); return false; }
  return true;
}

void acp_stop(AcpState& st) {
  if (st.write_fd >= 0) { ::close(st.write_fd); st.write_fd = -1; }
  if (st.read_fd >= 0) { ::close(st.read_fd); st.read_fd = -1; }
  if (st.pid > 0) {
    ::kill(st.pid, SIGTERM);
    int status = 0;
    ::waitpid(st.pid, &status, WNOHANG);
    st.pid = -1;
  }
  st.session_id.clear();
  st.read_buf.clear();
}

bool acp_ensure_session(AcpState& st, const std::string& cwd) {
  if (!acp_start(st)) return false;
  if (!st.session_id.empty()) return true;
  const auto res = acp_call_sync(st, "session/new", {
      {"cwd", cwd.empty() ? std::filesystem::current_path().string() : cwd},
      {"mcpServers", nlohmann::json::array()}
  }, nullptr, nullptr, 30);
  if (!res || !res->contains("sessionId")) {
    if (st.last_error.empty()) st.last_error = "ACP session/new did not return sessionId";
    return false;
  }
  st.session_id = (*res)["sessionId"].get<std::string>();
  return true;
}

void acp_cancel_current(AcpState& st) {
  if (!acp_is_running(st) || st.session_id.empty()) return;
  acp_send_json(st, {{"jsonrpc", "2.0"}, {"method", "session/cancel"}, {"params", {{"sessionId", st.session_id}}}});
}

AgentMessage acp_prompt(
    AcpState& st,
    const std::string& text,
    const std::vector<ContentBlock>& images,
    const StreamCallbacks& cb,
    std::atomic<bool>* cancel_flag) {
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

  nlohmann::json prompt_blocks = nlohmann::json::array();
  if (!text.empty()) prompt_blocks.push_back({{"type", "text"}, {"text", text}});
  for (const auto& img : images) {
    if (img.type == "image") prompt_blocks.push_back({{"type", "image"}, {"data", img.data}, {"mimeType", img.mime_type}});
  }

  bool started = false, text_started = false, thinking_started = false;
  std::string acc_text, acc_thinking;

  const auto res = acp_call_sync(
      st, "session/prompt", {{"sessionId", st.session_id}, {"prompt", prompt_blocks}},
      [&](const nlohmann::json& notif) {
        if (notif.value("method", "") != "session/update") return;
        if (!notif.contains("params") || !notif["params"].contains("update")) return;
        const auto& upd = notif["params"]["update"];
        const std::string kind = upd.value("sessionUpdate", "");
        if (!started) { started = true; if (cb.on_start) cb.on_start(); }
        if (kind == "agent_message_chunk") {
          std::string chunk = (upd.contains("content") && upd["content"].is_object())
                                  ? upd["content"].value("text", "")
                                  : upd.value("text", "");
          if (!chunk.empty()) {
            if (!text_started) { text_started = true; if (cb.on_text_start) cb.on_text_start(0); }
            acc_text += chunk;
            if (cb.on_text_delta) cb.on_text_delta(0, chunk);
          }
        } else if (kind == "agent_thought_chunk") {
          const std::string chunk = (upd.contains("content") && upd["content"].is_object()) ? upd["content"].value("text", "") : "";
          if (!chunk.empty()) {
            if (!thinking_started) { thinking_started = true; if (cb.on_thinking_start) cb.on_thinking_start(1); }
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
  if (thinking_started) { out.content.push_back({.type = "thinking", .thinking = acc_thinking}); if (cb.on_thinking_end) cb.on_thinking_end(1, acc_thinking); }
  if (text_started) { out.content.push_back({.type = "text", .text = acc_text}); if (cb.on_text_end) cb.on_text_end(0, acc_text); }
  if (res->contains("stopReason") && (*res)["stopReason"].is_string() && (*res)["stopReason"].get<std::string>() == "cancelled") {
    out.stop_reason = "aborted";
  }
  return out;
}
