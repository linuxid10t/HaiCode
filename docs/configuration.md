# Configuration

Almost everything in HaiCode can be set from inside the app:

- **Settings → Preferences** for providers, default models, the build command,
  web search, and your default skills.
- **Settings → Permissions…** for approval rules (see
  [Permissions](permissions.md)).
- **Settings → Model Database…** for what HaiCode knows about each model.

This page explains what those settings do. It also describes the settings
files, for anyone who prefers to edit them by hand.

## Where settings are kept

HaiCode keeps two kinds of settings:

- **Your settings** apply everywhere. They are stored in
  `~/config/settings/haicode/config.json`.
- **Project settings** apply only to sessions working in one project folder.
  They are stored in that folder, in `.haicode/config.json`. A project might
  include this file so everyone working on it gets the same build command or
  rules.

When both set the same thing, the project's setting wins for sessions in that
project. Anything the project file doesn't mention keeps your setting. Lists
add up instead of replacing each other: your permission rules, extra
instructions, and default skills are combined with the project's.

A setting you change takes effect from the next reply. A reply that is
already being written finishes with the settings it started with. This
includes a project's settings file and its `agents.md`: HaiCode reads them
again at the start of every reply, so an edit to either reaches the next
reply in every session for that project.

**Editing the files by hand.** The files are plain JSON. Quit HaiCode before
editing them and start it again afterwards; otherwise HaiCode may write over
your change the next time it saves settings. If HaiCode finds a mistake in a
file, such as a missing comma, it shows an error and leaves the file alone
rather than replacing it, so you don't lose your API keys to a typo.

Your settings file holds your API keys, so HaiCode makes it readable only by
you.

## Providers

A *provider* is a service or server that runs a model for HaiCode. You can
set up as many as you like and switch between them at any time with the
**Provider** menu at the top of the main window. Each session remembers which
provider and model it uses.

The easiest way to add one is the setup window: **Settings → Preferences →
Providers → Run setup…**. It tests the connection and lists the server's models
before saving anything. To add, change, or remove providers directly, use
**Add**, **Edit**, and **Remove** on the same tab.

Each provider has:

- **A name** (the *provider id*). It's yours to choose, for example `work` or
  `ollama-laptop`, and it is what the Provider menu shows.
- **A type**, which tells HaiCode how to talk to it:

  | Type | Use it for | Usual address |
  |------|-----------|---------------|
  | Anthropic | Claude models from Anthropic, or a proxy that speaks Anthropic's format | `https://api.anthropic.com/v1` |
  | OpenAI-compatible | OpenAI, and any other service or server that speaks OpenAI's format | `https://api.openai.com/v1` |
  | OpenRouter | OpenRouter | `https://openrouter.ai/api/v1` |
  | Ollama | Ollama on your computer or network | `http://localhost:11434/v1` |
  | LM Studio | LM Studio's server | `http://localhost:1234/v1` |
  | llama.cpp | llama.cpp's `llama-server` | `http://localhost:8080/v1` |
  | vLLM | a vLLM server | `http://localhost:8000/v1` |
  | ChatGPT (Experimental) | your ChatGPT account, instead of an API key | — |

- **An API key**, if the service needs one. Servers you run yourself usually
  don't.
- **A base URL**, if it isn't the usual address. Give the whole address up to
  and including the version, such as `https://my-proxy.example.com/v1`.
  HaiCode adds the rest itself.

Choosing a specific type for a local server, rather than plain
OpenAI-compatible, lets HaiCode ask the server how much text the model can
handle, so the context reading and automatic condensing work without any
setup. It also gives the server more time to start answering, because a
local server can take minutes to read a long conversation before it sends
anything.

For a provider of type llama.cpp, vLLM, or Ollama, HaiCode sends the model's
earlier reasoning back with the conversation. Some thinking models stop
answering after a few turns without it. The reasoning takes up room in the
context window. Nemotron models on Ollama are the exception: Ollama discards
their earlier reasoning, so set the reasoning effort to *Off* if they stop
replying. If any model still ends its turn without a reply, the chat says so;
setting the reasoning effort to *Off* usually gets it answering again.

**What llama.cpp discovery covers.** For a provider of type llama.cpp,
HaiCode reads the server's own description of itself (its `GET /props`
endpoint, which needs no API key) and acts on three things it finds there:

- *Vision.* A server started with `--mmproj` reports that it accepts
  images. HaiCode then offers the screenshot tool and accepts image
  attachments for that model, even though a locally-run model is not in
  HaiCode's built-in tables. A server *without* a projector reports no
  vision, and that answer wins over the catalog — the server describes this
  instance, the catalog only the model family.
