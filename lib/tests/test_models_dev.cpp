// models.dev catalog: the parser (pure, fixture-driven), the reduced cache
// file round trip, and the refresh-due rule. Layering against the built-in
// tables is covered in test_model_db.cpp / test_pricing.cpp.
#include <haicode/models_dev.h>
#include <haicode/model_info.h>
#include "test_check.h"

#include <nlohmann/json.hpp>

#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>
#include <unistd.h>

using namespace haicode;
using json = nlohmann::json;

static bool eq(double a, double b) { return std::fabs(a - b) < 1e-9; }

static json model(int context, int output, bool image, json cost = json::object(),
                  std::string status = "", int input = 0) {
    json m = {
        {"id", "x"}, {"name", "X"},
        {"attachment", image}, {"reasoning", false}, {"tool_call", true},
        {"release_date", "2026-01-01"}, {"last_updated", "2026-01-01"},
        {"modalities", {{"input", json::array()}, {"output", {"text"}}}},
        {"open_weights", false},
        {"limit", {{"context", context}, {"output", output}}},
        {"cost", cost},
    };
    if (image) m["modalities"]["input"].push_back("image");
    m["modalities"]["input"].push_back("text");
    if (input > 0) m["limit"]["input"] = input;
    if (!status.empty()) m["status"] = status;
    return m;
}

static void parse_basics() {
    json api;
    api["anthropic"] = {{"id", "anthropic"}, {"env", {"ANTHROPIC_API_KEY"}},
                        {"name", "Anthropic"},
                        {"models", {{"Claude-Test-1", model(200000, 64000, true,
                              {{"input", 3.0}, {"output", 15.0},
                               {"cache_read", 0.3}, {"cache_write", 3.75}})}}}};
    ModelsDevCatalog cat;
    std::string err;
    TEST_REQUIRE(parse_models_dev(api, cat, err), "parse ok");
    TEST_REQUIRE(err.empty(), "no error");
    TEST_REQUIRE(cat.models.size() == 1, "one model");
    auto it = cat.models.find("claude-test-1");
    TEST_REQUIRE(it != cat.models.end(), "id lowercased");
    const ModelsDevModel& m = it->second;
    TEST_REQUIRE(m.context == 200000, "context from limit.context");
    TEST_REQUIRE(m.max_output == 64000, "max_output from limit.output");
    TEST_REQUIRE(m.vision, "image modality → vision");
    TEST_REQUIRE(m.has_price, "lab price imported");
    TEST_REQUIRE(eq(m.price.input, 3.0) && eq(m.price.output, 15.0)
                 && eq(m.price.cache_read, 0.3) && eq(m.price.cache_write, 3.75),
                 "price fields");
    std::cout << "[OK] parse basics\n";
}

static void limit_input_preferred() {
    // catalog `context` is the TOTAL window; where `limit.input` exists it
    // is the max input, which is what get_context_window means.
    json api;
    api["alibaba"] = {{"id", "alibaba"}, {"env", {"K"}}, {"name", "A"},
                      {"models", {{"qwen-test", model(1000000, 32768, true,
                            json::object(), "", 991808)}}}};
    ModelsDevCatalog cat;
    std::string err;
    TEST_REQUIRE(parse_models_dev(api, cat, err), "parse ok");
    TEST_REQUIRE(cat.models["qwen-test"].context == 991808, "limit.input wins");
    std::cout << "[OK] limit.input preferred\n";
}

static void skips_deprecated_and_zero_price() {
    json api;
    api["anthropic"] = {{"id", "anthropic"}, {"env", {"K"}}, {"name", "A"},
        {"models", {
            {"old-model", model(100000, 1000, false, json::object(), "deprecated")},
            {"free-lookup", model(100000, 1000, false,
                                  {{"input", 0}, {"output", 0}})},
        }}};
    ModelsDevCatalog cat;
    std::string err;
    TEST_REQUIRE(parse_models_dev(api, cat, err), "parse ok");
    TEST_REQUIRE(!cat.models.count("old-model"), "deprecated skipped");
    TEST_REQUIRE(cat.models.count("free-lookup"), "zero-cost model still listed");
    TEST_REQUIRE(!cat.models["free-lookup"].has_price,
                 "a literal 0/0 cost is unpriced, not free");
    std::cout << "[OK] deprecated + zero price\n";
}

