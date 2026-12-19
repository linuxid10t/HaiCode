# Sessions

A session is one conversation with HaiCode, about one task. Each session keeps
its own messages, project folder, mode, model, todo list, and approvals, and
everything is saved as you go. You can have as many sessions as you like, and
several can work at the same time.

## Starting a session

Click **New Session** in the toolbar, or choose **File → New Session**. A new
session starts with the folder, provider, and model of the session you're in,
and in the mode chosen under **New Session Work Mode** in **Settings → Preferences →
General** (Plan, unless you've changed it). A session started while you're in
Chat mode starts in Chat.

Each session remembers its own settings. Changing the mode, provider, model, or
folder in one session doesn't change any other.

## Choosing the project folder

The button in the toolbar showing a folder name is the session's project
folder: the files HaiCode works on. Click it to pick another.

If the session is busy when you pick a new folder, HaiCode asks before
stopping it. Choosing a folder also removes any **Allow This Target for This
Session** approvals the session had, since they were given for the old
project. The **Permissions** menu choices stay as they are.

In Chat mode the folder button is hidden, because Chat never touches your
files.

## While HaiCode works

You don't have to wait for HaiCode to finish before typing again. A message
you send while it's busy waits its turn and runs as soon as the current one is
done. The status line shows how many are waiting, for example
`(+2 queued)`.

**Interrupt** stops the current reply, and also cancels any messages that were
waiting, since they were written for the work you just stopped. HaiCode says
how many it cancelled. A message you send after interrupting runs as usual.

Other sessions carry on while you work in one. A session that is busy shows a
small spinner beside its name in the sidebar. You can switch to it at any time
and watch the reply as it's written.

If you quit while sessions are busy, HaiCode asks first. Quitting stops them;
the conversation so far is kept.

### Trying again

Type `/retry` on its own and press Enter to throw away HaiCode's last reply
and have it answer your last message again. Anything you attached to that
message, or a skill you used with it, is used again too. `/retry` works only
when the session isn't busy.

## Reading the status line

The line under the toolbar shows what the session is doing and what it costs:

- **The mode and state**, such as `[BUILD]` and `thinking…`, `streaming…`,
  `running tool: bash`, `building…`, or `idle`.
- **`last turn:`** and **`session:`** show how much text went to the model (↑)
  and came back (↓), in tokens, for your last message and for the whole
  session, followed by the cost. A cost starting with `~` is an estimate while
  a reply is still being written.
- **`(N% cached)`** appears for providers that reuse earlier parts of the
  conversation at a lower price. It shows how much of what was sent was
  reused. A sudden drop to 0% means something changed the start of the
  conversation, such as switching mode or turning skills on or off.
- **`context:`** shows how full the model's memory for this conversation is,
  for example `context: 42.0k / 200.0k (21%)`. See
  [Long sessions](#long-sessions).

Tokens are pieces of words: 1,000 tokens is roughly 750 English words. Costs
are worked out from published prices and may differ slightly from your bill.

## Long sessions

A model can only keep a certain amount of conversation in mind at once (its
*context window*). When a session gets close to that limit, HaiCode
*condenses* it: it has the model write a summary of the older part, then
carries on from the summary and the most recent messages. The status line
shows `compacting context…` while this happens, and the conversation shows a
`[context compacted]` line afterwards. Click it to read the summary.

To condense a session yourself, click **Compact** next to the status line.

Condensing never deletes anything. Your full conversation stays saved: you can
scroll back through it and export it. Only what the model is sent gets
shorter.

HaiCode can only condense automatically when it knows how big the model's
context window is. If the status line shows `context: — / …` with no limit,
or no context reading at all, add the model in **Settings → Model Database…**
(see [Configuration](configuration.md#model-database)). **Compact** works
either way.

These settings in your settings file control condensing. You rarely need to
change them:

| Setting | Default | What it does |
|---------|---------|--------------|
| `auto_compact` | `true` | `false` turns automatic condensing off. **Compact** still works. |
| `auto_compact_threshold` | `0.80` | How full the context window gets (0.0–1.0) before condensing starts. |
| `compaction_buffer` | `8192` | Tokens always kept free for the model's reply. |
| `compaction_recent_context` | `10240` | Roughly how much recent conversation, in tokens, is kept besides the summary. |
| `compaction_summary_max_tokens` | `4096` | The longest a summary can be, in tokens. |

## Attaching files and images

Click **+** beside the prompt box to attach files to your message. Text files
are added as text. Images can be up to 4 MiB each; if an image is too big or
can't be read, the conversation says so instead of dropping it silently.

To keep requests small, the model sees the actual images only from your latest
two messages. Older images are replaced by a short note, or by a description
if one was made.

Models that can't look at images get a short note in place of each image. If
you've set a **Vision fallback** model (see
[Configuration](configuration.md#images-and-vision)), they get a written
description of the image instead. Each image is described once, and the
description is kept.

## Session settings

The **Inference** tab in the sidebar changes how the model answers in the
current session. Leave a field empty to use the default, then click
**Apply**.

- **Max tokens**: the longest a single reply can be.
- **Temperature** and **Top p**: how varied the model's wording is. Lower
  values are more predictable. Some models ignore these.
- **Max steps**: how many steps (a reply, a command, a file read) HaiCode can
  take for one message before it stops. The default is 50. Each time it
  finishes an item on its todo list, it gets the full number of steps again,
  so a long task can keep going while it's making progress. It always stops
  at four times the number, so it can't run forever.

The menu above **Send** sets how hard the model thinks before answering, for
models that support it: **Default**, **Off**, or **Low** to **Max**. Higher
levels can give better answers to hard problems, but are slower and cost more.
The choice applies to the current session straight away.

## Finding sessions

The **Sessions** tab in the sidebar lists every session you've kept, newest
first. Under each name you see its project folder and when it was last
changed. Hover over a session to see the full folder path. A session that has
only ever been used in Chat mode says *Chat only — no project directory*
instead.

**Group** sorts the list into sections:

- **Day** (the default): *Today*, *Yesterday*, *This week*, *This month*, and
  *Older*. Weeks start on Monday.
- **Project**: one section per project folder, with Chat-only sessions under
  *No project directory*.

The **Search** box filters the list as you type. It matches any part of a
session's name, its folder, or its ID, ignoring upper and lower case.

When HaiCode starts, it reopens the session you had open last. To start with
a new session instead, set **On startup** in **Settings → Preferences →
General**.

If you start HaiCode from Terminal with a folder, for example
`haicode-gui ~/projects/myapp`, that folder wins: HaiCode reopens your most
recent session in that folder, or starts a new session there if it has none.

### Session names

New sessions name themselves. As soon as you send your first message, the
session takes its name from the start of it. The model then suggests a better
name, and looks at it again every five messages in case the conversation has
moved on. Naming happens in the background and never holds up your work.

To turn this off, add these settings to your settings file:

| Setting | Default | What it does |
|---------|---------|--------------|
| `autoname_sessions` | `true` | `false` turns automatic names off. Sessions stay unnamed. |
| `autoname_llm_refine` | `true` | `false` keeps the name taken from your first message and stops the model suggesting better ones. |

## Deleting sessions

Right-click a session in the sidebar and choose **Delete Session**. HaiCode
asks first. If the session is busy, it's stopped. Deleting removes the
conversation, its todo list, and any command output HaiCode saved for it. It
doesn't touch your project files or other sessions.

**File → Cleanup** deletes many sessions at once:

| Choice | What it deletes |
|--------|-----------------|
| **Delete Empty Sessions…** | Sessions where you never sent a message. |
| **Delete Inactive Sessions → 7 / 30 / 90 days…** | Sessions not used for that long. |
| **Delete All Sessions in This Project…** | Every session for the current project folder, including ones with conversations. |

Each one tells you how many sessions it will delete and how many of them are
busy, and asks you to confirm. **Cancel** is the default, so pressing Enter or
Escape deletes nothing. Deleted sessions can't be recovered, except from a
backup.

## Exporting a session

**File → Export Session…** saves the open session as a file you can read or
share. Name the file with `.json` at the end for a JSON file; any other name
gives a Markdown document.

The export contains the whole conversation, including any part that was
condensed, with the summary shown where it happened. It includes your
messages, HaiCode's replies and reasoning, the commands it ran, and their
output. Attachments are listed by name, without their contents.

An export never contains your API keys or images. It may still contain
private material from your project, such as file contents or command output,
so read it before you share it.

An export is for reading. HaiCode can't open one again; to keep sessions you
can return to, make a backup.

## Backing up and restoring sessions

All your sessions are kept in one file:
`~/config/settings/haicode/sessions.db`. While HaiCode runs, recent changes
may also sit in two companion files beside it, `sessions.db-wal` and
`sessions.db-shm`.

**To make a backup**, use either way:

- **Quit HaiCode first**, then copy `sessions.db` and, if they're there,
  `sessions.db-wal` and `sessions.db-shm`, to your backup location. Copying
  while HaiCode is running can give you a broken copy.
- **Without quitting**, if you have the `sqlite3` command installed, run this
  in Terminal:

  ```bash
  sqlite3 ~/config/settings/haicode/sessions.db ".backup '/path/to/backup.db'"
  ```

  This makes a single, complete `backup.db` file.

**To restore a backup:**

1. Quit HaiCode.
2. Move `sessions.db`, `sessions.db-wal`, and `sessions.db-shm` out of
   `~/config/settings/haicode/`, all together. Never leave an old `-wal` file
   next to a restored `sessions.db`: it can damage the restored file.
3. Copy your backup into `~/config/settings/haicode/` and name it
   `sessions.db`. If the backup includes its own `-wal` and `-shm` files, copy
   them too.
4. Start HaiCode and check that your sessions are listed and open properly.

If you've never restored a backup before, try it on a copy first.

## Housekeeping

HaiCode tidies up after itself. When it starts, and after you delete sessions
(once nothing is busy), it clears out leftovers such as failed summaries,
temporary screenshot and comparison files more than a day old, and saved
command output from deleted sessions. When enough space can be freed, it
shrinks `sessions.db` too. It never deletes a conversation, and there's
nothing you need to do.

## See also

- [Permissions](permissions.md): approvals, including the ones that last for a
  session.
- [Configuration](configuration.md): providers, the Model Database, vision
  fallback, and every setting.
