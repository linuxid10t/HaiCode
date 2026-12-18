# Permissions

HaiCode asks before it does anything that could change your computer or reach
outside your project. This page explains when it asks, how to answer, and how
to set lasting rules so it asks only about what matters to you.

## What HaiCode does without asking

These never change anything, so HaiCode does them freely:

- Reading, listing, and searching files inside the session's project folder.
- Reading Haiku's system headers and documentation (the BeBook, user guide,
  and man pages).
- Searching the web and reading web pages, unless you've turned on
  **File → Offline Mode**.
- `git` commands that only look, such as `status`, `log`, `diff`, `show`,
  and `blame`. HaiCode runs them with repository settings that could start
  other programs switched off, so they're safe even in a repository you
  just downloaded.
- Listing running processes and checking which ports are in use.
- Taking a screenshot, checking the date and time, and keeping its todo list
  and plans.

It asks before it:

- writes or changes a file;
- runs a shell command;
- runs a `git` command that changes something, such as `commit`, `checkout`,
  or `push`;
- reads anything outside the project folder;
- stops a running process;
- opens a Terminal window.

You can change any of this with rules (see [Rules](#rules)), including asking
before things HaiCode normally does freely.

## Answering a request

When HaiCode needs permission, a window shows exactly what it wants to do:
the command it would run, the text it would write, or the change it would
make to a file, with a warning when the target is outside the project. You
have three choices:

- **Deny** refuses. HaiCode is told it wasn't allowed and carries on without
  it. Deny is the default, so pressing Enter, pressing Escape, or closing the
  window all refuse.
- **Allow Once** allows just this one action.
- **Allow This Target for This Session** allows this exact action (the same
  command, or the same file) again without asking, until you quit HaiCode or
  take it back. It covers only exactly what was shown: allowing `make test`
  doesn't allow `make install`.

If several sessions need permission at once, each session gets its own
window, one request at a time. A session with requests waiting shows a number
in brackets beside its name in the sidebar. Interrupting a session refuses
whatever it was waiting for.

## Asking less often

The **Permissions** menu just above the prompt box, on the right, changes how
often the current session asks:

- **Standard**: ask as described above.
- **Auto-write**: write and change files without asking. Commands still ask.
- **YOLO**: allow everything without asking. Use it only on a project you can
  afford to lose. HaiCode asks you to confirm before switching it on.
- **Allow reads everywhere**: read files anywhere on your computer without
  asking. You can combine it with Standard or Auto-write; YOLO already
  includes it.

These choices belong to the session: each session can have its own, and
HaiCode remembers them when you reopen it. They take priority over your
rules, so **Auto-write** and **YOLO** allow even things a rule says to deny
or ask about.

The menu offers only what makes sense in the current mode. Plan mode can
never write, so it offers just **Allow reads everywhere**. Chat mode never
touches your computer, so the menu is hidden.

## Modes come first

The session's mode sets hard limits that no choice, approval, or rule can
lift:

| Mode | Files | Commands | `git` |
|------|-------|----------|-------|
| **Build** | read and write | yes | everything |
| **Plan** | read only | no | only commands that look |
| **Chat** | none | no | no |

So you can turn on YOLO in a Build session, switch to Plan to talk something
over, and know that nothing will change until you switch back.

## The Permissions window

**Settings → Permissions…** has three tabs.

**Session** shows the choices for one session (pick it at the top): the same
switches as the **Permissions** menu, under their longer names (**Automatically
allow writes**, **Allow reads everywhere**, **Bypass permission prompts**).
It also shows any requests waiting for an answer, which you can **Approve** or
**Deny** from here. Below that is every **Allow This Target for This Session**
approval the session has. **Revoke** takes one back, and **Revoke All** takes
them all back. Revoking affects only what HaiCode does next.

**Policies** is where you write lasting rules. See [Rules](#rules).

**Activity** lists what HaiCode was allowed and refused since it started,
newest first, for each session. "Authorized" means an action was allowed to
run, not that it succeeded.

## Rules

Rules are for decisions you'd otherwise make over and over: "always allow
`make test`", "never touch `~/private`", "ask before every web search". Add
them on the **Policies** tab of **Settings → Permissions…**.

There are two lists, chosen with the **Source** menu. **Global
configuration** holds your own rules, used in every project. **Loaded project
configuration** holds the open project's rules, saved in the project's
`.haicode/config.json` so they travel with the project. Use **Add**,
**Edit**, **Remove**, **Move Up**, and **Move Down**, then **Save**.

Each rule has three parts:

- **Action pattern**: the kind of action, from the table below.
- **Resource pattern**: what it applies to, such as a file path or a command.
- **Effect**: **Allow** (do it without asking), **Deny** (refuse without
  asking), or **Ask** (always show the request window).

Both patterns can use `*` for any run of characters (including `/`) and `?`
for any single character. `*` on its own matches everything.

| Action | What it covers | Resource is |
|--------|----------------|-------------|
| `read` | reading, listing, and searching files | the full path of the file or folder |
| `write` | creating and changing files (including `agents.md`, and discarding a plan) | the full path of the file |
| `bash` | shell commands | the command |
| `git` | `git` commands | the git subcommand, such as `commit` or `push` |
| `process` | stopping a process (listing and port checks are free) | `pid:` and the process number |
| `external_terminal` | opening a Terminal window | the command |
| `web_search` | web searches | the search words |
| `web_extract` | reading a web page | the page address |
| `screenshot` | screenshots | `screen` |

Some examples:

| Action | Resource | Effect | Result |
|--------|----------|--------|--------|
| `bash` | `make test` | Allow | `make test` runs without asking. |
| `bash` | `make *` | Allow | Any `make` command runs without asking. |
| `write` | `/boot/home/projects/site/*` | Allow | Files in that folder can be changed without asking. |
| `read` | `/boot/home/private/*` | Deny | That folder can never be read. |
| `git` | `push` | Ask | `git push` asks every time, unless the session is in YOLO. |
| `web_search` | `*` | Ask | Every web search asks. |

When several rules match, **the last one in the list wins**. Your global
rules count as coming first and the project's after them, so a project rule
can override one of yours. Put general rules first and exceptions after
them.

A few things to know when writing rules:

- **Session choices beat rules.** **Allow This Target for This Session**,
  **Auto-write**, and **YOLO** win over your Deny and Ask rules for that
  session. To be sure a rule applies, keep the session on **Standard**.
- **Command patterns check every command.** A pattern like `make *` allows
  `make -j4`, but not `make; rm -rf ~`, because `rm -rf ~` doesn't match. A
  command containing `$(…)` or backticks never matches a pattern (only `*`
  on its own), because what it runs can't be known in advance. This is why
  `make *` doesn't cover `make -C build -j$(nproc)`. Allow that exact
  command instead.
- **`git` rules name the subcommand only.** Allowing `branch` also allows
  deleting branches. Read-only uses of `git` are free anyway, so you seldom
  need a `git` Allow rule.
- **Searching counts as reading.** To control searching outside the project,
  use the `read` action.
- **Links are followed.** A link inside your project that points outside it
  is treated as outside, so it still asks.
- **System documentation is always readable.** No rule can block Haiku's
  system headers and documentation.

**Trying a rule out.** At the bottom of the **Policies** tab, the inspector
shows what HaiCode would do for a given action, without doing it. Type the
tool's name in **Tool** (such as `bash`, `write`, or `read`), describe the
action in **Input JSON** (for example
`{"command": "make test"}` for `bash`, or `{"path": "/boot/home/notes.txt"}`
for `read`), and click **Inspect**. It shows whether the action would be
allowed, denied, or asked about, and which rule or setting decided it.

**Rules in a downloaded project.** A project's own rules apply only once
you've trusted the project, since they could otherwise allow anything. See
[Project trust](configuration.md#project-trust).

**In the settings file**, rules are a `permissions` list:

```json
{
  "permissions": [
    { "action": "bash", "resource": "make test", "effect": "allow" },
    { "action": "read", "resource": "/boot/home/private/*", "effect": "deny" },
    { "action": "git",  "resource": "push", "effect": "ask" }
  ]
}
```

## Things that don't ask

- **The build command.** A build command you set in Preferences runs after
  every file change without asking, because you chose it. A build command
  that comes with a project runs only after you trust the project. See
  [Build command](configuration.md#build-command).
- **HaiCode's own saved output.** When a command prints too much, HaiCode
  saves the full output and can read it back without asking. This only
  covers the session's own saved output.

## See also

- [Configuration](configuration.md): settings files, project trust, and the
  build command.
- [Sessions](sessions.md): what happens to a session's approvals when you
  change its folder or delete it.
