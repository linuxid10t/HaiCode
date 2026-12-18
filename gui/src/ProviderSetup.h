#pragma once

#include <haicode/config.h>
#include <haicode/provider.h>

#include <map>
#include <memory>
#include <set>
#include <string>

using ProviderConfigs = std::map<std::string, haicode::ProviderConfig>;

// Builds a provider registry from configured entries, applying the
// usability rules the app has always used:
//  - credentials come from the entry's api_key, then ANTHROPIC_API_KEY /
//    OPENAI_API_KEY for the literal ids "anthropic" / "openai";
//  - an Anthropic entry with neither a key nor a base URL is skipped;
//  - the OAuth-based "chatgpt" type registers only while signed in;
//  - keyless local flavors (ollama, vllm, openrouter, lmstudio, llamacpp)
//    always register with their flavor default base URL.
// A fresh registry built from draft entries owns its own HttpClient per
// provider, which is what lets the setup window test a connection without
// touching the live engine's providers.
std::unique_ptr<haicode::ProviderRegistry> make_provider_registry(
    const ProviderConfigs& providers,
    const haicode::ProviderRegistry* previous = nullptr,
    const ProviderConfigs* previous_configs = nullptr);

std::unique_ptr<haicode::ProviderRegistry> make_provider_registry(
    const ProviderConfigs& providers, const haicode::ProviderRegistry* previous,
    const ProviderConfigs* previous_configs, bool chatgpt_signed_in);

// Only existing IDs can be affected; additions are not interruptions.
std::set<std::string> changed_provider_ids(
    const ProviderConfigs& old_configs, const ProviderConfigs& new_configs,
    bool chatgpt_was_signed_in, bool chatgpt_signed_in);

// True when nothing usable is configured and first-run setup should be
// offered. Existing users with environment credentials, keyless local
// endpoints, or a signed-in ChatGPT provider all count as configured.
bool needs_setup(const haicode::ProviderRegistry& registry);
