#pragma once

#include "core/agent.hpp"

#include <optional>
#include <string>
#include <vector>

struct EffortOption {
  std::string value;
  std::string label;
  bool is_current = false;
};

struct CommandResult {
  bool ok = true;
  std::string message;
};

std::string preferred_effort_for_model(const AgentContext& ctx, const Model& target_default);
std::optional<Model> resolve_model_selection(const AgentContext& ctx, const std::string& raw_arg,
                                             std::string* display_id_out = nullptr,
                                             bool* matched_variant_group_out = nullptr,
                                             std::optional<ThinkingLevel>* fallback_thinking_out = nullptr);

std::vector<EffortOption> list_effort_options(const AgentContext& ctx, std::string* current_out = nullptr);
CommandResult apply_effort_command(AgentContext& ctx, const std::string& raw_arg);
