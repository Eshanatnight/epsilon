<p align="center">
  <a href="https://pi.dev">
    <img alt="pi logo" src="https://pi.dev/logo-auto.svg" width="128">
  </a>
</p>
<p align="center">
  <a href="https://discord.com/invite/3cU7Bz4UPx"><img alt="Discord" src="https://img.shields.io/badge/discord-community-5865F2?style=flat-square&logo=discord&logoColor=white" /></a>
  <a href="https://www.npmjs.com/package/@earendil-works/pi-coding-agent"><img alt="npm" src="https://img.shields.io/npm/v/@earendil-works/pi-coding-agent?style=flat-square" /></a>
</p>

> New issues and PRs from new contributors are auto-closed by default. Maintainers review auto-closed issues daily. See [CONTRIBUTING.md](CONTRIBUTING.md).

# Pi

Pi is a minimal, extensible agent harness that you can make your own.

Adapt Pi to your workflows, not the other way around. Customize Pi with [extensions](packages/coding-agent/docs/extensions.md), [skills](packages/coding-agent/docs/skills.md), [prompt templates](packages/coding-agent/docs/prompt-templates.md), and [themes](packages/coding-agent/docs/themes.md). Bundle them as [Pi packages](packages/coding-agent/docs/packages.md) and share via npm or git.

Pi ships with powerful defaults but skips features like sub-agents and plan mode. Ask Pi to build what you want, or install a package that does it your way.

