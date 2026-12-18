# Plan: opencode-style tool output limits for HaiCode

## Why

On ChatGPT (Codex) sessions, usage is dominated by large tool results being resent on every later step. History is append-only, and old tool results are never trimmed until compaction. Today a single tool result can be up to 100 KB (about 25K tokens), and `read` has no default line limit.

Other harnesses send much less:

| Harness | Per-result cap | `read` default | What happens to the rest |
|---|---|---|---|
| Codex CLI | 10,000 bytes | No read tool (uses shell) | Cut from the middle; start and end kept |
| opencode | 2,000 lines or 50 KiB | 2,000 lines (also the maximum) | Start and end kept, cut note in the middle, full output saved to a file the model can read later |
| Claude Code (docs) | Bash output 30,000 chars | 2,000 lines | Truncated with a marker |
| HaiCode today | 100 KB | Unlimited (100 KB cap) | Cut at the end with `[output truncated]` |

This plan follows opencode, plus three extras: old sessions get shrunk, saved output is durable, and the limits are configurable.

## Ground rules (from CLAUDE.md; read it first)

- **History is append-only.** Every stored row must render to the same bytes on every request. Never rewrite what an earlier row sends, except the one-time legacy backfill described below, which stores its result so it is stable from then on.
- **Config writes** go through `update_config_file` / `sync_global_scope`, never a bare `std::ofstream`. File writes go through `util::atomic_write_file`.
- **Builds:** all targets build with `-Wall -Wextra` and must stay warning-free.
- **Tests:** use `TEST_REQUIRE` (from `tests/test_check.h`), not `assert`. Register new tests in `lib/CMakeLists.txt` (the `foreach(t ...)` block) and in the CLAUDE.md test table.
- **The GUI looper thread must never block.**
- **The `ToolResult` field order must not change.**
- **Another agent may be editing the same files.** Find code by symbol, not line number, and rebase or merge carefully.

## Behaviour to deliver

### 1. Per-result cap

A tool result over `max_lines` (default 2,000) or `max_bytes` (default 50 KiB) is cut. The model gets the **start**, a cut note, and the **end**, together within the limits. The note gives the removed line range, its size, and the saved file's path, for example:

```
[lines 1001–4000 of 5000 cut (180 KB); full output saved to <path> — use read with offset/limit or grep]
```

If saving fails, the note says why instead. Cuts never split a UTF-8 character and prefer line boundaries.

### 2. Full output saved durably

Saved to `B_USER_DATA_DIRECTORY/haicode/tool-output/<session_id>/tool_<id>.txt`, written with `atomic_write_file` at mode 0600. Nothing in the repo uses `B_USER_DATA_DIRECTORY` yet, so check that it resolves to `~/config/data` on Haiku. A folder lives as long as its session.

### 3. `read` limits itself

- With no `limit`, reads at most `max_lines`; an explicit `limit` is also capped at `max_lines`.
- Never sends more than `max_bytes` in total.
- Lines longer than 2,000 characters are shortened with a marker.
- When it stops early it appends `[showing lines X–Y of N; continue with offset=Y+1]`, which needs the total line count.
- `read` is not cut by the shared step; it pages through the real file instead.

### 4. Which tools are cut

Add `virtual bool truncates_output() const { return false; }` to `Tool`.

- **Opt in:** `bash`, `grep`, `glob`, `ls`, `find`, `git`, `diff`, `symbols`, `process`.
- **Stay out:** tools whose output is JSON (`web_search`, `web_extract`, `screenshot`, `todo_write`, `ask_user`, `propose_plan`, `discard_plan`, `date_time`, `write_agents_md`), because cutting would corrupt the JSON. Also `read`, `write` and `edit`.

### 5. Where cutting happens

In `ToolRegistry::execute` (`lib/src/permission/permission.cpp`), after `execute_impl` and before the UTF-8 sanitize step. Apply it to `output` for both successful and failed results; `error` text is short and stays as is.