- *Effort levels.* Newer `llama-server` builds report which reasoning
  effort levels the model's chat template actually distinguishes, and the
  effort menu shows only those. A model whose only control is a thinking
  on/off switch (Qwen3-style templates) offers exactly three settings:
  *Default*, *Off*, and *On*. A model whose template has neither keeps
  *Default* and *Off*. Nothing is greyed out — what you see is what the
  model honors. A saved setting that the current model doesn't offer moves
  to the nearest one it does (down to the next lower level, or up to the
  lowest level when nothing lower exists); it never silently becomes
  *Default*. On the wire a level the model doesn't list likewise steps down
  or is left to the model's default — HaiCode never raises the effort you
  asked for. Older builds don't report this; for those the effort menu shows
  the full set and HaiCode falls back to its per-model heuristics.
- *Tool calling.* Recorded for the session; a model whose template cannot
  call tools is identified rather than silently producing prose.

A server that isn't running yet, or is still loading its model, is retried on
a widening interval (starting at a few seconds, at most once a minute), so
starting `llama-server` after HaiCode works. Once a server answers, its
answer is kept until HaiCode restarts.

Anything you enter in the Model Database still wins over discovery, in both
directions — a model marked as having no vision there stays text-only even
on a server that reports vision.

**Environment variables.** If you name a provider `anthropic` or `openai` and
leave its key empty, HaiCode uses the `ANTHROPIC_API_KEY` or `OPENAI_API_KEY`
environment variable instead.

**ChatGPT (Experimental)** signs in with your ChatGPT account through your web
browser instead of using an API key: choose the type and click **Sign in with
ChatGPT…**. It relies on an unofficial connection that may stop working, and
using it may not be allowed by ChatGPT's terms of service. Until you sign in,
it shows greyed out in the Provider menu. The sign-in is stored separately, in
`~/config/settings/haicode/openai-auth.json`, readable only by you.

**Changing providers while sessions run.** Provider changes apply straight
away. If a running session uses a provider you changed or removed, HaiCode
asks before interrupting it. Other sessions keep running. A session whose
provider you removed says so at its next message; choose another provider in
the Provider menu to carry on.

In the settings file, providers look like this:

```json
{
  "providers": {
    "anthropic": { "type": "anthropic", "api_key": "sk-ant-..." },
    "work-proxy": {
      "type": "anthropic",
      "api_key": "sk-...",
      "base_url": "https://my-proxy.example.com/v1"
    },
    "ollama": { "type": "ollama" }
  },
  "provider": "anthropic",
  "model": "claude-sonnet-5-5"
}
```

The type names in the file are `anthropic`, `openai` (for OpenAI-compatible),
`openrouter`, `ollama`, `lmstudio`, `llamacpp`, `vllm`, and `chatgpt`.
`provider` and `model` are the defaults for new sessions (**Default provider**
on the **General** tab).

Providers can only be set in your own settings. A project's settings file can
never add or change a provider, so a project you download can't send your
work or your API key to a server you didn't choose.

## Model database

HaiCode needs to know a few things about each model: how much text it can
take in at once (its *context window*), the longest reply it can write,
whether it can look at images, and what it costs. It knows hundreds of models
already. **Settings → Model Database…** shows what it knows and lets you
correct it or add models it doesn't know.

You'll want this mainly for:

- **Models you run yourself.** If the context reading under the toolbar shows
  no limit, HaiCode doesn't know the model's context window, and it can't
  condense long sessions automatically. Add an entry with the right number.
- **Ollama in particular.** Ollama reports the most a model could ever handle,
  not the (usually much smaller) amount it is actually set up to use. If you
  haven't raised Ollama's context setting, enter the size Ollama really uses.
- **Image support** for a model HaiCode doesn't know. Unknown models are
  assumed not to accept images.
- **Prices** for a proxy or service that charges its own rates. Prices are in
  US dollars per million tokens.

To change a model, search for it, select it, and click **Edit…** (or
double-click it). **Add…** creates an entry for a model HaiCode doesn't know,
and **Revert to Built-in** removes your entry. Leave a field blank to keep
HaiCode's own value. **Only my entries** shows just the ones you've made.
Changes apply to the next request, without interrupting anything.