static void host_context_but_no_host_price() {
    // A model hosted (not authored) by a non-lab provider: its window fills
    // the slot, its price never does. A later LAB entry may fill the price.
    json api;
    api["groq"] = {{"id", "groq"}, {"env", {"K"}}, {"name", "G"},
        {"models", {{"deepseek-test", model(131072, 8192, false,
              {{"input", 0.01}, {"output", 0.02}})}}}};
    api["deepseek"] = {{"id", "deepseek"}, {"env", {"K"}}, {"name", "D"},
        {"models", {{"deepseek-test", model(64000, 4096, false,
              {{"input", 0.5}, {"output", 2.0}})}}}};
    ModelsDevCatalog cat;
    std::string err;
    TEST_REQUIRE(parse_models_dev(api, cat, err), "parse ok");
    // Labs are visited FIRST: deepseek's row is the first writer.
    const ModelsDevModel& m = cat.models["deepseek-test"];
    TEST_REQUIRE(m.context == 64000 && m.max_output == 4096,
                 "lab's own window wins (visited first)");
    TEST_REQUIRE(m.has_price && eq(m.price.input, 0.5),
                 "lab price, never the host's");

    // Now a model ONLY a host carries, plus a lab that has no price for it.
    json api2;
    api2["groq"] = {{"id", "groq"}, {"env", {"K"}}, {"name", "G"},
        {"models", {{"hosted-only", model(32000, 2048, false,
              {{"input", 9.0}, {"output", 9.0}})}}}};
    api2["meta"] = {{"id", "meta"}, {"env", {"K"}}, {"name", "M"},
        {"models", {{"hosted-only", model(0, 0, false, json::object())}}}};
    ModelsDevCatalog cat2;
    TEST_REQUIRE(parse_models_dev(api2, cat2, err), "parse ok");
    // meta is a lab and is visited first, but carries no limits/price: the
    // host's window then fills the slot.
    const ModelsDevModel& h = cat2.models["hosted-only"];
    TEST_REQUIRE(h.context == 32000, "host window fills when the lab has none");
    TEST_REQUIRE(!h.has_price, "host price never imported");
    std::cout << "[OK] host context without host price\n";
}

static void first_writer_context() {
    json api;
    api["zeta"] = {{"id", "zeta"}, {"env", {"K"}}, {"name", "Z"},
        {"models", {{"shared-id", model(111, 11, false)}}}};
    api["alpha"] = {{"id", "alpha"}, {"env", {"K"}}, {"name", "A"},
        {"models", {{"shared-id", model(222, 22, false)}}}};
    ModelsDevCatalog cat;
    std::string err;
    TEST_REQUIRE(parse_models_dev(api, cat, err), "parse ok");
    // Neither is a lab: alphabetical → alpha first.
    TEST_REQUIRE(cat.models["shared-id"].context == 222, "alphabetical first writer");
    std::cout << "[OK] first-writer context\n";
}

static void price_key_is_normalized() {
    // The price map must be keyed by normalize_model_id, the string
    // resolve_pricing searches. Verified through the lookup itself.
    json api;
    api["moonshotai"] = {{"id", "moonshotai"}, {"env", {"K"}}, {"name", "M"},
        {"models", {{"kimi-k3-test", model(1000000, 65536, false,
              {{"input", 3.0}, {"output", 15.0}})}}}};
    ModelsDevCatalog cat;
    std::string err;
    TEST_REQUIRE(parse_models_dev(api, cat, err), "parse ok");
    set_models_dev_catalog(cat);
    // An aggregator wraps the id; the normalizer strips the vendor segment.
    const ModelPricing* p = lookup_pricing("openrouter", "openai",
                                            "moonshotai/kimi-k3-test", {});
    TEST_REQUIRE(p && eq(p->input, 3.0), "catalog price found through a vendor-wrapped id");
    set_models_dev_catalog({});
    std::cout << "[OK] price key normalization\n";
}

