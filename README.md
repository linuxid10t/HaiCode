# HaiCode

A native coding-agent app for **Haiku R1** — a native GUI (BeAPI) frontend backed
by a C++20 agentic loop. Talks to Anthropic and OpenAI-compatible providers, runs
tools with per-action permissions, and persists every session to SQLite.

> Status: 1.0 release candidate. The 1.0 feature work is complete and the
> full test suite passes, and the package installs and launches on a clean
> system. The remaining release step is tagging the release and recording its
> archive checksum in the recipe (see [release tasks](RELEASE_1.0_TASKS.md)).
> Built and tested on Haiku R1~beta6 / development tip.

## Features

- **Agentic loop** — a renewable 50-step tool budget per turn (configurable per
  agent, with a hard ceiling), and atomic interruption between steps.
- **Twenty-two built-in tools** — `bash`, `read`, `write`, `edit`, `glob`, `grep`,
  `ls`, `find`, `symbols`, `diff`, `git`, `process`, `external_terminal`,
  `todo_write`, `ask_user`, `propose_plan`, `discard_plan`, `write_agents_md`,
  `screenshot`, `web_search`, `web_extract`, `date_time` — with safe argument handling
  and bounded output; tools that spawn commands share one cancellable subprocess runner.
- **Complete tool exchanges** — denied, interrupted, or plan-stopped batches
  persist an explicit failed result for each skipped call, so provider context
  never drifts from the stored transcript. See
  [Sessions](docs/sessions.md#tool-exchange-integrity).
- **Prompts while running** — submit another prompt mid-turn; it queues per
  session and runs FIFO when the current tool exchange completes. `/retry` re-runs
  the last turn. See [Sessions](docs/sessions.md#prompts-while-running).
- **Native GUI** — `haicode-gui`, a Haiku BeAPI frontend with a streaming markdown
  transcript, session sidebar, plan review, permissions center, and model database.
  Failures show as a categorized summary with a next step (authentication,
  connection, context window, database, budget…) — never the raw provider error,
  which can echo request data. Labels go through `B_TRANSLATE` with per-class
  contexts; catalogs are collected and linked by the build.
- **Guided first run** — with no usable provider configured, a skippable setup
  window picks the provider type (default base URL prefilled), takes the key, tests
  the connection with a model-list request (never a paid generation), and lists the
  discovered models or per-type suggestions, with a manual model id always accepted.
  It reopens from Settings → Providers → Run setup. Environment credentials,
  keyless local endpoints, and a signed-in ChatGPT provider count as configured.
- **Multi-provider** — any number of Anthropic and OpenAI-compatible endpoints
  (proxies, Ollama, vLLM, OpenRouter, LM Studio, llama.cpp) plus a ChatGPT/Codex
  sign-in, with message-format translation between them.
- **Permissions** — layered rules per session with a structured approval flow, a
  Permissions center, and an inspector that explains why any operation was allowed
  or denied. Details in [Permissions](docs/permissions.md).
- **SQLite session history** — every prompt, assistant message, tool call, and tool
  result is stored and reloadable, with checkpoint-based auto-compaction so long
  sessions keep running. File → Export Session writes a session as Markdown or
  versioned JSON (attachments as placeholders, never their bytes); the backup and
  restore procedure for `sessions.db` is documented too. Details in
  [Sessions](docs/sessions.md).
- **Project + global config** — global config in
  `B_USER_SETTINGS_DIRECTORY/haicode/config.json`, project config in
  `<project>/.haicode/config.json`, with a trust boundary for checked-in configs.
  Details in [Configuration](docs/configuration.md).

## Prerequisites

### Required Haiku packages

| Package | What it provides | Used by |
|---------|------------------|---------|
| `haiku_devel` | BeAPI headers (`os/`, incl. `Tracker`), `libbe`, `libroot`, `libtracker` | `lib`, `gui` |
| `nlohmann_json` | `nlohmann/json.hpp` (header-only) | `lib`, `gui` (config, provider payloads, events) |
| `sqlite_devel` | `sqlite3.h` + `libsqlite3` | `lib` (session persistence) |
| `curl_devel` | `curl/curl.h` + `libcurl` | `lib` (LLM HTTP) |
| `openssl3_devel` | `openssl/sha.h` + `libcrypto` | `lib` (ChatGPT OAuth PKCE flow) |
| `cmake` | build configuration | all |
| `make` | build runner | all |

The compiler itself (`gcc`/`g++`, gcc13) ships with the base Haiku install, so no
separate package is needed for it. `haiku_devel` is the single source of the BeAPI
headers and the `be`, `root`, and `tracker` libraries — there is no separate
`tracker_devel`.

Install everything in one line:

```bash
pkgman install haiku_devel nlohmann_json sqlite_devel curl_devel openssl3_devel cmake make
```

### Optional

| Package | Why |
|---------|-----|
| `git` | the built-in `git` tool wraps it; only needed if you want in-app git operations |
| `noto_emoji` | real emoji state glyphs (💡💬🔧) in the status strip, drawn monochrome through a directly-loaded NotoEmoji. Without it the strip uses BMP symbols (✓ ✢ ▶ ⚙ ✎). Emoji inside model output in the transcript renders as boxes either way — native Haiku views don't draw astral-plane characters through the normal font stack. |

### API credentials

You'll also need API credentials. The default providers read from the environment,
but you can configure any number of Anthropic and OpenAI-compatible endpoints in
`config.json`:

```bash
export ANTHROPIC_API_KEY=sk-...     # for the default Anthropic provider
export OPENAI_API_KEY=sk-...        # for the default OpenAI provider
```

## Build

```bash
# Configure (only needed once)
cmake -B build -S .

# Build everything (one job per available CPU)
make -C build -j$(nproc)

# Run the test suite
ctest --test-dir build --output-on-failure

# Or build targets individually
make -C build haicode-gui
make -C build test_db
```

**Known Haiku loopback issue:** `test_http_client` and `test_web_tools` can
intermittently report connection failures or empty responses. Similar failures
have occurred outside HaiCode with stock `curl` and Python sockets (a client
`connect()` succeeding while the listener never sees the connection). The exact
cause is unresolved. Run `ctest --test-dir build --rerun-failed --output-on-failure`
once and investigate persistent failures rather than assuming they are external.

The build type defaults to `RelWithDebInfo` when none is specified.

`-j$(nproc)` sizes the job count to the CPUs actually available to the process
instead of a hardcoded number. `nproc` ships with the base-image `coreutils`
package; on an image without it, `sysinfo -cpu | grep -c 'CPU #'` gives the same
number from the kernel (`make -C build -j$(sysinfo -cpu | grep -c 'CPU #')`).
Avoid a bare `-j` — with no value GNU Make starts an unbounded number of jobs.

### Hybrid (x86_gcc2) systems

On a hybrid Haiku image (gcc2 primary + GCC4+ secondary), HaiCode must be built
with the **secondary-arch** toolchain — it requires C++20, which gcc2 (GCC 2.95.3)
cannot provide. The configure step detects this and aborts with a clear message if
you invoke it under the wrong compiler:

```
CMake Error: This compiler does not support C++20. ...
```

Activate the secondary arch first:

```bash
setarch x86         # 32-bit (subdir: /boot/system/lib/x86)
# or, for x86_64: ensure /boot/system/bin/x86_64 is on PATH
cmake -B build -S .
make -C build -j$(nproc)
```

CMake reads the compiler's target macros to derive the arch and prepends the
matching `/lib/<arch>` subdirectory to the library search path, so the
correct-ABI `libsqlite3.so`, `libcurl.so`, etc. are linked automatically. On a pure
single-arch system (no `<arch>` subdirs) the flat paths are used — no special action
is needed.

## Run

For installation and `.hpkg` builds see [Packaging](packaging/haiku/README.md).
Edit → Copy / Select All targets the text view you last clicked (the focused
one if none), so the transcript can be selected without first dragging a
selection. Select All in an empty view, such as a fresh prompt, targets the
transcript. Help opens the local
README or About dialog. On normal quit the main window saves its frame in the
global configuration; startup fits it to the current screen.

```bash
./build/gui/haicode-gui --version           # prints the version without opening a window
./build/gui/haicode-gui [/path/to/project]   # GUI (BeAPI)
./build/lib/test_db                          # Database smoke test
```

If no project directory is given, the GUI opens the last-used project from global
config.

**Single instance.** The app signature (`application/x-vnd.haicode`) carries
`B_SINGLE_LAUNCH`: launching HaiCode again while it is running does not start a
second process — the existing instance is activated and, if the new launch named a
project directory (command line, Tracker "Open With", or drag-onto-icon), that
directory is forwarded to the running window and becomes the active project.

**Disruptive changes ask first.** Saving settings, changing providers, or switching
the project directory replaces the engine, which stops every running session. When
any session is running, HaiCode asks first: it lists them all (including background
sessions) and offers *Cancel* (the default — nothing changes) or *Interrupt and
Apply*. An accepted change stops all runs deliberately.

## Modes

Every session runs in one of three modes, and mode outranks every permission grant:

| Mode | What it can do |
|------|----------------|
| **Build** | Full tool access, gated by permission rules — the default working mode. |
| **Plan** | Read, search, review (read-only `git`), and `propose_plan`. Cannot write or run `bash`. |
| **Chat** | Conversation and web research only — zero local access. |

New sessions start in `default_mode` (`"plan"` unless you change it in
[configuration](docs/configuration.md#other-keys)).

## Documentation

| Document | Covers |
|---|---|
| [docs/permissions.md](docs/permissions.md) | Rule layers and precedence, built-in exemptions, bash/git pattern semantics, the approval dialog and Permissions center |
| [docs/configuration.md](docs/configuration.md) | Config files and merge rules, project trust, providers, model database, skills, web tools, build hook, key reference |
| [docs/sessions.md](docs/sessions.md) | Auto-compaction, prompt queueing, `/retry`, image handling, deletion, cleanup, storage housekeeping, autonaming |
| [docs/architecture.md](docs/architecture.md) | `lib/` and `gui/` layout, key headers, SQLite schema, where the deep detail lives |
| [`CLAUDE.md`](CLAUDE.md) | Agent-facing guide to this repository: build/test commands, the test suite, per-tool behavior, implementation constraints |
| [`MODEL_NUMBERS.md`](MODEL_NUMBERS.md) | Sourced model context windows, output caps, and pricing |

## Architecture

Two layers: `lib/` (`libhaicode` — engine, providers, tools, persistence) and
`gui/` (`haicode-gui` — BeAPI frontend; engine threads post events to the window
via `BMessenger`). Key headers live in `lib/include/haicode/`. The full layout is in
[docs/architecture.md](docs/architecture.md).

## License

MIT — see [LICENSE](./LICENSE).
