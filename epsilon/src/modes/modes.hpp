#pragma once

#include "core/agent.hpp"

#include <string>
#include <vector>

int run_print_mode(AgentContext& agent, const std::string& initial_prompt,
                   const std::vector<ContentBlock>& initial_images);

int run_json_mode(AgentContext& agent, const std::string& initial_prompt,
                  const std::vector<ContentBlock>& initial_images);

int run_rpc_mode(AgentContext& agent);
