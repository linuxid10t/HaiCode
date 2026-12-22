#include <haicode/openai_params.h>
#include <haicode/model_capabilities.h>
#include <haicode/util.h>
#include <algorithm>
#include <cctype>

namespace haicode {

std::string openai_reasoning_field(ServerFlavor flavor,
                                   const std::string& model_id) {
    if (flavor == ServerFlavor::LlamaCpp) return "reasoning_content";
    if (flavor == ServerFlavor::VLLM) return "reasoning";
    if (flavor == ServerFlavor::Ollama) {
        std::string id = model_id;
        std::transform(id.begin(), id.end(), id.begin(),
                       [](unsigned char c) { return std::tolower(c); });
        if (id.find("nemotron") == std::string::npos) return "reasoning";
    }
    return "";
}

std::string openai_reasoning_delta(const nlohmann::json& delta) {
    for (const char* key : {"reasoning_content", "reasoning"}) {
        auto it = delta.find(key);
        if (it != delta.end() && it->is_string()
                && !it->get_ref<const std::string&>().empty())
            return it->get<std::string>();
    }
    return "";
}

nlohmann::json build_openai_body(const LLMRequest& request, ServerFlavor flavor,
                                  const ModelCapabilities& capabilities) {
    nlohmann::json body;
    body["model"]  = request.model_id;
    body["stream"] = true;

    const bool reasoning = openai_is_reasoning_model(request.model_id);

    // Reasoning models (o1*/o3*/o4*/gpt-5*) reject max_tokens with 400
    // unsupported_parameter and require max_completion_tokens; they also
    // reject temperature/top_p.
    if (request.max_tokens) {
        if (reasoning)
            body["max_completion_tokens"] = *request.max_tokens;
        else
            body["max_tokens"] = *request.max_tokens;
    }
    if (!reasoning) {
        if (request.temperature)
            body["temperature"] = *request.temperature;
        if (request.top_p)
            body["top_p"] = *request.top_p;
    }

    // Flavored local servers (vLLM/LM Studio running Qwen3,
    // DeepSeek, ...) don't use reasoning_effort: effort "off" suppresses their
    // thinking mode via chat_template_kwargs instead. True OpenAI ignores
    // unknown extra fields, but Generic/OpenRouter get the mapped
    // reasoning_effort only.
    const bool flavored = flavor == ServerFlavor::VLLM
                       || flavor == ServerFlavor::LlamaCpp
                       || flavor == ServerFlavor::LMStudio;
    if (flavor == ServerFlavor::LlamaCpp) {
        // llama.cpp reads reasoning_effort: "none" disables thinking, any
        // other value reaches the chat template (Mistral Small 4 only
        // reasons when it is "high"; DeepSeek V4 has a "max" mode). A level
        // is mirrored into chat_template_kwargs for builds that predate the
        // top-level field — "none" is not, since several templates reject
        // it; enable_thinking:false switches those builds (and templates
        // that only know that flag, like Qwen3) off instead.
        const std::string effort = llamacpp_map_effort(request.model_id,
                                                       request.reasoning_effort,
                                                       capabilities.effort_levels_reported,
                                                       capabilities.effort_levels);
        if (effort == "none") {
            body["reasoning_effort"] = effort;
            body["chat_template_kwargs"] = {{"enable_thinking", false}};
        } else if (effort == "on") {
            // Thinking on, no level: for a template whose only control is
            // the switch this is the whole setting.
            body["chat_template_kwargs"] = {{"enable_thinking", true}};
        } else if (!effort.empty()) {
            body["reasoning_effort"] = effort;
            body["chat_template_kwargs"] = {{"reasoning_effort", effort}};
        }
    } else if (flavor == ServerFlavor::Ollama) {
        // Ollama ignores chat_template_kwargs; "none" is its off switch and
        // is accepted by every model. Levels fail on models without thinking.
        if (request.reasoning_effort == "off")
            body["reasoning_effort"] = "none";
    } else if (flavored) {
        if (request.reasoning_effort == "off")
            body["chat_template_kwargs"] = {{"enable_thinking", false}};
    } else {
        const std::string effort = openai_map_effort(request.model_id,
                                                     request.reasoning_effort);
        if (!effort.empty())
            body["reasoning_effort"] = effort;
    }

    // Include usage in stream_options (supported by OpenAI and most compat
    // endpoints).
    body["stream_options"] = { {"include_usage", true} };

    // llama.cpp (and LM Studio's llama.cpp-backed GGUF runtime) only
    // populate the KV/prefix cache when explicitly asked. LM Studio's
    // OpenAI-compat layer ignores unknown fields with a log warning, so
    // this is safe to send; other flavors keep their exact contract
    // (e.g. OpenAI rejects `cache_prompt`).
    if (flavor == ServerFlavor::LlamaCpp || flavor == ServerFlavor::LMStudio)
        body["cache_prompt"] = true;

    // llama.cpp is silent while it prefills the prompt unless asked to report
    // progress: with return_progress each processed batch streams a chunk
    // ({"choices":[{"delta":{"role":"assistant","content":null}}],
    //   "prompt_progress":{total,cache,processed,time_ms}}), keeping a long
    // prefill visibly alive. Builds that predate the field ignore it. Other
    // flavors don't implement it, so they keep their exact contract.
    if (flavor == ServerFlavor::LlamaCpp)
        body["return_progress"] = true;

    // Translate messages (system is prepended inside)
    body["messages"] = translate_messages(request.system, request.system_dynamic,
                                          request.messages,
                                          openai_reasoning_field(flavor, request.model_id));

    // Tools — wrap each as {"type":"function","function":{...}}
    if (!request.tools.empty()) {
        nlohmann::json tools_arr = nlohmann::json::array();
        for (auto& t : request.tools) {
            nlohmann::json fn;
            fn["name"]        = t.name;
            fn["description"] = t.description;
            fn["parameters"]  = t.input_schema;
            tools_arr.push_back({ {"type", "function"}, {"function", fn} });
        }
        body["tools"]       = tools_arr;
        body["tool_choice"] = "auto";
    }

    return body;
}

long openai_stall_timeout(ServerFlavor flavor) {
    switch (flavor) {
        case ServerFlavor::VLLM:
        case ServerFlavor::LlamaCpp:
        case ServerFlavor::LMStudio:
        case ServerFlavor::Ollama:
            return kLocalServerStallTimeoutSec;
        case ServerFlavor::OpenRouter:
        case ServerFlavor::Generic:
            break;
    }
    return HttpClient::kDefaultStallTimeoutSec;
}

void parse_openai_usage(const nlohmann::json& u, TokenUsage& usage) {
    if (!u.is_object()) return;
    const int total_input = std::max(0, u.value("prompt_tokens", 0));
    usage.output = u.value("completion_tokens", 0);
    usage.cache_read = 0;
    usage.cache_write = 0;
    if (u.contains("prompt_tokens_details")
            && u["prompt_tokens_details"].is_object()) {
        usage.cache_read = std::clamp(
            u["prompt_tokens_details"].value("cached_tokens", 0), 0, total_input);
    }
    usage.input = total_input - usage.cache_read;
}

} // namespace haicode
