#include "core/agent.hpp"
#include "core/auth.hpp"
#include "core/extensibility.hpp"
#include "core/json_util.hpp"
#include "core/mcp.hpp"
#include "core/models.hpp"
#include "core/session.hpp"
#include "core/tools.hpp"
#include "modes/modes.hpp"
#include "tui/tui.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <unistd.h>

static void print_help() {
  std::cout << R"(Epsilon - C++23 Terminal Coding Agent

Usage:
  epsilon [options] [--] [@files...] [messages...]
  epsilon auth <login|logout|check> [provider] [--api-key <key>]
  epsilon mcp <list|add|remove|login|logout> [...]

Options:
  --provider <name>           Provider name (requires --model)
  --model <pattern>           Model id/pattern (optional :<thinking>)
  --api-key <key>             Runtime API key (requires --model)
  --thinking <level>          off|minimal|low|medium|high|xhigh|max
  --models <patterns>         Comma-separated scoped model patterns
  --list-models [search]      List available models and exit
  --acp                       Use Antigravity ACP (`agy acp`) backend

  -c, --continue              Continue latest session for cwd
  -r, --resume                Pick a session to resume
  --session <path|id>         Resume specific session
  --session-id <id>           Explicit session ID for new session
  --fork <path|id>            Fork an existing session
  --session-dir <dir>         Override session directory
  --agent-dir <dir>           Override ~/.epsilon/agent
  --no-session                Do not persist session to disk
  -n, --name <name>           Set session display name

  -t, --tools <list>          Comma-separated tools (default: read,bash,edit,write)
  -xt, --exclude-tools <list> Comma-separated tools to exclude
  -nbt, --no-builtin-tools    Disable built-in tools
  -nt, --no-tools             Disable all tools
  --no-mcp                    Disable MCP servers

  --skill <path>              Additional skill path (repeatable)
  -ns, --no-skills            Disable skill discovery
  --prompt-template <path>    Additional prompt template path (repeatable)
  -np, --no-prompt-templates  Disable prompt template discovery
  --theme <path>              Additional theme JSON path (repeatable)
  --use-theme <name>          Select theme (dark|light|system|<name>)
  -nc, --no-context-files     Disable AGENTS.md / CLAUDE.md loading

  --system-prompt <text|path> Override system prompt
  --append-system-prompt <t>  Append to system prompt (repeatable)
  --tui-mode <fullscreen|regular>
  -p, --print                 Print final response and exit
  --mode <text|json|rpc>      Execution mode
  --export <input> [output]   Export session JSONL to HTML and exit
  -h, --help                  Show help
  -v, --version               Show version
)";
}

static std::string read_text_or_file(const std::string& arg) {
  const std::string exp = expand_tilde(arg);
  std::error_code ec;
  if (std::filesystem::exists(exp, ec) && std::filesystem::is_regular_file(exp, ec)) {
    std::ifstream ifs(exp);
    if (ifs) { std::ostringstream oss; oss << ifs.rdbuf(); return oss.str(); }
  }
  return arg;
}

static std::vector<std::string> split_csv(const std::string& s) {
  std::vector<std::string> out;
  std::stringstream ss(s);
  std::string item;
  while (std::getline(ss, item, ',')) {
    item = trim_str(item);
    if (!item.empty()) out.push_back(item);
  }
  return out;
}

