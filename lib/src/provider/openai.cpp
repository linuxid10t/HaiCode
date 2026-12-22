#include <haicode/provider.h>
#include <haicode/util.h>
#include <haicode/model_context_parse.h>
#include <haicode/openai_params.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <charconv>
#include <limits>
#include <condition_variable>
#include <optional>
#include <set>
#include <mutex>
#include <cstdio>
#include <map>
#include <memory>
#include <string>

namespace haicode {

// ---------------------------------------------------------------------------
// Message format translation
//
// ContextBuilder emits messages in a loosely Anthropic-shaped format:
//   user    : { "role":"user",      "content": <string|array> }
//   asst    : { "role":"assistant", "content": <string> }
//   tool res: { "role":"user",      "content": [{"type":"tool_result",
//               "tool_use_id":"...", "content":"..."}] }
//
// OpenAI wants:
//   user    : { "role":"user",      "content": <string> }
//   asst    : { "role":"assistant", "content": <string> }
//   tool res: { "role":"tool",      "content": <string>,
//               "tool_call_id":"..." }
//
// We convert on the fly, dropping any message we can't translate cleanly.
//
// Strict chat templates (Mistral/Devstral/Magistral, Gemma, Llama-3 …)
// rendered by llama.cpp / LM Studio / vLLM / Ollama raise "conversation roles
// must alternate" unless the user messages and the assistant messages WITHOUT
// tool_calls alternate, starting with user — tool messages and tool-calling
// assistant messages are skipped by that check. So after the main loop:
// - text riding a tool-result turn (status updates, system_dynamic) is folded
//   into the last tool message instead of becoming a "user" message, which
//   the check would count as a second user turn after the prompt;
// - enforce_alternation() drops assistant messages with neither content nor
//   tool_calls (Mistral templates raise on them separately; nothing in
//   HaiCode emits one today) and inserts a short placeholder turn wherever two
//   counted messages of one role would still meet: a turn that ended without
//   a text reply (reasoning-only final step, propose_plan, interrupt, error)
//   followed by the next prompt, a tool-result image follow-up, or the
//   compaction summary (assistant) leading the conversation.
// Both depend only on the message itself and those before it, so step N's
// translation stays an exact prefix of step N+1's (prompt cache).
// ---------------------------------------------------------------------------

namespace {

// Counted by the strict templates' alternation check.
bool counts_for_alternation(const nlohmann::json& m) {
    std::string role = m.value("role", "");
    if (role == "user") return true;
    if (role != "assistant") return false;
    auto tc = m.find("tool_calls");
    return tc == m.end() || !tc->is_array() || tc->empty();
}

// An assistant message with no tool calls and no content (null, "" or []).
bool is_empty_plain_assistant(const nlohmann::json& m) {
    if (m.value("role", "") != "assistant" || !counts_for_alternation(m))
        return false;
    auto c = m.find("content");
    // json::empty() is false for every string, so test strings directly.
    return c == m.end() || c->is_null()
        || (c->is_string() && c->get_ref<const std::string&>().empty())
        || (c->is_array() && c->empty());
}

void enforce_alternation(std::vector<nlohmann::json>& out, size_t first,
                         bool replay_reasoning) {
    std::vector<nlohmann::json> fixed(out.begin(), out.begin() + first);
    fixed.reserve(out.size() + 2);
    std::string last;  // role of the last counted message ("" = none yet)
    for (size_t i = first; i < out.size(); ++i) {
        auto& m = out[i];
        // Dropped before the parity check so it can't open a gap of its own.
        if (is_empty_plain_assistant(m)) {
            fprintf(stderr, "openai: dropping empty assistant message "
                    "without tool_calls\n");
            continue;
        }
        if (counts_for_alternation(m)) {
            std::string role = m.value("role", "");
            if (last.empty() && role == "assistant") {
                fixed.push_back({{"role", "user"},
                                 {"content", kAlternationLeadStub}});
            } else if (role == last) {
                // Non-empty: Mistral templates also reject an assistant
                // message with empty content and no tool calls.
                if (role == "user") {
                    fixed.push_back({{"role", "assistant"},
                                     {"content", kAlternationAssistantStub}});
                    if (replay_reasoning)
                        fixed.back()["reasoning_content"] = kAlternationStubReasoning;
                } else
                    fixed.push_back({{"role", "user"},
                                     {"content", kAlternationUserStub}});
            }
            last = role;
        }
        fixed.push_back(std::move(m));
    }
    out = std::move(fixed);
}

// Appends `text` to a tool message's string content. False when `m` is not a
// tool message with string content (the caller then keeps a user message).
bool fold_into_tool(nlohmann::json& m, const std::string& text) {
    if (m.value("role", "") != "tool") return false;
    auto& c = m["content"];
    if (!c.is_string()) return false;
    std::string& s = c.get_ref<std::string&>();
    if (!s.empty()) s += "\n\n";
    s += text;
    return true;
}

}  // namespace

std::vector<nlohmann::json> translate_messages(
    const std::string& system,
                   const std::string& system_dynamic,
                   const std::vector<nlohmann::json>& src,
                   bool replay_reasoning)
{
    std::vector<nlohmann::json> out;

    // Message[0] is the cacheable prefix. llama.cpp matches the KV cache on
    // the longest common token prefix, so the stable `system` prompt must
    // lead the conversation and stay byte-identical across turns.
    if (!system.empty())
        out.push_back({ {"role", "system"}, {"content", system} });
    const size_t first = out.size();

    for (auto& m : src) {
        std::string role = m.value("role", "");
        auto& content    = m["content"];

        // Plain string content — pass through
        if (content.is_string()) {
            out.push_back({ {"role", role}, {"content", content} });
            continue;
        }

        // Array content
        if (content.is_array()) {
            if (role == "assistant") {
                // Assistant content array: may contain text + tool_use blocks.
                // Convert to OpenAI format: content string + tool_calls array.
                std::string text_acc;
                std::string reasoning_acc;
                nlohmann::json tc_arr = nlohmann::json::array();
                for (auto& block : content) {
                    std::string btype = block.value("type", "");
                    if (btype == "text") {
                        text_acc += block.value("text", "");
                    } else if (btype == kReasoningTextBlock) {
                        reasoning_acc += block.value("text", "");
                    } else if (btype == "tool_use") {
                        nlohmann::json tc;
                        tc["id"]   = block.value("id", "");
                        tc["type"] = "function";
                        tc["function"] = {
                            {"name", block.value("name", "")},
                            {"arguments", block.contains("input")
                                ? block["input"].dump() : "{}"}
                        };
                        tc_arr.push_back(tc);
                    } else {
                        // Unknown assistant block (thinking, image, etc.).
                        // Warn rather than silently drop so future additions
                        // surface visibly instead of vanishing from the
                        // OpenAI request.
                        fprintf(stderr, "openai: dropping unknown assistant "
                                "content block type '%s'\n",
                                btype.c_str());
                    }
                }
                nlohmann::json asst;
                asst["role"]    = "assistant";
                // Use "" not null: many OpenAI-compatible chat templates (LM
                // Studio / llama.cpp) iterate content and raise a template
                // error on null, surfacing as a confusing "conversation roles
                // must alternate" failure. An empty string is universally safe.
                asst["content"] = text_acc.empty() ? nlohmann::json(std::string(""))
                                                    : nlohmann::json(text_acc);
                if (!reasoning_acc.empty())
                    asst["reasoning_content"] = reasoning_acc;
                if (!tc_arr.empty())
                    asst["tool_calls"] = tc_arr;
                out.push_back(asst);
            } else {
                // User content array. Anthropic allows mixing text,
                // tool_result, image blocks; OpenAI can't carry all of
                // these in one message. tool_result blocks become separate
                // "tool" role messages; remaining text blocks concatenate
                // into the last tool message when there is one (a status
                // update riding the results), else into a single "user"
                // message. Unknown block types warn but don't fail.
                std::string user_text;
                size_t last_tool = std::string::npos;  // index in `out`
                nlohmann::json image_parts = nlohmann::json::array();
                // Images inside tool_result content blocks — OpenAI "tool"
                // messages can't carry them, so they are split into a
                // follow-up user message after the tool responses.
                nlohmann::json tool_image_blocks = nlohmann::json::array();
                for (auto& block : content) {
                    std::string btype = block.value("type", "");
                    if (btype == "tool_result") {
                        nlohmann::json tr;
                        tr["role"]         = "tool";
                        tr["tool_call_id"] = block.value("tool_use_id", "");
                        auto& bc = block["content"];
                        if (bc.is_string()) {
                            tr["content"] = bc;
                        } else if (bc.is_array() && !bc.empty()) {
                            // Concatenate string and text blocks; warn on
                            // anything else (image results, etc.) instead
                            // of silently keeping only the first element.
                            std::string acc;
                            for (auto& sub : bc) {
                                if (sub.is_string())
                                    acc += sub.get<std::string>();
                                else if (sub.value("type", "") == "text")
                                    acc += sub.value("text", "");
                                else if (sub.value("type", "") == "image")
                                    tool_image_blocks.push_back(sub);
                                else
                                    fprintf(stderr,
                                        "openai: dropping unsupported "
                                        "tool_result content block type "
                                        "'%s'\n",
                                        sub.value("type", "(none)").c_str());
                            }
                            tr["content"] = acc;
                        } else {
                            tr["content"] = "";
                        }
                        last_tool = out.size();
                        out.push_back(tr);
                    } else if (btype == "text") {
                        // Newline-separate successive text blocks so a
                        // follow-on attachment block can't fuse into the
                        // prompt text without a boundary.
                        if (!user_text.empty()) user_text += "\n";
                        user_text += block.value("text", "");
                    } else if (btype == "image") {
                        // Anthropic shape {type:"image", source:{media_type,data}}
                        // → OpenAI vision {type:"image_url", image_url:{url:...}}
                        // as a data: URL inside array content.
                        auto src_it = block.find("source");
                        if (src_it != block.end() && src_it->is_object()) {
                            nlohmann::json ip;
                            ip["type"] = "image_url";
                            ip["image_url"] = {
                                {"url", "data:" + src_it->value("media_type",
                                                                "image/png")
                                      + ";base64,"
                                      + src_it->value("data", "")}
                            };
                            image_parts.push_back(ip);
                        } else {
                            fprintf(stderr, "openai: image block without "
                                    "source object, dropping\n");
                        }
                    } else {
                        fprintf(stderr, "openai: dropping unknown user "
                                "content block type '%s'\n",
                                btype.c_str());
                    }
                }
                if (!tool_image_blocks.empty()) {
                    nlohmann::json uc = nlohmann::json::array();
                    uc.push_back({{"type", "text"},
                                  {"text", "[image from tool result]"}});
                    for (auto& blk : tool_image_blocks) {
                        auto src = blk.find("source");
                        if (src != blk.end() && src->is_object()) {
                            uc.push_back({
                                {"type", "image_url"},
                                {"image_url", {
                                    {"url", "data:" + src->value("media_type",
                                                                    "image/png")
                                          + ";base64," + src->value("data", "")}
                                }}
                            });
                        }
                    }
                    out.push_back({{"role", "user"}, {"content", uc}});
                }
                // Text alongside tool results (a status update) folds into
                // the last tool message — see the top of this file.
                if (image_parts.empty() && !user_text.empty()
                        && last_tool != std::string::npos
                        && fold_into_tool(out[last_tool], user_text))
                    user_text.clear();
                if (!image_parts.empty()) {
                    // Mixed content must stay an array (text + image_url
                    // parts); a bare string would collapse the images away.
                    nlohmann::json uc = nlohmann::json::array();
                    if (!user_text.empty())
                        uc.push_back({{"type", "text"}, {"text", user_text}});
                    for (auto& ip : image_parts) uc.push_back(ip);
                    out.push_back({{"role", "user"}, {"content", uc}});
                } else if (!user_text.empty()) {
                    out.push_back({
                        {"role", "user"}, {"content", user_text}
                    });
                }
            }
            continue;
        }
    }

    // A non-empty dynamic system tail may change per request, so it must go
    // at the END of the message list. Everything before it (system + full
    // history) then stays byte-identical across steps and llama.cpp's prefix
    // KV cache keeps hitting. (The engine sends it empty — its per-step
    // state rides `src` as persisted status updates.)
    //
    // Alternation rules require care:
    // - last message user   → append the dynamic text to its content. Two
    //   consecutive "user" messages break templates that enforce strict
    //   role alternation (Llama-3.x, Gemma, Mistral).
    // - last message tool (mid agent loop) → fold into its content; a "user"
    //   message there counts as a second user turn on Mistral templates.
    // - otherwise (assistant / empty history) → its own final "user" message.
    if (!system_dynamic.empty()) {
        bool absorbed = false;
        if (out.size() > first) {
            auto& back = out.back();
            if (back.at("role") == "user") {
                auto& content = back.at("content");
                // String user content (always the case after translation)
                // can absorb the tail inline. Array content would need block
                // surgery; a separate message keeps it correct.
                if (content.is_string()) {
                    content.get_ref<std::string&>() += "\n\n" + system_dynamic;
                    absorbed = true;
                }
            } else {
                absorbed = fold_into_tool(back, system_dynamic);
            }
        }
        if (!absorbed)
            out.push_back({ {"role", "user"}, {"content", system_dynamic} });
    }
    enforce_alternation(out, first, replay_reasoning);
    return out;
}

// ---------------------------------------------------------------------------
// Context-window parsing helpers (pure functions, unit-testable)
// Declared in model_context_parse.h; implemented here.
// ---------------------------------------------------------------------------

// Parse context window from a single /v1/models `data[]` entry, based on the
// server flavor. Returns 0 if not present/unparseable.
int parse_model_context_inline(const nlohmann::json& m, ServerFlavor flavor) {
    if (!m.is_object()) return 0;
    switch (flavor) {
        case ServerFlavor::VLLM:
            if (m.contains("max_model_len") && m["max_model_len"].is_number_integer())
                return m["max_model_len"].get<int>();
            break;
        case ServerFlavor::OpenRouter:
            if (m.contains("context_length") && m["context_length"].is_number_integer())
                return m["context_length"].get<int>();
            break;
        case ServerFlavor::LMStudio:
            // LM Studio's exact field name is unverified from docs; try the
            // common candidates and pick whichever is present.
            for (const char* key : {"context_length", "contextLength",
                                    "max_context_length", "maxContextLength"}) {
                if (m.contains(key) && m[key].is_number_integer())
                    return m[key].get<int>();
            }
            break;
        default:
            break;
    }
    return 0;
}

// Parse Ollama's /api/show response: model_info["llama.context_length"].
int parse_ollama_show(const nlohmann::json& j) {
    if (!j.is_object()) return 0;
    auto it = j.find("model_info");
    if (it == j.end() || !it->is_object()) return 0;
    auto cit = it->find("llama.context_length");
    if (cit == it->end()) return 0;
    if (cit->is_number_integer()) return cit->get<int>();
    // Ollama reports this as a number; some forks stringize it.
    if (cit->is_string()) {
        try { return std::stoi(cit->get<std::string>()); } catch (...) {}
    }
    return 0;
}

// Parse llama.cpp's /props response: default_generation_settings.n_ctx.
int parse_llamacpp_props(const nlohmann::json& j) {
    return parse_llamacpp_props_full(j).n_ctx;
}

namespace {

// A /props boolean as tri-state: 1/0 for a real bool, -1 for anything else.
int props_bool(const nlohmann::json& parent, const char* key) {
    if (!parent.is_object()) return -1;
    auto it = parent.find(key);
    if (it == parent.end() || !it->is_boolean()) return -1;
    return it->get<bool>() ? 1 : 0;
}

bool is_known_effort_level(const std::string& s) {
    return s == "minimal" || s == "low" || s == "medium"
        || s == "high"    || s == "xhigh" || s == "max";
}

} // namespace

LlamaCppProps parse_llamacpp_props_full(const nlohmann::json& j) {
    LlamaCppProps p;
    if (!j.is_object() || j.contains("error")) return p;

    if (auto it = j.find("default_generation_settings");
            it != j.end() && it->is_object()) {
        auto cit = it->find("n_ctx");
        if (cit != it->end()) {
            if (cit->is_number_unsigned()) {
                auto n = cit->get<uint64_t>();
                if (n <= std::numeric_limits<int>::max()) p.n_ctx = static_cast<int>(n);
            } else if (cit->is_number_integer()) {
                auto n = cit->get<int64_t>();
                if (n > 0 && n <= std::numeric_limits<int>::max()) p.n_ctx = static_cast<int>(n);
            } else if (cit->is_string()) {
                const auto& s = cit->get_ref<const std::string&>();
                int n = 0;
                auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), n);
                if (ec == std::errc{} && end == s.data() + s.size() && n > 0) p.n_ctx = n;
            }
        }
    }

    if (auto it = j.find("modalities"); it != j.end() && it->is_object())
        p.vision = props_bool(*it, "vision");

    if (auto it = j.find("chat_template_caps"); it != j.end() && it->is_object()) {
        p.supports_tools = props_bool(*it, "supports_tools");
        auto lit = it->find("reasoning_effort_levels");
        if (lit != it->end() && lit->is_array()) {
            for (const auto& lvl : *lit) {
                if (lvl.is_string()) {
                    const auto& s = lvl.get_ref<const std::string&>();
                    if (is_known_effort_level(s) && std::find(p.effort_levels.begin(),
                            p.effort_levels.end(), s) == p.effort_levels.end())
                        p.effort_levels.push_back(s);
                }
            }
            p.effort_levels_reported = lit->empty() || !p.effort_levels.empty();
        }
    }

    if (auto it = j.find("chat_template"); it != j.end() && it->is_string()) {
        const auto& t = it->get_ref<const std::string&>();
        if (t.find_first_not_of(" \t\r\n") != std::string::npos)
            p.supports_thinking = t.find("enable_thinking") != std::string::npos ? 1 : 0;
    }

    if (auto it = j.find("model_alias"); it != j.end() && it->is_string())
        p.model_alias = it->get<std::string>();
    if (auto it = j.find("build_info"); it != j.end() && it->is_string())
        p.build_info = it->get<std::string>();

    return p;
}

