#include "modes/modes.hpp"
#include "core/json_util.hpp"
#include "core/tools.hpp"

#include <atomic>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <functional>
#include <iostream>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

int run_print_mode(AgentContext& agent, const std::string& initial_prompt,
                   const std::vector<ContentBlock>& initial_images) {
  if (initial_prompt.empty() && initial_images.empty()) {
    std::cerr << "Error: No prompt provided in print mode.\n";
    return 1;
  }

  std::string last_error;
  agent_add_listener(agent, [&](const nlohmann::json& ev) {
    if (ev.value("type", "") == "message_end" && ev.contains("message")) {
      const auto& m = ev["message"];
      if (m.value("role", "") == "assistant" && m.contains("errorMessage") && m["errorMessage"].is_string()) {
        last_error = m["errorMessage"].get<std::string>();
      }
    }
  });

  agent_prompt(agent, initial_prompt, initial_images);
  if (const auto txt = session_last_assistant_text(agent.session)) {
    std::cout << *txt << "\n" << std::flush;
    return 0;
  }
  if (!last_error.empty()) {
    std::cerr << "Error: " << last_error << "\n";
    return 1;
  }
  return 0;
}

int run_json_mode(AgentContext& agent, const std::string& initial_prompt,
                  const std::vector<ContentBlock>& initial_images) {
  if (initial_prompt.empty() && initial_images.empty()) {
    std::cerr << "Error: No prompt provided in JSON mode.\n";
    return 1;
  }

  std::mutex out_mutex;
  auto write_jsonl = [&](const nlohmann::json& j) {
    std::lock_guard<std::mutex> lock(out_mutex);
    std::cout << j.dump() << '\n' << std::flush;
  };

  write_jsonl(session_header_to_json(agent.session.header));
  agent_add_listener(agent, write_jsonl);
  agent_prompt(agent, initial_prompt, initial_images);
  return 0;
}

