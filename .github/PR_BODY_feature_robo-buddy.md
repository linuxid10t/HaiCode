# Robo-Buddy reviewer, interrupt regression fix, configurable effort

## Summary

Adds **Robo-Buddy**: a second, stronger model the worker can consult through a
`request_review` tool. Fixes a serious regression where **interrupting a turn
took its provider offline until restart**. Makes the reviewer's reasoning
effort configurable and adds a `Minimal` level to both effort menus.

18 commits, 39 files, +3052/−80. Every production change went through the
Robo-Buddy reviewer; its findings are noted below. `ctest`: **61/61**.

---

## Robo-Buddy reviewer

The worker (a cheaper model) can send one focused question per user turn to a
stronger reviewer model, quoting only the hunks the question needs. The
reviewer cannot run commands or edit — it answers from the evidence quoted,
most-severe first.

- `lib/src/engine/robo_buddy.cpp` — packet parsing, request rendering, reply
  validation, result formatting. Pinned wire shapes in
  `lib/tests/fixtures/robo_buddy/`.
- `lib/src/tool/robo_buddy_tool.cpp` — the `request_review` tool.
- Budgets: 1 call per user turn (+1 clarification when `allow_clarification`).
- Global-only: a project overlay cannot enable it or change its limits.
- GUI: long tool results have their own ▶/▼ expand toggle, so the full review
  reply is one click away instead of a truncated first line.

### Bugs found and fixed while landing it

- **Reviewer instructions never reached the worker.** `agentic_loop` builds
  the system prompt twice — once before the loop, once per step (for
  `{{STEPS_LEFT}}`). The reviewer block was only in the first. Every request
  the worker saw offered the tool schema without the instructions.
- **Plan mode said the tool was unavailable.** The Plan-mode block's
  "Available tools" list is static text predating the reviewer, so the model
  saw the tool in the schema, read it wasn't listed, and trusted the prose.
  A Plan-mode note now reconciles the two.
- **Default output cap of 400 starved reasoning models.** The cap covers
  thinking + reply, so a multi-constraint review spent the whole budget
  deliberating and never emitted JSON — a thorough review read as a failed
  one.

### Caps

| | Default | Positive value |
|---|---|---|
| `input_tokens` | `0` = no cap | enforced, ≤ 16,000 |
| `output_tokens` | `0` = no cap | enforced, ≤ 2,000 |

On `0`, `max_tokens` is left **unset** so the provider applies its own default.
A present-but-zero value would be sent verbatim and rejected by every backend.

### Reasoning effort

Three modes, since "agent decides" and "model default" are distinct intents:

| `effort_mode` | Behavior |
|---|---|
| `default` | Send nothing; the backend uses its own default. Fallback for bad values. |
| `user` | Always send `effort` — `off`, `minimal`, `low`, `medium`, `high`, `xhigh`, `max`. |
| `agent` | The worker passes a per-call `reasoning_effort` to `request_review`; omitted = default. |

The prompt note describing the argument is appended **only** in `agent` mode,
so the worker is never told about a field that would be ignored. A typo'd
level in a hand-edited config maps to "send nothing" rather than a provider
400.

### Settings round-trip

The saved reviewer model was cleared on save whenever discovery hadn't
completed, failed, or didn't list the saved id. Now the saved id is **sticky**
(a failed fetch cannot clear it; an unadvertised id stays selectable). The
invariant is "a placeholder never lands in the model id" — *not* "only an
explicit pick": like the primary picker, a successful fetch with nothing
selected auto-selects the first advertised id. A reviewer finding corrected an
earlier comment that overclaimed this.

Also fixed `rb_model` (the menu's internal name) leaking into the picker when
the feature was off — an unpublished `SnapshotMenu` shows its own name.

### Settings layout

The Robo-Buddy section and the tool-output limits both moved from **General**
to **Tools**, grouping everything tool-related in one place. The effort
control is three exclusive radios with the level popup directly beneath
"User selectable" — the one it belongs to.

### `Minimal` effort level

MainWindow's menu omitted `Minimal` because it isn't an Anthropic level. But the
provider layer already accepted it everywhere — Codex natively, OpenAI
verbatim, Anthropic/llama.cpp folded to `low`. Only the UI lacked it. Both
menus now read Off / Minimal / Low / Medium / High / XHigh / Max.

A related fix: `llamacpp_map_effort` collapsed `minimal` and `low` into one
boolean before consulting the model. Newer templates (Inkling 2 Mini) expose
both as **distinct** levels, so the collapse would silently discard the user's
choice. Known templates that genuinely lack `minimal` still fold it; unlisted
models now provably receive it verbatim.

---

## Interrupt regression fix

**Symptom:** interrupt a session → that one provider returns "network
unavailable" until HaiCode restarts. Other providers keep working.

**Cause:** `HttpClient::cancel()` is **sticky by contract** — every later
request on that client returns `-1` before opening a socket. Correct for
shutdown (the models.dev worker's client is discarded). But all three providers
reused it from their **interrupt** path, and a provider's `HttpClient` is
long-lived and shared across turns. The first interrupt of the only stream in
flight — the ordinary single-session case — poisoned it for good. Each
provider owns its own client, which is why only the interrupted one died.

**Fix:**
- New non-sticky `HttpClient::abort_inflight()` for interrupt; `cancel()`
  stays for shutdown. All three providers route to it.
- Two races closed after reviewer feedback:
  - `cancel()` set the sticky flag **after** releasing the sweep lock; a
    request could register in between, unflagged. Flag is now set under the
    same lock.
  - A stream interrupted **before** its HTTP request registered started an
    uncancelled transfer — the stream flag was only checked at body bytes.
    `post_sse()` now takes the provider's flag as `external_cancel`, polled by
    the progress callback during connect and silent prefill.

**Known residue (not a regression):** with two sessions on one provider,
interrupting a silent one dies on a progress-callback tick rather than
instantly, because `abort_inflight()` is gated on "no other stream in flight".
A per-request abort handle is the complete fix and a separate change.

---

## Testing

`ctest --test-dir build` — 61/61. New coverage:

- `test_robo_buddy` (new) — packet parsing, budgets, dedup, A2A wire shapes,
  cancellation through the scoped token, Plan-mode offer + prompt note,
  effort resolution across all three modes including `minimal`.
- `test_settings_robo_buddy` (new) — no-fetch, unlisted-model, failed-fetch,
  disable-feature, empty-model + successful fetch, no internal name in the
  picker, both effort save paths.
- `test_http_client` — `abort_inflight()` leaves the client usable (beside the
  existing "cancel() is sticky" test); `external_cancel` aborts a silent
  stream before registration; a 4-thread register-vs-cancel hammer.
- `test_chat_view` — long-result toggle, plain-text body (a `---` must not
  render as a rule).
- `test_provider_params` — `minimal` reaches an unlisted llama.cpp model as
  `minimal`, not `low`.

One unrelated flake observed in `test_permission_requests` (zero `HttpClient`
references, 5/5 clean in isolation).

---

## Reviewer notes

Every change to production code was sent to Robo-Buddy. Findings acted on:

- Settings invariant comment overclaimed → corrected + test added.
- Two `cancel()` races → fixed (`322fa65`).

Findings verified and scoped out: the two-sessions-one-provider residue above
(the reviewer itself confirmed it predates this branch).

---

## Docs

- `docs/robo-buddy.md` — new.
- `docs/configuration.md` — reviewer config, caps, effort modes.
