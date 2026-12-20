#include "cli/cli.hpp"

#include "core/json_util.hpp"

#include <sstream>

namespace {

std::vector<std::string> split_csv(const std::string& s) {
  std::vector<std::string> out;
  std::stringstream ss(s);
  std::string item;
  while (std::getline(ss, item, ',')) {
    item = trim_str(item);
    if (!item.empty()) out.push_back(item);
  }
  return out;
}

} // namespace

CliOptions parse_cli_args(const std::vector<std::string>& args, const std::filesystem::path& default_agent_dir_val) {
  CliOptions opts;
  opts.agent_dir = default_agent_dir_val;

  bool stop_opts = false;
  for (size_t i = 0; i < args.size(); ++i) {
    const std::string& raw = args[i];
    if (!stop_opts && raw == "--") {
      stop_opts = true;
      continue;
    }
    if (!stop_opts && raw.starts_with("-") && raw != "-") {
      std::string flag = raw;
      std::optional<std::string> eq_val;
      if (raw.starts_with("--")) {
        const size_t eq = raw.find('=');
        if (eq != std::string::npos) {
          flag = raw.substr(0, eq);
          eq_val = raw.substr(eq + 1);
        }
      }

      auto take_value = [&](std::string& out) -> bool {
        if (eq_val.has_value()) {
          out = *eq_val;
          return true;
        }
        if (i + 1 >= args.size()) {
          opts.error = "Missing value for " + flag;
          return false;
        }
        out = args[++i];
        return true;
      };

      auto no_value_allowed = [&]() -> bool {
        if (eq_val.has_value()) {
          opts.error = "Option does not take a value: " + flag;
          return false;
        }
        return true;
      };

      if (flag == "-h" || flag == "--help") {
        if (!no_value_allowed()) return opts;
        opts.show_help = true;
        return opts;
      }
      if (flag == "-v" || flag == "--version") {
        if (!no_value_allowed()) return opts;
        opts.show_version = true;
        return opts;
      }
      if (flag == "--provider") {
        std::string v;
        if (!take_value(v)) return opts;
        opts.provider = std::move(v);
        continue;
      }
      if (flag == "--model") {
        std::string v;
        if (!take_value(v)) return opts;
        opts.model = std::move(v);
        continue;
      }
      if (flag == "--api-key") {
        std::string v;
        if (!take_value(v)) return opts;
        opts.api_key = std::move(v);
        continue;
      }
      if (flag == "--thinking") {
        std::string v;
        if (!take_value(v)) return opts;
        opts.thinking = parse_thinking_level(v);
        continue;
      }
      if (flag == "--models") {
        std::string v;
        if (!take_value(v)) return opts;
        opts.scoped_models = split_csv(v);
        continue;
      }
      if (flag == "--list-models") {
        opts.list_models = true;
        if (eq_val.has_value()) {
          opts.list_models_filter = *eq_val;
        } else if (i + 1 < args.size() && !args[i + 1].starts_with("-")) {
          opts.list_models_filter = args[++i];
        }
        continue;
      }
      if (flag == "--acp") {
        if (!no_value_allowed()) return opts;
        opts.use_acp = true;
        continue;
      }
      if (flag == "-c" || flag == "--continue") {
        if (!no_value_allowed()) return opts;
        opts.cont = true;
        continue;
      }
      if (flag == "-r" || flag == "--resume") {
        if (!no_value_allowed()) return opts;
        opts.resume = true;
        continue;
      }
      if (flag == "--session") {
        std::string v;
        if (!take_value(v)) return opts;
        opts.session = std::move(v);
        continue;
      }
      if (flag == "--session-id") {
        std::string v;
        if (!take_value(v)) return opts;
        opts.session_id = std::move(v);
        continue;
      }
      if (flag == "--fork") {
        std::string v;
        if (!take_value(v)) return opts;
        opts.fork = std::move(v);
        continue;
      }
      if (flag == "--session-dir") {
        std::string v;
        if (!take_value(v)) return opts;
        opts.session_dir = std::filesystem::path(v);
        continue;
      }
      if (flag == "--agent-dir") {
        std::string v;
        if (!take_value(v)) return opts;
        opts.agent_dir = std::filesystem::path(v);
        continue;
      }
      if (flag == "--no-session") {
        if (!no_value_allowed()) return opts;
        opts.no_session = true;
        continue;
      }
      if (flag == "-n" || flag == "--name") {
        std::string v;
        if (!take_value(v)) return opts;
        opts.name = std::move(v);
        continue;
      }
      if (flag == "-t" || flag == "--tools") {
        std::string v;
        if (!take_value(v)) return opts;
        opts.enabled_tools = split_csv(v);
        continue;
      }
      if (flag == "-xt" || flag == "--exclude-tools") {
        std::string v;
        if (!take_value(v)) return opts;
        opts.excluded_tools = split_csv(v);
        continue;
      }
      if (flag == "-nbt" || flag == "--no-builtin-tools") {
        if (!no_value_allowed()) return opts;
        opts.no_builtin_tools = true;
        continue;
      }
      if (flag == "-nt" || flag == "--no-tools") {
        if (!no_value_allowed()) return opts;
        opts.no_tools = true;
        continue;
      }
      if (flag == "--no-mcp") {
        if (!no_value_allowed()) return opts;
        opts.no_mcp = true;
        continue;
      }
      if (flag == "--skill") {
        std::string v;
        if (!take_value(v)) return opts;
        opts.ext_opts.extra_skills.push_back(std::move(v));
        continue;
      }
      if (flag == "-ns" || flag == "--no-skills") {
        if (!no_value_allowed()) return opts;
        opts.ext_opts.load_skills = false;
        continue;
      }
      if (flag == "--prompt-template") {
        std::string v;
        if (!take_value(v)) return opts;
        opts.ext_opts.extra_templates.push_back(std::move(v));
        continue;
      }
      if (flag == "-np" || flag == "--no-prompt-templates") {
        if (!no_value_allowed()) return opts;
        opts.ext_opts.load_templates = false;
        continue;
      }
      if (flag == "--theme") {
        std::string v;
        if (!take_value(v)) return opts;
        opts.ext_opts.extra_themes.push_back(std::move(v));
        continue;
      }
      if (flag == "--use-theme") {
        std::string v;
        if (!take_value(v)) return opts;
        opts.ext_opts.use_theme = std::move(v);
        continue;
      }
      if (flag == "--no-themes") {
        if (!no_value_allowed()) return opts;
        opts.ext_opts.load_themes = false;
        continue;
      }
      if (flag == "-nc" || flag == "--no-context-files") {
        if (!no_value_allowed()) return opts;
        opts.ext_opts.load_context_files = false;
        continue;
      }
      if (flag == "--system-prompt") {
        std::string v;
        if (!take_value(v)) return opts;
        opts.system_prompt_arg = std::move(v);
        continue;
      }
      if (flag == "--append-system-prompt") {
        std::string v;
        if (!take_value(v)) return opts;
        opts.append_system_prompt_args.push_back(std::move(v));
        continue;
      }
      if (flag == "--tui-mode") {
        std::string v;
        if (!take_value(v)) return opts;
        if (v == "regular") {
          opts.tui_mode = TuiMode::Regular;
        } else if (v == "fullscreen") {
          opts.tui_mode = TuiMode::Fullscreen;
        } else {
          opts.error = "Invalid tui-mode \"" + v + "\". Valid values: fullscreen, regular";
          return opts;
        }
        continue;
      }
      if (flag == "-p" || flag == "--print") {
        if (!no_value_allowed()) return opts;
        opts.print = true;
        continue;
      }
      if (flag == "--mode") {
        std::string v;
        if (!take_value(v)) return opts;
        if (v != "text" && v != "json" && v != "rpc") {
          opts.error = "Invalid mode \"" + v + "\". Valid values: text, json, rpc";
          return opts;
        }
        opts.mode = std::move(v);
        continue;
      }
      if (flag == "--export") {
        std::string v;
        if (!take_value(v)) return opts;
        opts.export_in = std::move(v);
        if (!eq_val.has_value() && i + 1 < args.size() && !args[i + 1].starts_with("-")) {
          opts.export_out = args[++i];
        }
        continue;
      }

      opts.error = "Unknown option: " + flag;
      return opts;
    }

    opts.positional.push_back(raw);
  }

  return opts;
}

ExecutionMode resolve_execution_mode(const CliOptions& opts, bool stdin_tty, bool stdout_tty) {
  if (opts.mode == "rpc") return ExecutionMode::Rpc;
  if (opts.mode == "json") return ExecutionMode::Json;
  if (opts.mode == "text" || opts.print || !stdin_tty || !stdout_tty) return ExecutionMode::Print;
  return ExecutionMode::Interactive;
}