int run_rpc_mode(AgentContext& agent) {
  std::mutex out_mutex;
  auto write_jsonl = [&](const nlohmann::json& j) {
    std::lock_guard<std::mutex> lock(out_mutex);
    std::cout << j.dump() << '\n' << std::flush;
  };

  auto send_resp = [&](const std::optional<std::string>& id, const std::string& cmd, bool success,
                       const nlohmann::json& data = nullptr, const std::string& error = "") {
    nlohmann::json r = {{"type", "response"}, {"command", cmd}, {"success", success}};
    if (id) r["id"] = *id;
    if (success && !data.is_null()) r["data"] = data;
    if (!success && !error.empty()) r["error"] = error;
    write_jsonl(r);
  };

  agent_add_listener(agent, write_jsonl);

  std::thread prompt_thread;
  std::thread bash_thread;
  std::atomic<bool> bash_cancel{false};

  auto join_prompt = [&]() {
    if (prompt_thread.joinable()) prompt_thread.join();
  };
  auto join_bash = [&]() {
    if (bash_thread.joinable()) bash_thread.join();
  };

  auto parse_images = [](const nlohmann::json& j) {
    std::vector<ContentBlock> imgs;
    if (j.contains("images") && j["images"].is_array()) {
      for (const auto& img : j["images"]) {
        if (img.is_object())
          imgs.push_back(
              {.type = "image", .data = img.value("data", ""), .mime_type = img.value("mimeType", "image/png")});
      }
    }
    return imgs;
  };

  std::string line;
  while (std::getline(std::cin, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.empty()) continue;

    nlohmann::json req;
    try {
      req = nlohmann::json::parse(line);
    } catch (const std::exception& e) {
      send_resp(std::nullopt, "parse", false, nullptr, e.what());
      continue;
    }

    std::optional<std::string> id;
    if (req.contains("id") && req["id"].is_string()) id = req["id"].get<std::string>();
    const std::string cmd = req.value("type", "");

    if (cmd == "prompt") {
      const std::string msg = req.value("message", "");
      const auto imgs = parse_images(req);
      if (agent.streaming.load()) {
        const std::string beh = req.value("streamingBehavior", "");
        if (beh == "steer") {
          agent_steer(agent, msg, imgs);
          send_resp(id, cmd, true, {{"disposition", "queued"}});
        } else if (beh == "followUp") {
          agent_follow_up(agent, msg, imgs);
          send_resp(id, cmd, true, {{"disposition", "queued"}});
        } else send_resp(id, cmd, false, nullptr, "Agent is streaming; specify streamingBehavior: steer|followUp");
      } else {
        join_prompt();
        prompt_thread = std::thread([&agent, msg, imgs]() { agent_prompt(agent, msg, imgs); });
        send_resp(id, cmd, true, {{"disposition", "started"}});
      }
    } else if (cmd == "steer") {
      agent_steer(agent, req.value("message", ""), parse_images(req));
      send_resp(id, cmd, true, {{"disposition", "queued"}});
    } else if (cmd == "follow_up") {
      agent_follow_up(agent, req.value("message", ""), parse_images(req));
      send_resp(id, cmd, true, {{"disposition", "queued"}});
    } else if (cmd == "abort") {
      agent_abort(agent);
      join_prompt();
      send_resp(id, cmd, true);
    } else if (cmd == "clear_queue") {
      const auto [st, fu] = agent_clear_queue(agent);
      send_resp(id, cmd, true, {{"steering", st}, {"followUp", fu}});
    } else if (cmd == "new_session") {
      agent_abort(agent);
      join_prompt();
      std::optional<std::string> ps;
      if (req.contains("parentSession") && req["parentSession"].is_string())
        ps = req["parentSession"].get<std::string>();
      std::lock_guard<std::mutex> lock(agent.state_mutex);
      agent.session = session_create(agent.config.agent_dir, agent.config.cwd, agent.session.session_dir,
                                     agent.session.persist, ps);
      send_resp(id, cmd, true, {{"cancelled", false}});
    } else if (cmd == "get_state") {
      std::lock_guard<std::mutex> lock(agent.state_mutex);
      const auto ctx = session_build_context(agent.session);
      nlohmann::json data = {{"model", model_to_json(agent.model)},
                             {"thinkingLevel", thinking_to_string(agent.thinking_level)},
                             {"isStreaming", agent.streaming.load()},
                             {"isCompacting", agent.compacting.load()},
                             {"steeringMode", agent.steering_mode == QueueMode::All ? "all" : "one-at-a-time"},
                             {"followUpMode", agent.follow_up_mode == QueueMode::All ? "all" : "one-at-a-time"},
                             {"sessionFile", agent.session.session_file.string()},
                             {"sessionId", agent.session.header.id},
                             {"autoCompactionEnabled", agent.config.auto_compaction},
                             {"messageCount", ctx.messages.size()},
                             {"pendingMessageCount", agent.steering_queue.size() + agent.follow_up_queue.size()}};
      if (!agent.session.session_name.empty()) data["sessionName"] = agent.session.session_name;
      send_resp(id, cmd, true, data);
    } else if (cmd == "get_messages") {
      std::lock_guard<std::mutex> lock(agent.state_mutex);
      const auto ctx = session_build_context(agent.session);
      nlohmann::json arr = nlohmann::json::array();
      for (const auto& m : ctx.messages) arr.push_back(agent_message_to_json(m));
      send_resp(id, cmd, true, {{"messages", arr}});
    } else if (cmd == "set_model") {
      if (auto m = models_get(agent.models, req.value("provider", ""), req.value("modelId", ""))) {
        if (agent_set_model(agent, *m)) send_resp(id, cmd, true, model_to_json(*m));
        else
          send_resp(id, cmd, false, nullptr,
                    agent.acp.last_error.empty() ? "Failed to set model" : agent.acp.last_error);
      } else send_resp(id, cmd, false, nullptr, "Model not found");
    } else if (cmd == "cycle_model") {
      const auto scoped = models_resolved_scoped(agent.models);
      std::vector<Model> pool;
      const bool is_scoped = !scoped.empty();
      if (is_scoped)
        for (const auto& sm : scoped) pool.push_back(sm.model);
      else if (agent.config.use_acp && agent.model.api == "acp") {
        for (const auto& m : agent.models.models) {
          if (m.api == "acp") pool.push_back(m);
        }
      } else pool = agent.models.models;
      if (pool.empty()) send_resp(id, cmd, true, nullptr);
      else {
        size_t idx = 0;
        for (size_t i = 0; i < pool.size(); ++i) {
          if (pool[i].provider == agent.model.provider && pool[i].id == agent.model.id) {
            idx = (i + 1) % pool.size();
            break;
          }
        }
        if (agent_set_model(agent, pool[idx])) {
          send_resp(id, cmd, true,
                    {{"model", model_to_json(pool[idx])},
                     {"thinkingLevel", thinking_to_string(agent.thinking_level)},
                     {"isScoped", is_scoped}});
        } else {
          send_resp(id, cmd, false, nullptr,
                    agent.acp.last_error.empty() ? "Failed to set model" : agent.acp.last_error);
        }
      }
    } else if (cmd == "get_available_models") {
      nlohmann::json arr = nlohmann::json::array();
      for (const auto& m : agent.models.models) arr.push_back(model_to_json(m));
      send_resp(id, cmd, true, {{"models", arr}});
    } else if (cmd == "get_grouped_models") {
      nlohmann::json arr = nlohmann::json::array();
      for (const auto& g : models_group(agent.models.models, agent.model)) {
        nlohmann::json effs = nlohmann::json::array();
        for (const auto& v : g.variants) {
          effs.push_back({{"effort", v.effort}, {"modelId", v.model.id}, {"name", v.model.name}});
        }
        arr.push_back({{"provider", g.provider},
                       {"baseId", g.base_id},
                       {"baseName", g.base_name},
                       {"defaultModelId", g.default_model.id},
                       {"isCurrent", g.is_current},
                       {"currentEffort", g.current_effort},
                       {"efforts", std::move(effs)}});
      }
      send_resp(id, cmd, true, {{"models", arr}});
    } else if (cmd == "get_available_efforts") {
      nlohmann::json arr = nlohmann::json::array();
      std::string current_effort;
      if (const auto grp = models_group_for_model(agent.models.models, agent.model); grp && !grp->variants.empty()) {
        for (const auto& v : grp->variants) arr.push_back(v.effort);
        current_effort = grp->current_effort;
      } else if (agent.config.use_acp && agent.model.api == "acp" && !agent.acp.available_efforts.empty()) {
        for (const auto& e : agent.acp.available_efforts) arr.push_back(e.id);
        current_effort = agent.acp.current_effort;
      } else {
        for (auto l : available_thinking_levels(agent.model)) arr.push_back(thinking_to_string(l));
        current_effort = std::string(thinking_to_string(agent.thinking_level));
      }
      send_resp(id, cmd, true, {{"efforts", arr}, {"current", current_effort}});
    } else if (cmd == "set_effort") {
      const std::string want = req.contains("effort") ? req.value("effort", "") : req.value("level", "");
      if (const auto grp = models_group_for_model(agent.models.models, agent.model); grp && !grp->variants.empty()) {
        if (const auto target = models_find_effort_variant(*grp, want)) {
          if (agent_set_model(agent, *target)) {
            const auto norm = normalize_effort_name(want).value_or(want);
            if (const auto lvl = parse_thinking_level(norm)) {
              agent_save_model_thinking_level(agent, *target, *lvl);
            }
            send_resp(id, cmd, true, {{"effort", norm}, {"modelId", target->id}});
          } else {
            send_resp(id, cmd, false, nullptr,
                      agent.acp.last_error.empty() ? "Failed to set effort" : agent.acp.last_error);
          }
        } else {
          send_resp(id, cmd, false, nullptr, "Invalid effort for model");
        }
      } else if (agent.config.use_acp && agent.model.api == "acp" && !agent.acp.available_efforts.empty()) {
        if (acp_set_effort(agent.acp, want)) {
          if (const auto lvl = parse_thinking_level(normalize_effort_name(want).value_or(want))) {
            agent_save_model_thinking_level(agent, agent.model, *lvl);
          }
          send_resp(id, cmd, true, {{"effort", want}});
        } else {
          send_resp(id, cmd, false, nullptr,
                    agent.acp.last_error.empty() ? "Failed to set effort" : agent.acp.last_error);
        }
      } else if (auto norm = normalize_effort_name(want)) {
        if (auto lvl = parse_thinking_level(*norm)) {
          agent_set_thinking_level(agent, *lvl);
          send_resp(id, cmd, true, {{"effort", thinking_to_string(agent.thinking_level)}});
        } else send_resp(id, cmd, false, nullptr, "Invalid effort");
      } else send_resp(id, cmd, false, nullptr, "Invalid effort");
    } else if (cmd == "set_thinking_level") {
      if (auto lvl = parse_thinking_level(req.value("level", ""))) {
        agent_set_thinking_level(agent, *lvl);
        send_resp(id, cmd, true);
      } else send_resp(id, cmd, false, nullptr, "Invalid thinking level");
    } else if (cmd == "cycle_thinking_level") {
      agent_set_thinking_level(agent, next_thinking_level(agent.model, agent.thinking_level));
      send_resp(id, cmd, true, {{"level", thinking_to_string(agent.thinking_level)}});
    } else if (cmd == "get_available_thinking_levels") {
      nlohmann::json arr = nlohmann::json::array();
      for (auto l : available_thinking_levels(agent.model)) arr.push_back(thinking_to_string(l));
      send_resp(id, cmd, true, {{"levels", arr}});
    } else if (cmd == "set_steering_mode") {
      agent.steering_mode = (req.value("mode", "all") == "one-at-a-time") ? QueueMode::OneAtATime : QueueMode::All;
      send_resp(id, cmd, true);
    } else if (cmd == "set_follow_up_mode") {
      agent.follow_up_mode = (req.value("mode", "one-at-a-time") == "all") ? QueueMode::All : QueueMode::OneAtATime;
      send_resp(id, cmd, true);
    } else if (cmd == "compact") {
      const auto res = agent_compact(agent, req.value("customInstructions", ""));
      if (res.success) {
        send_resp(id, cmd, true,
                  {{"summary", res.summary},
                   {"firstKeptEntryId", res.first_kept_entry_id},
                   {"tokensBefore", res.tokens_before},
                   {"estimatedTokensAfter", res.estimated_tokens_after},
                   {"details", {{"readFiles", res.read_files}, {"modifiedFiles", res.modified_files}}}});
      } else send_resp(id, cmd, false, nullptr, res.error);
    } else if (cmd == "set_auto_compaction") {
      agent.config.auto_compaction = req.value("enabled", true);
      send_resp(id, cmd, true);
    } else if (cmd == "set_auto_retry") {
      agent.config.auto_retry = req.value("enabled", true);
      send_resp(id, cmd, true);
    } else if (cmd == "abort_retry") {
      agent_abort(agent);
      send_resp(id, cmd, true);
    } else if (cmd == "bash") {
      join_bash();
      bash_cancel.store(false);
      const std::string bcmd = req.value("command", "");
      const bool excl = req.value("excludeFromContext", false);
      bash_thread = std::thread([&, id, bcmd, excl]() {
        ToolContext tctx;
        {
          std::lock_guard<std::mutex> lock(agent.state_mutex);
          tctx.cwd = agent.config.cwd;
          tctx.session_id = agent.session.header.id;
          tctx.session_file = agent.session.session_file.string();
        }
        tctx.cancel_flag = &bash_cancel;
        tctx.on_stream_output = [&](const std::string& delta) {
          nlohmann::json ev = {{"type", "bash_execution_update"}, {"delta", delta}};
          if (id) ev["id"] = *id;
          write_jsonl(ev);
        };
        const char* sh = std::getenv("SHELL");
        const auto r = run_shell_command((sh && *sh) ? sh : "/bin/bash", {"-c"}, bcmd, 0.0, tctx);

        AgentMessage bm;
        bm.role = "bashExecution";
        bm.command = bcmd;
        bm.output = r.output;
        bm.exit_code = r.exit_code;
        bm.cancelled = r.cancelled;
        bm.truncated = r.truncated;
        bm.full_output_path = r.full_output_path;
        bm.exclude_from_context = excl;
        bm.timestamp = now_ms();
        {
          std::lock_guard<std::mutex> lock(agent.state_mutex);
          agent.session = session_append_message(std::move(agent.session), bm);
        }

        nlohmann::json data = {
            {"output", r.output}, {"exitCode", r.exit_code}, {"cancelled", r.cancelled}, {"truncated", r.truncated}};
        if (r.full_output_path) data["fullOutputPath"] = *r.full_output_path;
        send_resp(id, "bash", true, data);
      });
    } else if (cmd == "abort_bash") {
      bash_cancel.store(true);
      join_bash();
      send_resp(id, cmd, true);
    } else if (cmd == "get_session_stats") {
      std::lock_guard<std::mutex> lock(agent.state_mutex);
      const auto st = session_get_stats(agent.session);
      send_resp(id, cmd, true,
                {{"sessionFile", st.session_file},
                 {"sessionId", st.session_id},
                 {"userMessages", st.user_messages},
                 {"assistantMessages", st.assistant_messages},
                 {"toolCalls", st.tool_calls},
                 {"toolResults", st.tool_results},
                 {"totalMessages", st.total_messages},
                 {"tokens",
                  {{"input", st.tokens.input},
                   {"output", st.tokens.output},
                   {"cacheRead", st.tokens.cache_read},
                   {"cacheWrite", st.tokens.cache_write},
                   {"total", st.tokens.total_tokens}}},
                 {"cost", st.tokens.cost}});
    } else if (cmd == "export_html") {
      std::optional<std::filesystem::path> outp;
      if (req.contains("outputPath") && req["outputPath"].is_string()) outp = req["outputPath"].get<std::string>();
      std::string written;
      std::lock_guard<std::mutex> lock(agent.state_mutex);
      if (session_export_html(agent.session, outp, written)) send_resp(id, cmd, true, {{"path", written}});
      else send_resp(id, cmd, false, nullptr, "Failed to export HTML");
    } else if (cmd == "switch_session") {
      const std::string sp = req.value("sessionPath", "");
      if (auto loaded = session_load_file(agent.config.agent_dir, sp, agent.session.persist)) {
        std::lock_guard<std::mutex> lock(agent.state_mutex);
        agent.session = std::move(*loaded);
        send_resp(id, cmd, true, {{"cancelled", false}});
      } else send_resp(id, cmd, false, nullptr, "Failed to load session: " + sp);
    } else if (cmd == "fork") {
      std::lock_guard<std::mutex> lock(agent.state_mutex);
      if (auto res = session_fork_from(agent.session, req.value("entryId", ""))) {
        agent.session = std::move(res->first);
        send_resp(id, cmd, true, {{"text", res->second}, {"cancelled", false}});
      } else send_resp(id, cmd, false, nullptr, "Entry not found");
    } else if (cmd == "clone") {
      std::lock_guard<std::mutex> lock(agent.state_mutex);
      agent.session = session_clone_current(agent.session);
      send_resp(id, cmd, true, {{"cancelled", false}});
    } else if (cmd == "get_fork_messages") {
      std::lock_guard<std::mutex> lock(agent.state_mutex);
      nlohmann::json arr = nlohmann::json::array();
      for (const auto& [eid, txt] : session_get_fork_messages(agent.session))
        arr.push_back({{"entryId", eid}, {"text", txt}});
      send_resp(id, cmd, true, {{"messages", arr}});
    } else if (cmd == "get_entries") {
      std::lock_guard<std::mutex> lock(agent.state_mutex);
      nlohmann::json arr = nlohmann::json::array();
      std::optional<std::string> since;
      if (req.contains("since") && req["since"].is_string()) since = req["since"].get<std::string>();
      bool found = !since.has_value();
      for (const auto& e : agent.session.entries) {
        if (!found) {
          if (e.id == *since) found = true;
          continue;
        }
        arr.push_back(e.raw);
      }
      if (!found) send_resp(id, cmd, false, nullptr, "Unknown since entryId");
      else send_resp(id, cmd, true, {{"entries", arr}, {"leafId", agent.session.leaf_id.value_or("")}});
    } else if (cmd == "get_tree") {
      std::lock_guard<std::mutex> lock(agent.state_mutex);
      std::function<nlohmann::json(const SessionTreeNode&)> ser = [&](const SessionTreeNode& n) {
        nlohmann::json ch = nlohmann::json::array();
        for (const auto& c : n.children) ch.push_back(ser(c));
        return nlohmann::json{{"entry", n.entry.raw}, {"children", ch}};
      };
      nlohmann::json arr = nlohmann::json::array();
      for (const auto& r : session_get_tree(agent.session)) arr.push_back(ser(r));
      send_resp(id, cmd, true, {{"tree", arr}, {"leafId", agent.session.leaf_id.value_or("")}});
    } else if (cmd == "get_last_assistant_text") {
      std::lock_guard<std::mutex> lock(agent.state_mutex);
      const auto txt = session_last_assistant_text(agent.session);
      send_resp(id, cmd, true, {{"text", txt ? nlohmann::json(*txt) : nlohmann::json(nullptr)}});
    } else if (cmd == "set_session_name") {
      std::lock_guard<std::mutex> lock(agent.state_mutex);
      agent.session = session_append_session_info(std::move(agent.session), req.value("name", ""));
      send_resp(id, cmd, true);
    } else if (cmd == "set_label") {
      const std::string target_id = req.value("targetId", "");
      std::optional<std::string> label;
      if (req.contains("label") && req["label"].is_string() && !req["label"].get<std::string>().empty()) {
        label = req["label"].get<std::string>();
      }
      {
        std::lock_guard<std::mutex> lock(agent.state_mutex);
        agent.session = session_append_label(std::move(agent.session), target_id, label);
      }
      send_resp(id, cmd, true);
    } else if (cmd == "context_edit") {
      const std::string target_id = req.value("targetId", "");
      std::optional<std::string> repl;
      if (req.contains("replacement") && req["replacement"].is_string()) {
        repl = req["replacement"].get<std::string>();
      }
      {
        std::lock_guard<std::mutex> lock(agent.state_mutex);
        agent.session = session_append_context_edit(std::move(agent.session), target_id, repl);
      }
      send_resp(id, cmd, true);
    } else if (cmd == "get_commands") {
      nlohmann::json arr = nlohmann::json::array();
      for (const auto& s : agent.ext.skills) {
        arr.push_back({{"name", "skill:" + s.name},
                       {"description", s.description},
                       {"source", "skill"},
                       {"sourceInfo", {{"path", s.path}, {"source", s.source}, {"baseDir", s.base_dir}}}});
      }
      for (const auto& t : agent.ext.templates) {
        arr.push_back({{"name", t.name},
                       {"description", t.description},
                       {"source", "prompt"},
                       {"sourceInfo", {{"path", t.path}, {"source", t.source}}}});
      }
      send_resp(id, cmd, true, {{"commands", arr}});
    } else {
      send_resp(id, cmd, false, nullptr, "Unknown RPC command: " + cmd);
    }
  }

  agent_abort(agent);
  join_prompt();
  bash_cancel.store(true);
  join_bash();
  return 0;
}