An entry can name one model exactly, or the start of a name to cover a whole
family: an entry for `my-local` also covers `my-local-7b` and `my-local-13b`.
When several entries match, the longest one wins, and yours wins a tie with a
built-in one. A short entry like `gpt` therefore never overrides HaiCode's
own, more specific entries.

A shortcut for your default model: **Context size (tokens)** and **Vision** on
the **General** tab of Preferences set those two values for it.

In the settings file, your entries are stored like this:

```json
{
  "models":     { "my-local": 32768 },
  "max_output": { "my-local": 4096 },
  "vision":     { "my-local": false },
  "pricing":    { "my-proxy-model": { "input": 1.0, "output": 2.0,
                                      "cache_read": 0.1, "cache_write": 0 } }
}
```

A price you enter is used as is, for conversations of any length, even if
HaiCode's own entry charges more for very long ones.

### models.dev catalog

For models HaiCode doesn't know and you haven't added, it uses the free
[models.dev](https://models.dev) catalog: context window, longest reply, image
support, and the price listed by the company that made the model. HaiCode
downloads a fresh copy in the background about once a day and keeps it, so it
starts quickly and works offline.

Your own entries and HaiCode's built-in ones always come first; the catalog
only fills gaps. A model on a server you set up as Ollama, LM Studio,
llama.cpp, or vLLM is never charged for, whatever the catalog says. Some
models cost more per token for very long conversations; the catalog's figures
don't include that, so the cost shown for such a model can be too low on very
long sessions.

In the Model Database, catalog models appear when you search for them or tick
**Include models.dev**.

To stop HaiCode contacting models.dev, add this to your settings file:

```json
{ "models_dev_refresh": false }
```

The copy it already downloaded is still used.

## Images and vision

You can attach images to a message, and HaiCode can take screenshots, when the
model can look at images. For a model that can't, you can name a second model
that can: under **Vision fallback provider** on the **General** tab, pick a
provider and model. HaiCode then asks that model to describe each image in
words, and passes the description to your main model.

Each image is described once and the description is kept, so it isn't paid
for again.

In the settings file:

```json
{ "vision_fallback": { "provider": "anthropic", "model": "claude-haiku-5-5" } }
```

## Robo-Buddy reviewer

Robo-Buddy pairs a second, stronger model with your main model. Your main
model stays the **worker**: it reads the code, makes the edits, and runs the
checks. The stronger model is a **reviewer** it can consult with the
`request_review` tool. The reviewer never edits files or runs commands; it
only answers one focused question about code the worker quotes to it, and the
worker is told to verify every finding against the code before acting on it.

This keeps the expensive model cheap. It never sees your transcript, your
files, or your tool list, only the few hunks the worker chooses to send, so a
review typically costs a couple of thousand tokens rather than a whole
context.

To turn it on, open **Settings → Preferences** and, under **Robo-Buddy
reviewer**, tick **Enable Robo-Buddy reviewer**, then pick a reviewer
provider and model. It is off until you do.

Using it:

- Ask for it directly: *"Use Robo-Buddy to check this fix."* The worker sends
  the acceptance criterion, one question, the relevant hunks, and what its
  local checks said.
- **Every request is shown for approval first.** The permission window shows
  exactly what the reviewer will receive, so nothing leaves your machine
  unseen. With a Deny rule on `request_review` in **Settings → Permissions**,
  the worker isn't offered reviews at all.
- The worker gets up to **five reviews per turn**, counting the ones that
  answer a reviewer's question. Change that with **Max calls per turn** (1 to
  100). An identical packet isn't sent twice.
- A review that fails, is denied, runs over budget, or can't be read is
  reported as **not reviewed**. It is never treated as a pass.
- Denying a review doesn't stop HaiCode. It carries on without one and won't
  ask again until your next message.
- The reviewer's tokens and cost are added to the session total and shown
  separately from your main model's context meter.

In the settings file (yours only; a project file cannot turn it on or point
it elsewhere):

```json
{
  "robo_buddy": {
    "enabled": true,
    "provider": "anthropic",
    "model": "claude-opus-4-6",
    "input_tokens": 0,
    "output_tokens": 0,
    "max_calls_per_turn": 5
  }
}
```

`input_tokens` is the cap on one review packet (default `0` = no cap; a positive
value is enforced, up to 16,000); an oversize packet is refused rather than
trimmed, and the worker is asked to narrow it. `output_tokens` caps the reply
(default `0` = no cap, so the provider's own default applies; a positive value
is enforced, up to 2,000). On a reasoning model the output cap covers thinking
as well as the reply, so a low value can make the reviewer fail to answer at all.
`max_calls_per_turn` is the number of reviews allowed per turn, from 1 to 100
(default `5`). Older files may have `allow_clarification` instead: `false`
there means one review per turn, unless `max_calls_per_turn` is also set.

