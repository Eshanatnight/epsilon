#pragma once

#include "core/agent.hpp"
#include "core/trust.hpp"
#include "core/types.hpp"
#include "tui/render.hpp"

#include <ftxui/component/component.hpp>
#include <ftxui/component/event.hpp>

#include <string>
#include <vector>

struct TuiOptions {
  TuiMode mode = TuiMode::Fullscreen;
  std::string initial_prompt;
  std::vector<ContentBlock> initial_images;
  bool open_resume_picker = false;
};

int run_interactive_tui(AgentContext& agent, const TuiOptions& opts);
std::vector<TranscriptItem> build_transcript_from_session(const SessionState& session, const std::string& cwd);
bool run_project_trust_prompt(const std::string& cwd, ProjectTrustStore& store, TuiMode mode = TuiMode::Fullscreen);
std::string ftxui_event_to_key_spec(const ftxui::Event& ev);
bool dispatch_input_event(const ftxui::Component& input, const ftxui::Event& ev, const KeybindingMap& kb);
