#include <haicode/model_capabilities.h>

namespace haicode {

namespace {

bool starts_with_ci(const std::string& s, const char* prefix) {
    size_t n = 0;
    while (prefix[n]) ++n;
    if (s.size() < n) return false;
    for (size_t i = 0; i < n; ++i) {
        char a = s[i];
        char b = prefix[i];
        if (a >= 'A' && a <= 'Z') a += ('a' - 'A');
        if (b >= 'A' && b <= 'Z') b += ('a' - 'A');
        if (a != b) return false;
    }
    return true;
}

bool contains_ci(const std::string& s, const char* needle) {
    for (size_t i = 0; i < s.size(); ++i)
        if (starts_with_ci(s.substr(i), needle)) return true;
    return false;
}

struct CapsEntry {
    const char* prefix;
    uint8_t effort_mask;   // 0 = no effort support
    ThinkingMode thinking;
    ThinkingOff off;
};

constexpr uint8_t kEffortBasic = kEffortLow | kEffortMedium | kEffortHigh;
constexpr ThinkingOff kLow = ThinkingOff::LowestEffort;
constexpr ThinkingOff kDisable = ThinkingOff::Disabled;

// Verified against the platform docs' per-model thinking and effort tables:
//   - adaptive thinking: 4.6+, 5.x, Fable/Mythos (incl. 5.5/5.1), Mythos Preview
//   - budgeted (type:"enabled"): 3-7 series and 4.5 series; adaptive is a
//     400 there, so we never auto-send a thinking param
//   - 3-5 series: no thinking support at all
//   - effort: low/medium/high on every effort-capable model (Opus 4.5 has
//     only those; Sonnet/Haiku 4.5 reject it); xhigh arrived with Opus 4.7,
//     max with 4.6
//   - turning thinking off: {type:"disabled"} on 4.6/4.7/4.8, Sonnet 5 and
//     Opus 5 (Opus 5 only at effort high or below — the default);
//     Sonnet 5.5 rejects it and takes {type:"between_tools"} instead (also
//     only at high or below); Opus 5.5 and Fable/Mythos reject every off
//     switch, so effort is the only control there
//   - omitting `thinking` runs WITHOUT thinking on 4.6/4.7/4.8, so adaptive
//     models always get an explicit config
static const CapsEntry kAnthropicCaps[] = {
    // 5.x — adaptive thinking, all five effort levels.
    {"claude-opus-5",      kEffortAll, ThinkingMode::Adaptive, kDisable},
    {"claude-opus-5-5",    kEffortAll, ThinkingMode::Adaptive, kLow},
    {"claude-sonnet-5",    kEffortAll, ThinkingMode::Adaptive, kDisable},
    {"claude-sonnet-5-5",  kEffortAll, ThinkingMode::Adaptive,
                           ThinkingOff::BetweenTools},
    {"claude-fable-5",     kEffortAll, ThinkingMode::Adaptive, kLow},
    {"claude-mythos-5",    kEffortAll, ThinkingMode::Adaptive, kLow},
    {"claude-mythos",      kEffortAll, ThinkingMode::Adaptive, kLow},  // Mythos Preview
    // 4.7/4.8 — adaptive, all five effort levels.
    {"claude-opus-4-8",    kEffortAll, ThinkingMode::Adaptive, kDisable},
    {"claude-opus-4-7",    kEffortAll, ThinkingMode::Adaptive, kDisable},
    // 4.6 — adaptive, effort incl. max (no xhigh).
    {"claude-opus-4-6",    kEffortAll & ~kEffortXHigh, ThinkingMode::Adaptive, kDisable},
    {"claude-sonnet-4-6",  kEffortAll & ~kEffortXHigh, ThinkingMode::Adaptive, kDisable},
    // 4.5 — budgeted thinking; adaptive is rejected. Effort on Opus only.
    {"claude-opus-4-5",    kEffortBasic, ThinkingMode::Budgeted, kLow},
    {"claude-sonnet-4-5",  0,            ThinkingMode::Budgeted, kLow},
    {"claude-haiku-4-5",   0,            ThinkingMode::Budgeted, kLow},
    // 3-7 — budgeted thinking.
    {"claude-3-7-sonnet",  0,          ThinkingMode::Budgeted, kLow},
    {"claude-3-7-haiku",   0,          ThinkingMode::Budgeted, kLow},
    // 3-5 — no thinking.
    {"claude-3-5-sonnet",  0,          ThinkingMode::None, kLow},
    {"claude-3-5-haiku",   0,          ThinkingMode::None, kLow},
};

} // namespace

AnthropicModelCaps anthropic_model_caps(const std::string& model_id) {
    const CapsEntry* best = nullptr;
    size_t best_len = 0;
    for (const auto& e : kAnthropicCaps) {
        if (!starts_with_ci(model_id, e.prefix)) continue;
        size_t n = 0;
        while (e.prefix[n]) ++n;
        if (!best || n > best_len) {
            best = &e;
            best_len = n;
        }
    }
    AnthropicModelCaps caps;
    if (best) {
        caps.supports_effort = best->effort_mask != 0;
        caps.effort_mask = best->effort_mask;
        caps.thinking = best->thinking;
        caps.off = best->off;
    }
    return caps;
}

std::string anthropic_thinking_type(const std::string& model_id,
                                    const std::string& ui_effort) {
    AnthropicModelCaps caps = anthropic_model_caps(model_id);
    if (caps.thinking != ThinkingMode::Adaptive) return "";
    if (ui_effort == "off") {
        if (caps.off == ThinkingOff::Disabled) return "disabled";
        if (caps.off == ThinkingOff::BetweenTools) return "between_tools";
    }
    return "adaptive";
}

std::string anthropic_map_effort(const std::string& model_id,
                                 const std::string& ui_effort) {
    if (ui_effort.empty() || ui_effort == "default") return "";
    AnthropicModelCaps caps = anthropic_model_caps(model_id);
    if (!caps.supports_effort) return "";

    // "off"/"minimal" are not Anthropic values ("off" must never be sent
    // verbatim — the API rejects it). Where "off" disables thinking, effort
    // is omitted: the model default (high) is the most a disabled or
    // between_tools config accepts. Elsewhere "off" lands on the lowest
    // valid effort so thinking-heavy defaults are still reined in.
    if (ui_effort == "off" && caps.thinking == ThinkingMode::Adaptive
            && caps.off != ThinkingOff::LowestEffort)
        return "";
    if (ui_effort == "off" || ui_effort == "minimal") return "low";

    uint8_t want = 0;
    if      (ui_effort == "low")    want = kEffortLow;
    else if (ui_effort == "medium") want = kEffortMedium;
    else if (ui_effort == "high")   want = kEffortHigh;
    else if (ui_effort == "xhigh")  want = kEffortXHigh;
    else if (ui_effort == "max")    want = kEffortMax;
    else return "";  // unknown setting: omit rather than send garbage

    if (caps.effort_mask & want) return ui_effort;
    // Unsupported level steps down to the nearest valid one; low/medium/
    // high are always present when effort is supported at all.
    if (want == kEffortMax || want == kEffortXHigh) {
        if (caps.effort_mask & kEffortHigh) return "high";
    }
    return "low";
}

bool openai_is_reasoning_model(const std::string& model_id) {
    return starts_with_ci(model_id, "o1")
        || starts_with_ci(model_id, "o3")
        || starts_with_ci(model_id, "o4")
        || starts_with_ci(model_id, "gpt-5");
}

std::string openai_map_effort(const std::string& model_id,
                              const std::string& ui_effort) {
    if (ui_effort.empty()) return "";
    // "none" exists on gpt-5* (documented default effort for gpt-5.1) but
    // not on the o-series, where "off" can only be omitted.
    if (ui_effort == "off")
        return starts_with_ci(model_id, "gpt-5") ? "none" : "";
    if (ui_effort == "minimal" || ui_effort == "low" || ui_effort == "medium"
            || ui_effort == "high" || ui_effort == "xhigh")
        return ui_effort;
    // OpenAI has no "max"; xhigh is its top level.
    if (ui_effort == "max") return "xhigh";
    return "";
}

std::string llamacpp_map_effort(const std::string& model_id,
                                const std::string& ui_effort,
                                bool server_reported,
                                const std::vector<std::string>& server_levels) {
    if (ui_effort.empty()) return "";
    if (ui_effort == "off") return "none";
    // "on": thinking enabled with no level. Returned as-is; the body
    // builder turns it into enable_thinking:true. Valid whatever the server
    // reported — a switch is a switch even when no levels are distinguished.
    if (ui_effort == "on") return "on";
    if (ui_effort != "minimal" && ui_effort != "low" && ui_effort != "medium"
            && ui_effort != "high" && ui_effort != "xhigh" && ui_effort != "max")
        return "";

    // The server rendered the template with every candidate and listed the
    // levels it tells apart (lowest first). Trust that over any guess from
    // the model id: exact match, else the highest listed level BELOW the
    // request, else nothing (the template default) — never a higher level
    // than the user chose. "none" is never listed (it also disables
    // thinking), so it is handled above.
    if (server_reported) {
        static const char* const kOrder[] =
            {"minimal", "low", "medium", "high", "xhigh", "max"};
        int requested = -1;
        for (int i = 0; i < 6; ++i)
            if (ui_effort == kOrder[i]) { requested = i; break; }
        // Strictly downward-only: the highest listed level at or below the
        // request, else nothing (the template default). Even the list's
        // lowest rung is NOT a floor: "minimal" on a {low, high} template
        // is omitted rather than raised to low, because the user asked for
        // less thinking than that template's minimum and the template
        // default is the honest answer.
        std::string best;
        int best_rank = -1;
        for (const auto& lvl : server_levels) {
            int rank = -1;
            for (int i = 0; i < 6; ++i)
                if (lvl == kOrder[i]) { rank = i; break; }
            if (rank < 0 || rank > requested) continue;
            if (rank > best_rank) { best_rank = rank; best = lvl; }
        }
        return best;
    }

    // `minimal` and `low` are DISTINCT levels and must stay distinct: newer
    // templates (Inkling 2 Mini) expose both, and collapsing them here would
    // silently discard a choice the user made. Only the branches below whose
    // templates genuinely lack `minimal` fold it — and each says so.
    //
    // llama.cpp model ids are whatever the server was started with: an
    // alias, a GGUF file name, or an -hf repo ("unsloth/Mistral-Small-4-
    // 119B-2603-GGUF:Q4_K_M"), so match anywhere in the id. These templates
    // raise on unlisted values (a 500 from the server) or were trained on a
    // fixed set; everything else gets the level verbatim.
    if (contains_ci(model_id, "mistral-small-4")
            || contains_ci(model_id, "mistral-small-2603"))
        return "high";                       // template: none/high
    if (contains_ci(model_id, "hy3")) {
        // template: no_think/low/high — no minimal, so it is the nearest.
        return (ui_effort == "minimal" || ui_effort == "low") ? "low" : "high";
    }
    if (contains_ci(model_id, "gpt-oss")) {
        // Reasoning: low/medium/high — no minimal, so it is the nearest.
        if (ui_effort == "minimal" || ui_effort == "low") return "low";
        if (ui_effort == "medium") return "medium";
        return "high";
    }
    // Unlisted templates, including those that expose minimal natively, get
    // the level verbatim so a distinct "minimal" survives to the server.
    return ui_effort;
}

} // namespace haicode
