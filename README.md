# HaiCode

HaiCode is a coding assistant made for Haiku. You tell it what you want in
plain language, and it works on your project with you. It reads your code,
explains it, plans changes, edits files, runs your build, and checks the
results. Before it does anything that could change your system, it asks you.

It is a native Haiku application. It looks and behaves like the rest of your
desktop, and it keeps every conversation so you can pick up where you left off.

## What you can do with it

- **Ask about your code.** "How does saving work?", "Where is this message
  handled?", "Review the changes on this branch."
- **Plan before anything changes.** HaiCode looks through the project and
  proposes a step-by-step plan. You read it, then approve it or throw it away.
- **Let it do the work.** Once you approve a plan, HaiCode edits the files, runs
  your build, reads the errors, and fixes them. A todo list shows how far it has
  got.
- **Just talk.** Chat mode is an ordinary conversation with web search. It
  cannot touch your files at all.

## What you need

- Haiku R1/beta6 or a newer nightly. The ready-made package is for 64-bit
  (x86_64) systems.
- Access to an AI model, in one of two ways:
  - **An online service:** an API key from Anthropic (Claude), OpenAI, or
    OpenRouter. Signing in with a ChatGPT account also works, but that option is
    experimental: it relies on an unofficial connection that may stop working.
  - **A model you run yourself,** on your computer or your network: Ollama,
    LM Studio, llama.cpp, vLLM, or any other server that speaks the OpenAI
    format. Your code stays on your network, and there is nothing to pay per
    use.

Online services charge for what you use. HaiCode shows an estimated cost for
each session as you go.

## Installing

Download the HaiCode package (`haicode-1.0.1-1-x86_64.hpkg`) from
<https://github.com/linuxid10t/HaiCode/releases>. Then open Terminal in the
folder where you saved it and run:

```
pkgman install haicode-1.0.1-1-x86_64.hpkg
```

HaiCode then appears in the Deskbar menu under **Applications**. To build it
from source instead, see [docs/development.md](docs/development.md).

HaiCode is coming to HaikuDepot too. Once it's there, you'll be able to
install and update it from HaikuDepot like any other application.

### Optional extras

Two optional packages make HaiCode more useful:

- `git` lets HaiCode read your project's history and review changes.
- `noto_emoji` gives the status bar proper icons instead of plain symbols.

```
pkgman install git noto_emoji
```

## Getting started

### 1. Connect a model

The first time you open HaiCode, a welcome window helps you connect a model:

1. Choose where your model runs: Anthropic, OpenAI-compatible, OpenRouter,
   ChatGPT, Ollama, LM Studio, llama.cpp, or vLLM.
2. Enter your API key. Servers you run yourself usually don't need one, and
   their usual address is already filled in.
3. Click **Test connection**. HaiCode asks the server which models it offers.
   This doesn't cost anything.
4. Choose a model, or type its name yourself, and click **Finish**.

You can skip this and come back to it later through **Settings → Preferences →
Providers → Run setup…**. You can add as many providers as you like and switch
between them at any time with the **Provider** and **Model** menus at the top
of the window.

If you have already set the `ANTHROPIC_API_KEY` or `OPENAI_API_KEY`
environment variable, HaiCode uses it and doesn't show the welcome window.

### 2. Open a project

Click the folder button at the top of the window (it shows the current folder's
name) and choose your project's folder. HaiCode remembers the last folder you
used. Each session keeps its own folder, so different sessions can work on
different projects.

Only one copy of HaiCode runs at a time. Opening it again brings the existing
window to the front.

### 3. Choose a mode

Each conversation, called a *session*, runs in one of three modes. Change it
with the mode menu to the left of the prompt box.

| Mode  | What HaiCode can do |
|-------|---------------------|
| Plan  | Read and search your project, look at its history, and propose a plan. It cannot change anything. New sessions start in this mode. |
| Build | Everything: edit files, run commands and builds. Anything risky still asks you first. |
| Chat  | Conversation and web search only. It has no access to your files. |

To have new sessions start in Build mode, change **New Session Work Mode** in
**Settings → Preferences**.

### 4. Ask

Type in the prompt box and click **Send ▶**. The reply appears in the
conversation above as it is written. As HaiCode works, each step it takes,
such as reading a file or running a command, appears as a line you can click
to see the details.