// Parse LM Studio's native /api/v1/models response.
//
// Real shape (verified against a live LM Studio 0.3.x server):
//   { "models": [
//       { "key": "qwen3.6-27b-mtp",
//         "max_context_length": 262144,           // native ceiling
//         "loaded_instances": [                   // [] when not loaded
//           { "id": "qwen3.6-27b-mtp",
//             "config": { "context_length": 80000 },  // runtime window
//             "remaining_ttl_seconds": 2348 }
//         ] }
//   ] }
//
// The OpenAI-compatible /v1/models `id` equals the native `key` exactly, so we
// match model_id against `key`. For the matched model we prefer the runtime
// window (loaded_instances[].config.context_length) since that is what
// actually caps requests; if the model isn't loaded we fall back to
// max_context_length. If no key matches, we prefer the first model that has a
// loaded instance (LM Studio typically serves one active model behind the
// OpenAI endpoint), else the first model's max_context_length.
int parse_lmstudio_native_models(const nlohmann::json& j,
                                 const std::string& model_id) {
    const nlohmann::json* arr = nullptr;
    if (j.is_array()) {
        arr = &j;
    } else if (j.is_object()) {
        auto it = j.find("models");
        if (it == j.end() || !it->is_array()) return 0;
        arr = &*it;
    } else {
        return 0;
    }

    auto as_int = [](const nlohmann::json& v) -> int {
        if (v.is_number_integer()) return v.get<int>();
        if (v.is_number_unsigned()) return static_cast<int>(v.get<uint64_t>());
        if (v.is_string()) {
            try { return std::stoi(v.get<std::string>()); } catch (...) {}
        }
        return 0;
    };

    // First model's loaded runtime window, else its native max (fallbacks).
    int first_loaded = 0;
    int first_max = 0;

    for (auto& m : *arr) {
        if (!m.is_object()) continue;

        int native_max = 0;
        auto mit = m.find("max_context_length");
        if (mit != m.end()) native_max = as_int(*mit);

        // Runtime window from the first loaded instance (if any).
        int runtime = 0;
        auto lit = m.find("loaded_instances");
        if (lit != m.end() && lit->is_array() && !lit->empty()) {
            for (auto& inst : *lit) {
                if (!inst.is_object()) continue;
                auto cfg = inst.find("config");
                if (cfg == inst.end() || !cfg->is_object()) continue;
                auto cl = cfg->find("context_length");
                if (cl != cfg->end()) {
                    runtime = as_int(*cl);
                    break;
                }
            }
        }

        if (first_max == 0) first_max = native_max;
        if (first_loaded == 0) first_loaded = runtime;

        auto kit = m.find("key");
        if (kit == m.end() || !kit->is_string()) continue;
        if (kit->get<std::string>() == model_id)
            return runtime > 0 ? runtime : native_max;
    }
    return first_loaded > 0 ? first_loaded : first_max;
}

