#include <haicode/model_db.h>
#include <haicode/config.h>
#include <haicode/model_info.h>
#include <haicode/models_dev.h>

#include <type_traits>

namespace haicode {

namespace {

std::string lower(std::string s) {
    for (auto& c : s) if (c >= 'A' && c <= 'Z') c += ('a' - 'A');
    return s;
}

// "<kind>:<prefix>" / "*:<prefix>" → "<prefix>".
std::string pricing_model_part(const std::string& key) {
    size_t colon = key.find(':');
    return colon == std::string::npos ? key : key.substr(colon + 1);
}

} // namespace

ModelOverrides model_overrides_from(const AppConfig& cfg) {
    ModelOverrides o;
    o.contexts   = cfg.model_contexts;
    o.max_output = cfg.model_max_output;
    o.vision     = cfg.model_vision;
    o.pricing    = cfg.pricing;
    return o;
}

ModelDbEntry user_entry(const ModelOverrides& user, const std::string& key) {
    ModelDbEntry e;
    if (auto it = user.contexts.find(key); it != user.contexts.end())
        e.context = it->second;
    if (auto it = user.max_output.find(key); it != user.max_output.end())
        e.max_output = it->second;
    if (auto it = user.vision.find(key); it != user.vision.end())
        e.vision = it->second;
    if (auto it = user.pricing.find(key); it != user.pricing.end())
        e.pricing = it->second;
    return e;
}

bool is_placeholder_model_key(const std::string& key) {
    // Every model-menu placeholder is parenthesized and no real model id
    // starts with "(". Trimming first keeps a stray leading space from
    // slipping a placeholder past the guard; an all-whitespace key has no
    // first character and is simply not a placeholder (the empty-key check
    // in save_model_db_entry handles it).
    const size_t first = key.find_first_not_of(" \t");
    if (first == std::string::npos) return false;
    return key[first] == '(';
}

// Longest key in `m` that case-insensitively prefixes `id` (0 = none);
// int maps ignore non-positive values, as the lookups do.
template <typename V>
size_t longest_key(const std::string& id, const std::map<std::string, V>& m) {
    const std::string lid = lower(id);
    size_t best = 0;
    for (auto& [k, v] : m) {
        if constexpr (std::is_same_v<V, int>) { if (v <= 0) continue; }
        if (!k.empty() && lid.rfind(lower(k), 0) == 0 && k.size() > best)
            best = k.size();
    }
    return best;
}

std::vector<ModelDbRow> build_model_database(const ModelOverrides& user) {
    // Built-in tables as prefix maps, for match lengths and exact-key flags.
    std::map<std::string, int> b_ctx, b_out;
    std::map<std::string, bool> b_vis;
    for (auto& [k, v] : builtin_context_windows()) b_ctx.emplace(k, v);
    for (auto& [k, v] : builtin_max_outputs())     b_out.emplace(k, v);
    for (auto& [k, v] : builtin_vision_entries())  b_vis.emplace(k, v);
    // Model part → provider kind of its first built-in price ("*" = any).
    std::map<std::string, std::string> price_kind;
    for (auto& [key, _] : builtin_pricing_entries()) {
        size_t colon = key.find(':');
        price_kind.emplace(lower(pricing_model_part(key)),
                           colon == std::string::npos ? "*" : key.substr(0, colon));
    }
    // The installed models.dev catalog: read ONE snapshot so the window and
    // the engine cannot disagree, and hold it for the whole build.
    const auto catalog = models_dev_catalog();

    // Keys merge case-insensitively; a user key shows the user's spelling,
    // since that is the key a save must rewrite.
    std::map<std::string, std::string> keys;  // lower → display
    for (auto& [k, _] : b_ctx) keys.emplace(lower(k), k);
    for (auto& [k, _] : b_out) keys.emplace(lower(k), k);
    for (auto& [k, _] : b_vis) keys.emplace(lower(k), k);
    for (auto& [k, _] : price_kind) keys.emplace(k, k);
    for (auto& [k, _] : catalog->models) keys.emplace(k, k);
    auto add_user = [&](const auto& m) {
        for (auto& [k, _] : m) if (!k.empty()) keys[lower(k)] = k;
    };
    add_user(user.contexts);
    add_user(user.max_output);
    add_user(user.vision);
    add_user(user.pricing);

    std::vector<ModelDbRow> out;
    out.reserve(keys.size());
    for (auto& [lk, key] : keys) {
        ModelDbRow r;
        r.key = key;
        r.user = user_entry(user, key);
        r.builtin_key = b_ctx.count(lk) || b_out.count(lk) || b_vis.count(lk)
                     || price_kind.count(lk);

        // Context window / output cap: the engine's lookups, with and
        // without the user's entries. `builtin` stops at the hand-maintained
        // tables (no catalog), so a catalog-only row reports no built-in.
        if (int v = get_context_window_no_catalog(key, {}); v > 0) r.builtin.context = v;
        if (int v = get_context_window("", key, user.contexts); v > 0) r.effective.context = v;
        r.user_context = user_context_window(key, user.contexts) > 0;

        if (int v = get_max_output_tokens_no_catalog(key, {}); v > 0) r.builtin.max_output = v;
        if (int v = get_max_output_tokens(key, user.max_output); v > 0) r.effective.max_output = v;
        size_t u_len = longest_key(key, user.max_output);
        r.user_max_output = u_len > 0 && u_len >= longest_key(key, b_out);

        // Vision: unset (not "no") when nothing matches — the lookup's
        // fail-closed false is shown as unknown.
        size_t bv_len = longest_key(key, b_vis);
        size_t uv_len = longest_key(key, user.vision);
        if (bv_len > 0) r.builtin.vision = model_supports_vision_no_catalog(key, {});
        if (bv_len > 0 || uv_len > 0 || catalog->models.count(lk))
            r.effective.vision = model_supports_vision(key, user.vision);
        r.user_vision = uv_len > 0 && uv_len >= bv_len;

        // Pricing depends on the provider kind: resolve under the kind of
        // this key's own built-in price, else Anthropic's then OpenAI's
        // (both also consult the "*:" entries). A user price wins when the
        // lookup returns an entry from the user's map — so compare the
        // effective result against the NO-catalog lookup, not the built-in
        // pointer: a catalog-only row's effective price lives in the
        // catalog and must not read as a user override.
        std::vector<std::string> kinds;
        if (auto it = price_kind.find(lk); it != price_kind.end() && it->second != "*")
            kinds.push_back(it->second);
        kinds.push_back("anthropic");
        kinds.push_back("openai");
        for (const std::string& kind : kinds) {
            const ModelPricing* b = lookup_pricing_no_catalog(kind, kind, key, {});
            const ModelPricing* nocat = lookup_pricing_no_catalog(kind, kind, key, user.pricing);
            const ModelPricing* e = lookup_pricing(kind, kind, key, user.pricing);
            if (!b && !nocat && !e) continue;
            if (b) r.builtin.pricing = *b;
            if (e) r.effective.pricing = *e;
            r.user_pricing = nocat && nocat != b;
            break;
        }
        r.price_tiers = r.effective.pricing && !r.user_pricing
                     && has_price_tiers(key);
        // A row is a models.dev row when its KEY is not a built-in or user
        // key — i.e. it exists only because the catalog lists that exact
        // id. Do NOT decide this from whether `builtin` resolved: a dated
        // catalog id ("claude-opus-4-6-20260115") is covered by a built-in
        // PREFIX, so its values correctly come from the built-ins, yet the
        // row itself is still catalog-sourced and must be labelled (and
        // hidden) as such. `builtin_key` is the exact-key flag.
        r.models_dev = !r.has_user() && !r.builtin_key
                     && catalog->models.count(lk) > 0;
        out.push_back(std::move(r));
    }
    return out;  // std::map order = lowercased key order
}

bool save_model_db_entry(const std::string& path, const std::string& key,
                         const ModelDbEntry& entry, std::string& error) {
    if (key.empty()) {
        error = "model id or prefix is empty";
        return false;
    }
    // A placeholder label can never match a request. One may only be
    // REMOVED (empty entry = revert), never written — a label that once
    // leaked into "models" as an id must not be re-addable by a regression.
    if (is_placeholder_model_key(key) && !entry.empty()) {
        error = "\"" + key + "\" is a menu placeholder, not a model id";
        return false;
    }
    return update_config_file(path, [&](nlohmann::json& j) {
        auto set_or_erase = [&](const char* map_key, bool set,
                                const nlohmann::json& value) {
            if (set) {
                if (!j.contains(map_key) || !j[map_key].is_object())
                    j[map_key] = nlohmann::json::object();
                j[map_key][key] = value;
            } else if (j.contains(map_key) && j[map_key].is_object()) {
                j[map_key].erase(key);
                if (j[map_key].empty()) j.erase(map_key);
            }
        };
        set_or_erase("models", entry.context.has_value(),
                     entry.context.value_or(0));
        set_or_erase("max_output", entry.max_output.has_value(),
                     entry.max_output.value_or(0));
        set_or_erase("vision", entry.vision.has_value(),
                     entry.vision.value_or(false));
        nlohmann::json price = nlohmann::json::object();
        if (entry.pricing) {
            price = {{"input", entry.pricing->input},
                     {"output", entry.pricing->output},
                     {"cache_read", entry.pricing->cache_read},
                     {"cache_write", entry.pricing->cache_write}};
        }
        set_or_erase("pricing", entry.pricing.has_value(), price);
    }, error);
}

} // namespace haicode
