# HaiCode 1.1 — Release Tasks and Status

The ordered task list for 1.1. Later tasks build on earlier ones. The scope
comes from the feature review of 2026-12-28 and was checked against `main` at
`8f304b4`. It is a proposal until the open decisions below are settled.

**1.1 in one line:** everything already on `main` since 1.0, plus undo for the
agent's file edits, an Edit button on your messages, agent profiles that fully
work, and MCP servers.

## Status at a glance

Sizes are estimates from reading the code: S is small, M medium, L large.

| Phase | Task | Size | Needs | Status |
|---|---|---|---|---|
| 0 — Get `main` ready | 1 Full test run on Haiku | S | — | Not started |
| | 2 Bring the developer docs up to date | S | — | Not started |
| | 3 Measure Robo-Buddy | S | 1 | Not started |
| | 4 Fix the Skills list in Preferences | S | — | Not started |
| 1 — Undo and edit | 5 Keep a copy before each file change | M | 1 | Not started |
| | 6 Revert a turn from the window | S–M | 5 | Not started |
| | 7 Edit button on your messages | S–M | 1 | Not started |
| 2 — Agent profiles | 8 Apply a profile's model and permissions | S | 1 | Not started |
| | 9 Profile picker | S | 8 | Not started |
| 3 — MCP servers | 10 Keep a server process running | M | 1 | Not started |
| | 11 Let tools come and go safely | S–M | 1 | Not started |
| | 12 MCP client over standard input and output | M | 10, 11 | Not started |
| | 13 MCP settings, trust, and permissions | M | 12 | Not started |
| 4 — If there's time | 14 Prompt templates as slash commands | S | — | Optional |
| | 15 First translation | S | A translator | Optional |
| 5 — Release | 16 Release 1.1.0 | S | All required tasks | Not started |

**If time runs short:** Phase 3 moves to 1.2 as a whole. Nothing in Phases 1–2
depends on it.

## Already on `main` for 1.1

Finished work that 1.1 will ship. No full Haiku test run of all of it together
is recorded yet; that's Task 1.

- **Robo-Buddy:** the main model can ask a stronger one a focused question.
  Off by default (`2ec890f` and later).
- **llama.cpp discovery:** images, tools, and effort levels are read from the
  server (`57fb43a`).
- **ChatGPT sign-in:** the system prompt is cached on GPT-6.2 and later
  (`9d04f5b`).
- **Plans and questions** return to the session that raised them (`1410e89`),
  and a plan decision that fails goes back to review (`a44b825`).
- **Project settings** and `agents.md` are read again at every turn (`f8d02c8`).
- **Long tool results** have their own expand and collapse control (`4361b96`).
- **Effort menu:** a "Minimal" level (`6c13ff0`).
- **Everything in 1.0.1:** the interrupt fix and the local reasoning fixes.

## Open decisions

Each has a proposed answer, so work can start on the tasks that don't depend on
it.

| # | Question | Proposed answer | Blocks |
|---|---|---|---|
| A | Does `/retry` also undo the files the turn changed? | No. Retry stays as it is, and undo is a separate action. | 6 |
| B | How does a profile name a model when two providers offer the same one? | Add an optional `provider` next to `model`, as `robo_buddy` and `vision_fallback` have. | 8 |
| C | Can a project's own settings name MCP servers? | Yes, behind the same trust question as its build command. | 13 |
| D | What happens to later messages when you edit an earlier one? | They're removed, after a question that says so. | 7 |

## Ground rules

- Read `CLAUDE.md` first and follow its build, test, and style conventions.
- HaiCode builds only on Haiku. Build with
  `cmake -B build -S . && make -C build -j$(nproc)` and run the relevant tests
  after every task. Do not launch a second GUI instance.
- One task per commit, or a few small ones. Keep each change within its task.
- Every new behavior gets a test in `lib/tests/` where it can be tested without
  the window. Register it with CTest and add it to the table in `CLAUDE.md`.
- Update `docs/` in the same commit when users will notice the change, and
  `README.md` only if it describes what changed.
- Session choices (Auto-write, YOLO, "for this session" approvals) override
  configured Ask and Deny rules. That was decided on purpose. New features must
  not change it.
- Find code by symbol. Line numbers go stale.

---

## Phase 0 — Get `main` ready