class OpenAIProvider : public Provider {
public:
    explicit OpenAIProvider(const std::string& api_key,
                             const std::string& base_url = "https://api.openai.com/v1",
                             const std::string& id = "openai",
                             ServerFlavor flavor = ServerFlavor::Generic)
        : api_key_(api_key), base_url_(base_url),
          id_(id.empty() ? "openai" : id), flavor_(flavor) {
        // Local servers prefill silently for minutes on large prompts — see
        // openai_stall_timeout().
        http_.set_stall_timeout(openai_stall_timeout(flavor_));
    }

    std::string id() const override { return id_; }
    // Compatibility flavors resolve to "openai" for pricing — custom ids
    // (proxies) would otherwise miss the "openai:gpt-5" keys. Flavored local
    // servers additionally short-circuit to free inside lookup_pricing.
    std::string kind() const override {
        switch (flavor_) {
            case ServerFlavor::VLLM:      return "vllm";
            case ServerFlavor::LlamaCpp:  return "llamacpp";
            case ServerFlavor::LMStudio:  return "lmstudio";
            case ServerFlavor::Ollama:    return "ollama";
            case ServerFlavor::OpenRouter:
            case ServerFlavor::Generic:   break;
        }
        return "openai";
    }

    // llama-server passes `reasoning_content` on assistant messages to the
    // chat template. The other flavors disagree on the field (or, on hosted
    // APIs, reject it), so they keep getting the text only.
    bool replays_reasoning_text() const override {
        return flavor_ == ServerFlavor::LlamaCpp;
    }

