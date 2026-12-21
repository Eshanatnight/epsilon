# Epsilon

Epsilon is a C++23 terminal coding agent ported from Pi for macOS and Linux, built with CMake and FTXUI using a namespace-free, functional C++23 architecture.

## Requirements

- CMake 3.24+
- C++23 compiler: GCC 14+ on Linux; Clang with C++23 `std::expected` support on macOS
- `libcurl` (development headers/library)
- Optional: `rg` (ripgrep) for faster `grep` (falls back to C++ `<regex>`), `fd` for faster `find` and `@file` search with `.gitignore` support, `pwsh` for `powershell` tool, `gh` for `/share` gist upload, `agy` for Antigravity ACP (`--agy-acp`), `claude-agent-acp` for Claude Code ACP (`--claude-acp`), `codex-acp` for Codex ACP (`--codex-acp`)

Dependencies fetched automatically by CMake `FetchContent`:
- `nlohmann/json` (`v3.11.3`)
- `FTXUI` (`v5.0.0`)
- `doctest` (`v2.4.11`)
- `cpp-mcp` (`hkr04/cpp-mcp`)

## Build & Test

```bash
cmake -S epsilon -B epsilon/build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build epsilon/build -j8
ctest --test-dir epsilon/build --output-on-failure
```

Release builds enable LTO by default (`-DEPSILON_LTO=ON`, `-DEPSILON_LTO_MODE=FAT|THIN`; `FAT` is the default and overrides Clang/AppleClang's default `-flto=thin` to `-flto=full`). Pass `-DEPSILON_LTO=OFF` to disable LTO or `-DCMAKE_BUILD_TYPE=Debug` for debug builds.

## Usage

```bash
# Interactive FTXUI TUI (fullscreen by default)
./epsilon/build/ep
./epsilon/build/ep --tui-mode regular

# Antigravity, Claude Code, or Codex over Agent Client Protocol
./epsilon/build/ep --agy-acp
./epsilon/build/ep --claude-acp
./epsilon/build/ep --codex-acp

# Print, JSONL event stream, and RPC modes
./epsilon/build/ep -p "Explain this codebase"
./epsilon/build/ep --mode json "List files"
./epsilon/build/ep --mode rpc

# Attach files or images in initial prompt
./epsilon/build/ep @src/main.cpp "Review this file"

# Session management from CLI
./epsilon/build/ep --continue
./epsilon/build/ep --resume
./epsilon/build/ep --session <path|id>
./epsilon/build/ep --fork <path|id>
./epsilon/build/ep --export <session.jsonl> [output.html]

# Auth and MCP subcommands
./epsilon/build/ep auth <login|logout|check|print-api-key|print-bearer-token> [provider] [--api-key <key>]
./epsilon/build/ep mcp <list|add|remove|login|logout> [...]
```

### CLI Options

- **Models & Auth**: `--provider <name>`, `--model <pattern>` (supports `:<thinking>` suffix), `--api-key <key>`, `--thinking <off|minimal|low|medium|high|xhigh|max>`, `--models <patterns>`, `--list-models [search]`, `--agy-acp`, `--claude-acp`, `--codex-acp`, `--acp-command <cmd>`
- **Sessions**: `-c/--continue`, `-r/--resume`, `--session <path|id>`, `--session-id <id>`, `--fork <path|id>`, `--session-dir <dir>`, `--agent-dir <dir>` (default `~/.epsilon/agent`), `--no-session`, `-n/--name <name>`
- **Tools**: `-t/--tools <list>`, `-xt/--exclude-tools <list>`, `-nbt/--no-builtin-tools`, `-nt/--no-tools`, `--no-mcp`
- **Extensibility & Prompts**: `--skill <path>`, `-ns/--no-skills`, `--plugin <path>`, `--no-plugins`, `--prompt-template <path>`, `-np/--no-prompt-templates`, `--theme <path>`, `--use-theme <name>`, `-nc/--no-context-files`, `--system-prompt <text|path>`, `--append-system-prompt <text|path>`
- **Execution & Trust**: `--tui-mode <fullscreen|regular>`, `-a/--approve`, `-na/--no-approve`, `--offline`, `--verbose`, `-p/--print`, `--mode <text|json|rpc>`, `--export <input> [output]`, `-h/--help`, `-v/--version`

## Features

### Built-in Tools

- `read` — Streaming reads for text files (with `offset`/`limit`, 2000-line / 50KB head truncation without buffering full large files) and images (`jpg`, `png`, `gif`, `webp`, `bmp`)
- `write` — Write files with per-path serialization and automatic parent directory creation
- `edit` — Unique, non-overlapping exact block replacements (`edits[]`) preserving UTF-8 BOM and CRLF/LF line endings, returning multi-hunk unified diffs with context lines
- `bash`, `powershell` — Shell execution with timeout, cancellation, tail truncation (2000 lines / 50KB), and temp log spillover
- `grep`, `find`, `ls` — Content search (`rg` or C++ `<regex>`), glob file search (`fd` with `.gitignore` filtering fallback), and directory listing
- `ask_question` — Interactive single-select, multi-select, and free-text prompt panel in the TUI (also bridged over local HTTP MCP in ACP mode)
- `subagent`, `subagent_agents`, `subagent_status`, `subagent_wait`, `subagent_steer`, `subagent_resume`, `subagent_stop` — Async/foreground subagent delegation (`scout`, `worker`, `reviewer`, `oracle`, `delegate`, plus user/project `.md` agents) with `maxOutput` truncation, lifecycle artifacts (`output.md`, `events.jsonl`, `meta.json`), and session forking/sharing

### Interactive TUI & Rendering

- **Modes**: `fullscreen` (default) and `regular` (`--tui-mode regular`)
- **Rich FTXUI rendering** (`src/tui/render.{hpp,cpp}`):
  - Syntax-highlighted fenced code blocks, inline markdown with flexbox span wrapping, LaTeX math text rendering, and ASCII Mermaid diagram rendering
  - Pi-style File IO and tool execution cards with timing, multi-hunk line-numbered `+`/`-` before/after diffs (`...` hunk separators), collapsible output, aligned streaming output, truncated thinking previews, and inline `!` / `!!` bash cards
  - `/context` dot-matrix visualization with category breakdown (system prompt, context files, skills, tools, messages)
  - Real-time two-line footer showing session token stats, cache hit rate, context window usage (`?` before first usage report), and active model/thinking level
  - Scrollbar & prompt-step scrolling, drag-copy UX, inline `@` (`fd`/`.gitignore`) / `/` autocomplete, searchable picker modals, and interactive project trust prompts
- **Per-project prompt history** (`src/core/session.{hpp,cpp}`): Persisted at `<agent_dir>/history/<encoded-cwd>.jsonl`
- **Clipboard & Images** (`src/core/clipboard.{hpp,cpp}`, `src/core/image.{hpp,cpp}`):
  - Cross-platform macOS and Linux (Wayland/X11/WSL) clipboard copy/paste (text and PNG images)
  - Image dimension detection, auto-resizing (`imagesAutoResize`), and live `/dev/tty` inline image passthrough for Kitty / iTerm2 terminals
- **Mid-run steering & queuing**: `Enter` submits or steers after current tool calls; `Alt+Enter` queues a follow-up; `Escape` aborts and restores queued messages to the editor; `Option+Up` (`Alt+Up`) dequeues to the editor
- **Editing & controls** (configurable via `keybindings.json`): `Shift+Enter` / `Ctrl+J` for newline, `Ctrl+G` external `$EDITOR`, `Ctrl+V` paste image, `Ctrl+X` copy message, `Tab` for `@file` search and `/` command completion, `Ctrl+L` model picker, `Ctrl+P` / `Shift+Ctrl+P` cycle model forward/reverse, `Shift+Tab` cycle thinking level, `Ctrl+O` expand/collapse tool output, `Ctrl+T` toggle thinking blocks, `Ctrl+Z` suspend, `Ctrl+C` clear/exit, `Ctrl+D` exit

### Slash Commands

- **Sessions**: `/new`, `/resume`, `/name [name]`, `/fork`, `/clone`, `/import <path>`, `/export [path]`, `/share`, `/tree`, `/compact [instructions]`, `/context`, `/session`
- **Models & Auth**: `/login <provider> <api_key>`, `/logout <provider>`, `/model [pattern]`, `/scoped-models [patterns...]`, `/thinking [level]`
- **Settings, Trust & UI**: `/settings`, `/theme`, `/trust`, `/copy`, `/hotkeys`, `/reload`, `/changelog`, `/bug`, `/help`, `/quit`
- **Extensibility & MCP**: `/mcp [reconnect|enable|disable <name>]`, `/skills`, `/skill:name [args]`

### Providers, Settings, Trust, Plugins, MCP & ACP

- **Providers & Auth**: Anthropic Messages, OpenAI Chat Completions, OpenAI Responses, Azure OpenAI Responses, OpenAI Codex Responses, Mistral Conversations, Google Gemini, Google Vertex, Google Gemini CLI, and AWS Bedrock Converse (`auth.json` with `flock` locking, OAuth PKCE login with token refresh, `models.json`, `--api-key`, or provider env vars), plus virtual model routing (`pi-virtual`)
- **Transport, Caching & Real-time Usage**: SSE plus WebSocket (`websocket` / `websocket-cached`) transport for OpenAI/Azure Responses, background cache-warming timer (`cacheWarming`), and live streaming `usage_update` tracking for footer metrics and compaction
- **Settings** (`src/core/settings.{hpp,cpp}`): Global and project `settings.json` supporting `defaultProvider`, `defaultModel`, `defaultThinkingLevel`, `modelThinkingLevels`, `thinkingBudgets`, `defaultTools`, `enabledModels`, `theme`, `steeringMode`, `followUpMode`, `transport`, `httpProxy`, `shellPath`, `shellCommandPrefix`, `retry`, `compaction`, `cacheWarming`, `tuiMode`, `hideThinkingBlock`, `treeFilterMode`, `sessionShareDestination` (`gist` or `radius` via `PI_RADIUS_TOKEN` / `RADIUS_TOKEN`), `defaultProjectTrust`, `imagesAutoResize`, and `imagesBlock`
- **Project Trust** (`src/core/trust.{hpp,cpp}`): Gates project-local resources (skills, prompts, themes, MCP servers, plugins, settings) with persistent decisions (`ask` / `always` / `never`, `-a/--approve`, `-na/--no-approve`, `/trust`)
- **Agent Plugins** (`src/core/plugins.{hpp,cpp}`): Discovers plugin directories, merges plugin skills and MCP servers, and executes lifecycle `PluginHook` commands
- **MCP**: Stdio and Streamable HTTP servers (via `cpp-mcp` and `libcurl`) configured in `mcp.json`, with OAuth token refresh, exposure modes (`deferred`, `hidden`, `codemode`), `tool_search`, and resource tools (`list_mcp_resources`, `list_mcp_resource_templates`, `read_mcp_resource`)
- **ACP**: Spawns `agy acp --stdio` via `--agy-acp`, `@agentclientprotocol/claude-agent-acp` via `--claude-acp`, or `@agentclientprotocol/codex-acp` via `--codex-acp` with session model discovery/switching, `usage_update` reporting, and native Epsilon tool bridging over local HTTP MCP
- **Extensibility**: `SKILL.md` skills, `.md` prompt templates (`$1`, `$@`, `${1:-default}`, `${@:N:L}`), JSON themes (`dark`, `light`, `system`, and custom themes), and `keybindings.json`
