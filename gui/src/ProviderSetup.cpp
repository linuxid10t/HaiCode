#include "ProviderSetup.h"

#include <haicode/codex_auth.h>
#include <haicode/haicode.h>

#include <cstdlib>

static std::string provider_type(const std::string& id, const haicode::ProviderConfig& cfg)
{
    if (!cfg.type.empty()) return cfg.type;
    if (id == "anthropic" || id == "chatgpt") return id;
    return "openai";
}

static bool same_config(const haicode::ProviderConfig& a, const haicode::ProviderConfig& b)
{
    return a.type == b.type && a.api_key == b.api_key && a.base_url == b.base_url;
}

std::set<std::string> changed_provider_ids(
    const ProviderConfigs& old_configs, const ProviderConfigs& new_configs,
    bool chatgpt_was_signed_in, bool chatgpt_signed_in)
{
    std::set<std::string> changed;
    for (const auto& [id, old] : old_configs) {
        auto next = new_configs.find(id);
        if (next == new_configs.end() || !same_config(old, next->second)
            || (chatgpt_was_signed_in != chatgpt_signed_in
                && provider_type(id, old) == "chatgpt"))
            changed.insert(id);
    }
    return changed;
}

std::unique_ptr<haicode::ProviderRegistry> make_provider_registry(
    const ProviderConfigs& providers, const haicode::ProviderRegistry* previous,
    const ProviderConfigs* previous_configs)
{
    return make_provider_registry(providers, previous, previous_configs,
                                  haicode::codex_auth_signed_in());
}

std::unique_ptr<haicode::ProviderRegistry> make_provider_registry(
    const ProviderConfigs& providers, const haicode::ProviderRegistry* previous,
    const ProviderConfigs* previous_configs, bool chatgpt_signed_in)
{
    auto registry = std::make_unique<haicode::ProviderRegistry>();
    for (const auto& [id, pcfg] : providers) {
        std::string key = pcfg.api_key;
        std::string type = provider_type(id, pcfg);
        if (key.empty() && id == "anthropic") {
            if (const char* e = std::getenv("ANTHROPIC_API_KEY"); e && *e) key = e;
        }
        if (key.empty() && id == "openai") {
            if (const char* e = std::getenv("OPENAI_API_KEY"); e && *e) key = e;
        }
        if (key.empty() && pcfg.base_url.empty() && type == "anthropic") continue;
        if (type == "chatgpt" && !chatgpt_signed_in) continue;
        if (previous && previous_configs) {
            auto old = previous_configs->find(id);
            if (old != previous_configs->end() && same_config(old->second, pcfg)) {
                if (auto provider = previous->get(id)) {
                    registry->register_provider(std::move(provider));
                    continue;
                }
            }
        }
        if (type == "chatgpt") {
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