    void stream(const LLMRequest& request, StreamCallbacks callbacks,
                const std::string& stream_token = "") override {
        // Per-request cancel flag registered under stream_token (see
        // AnthropicProvider::stream — same scheme).
        std::shared_ptr<std::atomic<bool>> flag =
            std::make_shared<std::atomic<bool>>(false);
        {
            std::lock_guard<std::mutex> lock(cancel_mu_);
            cancel_flags_[stream_token].push_back(flag);
        }
        struct FlagPop {
            OpenAIProvider* p;
            std::string token;
            std::shared_ptr<std::atomic<bool>> flag;
            ~FlagPop() {
                std::lock_guard<std::mutex> lock(p->cancel_mu_);
                auto it = p->cancel_flags_.find(token);
                if (it == p->cancel_flags_.end()) return;
                auto& v = it->second;
                for (auto vit = v.begin(); vit != v.end(); ++vit)
                    if (vit->get() == flag.get()) { v.erase(vit); break; }
                if (v.empty()) p->cancel_flags_.erase(it);
            }
        } pop{this, stream_token, flag};

        ModelCapabilities capabilities;
        const auto& effort = request.reasoning_effort;
        if (flavor_ == ServerFlavor::LlamaCpp && is_known_effort_level(effort))
            capabilities = capabilities_from(fetch_llamacpp_props(request.model_id, flag.get()));
        if (flag->load()) return;
        nlohmann::json body = build_openai_body(request, flavor_, capabilities);

        std::map<std::string, std::string> headers = {
            {"Content-Type",   "application/json"},
            {"Accept",         "text/event-stream"},
        };
        if (!api_key_.empty())
            headers["Authorization"] = "Bearer " + api_key_;

        // ---- SSE parse state ----
        // OpenAI sends one chunk per delta:
        //   {"choices":[{"delta":{"content":"..."}, "finish_reason":null}]}
        //   {"choices":[{"delta":{"tool_calls":[{"index":0,"id":"...","type":"function",
        //                "function":{"name":"bash","arguments":""}}]}}]}
        //   {"choices":[{"delta":{"tool_calls":[{"index":0,"function":{"arguments":"..."}}]}]}
        //   {"choices":[{"delta":{},"finish_reason":"tool_calls"}]}
        //   {"usage":{"prompt_tokens":N,"completion_tokens":M}}  (stream_options)

        struct ToolCallState {
            std::string id;
            std::string name;
            std::string arguments;
        };
        std::map<int, ToolCallState> tool_call_map;  // keyed by index

        std::string text_id = util::make_id("txt");
        FinishReason finish_reason = FinishReason::EndTurn;
        TokenUsage usage;
        bool error_occurred = false;

        // replace handler: see anthropic.cpp — degrade, never throw, on any
        // stray invalid UTF-8 byte.
        std::string body_str = body.dump(-1, ' ', false,
            nlohmann::json::error_handler_t::replace);
        long code = 0;
        std::string transport_err;
        http_.post_sse(base_url_ + "/chat/completions", headers, body_str,
            [&](const SSEEvent& ev) -> bool {
                if (flag->load()) return false;
                if (ev.data == "[DONE]") return false;  // clean stop
                if (ev.data.empty()) return true;

                try {
                    auto d = nlohmann::json::parse(ev.data, nullptr, false);
                    if (d.is_discarded()) return true;

                    // Error object (non-streaming error wrapped in SSE)
                    if (d.contains("error")) {
                        std::string msg = d["error"].value("message", "Unknown OpenAI error");
                        if (callbacks.on_error) callbacks.on_error(msg);
                        error_occurred = true;
                        return false;
                    }

                    // Usage chunk (stream_options.include_usage). Per OpenAI spec
                    // this arrives as the final chunk with an empty choices array
                    // ({"choices":[],"usage":{...}}); some compat endpoints also
                    // attach usage to the last content chunk. Read it whenever present
                    // regardless of choices, then continue normal processing below.
                    // parse_openai_usage also lifts prompt_tokens_details.
                    // cached_tokens into cache_read.
                    if (d.contains("usage") && d["usage"].is_object()) {
                        parse_openai_usage(d["usage"], usage);
                    }

                    if (!d.contains("choices") || !d["choices"].is_array()
                            || d["choices"].empty())
                        return true;

                    auto& choice = d["choices"][0];
                    auto& delta  = choice["delta"];

                    // finish_reason
                    if (!choice["finish_reason"].is_null()) {
                        std::string fr = choice["finish_reason"].get<std::string>();
                        if (fr == "tool_calls")
                            finish_reason = FinishReason::ToolUse;
                        else if (fr == "length")
                            finish_reason = FinishReason::MaxTokens;
                        else if (fr == "stop")
                            finish_reason = FinishReason::EndTurn;
                    }

                    // Text delta
                    if (delta.contains("content") && delta["content"].is_string()) {
                        std::string text = delta["content"].get<std::string>();
                        if (!text.empty() && callbacks.on_text_delta)
                            callbacks.on_text_delta(text_id, text);
                    }

                    // Reasoning delta (o-series models). Streamed separately
                    // from content; OpenAI-compatible endpoints use the same
                    // field name when reasoning_effort is set.
                    if (delta.contains("reasoning_content") && delta["reasoning_content"].is_string()) {
                        std::string text = delta["reasoning_content"].get<std::string>();
                        if (!text.empty() && callbacks.on_reasoning_delta)
                            callbacks.on_reasoning_delta(text);
                    }

                    // Tool call deltas
                    if (delta.contains("tool_calls") && delta["tool_calls"].is_array()) {
                        for (auto& tc_delta : delta["tool_calls"]) {
                            int idx = tc_delta.value("index", 0);
                            auto& state = tool_call_map[idx];

                            if (tc_delta.contains("id"))
                                state.id = tc_delta["id"].get<std::string>();

                            if (tc_delta.contains("function")) {
                                auto& fn = tc_delta["function"];
                                if (fn.contains("name") && fn["name"].is_string())
                                    state.name = fn["name"].get<std::string>();
                                if (fn.contains("arguments") && fn["arguments"].is_string()) {
                                    std::string args_chunk = fn["arguments"].get<std::string>();
                                    state.arguments += args_chunk;
                                    if (callbacks.on_tool_input_delta)
                                        callbacks.on_tool_input_delta(
                                            state.id, state.name, args_chunk);
                                }
                            }
                        }
                    }
                } catch (...) {}
                return true;
            }, &code, &transport_err, nullptr, flag.get());

        // Interrupt: the consumer cancelled — stay quiet, no error event.
        if (flag->load()) return;

        // Transport failure / HTTP error: report the real cause instead of
        // finishing with an empty assistant turn (review #8).
        if (code == -1) {
            if (error_occurred) return;  // already reported via on_error
            if (callbacks.on_error)
                callbacks.on_error(util::sanitize_utf8(
                    "connection failed: " + transport_err +
                    " (check base_url / network)"));
            return;
        }
        if (code >= 400) {
            if (error_occurred) return;  // already reported via on_error
            if (callbacks.on_error)
                callbacks.on_error(util::sanitize_utf8(
                    "HTTP " + std::to_string(code) + ": " + transport_err));
            return;
        }

        if (error_occurred) return;

        // Materialise accumulated tool calls
        std::vector<ToolCall> tool_calls;
        for (auto& [idx, state] : tool_call_map) {
            ToolCall tc;
            tc.id       = state.id.empty() ? util::make_id("tc") : state.id;
            tc.name     = state.name;
            tc.raw_input = state.arguments;
            try {
                tc.input = nlohmann::json::parse(state.arguments, nullptr, false);
                if (tc.input.is_discarded()) {
                    tc.input = nlohmann::json::object();
                    tc.parse_failed = true;
                    fprintf(stderr,
                        "[openai] tool_call %s (%s) arguments parse failed; "
                        "raw=%zu bytes: %.200s\n",
                        tc.id.c_str(), tc.name.c_str(),
                        state.arguments.size(), state.arguments.c_str());
                }
            } catch (...) {
                tc.input = nlohmann::json::object();
                tc.parse_failed = true;
                fprintf(stderr,
                    "[openai] tool_call %s (%s) arguments parse threw; "
                    "raw=%zu bytes: %.200s\n",
                    tc.id.c_str(), tc.name.c_str(),
                    state.arguments.size(), state.arguments.c_str());
            }
            tool_calls.push_back(std::move(tc));
        }

        if (callbacks.on_finish)
            callbacks.on_finish(finish_reason, usage, tool_calls);
    }

