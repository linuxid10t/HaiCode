# Robo-Buddy

Robo-Buddy pairs the session's model (the **worker**) with a stronger
**reviewer** model. The worker owns everything that changes the world: it
investigates, edits, and runs checks. The reviewer has no tools and no
authority; it answers one focused question about code the worker quotes, and
the worker is instructed to verify every finding before acting. The goal is
to spend as little of the expensive model as possible while still catching
what the cheaper model misses.

It is opt-in and off by default.

## How a review runs

1. The worker calls `request_review` with an acceptance criterion, one
   question, optional evidence hunks (`path`, line range, quoted code), and
   a short note on what its local checks said.
2. The permission gate asks the user to approve the outbound packet. The
   permission window renders exactly what will be sent. A configured Deny or
   Ask rule on `request_review` takes effect like any other tool; there is no
   built-in exemption. While the gate would deny it, the tool and its prompt
   block aren't offered at all.
3. `SessionEngine::run_review` (`lib/src/engine/engine.cpp`) checks the
   budgets, builds the reviewer's request, and streams it under the session's
   run token so interrupt, shutdown, and session deletion all cancel it.
4. The reply is parsed into one of three outcomes: `issues` (at most three
   findings), `no_issues_found`, or `needs_context` (one question). It is
   formatted for the worker and returned as the tool result.

The pure logic — input validation, packet rendering, the dedup key, the
reviewer request, and the A2A wire shapes — lives in
`lib/src/engine/robo_buddy.cpp` with no engine dependency, so it is tested
directly. The `request_review` tool (`lib/src/tool/robo_buddy_tool.cpp`)
reaches the engine through a single process-wide hook (`set_review_runner`),
which keeps the tool module free of any engine link.

## Failure is never a pass

A review that is denied, over budget, interrupted, times out, fails, or
returns something unreadable is reported to the worker as **not reviewed**.
The reviewer's output is untrusted advice, never approval, and the worker is
told so in both the tool result and its prompt block
(`kRoboBuddyInstructions`).

Denying a review doesn't end the turn, unlike denying any other tool: a review
is advice the worker asks for on its own. The worker gets the refusal as a
failed result, and further requests in that turn are refused without asking.

## Agent-to-agent protocol

Messages follow the [Agent2Agent (A2A) protocol v0.3.0](https://github.com/a2aproject/A2A/tree/v0.3.0):
the request is a JSON-RPC 2.0 `message/send` whose message carries a
`DataPart` with the review fields; the reply is a `Task` whose state is
`completed`, `input-required` (clarification), `failed`, or `canceled`. A
clarification sends a follow-up message reusing the task and context ids.
Fixtures for each exchange are in `lib/tests/fixtures/robo_buddy/`, and
`test_robo_buddy` asserts the generated wire shapes match them byte for byte.

The pin is to a tagged version, not `main`, so a spec change cannot silently
alter the shapes. To re-validate the fixtures against the upstream schema,
see the README beside them.

**Scope limit.** The A2A specification requires an HTTP(S) transport for
interoperability. This implementation uses A2A's message and task shapes over
an in-process adapter backed by the provider registry; it does not expose an
A2A endpoint and does not interoperate with external A2A agents. The encoding
is kept separate from the engine so a remote transport can be added later
without changing the review logic.

## Token policy for the strong model

| Control | Default | Where |
|---------|---------|-------|
| Calls per user turn | 5, clarifications included (1 to 100) | `RoboBuddyConfig::max_calls_per_turn` |
| Reasoning effort | `effort_mode`: `default` (backend default), `user` (fixed `effort`), `agent` (per-call `reasoning_effort` argument) | `resolve_review_effort` |
| Input per call | no cap (`0`; a positive value is enforced, up to 16,000) | `RoboBuddyConfig::input_tokens` |
| Output per call | no cap (`0`; a positive value is enforced, up to 2,000) | `RoboBuddyConfig::output_tokens` |
| Evidence per packet | 12 hunks, 16,000 characters | `parse_review_input` |
| Findings per reply | 3 | `parse_review_data` |
| Identical packets | Reused within the turn | `review_dedup_key` |

Design choices that keep usage down:

- **No transcript, tools, images, or repository reads reach the reviewer.**
  Only the hunks the worker quotes. A review is a couple of thousand tokens,
  not a whole context.
- **Oversized packets are refused, not trimmed.** Silently dropping evidence
  would make the reviewer answer a different question than the one asked; the
  worker is told the overage and asked to narrow the packet itself.
- **No second call to summarize.** Summarizing evidence for the reviewer would
  itself cost a model call; the worker narrows instead.
- **A clarification sends only the open question and new evidence,** and
  counts against the per-turn budget.
- **Usage is accounted once and separately.** The reviewer's tokens and cost
  go through `record_usage` with `sets_context=false`, so the session total
  includes them but the worker's context meter does not.

The token estimate is characters/4 (`estimate_text_tokens`). It is a budget
check, not a billing figure; the reviewer's reported usage is what is
recorded.

## Trust boundaries

- The reviewer configuration is **global-only**. A project's
  `.haicode/config.json` cannot enable the feature, choose the destination,
  or raise the limits, even when the project is trusted
  (`strip_global_only` in `lib/src/config/config.cpp`).
- Every packet is approved by the user before it leaves the machine, and the
  approval shows the exact content.
- The reviewer cannot act. It returns text; any change is the worker's, under
  the normal permissions.

## Measuring whether it is worth the tokens

Before any automatic triggering is considered, compare three configurations on
the same small set of seeded defects and clean changes:

1. **Worker only** — the baseline.
2. **Compact review** — the default packet (the current implementation).
3. **Broad review** — the same defects with a larger input budget.

For each, record: confirmed defects caught (a finding is *confirmed* only if
it names a real defect in the seeded set), false positives, whether the final
test run passes, wall-clock latency, strong-model tokens per confirmed catch,
and total task cost.

Then vary one dimension at a time — evidence size, number of findings, one
call versus allowing a clarification — and keep the cheapest setting whose
catch rate matches the best. Try smaller packets first and increase context
only where missed defects justify it.

Every review's input, output, and cost are already persisted on the session,
so a run can be measured from the session store without new instrumentation.
Synthetic fixtures come first; paid or external runs need explicit approval.