### Task 1. Full test run on Haiku

The last full run in the commit history is 63 of 63 at `77d68ab` (2026-12-22).
`main` now registers 66 tests: 49 for the library and 17 for the GUI.

- Run the whole suite in the default and Release builds. Record the commit, the
  results, and any loopback failures that needed a re-run.
- Fix `test_external_cancel_aborts_silent_stream` in `test_http_client`. It
  sets the cancel flag before the request starts, then requires the request to
  have reached the server. Whether it does is a matter of timing, and it didn't
  in any of the Linux runs on 2026-12-28. Split it in two: a flag set beforehand must return promptly,
  and a flag set after the server accepts must abort the silent stream.
- Check these by hand; they are new since 1.0:
  - Stop a reply while a plan is open for review, then approve the plan.
  - Approve one Robo-Buddy review and decline another. The turn continues both
    times.
  - Pick a provider that is offline. The previous choice comes back.
  - Expand and collapse a long tool result.

**Done when:** both builds pass and the results are recorded here.

### Task 2. Bring the developer docs up to date

- `agents.md` says 59 tests. It should say 66, or give no number.
- `CLAUDE.md` doesn't describe `test_robo_buddy`, `session_routing`,
  `session_picker`, `settings_robo_buddy`, `model_discovery`, `saved_frame`, or
  `gui_version`.
- `CLAUDE.md`'s Tool Details section has no entry for `request_review`.
- `.github/PR_BODY_feature_robo-buddy.md` is a leftover pull request text.
  Delete it if nobody needs it.
- None of the 55 boxes in `RELEASE_1.0_CHECKLIST.md` is ticked. Mark the file
  as history, or tick what was done.

**Done when:** every test CTest lists has a description in `CLAUDE.md`.

### Task 3. Measure Robo-Buddy

`docs/robo-buddy.md` ("Measuring whether it is worth the tokens") describes the
comparison. No results are recorded.

- Run it on a small set of seeded bugs and clean changes. Agree on the spending
  first, because it uses paid models.
- Record bugs caught, false alarms, time, and cost in `docs/robo-buddy.md`.

**Done when:** the results decide how the release notes present the feature. It
stays off by default either way.

### Task 4. Fix the Skills list in Preferences

Reported 2026-12-28: what's inside **Settings → Preferences → Skills** doesn't
fit the window. The cause below comes from reading the code. Reproduce it on
Haiku first, with about 30 skills and a few long names.

- **Likely cause** (`SettingsWindow.cpp`, "Skills tab"): the checkboxes sit in a
  plain layout view inside a `BScrollView` whose height is fixed between 240 and
  320 pixels. Nothing sets the scroll bar's range, so a long list is probably
  squeezed or cut off instead of scrolling.
- Use a list that scrolls by itself, such as a `BListView` with a check mark per
  row, or set the scroll range from the content's real height.
- Size it from the font. A fixed pixel height is wrong for larger fonts.
- Shorten long names with "…" so they don't widen the window. Keep the
  descriptions as tooltips, and keep turning a skill on or off from the keyboard.
- While there, shorten long names in the main window's **Skills** tab too
  (`MainWindow.cpp`). Its plain `BStringItem` rows run past the edge. This wasn't
  part of the report.
- Check the Preferences list with no skills, one, and many, at the default and a large font, and
  while resizing.

**Tests:** a GUI test that fills the Preferences list with 50 skills and checks
that the last one can be scrolled to, turned on, and saved.

**Done when:** every skill in Preferences can be reached, read, and changed at any
window size the app allows.

---

## Phase 1 — Undo and edit

Undo comes first because it protects people's work, and not every project uses git.

### Task 5. Keep a copy before each file change

- Before `write`, `edit`, or `write_agents_md` changes a file, save its current
  content and mode, or record that the file didn't exist. All three write
  through `util::atomic_write_file`.
- Store copies per session under the user data directory, readable only by the
  owner, the way saved tool output is stored (`tool_output.h`). Deleting a
  session deletes its copies, and the orphan sweep covers them.
- Record each change in the database with its session, turn, path, saved copy,
  and a hash of the content afterwards. This is migration 4 in
  `Database::migrate()`.
- Take the "afterwards" hash once the build hook has finished. A formatter run
  by the hook would otherwise look like someone else's edit.
