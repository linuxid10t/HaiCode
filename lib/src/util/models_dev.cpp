#include <haicode/models_dev.h>
#include <haicode/util.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <fstream>
#include <sstream>
#include <sys/stat.h>

#include <FindDirectory.h>
#include <Path.h>

namespace haicode {

namespace {

// First-party labs, in visit order. The catalog has ~90 providers and most
// of them resell or host other labs' models with capped limits or their own
// prices; visiting labs first makes the lab's own row the first writer for
// context/output/vision, and the SAME list is the price allow list — a
// host's price is never imported, whatever its id.
const char* const kFirstPartyLabs[] = {
    "anthropic", "openai", "google", "deepseek", "xai",
    "moonshotai", "zhipuai", "zai", "alibaba", "alibaba-cn",
    "mistral", "minimax", "meta", "amazon-bedrock", "nova",
};

bool is_first_party_lab(const std::string& provider_id) {
    for (const char* lab : kFirstPartyLabs)
        if (provider_id == lab) return true;
    return false;
}

std::string lower(std::string s) {
    for (auto& c : s)
        if (c >= 'A' && c <= 'Z') c += static_cast<char>('a' - 'A');
    return s;
}

int positive_int(const nlohmann::json& obj, const char* key) {
    if (!obj.is_object() || !obj.contains(key)) return 0;
    const nlohmann::json& v = obj[key];
    if (!v.is_number()) return 0;
    const double d = v.get<double>();
    if (!(d >= 1.0)) return 0;
    return static_cast<int>(d);
}

double nonneg_number(const nlohmann::json& obj, const char* key) {
    if (!obj.is_object() || !obj.contains(key)) return 0.0;
    const nlohmann::json& v = obj[key];
    if (!v.is_number()) return 0.0;
    const double d = v.get<double>();
    return d > 0.0 ? d : 0.0;
}

bool has_image_modality(const nlohmann::json& modalities) {
    if (!modalities.is_object() || !modalities.contains("input")) return false;
    const nlohmann::json& in = modalities["input"];
    if (!in.is_array()) return false;
    for (const auto& m : in) {
        if (!m.is_string()) continue;
        const std::string s = lower(m.get<std::string>());
        if (s == "image" || s.rfind("image/", 0) == 0) return true;
    }
    return false;
}

// Provider ids in visit order: first-party labs (kFirstPartyLabs order),
// then every other provider alphabetically — deterministic regardless of
// the document's key order.
std::vector<std::string> provider_order(const nlohmann::json& api) {
    std::vector<std::string> labs, others;
    for (auto& [id, _] : api.items()) {
        if (is_first_party_lab(id)) labs.push_back(id);
        else others.push_back(id);
    }
    auto lab_rank = [](const std::string& id) {
        for (size_t i = 0; i < std::size(kFirstPartyLabs); ++i)
            if (id == kFirstPartyLabs[i]) return i;
        return std::size(kFirstPartyLabs);
    };
    std::stable_sort(labs.begin(), labs.end(),
                     [&](const std::string& a, const std::string& b) {
                         return lab_rank(a) < lab_rank(b);
                     });
    std::sort(others.begin(), others.end());
    labs.insert(labs.end(), others.begin(), others.end());
    return labs;
}

} // namespace

bool parse_models_dev(const nlohmann::json& api, ModelsDevCatalog& out,
                      std::string& error) {
    out = ModelsDevCatalog{};
    if (!api.is_object()) {
        error = "models.dev: document is not a JSON object";
        return false;
    }
    for (const std::string& provider_id : provider_order(api)) {
        const nlohmann::json& prov = api[provider_id];
        if (!prov.is_object() || !prov.contains("models")) continue;
        const nlohmann::json& models = prov["models"];
        if (!models.is_object()) continue;
        const bool lab = is_first_party_lab(provider_id);

        for (auto& [raw_id, m] : models.items()) {
            if (raw_id.empty() || !m.is_object()) continue;
            if (m.value("status", std::string()) == "deprecated") continue;

            const std::string id = lower(raw_id);
            ModelsDevModel& slot = out.models[id];

            // Context is the max INPUT size where the catalog publishes one
            // separately (limit.context is the TOTAL window there).
            int context = positive_int(m.value("limit", nlohmann::json::object()), "input");
            if (context == 0)
                context = positive_int(m.value("limit", nlohmann::json::object()), "context");
            const int max_output = positive_int(m.value("limit", nlohmann::json::object()),
                                                "output");
            const bool vision = has_image_modality(m.value("modalities", nlohmann::json::object()));

            // Per field, first writer wins. A slot created by a reseller
            // still takes a price from a later lab, never a window.
            if (slot.context == 0 && context > 0) slot.context = context;
            if (slot.max_output == 0 && max_output > 0) slot.max_output = max_output;
            if (!slot.vision && vision) slot.vision = true;

            if (!slot.has_price && lab) {
                const nlohmann::json cost = m.value("cost", nlohmann::json::object());
                const double in = nonneg_number(cost, "input");
                const double outp = nonneg_number(cost, "output");
                // A literal 0/0 (Nova's placeholder) is unpriced, not free.
                if (in > 0.0 || outp > 0.0) {
                    slot.price = ModelPricing{in, outp,
                                              nonneg_number(cost, "cache_read"),
                                              nonneg_number(cost, "cache_write")};
                    slot.has_price = true;
                }
            }
        }
    }
    return true;
}

std::string models_dev_cache_path() {
    BPath settings;
    if (find_directory(B_USER_SETTINGS_DIRECTORY, &settings) != B_OK) return "";
    return std::string(settings.Path()) + "/haicode/models-dev.json";
}

bool load_models_dev_cache(const std::string& path, ModelsDevCatalog& out,
                           std::string& error) {
    out = ModelsDevCatalog{};
    if (path.empty()) {
        error = "models.dev: no settings directory";
        return false;
    }
    std::ifstream f(path);
    if (!f) {
        error = "models.dev: cache not found";
        return false;
    }
    std::stringstream ss;
    ss << f.rdbuf();
    f.close();
    nlohmann::json j = nlohmann::json::parse(ss.str(), nullptr, false);
    if (j.is_discarded() || !j.is_object() || !j.contains("models")
            || !j["models"].is_object()) {
        error = "models.dev: cache is not a catalog";
        return false;
    }
    out.fetched_at = j.value("fetched_at", static_cast<int64_t>(0));
    for (auto& [id, m] : j["models"].items()) {
        if (!m.is_object()) continue;
        ModelsDevModel e;
        e.context = positive_int(m, "context");
        e.max_output = positive_int(m, "max_output");
        e.vision = m.value("vision", false);
        e.price = ModelPricing{nonneg_number(m, "input"), nonneg_number(m, "output"),
                               nonneg_number(m, "cache_read"),
                               nonneg_number(m, "cache_write")};
        e.has_price = e.price.input > 0.0 || e.price.output > 0.0;
        out.models[lower(id)] = e;
    }
    return true;
}

bool save_models_dev_cache(const std::string& path, const ModelsDevCatalog& cat,
                           std::string& error) {
    if (path.empty()) {
        error = "models.dev: no settings directory";
        return false;
    }
    nlohmann::json models = nlohmann::json::object();
    for (const auto& [id, m] : cat.models) {
        nlohmann::json e = {{"context", m.context}, {"max_output", m.max_output},
                            {"vision", m.vision}};
        if (m.has_price) {
            e["input"] = m.price.input;
            e["output"] = m.price.output;
            e["cache_read"] = m.price.cache_read;
            e["cache_write"] = m.price.cache_write;
        }
        models[id] = std::move(e);
    }
    nlohmann::json j = {{"fetched_at", cat.fetched_at}, {"models", std::move(models)}};
    // The parent (…/haicode) exists whenever the config does; create it for
    // a first run that has not written a config yet.
    std::string dir = path.substr(0, path.rfind('/'));
    if (!dir.empty()) ::mkdir(dir.c_str(), 0700);
    std::string err = util::atomic_write_file(path, j.dump() + "\n", 0600);
    if (!err.empty()) {
        error = "models.dev: " + err;
        return false;
    }
    return true;
}

bool models_dev_refresh_due(const ModelsDevCatalog& cat, int64_t now_seconds) {
    if (cat.models.empty()) return true;
    constexpr int64_t kDay = 24 * 60 * 60;
    // A future stamp (clock set back) is due too: it must not pin the
    // catalog forever.
    if (cat.fetched_at <= 0 || cat.fetched_at > now_seconds) return true;
    return now_seconds - cat.fetched_at >= kDay;
}

} // namespace haicode