Use Pi [interactively](packages/coding-agent/docs/usage.md), automate it in [print or JSON mode](packages/coding-agent/docs/cli.md), control it over [RPC](packages/coding-agent/docs/rpc.md), or build apps with the [Pi TypeScript SDK](packages/coding-agent/docs/sdk.md). See [OpenClaw](https://github.com/OpenClaw/OpenClaw) for a real-world integration.

> This fork also adds **[Epsilon](epsilon/README.md)**, a C++23 terminal coding agent ported from Pi for macOS and Linux. See the [Epsilon](#epsilon) section below.

## Epsilon

Epsilon is a C++23 terminal coding agent ported from Pi for macOS and Linux, built with CMake and FTXUI using a namespace-free, functional C++23 architecture. Full details are also in [epsilon/README.md](epsilon/README.md).

### Requirements

- CMake 3.24+
- C++23 compiler (Clang or GCC)
- `libcurl` (development headers/library)
- Optional: `rg` (ripgrep) for faster `grep` (falls back to C++ `<regex>`), `fd` for faster `find` and `@file` search with `.gitignore` support, `pwsh` for `powershell` tool, `gh` for `/share` gist upload, `agy` for Antigravity ACP (`--agy-acp`), `claude-agent-acp` for Claude Code ACP (`--claude-acp`), `codex-acp` for Codex ACP (`--codex-acp`)

Dependencies fetched automatically by CMake `FetchContent`:
- `nlohmann/json` (`v3.11.3`)
- `FTXUI` (`v5.0.0`)
- `doctest` (`v2.4.11`)
- `cpp-mcp` (`hkr04/cpp-mcp`)

### Build & Test

```bash
cmake -S epsilon -B epsilon/build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build epsilon/build -j8
ctest --test-dir epsilon/build --output-on-failure
```

Release builds enable LTO by default (`-DEPSILON_LTO=ON`, `-DEPSILON_LTO_MODE=FAT|THIN`; `FAT` is the default and overrides Clang/AppleClang's default `-flto=thin` to `-flto=full`). Pass `-DEPSILON_LTO=OFF` to disable LTO or `-DCMAKE_BUILD_TYPE=Debug` for debug builds.

### Usage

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

#### CLI Options

- **Models & Auth**: `--provider <name>`, `--model <pattern>` (supports `:<thinking>` suffix), `--api-key <key>`, `--thinking <off|minimal|low|medium|high|xhigh|max>`, `--models <patterns>`, `--list-models [search]`, `--agy-acp`, `--claude-acp`, `--codex-acp`, `--acp-command <cmd>`
- **Sessions**: `-c/--continue`, `-r/--resume`, `--session <path|id>`, `--session-id <id>`, `--fork <path|id>`, `--session-dir <dir>`, `--agent-dir <dir>` (default `~/.epsilon/agent`), `--no-session`, `-n/--name <name>`
- **Tools**: `-t/--tools <list>`, `-xt/--exclude-tools <list>`, `-nbt/--no-builtin-tools`, `-nt/--no-tools`, `--no-mcp`
- **Extensibility & Prompts**: `--skill <path>`, `-ns/--no-skills`, `--plugin <path>`, `--no-plugins`, `--prompt-template <path>`, `-np/--no-prompt-templates`, `--theme <path>`, `--use-theme <name>`, `-nc/--no-context-files`, `--system-prompt <text|path>`, `--append-system-prompt <text|path>`
- **Execution & Trust**: `--tui-mode <fullscreen|regular>`, `-a/--approve`, `-na/--no-approve`, `--offline`, `--verbose`, `-p/--print`, `--mode <text|json|rpc>`, `--export <input> [output]`, `-h/--help`, `-v/--version`

### Features

#### Built-in Tools

- `read` — Streaming reads for text files (with `offset`/`limit`, 2000-line / 50KB head truncation without buffering full large files) and images (`jpg`, `png`, `gif`, `webp`, `bmp`)
- `write` — Write files with per-path serialization and automatic parent directory creation
- `edit` — Unique, non-overlapping exact block replacements (`edits[]`) preserving UTF-8 BOM and CRLF/LF line endings, returning multi-hunk unified diffs with context lines
- `bash`, `powershell` — Shell execution with timeout, cancellation, tail truncation (2000 lines / 50KB), and temp log spillover
- `grep`, `find`, `ls` — Content search (`rg` or C++ `<regex>`), glob file search (`fd` with `.gitignore` filtering fallback), and directory listing
- `ask_question` — Interactive single-select, multi-select, and free-text prompt panel in the TUI (also bridged over local HTTP MCP in ACP mode)
- `subagent`, `subagent_agents`, `subagent_status`, `subagent_wait`, `subagent_steer`, `subagent_resume`, `subagent_stop` — Async/foreground subagent delegation (`scout`, `worker`, `reviewer`, `oracle`, `delegate`, plus user/project `.md` agents) with `maxOutput` truncation, lifecycle artifacts (`output.md`, `events.jsonl`, `meta.json`), and session forking/sharing

#### Interactive TUI & Rendering

- **Modes**: `fullscreen` (default) and `regular` (`--tui-mode regular`)
- **Rich FTXUI rendering** (`epsilon/src/tui/render.{hpp,cpp}`):
  - Syntax-highlighted fenced code blocks, inline markdown with flexbox span wrapping, LaTeX math text rendering, and ASCII Mermaid diagram rendering
  - Pi-style File IO and tool execution cards with timing, multi-hunk line-numbered `+`/`-` before/after diffs (`...` hunk separators), collapsible output, aligned streaming output, truncated thinking previews, and inline `!` / `!!` bash cards
  - `/context` dot-matrix visualization with category breakdown (system prompt, context files, skills, tools, messages)
  - Real-time two-line footer showing session token stats, cache hit rate, context window usage (`?` before first usage report), and active model/thinking level
  - Scrollbar & prompt-step scrolling, drag-copy UX, inline `@` (`fd`/`.gitignore`) / `/` autocomplete, searchable picker modals, and interactive project trust prompts
- **Per-project prompt history** (`epsilon/src/core/session.{hpp,cpp}`): Persisted at `<agent_dir>/history/<encoded-cwd>.jsonl`
- **Clipboard & Images** (`epsilon/src/core/clipboard.{hpp,cpp}`, `epsilon/src/core/image.{hpp,cpp}`):
  - Cross-platform macOS and Linux (Wayland/X11/WSL) clipboard copy/paste (text and PNG images)
  - Image dimension detection, auto-resizing (`imagesAutoResize`), and live `/dev/tty` inline image passthrough for Kitty / iTerm2 terminals
- **Mid-run steering & queuing**: `Enter` submits or steers after current tool calls; `Alt+Enter` queues a follow-up; `Escape` aborts and restores queued messages to the editor; `Option+Up` (`Alt+Up`) dequeues to the editor
- **Editing & controls** (configurable via `keybindings.json`): `Shift+Enter` / `Ctrl+J` for newline, `Ctrl+G` external `$EDITOR`, `Ctrl+V` paste image, `Ctrl+X` copy message, `Tab` for `@file` search and `/` command completion, `Ctrl+L` model picker, `Ctrl+P` / `Shift+Ctrl+P` cycle model forward/reverse, `Shift+Tab` cycle thinking level, `Ctrl+O` expand/collapse tool output, `Ctrl+T` toggle thinking blocks, `Ctrl+Z` suspend, `Ctrl+C` clear/exit, `Ctrl+D` exit

#### Slash Commands

- **Sessions**: `/new`, `/resume`, `/name [name]`, `/fork`, `/clone`, `/import <path>`, `/export [path]`, `/share`, `/tree`, `/compact [instructions]`, `/context`, `/session`
- **Models & Auth**: `/login <provider> <api_key>`, `/logout <provider>`, `/model [pattern]`, `/scoped-models [patterns...]`, `/thinking [level]`
- **Settings, Trust & UI**: `/settings`, `/theme`, `/trust`, `/copy`, `/hotkeys`, `/reload`, `/changelog`, `/bug`, `/help`, `/quit`
- **Extensibility & MCP**: `/mcp [reconnect|enable|disable <name>]`, `/skills`, `/skill:name [args]`

#### Providers, Settings, Trust, Plugins, MCP & ACP

- **Providers & Auth**: Anthropic Messages, OpenAI Chat Completions, OpenAI Responses, Azure OpenAI Responses, OpenAI Codex Responses, Mistral Conversations, Google Gemini, Google Vertex, Google Gemini CLI, and AWS Bedrock Converse (`auth.json` with `flock` locking, OAuth PKCE login with token refresh, `models.json`, `--api-key`, or provider env vars), plus virtual model routing (`pi-virtual`)
- **Transport, Caching & Real-time Usage**: SSE plus WebSocket (`websocket` / `websocket-cached`) transport for OpenAI/Azure Responses, background cache-warming timer (`cacheWarming`), and live streaming `usage_update` tracking for footer metrics and compaction
- **Settings** (`epsilon/src/core/settings.{hpp,cpp}`): Global and project `settings.json` supporting `defaultProvider`, `defaultModel`, `defaultThinkingLevel`, `modelThinkingLevels`, `thinkingBudgets`, `defaultTools`, `enabledModels`, `theme`, `steeringMode`, `followUpMode`, `transport`, `httpProxy`, `shellPath`, `shellCommandPrefix`, `retry`, `compaction`, `cacheWarming`, `tuiMode`, `hideThinkingBlock`, `treeFilterMode`, `sessionShareDestination` (`gist` or `radius` via `PI_RADIUS_TOKEN` / `RADIUS_TOKEN`), `defaultProjectTrust`, `imagesAutoResize`, and `imagesBlock`
- **Project Trust** (`epsilon/src/core/trust.{hpp,cpp}`): Gates project-local resources (skills, prompts, themes, MCP servers, plugins, settings) with persistent decisions (`ask` / `always` / `never`, `-a/--approve`, `-na/--no-approve`, `/trust`)
- **Agent Plugins** (`epsilon/src/core/plugins.{hpp,cpp}`): Discovers plugin directories, merges plugin skills and MCP servers, and executes lifecycle `PluginHook` commands
- **MCP**: Stdio and Streamable HTTP servers (via `cpp-mcp` and `libcurl`) configured in `mcp.json`, with OAuth token refresh, exposure modes (`deferred`, `hidden`, `codemode`), `tool_search`, and resource tools (`list_mcp_resources`, `list_mcp_resource_templates`, `read_mcp_resource`)
- **ACP**: Spawns `agy acp --stdio` via `--agy-acp`, `@agentclientprotocol/claude-agent-acp` via `--claude-acp`, or `@agentclientprotocol/codex-acp` via `--codex-acp` with session model discovery/switching, `usage_update` reporting, and native Epsilon tool bridging over local HTTP MCP
- **Extensibility**: `SKILL.md` skills, `.md` prompt templates (`$1`, `$@`, `${1:-default}`, `${@:N:L}`), JSON themes (`dark`, `light`, `system`, and custom themes), and `keybindings.json`

## Getting started

Install the command-line interface:

```bash
curl -fsSL https://pi.dev/install.sh | sh
```

On Windows:

```shell
powershell -c "irm https://pi.dev/install.ps1 | iex"
```

The installer pins all dependencies and updates Pi with `pi update`. Alternatively, install directly with npm, which does not pin transitive dependencies:

```bash
npm install -g --ignore-scripts @earendil-works/pi-coding-agent
```

Pi requires Node.js 22.19 or newer. The macOS, Linux, and Windows installers can install it if needed. Pi does not require dependency lifecycle scripts for a normal npm installation.

Start Pi in the directory where you want it to work:

```bash
cd /path/to/project
pi
```

For a built-in AI provider, run `/login` inside Pi to connect a subscription or API key. Then give Pi a task.

See the [documentation](https://pi.dev/docs/latest) for full setup and usage instructions, or [visit pi.dev](https://pi.dev) for demos.

## Run with Nix

```bash
nix run github:earendil-works/pi/stable
```

`stable` points at the latest release. Install it with `nix profile add github:earendil-works/pi/stable` and update with `nix profile upgrade pi`. Use a release tag such as `github:earendil-works/pi/v1.0.0` to pin a version, or `github:earendil-works/pi` for unreleased changes on `main`. Nix builds Pi from source.

Supports ARM64 and x86-64 on Linux and macOS. Use `nix build .` or `nix run .` to build or run your checkout.

Nix builds are offline, so the bundled model data comes from a pi.dev model catalog revision pinned in `nix/model-catalog.json`. At runtime, Pi still overlays newer catalog data from pi.dev as usual. The Nix workflow replaces the pin on `main` when it no longer matches the checkout, for example after a provider is added or gains a new model type. To refresh it by hand:

```bash
npm run update:model-catalog-pin
```

## Packages

This monorepo contains the Pi CLI and its supporting libraries.

| Package | Description |
|---------|-------------|
| **[@earendil-works/chord](packages/chord)** | Object runtime for apps across processes: contracts, documents, a store, links, plugins with hot reload, HTTP, workers, web and terminal clients |
| **[@earendil-works/pi-telemetry](packages/telemetry)** | Vendor-neutral telemetry contracts, reference adapter, conformance tests, and typed schemas |
| **[@earendil-works/pi-ai](packages/ai)** | Unified multi-provider LLM API (OpenAI, Anthropic, Google, etc.) |
| **[@earendil-works/pi-durable](packages/durable)** | Durable conversation, task, and document runtime |
| **[@earendil-works/pi-agent-core](packages/agent)** | Agent runtime with tool calling and state management |
| **[@earendil-works/pi-coding-agent](packages/coding-agent)** | Interactive coding agent CLI |
| **[@earendil-works/pi-tui](packages/tui)** | Terminal UI library with differential rendering |

This fork also includes **[epsilon](epsilon)**, a C++23 terminal coding agent ported from Pi (macOS and Linux, built with CMake and FTXUI).

For Slack/chat automation and workflows see [earendil-works/pi-chat](https://github.com/earendil-works/pi-chat).

## Permissions & Containerization

Pi does not include a built-in permission system for restricting filesystem, process, network, or credential access. By default, it runs with the permissions of the user and process that launched it.

If you need stronger boundaries, containerize or sandbox Pi. See [packages/coding-agent/docs/containerization.md](packages/coding-agent/docs/containerization.md) for three patterns:

- **Gondolin extension**: keep `pi` and provider auth on the host while routing built-in tools and `!` commands into a local Linux micro-VM.
- **Plain Docker**: run the whole `pi` process in a local container for simple isolation.
- **OpenShell**: run the whole `pi` process in a policy-controlled sandbox.

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md) for contribution guidelines and [AGENTS.md](AGENTS.md) for project-specific rules (for both humans and agents).  Longer term plans for Pi can also be found in [RFCs](https://rfc.earendil.com/keyword/pi).

## Development

```bash
npm install --ignore-scripts  # Install all dependencies without running lifecycle scripts
npm run build         # Refresh model data, then build all packages
npm run build:offline # Rebuild using existing model data without network access
npm run check         # Lint, format, and type check
./test.sh            # Run tests (skips LLM-dependent tests without API keys)
./pi-test.sh         # Run pi from sources (can be run from any directory)
```

### Using local packages outside the monorepo

Build every public package into one coherent local artifact set:

```bash
npm run pack:packages -- --out .artifacts/pi-packages
```

This refreshes model data before building `pi-ai`. To avoid network access when
model data is already hydrated, pass `--offline-model-data`.

Then configure an external project to consume one package and resolve all of
its Pi dependencies from the same artifact set. npm is the default:

```bash
node scripts/use-local-packages.mjs \
  --manifest .artifacts/pi-packages/manifest.json \
  --consumer ../my-project \
  --package @earendil-works/pi-durable \
  --package @earendil-works/pi-agent-core
cd ../my-project
npm install --ignore-scripts
```

For a pnpm project, point `--consumer` at the workspace root:

```bash
node scripts/use-local-packages.mjs \
  --manifest .artifacts/pi-packages/manifest.json \
  --consumer ../my-project \
  --package @earendil-works/pi-agent-core \
  --package-manager pnpm
cd ../my-project
pnpm install --ignore-scripts
```

Repeat `--package` for each direct dependency. The command updates the
consumer's `package.json` with content-addressed local `file:` references. It
writes transitive overrides to `package.json` for npm or `pnpm-workspace.yaml`
for pnpm. Keep the artifact directory available while installing or updating
the consumer. Re-run both commands after changing Pi source.

## Building standalone binaries from release source

GitHub releases include a versioned source archive covered by the release's `SHA256SUMS` file. Extract it and run the same build script used for the official standalone binaries:

```bash
VERSION="<release-version>"
tar -xzf "pi-${VERSION}-source.tar.gz"
cd "pi-${VERSION}"
./scripts/build-binaries.sh --offline-model-data --platform linux-x64 --out "$PWD/out"
```

The archive includes release model data and native prebuilds. `--offline-model-data` uses that model data without refreshing provider catalogs. The script installs dependencies and builds the executable with its runtime assets; pass `--skip-install` if dependencies are already provided.

## Supply-chain hardening

We treat npm dependency changes as reviewed code changes.

- Direct external dependencies are pinned to exact versions. Internal workspace packages remain version-ranged.
- `.npmrc` sets `save-exact=true` and `min-release-age=2` to avoid same-day dependency releases during npm resolution.
- `package-lock.json` is the dependency ground truth. Pre-commit blocks accidental lockfile commits unless `PI_ALLOW_LOCKFILE_CHANGE=1` is set.
- `npm run check` verifies pinned direct deps, native TypeScript import compatibility, and the generated coding-agent install lock.
- The pi.dev installer installs from `packages/coding-agent/install-lock/`, generated from the root lockfile, to pin transitive deps. The npm package does not pin transitive deps.
- Local release smoke tests and npm publication use the same tarball packer; npm publishes the validated tarballs rather than repacking workspace directories.
- Local release installs, documented npm installs, and `pi update --self` use `--ignore-scripts` where supported.
- CI installs with `npm ci --ignore-scripts`, and a scheduled GitHub workflow runs `npm audit --omit=dev` plus `npm audit signatures --omit=dev`.
- Install lock generation has an explicit allowlist for dependency lifecycle scripts; new lifecycle-script deps fail checks until reviewed.

## Share your OSS coding agent sessions

If you use Pi or other coding agents for open source work, please share your sessions.

Public OSS session data helps improve coding agents with real-world tasks, tool use, failures, and fixes instead of toy benchmarks.

For the full explanation, see [this post on X](https://x.com/badlogicgames/status/2037811643774652911).

To publish sessions, use [`badlogic/pi-share-hf`](https://github.com/badlogic/pi-share-hf). Read its README.md for setup instructions. All you need is a Hugging Face account, the Hugging Face CLI, and `pi-share-hf`.

You can also watch [this video](https://x.com/badlogicgames/status/2041151967695634619), where I show how I publish my `pi-mono` sessions.

I regularly publish my own `pi-mono` work sessions here:

- [badlogicgames/pi-mono on Hugging Face](https://huggingface.co/datasets/badlogicgames/pi-mono)

## License

MIT — see [LICENSE](LICENSE).

- Pi and upstream packages: Copyright (c) 2026 Earendil Inc.
- Epsilon and fork modifications: Copyright (c) 2026 Eshan Chatterjee (see also [epsilon/LICENSE](epsilon/LICENSE))

### Forks and the Google AI Ultra plan sign-in

pi's Google AI Ultra plan sign-in uses a Google OAuth client that Google approved for pi only (`PI_GOOGLE_AI_ULTRA_CLIENT` in [`packages/coding-agent/src/core/client-identity.ts`](packages/coding-agent/src/core/client-identity.ts)). Forks and other apps built on pi's packages must register their own Google OAuth client and replace pi's. `@earendil-works/pi-ai` ships no client; see "OAuth Providers" in [`packages/ai/README.md`](packages/ai/README.md#oauth-providers).

<p align="center">
  <a href="https://pi.dev">pi.dev</a> domain graciously donated by
  <br /><br />
  <a href="https://exe.dev"><img src="packages/coding-agent/docs/images/exy.png" alt="Exy mascot" width="48" /><br />exe.dev</a>
</p>
