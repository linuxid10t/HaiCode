#pragma once
#include "provider.h"
#include <nlohmann/json.hpp>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace haicode {

// Pure, server-free helpers extracted from the ChatGPT (Codex backend)
// provider so request building is unit-testable.

// Content-block type the engine uses to carry a replayable Responses-API
// reasoning item inside an assistant content array (only emitted when the
// active provider replays reasoning — see Provider::replays_reasoning_items).
inline constexpr const char* kOpenAIReasoningBlock = "openai_reasoning";

// True for models whose Responses output carries reasoning items (o-series,
// gpt-5*, codex-*). Gates `include: ["reasoning.encrypted_content"]`, which
// non-reasoning models reject.
bool codex_model_reasons(const std::string& model_id);

// Reasoning-effort levels a Codex catalog entry lists for its model
// (`supported_reasoning_levels: [{effort, description}]`, entries may also be
// bare strings). Empty when the entry carries no list.
std::vector<std::string> parse_codex_reasoning_levels(const nlohmann::json& model);

// Maps a UI effort setting to the Responses `reasoning.effort` value, or ""
// to omit the param. "off" → "none" (reasoning disabled) and "max" → "xhigh"
// (OpenAI's top level); other levels pass through. With the model's
// `supported` levels from the catalog, a level the model lacks moves to the
// nearest one it has — down first, then up, and a reasoning level never
// lands on "none" — so "off" on a model without "none" becomes its lowest
// level. Without a catalog list, "off" sends "low" (accepted by every
// reasoning model) and non-reasoning models (codex_model_reasons false) get
// nothing.
std::string codex_map_effort(const std::string& model_id,
                             const std::string& ui_effort,
                             const std::vector<std::string>& supported = {});

// Reduces a streamed `response.output_item.done` reasoning item to the shape
// that can be sent back on a store:false request: {type, summary,
// encrypted_content}. The server-side `id` is dropped (items are not
// persisted with store:false, so referencing it fails). Returns null when
// the item is not a reasoning item or carries no encrypted_content.
nlohmann::json codex_reasoning_item_for_replay(const nlohmann::json& item);

// Reads a Responses-API usage object into disjoint TokenUsage buckets.
// The API's input_tokens includes cached_tokens and its output_tokens
// INCLUDES reasoning_tokens; both are split out here so compute_cost
// (which bills every bucket) charges each token exactly once.
TokenUsage parse_codex_usage(const nlohmann::json& u);

// Translates the engine's Anthropic-shaped context into Responses-API input
// items (see codex.cpp header comment for the mapping).
std::vector<nlohmann::json> translate_to_responses_items(
    const std::vector<nlohmann::json>& src);

// Builds the /codex/responses request body. Cache-relevant layout:
//   - `instructions` carries only the byte-stable system prompt;
//   - a non-empty `system_dynamic` is the LAST input item, so the whole
//     history before it stays a reusable cached prefix (the engine sends it
//     empty — per-step state rides `messages` as persisted status updates);
//   - `prompt_cache_key` = request.cache_key (the session id); the
//     provider also sends it as the `session-id` header, which is what the
//     ChatGPT backend actually keys cache affinity on (CodexTurnRouting);
//   - reasoning models get `include: ["reasoning.encrypted_content"]` so
//     their reasoning can be replayed on the next step (store:false).
// `supported_efforts` is the model's catalog level list (codex_map_effort).
nlohmann::json build_codex_body(
    const LLMRequest& request,
    const std::vector<std::string>& supported_efforts = {});

// Cache affinity + sticky routing for the ChatGPT backend, mirroring the
// Codex CLI (codex-rs core/src/client.rs). `prompt_cache_key` in the body is
// not enough on its own: the backend derives cache affinity from the
// `session-id` REQUEST HEADER, and the first response of a turn returns an
// `x-codex-turn-state` token that pins every later request of that turn
// (each tool-loop step) to the replica holding its prompt cache. Without
// them consecutive steps land on arbitrary replicas and re-process the whole
// history uncached.
//
// Contract (same as the Codex CLI): the token is captured from the first
// response of a turn that carries it, replayed unchanged on every later
// request of the SAME turn, and never sent on a different turn. A turn is
// identified by the caller (the provider passes the engine's per-run stream
// token, which is fresh for every agentic-loop run). Thread-safe: steps of
// different sessions stream concurrently through one provider.
inline constexpr const char* kCodexTurnStateHeader = "x-codex-turn-state";

class CodexTurnRouting {
public:
    // Extra request headers for conversation `cache_key` (the session id)
    // during `turn`: `session-id` / `thread-id` whenever cache_key is set,
    // plus the turn's sticky token once one was recorded for this turn.
    // Empty cache_key → no headers (maintenance calls with no conversation).
    std::map<std::string, std::string> request_headers(
        const std::string& cache_key, const std::string& turn) const;

    // Records a response's headers (lowercased names, HttpClient::post_sse's
    // response_headers). The first turn-state token of a turn is kept; a new
    // turn discards the previous turn's token. Ignored when cache_key or
    // turn is empty.
    void record_response(const std::string& cache_key, const std::string& turn,
                         const std::map<std::string, std::string>& response_headers);

private:
    struct Entry {
        std::string turn;
        std::string state;
    };
    mutable std::mutex mu_;
    std::map<std::string, Entry> by_key_;
};

} // namespace haicode