### 6. Collect enough to save

These tools currently stop collecting at 100 KB (`MAX_OUTPUT` in `tools.cpp`, and `output_cap` in `util::run_subprocess`), which would leave the saved file incomplete. Raise collection to **1 MiB** for the opted-in tools. Past 1 MiB, the saved file ends with a note that it was cut.

### 7. Build hook

The `[build_hook]` output added to `write`/`edit` results (in the engine's tool loop, via `detail::run_build_hook`) gets the same start-and-end cut and saved file. The end, where compiler errors usually are, must stay visible.

### 8. Read permission for saved output

Add a built-in exemption in `ToolRegistry::evaluate` for `read` and `grep` when the resource resolves inside `<tool-output>/<ctx.session_id>/`.

- It is an *overridable* exemption, like the project-directory read: it applies only when no rule layer matched.
- Check the folder with `path_resolves_within`, which follows symlinks.
- Another session's folder still goes through the gate.
- It must also work in Plan mode.

### 9. Configurable limits

Add a global-only key:

```json
{ "tool_output": { "max_lines": 2000, "max_bytes": 51200 } }
```

- Parse it into `AppConfig` with clamps of 100–20,000 lines and 4 KiB–1 MiB.
- Follow the pattern `models_dev_refresh` uses: `merge()` never copies it from a project layer, it's listed in `global_scope_keys()`, and `global_scope_json` writes it only when it differs from the defaults.
- Tools read it through `ctx.config` (`ToolContext` already carries `const AppConfig* config`), falling back to the defaults when that pointer is null (tests).
- Add two fields to the Settings General tab (`SettingsWindow`), saved through the existing Settings path.
- New results are cut once and stored, so changing the limit affects only later results.

### 10. Shrink old sessions (one-time backfill)

Follow the pattern of `SessionEngine::backfill_attachment_descriptions`:

- At `agentic_loop` start, for each `tool_result` row still in context (after the latest checkpoint) whose `output` is over the current limits and which has no `model_output`:
  - save the full `output` to `<tool-output>/<session_id>/legacy_<message_id>.txt`;
  - then record `data["model_output"]` (the cut text and note) and `data["full_output_path"]` through `SessionStore::update_message_data`, only after the save succeeds. If it fails, skip the row and retry next turn.
- **Never modify `output`.** The transcript and exports keep the original.
- In `ContextBuilder::assemble_messages`, a `tool_result` row sends `model_output` when it's present, otherwise `output`. Update the comment there that says tools cap at 100 KB.
- Each old session takes one cache miss on its first new turn, then stays stable.
- Skip rows that carry `attachments` (screenshots).

### 11. Cleanup

- **Deleted sessions:** `SessionEngine::delete_session` removes the session's tool-output folder after the store delete succeeds. A failure there is logged and doesn't fail the delete.
- **Orphans:** the GUI housekeeping (`HaiCodeApp`, alongside the existing "scratch sweep" that calls `util::sweep_scratch_files`) removes folders under `tool-output/` whose session id is not in the store. Use a new helper such as `util::sweep_orphan_dirs(dir, live_ids, error)`, and never follow symlinks while deleting.

### 12. Small fixes

- Lower `web_extract`'s `max_chars` ceiling from 100 KB to `max_bytes`, or 50 KiB.
- Update tool descriptions that mention "Output over 100 KB is truncated" (git) so the model knows about the cut note and saved file.
- Update the schema descriptions for `read`'s `limit`/`offset`.

## Suggested structure

New `lib/include/haicode/tool_output.h` and `lib/src/tool/tool_output.cpp`. Keep the first three pure so they can be unit-tested:

- `struct ToolOutputLimits { int max_lines; size_t max_bytes; }` and `ToolOutputLimits tool_output_limits(const AppConfig*)`.
- `TruncatedOutput truncate_tool_output(const std::string& text, const ToolOutputLimits&, const std::string& saved_note)`, returning `{ std::string shown; bool truncated; }`.
- `size_t count_lines(const std::string&)`.
- `std::string tool_output_dir()`, `std::string tool_output_session_dir(const std::string& session_id)`.
- `bool save_tool_output(const std::string& session_id, const std::string& stem, const std::string& text, std::string& path_out, std::string& error)`.

Split the room left after the cut note roughly in half between the start and the end, at line boundaries. If one end is much shorter, give the spare room to the other.

## Tasks

- [ ] Add `tool_output.{h,cpp}` (cut, line count, paths, save) to the `haicode` library
- [ ] Add the `tool_output` config key: parse, clamps, global-only merge, `global_scope_keys`, serialization
- [ ] Add the Settings General tab fields for max lines / max bytes
- [ ] Add `Tool::truncates_output()`, apply the cut in `ToolRegistry::execute`, and opt in the nine text tools
- [ ] Raise collection limits to 1 MiB for opted-in tools (`run_subprocess` `output_cap` and the in-tool `MAX_OUTPUT` loops)
- [ ] Apply the cut and saved file to build hook output
- [ ] Rework `read`: default/max line limit, byte limit, long-line shortening, continuation note with total lines
- [ ] Add the built-in read/grep exemption for the session's own tool-output folder
- [ ] Add the legacy backfill pass and `model_output` replay in `assemble_messages`
- [ ] Remove the folder in `delete_session`; add the orphan sweep to housekeeping
- [ ] Lower the `web_extract` ceiling; update tool and schema descriptions
- [ ] Write the tests and update the docs listed below

## Tests

**New `test_tool_output`:**
- under both limits → unchanged;
- over the line limit only; over the byte limit only (a few huge lines);
- start and end both present and the shown text within the limits;
- cut note shows the right line range, size and path; save-failure wording;
- cuts at multi-byte UTF-8 characters; `count_lines` edge cases (empty, no trailing newline, trailing newline);
- `tool_output_limits` defaults with a null config, and clamping.

**`test_file_tools` (read):**
- default limit, explicit limit capped, byte limit, long-line marker;
- continuation note with the correct total and next offset;
- offset past the end.

**`test_subprocess` / registry:**
- `bash` printing 5,000 lines → the result shows start and end with the note;
- the saved file holds all 5,000 lines;
- a JSON tool is never cut.

**`test_config_permission`:**
- a read inside the own session's folder passes with a deny-all callback;
- another session's folder is gated;
- an explicit Deny rule still wins;
- a symlink escaping the folder is gated.

**`test_config_write` / config:** the key parses, is clamped, a project layer can't set it, and it survives `sync_global_scope`.

**`test_session_lifecycle`:** deleting a session removes its folder; an orphan sweep removes only folders of unknown sessions.

**Engine e2e with `FakeProvider`:**
- a legacy oversized row is backfilled once (`model_output` stored, `output` untouched);
- two consecutive requests carry identical bytes for that row (the earlier request is an exact prefix of the later one);
- a failed save leaves the row unchanged.

## Docs

**CLAUDE.md:**
- the "Tool output is truncated to 100 KB" key constraint;
- the `MAX_OUTPUT` mention in Tool Details;
- the ReadTool, BashTool and GrepTool sections;
- the built-in exemptions list;
- the Append-only history paragraph (the `model_output` exception);
- the Config section (the new key);
- the test table.

**`docs/configuration.md`:** the `tool_output` key.

## Checks

- `cmake -B build -S . && make -C build -j$(nproc)` with no warnings.
- `ctest --test-dir build --output-on-failure` passes.
- In the running app (never launch a second copy):
  - on a ChatGPT session, run a command with a lot of output;
  - confirm the transcript shows the cut note and the model can `read` the saved path without a permission prompt;
  - check that the status strip's `(N% cached)` stays high on later steps.

## Out of scope

- Clearing old tool results after the fact (it would break the prompt cache).
- A per-project override of the limits.
