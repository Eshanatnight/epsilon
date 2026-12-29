#include "core/commands.hpp"
#include "core/json_util.hpp"

#include <algorithm>
#include <format>

namespace {

std::string current_preferred_effort(const AgentContext& ctx) {
  if (const auto grp = models_group_for_model(ctx.models.models, ctx.model); grp && !grp->variants.empty()) {
    return grp->current_effort;
  }
  if (ctx.thinking_level != ThinkingLevel::Off) {
    return std::string(thinking_to_string(ctx.thinking_level));
  }
  return "";
}

std::string join_effort_names(const std::vector<EffortOption>& opts) {
  std::string out;
  for (std::size_t i = 0; i < opts.size(); ++i) {
    if (i > 0) out += ", ";
    out += opts[i].value;
  }
  return out;
}

} // namespace

std::string preferred_effort_for_model(const AgentContext& ctx, const Model& target_default) {
  if (const auto saved = agent_saved_thinking_level(ctx, target_default)) {
    return std::string(thinking_to_string(*saved));
  }
  return current_preferred_effort(ctx);
}

std::optional<Model> resolve_model_selection(const AgentContext& ctx, const std::string& raw_arg,
                                             std::string* display_id_out, bool* matched_variant_group_out,
                                             std::optional<ThinkingLevel>* fallback_thinking_out) {
  std::string pattern = raw_arg;
  std::optional<std::string> suffix_effort;
  if (const auto colon = pattern.rfind(':'); colon != std::string::npos) {
    if (auto norm = normalize_effort_name(pattern.substr(colon + 1))) {
      suffix_effort = *norm;
      pattern = pattern.substr(0, colon);
    }
  }
  std::string prov_filter;
  std::string id_filter = pattern;
  if (const auto slash = pattern.find('/'); slash != std::string::npos) {
    prov_filter = pattern.substr(0, slash);
    id_filter = pattern.substr(slash + 1);
  }
  const std::string prov_lc = to_lower_str(prov_filter);
  const std::string id_lc = to_lower_str(id_filter);

  auto set_out = [&](std::string disp, bool grouped, std::optional<ThinkingLevel> fb) {
    if (display_id_out) *display_id_out = std::move(disp);
    if (matched_variant_group_out) *matched_variant_group_out = grouped;
    if (fallback_thinking_out) *fallback_thinking_out = fb;
  };

  for (const auto& m : ctx.models.models) {
    if (!prov_lc.empty() && to_lower_str(m.provider) != prov_lc) continue;
    if (to_lower_str(m.id) == id_lc) {
      Model out = m;
      std::string disp = m.id;
      bool grouped = false;
      if (const auto g = models_group_for_model(ctx.models.models, m); g && !g->variants.empty()) {
        disp = g->base_id;
        grouped = true;
        if (suffix_effort) out = models_resolve_group_effort(*g, *suffix_effort);
      }
      const auto fb = suffix_effort ? parse_thinking_level(*suffix_effort) : std::nullopt;
      set_out(std::move(disp), grouped, fb);
      return out;
    }
  }

  for (const auto& g : models_group(ctx.models.models, ctx.model)) {
    if (!prov_lc.empty() && to_lower_str(g.provider) != prov_lc) continue;
    if (to_lower_str(g.base_id) == id_lc) {
      const std::string pref = suffix_effort.value_or(preferred_effort_for_model(ctx, g.default_model));
      const auto fb = suffix_effort ? parse_thinking_level(*suffix_effort) : std::nullopt;
      set_out(g.base_id, !g.variants.empty(), fb);
      return models_resolve_group_effort(g, pref);
    }
  }

  if (auto m = models_resolve_pattern(ctx.models, raw_arg)) {
    Model out = m->model;
    std::string disp = m->model.id;
    bool grouped = false;
    if (const auto g = models_group_for_model(ctx.models.models, m->model); g && !g->variants.empty()) {
      disp = g->base_id;
      grouped = true;
      if (m->thinking) out = models_resolve_group_effort(*g, thinking_to_string(*m->thinking));
    }
    set_out(std::move(disp), grouped, m->thinking);
    return out;
  }
  return std::nullopt;
}

