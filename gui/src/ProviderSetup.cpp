#include "ProviderSetup.h"

#include <haicode/codex_auth.h>
#include <haicode/haicode.h>

#include <cstdlib>

std::unique_ptr<haicode::ProviderRegistry>
make_provider_registry(const std::map<std::string, haicode::ProviderConfig>& providers)
{
    auto registry = std::make_unique<haicode::ProviderRegistry>();
    for (auto& [id, pcfg] : providers) {
        std::string key = pcfg.api_key;
        std::string type = pcfg.type.empty()
            ? (id == "anthropic" ? "anthropic"
              : id == "chatgpt" ? "chatgpt" : "openai") : pcfg.type;
        if (key.empty() && id == "anthropic") {
            if (const char* e = std::getenv("ANTHROPIC_API_KEY"); e && *e) key = e;
        }
        if (key.empty() && id == "openai") {
            if (const char* e = std::getenv("OPENAI_API_KEY"); e && *e) key = e;
        }
        if (key.empty() && pcfg.base_url.empty() && type == "anthropic") continue;
        if (type == "chatgpt") {
            if (!haicode::codex_auth_signed_in()) continue;
            registry->register_provider(haicode::make_codex_provider(id, pcfg.base_url));
        } else if (type == "anthropic") {
            registry->register_provider(haicode::make_anthropic_provider(key, pcfg.base_url, id));
        } else if (type == "ollama" || type == "vllm" || type == "openrouter"
                   || type == "lmstudio" || type == "llamacpp") {
            registry->register_provider(
                haicode::make_openai_compat_provider(key, pcfg.base_url, id, type));
        } else {
            registry->register_provider(haicode::make_openai_provider(key, pcfg.base_url, id));
        }
    }
    return registry;
}

bool needs_setup(const haicode::ProviderRegistry& registry)
{
    return registry.available_ids().empty();
}