    void cancel(const std::string& stream_token = "") override {
        // Token-scoped, mirroring AnthropicProvider::cancel: only the
        // matching streams' flags fire; abort_inflight() (non-sticky, so an
        // interrupt cannot poison this client) only when no other stream is
        // in flight (see comment there for the cross-session why).
        std::lock_guard<std::mutex> lock(cancel_mu_);
        size_t total = 0, matching = 0;
        for (auto& [token, flags] : cancel_flags_) {
            total += flags.size();
            if (token == stream_token) matching += flags.size();
        }
        if (stream_token.empty()) {
            for (auto& [token, flags] : cancel_flags_)
                for (auto& f : flags) f->store(true);
        } else {
            auto it = cancel_flags_.find(stream_token);
            if (it == cancel_flags_.end()) return;
            for (auto& f : it->second) f->store(true);
        }
        if (total == matching)
            http_.abort_inflight();
    }

    // Lazily discover the context window for a model. For list-carries-context
    // flavors this is a cache hit after list_models(). For Ollama/llama.cpp it
    // fetches a native endpoint on first access for the active model.
    int get_model_context(const std::string& model_id) const override {
        return discover_context(model_id, nullptr);
    }

    ModelDiscoveryResult discover_model(const std::string& model_id,
            bool want_context, const std::atomic<bool>* cancel) const override {
        if (cancel && cancel->load()) return {};
        if (flavor_ == ServerFlavor::LlamaCpp) {
            // Capabilities-only (context override is winning): a probe
            // already in flight is the GUI's own or the stream's — waiting on
            // it would spend the join budget to learn nothing the provisional
            // view doesn't already show. Serve the cache now; the reply that
            // lands when the probe completes refreshes the view.
            if (!want_context && props_probe_inflight(model_id)) {
                auto props = cached_llamacpp_props(model_id);
                return {0, props ? capabilities_from(*props) : ModelCapabilities{}};
            }
            auto props = fetch_llamacpp_props(model_id, cancel);
            return {props.n_ctx > 0 ? props.n_ctx : peek_model_context(model_id),
                    capabilities_from(props)};
        }
        return {want_context ? discover_context(model_id, cancel) : 0, {}};
    }

