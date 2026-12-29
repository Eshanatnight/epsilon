#include "cli/cli.hpp"

#include "core/json_util.hpp"

#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <sstream>
#include <utility>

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
  for (std::size_t i = 0; i < args.size(); ++i) {
    const std::string& raw = args[i];
    if (opts.subcommand != CliSubcommand::None) {
      if (raw == "--agent-dir" && i + 1 < args.size()) {
        opts.agent_dir = std::filesystem::path(args[++i]);
        continue;
      }
      if (raw.starts_with("--agent-dir=")) {
        opts.agent_dir = std::filesystem::path(raw.substr(12));
        continue;
      }
      opts.subcommand_args.push_back(raw);
      continue;
    }
    if (!stop_opts && raw == "--") {
      stop_opts = true;
      continue;
    }
    if (!stop_opts && raw.starts_with('-') && raw != "-") {
      std::string flag = raw;
      std::optional<std::string> eq_val;
      if (raw.starts_with("--")) {
        const std::size_t eq = raw.find('=');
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
        if (opts.provider && !opts.model) {
          opts.error = "--provider requires --model";
          return opts;
        }
        if (opts.api_key && !opts.model) {
          opts.error = "--api-key requires --model";
          return opts;
        }

        return opts;
      }
      if (flag == "-v" || flag == "--version") {
        if (!no_value_allowed()) return opts;
        opts.show_version = true;
        if (opts.provider && !opts.model) {
          opts.error = "--provider requires --model";
          return opts;
        }
        if (opts.api_key && !opts.model) {
          opts.error = "--api-key requires --model";
          return opts;
        }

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
        const auto lvl = parse_thinking_level(v);
        if (!lvl) {
          opts.error =
              "Invalid thinking level \"" + v + "\". Valid values: off, minimal, low, medium, high, xhigh, max";
          return opts;
        }
        opts.thinking = lvl;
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
        } else if (i + 1 < args.size() && !args[i + 1].starts_with('-')) {
          opts.list_models_filter = args[++i];
        }
        continue;
      }
      if (flag == "--api") {
        if (!no_value_allowed()) return opts;
        opts.force_api = true;
        opts.use_acp = false;
        continue;
      }
      if (flag == "--agy-acp") {
        if (!no_value_allowed()) return opts;
        opts.use_acp = true;
        opts.use_agy_acp = true;
        opts.force_api = false;
        continue;
      }
      if (flag == "--claude-acp") {
        if (!no_value_allowed()) return opts;
        opts.use_acp = true;
        opts.use_claude_acp = true;
        continue;
      }
      if (flag == "--codex-acp") {
        if (!no_value_allowed()) return opts;
        opts.use_acp = true;
        opts.use_codex_acp = true;
        continue;
      }
      if (flag == "--acp-command") {
        std::string v;
        if (!take_value(v)) return opts;
        opts.use_acp = true;
        opts.acp_command = std::move(v);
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
      if (flag == "--max-turns") {
        std::string v;
        if (!take_value(v)) return opts;
        int parsed = 0;
        const char* end = v.data() + v.size();
        const auto [ptr, ec] = std::from_chars(v.data(), end, parsed);
        if (ec != std::errc{} || ptr != end || parsed <= 0) {
          opts.error = "Invalid --max-turns value \"" + v + "\". Expected a positive integer.";
          return opts;
        }
        opts.max_turns = parsed;
        continue;
      }
      if (flag == "--max-cost") {
        std::string v;
        if (!take_value(v)) return opts;
        double parsed = 0.0;
        char* end = nullptr;
        parsed = std::strtod(v.c_str(), &end);
        if (v.empty() || end != v.c_str() + v.size() || !std::isfinite(parsed) || parsed < 0.0) {
          opts.error = "Invalid --max-cost value \"" + v + "\". Expected a non-negative number.";
          return opts;
        }
        opts.max_cost = parsed;
        continue;
      }
      if (flag == "--offline") {
        if (!no_value_allowed()) return opts;
        opts.offline = true;
        continue;
      }
      if (flag == "--verbose") {
        if (!no_value_allowed()) return opts;
        opts.verbose = true;
        continue;
      }
      if (flag == "-a" || flag == "--approve") {
        if (!no_value_allowed()) return opts;
        opts.project_trust_override = true;
        continue;
      }
      if (flag == "-na" || flag == "--no-approve") {
        if (!no_value_allowed()) return opts;
        opts.project_trust_override = false;
        continue;
      }
      if (flag == "--skill") {
        std::string v;
        if (!take_value(v)) return opts;
        opts.ext_opts.extra_skills.push_back(std::move(v));
        continue;
      }
      if (flag == "--plugin") {
        std::string v;
        if (!take_value(v)) return opts;
        opts.extra_plugins.push_back(std::move(v));
        continue;
      }
      if (flag == "--no-plugins") {
        if (!no_value_allowed()) return opts;
        opts.no_plugins = true;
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
          if (opts.provider && !opts.model) {
            opts.error = "--provider requires --model";
            return opts;
          }
          if (opts.api_key && !opts.model) {
            opts.error = "--api-key requires --model";
            return opts;
          }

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
          if (opts.provider && !opts.model) {
            opts.error = "--provider requires --model";
            return opts;
          }
          if (opts.api_key && !opts.model) {
            opts.error = "--api-key requires --model";
            return opts;
          }

          return opts;
        }
        opts.mode = std::move(v);
        continue;
      }
      if (flag == "--export") {
        std::string v;
        if (!take_value(v)) return opts;
        opts.export_in = std::move(v);
        if (!eq_val.has_value() && i + 1 < args.size() && !args[i + 1].starts_with('-')) {
          opts.export_out = args[++i];
        }
        continue;
      }

      opts.error = "Unknown option: " + flag;
      if (opts.provider && !opts.model) {
        opts.error = "--provider requires --model";
        return opts;
      }
      if (opts.api_key && !opts.model) {
        opts.error = "--api-key requires --model";
        return opts;
      }

      return opts;
    }

    if (!stop_opts && opts.positional.empty()) {
      if (raw == "auth") {
        opts.subcommand = CliSubcommand::Auth;
        continue;
      }
      if (raw == "mcp") {
        opts.subcommand = CliSubcommand::Mcp;
        continue;
      }
    }

    opts.positional.push_back(raw);
  }

  if (opts.provider && !opts.model) {
    opts.error = "--provider requires --model";
    return opts;
  }
  if (opts.api_key && !opts.model) {
    opts.error = "--api-key requires --model";
    return opts;
  }

  return opts;
}

