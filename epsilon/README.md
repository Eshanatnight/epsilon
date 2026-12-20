# Epsilon

Epsilon is a C++23 terminal coding agent ported from Pi for macOS and Linux, built with CMake and FTXUI using a namespace-free, functional C++23 architecture.

## Requirements

- CMake 3.24+
- C++23 compiler (Clang or GCC)
- `libcurl` (development headers/library)
- Optional: `rg` (ripgrep) for faster `grep` (falls back to C++ `<regex>`), `pwsh` for `powershell` tool, `gh` for `/share` gist upload, `agy` for Antigravity ACP (`--acp`)

Dependencies fetched automatically by CMake `FetchContent`:
- `nlohmann/json` (`v3.11.3`)
- `FTXUI` (`v5.0.0`)
- `doctest` (`v2.4.11`)
- `cpp-mcp` (`hkr04/cpp-mcp`)

## Build & Test

```bash
cmake -S epsilon -B epsilon/build -G Ninja
cmake --build epsilon/build -j8
ctest --test-dir epsilon/build --output-on-failure
```

## Usage

```bash
# Interactive FTXUI TUI (fullscreen by default)
./epsilon/build/epsilon
./epsilon/build/epsilon --tui-mode regular

# Antigravity over Agent Client Protocol (`agy acp --stdio`)
./epsilon/build/epsilon --acp

# Print, JSONL event stream, and RPC modes
./epsilon/build/epsilon -p "Explain this codebase"
./epsilon/build/epsilon --mode json "List files"
./epsilon/build/epsilon --mode rpc

# Attach files or images in initial prompt
./epsilon/build/epsilon @src/main.cpp "Review this file"

# Session management from CLI
./epsilon/build/epsilon --continue
./epsilon/build/epsilon --resume
./epsilon/build/epsilon --session <path|id>
./epsilon/build/epsilon --fork <path|id>
./epsilon/build/epsilon --export <session.jsonl> [output.html]

# Auth and MCP subcommands
./epsilon/build/epsilon auth <login|logout|check|print-api-key|print-bearer-token> [provider] [--api-key <key>]
./epsilon/build/epsilon mcp <list|add|remove|login|logout> [...]
```

### CLI Options

- **Models & Auth**: `--provider <name>`, `--model <pattern>` (supports `:<thinking>` suffix), `--api-key <key>`, `--thinking <off|minimal|low|medium|high|xhigh|max>`, `--models <patterns>`, `--list-models [search]`, `--acp`
- **Sessions**: `-c/--continue`, `-r/--resume`, `--session <path|id>`, `--session-id <id>`, `--fork <path|id>`, `--session-dir <dir>`, `--agent-dir <dir>` (default `~/.epsilon/agent`), `--no-session`, `-n/--name <name>`
- **Tools**: `-t/--tools <list>`, `-xt/--exclude-tools <list>`, `-nbt/--no-builtin-tools`, `-nt/--no-tools`, `--no-mcp`
- **Extensibility & Prompts**: `--skill <path>`, `-ns/--no-skills`, `--plugin <path>`, `--no-plugins`, `--prompt-template <path>`, `-np/--no-prompt-templates`, `--theme <path>`, `--use-theme <name>`, `-nc/--no-context-files`, `--system-prompt <text|path>`, `--append-system-prompt <text|path>`
- **Execution & Trust**: `--tui-mode <fullscreen|regular>`, `-a/--approve`, `-na/--no-approve`, `--offline`, `--verbose`, `-p/--print`, `--mode <text|json|rpc>`, `--export <input> [output]`, `-h/--help`, `-v/--version`

## Features

### Built-in Tools

- `read` — Read text files (with `offset`/`limit`, 2000-line / 50KB head truncation) and images (`jpg`, `png`, `gif`, `webp`, `bmp`)
- `write` — Write files with per-path serialization and automatic parent directory creation
- `edit` — Unique, non-overlapping exact block replacements (`edits[]`) preserving UTF-8 BOM and CRLF/LF line endings
- `bash`, `powershell` — Shell execution with timeout, cancellation, tail truncation (2000 lines / 50KB), and temp log spillover
- `grep`, `find`, `ls` — Content search, glob file search, and directory listing