    bool props_probe_inflight(const std::string& model_id) const {
        std::lock_guard<std::mutex> lock(context_cache_mu_);
        return props_inflight_.count(model_id) != 0;
    }

    int discover_context(const std::string& model_id,
                         const std::atomic<bool>* cancel) const {
        {
            std::lock_guard<std::mutex> lock(context_cache_mu_);
            auto cached = context_cache_.find(model_id);
            if (cached != context_cache_.end())
                return cached->second;
        }

        int ctx = 0;
        if (flavor_ == ServerFlavor::Ollama) {
            ctx = fetch_ollama_context(model_id, cancel);
        } else if (flavor_ == ServerFlavor::LlamaCpp) {
            return fetch_llamacpp_props(model_id, cancel).n_ctx;
        } else if (flavor_ == ServerFlavor::LMStudio) {
            ctx = fetch_lmstudio_context(model_id, cancel);
        }
        if (ctx > 0) {
            std::lock_guard<std::mutex> lock(context_cache_mu_);
            context_cache_[model_id] = ctx;
        }
        return ctx;
    }

    int peek_model_context(const std::string& model_id) const override {
        std::lock_guard<std::mutex> lock(context_cache_mu_);
        auto cached = context_cache_.find(model_id);
        return cached != context_cache_.end() ? cached->second : 0;
    }

    static ModelCapabilities capabilities_from(const LlamaCppProps& p) {
        return {p.vision, p.supports_tools, p.supports_thinking,
                p.effort_levels_reported, p.effort_levels};
    }

    ModelCapabilities get_model_capabilities(const std::string& model_id) const override {
        if (flavor_ != ServerFlavor::LlamaCpp) return {};
        return capabilities_from(fetch_llamacpp_props(model_id));
    }

    ModelCapabilities peek_model_capabilities(const std::string& model_id) const override {
        if (flavor_ != ServerFlavor::LlamaCpp) return {};
        auto p = cached_llamacpp_props(model_id);
        return p ? capabilities_from(*p) : ModelCapabilities{};
    }

    std::vector<std::string> list_models(std::string& error) override {
        error.clear();
        std::map<std::string, std::string> headers = {
            {"accept", "application/json"},
        };
        if (!api_key_.empty())
            headers["Authorization"] = "Bearer " + api_key_;
        std::string url = base_url_ + "/models";
        long code = 0;
        std::string body = http_.get(url, headers, 60, &code);
        std::vector<std::string> result;
        if (code == -1) {
            error = "connection failed (check base_url / network)";
            return result;
        }
        if (code == 401 || code == 403) {
            error = "authentication failed (check api_key)";
            return result;
        }
        if (code == 404) {
            error = "models endpoint not found at " + url +
                    " (check base_url — it must include the API version path, "
                    "e.g. .../v1)";
            return result;
        }
        if (code >= 400) {
            error = "HTTP " + std::to_string(code);
            return result;
        }
        try {
            auto j = nlohmann::json::parse(body, nullptr, false);
            if (j.is_discarded() || !j.contains("data")) {
                if (body.empty())
                    error = "empty response from server";
                else
                    error = "invalid response from server";
                return result;
            }
            for (auto& m : j["data"]) {
                std::string mid = m.value("id", "");
                if (mid.empty()) continue;
                // Skip non-chat model categories
                if (mid.find("whisper")         != std::string::npos) continue;
                if (mid.find("dall-e")          != std::string::npos) continue;
                if (mid.find("tts")             != std::string::npos) continue;
                if (mid.find("text-embedding")  != std::string::npos) continue;
                if (mid.find("embedding")       != std::string::npos) continue;
                if (mid.find("moderation")      != std::string::npos) continue;
                if (mid.find("babbage")         != std::string::npos) continue;
                if (mid.find("davinci")         != std::string::npos) continue;

                // Parse context window from the model object for flavors whose
                // /v1/models response carries it inline.
                int ctx = parse_model_context_inline(m, flavor_);
                if (ctx > 0) {
                    std::lock_guard<std::mutex> lock(context_cache_mu_);
                    context_cache_[mid] = ctx;
                }

                result.push_back(mid);
            }
        } catch (...) {
            error = "invalid response from server";
        }
        return result;
    }

