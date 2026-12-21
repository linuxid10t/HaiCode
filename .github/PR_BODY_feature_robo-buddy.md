# Robo-Buddy reviewer, plus an interrupt regression fix

## Summary

Adds **Robo-Buddy**: a second, stronger model the worker can consult through a
`request_review` tool. Also fixes a serious regression where **interrupting a
turn took its provider offline until restart**.

12 commits, 35 files, +2559/−64. Every production change went through the
Robo-Buddy reviewer; its findings are noted below. `ctest`: **61/61**.

---

## Robo-Buddy reviewer

The worker (a cheaper model) can send one focused question per user turn to a
stronger reviewer model, quoting only the hunks the question needs. The
reviewer cannot run commands or edit — it answers from the evidence quoted,
most-severe first.

- `lib/src/engine/robo_buddy.cpp` — packet parsing, request rendering, reply
  validation, result formatting. Pinned wire shapes live in
  `lib/tests/fixtures/robo_buddy/`.
- `lib/src/tool/robo_buddy_tool.cpp` — the `request_review` tool.
- Budgets: 1 call per user turn (+1 clarification when `allow_clarification`).
  Token caps are configurable; `0` (the default) means no cap, a positive
  value is enforced. See "Caps" below.
- The reviewer is **global-only**: a project overlay cannot enable it or
  change its limits.
- Settings UI: enable checkbox, provider picker, model picker. The saved
  model survives discovery failures (see "Settings" below).
- GUI: long tool results now have their own ▶/▼ expand toggle, so the full
  review reply is one click away instead of a truncated first line.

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

### Settings round-trip

The saved reviewer model was cleared on save whenever discovery hadn't
completed, failed, or didn't list the saved id. Now:

- The saved id is **sticky**: a failed fetch cannot clear it, and an
  unadvertised id stays as a selectable entry.
- The invariant is "a placeholder never lands in the model id" — *not* "only
  an explicit pick". Like the primary picker, a successful fetch with nothing
  selected auto-selects the first advertised id (visible before Save). A
  reviewer finding corrected an earlier comment that overclaimed this.
- Fixed `rb_model` (the menu's internal name) leaking into the picker when the
  feature was off — an unpublished `SnapshotMenu` shows its own name.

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

- `test_robo_buddy` — packet parsing, budgets, dedup, A2A wire shapes,
  cancellation through the scoped token, Plan-mode offer + prompt note.
  Verified to fail on the un-fixed engine with the production symptom.
- `test_http_client` — `abort_inflight()` leaves the client usable (beside the
  existing "cancel() is sticky" test); `external_cancel` aborts a silent
  stream before registration; a 4-thread register-vs-cancel hammer.
- `test_settings_robo_buddy` — no-fetch, unlisted-model, failed-fetch,
  disable-feature, empty-model + successful fetch, and no internal name in
  the picker.
- `test_chat_view` — long-result toggle, plain-text body (a `---` must not
  render as a rule).

One unrelated flake observed in `test_permission_requests` (zero `HttpClient`
references, 5/5 clean in isolation).

---

## Reviewer notes

Every production change was sent to Robo-Buddy. Findings acted on:

- Settings invariant comment overclaimed → corrected + test added.
- Two `cancel()` races → fixed (`322fa65`).

Findings verified and scoped out: the two-sessions-one-provider residue above
(the reviewer itself confirmed it predates this branch).

---

## Docs

- `docs/robo-buddy.md` — new.
- `docs/configuration.md` — reviewer config, caps semantics.
