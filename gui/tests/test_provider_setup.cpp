// make_provider_registry / needs_setup: the usability rules that decide
// whether the first-run setup is offered. Existing users — environment
// credentials, keyless local endpoints, a signed-in ChatGPT provider —
// must never be asked to set up again; a truly empty configuration must.

#include "ProviderSetup.h"
#include "SetupWindowState.h"
#include "../../lib/tests/test_check.h"

#include <haicode/codex_auth.h>
#include <haicode/util.h>

#include <cstdio>
#include <cstdlib>
#include <string>
#include <unistd.h>

static int failures = 0;

#define CHECK(cond, what) do { \
    if (!(cond)) { \
        std::printf("FAIL %s:%d: %s (%s)\n", __FILE__, __LINE__, #cond, \
                    std::string(what).c_str()); \
        ++failures; \
    } \
} while (0)

class EnvGuard {
public:
    EnvGuard(const char* name) : name_(name) {
        const char* v = std::getenv(name);
        had_ = v != nullptr;
        if (had_) value_ = v;
    }
    ~EnvGuard() {
        if (had_) setenv(name_.c_str(), value_.c_str(), 1);
        else unsetenv(name_.c_str());
    }
    void set(const char* v) { setenv(name_.c_str(), v, 1); }
    void clear() { unsetenv(name_.c_str()); }
private:
    std::string name_, value_;
    bool had_ = false;
};

static void check_setup_state() {
    for (auto type : {"anthropic", "openrouter", "openai", "chatgpt", "ollama",
                      "vllm", "lmstudio", "llamacpp"}) {
        std::string name(type);
        auto basic = setup::visible_fields(type, false);
        auto full = setup::visible_fields(type, true);
        CHECK(!basic.id && full.id, name);
        CHECK(basic.oauth == (name == "chatgpt") && basic.oauth == full.oauth, name);
        CHECK(full.key == !full.oauth && full.url == !full.oauth, name);
        CHECK(basic.key == (name == "anthropic" || name == "openrouter" || name == "openai"), name);
        CHECK(basic.url == (name != "anthropic" && name != "openrouter" && !basic.oauth), name);
    }
    using setup::selected_model;
    CHECK(selected_model(false, "old", "").empty(), "empty menu");
    CHECK(selected_model(false, "old", "live") == "live", "ignore hidden manual ID");
    CHECK(selected_model(true, " \t", "live").empty(), "empty manual ID");
    CHECK(selected_model(true, " custom ", "live") == "custom", "manual override");
    CHECK(selected_model(true, "custom", "") == "custom", "manual without discovery");
}