- If the copy can't be saved, still make the edit, but mark it as one that can't
  be undone. Set a size limit per file and treat larger files the same way.
- Add a library call that reverts one turn. It restores a file only if its
  current hash matches the recorded one. Files the agent created are removed.
  Files changed since are left alone and reported.
- Several changes to one file in a turn go back to the content before the first.

**Tests:** edit, create, repeated edits, a file changed afterwards, a missing
copy, mode and Haiku file attributes kept, a symlink target, session deletion,
and a formatter in the build hook.

**Done when:** a turn's changes can be reverted from a test, and no file that
changed afterwards is ever overwritten.

### Task 6. Revert a turn from the window

- Add an action on the turn, and a `/undo` command for the latest one. Refuse
  while the session is running.
- Show the files first: which will be restored, removed, or skipped, and why.
- Say plainly that changes made by `bash` or another program can't be undone.
- Tell the model on its next turn which files were reverted. Add this at the
  end of the conversation and never rewrite earlier messages, or the prompt
  cache is lost (see "Append-only history" in `CLAUDE.md`).
- Document it in `docs/sessions.md`, including how it differs from `/retry`
  (decision A).

**Done when:** undoing a turn that edited, created, and `bash`-changed files
restores the first two and names the limit on the third.

### Task 7. Edit button on your messages

An **[Edit]** control beside **[Copy]** on the messages you sent, so a prompt
can be corrected without typing it again.

- Clicking it puts the message's text and attachments back in the prompt box and
  marks the message as being edited. Nothing changes until you press Send.
  Cancel or Escape brings back whatever draft was there before.
- Sending removes the old message and everything after it, then runs the new
  one. If later messages would go too, ask first (decision D).
- `/retry` keeps the prompt and deletes what follows it
  (`SessionStore::delete_messages_after`). This also replaces the prompt, so the
  delete and the new message must succeed or fail together. A failed save must
  not lose the original.
- Condensed history (checkpoints) made after the edited message goes as well, as
  it does for `/retry`.
- Refuse while the session is running, and say why.
- `ChatEntry` doesn't record which stored message it shows. Add that, for both
  live messages and reloaded sessions.
- Draw and click it the way `AddCopyControl` and `CopyControlRange` do, without
  moving the view. Only messages you sent get it: not the model's replies, and
  not messages HaiCode adds itself, such as a plan approval.
- Files changed by the removed turns stay changed. Say so in the question, and
  offer Task 6's undo there if it's ready.
- Slash commands that ran a skill show the command as you typed it, and the skill
  is looked up again on Send.
- Document it in `docs/sessions.md`, next to `/retry`.

**Tests:** editing the latest and an earlier message, cancelling, a message with
attachments or a skill, an edit from before a compaction, a failed save, and a
running session. In the window: the control stays correct after a reload, while a
reply streams, and next to **[Copy]**.

**Done when:** any message you sent can be corrected and sent again, and
cancelling leaves the conversation exactly as it was.

---

## Phase 2 — Agent profiles

`agents` in the settings file accepts `model`, `system_prompt`, `max_steps`,
`permissions`, and `color`. Only `system_prompt` and `max_steps` do anything. A
Deny rule written in a profile is silently ignored.

### Task 8. Apply a profile's model and permissions

- `create_session` uses the profile's `model` (and `provider`, decision B) when
  the caller doesn't name one. A model picked in the window still wins.
- The profile's rules join the configured rules for sessions that use it, after
  the global and project rules, so the last match wins. Session choices still
  override them (see Ground rules).
- `ToolRegistry::evaluate` and the Permissions window's inspector must agree,
  and the inspector names the profile as the source.
- A profile whose provider isn't available reports it. It must not quietly use
  another provider.
- Use `color` in the picker (Task 9) or remove it. Don't leave it ignored.

**Tests:** a profile's Deny blocks a tool in its own session and not in another.
Model and provider selection. An untrusted project's profiles stay ignored.

**Done when:** every key a profile accepts has an effect.

### Task 9. Profile picker

- Offer a choice of profile when starting a session, if any are defined. With
  none, the window looks as it does today.
- Show the session's profile in the window. Changing it mid-session is out of
  scope, because it replaces the system prompt.
- Document profiles in `docs/configuration.md` with one complete example.