int main(int argc, char* argv[]) {
  const std::string cwd = std::filesystem::current_path().string();
  std::filesystem::path agent_dir = default_agent_dir();

  std::optional<std::string> opt_provider, opt_model, opt_api_key;
  std::optional<ThinkingLevel> opt_thinking;
  std::vector<std::string> opt_scoped_models;
  bool opt_list_models = false;
  std::string opt_list_models_filter;
  bool opt_use_acp = false;

  bool opt_continue = false;
  std::optional<std::string> opt_session, opt_session_id, opt_fork, opt_name;
  std::optional<std::filesystem::path> opt_session_dir;
  bool opt_no_session = false;

  std::vector<std::string> enabled_tools = coding_tool_names();
  std::vector<std::string> excluded_tools;
  bool no_builtin_tools = false, no_tools = false, no_mcp = false;

  ExtOptions ext_opts;
  std::string custom_sys_prompt;
  std::vector<std::string> append_sys_prompts;
  TuiMode tui_mode = TuiMode::Fullscreen;
  bool flag_print = false;
  std::string opt_mode;
  std::optional<std::string> opt_export_in, opt_export_out;
  std::vector<std::string> positional;

  if (argc >= 2) {
    const std::string sub = argv[1];
    if (sub == "auth") {
      AuthState auth = auth_load(agent_dir);
      const std::string action = argc >= 3 ? argv[2] : "";
      const std::string prov = argc >= 4 ? argv[3] : "";
      if (action == "login" && !prov.empty()) {
        std::string key;
        for (int i = 4; i < argc; ++i) if (std::string(argv[i]) == "--api-key" && i + 1 < argc) key = argv[++i];
        if (key.empty()) { std::cout << "Enter API key for " << prov << ": "; std::getline(std::cin, key); }
        auth_set_api_key(std::move(auth), prov, trim_str(key));
        std::cout << "Saved credentials for " << prov << "\n";
        return 0;
      }
      if (action == "logout" && !prov.empty()) {
        const auto [_, ok] = auth_remove_credential(std::move(auth), prov);
        std::cout << (ok ? "Removed credentials for " : "No credentials for ") << prov << "\n";
        return 0;
      }
      if (action == "check" && !prov.empty()) {
        const auto k = auth_resolve_api_key(auth, prov);
        std::cout << prov << ": " << (k ? "configured" : "missing") << "\n";
        return k ? 0 : 1;
      }
      std::cerr << "Usage: epsilon auth <login|logout|check> <provider> [--api-key <key>]\n";
      return 1;
    }
    if (sub == "mcp") {
      McpState mcp = mcp_load(agent_dir, cwd);
      const std::string action = argc >= 3 ? argv[2] : "list";
      if (action == "list") {
        for (const auto& [_, s] : mcp.servers) {
          std::cout << s.config.name << " (" << s.config.type << ") enabled=" << (s.config.enabled ? "true" : "false") << "\n";
        }
        return 0;
      }
      if (action == "remove" && argc >= 4) {
        const auto [_, ok] = mcp_remove_server(std::move(mcp), argv[3]);
        std::cout << (ok ? "Removed " : "Not found: ") << argv[3] << "\n";
        return ok ? 0 : 1;
      }
      if (action == "login" && argc >= 5) {
        mcp_set_bearer_token(std::move(mcp), argv[3], argv[4]);
        std::cout << "Saved MCP token for " << argv[3] << "\n";
        return 0;
      }
      if (action == "logout" && argc >= 4) {
        mcp_clear_bearer_token(std::move(mcp), argv[3]);
        std::cout << "Cleared MCP token for " << argv[3] << "\n";
        return 0;
      }
    }
  }

  bool stop_opts = false;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (!stop_opts && a == "--") { stop_opts = true; continue; }
    if (!stop_opts && a.starts_with("-")) {
      if (a == "-h" || a == "--help") { print_help(); return 0; }
      if (a == "-v" || a == "--version") { std::cout << "epsilon 0.1.0\n"; return 0; }
      if (a == "--provider" && i + 1 < argc) { opt_provider = argv[++i]; continue; }
      if (a == "--model" && i + 1 < argc) { opt_model = argv[++i]; continue; }
      if (a == "--api-key" && i + 1 < argc) { opt_api_key = argv[++i]; continue; }
      if (a == "--thinking" && i + 1 < argc) { opt_thinking = parse_thinking_level(argv[++i]); continue; }
      if (a == "--models" && i + 1 < argc) { opt_scoped_models = split_csv(argv[++i]); continue; }
      if (a == "--list-models") {
        opt_list_models = true;
        if (i + 1 < argc && argv[i + 1][0] != '-') opt_list_models_filter = argv[++i];
        continue;
      }
      if (a == "--acp") { opt_use_acp = true; continue; }
      if (a == "-c" || a == "--continue") { opt_continue = true; continue; }
      if (a == "--session" && i + 1 < argc) { opt_session = argv[++i]; continue; }
      if (a == "--session-id" && i + 1 < argc) { opt_session_id = argv[++i]; continue; }
      if (a == "--fork" && i + 1 < argc) { opt_fork = argv[++i]; continue; }
      if (a == "--session-dir" && i + 1 < argc) { opt_session_dir = argv[++i]; continue; }
      if (a == "--agent-dir" && i + 1 < argc) { agent_dir = argv[++i]; continue; }
      if (a == "--no-session") { opt_no_session = true; continue; }
      if ((a == "-n" || a == "--name") && i + 1 < argc) { opt_name = argv[++i]; continue; }
      if ((a == "-t" || a == "--tools") && i + 1 < argc) { enabled_tools = split_csv(argv[++i]); continue; }
      if ((a == "-xt" || a == "--exclude-tools") && i + 1 < argc) { excluded_tools = split_csv(argv[++i]); continue; }
      if (a == "-nbt" || a == "--no-builtin-tools") { no_builtin_tools = true; continue; }
      if (a == "-nt" || a == "--no-tools") { no_tools = true; continue; }
      if (a == "--no-mcp") { no_mcp = true; continue; }
      if (a == "--skill" && i + 1 < argc) { ext_opts.extra_skills.push_back(argv[++i]); continue; }
      if (a == "-ns" || a == "--no-skills") { ext_opts.load_skills = false; continue; }
      if (a == "--prompt-template" && i + 1 < argc) { ext_opts.extra_templates.push_back(argv[++i]); continue; }
      if (a == "-np" || a == "--no-prompt-templates") { ext_opts.load_templates = false; continue; }
      if (a == "--theme" && i + 1 < argc) { ext_opts.extra_themes.push_back(argv[++i]); continue; }
      if (a == "--use-theme" && i + 1 < argc) { ext_opts.use_theme = argv[++i]; continue; }
      if (a == "--no-themes") { ext_opts.load_themes = false; continue; }
      if (a == "-nc" || a == "--no-context-files") { ext_opts.load_context_files = false; continue; }
      if (a == "--system-prompt" && i + 1 < argc) { custom_sys_prompt = read_text_or_file(argv[++i]); continue; }
      if (a == "--append-system-prompt" && i + 1 < argc) { append_sys_prompts.push_back(read_text_or_file(argv[++i])); continue; }
      if (a == "--tui-mode" && i + 1 < argc) {
        tui_mode = (std::string(argv[++i]) == "regular") ? TuiMode::Regular : TuiMode::Fullscreen;
        continue;
      }
      if (a == "-p" || a == "--print") { flag_print = true; continue; }
      if (a == "--mode" && i + 1 < argc) { opt_mode = argv[++i]; continue; }
      if (a == "--export" && i + 1 < argc) {
        opt_export_in = argv[++i];
        if (i + 1 < argc && argv[i + 1][0] != '-') opt_export_out = argv[++i];
        continue;
      }
    }
    positional.push_back(a);
  }

  AuthState auth = auth_load(agent_dir);
  ModelCatalog models = models_load(agent_dir);

  if (opt_list_models) {
    for (const auto& m : models_find(models, opt_list_models_filter)) {
      std::cout << m.provider << "/" << m.id << "  (" << m.name << ", ctx=" << m.context_window << ")\n";
    }
    return 0;
  }

  if (opt_export_in) {
    auto loaded = session_load_file(agent_dir, *opt_export_in, false);
    if (!loaded) { std::cerr << "Failed to load session: " << *opt_export_in << "\n"; return 1; }
    std::string written;
    std::optional<std::filesystem::path> outp;
    if (opt_export_out) outp = *opt_export_out;
    if (!session_export_html(*loaded, outp, written)) { std::cerr << "Failed to export HTML\n"; return 1; }
    std::cout << written << "\n";
    return 0;
  }

  SessionState session = session_create(agent_dir, cwd, opt_session_dir, !opt_no_session, std::nullopt, opt_session_id);
  if (!opt_session_id) {
    if (opt_continue) {
      if (auto latest = session_find_latest_for_cwd(agent_dir, cwd)) {
        if (auto loaded = session_load_file(agent_dir, *latest, !opt_no_session)) session = std::move(*loaded);
      }
    } else if (opt_session) {
      if (auto loaded = session_load_file(agent_dir, *opt_session, !opt_no_session)) session = std::move(*loaded);
    } else if (opt_fork) {
      if (auto loaded = session_load_file(agent_dir, *opt_fork, !opt_no_session)) session = session_clone_current(*loaded);
    }
  }
  if (opt_name) session = session_append_session_info(std::move(session), *opt_name);

  McpState mcp = mcp_load(agent_dir, cwd);
  if (!no_mcp && !no_tools) mcp = mcp_connect_all(std::move(mcp));

  ExtState ext = ext_load(agent_dir, cwd, ext_opts);
  if (!opt_scoped_models.empty()) models = models_set_scoped(std::move(models), opt_scoped_models);

  AgentConfig acfg;
  acfg.agent_dir = agent_dir;
  acfg.cwd = cwd;
  acfg.enabled_tools = (no_tools || no_builtin_tools) ? std::vector<std::string>{} : enabled_tools;
  acfg.excluded_tools = excluded_tools;
  acfg.custom_system_prompt = custom_sys_prompt;
  acfg.append_system_prompts = append_sys_prompts;
  acfg.use_acp = opt_use_acp;

  auto agent = agent_create(std::move(acfg), std::move(auth), std::move(models), std::move(session), std::move(mcp), std::move(ext));

  if (opt_model) {
    const std::string pat = opt_provider ? (*opt_provider + "/" + *opt_model) : *opt_model;
    if (auto match = models_resolve_pattern(agent->models, pat)) {
      agent_set_model(*agent, match->model);
      if (match->thinking) agent_set_thinking_level(*agent, *match->thinking);
    } else {
      std::cerr << "Model not found: " << pat << "\n";
      return 1;
    }
  }
  if (opt_thinking) agent_set_thinking_level(*agent, *opt_thinking);
  if (opt_api_key) agent->auth = auth_set_runtime_key(std::move(agent->auth), agent->model.provider, *opt_api_key);

  const bool stdin_tty = ::isatty(STDIN_FILENO) != 0;
  const bool stdout_tty = ::isatty(STDOUT_FILENO) != 0;
  ExecutionMode mode = ExecutionMode::Interactive;
  if (opt_mode == "rpc") mode = ExecutionMode::Rpc;
  else if (opt_mode == "json") mode = ExecutionMode::Json;
  else if (flag_print || !stdin_tty || !stdout_tty) {
    if (opt_mode != "text" || flag_print || !stdout_tty) mode = ExecutionMode::Print;
  }

  if (mode == ExecutionMode::Rpc) return run_rpc_mode(*agent);

  std::string initial_prompt;
  std::vector<ContentBlock> initial_images;
  if (!stdin_tty) {
    std::ostringstream oss;
    oss << std::cin.rdbuf();
    const std::string piped = trim_str(oss.str());
    if (!piped.empty()) initial_prompt = piped;
  }
  for (const auto& arg : positional) {
    if (arg.starts_with("@") && arg.size() > 1) {
      std::filesystem::path p(expand_tilde(arg.substr(1)));
      if (p.is_relative()) p = std::filesystem::path(cwd) / p;
      const std::string ext_s = to_lower_str(p.extension().string());
      if (ext_s == ".png" || ext_s == ".jpg" || ext_s == ".jpeg" || ext_s == ".gif" || ext_s == ".webp") {
        std::ifstream ifs(p, std::ios::binary | std::ios::ate);
        if (ifs) {
          const auto sz = ifs.tellg();
          std::string buf(static_cast<size_t>(sz), '\0');
          ifs.seekg(0);
          ifs.read(buf.data(), sz);
          initial_images.push_back({.type = "image", .data = base64_encode(buf), .mime_type = (ext_s == ".png" ? "image/png" : "image/jpeg")});
        }
      } else {
        std::ifstream ifs(p);
        if (ifs) {
          std::ostringstream fss;
          fss << ifs.rdbuf();
          if (!initial_prompt.empty()) initial_prompt += "\n\n";
          initial_prompt += "<file path=\"" + arg.substr(1) + "\">\n" + fss.str() + "\n</file>";
        }
      }
    } else {
      if (!initial_prompt.empty()) initial_prompt += " ";
      initial_prompt += arg;
    }
  }

  if (mode == ExecutionMode::Json) return run_json_mode(*agent, initial_prompt, initial_images);
  if (mode == ExecutionMode::Print) return run_print_mode(*agent, initial_prompt, initial_images);

  return run_interactive_tui(*agent, {.mode = tui_mode, .initial_prompt = initial_prompt, .initial_images = initial_images});
}
