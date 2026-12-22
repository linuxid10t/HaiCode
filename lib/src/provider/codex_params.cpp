#include <haicode/codex_params.h>
#include <haicode/model_capabilities.h>
#include <algorithm>
#include <cctype>
#include <cstdio>

namespace haicode {

bool codex_model_reasons(const std::string& model_id) {
    if (openai_is_reasoning_model(model_id)) return true;
    std::string lower = model_id;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    return lower.find("codex") != std::string::npos
        || codex_developer_instructions(model_id);
}

bool codex_developer_instructions(const std::string& model_id) {
    // "gpt-<major>[.<minor>][-<variant>]": case-insensitive, dotted version
    // compared numerically so gpt-6.10 does not read as gpt-6.1. Digits
    // saturate rather than accumulate without bound (a long numeric run would
    // overflow int). The catalog names the family both ways ("gpt-6.2-astra"
    // and the bare "gpt-6-astra" / "gpt-6-sol" / "gpt-6-luna"), so a missing
    // minor still counts as the 6.x generation.
    std::string lower = model_id;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    if (lower.rfind("gpt-", 0) != 0) return false;
    size_t pos = 4;
    auto read_number = [&lower, &pos](int cap, bool& present) {
        present = pos < lower.size() && isdigit((unsigned char)lower[pos]);
        if (!present) return 0;
        int value = 0;
        while (pos < lower.size() && isdigit((unsigned char)lower[pos])) {
            if (value <= cap) value = value * 10 + (lower[pos] - '0');
            ++pos;
        }
        return value > cap ? cap : value;
    };
    bool present = false;
    const int major = read_number(7, present);
    if (!present || major < 6) return false;
    if (major > 6) return true;
    // major == 6. The catalog names the generation both ways — "gpt-6.2-astra"
    // and the bare "gpt-6-astra" / "gpt-6-sol" / "gpt-6-luna" — so a missing
    // minor counts as 6.x. Only 6.0/6.1 predate the layout change, except the
    // Sol / Terra variants, which moved to it early.
    if (pos >= lower.size() || lower[pos] == '-') return true;
    if (lower[pos] != '.') return false;
    ++pos;
    const int minor = read_number(2, present);
    if (!present) return false;
    if (minor >= 2) return true;
    if (minor != 1 || (pos < lower.size() && lower[pos] != '-')) return false;
    const std::string variant = pos < lower.size() ? lower.substr(pos) : "";
    return variant == "-sol" || variant == "-terra";
}

bool codex_cache_key_is_header_safe(const std::string& cache_key) {
    if (cache_key.empty()) return false;
    for (unsigned char c : cache_key)
        if (c <= 0x20 || c >= 0x7f || c == ':') return false;
    return true;
}

std::vector<std::string> parse_codex_reasoning_levels(const nlohmann::json& model) {
    std::vector<std::string> out;
    if (!model.is_object()) return out;
    auto it = model.find("supported_reasoning_levels");
    if (it == model.end() || !it->is_array()) return out;
    for (auto& lvl : *it) {
        std::string e;
        if (lvl.is_string()) e = lvl.get<std::string>();
        else if (lvl.is_object() && lvl.contains("effort")
                 && lvl["effort"].is_string())
            e = lvl["effort"].get<std::string>();
        if (!e.empty()) out.push_back(e);
    }
    return out;
}

namespace {
// OpenAI effort levels, lowest first.
const char* const kCodexEfforts[] = {"none", "minimal", "low", "medium",
                                     "high", "xhigh"};
int codex_effort_rank(const std::string& e) {
    for (int i = 0; i < 6; ++i)
        if (e == kCodexEfforts[i]) return i;
    return -1;
}
} // namespace

std::string codex_map_effort(const std::string& model_id,
                             const std::string& ui_effort,
                             const std::vector<std::string>& supported) {
    std::string want = ui_effort;
    if (want == "off") want = "none";
    else if (want == "max") want = "xhigh";
    const int rank = codex_effort_rank(want);
    if (rank < 0) return "";  // empty/default or unknown: omit

    std::vector<int> have;
    for (auto& s : supported)
        if (int r = codex_effort_rank(s); r >= 0) have.push_back(r);
    if (have.empty()) {
        if (!codex_model_reasons(model_id)) return "";
        return want == "none" ? "low" : want;
    }
    if (std::find(have.begin(), have.end(), rank) != have.end()) return want;
    // Nearest supported level: the highest below, else the lowest above.
    // A reasoning request never falls to "none" (that would turn it off).
    int below = -1, above = -1;
    for (int r : have) {
        if (r == 0 && rank > 0) continue;
        if (r < rank && r > below) below = r;
        if (r > rank && (above < 0 || r < above)) above = r;
    }
    int pick = below >= 0 ? below : above;
    return pick >= 0 ? kCodexEfforts[pick] : "";
}

nlohmann::json codex_reasoning_item_for_replay(const nlohmann::json& item) {
    if (!item.is_object() || item.value("type", "") != "reasoning")
        return nullptr;
    auto enc = item.find("encrypted_content");
    if (enc == item.end() || !enc->is_string() || enc->get_ref<const std::string&>().empty())
        return nullptr;
    nlohmann::json out;
    out["type"] = "reasoning";
    auto sum = item.find("summary");
    out["summary"] = (sum != item.end() && sum->is_array())
        ? *sum : nlohmann::json::array();
    out["encrypted_content"] = *enc;
    return out;
}

TokenUsage parse_codex_usage(const nlohmann::json& u) {
    TokenUsage usage;
    if (!u.is_object()) return usage;
    auto num = [](const nlohmann::json& obj, const char* key) {
        auto it = obj.find(key);
        return (it != obj.end() && it->is_number_integer())
            ? std::max(0, it->get<int>()) : 0;
    };
    const int total_input  = num(u, "input_tokens");
    const int total_output = num(u, "output_tokens");
    int cached = 0, reasoning = 0;
    if (auto d = u.find("input_tokens_details");
            d != u.end() && d->is_object())
        cached = std::min(num(*d, "cached_tokens"), total_input);
    if (auto d = u.find("output_tokens_details");
            d != u.end() && d->is_object())
        reasoning = std::min(num(*d, "reasoning_tokens"), total_output);
    usage.input      = total_input - cached;
    usage.cache_read = cached;
    usage.output     = total_output - reasoning;
    usage.reasoning  = reasoning;
    return usage;
}

std::vector<nlohmann::json> translate_to_responses_items(
    const std::vector<nlohmann::json>& src)
{
    std::vector<nlohmann::json> out;

    for (auto& m : src) {
        std::string role = m.value("role", "");
        if (!m.contains("content")) continue;
        auto& content = m["content"];

        if (role == "assistant") {
            if (content.is_string()) {
                std::string text = content.get<std::string>();
                if (!text.empty())
                    out.push_back({{"role", "assistant"}, {"content", text}});
                continue;
            }
            if (!content.is_array()) continue;
            // Output order of a Responses turn: reasoning items, then the
            // text message, then one function_call item per tool_use block.
            // Replayed reasoning (encrypted_content captured on an earlier
            // step) lets the model continue its chain instead of re-deriving
            // it every step. Anthropic thinking blocks are dropped — their
            // signatures mean nothing to this backend.
            std::vector<nlohmann::json> reasoning;
            std::string text_acc;
            std::vector<nlohmann::json> calls;
            for (auto& block : content) {
                std::string btype = block.value("type", "");
                if (btype == kOpenAIReasoningBlock) {
                    auto it = block.find("item");
                    if (it != block.end()) {
                        auto item = codex_reasoning_item_for_replay(*it);
                        if (!item.is_null()) reasoning.push_back(std::move(item));
                    }
                } else if (btype == "text") {
                    text_acc += block.value("text", "");
                } else if (btype == "tool_use") {
                    nlohmann::json item;
                    item["type"]      = "function_call";
                    item["call_id"]   = block.value("id", "");
                    item["name"]      = block.value("name", "");
                    item["arguments"] = block.contains("input")
                        ? block["input"].dump() : "{}";
                    calls.push_back(item);
                } else if (btype != "thinking") {
                    fprintf(stderr, "codex: dropping unknown assistant "
                            "content block type '%s'\n", btype.c_str());
                }
            }
            for (auto& r : reasoning) out.push_back(r);
            if (!text_acc.empty())
                out.push_back({{"role", "assistant"}, {"content", text_acc}});
            for (auto& c : calls) out.push_back(c);
            continue;
        }

        // User (or tool-result-carrying) messages.
        if (content.is_string()) {
            out.push_back({{"role", "user"}, {"content", content}});
            continue;
        }
        if (!content.is_array()) continue;

        // function_call_output items must directly follow their calls, so
        // they are emitted before the user text/images follow-up.
        std::vector<nlohmann::json> outputs;
        std::string user_text;
        nlohmann::json image_parts = nlohmann::json::array();
        auto harvest_image = [&image_parts](const nlohmann::json& block) {
            auto src_it = block.find("source");
            if (src_it == block.end() || !src_it->is_object()) {
                fprintf(stderr, "codex: image block without source object, "
                        "dropping\n");
                return;
            }
            image_parts.push_back({
                {"type", "input_image"},
                {"image_url", "data:" + src_it->value("media_type", "image/png")
                              + ";base64," + src_it->value("data", "")}
            });
        };
        for (auto& block : content) {
            std::string btype = block.value("type", "");
            if (btype == "tool_result") {
                std::string output_text;
                auto& bc = block["content"];
                if (bc.is_string()) {
                    output_text = bc.get<std::string>();
                } else if (bc.is_array()) {
                    for (auto& sub : bc) {
                        if (sub.is_string())
                            output_text += sub.get<std::string>();
                        else if (sub.value("type", "") == "text")
                            output_text += sub.value("text", "");
                        else if (sub.value("type", "") == "image")
                            harvest_image(sub);
                        else
                            fprintf(stderr, "codex: dropping unsupported "
                                    "tool_result content block type '%s'\n",
                                    sub.value("type", "(none)").c_str());
                    }
                }
                nlohmann::json item;
                item["type"]    = "function_call_output";
                item["call_id"] = block.value("tool_use_id", "");
                item["output"]  = output_text;
                outputs.push_back(item);
            } else if (btype == "text") {
                if (!user_text.empty()) user_text += "\n";
                user_text += block.value("text", "");
            } else if (btype == "image") {
                harvest_image(block);
            } else {
                fprintf(stderr, "codex: dropping unknown user content block "
                        "type '%s'\n", btype.c_str());
            }
        }
        for (auto& o : outputs) out.push_back(o);
        if (!image_parts.empty()) {
            // Mixed content must stay an array (text + input_image parts).
            nlohmann::json uc = nlohmann::json::array();
            if (!user_text.empty())
                uc.push_back({{"type", "input_text"}, {"text", user_text}});
            for (auto& ip : image_parts) uc.push_back(ip);
            out.push_back({{"role", "user"}, {"content", uc}});
        } else if (!user_text.empty()) {
            out.push_back({{"role", "user"}, {"content", user_text}});
        }
    }
    return out;
}

nlohmann::json build_codex_body(const LLMRequest& request,
                                const std::vector<std::string>& supported_efforts) {
    nlohmann::json body;
    body["model"]  = request.model_id;
    body["stream"] = true;
    // Codex sends store:false — conversation history lives client-side.
    body["store"] = false;

    // The system prompt must be byte-identical between steps. Older models
    // lay the prompt out tools → instructions → input, so `instructions`
    // heads the cached prefix. GPT-6.2+ append `instructions` AFTER input,
    // beyond the cache breakpoints, and bill it uncached every request; there
    // the prompt rides as a leading developer message inside `input` so it
    // sits in the cached prefix ahead of the history (inserted below, after
    // the history is translated, so it stays item 0).
    const bool developer_instructions =
        codex_developer_instructions(request.model_id);
    if (!request.system.empty() && !developer_instructions)
        body["instructions"] = request.system;

    if (request.max_tokens)
        body["max_output_tokens"] = *request.max_tokens;
    // Temperature is ignored by this backend (verified by third-party
    // contract docs); omit rather than send a field it may reject.

    // UI effort → a level this model accepts ("off" → "none", "max" →
    // "xhigh", unsupported levels to the nearest supported one).
    const std::string effort = codex_map_effort(
        request.model_id, request.reasoning_effort, supported_efforts);
    if (!effort.empty())
        body["reasoning"] = {{"effort", effort}};

    // store:false means the server keeps nothing between steps: without the
    // encrypted reasoning content the model re-derives its reasoning from
    // scratch on every step of a tool loop (billed as output tokens).
    if (codex_model_reasons(request.model_id))
        body["include"] = nlohmann::json::array({"reasoning.encrypted_content"});

    // Session-scoped cache routing (the Codex CLI sends its conversation id
    // here). Without it, consecutive steps can land on servers that don't
    // hold the prefix.
    if (!request.cache_key.empty())
        body["prompt_cache_key"] = request.cache_key;

    auto input = translate_to_responses_items(request.messages);
    // Any dynamic content goes LAST (same strategy as the OpenAI provider):
    // everything before it stays byte-identical between steps, and on the
    // next step the new items land where this one was. The Responses API
    // has no strict role alternation, so a separate trailing user item is
    // always legal. (The engine sends `system_dynamic` empty — its per-step
    // state rides `input` as persisted status updates.)
    if (!request.system_dynamic.empty())
        input.push_back({{"role", "user"}, {"content", request.system_dynamic}});
    if (developer_instructions && !request.system.empty()) {
        // Built explicitly: an initializer list would be swallowed by
        // vector::insert's initializer_list overload into two 1-element
        // arrays instead of one two-key object.
        nlohmann::json dev = {{"role", "developer"},
                              {"content", request.system}};
        input.insert(input.begin(), std::move(dev));
    }
    body["input"] = input;

    if (!request.tools.empty()) {
        nlohmann::json tools_arr = nlohmann::json::array();
        for (auto& t : request.tools) {
            tools_arr.push_back({
                {"type", "function"},
                {"name", t.name},
                {"description", t.description},
                {"parameters", t.input_schema},
            });
        }
        body["tools"] = tools_arr;
        body["tool_choice"] = "auto";
        body["parallel_tool_calls"] = true;
    }
    return body;
}

} // namespace haicode
