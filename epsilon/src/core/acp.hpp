#pragma once

#include "core/providers.hpp"
#include "core/types.hpp"

#include <atomic>
#include <mutex>
#include <string>
#include <vector>

struct AcpConfig {
  std::string command = "agy";
  std::vector<std::string> args = {"acp", "--stdio"};
  std::string cwd;
  bool auto_approve_permissions = true;
};

struct AcpState {
  AcpConfig config;
  int pid = -1;
  int write_fd = -1;
  int read_fd = -1;
  int next_id = 1;
  std::string read_buf;
  std::string session_id;
  std::string last_error;
  std::mutex io_mutex;
};

bool acp_is_running(const AcpState& st);
bool acp_start(AcpState& st);
void acp_stop(AcpState& st);
bool acp_ensure_session(AcpState& st, const std::string& cwd);
void acp_cancel_current(AcpState& st);
AgentMessage acp_prompt(
    AcpState& st,
    const std::string& text,
    const std::vector<ContentBlock>& images,
    const StreamCallbacks& cb,
    std::atomic<bool>* cancel_flag = nullptr);
