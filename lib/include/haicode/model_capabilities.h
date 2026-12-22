#pragma once
#include <string>
#include <cstdint>
#include <vector>

namespace haicode {

// How a model's thinking/reasoning is configured on the wire.
enum class ThinkingMode {
    None,      // no thinking support: never send a thinking param
    Budgeted,  // extended thinking via {type:"enabled", budget_tokens}
               // (3-7 series, 4.5 series) — HaiCode sends no auto config
    Adaptive,  // {type:"adaptive"} accepted (4.6+, 5.x, Fable/Mythos)
};

// Effort bitmask for the Anthropic output_config.effort values a model
// accepts. low/medium/high are always available when effort is supported
// at all; xhigh/max availability is per-model.
constexpr uint8_t kEffortLow    = 1 << 0;
constexpr uint8_t kEffortMedium = 1 << 1;
constexpr uint8_t kEffortHigh   = 1 << 2;
constexpr uint8_t kEffortXHigh  = 1 << 3;
constexpr uint8_t kEffortMax    = 1 << 4;
constexpr uint8_t kEffortAll    = 0x1F;

// How a UI effort of "off" is honored on an adaptive-thinking model.
enum class ThinkingOff {
    LowestEffort,  // thinking can't be disabled (400): "off" → effort "low"
    Disabled,      // {type:"disabled"} accepted (at the default effort)
    BetweenTools,  // Sonnet 5.5: {type:"between_tools"} is the off switch
};

struct AnthropicModelCaps {
    bool supports_effort = false;
    uint8_t effort_mask = 0;
    ThinkingMode thinking = ThinkingMode::None;
    ThinkingOff off = ThinkingOff::LowestEffort;
};

// Longest-prefix (case-insensitive) capability lookup for Anthropic model
// ids, verified against the platform docs' per-model thinking/effort
// tables. Unknown ids fail closed: no effort param, no thinking param.
AnthropicModelCaps anthropic_model_caps(const std::string& model_id);

// Maps a UI effort setting ("off"/"on"/"minimal"/"low"/"medium"/"high"/
// "xhigh"/"max") to the value actually sent in output_config.effort for
// this model, or "" when the param must be omitted (model without effort
// support, or empty/default UI setting). "on" is a llama.cpp-oriented
// setting (a template whose only control is a thinking switch); Anthropic
// thinks by default, so "on" is treated as Default and omitted here.
// "off" is not a valid API value: where the model
// can disable thinking (see anthropic_thinking_type) it omits effort — the
// model default (high) is within what a disabled/between_tools config
// accepts — and otherwise maps to "low", the lowest valid effort.
// Unsupported high levels step down to the nearest valid one.
std::string anthropic_map_effort(const std::string& model_id,
                                 const std::string& ui_effort);

// The `thinking.type` to send for this model and UI effort, or "" to omit
// the param: "adaptive" on adaptive models, except that "off" sends
// "disabled" (4.6–4.8, Sonnet 5, Opus 5) or "between_tools" (Sonnet 5.5)
// where the model accepts it. Models that reject any off switch (Opus 5.5,
// Fable/Mythos) stay adaptive at effort "low". Budgeted and no-thinking
// models never get a thinking param — they don't think without one.
std::string anthropic_thinking_type(const std::string& model_id,
                                    const std::string& ui_effort);

// True for OpenAI reasoning-model families (o1*/o3*/o4*/gpt-5*) that
// require max_completion_tokens instead of max_tokens and reject
// temperature/top_p with 400 unsupported_parameter.
bool openai_is_reasoning_model(const std::string& model_id);

// Maps a UI effort setting to a chat-completions reasoning_effort value,
// or "" when it must be omitted. "off" is not a valid wire value: for
// gpt-5* it maps to "none" (documented default); o-series has no "none",
// so it is omitted there. "on" (a llama.cpp-oriented setting) is treated as
// Default: OpenAI reasoning models think unless told otherwise, so it is
// omitted.
std::string openai_map_effort(const std::string& model_id,
                              const std::string& ui_effort);

// Maps a UI effort setting to the reasoning_effort sent to a llama.cpp
// server, or "" when it must be omitted (empty/default UI setting). The
// server turns "none" into enable_thinking=false and hands any other value
// verbatim to the model's jinja chat template, which decides what it means:
// DeepSeek V4 has a dedicated "max" mode, gpt-oss prints it as free text,
// some templates raise on values they don't list.
//
// Two sources decide which levels a template honors:
//   - `server_reported` + `server_levels` (chat_template_caps.reasoning_
//     effort_levels, newer builds): the template was actually rendered with
//     each candidate and these are the ones it distinguishes, lowest first.
//     An exact match is kept; anything else steps DOWN to the highest listed
//     level below the request, and when none exists the override is omitted
//     so the template default applies. It never steps up: a user asking for
//     "minimal" on a max-only template gets the template's default, not max.
//     "off" is still "none". An explicitly empty list omits every level.
//   - otherwise (older build, or not yet fetched): the model-id heuristics
//     below. "off" → "none", every other level passes through unchanged,
//     except for templates known to reject or not be trained on it:
//     Mistral Small 4 (none/high only — every level → "high"), Tencent Hy3
//     (low/high only — minimal/low → "low", the rest → "high"), and gpt-oss
//     (low/medium/high — minimal → "low", xhigh/max → "high"). A level an
//     unlisted template rejects comes back as the server's error naming the
//     values it accepts.
//
// "on" means "thinking enabled, no level": for a template whose only control
// is the enable_thinking switch (Qwen3-style) that is the whole setting, so
// it is sent as chat_template_kwargs:{enable_thinking:true} with no
// reasoning_effort. It is accepted regardless of what the server reported.
std::string llamacpp_map_effort(const std::string& model_id,
                                const std::string& ui_effort,
                                bool server_reported = false,
                                const std::vector<std::string>& server_levels = {});

} // namespace haicode
