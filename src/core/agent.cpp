#include "core/agent.hpp"
#include "core/json_util.hpp"
#include "core/subagents.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <format>
#include <fstream>
#include <iterator>
#include <limits>
#include <sstream>
#include <thread>

std::shared_ptr<AgentContext> agent_create(const AgentConfig& cfg, const AuthState& auth, const ModelCatalog& models,
                                           const SessionState& session, const McpState& mcp, const ExtState& ext) {
  auto ctx = std::make_shared<AgentContext>();
  ctx->config = cfg;
  ctx->auth = auth;
  ctx->models = models;
  ctx->session = session;
  ctx->mcp = mcp;
  ctx->ext = ext;
  ctx->acp.config = AcpConfig{ctx->config.acp_command, ctx->config.acp_args, ctx->config.cwd, true};

  ctx->steering_mode = ctx->config.settings.steering_mode;
  ctx->follow_up_mode = ctx->config.settings.follow_up_mode;
  ctx->config.auto_compaction = ctx->config.settings.compaction.enabled;
  ctx->config.auto_retry = ctx->config.settings.retry.enabled;
  ctx->config.max_retries = ctx->config.settings.retry.max_retries;

  ctx->model = models_default(ctx->models);
  if (ctx->config.settings.default_provider && ctx->config.settings.default_model) {
    if (auto dm =
            models_get(ctx->models, *ctx->config.settings.default_provider, *ctx->config.settings.default_model)) {
      ctx->model = *dm;
    }
  } else if (ctx->config.settings.default_model) {
    if (auto rm = models_resolve_pattern(ctx->models, *ctx->config.settings.default_model)) {
      ctx->model = rm->model;
      if (rm->thinking && !ctx->config.settings.default_thinking_level) {
        ctx->thinking_level = clamp_thinking_level(ctx->model, *rm->thinking);
      }
    }
  }
  if (ctx->config.settings.default_thinking_level) {
    ctx->thinking_level = clamp_thinking_level(ctx->model, *ctx->config.settings.default_thinking_level);
  }
  if (ctx->config.use_acp) {
    if (ctx->model.api != "acp") {
      if (auto acp_m = models_get(ctx->models, "acp", "agy")) ctx->model = *acp_m;
    }
    std::vector<ToolDefinition> active_defs;
    for (const auto& t : agent_active_tools(*ctx)) active_defs.push_back(t.definition);
    acp_prepare_tools(ctx->acp, active_defs);
    agent_refresh_acp_models(*ctx);
  }
  if (const auto saved = agent_saved_thinking_level(*ctx, ctx->model)) {
    if (const auto grp = models_group_for_model(ctx->models.models, ctx->model); grp && !grp->variants.empty()) {
      const Model target = models_resolve_group_effort(*grp, thinking_to_string(*saved));
      if (target.id != ctx->model.id && acp_set_model(ctx->acp, target.id)) {
        ctx->model = target;
      }
    } else {
      ctx->thinking_level = clamp_thinking_level(ctx->model, *saved);
    }
  }
  ctx->last_activity_ms.store(now_ms());
  ctx->subagents = subagent_manager_create();

  const std::string warm_mode = ctx->config.settings.cache_warming;
  if (warm_mode == "idle" || warm_mode == "streaming") {
    AgentContext* raw_ctx = ctx.get();
    ctx->warmer_thread = std::jthread([raw_ctx, warm_mode](std::stop_token stoken) {
      std::atomic<bool> cancel_req{false};
      std::stop_callback stop_cb(stoken, [&cancel_req]() { cancel_req.store(true); });
      while (!stoken.stop_requested()) {
        for (int i = 0; i < 10 && !stoken.stop_requested(); ++i) {
          std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (stoken.stop_requested()) break;
        const bool is_streaming = raw_ctx->streaming.load();
        if (!cache_warmer_should_warm(warm_mode, is_streaming)) continue;
        const std::int64_t now = now_ms();
        if (now - raw_ctx->last_activity_ms.load() < 240000) continue;

        Model m;
        std::string key;
        std::vector<AgentMessage> msgs;
        std::string sys_prompt;
        std::string sess_id;
        {
          std::lock_guard<std::mutex> lock(raw_ctx->state_mutex);
          m = raw_ctx->model;
          key =
              auth_resolve_api_key_mut(raw_ctx->auth, m.provider, models_provider_api_key(raw_ctx->models, m.provider))
                  .value_or("");
          msgs = session_build_context(raw_ctx->session).messages;
          sys_prompt = agent_build_system_prompt(*raw_ctx);
          sess_id = raw_ctx->session.header.id;
        }
        if (key.empty() || msgs.empty() || m.api == "acp" || m.api == "pi-virtual") continue;
        CompletionRequest wreq;
        wreq.model = m;
        wreq.api_key = key;
        wreq.system_prompt = std::move(sys_prompt);
        wreq.messages = std::move(msgs);
        wreq.session_id = std::move(sess_id);
        wreq.transport = raw_ctx->config.settings.transport;
        wreq.cancel_flag = &cancel_req;
        stream_completion(cache_warmer_build_request(wreq), {});
        raw_ctx->last_activity_ms.store(now_ms());
      }
    });
  }
  return ctx;
}

AgentContext::~AgentContext() {
  if (warmer_thread.joinable()) {
    warmer_thread.request_stop();
    warmer_thread.join();
  }
  subagent_manager_shutdown(subagents);
  acp_stop(acp);
}

void agent_add_listener(AgentContext& ctx, EventListener listener) {
  std::lock_guard<std::mutex> lock(ctx.listeners_mutex);
  ctx.listeners.push_back(std::move(listener));
}

void agent_emit_event(AgentContext& ctx, const nlohmann::json& ev) {
  std::vector<EventListener> copy;
  {
    std::lock_guard<std::mutex> lock(ctx.listeners_mutex);
    copy = ctx.listeners;
  }
  for (const auto& fn : copy)
    if (fn) fn(ev);
}

bool agent_refresh_acp_models(AgentContext& ctx) {
  if (!acp_ensure_session(ctx.acp, ctx.config.cwd)) return false;
  const auto acp_models = acp_catalog_models(ctx.acp);
  if (acp_models.empty()) return false;
  std::lock_guard<std::mutex> lock(ctx.state_mutex);
  ctx.models = models_set_acp_models(std::move(ctx.models), acp_models);
  if (ctx.model.api == "acp") {
    if (auto cur = models_get(ctx.models, "acp", ctx.acp.current_model_id)) {
      ctx.model = *cur;
    } else {
      ctx.model = acp_models.front();
    }
    ctx.thinking_level = clamp_thinking_level(ctx.model, ctx.thinking_level);
  }
  return true;
}

namespace {

std::string model_thinking_key(const std::vector<Model>& catalog_models, const Model& m) {
  if (const auto grp = models_group_for_model(catalog_models, m); grp && !grp->variants.empty()) {
    return grp->provider + "/" + grp->base_id;
  }
  return m.provider + "/" + m.id;
}

std::optional<ThinkingLevel> find_saved_thinking_unlocked(const AgentContext& ctx, const Model& m) {
  const auto& map = ctx.config.settings.model_thinking_levels;
  if (map.empty()) return std::nullopt;
  const std::string full = model_thinking_key(ctx.models.models, m);
  if (auto it = map.find(full); it != map.end()) return it->second;
  if (auto it = map.find(m.provider + "/" + m.id); it != map.end()) return it->second;
  if (const auto grp = models_group_for_model(ctx.models.models, m); grp && !grp->variants.empty()) {
    if (auto it = map.find(grp->base_id); it != map.end()) return it->second;
  }
  if (auto it = map.find(m.id); it != map.end()) return it->second;
  return std::nullopt;
}

void persist_thinking_levels_unlocked(const AgentContext& ctx) {
  if (ctx.config.agent_dir.empty()) return;
  nlohmann::json obj = nlohmann::json::object();
  for (const auto& [k, v] : ctx.config.settings.model_thinking_levels) {
    obj[k] = thinking_to_string(v);
  }
  settings_patch_global(ctx.config.agent_dir, {{"modelThinkingLevels", std::move(obj)}});
}

} // namespace

std::optional<ThinkingLevel> agent_saved_thinking_level(const AgentContext& ctx, const Model& m) {
  return find_saved_thinking_unlocked(ctx, m);
}

void agent_save_model_thinking_level(AgentContext& ctx, const Model& m, ThinkingLevel lvl) {
  std::lock_guard<std::mutex> lock(ctx.state_mutex);
  const std::string key = model_thinking_key(ctx.models.models, m);
  ctx.config.settings.model_thinking_levels[key] = lvl;
  persist_thinking_levels_unlocked(ctx);
}

bool agent_set_model(AgentContext& ctx, const Model& m) {
  if (m.api == "acp" && (!ctx.acp.available_models.empty() || m.id != "agy")) {
    if (!acp_set_model(ctx.acp, m.id)) return false;
  }
  std::lock_guard<std::mutex> lock(ctx.state_mutex);
  ctx.model = m;
  const auto saved = find_saved_thinking_unlocked(ctx, ctx.model);
  ctx.thinking_level = clamp_thinking_level(ctx.model, saved.value_or(ctx.thinking_level));
  ctx.session = session_append_model_change(std::move(ctx.session), ctx.model.provider, ctx.model.id);
  return true;
}

void agent_set_thinking_level(AgentContext& ctx, ThinkingLevel lvl) {
  ThinkingLevel clamped;
  {
    std::lock_guard<std::mutex> lock(ctx.state_mutex);
    clamped = clamp_thinking_level(ctx.model, lvl);
    ctx.thinking_level = clamped;
    ctx.config.settings.model_thinking_levels[model_thinking_key(ctx.models.models, ctx.model)] = clamped;
    persist_thinking_levels_unlocked(ctx);
    ctx.session = session_append_thinking_level_change(std::move(ctx.session), clamped);
  }
  agent_emit_event(ctx, {{"type", "thinking_level_changed"}, {"level", thinking_to_string(clamped)}});
}

static void emit_queue_update(AgentContext& ctx) {
  std::vector<std::string> st, fu;
  {
    std::lock_guard<std::mutex> lock(ctx.state_mutex);
    for (const auto& q : ctx.steering_queue) st.push_back(q.text);
    for (const auto& q : ctx.follow_up_queue) fu.push_back(q.text);
  }
  agent_emit_event(ctx, {{"type", "queue_update"}, {"steering", st}, {"followUp", fu}});
}

void agent_steer(AgentContext& ctx, const std::string& text, const std::vector<ContentBlock>& images) {
  {
    std::lock_guard<std::mutex> lock(ctx.state_mutex);
    ctx.steering_queue.push_back({text, images});
  }
  emit_queue_update(ctx);
}

void agent_follow_up(AgentContext& ctx, const std::string& text, const std::vector<ContentBlock>& images) {
  {
    std::lock_guard<std::mutex> lock(ctx.state_mutex);
    ctx.follow_up_queue.push_back({text, images});
  }
  emit_queue_update(ctx);
}

std::pair<std::vector<std::string>, std::vector<std::string>> agent_clear_queue(AgentContext& ctx) {
  std::vector<std::string> st, fu;
  {
    std::lock_guard<std::mutex> lock(ctx.state_mutex);
    for (const auto& q : ctx.steering_queue) st.push_back(q.text);
    for (const auto& q : ctx.follow_up_queue) fu.push_back(q.text);
    ctx.steering_queue.clear();
    ctx.follow_up_queue.clear();
  }
  emit_queue_update(ctx);
  return {st, fu};
}

std::size_t agent_pending_count(AgentContext& ctx) {
  std::lock_guard<std::mutex> lock(ctx.state_mutex);
  return ctx.steering_queue.size() + ctx.follow_up_queue.size();
}

static std::int64_t estimate_text_tokens(std::string_view text) {
  if (text.empty()) return 0;
  return (static_cast<std::int64_t>(text.size()) + 3) / 4;
}

static std::string build_base_system_prompt(const AgentContext& ctx) {
  std::ostringstream oss;
  if (!ctx.config.custom_system_prompt.empty()) {
    oss << ctx.config.custom_system_prompt;
  } else {
    oss << "You are Epsilon, an expert coding assistant operating in a terminal.\n"
        << "Working directory: " << ctx.config.cwd << "\n"
        << "Be concise, accurate, and verify changes with tools.\n";
  }
  for (const auto& app : ctx.config.append_system_prompts) {
    if (!app.empty()) oss << "\n\n" << app;
  }
  return oss.str();
}

static std::string build_skills_prompt_block(const AgentContext& ctx, std::size_t* active_count = nullptr) {
  std::ostringstream oss;
  std::size_t count = 0;
  for (const auto& s : ctx.ext.skills) {
    if (!s.disable_model_invocation && !s.description.empty()) {
      if (count == 0) {
        oss << "<available_skills>\nUse the read tool to load a skill's SKILL.md when relevant:\n";
      }
      oss << "- " << s.name << " (" << s.path << "): " << s.description << "\n";
      ++count;
    }
  }
  if (count > 0) oss << "</available_skills>";
  if (active_count) *active_count = count;
  return oss.str();
}

static bool is_excluded_tool(const AgentConfig& cfg, const std::string& name) {
  return std::find(cfg.excluded_tools.begin(), cfg.excluded_tools.end(), name) != cfg.excluded_tools.end();
}

static std::int64_t estimate_tool_tokens(const ToolDefinition& def) {
  const std::size_t chars = def.name.size() + def.description.size() + def.parameters.dump().size();
  return chars == 0 ? 0 : static_cast<std::int64_t>((chars + 3) / 4);
}

static bool is_plan_mode_allowed_tool(std::string_view name) {
  return name == "read" || name == "grep" || name == "find" || name == "ls" || name == "ask_question" ||
         name == "tool_search" || name == "list_mcp_resources" || name == "list_mcp_resource_templates" ||
         name == "read_mcp_resource" || name == "subagent_agents" || name == "subagent_status" ||
         name == "subagent_wait";
}

void agent_set_plan_mode(AgentContext& ctx, bool enabled) {
  ctx.plan_mode.store(enabled);
  if (ctx.config.use_acp) {
    std::vector<ToolDefinition> active_defs;
    for (const auto& t : agent_active_tools(ctx)) active_defs.push_back(t.definition);
    acp_prepare_tools(ctx.acp, active_defs);
  }
  agent_emit_event(ctx, {{"type", "plan_mode_changed"}, {"enabled", enabled}});
}

void agent_begin_checkpoint(AgentContext& ctx, const std::string& label) {
  std::lock_guard<std::mutex> lock(ctx.state_mutex);
  const std::string id = "cp_" + std::to_string(ctx.next_checkpoint_seq++);
  ctx.active_checkpoint_id = id;
  std::string trimmed = trim_str(label);
  if (trimmed.size() > 64) trimmed = trimmed.substr(0, 64) + "...";
  ctx.checkpoints.push_back(WorkspaceCheckpoint{
      .id = id,
      .entry_id = ctx.session.leaf_id.value_or(""),
      .label = std::move(trimmed),
      .timestamp = now_ms(),
      .files = {},
  });
}

void agent_record_file_snapshot(AgentContext& ctx, const std::string& raw_path) {
  if (raw_path.empty()) return;
  std::filesystem::path target(raw_path);
  if (target.is_relative() && !ctx.config.cwd.empty()) {
    target = std::filesystem::path(ctx.config.cwd) / target;
  }
  std::error_code ec;
  target = std::filesystem::weakly_canonical(target, ec);
  if (ec) target = std::filesystem::path(raw_path);
  const std::string abs_path = target.string();

  constexpr std::uintmax_t MAX_SNAPSHOT_BYTES = 16ULL * 1024ULL * 1024ULL;
  std::lock_guard<std::mutex> lock(ctx.state_mutex);
  if (ctx.active_checkpoint_id.empty()) {
    const std::string id = "cp_" + std::to_string(ctx.next_checkpoint_seq++);
    ctx.active_checkpoint_id = id;
    ctx.checkpoints.push_back(WorkspaceCheckpoint{
        .id = id,
        .entry_id = ctx.session.leaf_id.value_or(""),
        .label = target.filename().string(),
        .timestamp = now_ms(),
        .files = {},
    });
  }
  auto it = std::ranges::find_if(
      ctx.checkpoints, [&](const WorkspaceCheckpoint& cp) { return cp.id == ctx.active_checkpoint_id; });
  if (it == ctx.checkpoints.end()) return;
  const bool already =
      std::ranges::any_of(it->files, [&](const FileSnapshot& fs) { return fs.path == abs_path; });
  if (already) return;

  FileSnapshot snap;
  snap.path = abs_path;
  ec.clear();
  if (std::filesystem::exists(target, ec) && std::filesystem::is_regular_file(target, ec)) {
    const auto sz = std::filesystem::file_size(target, ec);
    if (!ec && sz <= MAX_SNAPSHOT_BYTES) {
      std::ifstream ifs(target, std::ios::binary);
      if (ifs) {
        snap.existed = true;
        snap.content.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
      } else {
        return;
      }
    } else {
      return;
    }
  }
  it->files.push_back(std::move(snap));
}

std::vector<WorkspaceCheckpoint> agent_list_checkpoints(AgentContext& ctx) {
  std::lock_guard<std::mutex> lock(ctx.state_mutex);
  std::vector<WorkspaceCheckpoint> out;
  for (const auto& cp : ctx.checkpoints) {
    if (!cp.files.empty()) out.push_back(cp);
  }
  return out;
}

std::pair<bool, std::string> agent_rewind_checkpoint(AgentContext& ctx, const std::string& checkpoint_id) {
  std::vector<WorkspaceCheckpoint> to_restore;
  std::string target_entry;
  std::string target_label;
  {
    std::lock_guard<std::mutex> lock(ctx.state_mutex);
    const auto it = std::ranges::find_if(
        ctx.checkpoints, [&](const WorkspaceCheckpoint& cp) { return cp.id == checkpoint_id; });
    if (it == ctx.checkpoints.end()) {
      return {false, "Unknown checkpoint: " + checkpoint_id};
    }
    target_entry = it->entry_id;
    target_label = it->label;
    to_restore.assign(it, ctx.checkpoints.end());
    ctx.checkpoints.erase(it, ctx.checkpoints.end());
    ctx.active_checkpoint_id.clear();
  }

  std::size_t restored = 0;
  std::size_t removed = 0;
  for (auto cp_it = to_restore.rbegin(); cp_it != to_restore.rend(); ++cp_it) {
    for (auto f_it = cp_it->files.rbegin(); f_it != cp_it->files.rend(); ++f_it) {
      const std::filesystem::path p(f_it->path);
      std::error_code ec;
      if (f_it->existed) {
        if (p.has_parent_path()) std::filesystem::create_directories(p.parent_path(), ec);
        std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
        if (ofs) {
          ofs.write(f_it->content.data(), static_cast<std::streamsize>(f_it->content.size()));
          ++restored;
        }
      } else {
        if (std::filesystem::remove(p, ec)) ++removed;
      }
    }
  }

  if (!target_entry.empty()) {
    std::lock_guard<std::mutex> lock(ctx.state_mutex);
    auto [next_sess, ok] = session_branch_to(ctx.session, target_entry);
    if (ok) ctx.session = std::move(next_sess);
  }
  return {true, std::format("Rewound to {} ({}): {} file(s) restored, {} removed.", checkpoint_id, target_label,
                            restored, removed)};
}

std::string agent_build_system_prompt(const AgentContext& ctx) {
  std::ostringstream oss;
  oss << build_base_system_prompt(ctx);
  if (ctx.plan_mode.load()) {
    oss << "\n\nPLAN MODE (READ-ONLY): Only inspect, search, analyze, and ask clarifying questions. "
           "Do not attempt to edit files or run shell commands; present a concrete plan instead.";
  }
  for (const auto& cf : ctx.ext.context_files) {
    oss << "\n\n" << cf;
  }
  const std::string skills_block = build_skills_prompt_block(ctx);
  if (!skills_block.empty()) oss << "\n\n" << skills_block;
  return oss.str();
}

static std::shared_ptr<McpState> mcp_state_handle(AgentContext& ctx) {
  if (auto self = ctx.weak_from_this().lock()) {
    return std::shared_ptr<McpState>(std::move(self), &ctx.mcp);
  }
  return std::shared_ptr<McpState>(&ctx.mcp, [](McpState*) {});
}

static HookResult run_agent_hooks(AgentContext& ctx, const std::string& event, const nlohmann::json& payload) {
  PluginState plugins_snap;
  {
    std::lock_guard<std::mutex> lock(ctx.state_mutex);
    plugins_snap = ctx.plugins;
  }
  return plugins_run_hooks(plugins_snap, event, payload, ctx.config.cwd);
}

std::vector<RegisteredTool> agent_active_tools(AgentContext& ctx) {
  std::vector<RegisteredTool> all = create_builtin_tools(ctx.config.enabled_tools);
  if (ctx.config.subagent_depth < ctx.config.max_subagent_depth && !ctx.config.enabled_tools.empty()) {
    auto sub_tools = subagent_create_tools(ctx);
    all.insert(all.end(), sub_tools.begin(), sub_tools.end());
  }
  auto mcp_tools = mcp_registered_tools(ctx.mcp_mutex, mcp_state_handle(ctx));
  all.insert(all.end(), mcp_tools.begin(), mcp_tools.end());
  PluginState plugins_snap;
  {
    std::lock_guard<std::mutex> lock(ctx.state_mutex);
    plugins_snap = ctx.plugins;
  }
  auto plugin_tools = plugins_create_tools(plugins_snap);
  std::set<std::string> existing_names;
  for (const auto& t : all) existing_names.insert(t.definition.name);
  for (auto& pt : plugin_tools) {
    if (!existing_names.contains(pt.definition.name)) {
      existing_names.insert(pt.definition.name);
      all.push_back(std::move(pt));
    }
  }
  const bool plan = ctx.plan_mode.load();
  if (ctx.config.excluded_tools.empty() && !plan) return all;

  std::vector<RegisteredTool> filtered;
  std::copy_if(all.begin(), all.end(), std::back_inserter(filtered), [&](const RegisteredTool& t) {
    if (is_excluded_tool(ctx.config, t.definition.name)) return false;
    if (plan && !is_plan_mode_allowed_tool(t.definition.name)) return false;
    return true;
  });
  return filtered;
}

static double latest_cache_hit_rate_from_messages(const std::vector<AgentMessage>& messages) {
  for (auto it = messages.rbegin(); it != messages.rend(); ++it) {
    if (it->role != "assistant") continue;
    const auto& u = it->usage;
    const std::int64_t denom = u.input + u.cache_read;
    if (denom > 0) {
      return 100.0 * static_cast<double>(u.cache_read) / static_cast<double>(denom);
    }
  }
  return -1.0;
}

ContextUsageSnapshot agent_context_usage(AgentContext& ctx) {
  ContextUsageSnapshot out;
  std::lock_guard<std::mutex> lock(ctx.state_mutex);

  const auto sctx = session_build_context(ctx.session);
  const auto stats = session_get_stats(ctx.session);
  const std::int64_t base_tokens = estimate_session_context_tokens(ctx.session);

  const auto branch = session_branch_path(ctx.session);
  std::optional<std::size_t> latest_compaction_idx;
  std::optional<std::size_t> latest_assistant_idx;
  for (std::size_t i = 0; i < branch.size(); ++i) {
    const auto& e = branch[i];
    if (e.type == "compaction") {
      latest_compaction_idx = i;
    } else if (e.type == "message" && e.message && e.message->role == "assistant" &&
               e.message->stop_reason != "aborted" && e.message->stop_reason != "error" &&
               calculate_context_tokens(e.message->usage) > 0) {
      latest_assistant_idx = i;
    }
  }
  const bool missing_post_compaction_usage =
      latest_compaction_idx && (!latest_assistant_idx || *latest_assistant_idx <= *latest_compaction_idx);

  out.context_window = ctx.model.context_window;
  out.session_tokens = stats.tokens;
  out.latest_cache_hit_rate = latest_cache_hit_rate_from_messages(sctx.messages);

  if (ctx.streaming.load() && (ctx.has_streaming_usage || ctx.streaming_output_chars > 0)) {
    const std::int64_t streaming_out_est =
        (ctx.streaming_output_chars > 0) ? std::max<std::int64_t>(1, (ctx.streaming_output_chars + 3) / 4) : 0;
    const std::int64_t usage_tokens = ctx.has_streaming_usage ? calculate_context_tokens(ctx.streaming_usage) : 0;
    if (usage_tokens > 0) {
      const std::int64_t live_output = std::max(ctx.streaming_usage.output, streaming_out_est);
      const std::int64_t extra_out =
          (live_output > ctx.streaming_usage.output) ? (live_output - ctx.streaming_usage.output) : 0;
      const std::int64_t live_total = usage_tokens + extra_out;
      out.tokens = live_total;
      out.context_usage_known = true;

      out.session_tokens.input += ctx.streaming_usage.input;
      out.session_tokens.output += live_output;
      out.session_tokens.cache_read += ctx.streaming_usage.cache_read;
      out.session_tokens.cache_write += ctx.streaming_usage.cache_write;
      out.session_tokens.total_tokens += live_total;
      out.session_tokens.cost += ctx.streaming_usage.cost;

      const std::int64_t denom = ctx.streaming_usage.input + ctx.streaming_usage.cache_read;
      if (denom > 0) {
        out.latest_cache_hit_rate =
            100.0 * static_cast<double>(ctx.streaming_usage.cache_read) / static_cast<double>(denom);
      }
    } else {
      out.tokens = base_tokens + streaming_out_est;
      out.context_usage_known = !missing_post_compaction_usage;
      out.session_tokens.output += streaming_out_est;
      out.session_tokens.total_tokens += streaming_out_est;
    }
  } else {
    out.tokens = base_tokens;
    out.context_usage_known = !missing_post_compaction_usage;
  }

  out.percent = out.context_window > 0
                    ? (100.0 * static_cast<double>(out.tokens) / static_cast<double>(out.context_window))
                    : 0.0;
  return out;
}

ContextBreakdown agent_context_breakdown(AgentContext& ctx) {
  ContextBreakdown b;
  {
    std::lock_guard<std::mutex> lock(ctx.state_mutex);
    b.model_provider = ctx.model.provider;
    b.model_id = ctx.model.id;
    b.context_window = ctx.model.context_window;
    b.auto_compaction = ctx.config.auto_compaction;
    b.reserve_tokens = ctx.config.settings.compaction.reserve_tokens;

    b.system_prompt_tokens = estimate_text_tokens(build_base_system_prompt(ctx));

    for (std::size_t i = 0; i < ctx.ext.context_files.size(); ++i) {
      const std::string& cf = ctx.ext.context_files[i];
      const std::int64_t tok = estimate_text_tokens(cf);
      std::string label = "context_file_" + std::to_string(i + 1);
      if (cf.starts_with("# ")) {
        const std::size_t nl = cf.find('\n');
        const std::size_t len = (nl == std::string::npos) ? (cf.size() - 2) : (nl - 2);
        if (len > 0) label = cf.substr(2, len);
      }
      b.context_files.emplace_back(std::move(label), tok);
      b.context_files_tokens += tok;
    }

    b.total_skills_count = ctx.ext.skills.size();
    b.skills_tokens = estimate_text_tokens(build_skills_prompt_block(ctx, &b.active_skills_count));

    const auto sctx = session_build_context(ctx.session);
    b.total_messages = sctx.messages.size();
    for (const auto& m : sctx.messages) {
      const std::int64_t tok = estimate_message_tokens(m);
      b.messages_tokens += tok;
      if (m.role == "user") {
        ++b.user_messages;
        b.user_tokens += tok;
      } else if (m.role == "assistant") {
        ++b.assistant_messages;
        b.assistant_tokens += tok;
      } else if (m.role == "toolResult") {
        ++b.tool_result_messages;
        b.tool_result_tokens += tok;
      } else {
        ++b.summary_messages;
        b.summary_tokens += tok;
      }
    }
  }

  for (const auto& t : create_builtin_tools(ctx.config.enabled_tools)) {
    if (is_excluded_tool(ctx.config, t.definition.name)) continue;
    const std::int64_t tok = estimate_tool_tokens(t.definition);
    b.builtin_tools.emplace_back(t.definition.name, tok);
    b.tools_tokens += tok;
  }
  for (const auto& t : mcp_registered_tools(ctx.mcp_mutex, mcp_state_handle(ctx))) {
    if (is_excluded_tool(ctx.config, t.definition.name)) continue;
    const std::int64_t tok = estimate_tool_tokens(t.definition);
    b.mcp_tools.emplace_back(t.definition.name, tok);
    b.tools_tokens += tok;
  }
  return b;
}

static std::string shorten_ctx_path(const std::string& p, const std::string& cwd) {
  if (!cwd.empty() && p.size() > cwd.size() + 1 && p.starts_with(cwd) && p[cwd.size()] == '/') {
    return p.substr(cwd.size() + 1);
  }
  const std::string home = home_dir().string();
  if (!home.empty() && p.size() > home.size() && p.starts_with(home) && p[home.size()] == '/') {
    return "~" + p.substr(home.size());
  }
  return p;
}

std::string format_context_breakdown(const ContextBreakdown& b, const std::string& cwd) {
  const std::int64_t total = b.total_tokens();
  const double pct =
      b.context_window > 0 ? (100.0 * static_cast<double>(total) / static_cast<double>(b.context_window)) : 0.0;
  constexpr int BAR_WIDTH = 20;
  const int filled =
      b.context_window > 0 ? std::clamp(static_cast<int>(std::lround((pct / 100.0) * BAR_WIDTH)), 0, BAR_WIDTH) : 0;
  std::string bar = "[";
  for (int i = 0; i < BAR_WIDTH; ++i) bar += (i < filled) ? "█" : "░";
  bar += ']';

  std::ostringstream oss;
  oss << "Context Usage";
  if (!b.model_provider.empty() || !b.model_id.empty()) {
    oss << " · " << b.model_provider << (b.model_provider.empty() ? "" : "/") << b.model_id;
  }
  oss << "\n"
      << bar << " " << std::format("{:.1f}%", pct) << " (" << format_tokens_compact(total) << " / "
      << format_tokens_compact(b.context_window) << " tokens)\n";

  if (b.auto_compaction && b.context_window > 0) {
    const std::int64_t threshold =
        std::max<std::int64_t>(0, static_cast<std::int64_t>(b.context_window) - b.reserve_tokens);
    const std::int64_t until_compact = threshold - total;
    oss << "Auto-compaction: on (reserve: " << format_tokens_compact(b.reserve_tokens) << ", triggers at "
        << format_tokens_compact(threshold);
    if (until_compact >= 0) {
      oss << ", " << format_tokens_compact(until_compact) << " remaining";
    } else {
      oss << ", exceeded by " << format_tokens_compact(-until_compact);
    }
    oss << ")\n";
  } else {
    oss << "Auto-compaction: off\n";
  }

  oss << "\nBreakdown:\n"
      << "  System prompt:   " << format_tokens_compact(b.system_prompt_tokens) << " tokens\n"
      << "  Context files:   " << format_tokens_compact(b.context_files_tokens) << " tokens"
      << " (" << b.context_files.size() << (b.context_files.size() == 1 ? " file" : " files") << ")\n";
  for (const auto& [path, tok] : b.context_files) {
    oss << "    - " << shorten_ctx_path(path, cwd) << " (" << format_tokens_compact(tok) << ")\n";
  }

  oss << "  Skills:          " << format_tokens_compact(b.skills_tokens) << " tokens"
      << " (" << b.active_skills_count << " active / " << b.total_skills_count << " loaded)\n";

  oss << "  Tools:           " << format_tokens_compact(b.tools_tokens) << " tokens"
      << " (" << b.builtin_tools.size() << " built-in, " << b.mcp_tools.size() << " MCP)\n";

  oss << "  Messages:        " << format_tokens_compact(b.messages_tokens) << " tokens"
      << " (" << b.total_messages << (b.total_messages == 1 ? " message" : " messages") << ")\n";
  if (b.user_messages > 0) {
    oss << "    - User:        " << format_tokens_compact(b.user_tokens) << " (" << b.user_messages << ")\n";
  }
  if (b.assistant_messages > 0) {
    oss << "    - Assistant:   " << format_tokens_compact(b.assistant_tokens) << " (" << b.assistant_messages << ")\n";
  }
  if (b.tool_result_messages > 0) {
    oss << "    - Tool result: " << format_tokens_compact(b.tool_result_tokens) << " (" << b.tool_result_messages << ")\n";
  }
  if (b.summary_messages > 0) {
    oss << "    - Summaries:   " << format_tokens_compact(b.summary_tokens) << " (" << b.summary_messages << ")\n";
  }

  if (b.context_window > 0) {
    const std::int64_t free_tok = std::max<std::int64_t>(0, static_cast<std::int64_t>(b.context_window) - total);
    const double free_pct = 100.0 * static_cast<double>(free_tok) / static_cast<double>(b.context_window);
    char free_buf[32];
    std::snprintf(free_buf, sizeof(free_buf), "%.1f%%", free_pct);
    oss << "  Free space:      " << format_tokens_compact(free_tok) << " tokens (" << free_buf << ")";
    if (total > b.context_window) {
      oss << " [over limit by " << format_tokens_compact(total - b.context_window) << "]";
    }
  }
  return oss.str();
}

static AgentMessage make_user_message(const std::string& text, const std::vector<ContentBlock>& images) {
  AgentMessage msg;
  msg.role = "user";
  msg.timestamp = now_ms();
  if (!text.empty()) msg.content.push_back({.type = "text", .text = text});
  for (const auto& img : images) msg.content.push_back(img);
  return msg;
}

static std::vector<AgentMessage> drain_queue(std::deque<QueuedMsg>& q, QueueMode mode) {
  std::vector<AgentMessage> out;
  if (q.empty()) return out;
  if (mode == QueueMode::OneAtATime) {
    out.push_back(make_user_message(q.front().text, q.front().images));
    q.pop_front();
  } else {
    while (!q.empty()) {
      out.push_back(make_user_message(q.front().text, q.front().images));
      q.pop_front();
    }
  }
  return out;
}

void agent_abort(AgentContext& ctx) {
  ctx.cancel_flag.store(true);
  {
    std::lock_guard<std::mutex> lock(ctx.state_mutex);
    if (ctx.model.api == "acp") acp_cancel_current(ctx.acp);
  }
}

void agent_wait_idle(const AgentContext& ctx) {
  while (ctx.streaming.load() || ctx.compacting.load()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
}

namespace {

CompactionCompletionFn make_compaction_completion_fn(AgentContext& ctx) {
  return [&ctx](const CompletionRequest& req) -> AgentMessage {
    if (req.model.api != "acp") return stream_completion(req, {});
    acp_reset_session(ctx.acp);
    AgentMessage resp = stream_acp_completion(ctx.acp, req, {});
    acp_reset_session(ctx.acp);
    return resp;
  };
}

}  // namespace

CompactionResult agent_compact(AgentContext& ctx, const std::string& custom_instructions) {
  ctx.compacting.store(true);
  ctx.cancel_flag.store(false);
  agent_emit_event(ctx, {{"type", "compaction_start"}, {"reason", "manual"}});

  Model m;
  std::string key;
  SessionState sess;
  {
    std::lock_guard<std::mutex> lock(ctx.state_mutex);
    m = ctx.model;
    key = auth_resolve_api_key_mut(ctx.auth, m.provider, models_provider_api_key(ctx.models, m.provider)).value_or("");
    sess = ctx.session;
  }

  auto [next_sess, res] = compact_session(std::move(sess), m, key, custom_instructions, {}, &ctx.cancel_flag,
                                          make_compaction_completion_fn(ctx));
  {
    std::lock_guard<std::mutex> lock(ctx.state_mutex);
    ctx.session = std::move(next_sess);
  }
  ctx.compacting.store(false);

  nlohmann::json ev = {
      {"type", "compaction_end"}, {"reason", "manual"}, {"aborted", ctx.cancel_flag.load()}, {"willRetry", false}};
  if (res.success) {
    ev["result"] = {{"summary", res.summary},
                    {"firstKeptEntryId", res.first_kept_entry_id},
                    {"tokensBefore", res.tokens_before},
                    {"estimatedTokensAfter", res.estimated_tokens_after},
                    {"details", {{"readFiles", res.read_files}, {"modifiedFiles", res.modified_files}}}};
  } else {
    ev["errorMessage"] = res.error;
  }
  agent_emit_event(ctx, ev);
  return res;
}

std::optional<std::string> agent_check_budget(AgentContext& ctx, int turn_index) {
  if (ctx.config.max_turns && turn_index >= *ctx.config.max_turns) {
    return std::format("Stopped: reached max turns limit ({}).", *ctx.config.max_turns);
  }
  if (ctx.config.max_cost) {
    const auto usage = agent_context_usage(ctx);
    if (usage.session_tokens.cost >= *ctx.config.max_cost) {
      return std::format("Stopped: reached max cost budget (${:.4f} / ${:.4f}).", usage.session_tokens.cost,
                         *ctx.config.max_cost);
    }
  }
  return std::nullopt;
}

void agent_prompt(AgentContext& ctx, const std::string& raw_text, const std::vector<ContentBlock>& images) {
  if (ctx.streaming.exchange(true)) return;
  ctx.cancel_flag.store(false);
  ctx.last_activity_ms.store(now_ms());

  std::string text = ext_try_expand_input(ctx.ext, raw_text).value_or(raw_text);
  if (auto h = run_agent_hooks(ctx, "UserPromptSubmit",
                               {{"event", "UserPromptSubmit"},
                                {"sessionId", ctx.session.header.id},
                                {"cwd", ctx.config.cwd},
                                {"prompt", text}});
      !h.additional_context.empty()) {
    text += "\n\n<hook-context>\n" + h.additional_context + "\n</hook-context>";
  }
  agent_begin_checkpoint(ctx, text);
  const AgentMessage initial_user = make_user_message(text, images);
  {
    std::lock_guard<std::mutex> lock(ctx.state_mutex);
    ctx.session = session_append_message(std::move(ctx.session), initial_user);
  }

  agent_emit_event(ctx, {{"type", "agent_start"}});
  agent_emit_event(ctx, {{"type", "message_start"}, {"message", agent_message_to_json(initial_user)}});
  agent_emit_event(ctx, {{"type", "message_end"}, {"message", agent_message_to_json(initial_user)}});

  std::vector<AgentMessage> run_messages;
  bool aborted = false;
  int turn_index = 0;

  while (!ctx.cancel_flag.load()) {
    if (const auto limit_msg = agent_check_budget(ctx, turn_index)) {
      aborted = true;
      AgentMessage stop_msg;
      stop_msg.role = "assistant";
      stop_msg.api = ctx.model.api;
      stop_msg.provider = ctx.model.provider;
      stop_msg.model = ctx.model.id;
      stop_msg.timestamp = now_ms();
      stop_msg.stop_reason = "error";
      stop_msg.error_message = *limit_msg;
      stop_msg.content.push_back({.type = "text", .text = *limit_msg});
      {
        std::lock_guard<std::mutex> lock(ctx.state_mutex);
        ctx.session = session_append_message(std::move(ctx.session), stop_msg);
      }
      run_messages.push_back(stop_msg);
      agent_emit_event(ctx, {{"type", "message_start"}, {"message", agent_message_to_json(stop_msg)}});
      agent_emit_event(ctx, {{"type", "message_end"}, {"message", agent_message_to_json(stop_msg)}});
      break;
    }
    Model cur_model;
    ThinkingLevel cur_thinking;
    SessionContext sctx;
    std::string api_key;
    {
      std::lock_guard<std::mutex> lock(ctx.state_mutex);
      cur_model = ctx.model;
      cur_thinking = ctx.thinking_level;
      if (cur_model.api == "pi-virtual") {
        const std::string req_kind = (turn_index == 0) ? "user" : "continuation";
        if (const auto route = models_resolve_virtual_route(ctx.models, cur_model.provider, cur_model.id, req_kind)) {
          if (const auto phys = models_get(ctx.models, route->provider, route->model_id)) {
            cur_model = *phys;
            if (route->thinking) cur_thinking = clamp_thinking_level(cur_model, *route->thinking);
            ctx.session = session_append_custom(std::move(ctx.session), "pi.virtual-model-state",
                                                {
                                                    {"virtualModel", ctx.model.provider + "/" + ctx.model.id},
                                                    {"requestKind", req_kind},
                                                    {"resolvedProvider", cur_model.provider},
                                                    {"resolvedModel", cur_model.id},
                                                    {"thinkingLevel", thinking_to_string(cur_thinking)},
                                                });
          }
        }
      }
      sctx = session_build_context(ctx.session);
      api_key = auth_resolve_api_key_mut(ctx.auth, cur_model.provider,
                                         models_provider_api_key(ctx.models, cur_model.provider))
                    .value_or("");
    }
    ++turn_index;

    std::int64_t current_context_tokens = 0;
    {
      std::lock_guard<std::mutex> lock(ctx.state_mutex);
      current_context_tokens = estimate_session_context_tokens(ctx.session);
    }
    if (ctx.config.auto_compaction && (cur_model.api != "acp" || !ctx.acp.active_turn) &&
        should_compact(current_context_tokens, cur_model.context_window)) {
      agent_emit_event(ctx, {{"type", "compaction_start"}, {"reason", "threshold"}});
      SessionState sess_copy;
      {
        std::lock_guard<std::mutex> lock(ctx.state_mutex);
        sess_copy = ctx.session;
      }
      auto [next_sess, cres] = compact_session(std::move(sess_copy), cur_model, api_key, "", {}, &ctx.cancel_flag,
                                               make_compaction_completion_fn(ctx));
      {
        std::lock_guard<std::mutex> lock(ctx.state_mutex);
        ctx.session = std::move(next_sess);
        sctx = session_build_context(ctx.session);
      }
      nlohmann::json cev = {{"type", "compaction_end"},
                            {"reason", "threshold"},
                            {"aborted", ctx.cancel_flag.load()},
                            {"willRetry", false}};
      if (cres.success)
        cev["result"] = {{"summary", cres.summary},
                         {"firstKeptEntryId", cres.first_kept_entry_id},
                         {"tokensBefore", cres.tokens_before},
                         {"estimatedTokensAfter", cres.estimated_tokens_after}};
      else if (!cres.error.empty()) cev["errorMessage"] = cres.error;
      agent_emit_event(ctx, cev);
    }

    agent_emit_event(ctx, {{"type", "turn_start"}});

    AgentMessage placeholder;
    placeholder.role = "assistant";
    placeholder.api = cur_model.api;
    placeholder.provider = cur_model.provider;
    placeholder.model = cur_model.id;
    placeholder.timestamp = now_ms();

    StreamCallbacks cb;
    cb.on_start = [&]() {
      agent_emit_event(ctx, {{"type", "message_start"}, {"message", agent_message_to_json(placeholder)}});
    };
    cb.on_text_start = [&](int idx) {
      agent_emit_event(ctx, {{"type", "message_update"},
                             {"assistantMessageEvent", {{"type", "text_start"}, {"contentIndex", idx}}}});
    };
    cb.on_text_delta = [&](int idx, const std::string& d) {
      {
        std::lock_guard<std::mutex> lock(ctx.state_mutex);
        ctx.streaming_output_chars += static_cast<std::int64_t>(d.size());
      }
      agent_emit_event(ctx, {{"type", "message_update"},
                             {"assistantMessageEvent", {{"type", "text_delta"}, {"contentIndex", idx}, {"delta", d}}}});
    };
    cb.on_text_end = [&](int idx, const std::string& c) {
      agent_emit_event(ctx, {{"type", "message_update"},
                             {"assistantMessageEvent", {{"type", "text_end"}, {"contentIndex", idx}, {"content", c}}}});
    };
    cb.on_thinking_start = [&](int idx) {
      agent_emit_event(ctx, {{"type", "message_update"},
                             {"assistantMessageEvent", {{"type", "thinking_start"}, {"contentIndex", idx}}}});
    };
    cb.on_thinking_delta = [&](int idx, const std::string& d) {
      {
        std::lock_guard<std::mutex> lock(ctx.state_mutex);
        ctx.streaming_output_chars += static_cast<std::int64_t>(d.size());
      }
      agent_emit_event(ctx,
                       {{"type", "message_update"},
                        {"assistantMessageEvent", {{"type", "thinking_delta"}, {"contentIndex", idx}, {"delta", d}}}});
    };
    cb.on_thinking_end = [&](int idx, const std::string& c) {
      agent_emit_event(ctx,
                       {{"type", "message_update"},
                        {"assistantMessageEvent", {{"type", "thinking_end"}, {"contentIndex", idx}, {"content", c}}}});
    };
    cb.on_toolcall_start = [&](int idx, const std::string& id, const std::string& name) {
      {
        std::lock_guard<std::mutex> lock(ctx.state_mutex);
        ctx.streaming_output_chars += static_cast<std::int64_t>(name.size());
      }
      agent_emit_event(ctx, {{"type", "message_update"},
                             {"assistantMessageEvent",
                              {{"type", "toolcall_start"}, {"contentIndex", idx}, {"id", id}, {"toolName", name}}}});
    };
    cb.on_toolcall_delta = [&](int idx, const std::string& d) {
      {
        std::lock_guard<std::mutex> lock(ctx.state_mutex);
        ctx.streaming_output_chars += static_cast<std::int64_t>(d.size());
      }
      agent_emit_event(ctx,
                       {{"type", "message_update"},
                        {"assistantMessageEvent", {{"type", "toolcall_delta"}, {"contentIndex", idx}, {"delta", d}}}});
    };
    cb.on_toolcall_end = [&](int idx, const ContentBlock& tc) {
      agent_emit_event(ctx,
                       {{"type", "message_update"},
                        {"assistantMessageEvent",
                         {{"type", "toolcall_end"}, {"contentIndex", idx}, {"toolCall", content_block_to_json(tc)}}}});
    };
    cb.on_usage = [&](const Usage& u) {
      Usage computed = u;
      if (computed.total_tokens == 0) {
        computed.total_tokens = usage_sum_tokens(computed);
      }
      computed.cost = (static_cast<double>(computed.input) * cur_model.cost.input +
                       static_cast<double>(computed.output) * cur_model.cost.output +
                       static_cast<double>(computed.cache_read) * cur_model.cost.cache_read +
                       static_cast<double>(computed.cache_write) * cur_model.cost.cache_write) /
                      1000000.0;
      {
        std::lock_guard<std::mutex> lock(ctx.state_mutex);
        ctx.has_streaming_usage = true;
        ctx.streaming_usage = computed;
      }
      agent_emit_event(ctx,
                       {{"type", "message_update"},
                        {"assistantMessageEvent", {{"type", "usage_update"}, {"usage", usage_to_json(computed)}}}});
    };
    cb.on_tool_exec_start = [&](const std::string& id, const std::string& name, const nlohmann::json& args) {
      agent_emit_event(ctx, {{"type", "tool_execution_start"}, {"toolCallId", id}, {"toolName", name}, {"args", args}});
    };
    cb.on_tool_exec_update = [&](const std::string& id, const std::string& name, const nlohmann::json& args,
                                 const std::string& delta) {
      agent_emit_event(
          ctx, {{"type", "tool_execution_update"},
                {"toolCallId", id},
                {"toolName", name},
                {"args", args},
                {"partialResult", {{"content", nlohmann::json::array({{{"type", "text"}, {"text", delta}}})}}}});
    };
    cb.on_tool_exec_end = [&](const std::string& id, const std::string& name, const nlohmann::json& args,
                              const nlohmann::json& result, bool is_error) {
      agent_emit_event(ctx, {{"type", "tool_execution_end"},
                             {"toolCallId", id},
                             {"toolName", name},
                             {"args", args},
                             {"result", result},
                             {"isError", is_error},
                             {"durationMs", 0}});
    };

    AgentMessage assistant_msg;
    const auto tools_list = agent_active_tools(ctx);

    if (cur_model.api == "acp") {
      {
        std::lock_guard<std::mutex> lock(ctx.state_mutex);
        ctx.has_streaming_usage = false;
        ctx.streaming_usage = Usage{};
        ctx.streaming_output_chars = 0;
      }
      CompletionRequest req;
      req.model = cur_model;
      req.system_prompt = agent_build_system_prompt(ctx);
      req.messages = std::move(sctx.messages);
      for (const auto& t : tools_list) req.tools.push_back(t.definition);
      req.thinking_level = cur_thinking;
      req.session_id = ctx.session.header.id;
      req.transport = ctx.config.settings.transport;
      req.timeout_ms = ctx.config.settings.retry.provider_timeout_ms;
      req.cancel_flag = &ctx.cancel_flag;

      assistant_msg = stream_acp_completion(ctx.acp, req, cb);
      if (assistant_msg.stop_reason != "error" && assistant_msg.stop_reason != "aborted" &&
          assistant_msg.stop_reason != "toolUse" && assistant_msg.usage.input == 0 &&
          assistant_msg.usage.cache_read == 0 && assistant_msg.usage.total_tokens == 0) {
        assistant_msg.usage.input = current_context_tokens;
        assistant_msg.usage.total_tokens = assistant_msg.usage.input + assistant_msg.usage.output;
      }
    } else if (api_key.empty()) {
      assistant_msg.role = "assistant";
      assistant_msg.provider = cur_model.provider;
      assistant_msg.model = cur_model.id;
      assistant_msg.stop_reason = "error";
      assistant_msg.error_message = "Missing API key for provider '" + cur_model.provider + "'. Run /login " +
                                    cur_model.provider + " or set the environment variable.";
      agent_emit_event(ctx, {{"type", "message_start"}, {"message", agent_message_to_json(placeholder)}});
    } else {
      CompletionRequest req;
      req.model = cur_model;
      req.api_key = api_key;
      req.system_prompt = agent_build_system_prompt(ctx);
      req.messages = std::move(sctx.messages);
      for (const auto& t : tools_list) req.tools.push_back(t.definition);
      req.thinking_level = cur_thinking;
      req.session_id = ctx.session.header.id;
      req.transport = ctx.config.settings.transport;
      req.timeout_ms = ctx.config.settings.retry.provider_timeout_ms;
      req.provider_max_retries = ctx.config.settings.retry.provider_max_retries;
      req.provider_max_retry_delay_ms = ctx.config.settings.retry.provider_max_delay_ms;
      req.cancel_flag = &ctx.cancel_flag;

      const int max_attempts = ctx.config.auto_retry ? std::max(0, ctx.config.max_retries) : 0;
      for (int attempt = 0; attempt <= max_attempts; ++attempt) {
        {
          std::lock_guard<std::mutex> lock(ctx.state_mutex);
          ctx.has_streaming_usage = false;
          ctx.streaming_usage = Usage{};
          ctx.streaming_output_chars = 0;
        }
        assistant_msg = stream_completion(req, cb);
        if (assistant_msg.stop_reason != "error" || ctx.cancel_flag.load() || !ctx.config.auto_retry ||
            attempt == std::numeric_limits<int>::max() || attempt >= max_attempts)
          break;
        const int base_ms = std::max(100, ctx.config.settings.retry.base_delay_ms);
        const int max_ms = std::max(base_ms, ctx.config.settings.retry.max_agent_delay_ms);
        const auto delay_ms = static_cast<int>(
            std::min<std::int64_t>(max_ms, static_cast<std::int64_t>(base_ms) << std::min(attempt, 10)));
        agent_emit_event(ctx, {{"type", "auto_retry_start"},
                               {"attempt", attempt + 1},
                               {"maxAttempts", max_attempts},
                               {"delayMs", delay_ms},
                               {"errorMessage", assistant_msg.error_message.value_or("Error")}});
        for (int elapsed = 0; elapsed < delay_ms && !ctx.cancel_flag.load(); elapsed += 50) {
          std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        agent_emit_event(ctx, {{"type", "auto_retry_end"}, {"success", false}, {"attempt", attempt + 1}});
      }
    }

    {
      std::lock_guard<std::mutex> lock(ctx.state_mutex);
      ctx.session = session_append_message(std::move(ctx.session), assistant_msg);
      ctx.has_streaming_usage = false;
      ctx.streaming_usage = Usage{};
      ctx.streaming_output_chars = 0;
    }
    run_messages.push_back(assistant_msg);
    agent_emit_event(ctx, {{"type", "message_end"}, {"message", agent_message_to_json(assistant_msg)}});

    if (ctx.cancel_flag.load() || assistant_msg.stop_reason == "aborted") {
      aborted = true;
      agent_emit_event(ctx, {{"type", "turn_end"},
                             {"message", agent_message_to_json(assistant_msg)},
                             {"toolResults", nlohmann::json::array()}});
      break;
    }

    std::vector<ContentBlock> tool_calls;
    std::copy_if(assistant_msg.content.begin(), assistant_msg.content.end(), std::back_inserter(tool_calls),
                 [](const ContentBlock& b) { return b.type == "toolCall"; });

    nlohmann::json turn_tool_results = nlohmann::json::array();
    bool steered_mid_tools = false;

    for (const auto& tc : tool_calls) {
      if (ctx.cancel_flag.load()) {
        aborted = true;
        break;
      }
      agent_emit_event(
          ctx,
          {{"type", "tool_execution_start"}, {"toolCallId", tc.id}, {"toolName", tc.name}, {"args", tc.arguments}});

      const auto t0 = std::chrono::steady_clock::now();
      ToolResult tr;
      auto it = std::find_if(tools_list.begin(), tools_list.end(),
                             [&](const RegisteredTool& rt) { return rt.definition.name == tc.name; });
      const auto pre_hook = run_agent_hooks(ctx, "PreToolUse",
                                            {{"event", "PreToolUse"},
                                             {"sessionId", ctx.session.header.id},
                                             {"cwd", ctx.config.cwd},
                                             {"toolName", tc.name},
                                             {"toolInput", tc.arguments}});
      if (pre_hook.blocked) {
        tr = {.content = {{.type = "text", .text = pre_hook.reason}}, .is_error = true};
      } else if (it != tools_list.end()) {
        if ((tc.name == "edit" || tc.name == "write") && tc.arguments.is_object()) {
          agent_record_file_snapshot(ctx, tc.arguments.value("path", ""));
        }
        ToolContext tctx;
        tctx.cwd = ctx.config.cwd;
        tctx.session_id = ctx.session.header.id;
        tctx.session_file = ctx.session.session_file.string();
        tctx.provider = cur_model.provider;
        tctx.model_id = cur_model.id;
        tctx.thinking_level = thinking_to_string(cur_thinking);
        tctx.cancel_flag = &ctx.cancel_flag;
        {
          std::lock_guard<std::mutex> lock(ctx.state_mutex);
          tctx.on_ask_question = ctx.on_ask_question;
        }
        tctx.on_stream_output = [&](const std::string& delta) {
          agent_emit_event(
              ctx, {{"type", "tool_execution_update"},
                    {"toolCallId", tc.id},
                    {"toolName", tc.name},
                    {"args", tc.arguments},
                    {"partialResult", {{"content", nlohmann::json::array({{{"type", "text"}, {"text", delta}}})}}}});
        };
        tr = it->execute(tc.arguments, tctx);
      } else {
        tr = {.content = {{.type = "text", .text = "Unknown tool: " + tc.name}}, .is_error = true};
      }
      if (!pre_hook.blocked) {
        const auto post_hook = run_agent_hooks(ctx, "PostToolUse",
                                                 {{"event", "PostToolUse"},
                                                  {"sessionId", ctx.session.header.id},
                                                  {"cwd", ctx.config.cwd},
                                                  {"toolName", tc.name},
                                                  {"toolInput", tc.arguments},
                                                  {"toolResult", tool_result_to_json(tr)}});
        if (!post_hook.additional_context.empty()) {
          tr.content.push_back({.type = "text", .text = post_hook.additional_context});
        }
      }
      const auto dur_ms =
          std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();

      agent_emit_event(ctx, {{"type", "tool_execution_end"},
                             {"toolCallId", tc.id},
                             {"toolName", tc.name},
                             {"result", tool_result_to_json(tr)},
                             {"isError", tr.is_error},
                             {"durationMs", dur_ms}});

      AgentMessage tr_msg;
      tr_msg.role = "toolResult";
      tr_msg.tool_call_id = tc.id;
      tr_msg.tool_name = tc.name;
      tr_msg.content = tr.content;
      tr_msg.is_error = tr.is_error;
      tr_msg.details = tr.details;
      tr_msg.timestamp = now_ms();

      std::vector<AgentMessage> steered;
      {
        std::lock_guard<std::mutex> lock(ctx.state_mutex);
        ctx.session = session_append_message(std::move(ctx.session), tr_msg);
        steered = drain_queue(ctx.steering_queue, ctx.steering_mode);
      }
      run_messages.push_back(tr_msg);
      turn_tool_results.push_back(agent_message_to_json(tr_msg));

      if (!steered.empty()) {
        emit_queue_update(ctx);
        for (const auto& sm : steered) {
          {
            std::lock_guard<std::mutex> lock(ctx.state_mutex);
            ctx.session = session_append_message(std::move(ctx.session), sm);
          }
          run_messages.push_back(sm);
          agent_emit_event(ctx, {{"type", "message_start"}, {"message", agent_message_to_json(sm)}});
          agent_emit_event(ctx, {{"type", "message_end"}, {"message", agent_message_to_json(sm)}});
        }
        steered_mid_tools = true;
        break;
      }
    }

    agent_emit_event(
        ctx,
        {{"type", "turn_end"}, {"message", agent_message_to_json(assistant_msg)}, {"toolResults", turn_tool_results}});
    if (aborted) break;
    if (steered_mid_tools || !tool_calls.empty()) continue;

    std::vector<AgentMessage> next_msgs;
    {
      std::lock_guard<std::mutex> lock(ctx.state_mutex);
      next_msgs = drain_queue(ctx.steering_queue, ctx.steering_mode);
      if (next_msgs.empty()) next_msgs = drain_queue(ctx.follow_up_queue, ctx.follow_up_mode);
    }
    if (!next_msgs.empty()) {
      emit_queue_update(ctx);
      for (const auto& nm : next_msgs) {
        {
          std::lock_guard<std::mutex> lock(ctx.state_mutex);
          ctx.session = session_append_message(std::move(ctx.session), nm);
        }
        run_messages.push_back(nm);
        agent_emit_event(ctx, {{"type", "message_start"}, {"message", agent_message_to_json(nm)}});
        agent_emit_event(ctx, {{"type", "message_end"}, {"message", agent_message_to_json(nm)}});
      }
      continue;
    }
    break;
  }

  run_agent_hooks(ctx, "Stop",
                  {{"event", "Stop"}, {"sessionId", ctx.session.header.id}, {"cwd", ctx.config.cwd}});
  nlohmann::json msgs_json = nlohmann::json::array();
  for (const auto& m : run_messages) msgs_json.push_back(agent_message_to_json(m));
  agent_emit_event(ctx, {{"type", "agent_end"}, {"messages", msgs_json}, {"willRetry", false}});
  agent_emit_event(ctx, {{"type", "agent_settled"}, {"aborted", aborted}});
  ctx.streaming.store(false);
}