**Done when:** someone can define a read-only reviewer profile and use it
without editing the `agent` setting.

---

## Phase 3 — MCP servers

The largest gap: without it, every integration has to be built in. Local servers
over standard input and output only. Remote servers and sign-in are for later.

### Task 10. Keep a server process running

- `util::run_subprocess` gives commands no input and waits for them to exit, so
  this needs a new class. Reuse its process group, closed file descriptors, and
  kill handling.
- Read and write whole messages without blocking the caller. Cap message size.
  Keep standard error for diagnostics.
- Stop servers cleanly on quit within the existing 10-second limit. Leave no
  process behind.

**Tests:** a small test server that replies, stays silent, sends partial
messages, floods output, crashes, and ignores a polite stop.

### Task 11. Let tools come and go safely

- `ToolRegistry` keeps its tools in a map with no lock. That is safe only
  because all tools are registered at startup.
- Use an immutable snapshot that is swapped, as the provider registry does.
- A turn keeps the tool list it started with. Changing the list mid-turn also
  loses the prompt cache.

**Tests:** sessions running while tools are added and removed.

### Task 12. MCP client over standard input and output

- Check the current MCP specification first, and pin the version supported.
- Support connecting, listing tools, and calling them. Leave out resources,
  prompts, and sampling.
- Name tools after their server so two servers can't collide or replace a
  built-in tool.
- Interrupt cancels a call, and each call has a time limit.
- A server's names, descriptions, and results are untrusted text. Results get
  the same size limits and text clean-up as other tools.
- A crashed server fails its calls with a clear message and is restarted at most
  a few times. It never takes a session down.

**Tests:** the test server from Task 10, plus one real server by hand.

### Task 13. MCP settings, trust, and permissions

- Add an `mcp` setting: name, command, arguments, environment, on or off.
- A server in a project's settings needs trust (decision C). Add it to
  `has_gated_keys` and the trust fingerprint, and show the full command in the
  trust question.
- Every MCP tool asks for approval unless a rule allows it. The approval window
  shows the server, the tool, and the full input.
- MCP tools stay unavailable in Plan and Chat modes. `tool_allowed_in_mode`
  already refuses unknown tools there; add a test so it stays that way.
- Add a Preferences page to manage servers and see whether each one is running.
- Document it in `docs/configuration.md` and `docs/permissions.md`.

**Tests:** an untrusted project's server never starts. A changed command asks
again. The mode limits hold with YOLO on.

**Done when:** someone can add a local server in Preferences and use its tools,
and a freshly cloned project can't start one without being asked.

---

## Phase 4 — If there's time

### Task 14. Prompt templates as slash commands

`/name` already runs a skill for one message. Add templates that become the
message itself, with placeholders for arguments. Decide what happens when a
template and a skill share a name; `/retry` and `/undo` always win.

### Task 15. First translation

The groundwork shipped in 1.0, but no language is included. This needs a
translator. Some status and transcript text is still English only and should be
made translatable first.

---

## Phase 5 — Release

### Task 16. Release 1.1.0

`CMakeLists.txt` already says 1.1.0 (`8f304b4`).

- [ ] Every required task is done, or Phase 3 is moved to 1.2 here.
- [ ] The full suite passes on Haiku in both builds.
- [ ] Update the package name in `README.md` and the example archive in
      `packaging/haiku/README.md`. Mention the new features in `README.md`.
- [ ] Build the package. Install it over 1.0.1 with real sessions, and once on a
      clean system. Task 5 changes the database, so back up the sessions first
      and check that old ones open.
- [ ] Write the release notes. Say that going back to 1.0 after the database
      change is untested, unless it has been tested.
- [ ] Tag `v1.1.0`, publish the GitHub release with the package attached, then
      download that package and install it once.
- [ ] Update the HaikuPorts recipe with the tag's checksum.

---

## Left for 1.2

- **Hooks** before and after tools, building on the build command.
- **Subagents**, so large research stays out of the main conversation.
- **Code search through a language server** such as clangd. It can reuse Task 10.
- **Remote MCP servers** and their sign-in.

## Not planned

**A command-line interface.** Not wanted at this time (decided 2026-12-28).

**Sandboxing at the operating system level.** Haiku has no equivalent
of what other agents use on Linux and macOS, so approvals remain the boundary.
