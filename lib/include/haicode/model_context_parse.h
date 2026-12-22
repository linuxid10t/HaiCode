#pragma once
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

namespace haicode {

// Distinguishes OpenAI-compatible servers that carry context-window metadata
// in different places. All flavors share stream()/translate_messages() — only
// list_models() context parsing and lazy get_model_context() differ.
enum class ServerFlavor {
    Generic,     // plain OpenAI / no context discovery
    VLLM,        // /v1/models carries max_model_len
    OpenRouter,  // /v1/models carries context_length
    LMStudio,    // native /api/{v0,v1}/models carries contextLength/maxContextLength
    LlamaCpp,    // /props carries default_generation_settings.n_ctx
    Ollama,      // POST /api/show carries model_info["llama.context_length"]
};

// Parse context window from a single /v1/models `data[]` entry, based on the
// server flavor. Returns 0 if not present/unparseable.
int parse_model_context_inline(const nlohmann::json& m, ServerFlavor flavor);

// Parse Ollama's /api/show response: model_info["llama.context_length"].
int parse_ollama_show(const nlohmann::json& j);

// Parse llama.cpp's /props response: default_generation_settings.n_ctx.
int parse_llamacpp_props(const nlohmann::json& j);

// The subset of llama.cpp's GET /props HaiCode acts on. `vision` and
// `supports_tools` are tri-state (-1 unknown) so a server that omits a field
// never reads as a false "no". `effort_levels_reported` distinguishes a build
// that predates chat_template_caps.reasoning_effort_levels (fall back to the
// model-id heuristics) from a template that honors no effort level at all
// (send none).
struct LlamaCppProps {
    int n_ctx = 0;
    int vision = -1;
    int supports_tools = -1;
    // The template implements the enable_thinking switch (Qwen3-style
    // on/off reasoning). Detected from the template text because /props
    // exposes no such cap; -1 when no template was served.
    int supports_thinking = -1;
    bool effort_levels_reported = false;
    std::vector<std::string> effort_levels;
    std::string model_alias;
    std::string build_info;

    bool usable() const {
        return n_ctx > 0 || vision >= 0 || supports_tools >= 0
            || supports_thinking >= 0 || effort_levels_reported;
    }
};

// Pure parser for the /props body. Never throws; malformed or missing keys
// leave their defaults. `effort_levels` keeps the server's order and drops
// anything outside the known UI levels.
LlamaCppProps parse_llamacpp_props_full(const nlohmann::json& j);

// Parse LM Studio's native /api/v0/models or /api/v1/models response.
// Returns the loaded `contextLength` of the model matching `model_id`,
// falling back to `maxContextLength`. 0 if not found/unparseable.
int parse_lmstudio_native_models(const nlohmann::json& j,
                                 const std::string& model_id);

// Placeholder turns translate_messages inserts where two user (or two plain
// assistant) messages would otherwise meet, and before a leading assistant
// (in practice the compaction summary heading the context).
inline constexpr const char* kAlternationAssistantStub = "(no reply)";
inline constexpr const char* kAlternationUserStub      = "Continue.";
inline constexpr const char* kAlternationLeadStub =
    "(A summary of the earlier conversation follows.)";

// The reasoning that goes with kAlternationAssistantStub when reasoning is
// replayed: a stub without any is itself an empty thought (see
// Provider::replays_reasoning_text).
inline constexpr const char* kAlternationStubReasoning =
    "The previous turn ended before I wrote a reply.";

// Assistant content block {type, text} carrying a row's plain reasoning text.
inline constexpr const char* kReasoningTextBlock = "reasoning_text";

// Translate Anthropic-shaped messages (see openai.cpp block comment) to the
// OpenAI chat format. The stable `system` prompt becomes message[0] (the
// cacheable prefix); a non-empty `system_dynamic` is appended at the tail so
// it never disturbs the prefix (the engine sends it empty — see
// LLMRequest::system_dynamic). The result always satisfies strict chat
// templates' alternation check (user / tool-call-free assistant messages
// alternate, starting with user), with the stubs above filling gaps.
// kReasoningTextBlock blocks go into the message field named by
// `reasoning_field` (see openai_reasoning_field), as does the assistant
// stub's reasoning; empty drops them.
// Pure function, unit-testable.
std::vector<nlohmann::json> translate_messages(
    const std::string& system,
    const std::string& system_dynamic,
    const std::vector<nlohmann::json>& src,
    const std::string& reasoning_field = "");

} // namespace haicode