- **+** attaches files or images to your message.
- You can send another message while HaiCode is busy. It runs when the current
  one is finished.
- **Interrupt** stops the current reply.
- Type `/retry` to discard the last reply and try again.

## Plans

In Plan mode, HaiCode looks around your project and then shows its plan in a
review window. Click **Approve ✓** and the session switches to Build mode and
starts working through the plan, ticking items off in the **Todos** tab as it
goes. Click **Discard** to stay in Plan mode and keep talking it over. You can
also ask questions while the window is open: the plan waits for your answer,
even if you stop a reply.

## Staying in control

HaiCode can read and search files inside your project, and search the web,
without asking. Before it writes a file, runs a command, or reads anything
outside the project, a window shows exactly what it wants to do:

- **Deny** refuses. This is the default, so pressing Enter or closing the
  window refuses too.
- **Allow Once** allows just this one action.
- **Allow This Target for This Session** stops asking about this exact action
  until the session ends.

The **Permissions** menu just above the prompt box, on the right, changes how
often you're asked:

- **Standard** asks every time.
- **Auto-write** lets HaiCode change files without asking, but still asks
  before it runs a command.
- **YOLO** allows everything without asking. Use it only on a project you can
  afford to lose. HaiCode asks you to confirm before switching it on.
- **Allow reads everywhere** lets HaiCode read files outside the project
  without asking.

For lasting rules, such as "always allow `make`" or "never touch this folder",
use **Settings → Permissions…**. See [docs/permissions.md](docs/permissions.md).

Some projects come with their own HaiCode settings, such as a build command or
permission rules. When you open one, HaiCode shows you what those settings
would allow and ignores them until you click **Trust**.

## Sessions

Every session is saved as you go. The sidebar lists your sessions grouped by
day or by project, and the search box finds one by its title or folder.
Sessions name themselves from what you asked.

- **File → New Session** starts a fresh conversation.
- **File → Export Session…** saves a session as a Markdown or JSON file.
- Right-click a session to delete it. **File → Cleanup** removes many at once.

Models can only keep a certain amount of conversation in mind. When a long
session gets close to that limit, HaiCode condenses the older part into a
summary so you can keep going. You can also do this yourself with the
**Compact** button. Your full history stays saved either way.

See [docs/sessions.md](docs/sessions.md) for more.

## Tips

- **Tell HaiCode about your project.** Put an `agents.md` file in your project
  folder with anything it should always know: how to build, your coding style,
  what to stay away from. HaiCode reads it in every session.
- **Build after every change.** Set a build command in **Settings →
  Preferences** and HaiCode runs it after each file it changes, so it sees
  compiler errors straight away.
- **Skills** are instructions you write once, as small Markdown files, and
  reuse. Switch them on in the **Skills** tab, or use one for a single message
  by starting it with `/` and the skill's name. See
  [docs/configuration.md](docs/configuration.md#skills).
- **Models you run yourself** sometimes don't say how much conversation they
  can hold. If the context reading in the status line under the toolbar shows
  no limit, enter it in **Settings → Model Database…** so HaiCode knows when
  to condense.
- **File → Offline Mode** switches off web search and web page fetching.
- The **Inference** tab in the sidebar adjusts settings such as temperature and
  the maximum number of steps for the current session.

## Your data

- What you type, the files HaiCode reads, and the output of the commands it
  runs are sent to the model provider you chose. With a model you run
  yourself, they stay on your network.
- Your API keys and settings are stored in `~/config/settings/haicode/`,
  readable only by you. Your sessions are stored there too, in `sessions.db`.
  To back them up, see
  [docs/sessions.md](docs/sessions.md#backing-up-and-restoring-sessions).
- Once a day, HaiCode downloads a list of model prices and limits from
  models.dev. You can switch this off; see
  [docs/configuration.md](docs/configuration.md#modelsdev-catalog).

## More help

- [Permissions](docs/permissions.md): approvals, rules, and the Permissions
  window.
- [Configuration](docs/configuration.md): providers, the model database,
  skills, web search, the build command, and every setting.
- [Sessions](docs/sessions.md): queued messages, images, condensing long
  sessions, deleting, exporting, and backups.

## License

HaiCode is free software under the MIT license. See [LICENSE](LICENSE).