    int fetch_ollama_context(const std::string& model_id,
                             const std::atomic<bool>* cancel) const {
        // Ollama's native /api/show lives at the server root, not under /v1.
        // Derive the native root by stripping a trailing /v1 from base_url_.
        std::string root = base_url_;
        if (root.size() >= 3 && root.compare(root.size() - 3, 3, "/v1") == 0)
            root = root.substr(0, root.size() - 3);
        std::string url = root + "/api/show";
        std::map<std::string, std::string> headers = {{"accept", "application/json"}};
        std::string body = nlohmann::json({{"model", model_id}}).dump();
        long code = 0;
        std::string resp = discovery_http_.post_json(url, headers, body, 30, &code, nullptr, cancel);
        if (code != 200 || resp.empty()) return 0;
        try {
            auto j = nlohmann::json::parse(resp, nullptr, false);
            if (!j.is_discarded()) return parse_ollama_show(j);
        } catch (...) {}
        return 0;
    }

    // Cached /props for a model, or nullopt when no successful fetch is on
    // record. Pure cache read — the peek paths and the UI use this so they
    // never touch the network.
    std::optional<LlamaCppProps> cached_llamacpp_props(const std::string& model_id) const {
        std::lock_guard<std::mutex> lock(context_cache_mu_);
        auto it = props_cache_.find(model_id);
        if (it == props_cache_.end()) return std::nullopt;
        return it->second;
    }

    // GET /props, at most once per backoff window per model. A success is
    // cached for the provider's lifetime (a server's template and
    // modalities only change with a restart, which also changes its model
    // list). A failure — server not up yet, 503 while loading, bad body —
    // is NOT: it records a retry-after stamp so a server that starts after
    // HaiCode is picked up on the next call past the window, instead of
    // being permanently unknown or being re-hit on every step. At most one
    // probe is ever in flight per model.
    //
    // A caller that arrives while that probe is running does NOT wait for it
    // unconditionally. One that can be cancelled (the engine's stream path)
    // waits a short bounded time so a probe that is about to land is shared,
    // then gives up and falls back to the model-id heuristics rather than
    // parking the stream thread for the probe's full HTTP timeout — the GUI's
    // discovery worker holds this slot on every model switch. A caller with
    // no cancel flag could not be released from such a wait, so it takes the
    // immediate cache miss instead.
    LlamaCppProps fetch_llamacpp_props(const std::string& model_id,
                                     const std::atomic<bool>* cancel = nullptr) const {
        using clock = std::chrono::steady_clock;

        {
            std::unique_lock<std::mutex> lock(context_cache_mu_);
            if (props_inflight_.count(model_id)) {
                if (!cancel) return {};
                const auto deadline = clock::now() + kPropsJoinWait;
                while (props_inflight_.count(model_id)) {
                    if (cancel->load()) return {};
                    if (props_cv_.wait_until(lock, deadline) == std::cv_status::timeout
                            && props_inflight_.count(model_id))
                        return {};
                }
            }
            if (cancel && cancel->load()) return {};
            auto it = props_cache_.find(model_id);
            if (it != props_cache_.end()) return it->second;
            auto rit = props_retry_after_.find(model_id);
            if (rit != props_retry_after_.end() && clock::now() < rit->second)
                return {};
            props_inflight_.insert(model_id);
        }
        struct Flight {
            const OpenAIProvider& provider;
            const std::string& model;
            ~Flight() {
                {
                    std::lock_guard<std::mutex> lock(provider.context_cache_mu_);
                    provider.props_inflight_.erase(model);
                }
                provider.props_cv_.notify_all();
            }
        } flight{*this, model_id};

        // llama-server exposes its properties at the server root.
        std::string root = base_url_;
        if (root.size() >= 3 && root.compare(root.size() - 3, 3, "/v1") == 0)
            root = root.substr(0, root.size() - 3);
        std::string url = root + "/props";
        std::map<std::string, std::string> headers = {{"accept", "application/json"}};
        long code = 0;
        bool truncated = false;
        std::string resp = discovery_http_.get(url, headers, 30, &code, &truncated, cancel);
        LlamaCppProps parsed;
        if (code == 200 && !truncated && !resp.empty()) {
            try {
                parsed = parse_llamacpp_props_full(nlohmann::json::parse(resp, nullptr, false));
            } catch (...) {}
        }

        std::lock_guard<std::mutex> lock(context_cache_mu_);
        if (parsed.usable()) {
            props_retry_after_.erase(model_id);
            props_retry_delay_.erase(model_id);
            props_cache_[model_id] = parsed;
            // Keep the context-window cache in step so the meter's peek
            // fast path sees the same value the caps fetch discovered.
            if (parsed.n_ctx > 0) context_cache_[model_id] = parsed.n_ctx;
            return parsed;
        }
        if (cancel && cancel->load()) return {};
        // Failure: double the previous wait, capped, so a flapping server is
        // probed at most once a minute while a starting one is re-checked soon.
        auto dit = props_retry_delay_.find(model_id);
        std::chrono::steady_clock::duration wait = dit != props_retry_delay_.end()
            ? std::min(dit->second * 2, kPropsRetryMax) : kPropsRetryInitial;
        props_retry_delay_[model_id] = wait;
        props_retry_after_[model_id] = clock::now() + wait;
        return {};
    }