McpAddOptions parse_mcp_add_args(const std::vector<std::string>& args) {
  McpAddOptions out;
  bool stop_opts = false;
  for (std::size_t i = 0; i < args.size(); ++i) {
    const std::string& raw = args[i];
    if (!stop_opts && raw == "--") {
      stop_opts = true;
      continue;
    }
    if (stop_opts) {
      if (out.command.empty()) out.command = raw;
      else out.args.push_back(raw);
      continue;
    }
    if (raw.starts_with('-') && raw != "-") {
      std::string flag = raw;
      std::optional<std::string> eq_val;
      if (raw.starts_with("--")) {
        const std::size_t eq = raw.find('=');
        if (eq != std::string::npos) {
          flag = raw.substr(0, eq);
          eq_val = raw.substr(eq + 1);
        }
      }
      auto take_val = [&](std::string& dst) -> bool {
        if (eq_val.has_value()) {
          dst = *eq_val;
          return true;
        }
        if (i + 1 >= args.size()) {
          out.error = "Missing value for " + flag;
          return false;
        }
        dst = args[++i];
        return true;
      };
      if (flag == "--type") {
        if (!take_val(out.type)) return out;
        continue;
      }
      if (flag == "--command") {
        if (!take_val(out.command)) return out;
        continue;
      }
      if (flag == "--url") {
        if (!take_val(out.url)) return out;
        continue;
      }
      if (flag == "--args") {
        std::string v;
        if (!take_val(v)) return out;
        for (const auto& item : split_csv(v)) out.args.push_back(item);
        continue;
      }
      if (flag == "--arg") {
        std::string v;
        if (!take_val(v)) return out;
        out.args.push_back(std::move(v));
        continue;
      }
      if (flag == "--env" || flag == "--header") {
        std::string v;
        if (!take_val(v)) return out;
        const std::size_t eq = v.find('=');
        if (eq == std::string::npos || eq == 0) {
          out.error = flag + " expects KEY=VALUE";
          return out;
        }
        const std::string k = v.substr(0, eq);
        const std::string val = v.substr(eq + 1);
        if (flag == "--env") out.env[k] = val;
        else out.headers[k] = val;
        continue;
      }
      if (flag == "--disabled") {
        if (eq_val.has_value()) {
          out.error = "Option does not take a value: " + flag;
          return out;
        }
        out.enabled = false;
        continue;
      }
      out.error = "Unknown option for mcp add: " + flag;
      return out;
    }
    if (out.name.empty()) out.name = raw;
    else out.error = "Unexpected argument for mcp add: " + raw;
    if (out.error) return out;
  }

  if (out.name.empty()) {
    out.error =
        "Usage: ep mcp add <name> [--type stdio|http] [--command <cmd> | --url <url>] [--args <csv>] [--env K=V] [--header K=V] [--disabled] [-- <cmd> [args...]]";
    return out;
  }
  if (out.type.empty()) {
    out.type = out.url.empty() ? "stdio" : "http";
  }
  if (out.type != "stdio" && out.type != "sse" && out.type != "http" && out.type != "streamable-http") {
    out.error = "Invalid MCP server type \"" + out.type + "\". Valid values: stdio, sse, http, streamable-http";
    return out;
  }
  if (out.type == "stdio" && out.command.empty()) {
    out.error = "stdio MCP server requires --command or -- <cmd>";
    return out;
  }
  if ((out.type == "sse" || out.type == "http" || out.type == "streamable-http") && out.url.empty()) {
    out.error = out.type + " MCP server requires --url";
    return out;
  }
  return out;
}

ExecutionMode resolve_execution_mode(const CliOptions& opts, bool stdin_tty, bool stdout_tty) {
  if (opts.mode == "rpc") return ExecutionMode::Rpc;
  if (opts.mode == "json") return ExecutionMode::Json;
  if (opts.mode == "text" || opts.print || !stdin_tty || !stdout_tty) return ExecutionMode::Print;
  return ExecutionMode::Interactive;
}

std::optional<std::string> detect_image_mime_type(const std::filesystem::path& p) {
  const std::string ext_s = to_lower_str(p.extension().string());
  if (ext_s == ".png") return "image/png";
  if (ext_s == ".jpg" || ext_s == ".jpeg") return "image/jpeg";
  if (ext_s == ".gif") return "image/gif";
  if (ext_s == ".webp") return "image/webp";
  if (ext_s == ".bmp") return "image/bmp";
  return std::nullopt;
}
