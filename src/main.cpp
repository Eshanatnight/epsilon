#include "cli/cli.hpp"
#include "core/agent.hpp"
#include "core/auth.hpp"
#include "core/extensibility.hpp"
#include "core/http.hpp"
#include "core/json_util.hpp"
#include "core/mcp.hpp"
#include "core/models.hpp"
#include "core/plugins.hpp"
#include "core/session.hpp"
#include "core/settings.hpp"
#include "core/tools.hpp"
#include "core/trust.hpp"
#include "modes/modes.hpp"
#include "tui/tui.hpp"

#if defined(_WIN32)
#include <io.h>
#else
#include <unistd.h>
#endif
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string_view>
#include <system_error>
#include <utility>

static void print_help() {
  std::cout << R"(Epsilon - C++23 Terminal Coding Agent

Usage:
  ep [options] [--] [@files...] [messages...]
  ep auth <login|logout|check|print-api-key|print-bearer-token> [provider] [--api-key <key>]
  ep mcp <list|add|remove|login|logout> [...]

Options:
  --provider <name>           Provider name (requires --model)
  --model <pattern>           Model id/pattern (optional :<thinking>)
  --api-key <key>             Runtime API key (requires --model)
  --thinking <level>          off|minimal|low|medium|high|xhigh|max
  --models <patterns>         Comma-separated scoped model patterns
  --list-models [search]      List available models and exit
  --api                       Force direct API mode (overrides config default_mode)
  --agy-acp                   Use Antigravity ACP (`agy acp`) backend
  --claude-acp                Use Claude Code ACP (`@agentclientprotocol/claude-agent-acp`)
  --codex-acp                 Use Codex ACP (`@agentclientprotocol/codex-acp`)
  --acp-command <cmd>         Override ACP adapter command (implies ACP mode)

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
  --max-turns <n>             Stop after at most <n> model turns per prompt
  --max-cost <usd>            Stop once session cost reaches <usd>

  --skill <path>              Additional skill path (repeatable)
  -ns, --no-skills            Disable skill discovery
  --plugin <path>             Additional Agent Plugin path (repeatable)
  --no-plugins                Disable Agent Plugin discovery
  --prompt-template <path>    Additional prompt template path (repeatable)
  -np, --no-prompt-templates  Disable prompt template discovery
  --theme <path>              Additional theme JSON path (repeatable)
  --use-theme <name>          Select theme (dark|light|system|<name>)
  -nc, --no-context-files     Disable AGENTS.md / CLAUDE.md loading

  --system-prompt <text|path> Override system prompt
  --append-system-prompt <t>  Append to system prompt (repeatable)
  --tui-mode <fullscreen|regular>
  -a, --approve               Trust project-local resources for this session
  -na, --no-approve           Do not trust project-local resources
  --offline                   Disable network startup connections
  --verbose                   Enable verbose startup logging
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
    if (ifs) {
      std::ostringstream oss;
      oss << ifs.rdbuf();
      return oss.str();
    }
  }
  return arg;
}