### Interactive TUI & Rendering

- **Modes**: `fullscreen` (default) and `regular` (`--tui-mode regular`)
- **Rich FTXUI rendering** (`src/tui/render.{hpp,cpp}`):
  - Syntax-highlighted fenced code blocks, inline markdown, LaTeX math text rendering, and ASCII Mermaid diagram rendering
  - Timed/collapsible tool execution cards with diff highlighting and inline `!` / `!!` bash cards
  - Scrollbar & prompt-step scrolling, inline `@` / `/` autocomplete, searchable picker modals, and interactive project trust prompts
- **Clipboard & Images** (`src/core/clipboard.{hpp,cpp}`, `src/core/image.{hpp,cpp}`):
  - Cross-platform macOS and Linux (Wayland/X11/WSL) clipboard copy/paste (text and PNG images)
  - Image dimension detection, auto-resizing (`imagesAutoResize`), and Kitty / iTerm2 terminal image protocol formatting
- **Mid-run steering & queuing**: `Enter` submits or steers after current tool calls; `Alt+Enter` queues a follow-up; `Escape` aborts and restores queued messages to the editor; `Option+Up` (`Alt+Up`) dequeues to the editor
- **Editing & controls**: `Shift+Enter` for newline, `Ctrl+G` external `$EDITOR`, `Tab` for `@file` search and `/` command completion, `Ctrl+L` model picker, `Ctrl+P` cycle model, `Shift+Tab` cycle thinking level, `Ctrl+O` expand/collapse tool output, `Ctrl+T` toggle thinking blocks, `Ctrl+C` clear/exit, `Ctrl+D` exit

### Slash Commands

- **Sessions**: `/new`, `/resume`, `/name [name]`, `/fork`, `/clone`, `/import <path>`, `/export [path]`, `/share`, `/tree`, `/compact [instructions]`, `/session`
- **Models & Auth**: `/login <provider> <api_key>`, `/logout <provider>`, `/model [pattern]`, `/scoped-models [patterns...]`, `/thinking [level]`
- **Settings, Trust & UI**: `/settings`, `/theme`, `/trust`, `/copy`, `/hotkeys`, `/reload`, `/changelog`, `/bug`, `/help`, `/quit`
- **Extensibility & MCP**: `/mcp [reconnect|enable|disable <name>]`, `/skills`, `/skill:name [args]`

### Providers, Settings, Trust, Plugins, MCP & ACP

- **Providers**: Anthropic Messages, OpenAI Chat Completions, OpenAI Responses, Google Gemini (`auth.json`, `models.json`, `--api-key`, or `ANTHROPIC_API_KEY` / `OPENAI_API_KEY` / `GEMINI_API_KEY`)
- **Settings** (`src/core/settings.{hpp,cpp}`): Global and project `settings.json` supporting `defaultProvider`, `defaultModel`, `defaultThinkingLevel`, `modelThinkingLevels`, `thinkingBudgets`, `defaultTools`, `enabledModels`, `theme`, `steeringMode`, `followUpMode`, `transport`, `httpProxy`, `shellPath`, `shellCommandPrefix`, `retry`, `compaction`, `cacheWarming`, `tuiMode`, `hideThinkingBlock`, `treeFilterMode`, `sessionShareDestination`, `defaultProjectTrust`, `imagesAutoResize`, and `imagesBlock`
- **Project Trust** (`src/core/trust.{hpp,cpp}`): Gates project-local resources (skills, prompts, themes, MCP servers, plugins, settings) with persistent decisions (`ask` / `always` / `never`, `-a/--approve`, `-na/--no-approve`, `/trust`)
- **Agent Plugins** (`src/core/plugins.{hpp,cpp}`): Discovers plugin directories, merges plugin skills and MCP servers, and executes lifecycle `PluginHook` commands
- **MCP**: Stdio and Streamable HTTP servers (via `cpp-mcp` and `libcurl`) configured in `mcp.json`
- **ACP**: Spawns `agy acp --stdio` via `--acp`
- **Extensibility**: `SKILL.md` skills, `.md` prompt templates (`$1`, `$@`, `${1:-default}`, `${@:N:L}`), JSON themes (`dark`, `light`, `system`, and custom themes), and `keybindings.json`