int main() {
    check_setup_state();
    EnvGuard anth("ANTHROPIC_API_KEY"), openai("OPENAI_API_KEY");
    anth.clear();
    openai.clear();

    // Isolate the ChatGPT sign-in state from the real user settings.
    std::string tmpl = "/tmp/haicode-test-providersetup-XXXXXX";
    std::string store;
    int fd = haicode::util::make_secure_temp(tmpl, store);
    CHECK(fd >= 0, "temp store created");
    ::close(fd);
    ::remove(store.c_str());
    haicode::codex_auth_set_store_path_for_testing(store);

    using CFG = std::map<std::string, haicode::ProviderConfig>;

    // Nothing configured at all.
    CHECK(needs_setup(*make_provider_registry({})), "empty config needs setup");

    // Anthropic without key or base URL is skipped → still needs setup.
    {
        CFG c;
        c["anthropic"] = haicode::ProviderConfig{};
        auto r = make_provider_registry(c);
        CHECK(r->available_ids().empty(), "keyless anthropic is skipped");
        CHECK(needs_setup(*r), "keyless anthropic needs setup");
    }
    // ...but an environment credential keeps the existing user working.
    {
        anth.set("sk-ant-env-key");
        CFG c;
        c["anthropic"] = haicode::ProviderConfig{};
        auto r = make_provider_registry(c);
        CHECK(r->available_ids() == std::vector<std::string>{"anthropic"},
              "env ANTHROPIC_API_KEY registers anthropic");
        CHECK(!needs_setup(*r), "env credential: no setup needed");
        anth.clear();
    }
    {
        openai.set("sk-env-key");
        CFG c;
        c["openai"] = haicode::ProviderConfig{};
        auto r = make_provider_registry(c);
        CHECK(r->available_ids() == std::vector<std::string>{"openai"},
              "env OPENAI_API_KEY registers openai");
        CHECK(!needs_setup(*r), "openai env credential: no setup needed");
        openai.clear();
    }
    // A configured key.
    {
        CFG c;
        haicode::ProviderConfig p;
        p.api_key = "sk-ant-configured";
        c["anthropic"] = p;
        auto r = make_provider_registry(c);
        CHECK(!needs_setup(*r), "configured anthropic key: no setup needed");
    }
    // A base URL alone is enough for a keyless proxy (existing behavior).
    {
        CFG c;
        haicode::ProviderConfig p;
        p.base_url = "http://localhost:8080/v1";
        c["anthropic"] = p;
        auto r = make_provider_registry(c);
        CHECK(!needs_setup(*r), "anthropic with base_url only registers");
    }
    // Keyless local endpoints never need setup.
    for (const char* flavor : {"ollama", "vllm", "lmstudio", "llamacpp", "openrouter"}) {
        CFG c;
        haicode::ProviderConfig p;
        p.type = flavor;
        c[flavor] = p;
        auto r = make_provider_registry(c);
        CHECK(r->available_ids() == std::vector<std::string>{flavor},
              std::string("keyless ") + flavor + " registers");
        CHECK(!needs_setup(*r), std::string("keyless ") + flavor + " needs no setup");
    }
    // ChatGPT: skipped while signed out, registered once signed in.
    {
        haicode::codex_auth_clear();
        CFG c;
        haicode::ProviderConfig p;
        p.type = "chatgpt";
        c["chatgpt"] = p;
        auto r = make_provider_registry(c);
        CHECK(r->available_ids().empty(), "signed-out chatgpt is skipped");
        CHECK(needs_setup(*r), "signed-out chatgpt alone needs setup");

        haicode::CodexAuth auth;
        auth.access = "acc-tok";
        auth.refresh = "ref-tok";
        auth.account_id = "acc-123";
        std::string err;
        CHECK(haicode::codex_auth_save(auth, err), "save chatgpt tokens");
        auto r2 = make_provider_registry(c);
        CHECK(r2->available_ids() == std::vector<std::string>{"chatgpt"},
              "signed-in chatgpt registers");
        CHECK(!needs_setup(*r2), "signed-in chatgpt: no setup needed");
        auto still_signed_in = make_provider_registry(c, r2.get(), &c);
        TEST_REQUIRE(still_signed_in->get("chatgpt") == r2->get("chatgpt"),
            "signed-in provider is reused");
        haicode::codex_auth_clear();
        auto signed_out = make_provider_registry(c, r2.get(), &c);
        TEST_REQUIRE(!signed_out->get("chatgpt"), "sign-out removes registered ChatGPT");
        const std::set<std::string> chatgpt_only{"chatgpt"};
        TEST_REQUIRE(changed_provider_ids(c, c, true, false) == chatgpt_only
            && changed_provider_ids(c, c, false, true) == chatgpt_only,
            "both sign-in transitions change the ChatGPT entry");
    }
    {
        CFG old;
        for (const char* id : {"same", "key", "url", "type", "removed"}) {
            old[id].type = "openai";
            old[id].api_key = "test-key";
            old[id].base_url = "http://localhost:8080/v1";
        }
        auto previous = make_provider_registry(old);
        CFG next = old;
        next["key"].api_key = "new-test-key";
        next["url"].base_url = "http://localhost:8081/v1";
        next["type"].type = "llamacpp";
        next.erase("removed");
        next["added"] = old.at("same");
        auto registry = make_provider_registry(next, previous.get(), &old);
        TEST_REQUIRE(registry->get("same") && registry->get("same") == previous->get("same"),
            "unchanged entry keeps the identical provider object");
        for (const char* id : {"key", "url", "type"})
            TEST_REQUIRE(registry->get(id) && registry->get(id) != previous->get(id),
                "changing any provider field replaces the object");
        TEST_REQUIRE(!registry->get("removed") && registry->get("added"),
            "removed provider is absent; added provider is registered");
        const std::set<std::string> expected{"key", "url", "type", "removed"};
        TEST_REQUIRE(changed_provider_ids(old, next, false, false) == expected,
            "the diff reports exactly changed and removed entries");
        TEST_REQUIRE(changed_provider_ids(old, old, false, false).empty(), "no-op diff");
    }
    // Type inference from the id when type is empty.
    {
        anth.set("k");
        CFG c;
        c["my-proxy"] = haicode::ProviderConfig{};   // → openai kind
        c["anthropic"] = haicode::ProviderConfig{};
        auto r = make_provider_registry(c);
        auto ids = r->available_ids();
        CHECK(ids.size() == 2 && ids[0] == "anthropic" && ids[1] == "my-proxy",
              "custom id infers the openai kind");
        CHECK(r->get("my-proxy")->kind() == "openai", "custom id kind is openai");
        anth.clear();
    }

    ::remove(store.c_str());
    haicode::codex_auth_set_store_path_for_testing("");

    if (failures == 0) std::printf("test_provider_setup: OK\n");
    return failures == 0 ? 0 : 1;
}
