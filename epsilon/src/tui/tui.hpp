#pragma once

#include "core/agent.hpp"
#include "core/types.hpp"

#include <string>
#include <vector>

struct TuiOptions {
  TuiMode mode = TuiMode::Fullscreen;
  std::string initial_prompt;
  std::vector<ContentBlock> initial_images;
};

int run_interactive_tui(AgentContext& agent, const TuiOptions& opts);