int main(int argc, char* argv[]) try {
  const std::string cwd = std::filesystem::current_path().string();

  std::vector<std::string> raw_args;
  raw_args.reserve(static_cast<std::size_t>(argc > 1 ? argc - 1 : 0));
  for (int i = 1; i < argc; ++i) raw_args.emplace_back(argv[i]);

  const CliOptions opts = parse_cli_args(raw_args, default_agent_dir());
  if (opts.error) {
    std::cerr << "Error: " << *opts.error << "\n";
    return 1;
  }
  if (opts.show_help) {
    print_help();
    return 0;
  }
  if (opts.show_version) {
    std::cout << "epsilon 0.1.0\n";
    return 0;
  }

  const std::filesystem::path agent_dir = opts.agent_dir;

  if (opts.subcommand == CliSubcommand::Auth) {
    AuthState auth = auth_load(agent_dir);
    const auto& sargs = opts.subcommand_args;
    const std::string action = !sargs.empty() ? sargs[0] : "";
    const std::string prov = sargs.size() >= 2 ? sargs[1] : "";
    if (action == "login" && !prov.empty()) {
      std::string key;
      bool use_oauth = false;
      for (std::size_t i = 2; i < sargs.size(); ++i) {
        if (sargs[i] == "--api-key" && i + 1 < sargs.size()) key = sargs[++i];
        else if (sargs[i].starts_with("--api-key=")) key = sargs[i].substr(10);
        else if (sargs[i] == "--oauth") use_oauth = true;
      }
      if (use_oauth) {
        const auto oauth_cfg = auth_get_oauth_provider(prov);
        if (!oauth_cfg) {
          std::cerr << "OAuth is not supported for provider: " << prov << "\n";
          return 1;
        }
        const auto start = auth_start_oauth(*oauth_cfg);
        std::cout << "Open this URL in your browser to authorize " << oauth_cfg->name << ":\n"
                  << start.authorize_url << "\n\nPaste authorization code or callback URL: ";
        std::string code_input;
        std::getline(std::cin, code_input);
        std::string err;
        const auto cred = auth_exchange_oauth_code(*oauth_cfg, code_input, start.verifier, err);
        if (!cred) {
          std::cerr << "OAuth login failed: " << err << "\n";
          return 1;
        }
        auth_set_oauth_credential(std::move(auth), prov, *cred);
        std::cout << "Saved OAuth credentials for " << prov << "\n";
        return 0;
      }
      if (key.empty()) {
        std::cout << "Enter API key for " << prov << ": ";
        std::getline(std::cin, key);
      }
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
    if ((action == "print-api-key" || action == "print-bearer-token") && !prov.empty()) {
      const auto k = auth_resolve_api_key(auth, prov);
      if (!k || k->empty()) {
        std::cerr << "No credentials configured for " << prov << "\n";
        return 1;
      }
      std::cout << *k << "\n";
      return 0;
    }
    std::cerr << "Usage: ep auth <login|logout|check|print-api-key|print-bearer-token> <provider> [--api-key <key>]\n";
    return 1;
  }

  if (opts.subcommand == CliSubcommand::Mcp) {
    McpState mcp = mcp_load(agent_dir, cwd);
    const auto& sargs = opts.subcommand_args;
    const std::string action = !sargs.empty() ? sargs[0] : "list";
    if (action == "list") {
      for (const auto& [_, s] : mcp.servers) {
        std::cout << s.config.name << " (" << s.config.type << ") enabled=" << (s.config.enabled ? "true" : "false")
                  << "\n";
      }
      return 0;
    }
    if (action == "add") {
      const std::vector<std::string> add_args(sargs.begin() + 1, sargs.end());
      const McpAddOptions add = parse_mcp_add_args(add_args);
      if (add.error) {
        std::cerr << *add.error << "\n";
        return 1;
      }
      McpServerConfig cfg;
      cfg.name = add.name;
      cfg.type = add.type;
      cfg.command = add.command;
      cfg.args = add.args;
      cfg.url = add.url;
      cfg.env = add.env;
      cfg.headers = add.headers;
      cfg.enabled = add.enabled;
      mcp_add_server(std::move(mcp), std::move(cfg));
      std::cout << "Added MCP server: " << add.name << " (" << add.type << ")\n";
      return 0;
    }
    if (action == "remove" && sargs.size() >= 2) {
      const auto [_, ok] = mcp_remove_server(std::move(mcp), sargs[1]);
      std::cout << (ok ? "Removed " : "Not found: ") << sargs[1] << "\n";
      return ok ? 0 : 1;
    }
    if (action == "login" && sargs.size() >= 3) {
      mcp_set_bearer_token(std::move(mcp), sargs[1], sargs[2]);
      std::cout << "Saved MCP token for " << sargs[1] << "\n";
      return 0;
    }
    if (action == "logout" && sargs.size() >= 2) {
      mcp_clear_bearer_token(std::move(mcp), sargs[1]);
      std::cout << "Cleared MCP token for " << sargs[1] << "\n";
      return 0;
    }
    std::cerr << "Usage: ep mcp <list|add|remove|login|logout> [...]\n";
    return 1;
  }
  const auto& opt_provider = opts.provider;
  const auto& opt_model = opts.model;
  const auto& opt_api_key = opts.api_key;
  const auto& opt_thinking = opts.thinking;
  const auto& opt_scoped_models = opts.scoped_models;
  const bool opt_list_models = opts.list_models;
  const auto& opt_list_models_filter = opts.list_models_filter;
  const bool opt_use_acp = opts.use_acp;

  auto find_in_path = [](const std::string& exe) -> bool {
    const char* path_env = std::getenv("PATH");
    if (!path_env) return false;
    const std::string_view pv(path_env);
#if defined(_WIN32)
    constexpr char kSep = ';';
#else
    constexpr char kSep = ':';
#endif
    std::size_t pos = 0;
    while (pos <= pv.size()) {
      std::size_t sep = pv.find(kSep, pos);
      if (sep == std::string_view::npos) sep = pv.size();
      const std::string_view dir = pv.substr(pos, sep - pos);
      if (!dir.empty()) {
        std::error_code ec;
        const auto cand = std::filesystem::path(dir) / exe;
#if defined(_WIN32)
        static constexpr const char* kExts[] = {"", ".exe", ".cmd", ".bat", ".com"};
        for (const char* ext : kExts) {
          if (std::filesystem::exists(std::filesystem::path(cand).concat(ext), ec)) return true;
        }
#else
        if (std::filesystem::exists(cand, ec) && ::access(cand.c_str(), X_OK) == 0) return true;
#endif
      }
      if (sep == pv.size()) break;
      pos = sep + 1;
    }
    return false;
  };

  auto apply_acp_backend = [&](const std::string& backend, std::string& out_cmd, std::vector<std::string>& out_args) {
    if (backend == "claude") {
      if (find_in_path("claude-agent-acp")) {
        out_cmd = "claude-agent-acp";
        out_args.clear();
      } else {
        out_cmd = "npx";
        out_args = {"-y", "@agentclientprotocol/claude-agent-acp"};
      }
    } else if (backend == "codex") {
      if (find_in_path("codex-acp")) {
        out_cmd = "codex-acp";
        out_args.clear();
      } else {
        out_cmd = "npx";
        out_args = {"-y", "@agentclientprotocol/codex-acp"};
      }
    } else if (backend == "antigravity" || backend == "agy") {
      out_cmd = "agy";
      out_args = {"acp", "--stdio"};
    } else {
      out_cmd = backend;
      out_args.clear();
    }
  };

  auto resolve_acp_cmd = [&](const std::string& cfg_acp_mode, const std::optional<std::string>& cfg_cmd,
                             std::string& out_cmd, std::vector<std::string>& out_args) {
    if (opts.acp_command) {
      out_cmd = *opts.acp_command;
      out_args.clear();
    } else if (opts.use_claude_acp) {
      apply_acp_backend("claude", out_cmd, out_args);
    } else if (opts.use_codex_acp) {
      apply_acp_backend("codex", out_cmd, out_args);
    } else if (opts.use_agy_acp) {
      apply_acp_backend("antigravity", out_cmd, out_args);
    } else if (cfg_cmd && !cfg_cmd->empty()) {
      apply_acp_backend(*cfg_cmd, out_cmd, out_args);
    } else {
      apply_acp_backend(cfg_acp_mode, out_cmd, out_args);
    }
  };

  const bool opt_continue = opts.cont;
  const auto& opt_session = opts.session;
  const auto& opt_session_id = opts.session_id;
  const auto& opt_fork = opts.fork;
  const auto& opt_session_dir = opts.session_dir;
  const bool opt_no_session = opts.no_session;
  const auto& opt_name = opts.name;

  const std::vector<std::string> enabled_tools = opts.enabled_tools.value_or(coding_tool_names());
  const auto& excluded_tools = opts.excluded_tools;
  const bool no_builtin_tools = opts.no_builtin_tools;
  const bool no_tools = opts.no_tools;
  const bool no_mcp = opts.no_mcp;

  ExtOptions ext_opts = opts.ext_opts;
  const std::string custom_sys_prompt = opts.system_prompt_arg ? read_text_or_file(*opts.system_prompt_arg) : "";
  std::vector<std::string> append_sys_prompts;
  append_sys_prompts.reserve(opts.append_system_prompt_args.size());
  for (const auto& a : opts.append_system_prompt_args) append_sys_prompts.push_back(read_text_or_file(a));

  const TuiMode tui_mode = opts.tui_mode;
  const auto& opt_export_in = opts.export_in;
  const auto& opt_export_out = opts.export_out;
  const auto& positional = opts.positional;

  AuthState auth = auth_load(agent_dir);
  ModelCatalog models = models_load(agent_dir);
  settings_ensure_config_toml(agent_dir);

  if (opt_list_models) {
    const EpsilonSettings list_settings = settings_load(agent_dir, cwd, false);
    const bool list_use_acp = !opts.force_api && (opt_use_acp || list_settings.default_mode == "acp");
    if (list_use_acp) {
      std::string acp_command;
      std::vector<std::string> acp_args;
      resolve_acp_cmd(list_settings.acp_mode, list_settings.acp_command, acp_command, acp_args);
      AcpState acp;
      acp.config.command = acp_command;
      acp.config.args = acp_args;
      acp.config.cwd = cwd;
      if (!acp_ensure_session(acp, cwd)) {
        std::cerr << "Failed to query ACP models: " << acp.last_error << "\n";
        return 1;
      }
      const auto acp_models = acp_catalog_models(acp);
      acp_stop(acp);
      if (!acp_models.empty()) models = models_set_acp_models(std::move(models), acp_models);
    }
    for (const auto& m : models_find(models, opt_list_models_filter)) {
      if (list_use_acp && m.provider != "acp") continue;
      std::cout << m.provider << "/" << m.id << "  (" << m.name << ", ctx=" << m.context_window << ")\n";
    }
    return 0;
  }

  if (opt_export_in) {
    auto loaded = session_load_file(agent_dir, *opt_export_in, false);
    if (!loaded) {
      std::cerr << "Failed to load session: " << *opt_export_in << "\n";
      return 1;
    }
    std::string written;
    std::optional<std::filesystem::path> outp;
    if (opt_export_out) outp = *opt_export_out;
    if (!session_export_html(*loaded, outp, written)) {
      std::cerr << "Failed to export HTML\n";
      return 1;
    }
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
      if (auto loaded = session_load_file(agent_dir, *opt_fork, !opt_no_session))
        session = session_clone_current(*loaded);
    }
  }
  if (opt_name) session = session_append_session_info(std::move(session), *opt_name);

#if defined(_WIN32)
  const bool stdin_tty = ::_isatty(_fileno(stdin)) != 0;
  const bool stdout_tty = ::_isatty(_fileno(stdout)) != 0;
#else
  const bool stdin_tty = ::isatty(STDIN_FILENO) != 0;
  const bool stdout_tty = ::isatty(STDOUT_FILENO) != 0;
#endif
  const ExecutionMode mode = resolve_execution_mode(opts, stdin_tty, stdout_tty);
  if (opts.resume && mode != ExecutionMode::Interactive) {
    std::cerr << "Error: --resume requires interactive mode\n";
    return 1;
  }

  ProjectTrustStore trust_store(agent_dir);
  bool project_trusted = true;
  if (opts.project_trust_override.has_value()) {
    project_trusted = *opts.project_trust_override;
  } else if (!has_trust_requiring_project_resources(cwd)) {
    project_trusted = trust_store.get(cwd).value_or(true);
  } else if (const auto saved_trust = trust_store.get(cwd)) {
    project_trusted = *saved_trust;
  } else {
    switch (load_default_project_trust(agent_dir)) {
      case DefaultProjectTrust::Always: project_trusted = true; break;
      case DefaultProjectTrust::Never: project_trusted = false; break;
      case DefaultProjectTrust::Ask:
        project_trusted =
            (mode == ExecutionMode::Interactive) ? run_project_trust_prompt(cwd, trust_store, tui_mode) : false;
        break;
    }
  }
  ext_opts.trust_project = project_trusted;

  const EpsilonSettings settings = settings_load(agent_dir, cwd, project_trusted);
  if (!settings.http_proxy.empty()) http_set_global_proxy(settings.http_proxy);
  if (ext_opts.use_theme.empty() && settings.theme) ext_opts.use_theme = *settings.theme;

  const std::vector<std::string> effective_tools =
      opts.enabled_tools.has_value() ? *opts.enabled_tools : settings.default_tools.value_or(coding_tool_names());
  const TuiMode effective_tui_mode =
      (std::find(raw_args.begin(), raw_args.end(), "--tui-mode") != raw_args.end() ||
       std::any_of(raw_args.begin(), raw_args.end(), [](const std::string& s) { return s.starts_with("--tui-mode="); }))
          ? tui_mode
          : settings.tui_mode;

  const bool is_offline =
      opts.offline || (std::getenv("PI_OFFLINE") != nullptr && std::string(std::getenv("PI_OFFLINE")) == "1");
  PluginState plugins;
  if (!opts.no_plugins) plugins = plugins_discover(agent_dir, cwd, opts.extra_plugins, project_trusted);

  McpState mcp = mcp_load(agent_dir, cwd, project_trusted);
  if (!opts.no_plugins) mcp = plugins_merge_mcp(std::move(mcp), plugins);
  if (!no_mcp && !no_tools && !is_offline) mcp = mcp_connect_all(std::move(mcp));

  ExtState ext = ext_load(agent_dir, cwd, ext_opts);
  if (!opts.no_plugins) ext = plugins_merge_ext(std::move(ext), plugins, ext_opts.load_skills);

  if (opts.verbose) {
    std::cerr << "[verbose] agent_dir=" << agent_dir.string() << " session=" << session.header.id
              << " trusted=" << (project_trusted ? "true" : "false") << " offline=" << (is_offline ? "true" : "false")
              << " plugins=" << plugins.plugins.size() << " mcp_servers=" << mcp.servers.size() << "\n";
  }
  if (!opt_scoped_models.empty()) models = models_set_scoped(std::move(models), opt_scoped_models);

  const bool effective_use_acp = !opts.force_api && (opt_use_acp || settings.default_mode == "acp");
  std::string acp_command;
  std::vector<std::string> acp_args;
  resolve_acp_cmd(settings.acp_mode, settings.acp_command, acp_command, acp_args);

  AgentConfig acfg;
  acfg.agent_dir = agent_dir;
  acfg.cwd = cwd;
  acfg.enabled_tools = (no_tools || no_builtin_tools) ? std::vector<std::string>{} : effective_tools;
  acfg.excluded_tools = excluded_tools;
  acfg.custom_system_prompt = custom_sys_prompt;
  acfg.append_system_prompts = append_sys_prompts;
  acfg.project_trusted = project_trusted;
  acfg.load_plugins = !opts.no_plugins;
  acfg.extra_plugins = opts.extra_plugins;
  acfg.max_turns = opts.max_turns;
  acfg.max_cost = opts.max_cost;
  acfg.settings = settings;
  acfg.use_acp = effective_use_acp;
  acfg.acp_command = acp_command;
  acfg.acp_args = acp_args;

  auto agent = agent_create(std::move(acfg), std::move(auth), std::move(models), std::move(session), std::move(mcp),
                            std::move(ext));
  agent->plugins = std::move(plugins);
  plugins_run_hooks(agent->plugins, "SessionStart",
                    {{"event", "SessionStart"}, {"sessionId", agent->session.header.id}, {"cwd", cwd}}, cwd);

  if (opt_model) {
    const std::string pat = opt_provider ? (*opt_provider + "/" + *opt_model) : *opt_model;
    if (auto match = models_resolve_pattern(agent->models, pat)) {
      if (!agent_set_model(*agent, match->model)) {
        std::cerr << "Failed to set model " << pat << ": " << agent->acp.last_error << "\n";
        return 1;
      }
      if (match->thinking) agent_set_thinking_level(*agent, *match->thinking);
    } else {
      std::cerr << "Model not found: " << pat << "\n";
      return 1;
    }
  }
  if (opt_thinking) agent_set_thinking_level(*agent, *opt_thinking);
  if (opt_api_key) agent->auth = auth_set_runtime_key(std::move(agent->auth), agent->model.provider, *opt_api_key);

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
      if (const auto mime = detect_image_mime_type(p)) {
        std::ifstream ifs(p, std::ios::binary | std::ios::ate);
        if (!ifs) {
          std::cerr << "Error: cannot read image file: " << arg.substr(1) << "\n";
          return 1;
        }
        const auto sz = ifs.tellg();
        std::string buf(static_cast<std::size_t>(sz), '\0');
        ifs.seekg(0);
        ifs.read(buf.data(), sz);
        initial_images.push_back({.type = "image", .data = base64_encode(buf), .mime_type = *mime});
      } else {
        std::ifstream ifs(p);
        if (!ifs) {
          std::cerr << "Error: cannot read file: " << arg.substr(1) << "\n";
          return 1;
        }
        std::ostringstream fss;
        fss << ifs.rdbuf();
        if (!initial_prompt.empty()) initial_prompt += "\n\n";
        initial_prompt += "<file path=\"" + arg.substr(1) + "\">\n" + fss.str() + "\n</file>";
      }
    } else {
      if (!initial_prompt.empty()) initial_prompt += " ";
      initial_prompt += arg;
    }
  }

  if (mode == ExecutionMode::Json) return run_json_mode(*agent, initial_prompt, initial_images);
  if (mode == ExecutionMode::Print) return run_print_mode(*agent, initial_prompt, initial_images);

  return run_interactive_tui(*agent, {.mode = effective_tui_mode,
                                      .initial_prompt = initial_prompt,
                                      .initial_images = initial_images,
                                      .open_resume_picker = opts.resume});
} catch (const std::exception& e) {
  std::cerr << "Fatal error: " << e.what() << "\n";
  return 1;
} catch (...) {
  std::cerr << "Fatal unknown error\n";
  return 1;
}
