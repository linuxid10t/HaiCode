#pragma once
#include "provider.h"
#include <nlohmann/json.hpp>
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

// True for the GPT-6.2+ Codex family (gpt-6.2+, gpt-7+, and the bare
// "gpt-6" / "gpt-6-astra" catalog names, which are the same generation).
// On these models the backend appends top-level `instructions` AFTER
// `input`, beyond the cache breakpoints, and bills them uncached on every
// request — so build_codex_body sends the system prompt as a leading
// developer message inside `input` instead.
bool codex_developer_instructions(const std::string& model_id);

// True when `cache_key` can ride an HTTP header line as-is: non-empty,
// printable ASCII, no colon, CR, LF or NUL. CodexProvider sends the cache
// key as session-id / thread-id / x-client-request-id, and the transport
// serializes header values verbatim, so anything else skips those headers
// (the body's prompt_cache_key is unaffected).
bool codex_cache_key_is_header_safe(const std::string& cache_key);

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
//   - the byte-stable system prompt is `instructions` (older models: it heads
//     the cached prefix) or, on GPT-6.2+ (codex_developer_instructions), the
//     FIRST input item as a developer message, because those models append
//     `instructions` after `input` and bill it uncached on every request;
//   - a non-empty `system_dynamic` is the LAST input item, so the whole
//     history before it stays a reusable cached prefix (the engine sends it
//     empty — per-step state rides `messages` as persisted status updates);
//   - `prompt_cache_key` = request.cache_key (the session id) routes every
//     step of a session to the same prompt cache;
//   - reasoning models get `include: ["reasoning.encrypted_content"]` so
//     their reasoning can be replayed on the next step (store:false).
// `supported_efforts` is the model's catalog level list (codex_map_effort).
nlohmann::json build_codex_body(
    const LLMRequest& request,
    const std::vector<std::string>& supported_efforts = {});

} // namespace haicode
