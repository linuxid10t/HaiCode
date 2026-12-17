#pragma once

#include <haicode/config.h>
#include <haicode/provider.h>

#include <map>
#include <memory>
#include <string>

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
    const std::map<std::string, haicode::ProviderConfig>& providers);

// True when nothing usable is configured and first-run setup should be
// offered. Existing users with environment credentials, keyless local
// endpoints, or a signed-in ChatGPT provider all count as configured.
bool needs_setup(const haicode::ProviderRegistry& registry);
