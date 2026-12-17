#pragma once
#include "types.h"
#include "config.h"
#include "db.h"
#include "events.h"
#include "provider.h"
#include "tool.h"
#include "engine.h"
#include "util.h"

namespace haicode {
// Provider factories. `id` overrides the provider's reported id; if empty,
// the factory uses the canonical "anthropic"/"openai" id.
std::shared_ptr<Provider> make_anthropic_provider(const std::string& api_key,
                                                   const std::string& base_url = "",
                                                   const std::string& id = "");
std::shared_ptr<Provider> make_openai_provider(const std::string& api_key,
                                                const std::string& base_url = "",
                                                const std::string& id = "");
// Factory for flavored OpenAI-compatible providers. `flavor` is one of:
// "vllm", "openrouter", "lmstudio", "llamacpp", "ollama" (unknown → Generic).
// Applies a flavor-specific default base_url when base_url is empty.
std::shared_ptr<Provider> make_openai_compat_provider(const std::string& api_key,
                                                       const std::string& base_url,
                                                       const std::string& id,
                                                       const std::string& flavor);
// Factory for the ChatGPT "Sign in with ChatGPT" (Codex OAuth) provider.
// Credentials come from the codex_auth token store, not an api_key; the
// provider speaks the Responses API at {base}/codex/responses (default
// base: https://chatgpt.com/backend-api).
std::shared_ptr<Provider> make_codex_provider(const std::string& id = "chatgpt",
                                              const std::string& base_url = "");
// The base URL a provider type ("anthropic", "openai", "chatgpt", or a
// local-server flavor) uses when its config leaves base_url empty, so
// setup UI can show the default it will contact.
std::string provider_default_base_url(const std::string& type);
// Register all built-in tools into a registry
void register_builtin_tools(ToolRegistry& registry);
// Register web_search and web_extract tools. Called by register_builtin_tools.
void register_web_tools(ToolRegistry& registry);
// Parse an Exa ("exa") or Z.ai (any other engine) search API response into
// web_search's result array ([{title, url, snippet}], snippets capped at 400
// bytes on a UTF-8 boundary). Exposed for tests.
nlohmann::json parse_search_api_results(const std::string& engine,
                                        const nlohmann::json& response,
                                        int max_results);
} // namespace haicode