std::vector<EffortOption> list_effort_options(const AgentContext& ctx, std::string* current_out) {
  std::vector<EffortOption> opts;
  if (const auto grp = models_group_for_model(ctx.models.models, ctx.model); grp && !grp->variants.empty()) {
    for (const auto& v : grp->variants) {
      const bool cur = (v.model.provider == ctx.model.provider && v.model.id == ctx.model.id);
      opts.push_back(EffortOption{.value = v.effort, .label = v.effort, .is_current = cur});
      if (cur && current_out) *current_out = v.effort;
    }
    return opts;
  }
  if (ctx.config.use_acp && ctx.model.api == "acp" && !ctx.acp.available_efforts.empty()) {
    for (const auto& e : ctx.acp.available_efforts) {
      const bool cur = (e.id == ctx.acp.current_effort);
      opts.push_back(EffortOption{.value = e.id, .label = e.name.empty() ? e.id : e.name, .is_current = cur});
      if (cur && current_out) *current_out = e.id;
    }
    return opts;
  }
  for (auto l : available_thinking_levels(ctx.model)) {
    const std::string s(thinking_to_string(l));
    const bool cur = (l == ctx.thinking_level);
    opts.push_back(EffortOption{.value = s, .label = s, .is_current = cur});
    if (cur && current_out) *current_out = s;
  }
  return opts;
}

CommandResult apply_effort_command(AgentContext& ctx, const std::string& raw_arg) {
  if (const auto grp = models_group_for_model(ctx.models.models, ctx.model); grp && !grp->variants.empty()) {
    const auto target = models_find_effort_variant(*grp, raw_arg);
    if (!target) {
      const auto opts = list_effort_options(ctx);
      return {false, std::format("Invalid effort \"{}\" for {}. Available: {}", raw_arg, grp->base_id,
                                 join_effort_names(opts))};
    }
    if (ctx.streaming.load() && target->api == "acp") {
      return {false, "Cannot change ACP effort while a response is streaming."};
    }
    if (!agent_set_model(ctx, *target)) {
      return {false, "Failed to set effort: " + (ctx.acp.last_error.empty() ? "Failed to set effort" : ctx.acp.last_error)};
    }
    const auto norm = normalize_effort_name(raw_arg).value_or(raw_arg);
    if (const auto lvl = parse_thinking_level(norm)) {
      agent_save_model_thinking_level(ctx, *target, *lvl);
    }
    return {true, std::format("Effort set to {} ({})", norm, grp->base_id)};
  }

  if (ctx.config.use_acp && ctx.model.api == "acp" && !ctx.acp.available_efforts.empty()) {
    const auto norm = normalize_effort_name(raw_arg).value_or(to_lower_str(raw_arg));
    const auto it = std::ranges::find_if(ctx.acp.available_efforts, [&](const AcpModelInfo& opt) {
      return to_lower_str(opt.id) == norm || normalize_effort_name(opt.id).value_or("") == norm;
    });
    if (it == ctx.acp.available_efforts.end()) {
      const auto opts = list_effort_options(ctx);
      return {false, std::format("Invalid effort \"{}\" for {}. Available: {}", raw_arg, ctx.model.id,
                                 join_effort_names(opts))};
    }
    if (ctx.streaming.load()) {
      return {false, "Cannot change ACP effort while a response is streaming."};
    }
    if (!acp_set_effort(ctx.acp, it->id)) {
      return {false, "Failed to set effort: " + (ctx.acp.last_error.empty() ? "Failed to set effort" : ctx.acp.last_error)};
    }
    if (const auto lvl = parse_thinking_level(normalize_effort_name(it->id).value_or(it->id))) {
      agent_save_model_thinking_level(ctx, ctx.model, *lvl);
    }
    return {true, std::format("Effort set to {} ({})", it->name.empty() ? it->id : it->name, ctx.model.id)};
  }

  if (const auto norm = normalize_effort_name(raw_arg)) {
    if (const auto lvl = parse_thinking_level(*norm)) {
      agent_set_thinking_level(ctx, *lvl);
      return {true, std::format("Effort set to {} ({})", thinking_to_string(ctx.thinking_level), ctx.model.id)};
    }
  }
  return {false, "Invalid effort: " + raw_arg};
}
