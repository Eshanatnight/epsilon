#include "core/acp.hpp"
#include "core/tools.hpp"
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
  st.current_model_id.clear();
  st.available_models.clear();
  st.model_config_id.clear();
  st.use_config_option_for_model = false;
  st.read_buf.clear();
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

void acp_apply_config_options(AcpState& st, const nlohmann::json& config_options) {
  if (!config_options.is_array()) return;
  for (const auto& opt : config_options) {
    if (!opt.is_object()) continue;
    const std::string category = opt.value("category", "");
    const std::string id = opt.value("id", "");
    if (category != "model" && id != "model") continue;
    if (!opt.contains("options") || !opt["options"].is_array()) continue;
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
    break;
  }
}

void acp_apply_session_models(AcpState& st, const nlohmann::json& session_result) {
  if (!session_result.is_object()) return;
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
        return;
      }
    }
  }
  if (session_result.contains("configOptions")) {
    acp_apply_config_options(st, session_result["configOptions"]);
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
  } else if (kind == "config_option_update" && st.use_config_option_for_model && upd.contains("configOptions")) {
    acp_apply_config_options(st, upd["configOptions"]);
  }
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
        st,
        "session/set_config_option",
        {{"sessionId", st.session_id}, {"configId", cfg_id}, {"value", model_id}},
        [&](const nlohmann::json& notif) { acp_handle_model_notification(st, notif); },
        nullptr,
        30);
    if (!res) return false;
    st.current_model_id = model_id;
    if (res->contains("configOptions")) acp_apply_config_options(st, (*res)["configOptions"]);
    return true;
  }

  const auto res = acp_call_sync(
      st,
      "session/set_model",
      {{"sessionId", st.session_id}, {"modelId", model_id}},
      [&](const nlohmann::json& notif) { acp_handle_model_notification(st, notif); },
      nullptr,
      30);
  if (!res) return false;
  st.current_model_id = model_id;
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
  out.model = st.current_model_id.empty() ? "agy" : st.current_model_id;

  nlohmann::json prompt_blocks = nlohmann::json::array();
  if (!text.empty()) prompt_blocks.push_back({{"type", "text"}, {"text", text}});
  for (const auto& img : images) {
    if (img.type == "image") prompt_blocks.push_back({{"type", "image"}, {"data", img.data}, {"mimeType", img.mime_type}});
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
    const std::string tkind = upd.value("kind", "");
    const std::string title = upd.value("title", "");
    std::string lower_title = title;
    for (char& c : lower_title) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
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
    nlohmann::json args = (upd.contains("rawInput") && upd["rawInput"].is_object())
                              ? upd["rawInput"]
                              : nlohmann::json::object();
    if (!args.contains("command") && args.contains("cmd") && args["cmd"].is_string()) {
      args["command"] = args["cmd"];
    }
    if (!args.contains("path") && upd.contains("locations") && upd["locations"].is_array() && !upd["locations"].empty()) {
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
      else if (upd["rawOutput"].is_object() && upd["rawOutput"].contains("output") && upd["rawOutput"]["output"].is_string()) {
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
            if (u.contains("cachedReadTokens")) out.usage.cache_read = u.value("cachedReadTokens", out.usage.cache_read);
            else if (u.contains("cacheReadInputTokens")) out.usage.cache_read = u.value("cacheReadInputTokens", out.usage.cache_read);
            else if (u.contains("cacheRead")) out.usage.cache_read = u.value("cacheRead", out.usage.cache_read);
            if (u.contains("cachedWriteTokens")) out.usage.cache_write = u.value("cachedWriteTokens", out.usage.cache_write);
            else if (u.contains("cacheWriteInputTokens")) out.usage.cache_write = u.value("cacheWriteInputTokens", out.usage.cache_write);
            else if (u.contains("cacheWrite")) out.usage.cache_write = u.value("cacheWrite", out.usage.cache_write);
            if (u.contains("totalTokens")) out.usage.total_tokens = u.value("totalTokens", out.usage.total_tokens);
            else if (u.contains("total_tokens")) out.usage.total_tokens = u.value("total_tokens", out.usage.total_tokens);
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
              if (item.contains("oldText") && item["oldText"].is_string() &&
                  item.contains("newText") && item["newText"].is_string()) {
                int fcl = 0;
                const std::string d = build_unified_diff(
                    item["oldText"].get<std::string>(),
                    item["newText"].get<std::string>(),
                    4,
                    &fcl);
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
            if (ts.diff.empty() && ts.name == "edit" &&
                ts.args.contains("oldText") && ts.args["oldText"].is_string() &&
                ts.args.contains("newText") && ts.args["newText"].is_string()) {
              int fcl = 0;
              ts.diff = build_unified_diff(
                  ts.args["oldText"].get<std::string>(),
                  ts.args["newText"].get<std::string>(),
                  4,
                  &fcl);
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
  if (res->contains("usage") && (*res)["usage"].is_object()) {
    const auto& u = (*res)["usage"];
    if (u.contains("inputTokens")) out.usage.input = u.value("inputTokens", out.usage.input);
    else if (u.contains("input_tokens")) out.usage.input = u.value("input_tokens", out.usage.input);
    else if (u.contains("input")) out.usage.input = u.value("input", out.usage.input);
    if (u.contains("outputTokens")) out.usage.output = u.value("outputTokens", out.usage.output);
    else if (u.contains("output_tokens")) out.usage.output = u.value("output_tokens", out.usage.output);
    else if (u.contains("output")) out.usage.output = u.value("output", out.usage.output);
    if (u.contains("cachedReadTokens")) out.usage.cache_read = u.value("cachedReadTokens", out.usage.cache_read);
    else if (u.contains("cacheReadInputTokens")) out.usage.cache_read = u.value("cacheReadInputTokens", out.usage.cache_read);
    else if (u.contains("cacheRead")) out.usage.cache_read = u.value("cacheRead", out.usage.cache_read);
    if (u.contains("cachedWriteTokens")) out.usage.cache_write = u.value("cachedWriteTokens", out.usage.cache_write);
    else if (u.contains("cacheWriteInputTokens")) out.usage.cache_write = u.value("cacheWriteInputTokens", out.usage.cache_write);
    else if (u.contains("cacheWrite")) out.usage.cache_write = u.value("cacheWrite", out.usage.cache_write);
    if (u.contains("totalTokens")) out.usage.total_tokens = u.value("totalTokens", out.usage.total_tokens);
    else if (u.contains("total_tokens")) out.usage.total_tokens = u.value("total_tokens", out.usage.total_tokens);
  }
  if (out.usage.output == 0 && (!acc_text.empty() || !acc_thinking.empty())) {
    out.usage.output = std::max<std::int64_t>(
        1, static_cast<std::int64_t>((acc_text.size() + acc_thinking.size() + 3) / 4));
  }
  if (res->contains("stopReason") && (*res)["stopReason"].is_string() && (*res)["stopReason"].get<std::string>() == "cancelled") {
    out.stop_reason = "aborted";
  }
  return out;
}
