#pragma once
#include "pricing.h"
#include <cstdint>
#include <map>
#include <string>

#include <nlohmann/json_fwd.hpp>

namespace haicode {

// models.dev (https://models.dev) catalog: an open, community-maintained
// database of model limits, modalities and list prices, fetched from
// https://models.dev/api.json. It is a GAP-FILLER below the hand-maintained
// tables, never a replacement: every per-model lookup resolves
//   user config entry → built-in prefix table → models.dev exact id → unknown
// Catalog keys are exact model ids (lowercased), matched with find(), never
// as prefixes — a catalog id "o1" must not cover "o1-pro". Built-in keys are
// prefixes ("claude-opus-4-6") while catalog keys are full ids
// ("claude-opus-4-6-20260115"), so the catalog can never take part in the
// longest-prefix comparison without overriding verified values.
//
// Known limitation: models.dev's cost.tiers / context_over_200k are ignored;
// the base price is imported flat, so a catalog-only model with a price step
// above 200K is underbilled on long prompts. Built-in tables (which carry the
// audited ladders) always win where they have an entry.

struct ModelsDevModel {
    int context = 0;        // max INPUT tokens (limit.input, else limit.context)
    int max_output = 0;     // limit.output
    bool vision = false;    // modalities.input carries an image modality
    ModelPricing price;     // valid only when has_price
    bool has_price = false; // first-party lab list price (hosts are skipped)
};

struct ModelsDevCatalog {
    int64_t fetched_at = 0;  // epoch seconds of the fetch; 0 = unknown
    // key = lowercased exact model id
    std::map<std::string, ModelsDevModel> models;
};

// Parses the api.json document into the reduced catalog shape. Pure (no I/O).
// Providers are visited first-party labs first (anthropic, openai, google,
// deepseek, xai, moonshotai, zhipu, alibaba, mistral, minimax, meta, amazon)
// then everything else alphabetically. Per FIELD, the first writer wins —
// context/max_output/vision from the first provider that has the model (the
// lab's own row); price only from a first-party lab with a non-zero cost, so
// a reseller's capped window is used when the lab lacks the model, but a
// host's price never is. Deprecated models are skipped. Fails (false +
// error) only when the document is not an object; a provider or model entry
// of the wrong shape is skipped.
bool parse_models_dev(const nlohmann::json& api, ModelsDevCatalog& out,
                      std::string& error);

// <B_USER_SETTINGS_DIRECTORY>/haicode/models-dev.json — the reduced catalog,
// not the raw 3.6 MB document, so startup never re-parses the API response.
std::string models_dev_cache_path();

// Both return false + error on I/O or parse failure; `out` is left empty.
bool load_models_dev_cache(const std::string& path, ModelsDevCatalog& out,
                           std::string& error);
// Atomic (util::atomic_write_file), 0600.
bool save_models_dev_cache(const std::string& path,
                           const ModelsDevCatalog& cat, std::string& error);

// True when a refresh should be scheduled: no models, or fetched_at older
// than 24 h, or fetched_at in the FUTURE (a clock set back must not pin the
// catalog forever).
bool models_dev_refresh_due(const ModelsDevCatalog& cat, int64_t now_seconds);

} // namespace haicode