static void malformed_inputs() {
    ModelsDevCatalog cat;
    std::string err;
    TEST_REQUIRE(!parse_models_dev(json::array(), cat, err), "array rejected");
    TEST_REQUIRE(!err.empty() && cat.models.empty(), "error + empty catalog");

    err.clear();
    json api;
    api["weird"] = "not an object";
    api["empty"] = {{"id", "empty"}, {"models", "nope"}};
    api["good"] = {{"id", "good"}, {"models", {{"ok", model(1000, 100, false)},
                                              {"bad", 42}}}};
    TEST_REQUIRE(parse_models_dev(api, cat, err), "wrong shapes skipped, not fatal");
    TEST_REQUIRE(cat.models.size() == 1 && cat.models.count("ok"), "only the well-formed model");
    std::cout << "[OK] malformed inputs\n";
}

static void refresh_due() {
    const int64_t now = 1'800'000'000;
    ModelsDevCatalog cat;
    TEST_REQUIRE(models_dev_refresh_due(cat, now), "empty catalog is due");
    cat.models["x"] = ModelsDevModel{};
    cat.fetched_at = now - 60;
    TEST_REQUIRE(!models_dev_refresh_due(cat, now), "fresh catalog not due");
    cat.fetched_at = now - 24 * 60 * 60 - 1;
    TEST_REQUIRE(models_dev_refresh_due(cat, now), "older than 24h is due");
    cat.fetched_at = now + 3600;
    TEST_REQUIRE(models_dev_refresh_due(cat, now),
                 "a FUTURE stamp (clock set back) is due, not pinned");
    cat.fetched_at = 0;
    TEST_REQUIRE(models_dev_refresh_due(cat, now), "unknown stamp is due");
    std::cout << "[OK] refresh due\n";
}

static void cache_round_trip() {
    char tmpl[] = "/tmp/haicode-md-test-XXXXXX";
    int fd = mkstemp(tmpl);
    TEST_REQUIRE(fd >= 0, "mkstemp");
    close(fd);
    std::string path(tmpl);
    ::unlink(path.c_str());  // atomic_write_file creates it

    ModelsDevCatalog cat;
    cat.fetched_at = 1'800'000'000;
    ModelsDevModel& a = cat.models["alpha-1"];
    a.context = 123456; a.max_output = 7890; a.vision = true;
    a.price = {1.5, 2.5, 0.15, 1.875}; a.has_price = true;
    ModelsDevModel& b = cat.models["beta-2"];
    b.context = 1000;  // no output, no vision, no price

    std::string err;
    TEST_REQUIRE(save_models_dev_cache(path, cat, err), "save");
    TEST_REQUIRE(err.empty(), "no save error");

    ModelsDevCatalog back;
    TEST_REQUIRE(load_models_dev_cache(path, back, err), "load");
    TEST_REQUIRE(back.fetched_at == cat.fetched_at, "fetched_at round trips");
    TEST_REQUIRE(back.models.size() == 2, "both models round trip");
    const ModelsDevModel& ba = back.models["alpha-1"];
    TEST_REQUIRE(ba.context == 123456 && ba.max_output == 7890 && ba.vision
                 && ba.has_price && eq(ba.price.cache_write, 1.875),
                 "full entry round trips");
    const ModelsDevModel& bb = back.models["beta-2"];
    TEST_REQUIRE(bb.context == 1000 && bb.max_output == 0 && !bb.vision
                 && !bb.has_price, "sparse entry round trips");

    // A corrupt cache fails cleanly and leaves nothing installed.
    { std::ofstream f(path); f << "{ not json"; }
    ModelsDevCatalog bad;
    TEST_REQUIRE(!load_models_dev_cache(path, bad, err), "corrupt cache rejected");
    TEST_REQUIRE(bad.models.empty(), "corrupt cache yields empty catalog");

    ModelsDevCatalog missing;
    TEST_REQUIRE(!load_models_dev_cache("/nonexistent/dir/x.json", missing, err),
                 "missing cache rejected");
    TEST_REQUIRE(!save_models_dev_cache("", cat, err), "empty path rejected");

    ::unlink(path.c_str());
    std::cout << "[OK] cache round trip\n";
}

int main() {
    parse_basics();
    limit_input_preferred();
    skips_deprecated_and_zero_price();
    host_context_but_no_host_price();
    first_writer_context();
    price_key_is_normalized();
    malformed_inputs();
    refresh_due();
    cache_round_trip();
    std::cout << "test_models_dev: all passed\n";
    return 0;
}
