# Epsilon

Epsilon is a C++23 terminal coding agent ported from Pi for macOS and Linux, built with CMake and FTXUI.

## Requirements

- CMake 3.24+
- C++23 compiler (Clang or GCC)
- `libcurl` (development headers/library)
- Optional: `rg` (ripgrep) for faster `grep` (falls back to C++ `<regex>`), `pwsh` for `powershell` tool, `gh` for `/share` gist upload, `agy` for Antigravity ACP (`--acp`)

Dependencies fetched automatically by CMake `FetchContent`:
- `nlohmann/json` (`v3.11.3`)
- `FTXUI` (`v5.0.0`)
- `doctest` (`v2.4.11`)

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
./epsilon/build/epsilon --session <path>
./epsilon/build/epsilon --export <session.jsonl> [output.html]
```

## Features

### Built-in Tools

- `read` — Read text files (with `offset`/`limit`, 2000-line / 50KB head truncation) and images (`jpg`, `png`, `gif`, `webp`, `bmp`)
- `write` — Write files with per-path serialization and automatic parent directory creation
- `edit` — Unique, non-overlapping exact block replacements (`edits[]`) preserving UTF-8 BOM and CRLF/LF line endings
- `bash`, `powershell` — Shell execution with timeout, cancellation, tail truncation (2000 lines / 50KB), and temp log spillover
- `grep`, `find`, `ls` — Content search, glob file search, and directory listing

### Interactive TUI & Keybindings

- **Modes**: `fullscreen` (default) and `regular` (`--tui-mode regular`)
- **Mid-run steering & queuing**: `Enter` submits or steers after current tool calls; `Alt+Enter` queues a follow-up; `Escape` aborts and restores queued messages to the editor; `Option+Up` (`Alt+Up`) dequeues to the editor
- **Editing & navigation**: `Shift+Enter` for newline, `Ctrl+G` external `$EDITOR`, `Tab` for `@file` search and `/` command completion, `!cmd` (included in context) and `!!cmd` (excluded from context) inline shell, image file path attachment
- **Runtime controls**: `Ctrl+L` model picker, `Ctrl+P` cycle model, `Shift+Tab` cycle thinking level, `Ctrl+O` expand/collapse tool output, `Ctrl+T` toggle thinking blocks, `Ctrl+C` clear/exit, `Ctrl+D` exit

### Slash Commands

- Sessions: `/new`, `/resume`, `/name [name]`, `/fork`, `/clone`, `/import <path>`, `/export [path]`, `/share`, `/tree`, `/compact [instructions]`
- Models & Auth: `/login <provider> <api_key>`, `/logout <provider>`, `/model [pattern]`, `/scoped-models [patterns...]`, `/thinking [level]`
- Extensibility & MCP: `/mcp [reconnect|enable|disable <name>]`, `/skill:name [args]`, `/hotkeys`, `/reload`, `/help`, `/quit`

### Providers, MCP, ACP & Extensibility

- **Providers**: Anthropic Messages, OpenAI Chat Completions, OpenAI Responses, Google Gemini (`auth.json`, `models.json`, `--api-key`, or `ANTHROPIC_API_KEY` / `OPENAI_API_KEY` / `GEMINI_API_KEY`)
- **MCP**: Stdio and Streamable HTTP servers configured in `~/.pi/agent/mcp.json` and `.pi/mcp.json`
- **ACP**: Spawns `agy acp --stdio` via `--acp`
- **Extensibility**: `SKILL.md` skills, `.md` prompt templates (`$1`, `$@`, `${1:-default}`, `${@:N:L}`), JSON themes (`dark`, `light`, `system`, and custom themes), and `keybindings.json`