    int fetch_lmstudio_context(const std::string& model_id,
                               const std::atomic<bool>* cancel) const {
        // LM Studio exposes context length only via its native REST API
        // (/api/v1/models), not via the OpenAI-compatible /v1/models. Derive
        // the server root by stripping a trailing /v1 from base_url_.
        // (The older /api/v0/models is deprecated and not used.)
        std::string root = base_url_;
        if (root.size() >= 3 && root.compare(root.size() - 3, 3, "/v1") == 0)
            root = root.substr(0, root.size() - 3);
        std::string url = root + "/api/v1/models";
        std::map<std::string, std::string> headers = {{"accept", "application/json"}};
        if (!api_key_.empty())
            headers["Authorization"] = "Bearer " + api_key_;
        long code = 0;
        std::string resp = discovery_http_.get(url, headers, 30, &code, nullptr, cancel);
        if (code != 200 || resp.empty()) return 0;
        try {
            auto j = nlohmann::json::parse(resp, nullptr, false);
            if (!j.is_discarded()) return parse_lmstudio_native_models(j, model_id);
        } catch (...) {}
        return 0;
    }

private:
    std::string api_key_;
    std::string base_url_;
    std::string id_;
    ServerFlavor flavor_ = ServerFlavor::Generic;
    mutable HttpClient  http_;
    // Stream interrupts must not abort a separate caller's native probe.
    mutable HttpClient  discovery_http_;
    // Per-stream cancel flags keyed by stream_token (see AnthropicProvider).
    std::mutex cancel_mu_;
    std::map<std::string, std::vector<std::shared_ptr<std::atomic<bool>>>> cancel_flags_;
    // Discovered context windows, keyed by model_id. Populated during
    // list_models() (for vLLM/OpenRouter/LM Studio) or lazily during
    // get_model_context() (for Ollama/llama.cpp) — both may run on
    // different threads (the settings-save flow fires list_models on a
    // detached thread while the UI thread queries the active model's
    // context), so the map is mutex-guarded.
    mutable std::mutex context_cache_mu_;
    mutable std::map<std::string, int> context_cache_;
    // llama.cpp /props discovery (guarded by context_cache_mu_): successful
    // fetches by model id; a retry-after stamp per model after a failure;
    // and the set of models with a probe in flight (single-flight).
    static constexpr std::chrono::steady_clock::duration kPropsRetryInitial =
        std::chrono::seconds(2);
    static constexpr std::chrono::steady_clock::duration kPropsRetryMax =
        std::chrono::seconds(60);
    // How long a cancellable caller waits for another caller's in-flight
    // /props probe before falling back to the model-id heuristics.
    static constexpr std::chrono::steady_clock::duration kPropsJoinWait =
        std::chrono::milliseconds(750);
    mutable std::map<std::string, LlamaCppProps> props_cache_;
    mutable std::map<std::string, std::chrono::steady_clock::duration> props_retry_delay_;
    mutable std::map<std::string, std::chrono::steady_clock::time_point> props_retry_after_;
    mutable std::condition_variable props_cv_;
    mutable std::set<std::string> props_inflight_;
};

// ---------------------------------------------------------------------------
// Factory
// ---------------------------------------------------------------------------

std::shared_ptr<Provider> make_openai_provider(const std::string& api_key,
                                                const std::string& base_url,
                                                const std::string& id) {
    if (base_url.empty())
        return std::make_shared<OpenAIProvider>(api_key, "https://api.openai.com/v1", id);
    std::string url = base_url;
    while (!url.empty() && url.back() == '/') url.pop_back();
    return std::make_shared<OpenAIProvider>(api_key, url, id);
}

// Factory for flavored OpenAI-compatible providers (vLLM, Ollama, etc.).
// Applies a flavor-specific default base_url when base_url is empty.
// `flavor` string maps to the file-local ServerFlavor enum.
static ServerFlavor flavor_from_string(const std::string& s) {
    if (s == "vllm")        return ServerFlavor::VLLM;
    if (s == "openrouter")  return ServerFlavor::OpenRouter;
    if (s == "lmstudio")    return ServerFlavor::LMStudio;
    if (s == "llamacpp")    return ServerFlavor::LlamaCpp;
    if (s == "ollama")      return ServerFlavor::Ollama;
    return ServerFlavor::Generic;
}

static const char* flavor_name(ServerFlavor flavor) {
    switch (flavor) {
        case ServerFlavor::Ollama:     return "ollama";
        case ServerFlavor::VLLM:       return "vllm";
        case ServerFlavor::OpenRouter: return "openrouter";
        case ServerFlavor::LMStudio:   return "lmstudio";
        case ServerFlavor::LlamaCpp:   return "llamacpp";
        default:                       break;
    }
    return "openai";
}

std::string provider_default_base_url(const std::string& type) {
    if (type == "anthropic") return "https://api.anthropic.com/v1";
    if (type == "chatgpt")   return "https://chatgpt.com/backend-api";
    switch (flavor_from_string(type)) {
        case ServerFlavor::Ollama:      return "http://localhost:11434/v1";
        case ServerFlavor::VLLM:        return "http://localhost:8000/v1";
        case ServerFlavor::OpenRouter:  return "https://openrouter.ai/api/v1";
        case ServerFlavor::LMStudio:    return "http://localhost:1234/v1";
        case ServerFlavor::LlamaCpp:    return "http://localhost:8080/v1";
        default:                        break;
    }
    return "https://api.openai.com/v1";
}

static std::shared_ptr<Provider>
make_openai_compat_provider(const std::string& api_key,
                             const std::string& base_url,
                             const std::string& id,
                             ServerFlavor flavor) {
    std::string url = base_url.empty() ? provider_default_base_url(flavor_name(flavor))
                                       : base_url;
    while (!url.empty() && url.back() == '/') url.pop_back();
    return std::make_shared<OpenAIProvider>(api_key, url, id, flavor);
}

std::shared_ptr<Provider> make_openai_compat_provider(const std::string& api_key,
                                                       const std::string& base_url,
                                                       const std::string& id,
                                                       const std::string& flavor) {
    return make_openai_compat_provider(api_key, base_url, id,
                                        flavor_from_string(flavor));
}

} // namespace haicode
