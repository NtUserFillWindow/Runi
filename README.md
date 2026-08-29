<div align="center">

# 🐾 RUNI

**A lightweight, local-first coding agent runtime built with C++20.**

![C++20](https://img.shields.io/badge/C%2B%2B-20-00599C?logo=cplusplus&logoColor=white)
![CMake](https://img.shields.io/badge/CMake-3.24%2B-064F8C?logo=cmake&logoColor=white)
![Version](https://img.shields.io/badge/version-0.3.0-7B68EE)
![Tests](https://img.shields.io/badge/tests-21%20passing-2EA44F)
![License](https://img.shields.io/badge/license-MIT-yellow)

[Features](#features) · [Scope](#scope) · [Build & Run](#build--run) · [Usage](#usage)

</div>

---

Runi brings a streaming model, structured tools, persistent sessions, and a full-screen terminal UI into one native executable. Configure an API key, base URL, and model, then run `runi` from any project directory to start working in that workspace.

## Features

- **Agent runtime** — streams text, reasoning, and tool calls; supports steering, follow-up prompts, cancellation, and parallel read-only tool execution.
- **Coding tools** — includes `read`, `bash`, `edit`, and `write` by default, with optional `powershell`, `grep`, `find`, and `ls`.
- **Persistent context** — stores tree-structured JSONL sessions with resume, branch, clone, naming, and compaction support.
- **Workspace resources** — discovers `AGENTS.md`, `CLAUDE.md`, skills, and prompt templates.
- **Terminal experience** — provides UTF-8 multiline editing, history, paste handling, resize support, streaming output, tool status, and cooperative `Ctrl+C` cancellation.
- **Model connectivity** — supports OpenAI Chat Completions-compatible and Anthropic Messages endpoints with incremental SSE parsing.
- **Protocol core** — includes strict message types, CBOR framing, request correlation, revision tracking, SQLite WAL persistence, and telemetry interfaces.

Large tool output is capped at 2,000 lines or 50 KiB to protect the model context.

## Scope

| Area | Current boundary |
|---|---|
| Workspace | Uses the launch directory by default; override it with `--cwd` |
| Configuration | Searches upward for the nearest `.env`; CLI options take precedence |
| Local state | Stores project sessions under `.runi/`; no global install directory is required |
| Interfaces | Full-screen TUI, line-oriented text, JSON events, and stdin/stdout RPC |
| Providers | OpenAI-compatible and Anthropic Messages APIs; live HTTP currently uses WinHTTP |
| Platform | Build, TUI, provider, and test paths are currently verified on Windows |
| Transport | Client/server protocol state machines are implemented; no public Socket/WebSocket service is included |
| Security | Tools inherit the host process permissions; Runi is not a process sandbox and should be used only in trusted workspaces |

## Build & Run

### Requirements

Windows 10/11, MSYS2 UCRT64 GCC with C++20 support, CMake 3.24+, Ninja, and SQLite3 development files from the same UCRT64 environment.

When building from PowerShell, place the MSYS2 `ucrt64\bin` directory before other compiler directories on `PATH`. You can also run the commands below from an MSYS2 UCRT64 shell.

### Debug build and tests

```powershell
git clone https://github.com/NorthSun1999/Runi.git
Set-Location Runi

cmake --preset default
cmake --build --preset default --parallel
ctest --preset default --output-on-failure
```

Build artifacts stay inside `build/default/`. The deterministic test suite does not require provider credentials.

### Configure a model

```powershell
Copy-Item .env.example .env
```

Set the three required values:

```dotenv
RUNI_API_KEY=your-api-key
RUNI_BASE_URL=https://your-openai-compatible-endpoint
RUNI_MODEL=your-model-name
```

Keep real credentials only in the Git-ignored `.env` file.

### Launch

```powershell
.\build\default\runi.exe
```

To use the short `runi` command without installing files outside the repository, add the build directory to `PATH` for the current terminal only:

```powershell
$env:Path = "$PWD\build\default;$env:Path"
runi
```

The temporary `PATH` change disappears when the terminal closes.

## Usage

```powershell
# Start the full-screen TUI in the current workspace
runi

# Continue the latest project session
runi --continue

# Run a one-shot task
runi --print "Summarize this repository"

# Emit machine-readable events
runi --mode json --print "Inspect the build system"

# Start stdin/stdout RPC mode
runi --mode rpc

# List all options and interactive commands
runi --help
```

Use `--tools`, `--exclude-tools`, or `--no-tools` to control tool access. Interactive commands include `/help`, `/compact`, `/tree`, `/branch`, `/thinking`, `/session`, `/context`, and `/exit`.

### Release build

```powershell
cmake --preset release
cmake --build --preset release --parallel
```

Release artifacts are written to `build/release/`.

## Project Layout

```text
apps/runi_cli/       CLI entry point
include/runi/agent/  Agent state machine and tool interfaces
include/runi/ai/     Message types, providers, and streaming APIs
include/runi/harness Coding tools, resources, and session orchestration
include/runi/tui/    Terminal input, state, rendering, and control
include/runi/protocol, client, server
                     Protocol messages, client/server state, and persistence
src/                 Implementations
tests/unit/          Deterministic unit and contract tests
```

## License

Runi is released under the MIT License.

---

<div align="center">

**Small runtime. Clear boundaries. Serious tools.**

</div>