`effort_mode` picks who chooses the reviewer's reasoning effort:
`"default"` (send nothing; the backend's own default), `"user"` (always the
level in `effort` — same vocabulary as the session menu: `off`, `minimal`,
`low`, `medium`, `high`, `xhigh`, `max`), or `"agent"` (the worker passes a per-call
`reasoning_effort` argument to `request_review`; an omitted argument means the
default). An unknown mode or level falls back to the default rather than
risking a provider rejection. In Settings this lives on the Tools tab.

## Project trust

A project's settings file comes with the project, so it may have been written
by someone you don't know. Some settings would give that person power over
your computer, so HaiCode ignores them until you agree:

- **Permission rules**, which could allow commands to run without asking.
- **A build command**, which runs after every file change.
- **Agent definitions** (see [Settings reference](#settings-reference)).
- **Web search API keys.**

When you open a project whose settings include any of these, HaiCode shows
exactly what they would do, including any rule that allows everything, and
asks whether to trust the project. **Don't Trust** is the default. If you
trust it, HaiCode remembers. If those settings change later, HaiCode ignores
them again from the next reply until you trust the new version. It asks the
next time you start HaiCode or open the project, or when you save a build
command for it in Preferences. Changes that don't alter what they do, such as
reformatting the file, don't trigger a new question.

Other project settings, such as the model or default mode, apply whether or
not you trust the project. Providers never come from a project at all.

## Project instructions (agents.md)

Put a file called `agents.md` in your project's main folder with anything
HaiCode should always know about the project: how to build and test it, the
coding style, what to stay away from. HaiCode includes it in every session
for that project. If there's no `agents.md`, HaiCode reads `claude.md`
instead, so a project already set up for other assistants works too. Upper or
lower case doesn't matter.

HaiCode can write or update this file itself when you ask it to. Changes,
whether yours or HaiCode's, apply from the next reply, in every session for
the project; there's no need to restart or start a new session.

## Build command

Set **Build command** on the **Tools** tab of Preferences, and HaiCode runs it
after every file it changes in that project. If the build fails, HaiCode sees
the errors straight away and can fix them before it carries on. A short line
in the conversation, `build ✓` or `build ✗`, shows each result.

The build command belongs to the project open in the current session, and is
saved in that project's settings file, so each project can have its own.
Because it lives in the project's settings, it is one of the settings covered
by [project trust](#project-trust). A command you type yourself counts as
trusted. If the project's settings also hold rules or other settings you
haven't trusted, HaiCode asks about the project as soon as you save. Until
you trust it, the build command doesn't run.

Some examples:

| Project | Build command |
|---------|---------------|
| CMake | `make -C build -j$(nproc) 2>&1` |
| Makefile | `make -j$(nproc) 2>&1` |
| npm | `npm run build 2>&1` |
| Cargo | `cargo build 2>&1` |

`-j$(nproc)` builds with one job per processor. Don't leave `-j` without a
number: `make` then starts an unlimited number of jobs at once. Ending the
command with `2>&1` makes sure error messages are captured too.

HaiCode waits for the build to finish, so a command that takes more than
about half a minute slows every change down.

## Skills

A skill is a set of instructions you write once and reuse, such as how you
like commit messages written or a checklist for reviewing code. Each skill is
a Markdown file:

```markdown
---
name: Commit messages
description: When asked to write a commit message
---
Write the summary line in the imperative, under 60 characters...
```

The `description` tells the model when the skill applies. Both lines between
the `---` markers are optional.

Skills live in two places:

- `~/config/settings/haicode/skills/` for skills you want in every project.
- `.haicode/skills/` inside a project, for skills that belong to it. A project
  skill with the same file name as one of yours replaces yours in that
  project.

A skill that needs supporting files can be a folder with a `SKILL.md` inside.

To use a skill:

- **For a whole session:** tick it in the **Skills** tab of the main window.
- **For one message:** start the message with `/` and the skill's file name,
  for example `/commit-messages tidy up the last change`.
- **In every new session:** tick it on the **Skills** tab of Preferences. In
  the settings file this is a list of file names:
  `{ "skills": ["commit-messages.md"] }`.

## Web search

HaiCode can search the web and read web pages. Choose a search engine on the
**Tools** tab of Preferences:

- **DuckDuckGo Lite** (the default) and **DuckDuckGo HTML** need no account.
  DuckDuckGo sometimes blocks automated searches for a while.
- **Exa** and **Z.AI** need an API key from that service, which you enter on
  the same tab. HaiCode also reads `EXA_API_KEY` or `ZAI_API_KEY` from the
  environment.

**Max results** sets how many results each search returns (up to 10).

**File → Offline Mode** switches off web search and web pages entirely.

Web searches don't ask for approval. To change that, add a rule in **Settings
→ Permissions…**; see [Permissions](permissions.md).

In the settings file:

```json
{
  "web_search": {
    "engine": "ddg_lite",
    "max_results": 5,
    "api_keys": { "exa": "..." }
  }
}
```

## Other preferences

All on the **General** tab of Preferences:

- **New Session Work Mode** chooses whether new sessions start in Plan or
  Build. A new session started while you're in Chat starts in Chat.
- **On startup** chooses between reopening your last session and starting a
  new one.
- **Thinking display** controls the model's reasoning, for models that show
  it: **Off** keeps it folded away, **On** always shows it, and **On While
  Thinking** shows it while it's being written and then folds it.
- **Tool output max lines** and **Tool output max bytes** limit how much of a
  command's output the model sees. When a command prints more than that, the
  model gets the beginning and the end, plus a note saying where the full
  output is saved so it can read the rest if it needs to. Higher limits let
  it see more at once, but every step costs more, because everything it has
  seen is sent again with each request. The defaults are 2,000 lines and
  51,200 bytes (50 KiB).

## Settings reference

Every setting you can put in a settings file. "Yours" means your settings
file only; "Both" means a project file can set it too.

| Setting | Where | Default | What it does |
|---------|-------|---------|--------------|
| `providers` | Yours | — | Your providers. See [Providers](#providers). |
| `provider` | Yours | — | Default provider for new sessions. |
| `model` | Yours | — | Default model for new sessions. |
| `default_mode` | Both | `"plan"` | Mode for new sessions: `"plan"`, `"build"`, or `"chat"`. |
| `startup_session` | Yours | resume | `"new"` starts a new session at launch instead of reopening the last one. |
| `thinking_display` | Yours | `"off"` | `"off"`, `"on"`, or `"on_while_thinking"`. |
| `models`, `max_output`, `vision`, `pricing` | Yours | — | Model database entries. See [Model database](#model-database). |
| `models_dev_refresh` | Yours | `true` | `false` stops the daily models.dev download. |
| `vision_fallback` | Yours | — | A model that describes images for models that can't see them. See [Images and vision](#images-and-vision). |
| `robo_buddy` | Yours | off | A stronger model the worker can ask for a focused review. See [Robo-Buddy reviewer](#robo-buddy-reviewer). |
| `skills` | Both, added together | — | Skills turned on in new sessions, by file name. |
| `instructions` | Both, added together | — | A list of short instructions added to every session, for example `["Answer in British English."]`. |
| `web_search` | Both | DuckDuckGo Lite, 5 results | Search engine, number of results, and API keys. Keys in a project file need trust. |
| `build_command` | Project, needs trust | — | Command run after every file change. |
| `permissions` | Both, added together; a project's need trust | — | Approval rules. See [Permissions](permissions.md). |
| `tool_output` | Yours | 2,000 lines, 50 KiB | `{"max_lines": …, "max_bytes": …}`. Allowed range: 100–20,000 lines and 4,096–1,048,576 bytes. |
| `auto_compact` and the other `compaction_` settings | Both | on | When and how long sessions are condensed. See [Sessions](sessions.md#long-sessions). |
| `autoname_sessions`, `autoname_llm_refine` | Both | on | Automatic session names. See [Sessions](sessions.md#session-names). |
| `agents`, `agent` | Both; a project's need trust | — | Advanced. `agents` defines named setups, each with its own `system_prompt` (replacing HaiCode's built-in instructions) and `max_steps`; `agent` picks the one new sessions use. |

HaiCode also stores a few things for itself in your settings file:
`trusted_projects` (the projects you've trusted), `last_directory`, the last
session you had open, the sidebar grouping, and the window position. You
don't need to edit these.

Settings for a single session, such as temperature, maximum reply length,
reasoning effort, and the step limit, are set in the **Inference** tab of the
main window, not in settings files.

## See also

- [Permissions](permissions.md): approval rules and the Permissions window.
- [Sessions](sessions.md): condensing long sessions, automatic names, and
  backups.
