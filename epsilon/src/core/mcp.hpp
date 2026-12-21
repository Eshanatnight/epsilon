#pragma once

#include "core/tools.hpp"

#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <utility>
#include "mcp_client.h"

#include <string>
#include <vector>

struct McpServerConfig {
  std::string name;
  std::string type = "stdio";
  std::string command;
  std::vector<std::string> args;
  std::map<std::string, std::string> env;
  std::string cwd;
  std::string url;
  std::map<std::string, std::string> headers;
  bool enabled = true;
  std::string exposure = "direct";
  int timeout_seconds = 60;
  std::string description;
};

struct McpToolInfo {
  std::string server_name;
  std::string tool_name;
  std::string registered_name;
  std::string description;
  nlohmann::json input_schema;
};

struct McpServerState {
  McpServerConfig config;
  bool connected = false;
  std::string last_error;
  std::vector<McpToolInfo> tools;
  std::shared_ptr<mcp::client> client;
  std::string http_session_id;
  int http_next_id = 1;
};

struct McpOAuthToken {
  std::string access_token;
  std::string refresh_token;
  std::int64_t expires_at = 0;
  std::string token_endpoint;
  std::string client_id;
};

struct McpState {
  std::filesystem::path agent_dir;
  std::string cwd;
  std::map<std::string, McpServerState> servers;
  std::map<std::string, std::string> auth_tokens;
  std::map<std::string, McpOAuthToken> oauth_tokens;
  std::set<std::string> activated_deferred_tools;
};

McpState mcp_load(const std::filesystem::path& agent_dir, const std::string& cwd, bool trust_project = true);
void mcp_save_user_config(const McpState& state);
McpState mcp_connect_all(McpState state);
McpState mcp_connect_server(McpState state, const std::string& name);
McpState mcp_disconnect_server(McpState state, const std::string& name);
McpState mcp_disconnect_all(McpState state);

McpState mcp_set_enabled(McpState state, const std::string& name, bool enabled);
McpState mcp_set_exposure(McpState state, const std::string& name, const std::string& exposure);
McpState mcp_add_server(McpState state, const McpServerConfig& cfg);
std::pair<McpState, bool> mcp_remove_server(McpState state, const std::string& name);
McpState mcp_set_bearer_token(McpState state, const std::string& server_name, const std::string& token);
McpState mcp_set_oauth_token(McpState state, const std::string& server_name, const McpOAuthToken& token);
McpState mcp_clear_bearer_token(McpState state, const std::string& server_name);

std::vector<RegisteredTool> mcp_registered_tools(std::shared_ptr<std::mutex> state_mtx,
                                                 std::shared_ptr<McpState> state_ptr);
ToolResult mcp_call_tool(McpState& state, const std::string& server_name, const std::string& tool_name,
                         const nlohmann::json& args);
ToolResult mcp_list_resources(McpState& state, const std::string& server_name, const std::string& cursor = "");
ToolResult mcp_list_resource_templates(McpState& state, const std::string& server_name);
ToolResult mcp_read_resource(McpState& state, const std::string& server_name, const std::string& uri);
