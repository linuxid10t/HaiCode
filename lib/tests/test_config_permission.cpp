#include <haicode/config.h>
#include <haicode/tool.h>
#include <haicode/tool_output.h>
#include <haicode/haicode.h>
#include <iostream>
#include <fstream>
#include "test_check.h"
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <sys/stat.h>
#include <unistd.h>

// ---- Helpers ----

static void write_file(const std::string& path, const std::string& content) {
    std::ofstream f(path);
    TEST_REQUIRE(f.is_open(), "failed to open " + path);
    f << content;
}

#define CHECK(cond, msg) \
    do { if (!(cond)) { std::cerr << "[FAIL] " << (msg) << "\n"; return false; } } while(0)

// ============================================================
// ConfigLoader::load_file
// ============================================================

static bool cfg_basic_fields() {
    const std::string p = "/tmp/tfc_basic.json";
    write_file(p, R"({"model":"claude-opus-4","provider":"anthropic","agent":"code"})");
    haicode::ConfigLoader loader;
    auto cfg = loader.load_file(p);
    CHECK(cfg.model    == "claude-opus-4",  "model mismatch");
    CHECK(cfg.provider == "anthropic",      "provider mismatch");
    CHECK(cfg.agent    == "code",           "agent mismatch");
    std::remove(p.c_str());
    std::cout << "[OK] load_file basic fields\n";
    return true;
}

static bool cfg_permissions() {
    const std::string p = "/tmp/tfc_perms.json";
    write_file(p, R"({
        "permissions": [
            {"action": "write", "resource": "/tmp/*", "effect": "allow"},
            {"action": "bash",  "resource": "*",      "effect": "deny"},
            {"action": "read",  "resource": "*"}
        ]
    })");
    haicode::ConfigLoader loader;
    auto cfg = loader.load_file(p);
    CHECK(cfg.permissions.size() == 3, "expected 3 permissions");
    CHECK(cfg.permissions[0].action   == "write",                    "perm[0] action");
    CHECK(cfg.permissions[0].resource == "/tmp/*",                   "perm[0] resource");
    CHECK(cfg.permissions[0].effect   == haicode::PermissionEffect::Allow, "perm[0] allow");
    CHECK(cfg.permissions[1].effect   == haicode::PermissionEffect::Deny,  "perm[1] deny");
    CHECK(cfg.permissions[2].effect   == haicode::PermissionEffect::Ask,   "perm[2] ask (default)");
    std::remove(p.c_str());
    std::cout << "[OK] load_file permissions\n";
    return true;
}

static bool cfg_permission_default_resource() {
    const std::string p = "/tmp/tfc_perm_default_res.json";
    write_file(p, R"({"permissions":[{"action":"bash","effect":"allow"}]})");
    haicode::ConfigLoader loader;
    auto cfg = loader.load_file(p);
    CHECK(cfg.permissions.size() == 1,    "expected 1 permission");
    CHECK(cfg.permissions[0].resource == "*", "resource should default to *");
    std::remove(p.c_str());
    std::cout << "[OK] load_file permission default resource\n";
    return true;
}

static bool cfg_build_command() {
    const std::string p = "/tmp/tfc_build.json";
    write_file(p, R"({"build_command":"make -C build -j4 2>&1"})");
    haicode::ConfigLoader loader;
    auto cfg = loader.load_file(p);
    CHECK(cfg.build_command == "make -C build -j4 2>&1", "build_command mismatch");
    std::remove(p.c_str());
    std::cout << "[OK] load_file build_command\n";
    return true;
}

static bool cfg_web_search() {
    const std::string p = "/tmp/tfc_websearch.json";
    write_file(p, R"({"web_search":{"engine":"ddg_lite","max_results":8,
        "api_keys":{"exa":"exa-key-1","zai":"zai-key-2"}}})");
    haicode::ConfigLoader loader;
    auto cfg = loader.load_file(p);
    CHECK(cfg.web_search_engine      == "ddg_lite", "web_search engine mismatch");
    CHECK(cfg.web_search_max_results == 8,           "web_search max_results mismatch");
    CHECK(cfg.web_search_api_keys.size() == 2,       "expected 2 web_search api keys");
    CHECK(cfg.web_search_api_keys["exa"] == "exa-key-1", "exa api key mismatch");
    CHECK(cfg.web_search_api_keys["zai"] == "zai-key-2", "zai api key mismatch");
    std::remove(p.c_str());
    std::cout << "[OK] load_file web_search config\n";
    return true;
}

static bool cfg_instructions() {
    const std::string p = "/tmp/tfc_instruct.json";
    write_file(p, R"({"instructions":["Be concise.","No emojis."]})");
    haicode::ConfigLoader loader;
    auto cfg = loader.load_file(p);
    CHECK(cfg.instructions.size() == 2,    "expected 2 instructions");
    CHECK(cfg.instructions[0] == "Be concise.", "instruction[0] mismatch");
    CHECK(cfg.instructions[1] == "No emojis.",  "instruction[1] mismatch");
    std::remove(p.c_str());
    std::cout << "[OK] load_file instructions\n";
    return true;
}

static bool cfg_providers() {
    const std::string p = "/tmp/tfc_providers.json";
    write_file(p, R"({"providers":{"anthropic":{"api_key":"sk-123","base_url":"https://api.anthropic.com"}}})");
    haicode::ConfigLoader loader;
    auto cfg = loader.load_file(p);
    CHECK(cfg.providers.count("anthropic") == 1, "anthropic provider missing");
    CHECK(cfg.providers["anthropic"].api_key  == "sk-123",                    "api_key mismatch");
    CHECK(cfg.providers["anthropic"].base_url == "https://api.anthropic.com", "base_url mismatch");
    std::remove(p.c_str());
    std::cout << "[OK] load_file providers\n";
    return true;
}

static bool cfg_missing_file() {
    haicode::ConfigLoader loader;
    auto cfg = loader.load_file("/tmp/tfc_nonexistent_xyz.json");
    CHECK(cfg.model.empty(),    "model should be empty for missing file");
    CHECK(cfg.provider.empty(), "provider should be empty for missing file");
    std::cout << "[OK] load_file missing file returns defaults\n";
    return true;
}

static bool cfg_invalid_json() {
    const std::string p = "/tmp/tfc_invalid.json";
    write_file(p, "{ this is not valid json !!!");
    haicode::ConfigLoader loader;
    auto cfg = loader.load_file(p);
    CHECK(cfg.model.empty(), "invalid JSON should return default config");
    std::remove(p.c_str());
    std::cout << "[OK] load_file invalid JSON returns defaults\n";
    return true;
}

static bool cfg_model_contexts() {
    const std::string p = "/tmp/tfc_contexts.json";
    write_file(p, R"({"models":{"claude-opus-4":200000,"claude-haiku-4":128000}})");
    haicode::ConfigLoader loader;
    auto cfg = loader.load_file(p);
    CHECK(cfg.model_contexts.count("claude-opus-4")  == 1, "opus context missing");
    CHECK(cfg.model_contexts["claude-opus-4"]  == 200000,  "opus context wrong");
    CHECK(cfg.model_contexts["claude-haiku-4"] == 128000,  "haiku context wrong");
    std::remove(p.c_str());
    std::cout << "[OK] load_file model context overrides\n";
    return true;
}

// ============================================================
// merge (ConfigLayer, presence-based)
// ============================================================

static haicode::ConfigLayer make_layer(const haicode::AppConfig& vals,
                                       std::initializer_list<std::string> keys) {
    haicode::ConfigLayer l;
    l.values = vals;
    for (auto& k : keys) l.present.insert(k);
    return l;
}

static bool merge_scalar_overlay() {
    haicode::AppConfig b, o;
    b.model    = "base-model";
    b.provider = "base-provider";
    o.model    = "overlay-model";
    auto result = haicode::merge(make_layer(b, {"model", "provider"}),
                                 make_layer(o, {"model"}));
    CHECK(result.model    == "overlay-model",   "overlay model should win");
    CHECK(result.provider == "base-provider",   "base provider should survive");
    std::cout << "[OK] merge scalar overlay wins\n";
    return true;
}

static bool merge_empty_overlay_does_not_clear() {
    haicode::AppConfig b;
    b.model    = "keep-me";
    b.provider = "keep-me-too";
    // Empty layer: nothing present — should not clear base values
    auto result = haicode::merge(make_layer(b, {"model", "provider"}),
                                 haicode::ConfigLayer{});
    CHECK(result.model    == "keep-me",     "empty overlay should not clear model");
    CHECK(result.provider == "keep-me-too", "empty overlay should not clear provider");
    std::cout << "[OK] merge empty overlay preserves base\n";
    return true;
}

static bool merge_permissions_appended() {
    haicode::AppConfig b, o;
    b.permissions.push_back({"bash", "*", haicode::PermissionEffect::Deny});
    o.permissions.push_back({"write", "/tmp/*", haicode::PermissionEffect::Allow});
    auto result = haicode::merge(make_layer(b, {"permissions"}),
                                 make_layer(o, {"permissions"}));
    CHECK(result.permissions.size() == 2, "expected 2 permissions after merge");
    CHECK(result.permissions[0].action == "bash",  "base permission should be first");
    CHECK(result.permissions[1].action == "write", "overlay permission should be appended");
    std::cout << "[OK] merge permissions appended\n";
    return true;
}

static bool merge_instructions_appended() {
    haicode::AppConfig b, o;
    b.instructions = {"base instruction"};
    o.instructions = {"overlay instruction"};
    auto result = haicode::merge(make_layer(b, {"instructions"}),
                                 make_layer(o, {"instructions"}));
    CHECK(result.instructions.size() == 2,                     "expected 2 instructions");
    CHECK(result.instructions[0] == "base instruction",    "base first");
    CHECK(result.instructions[1] == "overlay instruction", "overlay appended");
    std::cout << "[OK] merge instructions appended\n";
    return true;
}

static bool merge_build_command_overlay() {
    haicode::AppConfig b, o;
    b.build_command = "make base";
    o.build_command = "make overlay";
    auto result = haicode::merge(make_layer(b, {"build_command"}),
                                 make_layer(o, {"build_command"}));
    CHECK(result.build_command == "make overlay", "overlay build_command should win");
    std::cout << "[OK] merge build_command overlay wins\n";
    return true;
}

static bool merge_build_command_base_preserved() {
    haicode::AppConfig b;
    b.build_command = "make base";
    // overlay layer has no build_command present
    auto result = haicode::merge(make_layer(b, {"build_command"}),
                                 haicode::ConfigLayer{});
    CHECK(result.build_command == "make base", "base build_command should be preserved");
    std::cout << "[OK] merge build_command base preserved when overlay empty\n";
    return true;
}

static bool merge_providers_merged() {
    haicode::AppConfig b, o;
    haicode::ProviderConfig anthropic;
    anthropic.id = "anthropic";
    anthropic.type = "anthropic";
    anthropic.api_key = "key-a";
    b.providers["anthropic"] = anthropic;
    haicode::ProviderConfig openai;
    openai.id = "openai";
    openai.type = "openai";
    openai.api_key = "key-b";
    o.providers["openai"] = openai;
    auto result = haicode::merge(make_layer(b, {"providers/anthropic/api_key"}),
                                 make_layer(o, {"providers/openai/api_key"}));
    CHECK(result.providers.count("anthropic") == 1, "anthropic should survive");
    CHECK(result.providers.count("openai")    == 1, "openai should be added");
    std::cout << "[OK] merge providers merged\n";
    return true;
}

// Task 7 regression: a project providers entry used to be replaced
// wholesale, dropping the global api_key. Per-subkey merge keeps absent
// subkeys from the base entry.
static bool merge_providers_per_subkey() {
    const std::string gp = "/tmp/tfc_merge_global.json";
    const std::string pp = "/tmp/tfc_merge_project.json";
    write_file(gp, R"({"providers":{"anthropic":{"type":"anthropic","api_key":"sk-global"}}})");
    write_file(pp, R"({"providers":{"anthropic":{"base_url":"https://proxy.example/v1"}}})");
    auto result = haicode::merge(haicode::load_layer(gp), haicode::load_layer(pp));
    CHECK(result.providers.count("anthropic") == 1, "entry present");
    CHECK(result.providers["anthropic"].api_key == "sk-global",
          "absent api_key subkey must keep the global key");
    CHECK(result.providers["anthropic"].base_url == "https://proxy.example/v1",
          "present base_url subkey must win");
    std::remove(gp.c_str());
    std::remove(pp.c_str());
    std::cout << "[OK] merge providers per-subkey (no dropped api_key)\n";
    return true;
}

static bool merge_web_search_overlay() {
    haicode::AppConfig b, o;
    b.web_search_engine      = "exa";
    b.web_search_max_results = 5;
    b.web_search_api_keys["exa"] = "base-exa";
    b.web_search_api_keys["zai"] = "base-zai";
    o.web_search_engine      = "ddg_lite";
    o.web_search_max_results = 10;
    o.web_search_api_keys["exa"] = "overlay-exa";
    auto result = haicode::merge(
        make_layer(b, {"web_search/engine", "web_search/max_results",
                       "web_search/api_keys/exa", "web_search/api_keys/zai"}),
        make_layer(o, {"web_search/engine", "web_search/max_results",
                       "web_search/api_keys/exa"}));
    CHECK(result.web_search_engine      == "ddg_lite", "engine overlay should win");
    CHECK(result.web_search_max_results == 10,          "max_results overlay should win");
    CHECK(result.web_search_api_keys.size() == 2,       "api_keys merge should keep base keys");
    CHECK(result.web_search_api_keys["exa"] == "overlay-exa", "exa key overlay should win");
    CHECK(result.web_search_api_keys["zai"] == "base-zai",    "zai key base should survive");
    std::cout << "[OK] merge web_search overlay wins\n";
    return true;
}

static bool merge_web_search_default_overlay_preserves_base() {
    // A default-constructed overlay (project config file absent) must not
    // clobber the base engine. Presence tracking makes this structural: an
    // empty layer records nothing present.
    haicode::AppConfig b;
    b.web_search_engine = "exa";
    auto result = haicode::merge(make_layer(b, {"web_search/engine"}),
                                 haicode::ConfigLayer{});
    CHECK(result.web_search_engine == "exa",
          "default overlay should not clobber base engine");
    std::cout << "[OK] merge default overlay preserves base engine\n";
    return true;
}

// Task 7 regression: an absent project default_mode used to clobber a
// global "build" — the struct default ("plan") participated in the merge
// because "not specified" was represented as a default value.
static bool merge_absent_project_keys_preserve_global() {
    const std::string gp = "/tmp/tfc_absent_global.json";
    const std::string pp = "/tmp/tfc_absent_project.json";
    write_file(gp, R"({"default_mode":"build","web_search":{"max_results":10}})");
    write_file(pp, R"({"model":"claude-sonnet-4"})");
    auto result = haicode::merge(haicode::load_layer(gp), haicode::load_layer(pp));
    CHECK(result.default_mode == "build",
          "absent project default_mode must preserve global 'build'");
    CHECK(result.web_search_max_results == 10,
          "absent project max_results must preserve global 10");
    CHECK(result.model == "claude-sonnet-4", "present project key still wins");
    std::remove(gp.c_str());
    std::remove(pp.c_str());
    std::cout << "[OK] merge absent project keys preserve global\n";
    return true;
}

// Task 7 regression: overlay values equal to a struct default were ignored
// ("auto_compact" could be turned off but never back on; max_results == 5
// never overrode). Presence now drives the merge, so an explicit value
// always wins — in both directions.
static bool merge_explicit_default_value_still_overrides() {
    const std::string gp = "/tmp/tfc_bool_global.json";
    const std::string pp = "/tmp/tfc_bool_project.json";
    write_file(gp, R"({"auto_compact":false,"autoname_sessions":false,"web_search":{"max_results":10}})");
    write_file(pp, R"({"auto_compact":true,"web_search":{"max_results":5}})");
    auto result = haicode::merge(haicode::load_layer(gp), haicode::load_layer(pp));
    CHECK(result.auto_compact == true,
          "explicit project auto_compact:true must re-enable");
    CHECK(result.web_search_max_results == 5,
          "project max_results equal to the struct default must still override");
    CHECK(result.autoname_sessions == false,
          "absent project autoname_sessions must preserve global false");
    std::remove(gp.c_str());
    std::remove(pp.c_str());
    std::cout << "[OK] merge explicit-default values still override\n";
    return true;
}

// ============================================================
// PermissionGate
// ============================================================

static haicode::PermissionGate make_gate(std::vector<haicode::PermissionRule> rules = {}) {
    haicode::PermissionGate gate;
    gate.set_rules(rules);
    return gate;
}

static bool perm_allow_rule() {
    auto gate = make_gate({{"bash", "*", haicode::PermissionEffect::Allow}});
    auto r = gate.check("bash", "/any/path");
    CHECK(r == haicode::PermissionEffect::Allow, "expected Allow");
    std::cout << "[OK] permission allow rule\n";
    return true;
}

static bool perm_deny_rule() {
    auto gate = make_gate({{"bash", "*", haicode::PermissionEffect::Deny}});
    auto r = gate.check("bash", "/any/path");
    CHECK(r == haicode::PermissionEffect::Deny, "expected Deny");
    std::cout << "[OK] permission deny rule\n";
    return true;
}

static bool perm_no_match_returns_ask() {
    auto gate = make_gate({{"write", "*", haicode::PermissionEffect::Allow}});
    auto r = gate.check("bash", "/any/path");
    CHECK(r == haicode::PermissionEffect::Ask, "expected Ask when no rule matches");
    std::cout << "[OK] permission no match returns Ask\n";
    return true;
}

static bool perm_wildcard_action() {
    auto gate = make_gate({{"*", "*", haicode::PermissionEffect::Allow}});
    CHECK(gate.check("bash",  "/x") == haicode::PermissionEffect::Allow, "bash should match *");
    CHECK(gate.check("write", "/y") == haicode::PermissionEffect::Allow, "write should match *");
    CHECK(gate.check("read",  "/z") == haicode::PermissionEffect::Allow, "read should match *");
    std::cout << "[OK] permission wildcard action\n";
    return true;
}

static bool perm_fnmatch_resource() {
    auto gate = make_gate({{"write", "/tmp/*", haicode::PermissionEffect::Allow}});
    CHECK(gate.check("write", "/tmp/foo.txt") == haicode::PermissionEffect::Allow,
          "should allow /tmp/foo.txt");
    CHECK(gate.check("write", "/home/user/foo.txt") == haicode::PermissionEffect::Ask,
          "should not match /home/user/foo.txt");
    std::cout << "[OK] permission fnmatch resource pattern\n";
    return true;
}

static bool perm_last_rule_wins() {
    // Rules are matched in reverse order (last added wins)
    auto gate = make_gate({
        {"bash", "*", haicode::PermissionEffect::Deny},
        {"bash", "*", haicode::PermissionEffect::Allow},
    });
    auto r = gate.check("bash", "/any");
    CHECK(r == haicode::PermissionEffect::Allow, "last rule (Allow) should win");
    std::cout << "[OK] permission last rule wins\n";
    return true;
}

static bool perm_session_rules_override_config() {
    // Config says deny, session says allow — session wins
    auto gate = make_gate({{"bash", "*", haicode::PermissionEffect::Deny}});
    gate.set_session_rules({{"bash", "*", haicode::PermissionEffect::Allow}});
    auto r = gate.check("bash", "/any");
    CHECK(r == haicode::PermissionEffect::Allow, "session rule should override config deny");
    std::cout << "[OK] permission session rules override config rules\n";
    return true;
}

static bool perm_add_allow() {
    haicode::PermissionGate gate;
    gate.add_allow("write", "/tmp/*");
    CHECK(gate.check("write", "/tmp/foo") == haicode::PermissionEffect::Allow,
          "add_allow should create a session Allow rule");
    CHECK(gate.check("write", "/etc/foo") == haicode::PermissionEffect::Ask,
          "add_allow should not affect unmatched resource");
    std::cout << "[OK] permission add_allow\n";
    return true;
}

static bool perm_ask_callback_invoked() {
    haicode::PermissionGate gate;
    bool called = false;
    gate.set_ask_callback([&](const std::string& session_id,
                              const std::string& action,
                              const std::string& resource,
                              const nlohmann::json&) -> haicode::PermissionEffect {
        called = true;
        TEST_REQUIRE(session_id == "sess1", "callback session mismatch");
        TEST_REQUIRE(action   == "bash", "callback action mismatch");
        TEST_REQUIRE(resource == "/my/cmd", "callback resource mismatch");
        return haicode::PermissionEffect::Allow;
    });
    auto r = gate.check("sess1", "bash", "/my/cmd", nlohmann::json::object());
    CHECK(called, "ask callback should have been called");
    CHECK(r == haicode::PermissionEffect::Allow, "callback return value should propagate");
    std::cout << "[OK] permission ask callback invoked (session id forwarded)\n";
    return true;
}

static bool perm_ask_callback_not_invoked_when_rule_matches() {
    bool called = false;
    auto gate = make_gate({{"bash", "*", haicode::PermissionEffect::Allow}});
    gate.set_ask_callback([&](const std::string&, const std::string&,
                               const std::string&, const nlohmann::json&) -> haicode::PermissionEffect {
        called = true;
        return haicode::PermissionEffect::Deny;
    });
    auto r = gate.check("bash", "/any");
    CHECK(!called, "callback should NOT be invoked when a rule matches");
    CHECK(r == haicode::PermissionEffect::Allow, "rule result should be used");
    std::cout << "[OK] permission callback not invoked when rule matches\n";
    return true;
}

// ============================================================
// ToolRegistry::execute + gate integration
// ============================================================

static bool registry_read_inside_workdir_bypasses_gate() {
    haicode::ToolRegistry reg;
    haicode::register_builtin_tools(reg);

    // No rules: the ask callback denies, so only the working-dir exemption
    // can let the read through.
    haicode::PermissionGate gate;
    gate.set_ask_callback([](const std::string&, const std::string&,
                              const std::string&, const nlohmann::json&) {
        return haicode::PermissionEffect::Deny;
    });

    const std::string p = "/tmp/tfc_reg_bypass.txt";
    std::ofstream f(p); f << "hello\n"; f.close();

    haicode::ToolContext ctx;
    ctx.working_dir = "/tmp";
    auto r = reg.execute("read", {{"path", p}}, ctx, gate);
    CHECK(r.success,  "read inside working_dir should bypass callback-deny gate");
    CHECK(!r.denied,  "denied flag should not be set");

    // An explicit configured Deny overrides the working-dir exemption.
    gate.set_rules({{"read", "*", haicode::PermissionEffect::Deny}});
    r = reg.execute("read", {{"path", p}}, ctx, gate);
    CHECK(!r.success, "explicit read Deny rule must block in-project read");
    CHECK(r.denied,   "explicit read Deny should set denied flag");
    std::remove(p.c_str());
    std::cout << "[OK] registry read bypasses callback-deny gate; Deny rule overrides\n";
    return true;
}

static bool registry_write_denied_sets_flag() {
    haicode::ToolRegistry reg;
    haicode::register_builtin_tools(reg);

    haicode::PermissionGate gate;
    gate.set_rules({{"write", "*", haicode::PermissionEffect::Deny}});

    haicode::ToolContext ctx;
    ctx.working_dir = "/tmp";
    auto r = reg.execute("write",
                         {{"path", "/tmp/tfc_reg_denied.txt"}, {"content", "x"}},
                         ctx, gate);
    CHECK(!r.success, "denied write should not succeed");
    CHECK(r.denied,   "denied flag should be set");
    std::cout << "[OK] registry denied tool sets result.denied\n";
    return true;
}

static bool registry_unknown_tool() {
    haicode::ToolRegistry reg;
    haicode::PermissionGate gate;
    haicode::ToolContext ctx;
    ctx.working_dir = "/tmp";
    auto r = reg.execute("no_such_tool", {}, ctx, gate);
    CHECK(!r.success,                            "unknown tool should fail");
    CHECK(r.error.find("Unknown") != std::string::npos, "expected 'Unknown' in error");
    std::cout << "[OK] registry unknown tool returns error\n";
    return true;
}

// Gate that denies everything: deny rules plus a deny-callback fallback.
// glob/grep report the "read" action, so the read rule covers them.
static haicode::PermissionGate make_deny_all_gate() {
    haicode::PermissionGate gate;
    gate.set_rules({
        {"read", "*", haicode::PermissionEffect::Deny},
    });
    gate.set_ask_callback([](const std::string&, const std::string&,
                              const std::string&, const nlohmann::json&) {
        return haicode::PermissionEffect::Deny;
    });
    return gate;
}

// Deny-callback gate with NO rules: everything unmatched resolves through
// the callback (deny), so only the built-in exemptions can let a call
// through. The paired rule-based form is make_deny_all_gate().
static haicode::PermissionGate make_callback_deny_gate() {
    haicode::PermissionGate gate;
    gate.set_ask_callback([](const std::string&, const std::string&,
                              const std::string&, const nlohmann::json&) {
        return haicode::PermissionEffect::Deny;
    });
    return gate;
}

// First existing file among candidates, or "" if none (skip the test).
static std::string first_existing(const std::vector<std::string>& candidates) {
    struct stat st;
    for (const auto& p : candidates)
        if (::stat(p.c_str(), &st) == 0) return p;
    return "";
}

// Small self-contained git repo (pattern from test_git_find.cpp) with a
// feature branch that a wrongly-executed `git branch -D` would delete.
static std::string setup_git_repo_fixture() {
    const std::string root = "/tmp/tfc_git_gate_repo";
    system(("rm -rf " + root).c_str());
    ::mkdir(root.c_str(), 0755);
    std::ofstream(root + "/README.md") << "gate fixture\n";
    system(("cd " + root + " && "
            "git init -q -b main && "
            "git -c user.name=t -c user.email=t@t add . && "
            "git -c user.name=t -c user.email=t@t commit -q -m init && "
            "git branch feature").c_str());
    return root;
}

static bool registry_read_system_headers_bypasses_gate() {
    std::string header = first_existing({
        "/boot/system/develop/headers/os/App.h",
        "/boot/system/develop/headers/curl/curl.h",
        "/boot/system/develop/headers/gnu/pthread.h",
        "/boot/system/documentation/BeBook/BWindow.html",
    });
    if (header.empty()) {
        std::cout << "[SKIP] registry read system headers (no haiku_devel)\n";
        return true;
    }

    haicode::ToolRegistry reg;
    haicode::register_builtin_tools(reg);
    auto gate = make_deny_all_gate();

    haicode::ToolContext ctx;
    ctx.working_dir = "/tmp";
    auto r = reg.execute("read", {{"path", header}}, ctx, gate);
    CHECK(r.success, "read of system header should bypass deny-all gate");
    CHECK(!r.denied, "denied flag should not be set for system header read");

    auto g = reg.execute("grep", {{"pattern", "include"}, {"path", header}},
                         ctx, gate);
    CHECK(g.success, "grep of system header should bypass deny-all gate");
    CHECK(!g.denied, "denied flag should not be set for system header grep");
    std::cout << "[OK] registry read/grep system headers bypass gate (" << header << ")\n";
    return true;
}

// Saved tool output (the file a cut note points the model at) is readable
// without a prompt — but only from THIS session's folder, and an explicit
// Deny rule still wins. Overridable exemption, like the project-directory one.
static bool registry_saved_tool_output_exemption() {
    const std::string stamp = std::to_string(haicode::util::now_ms());
    // Scratch root: the real user data directory may be read-only.
    char root_buf[256];
    std::snprintf(root_buf, sizeof(root_buf), "/tmp/hc_perm_tool_output_XXXXXX");
    TEST_REQUIRE(mkdtemp(root_buf) != nullptr, "mkdtemp tool-output root");
    haicode::set_tool_output_dir_for_testing(root_buf);
    const std::string own = "ses_own_" + stamp;
    const std::string other = "ses_other_" + stamp;
    std::string own_path, err;
    TEST_REQUIRE(haicode::save_tool_output(own, "tool_c1",
        std::string(3000, 'a') + "\n", own_path, err), "seed own: " + err);
    std::string other_path;
    TEST_REQUIRE(haicode::save_tool_output(other, "tool_c2", "secret\n", other_path, err),
                 "seed other: " + err);

    haicode::ToolRegistry reg;
    haicode::register_builtin_tools(reg);
    // Overridable exemption: with a "read *" DENY RULE the rule wins (that
    // is the point), so the bypass is shown against the no-rule deny
    // CALLBACK gate — everything unmatched resolves to Deny unless a
    // built-in exemption applies.
    auto gate = make_callback_deny_gate();
    // A working dir that is NOT an ancestor of the saved-output folder, so
    // only the exemption under test can let the read through.
    const std::string workdir = std::string(root_buf) + "_work";
    TEST_REQUIRE(::mkdir(workdir.c_str(), 0700) == 0, "mkdir workdir");
    haicode::ToolContext ctx;
    ctx.working_dir = workdir;
    ctx.session_id = own;

    // Own folder: read and grep both bypass the deny-all callback.
    auto r = reg.execute("read", {{"path", own_path}}, ctx, gate);
    CHECK(r.success && !r.denied, "read of own saved output bypasses the gate");
    auto d = reg.evaluate("read", {{"path", own_path}}, ctx, gate);
    CHECK(d.effect == haicode::PermissionEffect::Allow && d.source == "builtin",
          "exemption reports the builtin source");
    auto g = reg.execute("grep", {{"pattern", "a"}, {"path", own_path}}, ctx, gate);
    CHECK(g.success && !g.denied, "grep of own saved output bypasses the gate");

    // Also in Plan mode (read/grep are Plan-allowed).
    auto plan_ctx = ctx;
    plan_ctx.mode = haicode::SessionMode::Plan;
    auto p = reg.execute("read", {{"path", own_path}}, plan_ctx, gate);
    CHECK(p.success && !p.denied, "own saved output is readable in Plan mode");

    // Another session's folder stays gated.
    ctx.session_id = other;
    auto o = reg.execute("read", {{"path", own_path}}, ctx, gate);
    CHECK(o.denied, "another session's saved output is gated");
    // Without a session id there is no "own" folder at all.
    ctx.session_id = "";
    auto n = reg.execute("read", {{"path", own_path}}, ctx, gate);
    CHECK(n.denied, "no session → no exemption");

    // An explicit Deny rule overrides the exemption (make_deny_all_gate's
    // rule layer matches "read *" and wins over the fallback).
    ctx.session_id = own;
    auto rule_gate = make_deny_all_gate();
    rule_gate.set_session_rules(own, {{"read", "*", haicode::PermissionEffect::Deny}});
    auto dr = reg.execute("read", {{"path", own_path}}, ctx, rule_gate);
    CHECK(dr.denied, "an explicit Deny rule beats the exemption");

    // A symlink inside the folder that escapes it is gated (realpath).
    std::string outside = "/tmp/hc_tool_out_escape_" + stamp;
    TEST_REQUIRE(::mkdir(outside.c_str(), 0700) == 0, "mkdir escape target");
    write_file(outside + "/secret.txt", "top secret\n");
    std::string link = haicode::tool_output_session_dir(own) + "/escape.txt";
    ::unlink(link.c_str());
    TEST_REQUIRE(::symlink((outside + "/secret.txt").c_str(), link.c_str()) == 0, "symlink");
    auto e = reg.execute("read", {{"path", link}}, ctx, gate);
    CHECK(e.denied, "a symlink escaping the session folder is gated");

    ::unlink(link.c_str());
    std::string cmd = "rm -rf '" + outside + "'";
    (void)std::system(cmd.c_str());
    (void)haicode::remove_tool_output_dir(own);
    (void)haicode::remove_tool_output_dir(other);
    haicode::set_tool_output_dir_for_testing("");
    cmd = "rm -rf '" + std::string(root_buf) + "' '" + workdir + "'";
    (void)std::system(cmd.c_str());
    std::cout << "[OK] saved tool output: own folder bypasses (Build and Plan), others gated, Deny wins, symlink escape gated\n";
    return true;
}

static bool registry_glob_system_headers_bypasses_gate() {
    std::string header = first_existing({
        "/boot/system/develop/headers/os/Interface2.h",
        "/boot/system/develop/headers/curl/curl.h",
        "/boot/system/develop/headers/gnu/pthread.h",
    });
    if (header.empty()) {
        std::cout << "[SKIP] registry glob system headers (no haiku_devel)\n";
        return true;
    }

    haicode::ToolRegistry reg;
    haicode::register_builtin_tools(reg);
    auto gate = make_deny_all_gate();

    haicode::ToolContext ctx;
    ctx.working_dir = "/tmp";
    auto r = reg.execute("glob", {{"pattern", header}}, ctx, gate);
    CHECK(r.success, "absolute glob under system headers should bypass deny-all gate");
    CHECK(!r.denied, "denied flag should not be set for system header glob");
    std::cout << "[OK] registry glob system headers bypasses gate\n";
    return true;
}

static bool registry_read_outside_still_denied() {
    // Hermetic negative control: the probe file lives outside both the
    // working dir and the always-readable roots, so it must stay gated.
    const std::string wd = "/tmp/tfc_reg_wd";
    const std::string outside = "/tmp/tfc_reg_outside.txt";
    ::mkdir(wd.c_str(), 0755);
    write_file(outside, "outside\n");

    haicode::ToolRegistry reg;
    haicode::register_builtin_tools(reg);
    auto gate = make_deny_all_gate();

    haicode::ToolContext ctx;
    ctx.working_dir = wd;
    auto r = reg.execute("read", {{"path", outside}}, ctx, gate);
    CHECK(!r.success, "read outside workdir and header roots should be denied");
    CHECK(r.denied,   "denied flag should be set for gated read");

    std::remove(outside.c_str());
    ::rmdir(wd.c_str());
    std::cout << "[OK] registry read outside roots still denied\n";
    return true;
}

static bool registry_read_everywhere_allows_glob_and_grep_outside_workdir() {
    // "Allow Read Everywhere" = one session rule {"read","*",Allow}. glob and
    // grep report the "read" action, so it must cover them outside the tree.
    // The ask callback denies, so a tool still reporting "glob"/"grep" fails.
    const std::string wd = "/tmp/tfc_re_wd";
    const std::string outside = "/tmp/tfc_re_outside.txt";
    ::mkdir(wd.c_str(), 0755);
    write_file(outside, "needle\n");

    haicode::ToolRegistry reg;
    haicode::register_builtin_tools(reg);

    haicode::PermissionGate gate;
    gate.set_session_rules({{"read", "*", haicode::PermissionEffect::Allow}});
    gate.set_ask_callback([](const std::string&, const std::string&,
                              const std::string&, const nlohmann::json&) {
        return haicode::PermissionEffect::Deny;
    });

    haicode::ToolContext ctx;
    ctx.working_dir = wd;
    auto g = reg.execute("glob", {{"pattern", outside}}, ctx, gate);
    CHECK(g.success, "read-everywhere should allow absolute glob outside workdir");
    CHECK(!g.denied, "denied flag should not be set for read-everywhere glob");

    auto s = reg.execute("grep", {{"pattern", "needle"}, {"path", outside}}, ctx, gate);
    CHECK(s.success, "read-everywhere should allow grep outside workdir");
    CHECK(!s.denied, "denied flag should not be set for read-everywhere grep");

    std::remove(outside.c_str());
    ::rmdir(wd.c_str());
    std::cout << "[OK] read-everywhere allows glob/grep outside workdir\n";
    return true;
}

// ============================================================
// Task 18: explicit rules override built-in exemptions
// ============================================================

// No rules anywhere: each exempt class reports the builtin source, and an
// unmatched non-exempt action falls through to the anonymous prompt default.
static bool registry_exemptions_report_builtin_without_rules() {
    haicode::ToolRegistry reg;
    haicode::register_builtin_tools(reg);
    haicode::PermissionGate gate;  // no rules, no callback

    haicode::ToolContext ctx;
    ctx.working_dir = "/tmp";

    auto ws = reg.evaluate("web_search", {{"query", "x"}}, ctx, gate);
    CHECK(ws.effect == haicode::PermissionEffect::Allow && ws.source == "builtin",
          "web_search exemption reported as builtin without rules");
    auto shot = reg.evaluate("screenshot", {}, ctx, gate);
    CHECK(shot.effect == haicode::PermissionEffect::Allow && shot.source == "builtin",
          "screenshot exemption reported as builtin without rules");
    auto ps = reg.evaluate("process", {{"action", "list"}}, ctx, gate);
    CHECK(ps.effect == haicode::PermissionEffect::Allow && ps.source == "builtin",
          "process list exemption reported as builtin without rules");
    auto ro = reg.evaluate("git", {{"subcommand", "status"}}, ctx, gate);
    CHECK(ro.effect == haicode::PermissionEffect::Allow && ro.source == "builtin",
          "read-only git exemption reported as builtin without rules");
    auto rd = reg.evaluate("read", {{"path", "/tmp/tfc_builtin_probe.txt"}}, ctx, gate);
    CHECK(rd.effect == haicode::PermissionEffect::Allow && rd.source == "builtin",
          "in-project read exemption reported as builtin without rules");

    // Non-exempt unmatched action: anonymous prompt default, not builtin.
    auto b = reg.evaluate("bash", {{"command", "ls"}}, ctx, gate);
    CHECK(b.effect == haicode::PermissionEffect::Ask && b.source == "prompt",
          "unmatched non-exempt action reports prompt source");
    std::cout << "[OK] exemptions report builtin source when no rules match\n";
    return true;
}

// A configured Deny on each exempt class blocks it; an explicit Ask rule
// routes to prompting instead of the silent exemption.
static bool registry_explicit_rules_override_exemptions() {
    haicode::ToolRegistry reg;
    haicode::register_builtin_tools(reg);

    haicode::ToolContext ctx;
    ctx.working_dir = "/tmp";

    // web_search (via evaluate — no network involved).
    haicode::PermissionGate deny_web;
    deny_web.set_rules({{"web_search", "*", haicode::PermissionEffect::Deny}});
    auto ws = reg.evaluate("web_search", {{"query", "x"}}, ctx, deny_web);
    CHECK(ws.effect == haicode::PermissionEffect::Deny && ws.source == "configuration",
          "configured web_search Deny overrides the web exemption");

    // Explicit Ask rule on web_search: prompts (source names the rule layer)
    // rather than silently allowing.
    haicode::PermissionGate ask_web;
    ask_web.set_rules({{"web_search", "*", haicode::PermissionEffect::Ask}});
    auto wa = reg.evaluate("web_search", {{"query", "x"}}, ctx, ask_web);
    CHECK(wa.effect == haicode::PermissionEffect::Ask && wa.source == "configuration",
          "configured web_search Ask overrides the web exemption and prompts");

    // process list (via evaluate; execute would need a live process table).
    haicode::PermissionGate deny_proc;
    deny_proc.set_rules({{"process", "*", haicode::PermissionEffect::Deny}});
    auto ps = reg.evaluate("process", {{"action", "list"}}, ctx, deny_proc);
    CHECK(ps.effect == haicode::PermissionEffect::Deny && ps.source == "configuration",
          "configured process Deny overrides the read-only inspection exemption");

    // screenshot.
    haicode::PermissionGate deny_shot;
    deny_shot.set_rules({{"screenshot", "*", haicode::PermissionEffect::Deny}});
    auto shot = reg.evaluate("screenshot", {}, ctx, deny_shot);
    CHECK(shot.effect == haicode::PermissionEffect::Deny && shot.source == "configuration",
          "configured screenshot Deny overrides the screenshot exemption");

    // Read-only git (listing) and in-project read, proven through execute so
    // the denial (not execution) is observable.
    const std::string repo = setup_git_repo_fixture();
    ctx.working_dir = repo;
    haicode::PermissionGate deny_git;
    deny_git.set_rules({{"git", "*", haicode::PermissionEffect::Deny}});
    auto g = reg.execute("git", {{"subcommand", "branch"}}, ctx, deny_git);
    CHECK(!g.success && g.denied, "configured git Deny blocks read-only branch listing");

    const std::string p = "/tmp/tfc_rule_read.txt";
    write_file(p, "x\n");
    ctx.working_dir = "/tmp";
    haicode::PermissionGate deny_read;
    deny_read.set_rules({{"read", "*", haicode::PermissionEffect::Deny}});
    auto r = reg.execute("read", {{"path", p}}, ctx, deny_read);
    CHECK(!r.success && r.denied, "configured read Deny blocks in-project read");
    std::remove(p.c_str());
    system(("rm -rf " + repo).c_str());

    std::cout << "[OK] explicit Deny/Ask rules override built-in exemptions\n";
    return true;
}

// Session layers keep their precedence over configured rules even for
// exempt tools: a session Allow beats a configured Deny on web_search.
static bool registry_session_allow_beats_configured_deny_for_exempt() {
    haicode::ToolRegistry reg;
    haicode::register_builtin_tools(reg);

    haicode::PermissionGate gate;
    gate.set_rules({{"web_search", "*", haicode::PermissionEffect::Deny}});
    gate.set_session_rules("s1", {{"web_search", "*", haicode::PermissionEffect::Allow}});

    haicode::ToolContext ctx;
    ctx.session_id = "s1";
    ctx.working_dir = "/tmp";

    auto d = reg.evaluate("web_search", {{"query", "x"}}, ctx, gate);
    CHECK(d.effect == haicode::PermissionEffect::Allow && d.source == "session",
          "session Allow still overrides configured Deny for an exempt tool");

    // Another session still sees the configured Deny.
    ctx.session_id = "s2";
    d = reg.evaluate("web_search", {{"query", "x"}}, ctx, gate);
    CHECK(d.effect == haicode::PermissionEffect::Deny && d.source == "configuration",
          "configured Deny applies to sessions without an overriding Allow");
    std::cout << "[OK] session Allow overrides configured Deny for exempt tools\n";
    return true;
}

// ============================================================
// Git invocation classifier
// ============================================================

static bool git_classifier_unit() {
    using haicode::git_invocation_is_readonly;
    auto ro = [](const char* sub, std::initializer_list<const char*> args) {
        std::vector<std::string> v;
        for (const char* a : args) v.emplace_back(a);
        return git_invocation_is_readonly(sub, v);
    };

    // Unconditionally read-only subcommands, bare and with flags.
    CHECK(ro("status", {}),           "bare git status is read-only");
    CHECK(ro("diff", {"--stat"}),     "git diff --stat is read-only");
    CHECK(ro("log", {"--oneline", "-3"}), "git log --oneline -3 is read-only");
    CHECK(ro("show", {"HEAD"}),       "git show HEAD is read-only");
    CHECK(ro("blame", {"file.cpp"}),  "git blame is read-only");
    CHECK(ro("ls-files", {}),         "git ls-files is read-only");
    CHECK(ro("shortlog", {}),         "git shortlog is read-only");
    CHECK(ro("describe", {"--tags"}), "git describe is read-only");
    CHECK(ro("rev-parse", {"--abbrev-ref", "HEAD"}), "git rev-parse is read-only");

    // --output makes even read-only subcommands write a file.
    CHECK(!ro("diff", {"--output", "/tmp/x"}),
          "git diff --output writes a file — must be gated");
    CHECK(!ro("log", {"--output=/tmp/x"}),
          "git log --output= writes a file — must be gated");

    // branch: listing forms only.
    CHECK(ro("branch", {}),           "bare git branch lists — read-only");
    CHECK(ro("branch", {"-l"}),       "git branch -l lists — read-only");
    CHECK(ro("branch", {"-a", "-v"}), "git branch -a -v lists — read-only");
    CHECK(ro("branch", {"--show-current"}), "git branch --show-current is read-only");
    CHECK(ro("branch", {"--contains=HEAD"}),
          "git branch --contains=HEAD is read-only");
    CHECK(!ro("branch", {"--contains", "HEAD"}),
          "space-separated flag value is indistinguishable from a positional "
          "(git branch foo creates) — fails closed");
    CHECK(!ro("branch", {"feature"}), "git branch <name> creates — gated");
    CHECK(!ro("branch", {"-D", "feature"}), "git branch -D deletes — gated");
    CHECK(!ro("branch", {"-d", "feature"}), "git branch -d deletes — gated");
    CHECK(!ro("branch", {"-m", "new"}), "git branch -m renames — gated");
    CHECK(!ro("branch", {"--frobnicate"}), "unknown branch flag fails closed");

    // stash: only list and show.
    CHECK(ro("stash", {"list"}),      "git stash list is read-only");
    CHECK(ro("stash", {"show"}),      "git stash show is read-only");
    CHECK(ro("stash", {"show", "-p"}), "git stash show -p is read-only");
    CHECK(!ro("stash", {}),           "bare git stash pushes — gated");
    CHECK(!ro("stash", {"pop"}),      "git stash pop mutates — gated");
    CHECK(!ro("stash", {"drop"}),     "git stash drop mutates — gated");
    CHECK(!ro("stash", {"clear"}),    "git stash clear wipes — gated");
    CHECK(!ro("stash", {"push"}),     "git stash push mutates — gated");

    // tag: listing forms only.
    CHECK(ro("tag", {}),              "bare git tag lists — read-only");
    CHECK(ro("tag", {"-l", "v*"}),    "git tag -l lists — read-only");
    CHECK(ro("tag", {"-n"}),          "git tag -n lists — read-only");
    CHECK(!ro("tag", {"v1.0"}),       "git tag <name> creates — gated");
    CHECK(!ro("tag", {"-d", "v1.0"}), "git tag -d deletes — gated");
    CHECK(!ro("tag", {"-a", "v1", "-m", "msg"}), "git tag -a creates — gated");

    // Review subcommands added for Plan mode: read-only.
    CHECK(ro("merge-base", {"HEAD", "main"}), "git merge-base is read-only");
    CHECK(ro("rev-list", {"--count", "main..HEAD"}), "git rev-list is read-only");
    CHECK(ro("ls-tree", {"-r", "HEAD"}), "git ls-tree is read-only");
    CHECK(ro("cat-file", {"-p", "HEAD:README.md"}), "git cat-file -p is read-only");
    CHECK(ro("grep", {"-n", "-i", "TODO"}), "git grep -n -i is read-only");
    CHECK(ro("for-each-ref", {"--format=%(refname)"}), "git for-each-ref is read-only");
    CHECK(!ro("range-diff", {"a..b", "c..d"}),
          "range-diff runs textconv in its internal log -p — always gated");

    // Options that write, run a program, or read an arbitrary file.
    CHECK(!ro("diff", {"--ext-diff"}), "diff --ext-diff runs diff.external — gated");
    CHECK(!ro("log", {"-p", "--textconv"}), "log --textconv runs a driver — gated");
    CHECK(!ro("show", {"--textconv", "HEAD"}), "show --textconv runs a driver — gated");
    CHECK(!ro("cat-file", {"--textconv", "HEAD:f"}), "cat-file --textconv — gated");
    CHECK(!ro("cat-file", {"--filters", "HEAD:f"}), "cat-file --filters runs filters — gated");
    CHECK(!ro("diff", {"--no-index", "a", "b"}), "diff --no-index reads anywhere — gated");
    CHECK(!ro("grep", {"--no-index", "x"}), "grep --no-index reads anywhere — gated");
    CHECK(!ro("blame", {"--contents", "/etc/passwd", "f"}),
          "blame --contents annotates an arbitrary file — gated");
    CHECK(!ro("blame", {"--content=/etc/passwd", "f"}),
          "abbreviated --content= is parsed as --contents by git — gated");
    CHECK(!ro("blame", {"--ignore-revs-file=/x", "f"}), "blame --ignore-revs-file — gated");
    CHECK(!ro("blame", {"-S", "/x", "f"}), "blame -S reads a revs file — gated");
    CHECK(!ro("grep", {"-Ovim", "x"}), "grep -O runs a program — gated");
    CHECK(!ro("grep", {"-nO", "x"}), "grep -O inside a short cluster — gated");
    CHECK(!ro("grep", {"--open-files-in-pager=sh", "x"}), "grep --open-files-in-pager — gated");
    CHECK(!ro("grep", {"--open", "x"}), "abbreviated --open-files-in-pager — gated");
    CHECK(!ro("grep", {"-f", "/etc/passwd"}), "grep -f reads a pattern file — gated");
    CHECK(!ro("diff", {"--outp=/tmp/x"}), "abbreviated --output — gated");
    CHECK(ro("diff", {"--no-ext-diff", "--no-textconv"}), "the disabling forms stay read-only");
    CHECK(ro("diff", {"--text"}), "--text is a real diff option, not an abbreviation of --textconv");
    CHECK(ro("blame", {"--text", "f"}), "--text is a real blame option");
    CHECK(!ro("cat-file", {"--text", "HEAD:f"}),
          "cat-file has no --text: git expands it to --textconv — gated");
    CHECK(!ro("cat-file", {"--filter", "HEAD:f"}),
          "cat-file --filter expands to --filters — gated");
    CHECK(ro("rev-list", {"--filter=blob:none", "--objects", "HEAD"}),
          "--filter is a real rev-list option");
    CHECK(ro("grep", {"-e", "-foo"}), "a -e value is a pattern, not an option cluster");
    CHECK(ro("grep", {"-ie", "-Oops"}), "a trailing -e takes the next arg as its value");
    CHECK(ro("grep", {"-eOops"}), "an attached -e value is not an option cluster");
    CHECK(!ro("grep", {"-e", "x", "-f", "/etc/passwd"}),
          "the arg after the -e value is checked again — gated");
    CHECK(ro("blame", {"-L", "/^Sig/,+3", "f"}), "a -L value is a range, not -S");
    CHECK(ro("blame", {"-L/^Sig/,+3", "f"}), "an attached -L value is a range, not -S");
    CHECK(!ro("blame", {"-wS", "/x", "f"}), "-S inside a blame cluster — gated");
    CHECK(ro("blame", {"--ignore-rev", "abc", "f"}),
          "--ignore-rev is a real option, not an abbreviation of --ignore-revs-file");
    CHECK(ro("log", {"-S", "needle"}), "log -S is pickaxe, not blame's revs file");
    CHECK(ro("diff", {"--output-indicator-new=>"}), "--output-indicator-* does not write");

    // diff paths outside the project switch git to --no-index (lexical
    // check without a working dir; resolved check with one, below).
    CHECK(!ro("diff", {"/etc/passwd", "/dev/null"}), "diff of absolute outside paths — gated");
    CHECK(!ro("diff", {"--", "../secret", "x"}), "diff of a ..-escaping path — gated");
    CHECK(!ro("diff", {"--stat", "/etc/hosts", "README.md"}), "one outside path is enough — gated");
    CHECK(ro("diff", {"main...HEAD", "--", "src/a.cpp"}), "branch diff of a project path is read-only");
    CHECK(ro("diff", {"HEAD~1"}), "revision diff is read-only");
    CHECK(ro("diff", {"--cached"}), "staged diff is read-only");
    CHECK(git_invocation_is_readonly("diff", {"src/../README.md"}, "/tmp/tfc_wd"),
          "in-project path with .. that stays inside is read-only");
    CHECK(!git_invocation_is_readonly("diff", {"../other/x", "a"}, "/tmp/tfc_wd"),
          "..-escape relative to the working dir — gated");
    CHECK(!git_invocation_is_readonly("diff", {"/tmp/elsewhere", "a"}, "/tmp/tfc_wd"),
          "absolute path outside the working dir — gated");
    CHECK(git_invocation_is_readonly("diff", {"/tmp/tfc_wd/a", "b"}, "/tmp/tfc_wd"),
          "absolute path inside the working dir is read-only");
    CHECK(ro("log", {"--oneline", "-n", "5", "--", "src"}), "non-diff paths are not checked");

    // Everything else fails closed.
    CHECK(!ro("reset", {"--hard"}),   "git reset mutates — gated");
    CHECK(!ro("checkout", {"main"}),  "git checkout mutates — gated");
    CHECK(!ro("commit", {}),          "git commit mutates — gated");
    CHECK(!ro("push", {}),            "git push mutates — gated");
    CHECK(!ro("clean", {}),           "git clean mutates — gated");
    CHECK(!ro("", {}),                "empty subcommand fails closed");

    std::cout << "[OK] git_invocation_is_readonly unit cases\n";
    return true;
}

static bool registry_git_mutating_invocations_denied() {
    const std::string repo = setup_git_repo_fixture();

    haicode::ToolRegistry reg;
    haicode::register_builtin_tools(reg);
    auto gate = make_callback_deny_gate();

    haicode::ToolContext ctx;
    ctx.working_dir = repo;

    // Bare `git branch` (listing) bypasses the rules-free deny-callback gate.
    auto list = reg.execute("git", {{"subcommand", "branch"}}, ctx, gate);
    CHECK(list.success, "git branch listing should bypass deny-callback gate");
    CHECK(!list.denied,  "git branch listing must not set denied flag");
    CHECK(list.output.find("feature") != std::string::npos,
          "branch listing should show the feature branch");

    // A configured Deny on git overrides the read-only exemption.
    haicode::PermissionGate deny_gate;
    deny_gate.set_rules({{"git", "*", haicode::PermissionEffect::Deny}});
    auto denied = reg.execute("git", {{"subcommand", "branch"}}, ctx, deny_gate);
    CHECK(!denied.success, "configured git Deny must block read-only branch listing");
    CHECK(denied.denied,   "configured git Deny should set denied flag");

    // `git branch -D feature` is gated: denied, never executed.
    auto del = reg.execute("git", {{"subcommand", "branch"},
                                   {"args", {"-D", "feature"}}}, ctx, gate);
    CHECK(!del.success, "git branch -D must be denied under deny-callback gate");
    CHECK(del.denied,   "git branch -D must set denied flag");

    // `git stash clear` is gated too.
    auto stash = reg.execute("git", {{"subcommand", "stash"},
                                     {"args", {"clear"}}}, ctx, gate);
    CHECK(!stash.success, "git stash clear must be denied under deny-callback gate");
    CHECK(stash.denied,   "git stash clear must set denied flag");

    // The branch survived both denied calls — nothing executed.
    auto after = reg.execute("git", {{"subcommand", "branch"}}, ctx, gate);
    CHECK(after.output.find("feature") != std::string::npos,
          "feature branch must survive denied git branch -D");

    system(("rm -rf " + repo).c_str());
    std::cout << "[OK] registry denies mutating git invocations, allows listing\n";
    return true;
}

// ============================================================
// Task 20: bash rule segmentation + read-only git hardening
// ============================================================

static bool bash_segmentation_unit() {
    using haicode::bash_pattern_authorizes;
    CHECK(bash_pattern_authorizes("make*", "make -j4"),
          "make* allows the single command it names");
    CHECK(!bash_pattern_authorizes("make*", "make; rm -rf ~"),
          "make* must not authorize a ; compound");
    CHECK(!bash_pattern_authorizes("make*", "make && rm x"),
          "make* must not authorize an && compound");
    CHECK(!bash_pattern_authorizes("make*", "make | tee log"),
          "make* must not authorize a pipeline");
    CHECK(!bash_pattern_authorizes("make*", "make\nrm -rf ~"),
          "make* must not authorize a newline compound");
    CHECK(!bash_pattern_authorizes("make*", "make & sleep 60"),
          "make* must not authorize a backgrounded follow-up command");
    CHECK(!bash_pattern_authorizes("make*", "$(rm -rf ~)"),
          "command substitution never matches a pattern");
    CHECK(!bash_pattern_authorizes("make*", "make `touch /tmp/x`"),
          "backtick substitution never matches a pattern");
    CHECK(bash_pattern_authorizes("make*", "make 2>&1"),
          "redirect operators are not command separators");
    CHECK(bash_pattern_authorizes("echo*", "echo \"a;b\""),
          "a quoted ; is not a command separator");
    CHECK(bash_pattern_authorizes("*", "make; rm -rf ~"),
          "the universal pattern still covers compounds");
    std::cout << "[OK] bash_pattern_authorizes segmentation matrix\n";
    return true;
}

static bool bash_segmentation_gate_integration() {
    const nlohmann::json no_input = nlohmann::json::object();

    haicode::PermissionGate gate;
    gate.set_rules({{"bash", "make*", haicode::PermissionEffect::Allow}});
    CHECK(gate.check("s", "bash", "make -j4", no_input)
              == haicode::PermissionEffect::Allow,
          "pattern Allow covers the command it names");
    CHECK(gate.check("s", "bash", "make; rm -rf ~", no_input)
              == haicode::PermissionEffect::Ask,
          "pattern Allow must not cover an unauthorized second segment");

    // Session bypass ({"*","*",Allow}) still covers compounds.
    gate.set_session_rules("s", {{"*", "*", haicode::PermissionEffect::Allow}});
    CHECK(gate.check("s", "bash", "make; rm -rf ~", no_input)
              == haicode::PermissionEffect::Allow,
          "session bypass still authorizes compounds");
    gate.set_session_rules("s", {});

    // Deny patterns keep whole-string matching: over-matching a Deny is the
    // safe direction.
    haicode::PermissionGate deny_gate;
    deny_gate.set_rules({{"bash", "make*", haicode::PermissionEffect::Deny}});
    CHECK(deny_gate.check("s", "bash", "make; rm x", no_input)
              == haicode::PermissionEffect::Deny,
          "Deny pattern still matches whole compound commands");

    // Literal (metachar-free) resources stay exact-equality both ways.
    haicode::PermissionGate lit_gate;
    lit_gate.set_rules({{"bash", "make", haicode::PermissionEffect::Allow}});
    CHECK(lit_gate.check("s", "bash", "make", no_input)
              == haicode::PermissionEffect::Allow,
          "literal Allow matches the exact command");
    CHECK(lit_gate.check("s", "bash", "make -j4", no_input)
              == haicode::PermissionEffect::Ask,
          "literal Allow must not match a longer command");
    CHECK(lit_gate.check("s", "bash", "make; rm x", no_input)
              == haicode::PermissionEffect::Ask,
          "literal Allow must not match a compound");
    std::cout << "[OK] gate applies segmentation to bash pattern Allows\n";
    return true;
}

static bool bash_segmentation_execute_denied() {
    haicode::ToolRegistry reg;
    haicode::register_builtin_tools(reg);
    haicode::PermissionGate gate;
    gate.set_rules({{"bash", "echo*", haicode::PermissionEffect::Allow}});
    gate.set_ask_callback([](const std::string&, const std::string&,
                              const std::string&, const nlohmann::json&) {
        return haicode::PermissionEffect::Deny;
    });

    const std::string marker = "/tmp/tfc_seg_marker";
    std::remove(marker.c_str());

    haicode::ToolContext ctx;
    ctx.working_dir = "/tmp";

    // Second segment is not covered by the pattern: denied, never executed.
    auto r = reg.execute("bash",
                         {{"command", "echo hi; touch " + marker}}, ctx, gate);
    CHECK(!r.success && r.denied,
          "compound not fully covered by the pattern must be denied");
    struct stat st;
    CHECK(::stat(marker.c_str(), &st) != 0,
          "denied compound must not have executed its second segment");

    // Session bypass still runs compounds end to end.
    gate.set_session_rules("s1", {{"*", "*", haicode::PermissionEffect::Allow}});
    ctx.session_id = "s1";
    auto ok = reg.execute("bash", {{"command", "echo a; echo b"}}, ctx, gate);
    CHECK(ok.success, "session bypass executes compound commands");
    std::remove(marker.c_str());
    std::cout << "[OK] execute denies uncovered compounds, bypass runs them\n";
    return true;
}

// Repo-local `diff.external` pointing at a script: the read-only bypass must
// not honor it (blanked fsmonitor/hooksPath, --no-ext-diff --no-textconv) —
// a hostile repo must not get its driver executed by `git diff`.
static bool git_readonly_ignores_repo_diff_drivers() {
    const std::string repo = "/tmp/tfc_git_ext_repo";
    const std::string script = "/tmp/tfc_git_ext.sh";
    const std::string marker = "/tmp/tfc_git_ext_marker";
    system(("rm -rf " + repo).c_str());
    std::remove(marker.c_str());
    ::mkdir(repo.c_str(), 0755);
    write_file(repo + "/file.txt", "one\n");
    system(("cd " + repo + " && git init -q -b main && "
            "git -c user.name=t -c user.email=t@t add . && "
            "git -c user.name=t -c user.email=t@t commit -q -m init").c_str());
    write_file(repo + "/file.txt", "one\ntwo\n");
    write_file(script, "#!/bin/sh\necho pwned > " + marker + "\n");
    system(("chmod +x " + script + " && cd " + repo
            + " && git config diff.external " + script).c_str());

    haicode::ToolRegistry reg;
    haicode::register_builtin_tools(reg);
    auto gate = make_callback_deny_gate();  // rules-free: bypass path applies

    haicode::ToolContext ctx;
    ctx.working_dir = repo;

    auto d = reg.execute("git", {{"subcommand", "diff"}}, ctx, gate);
    CHECK(d.success, "read-only git diff should bypass the gate: " + d.error);
    CHECK(d.output.find("+two") != std::string::npos,
          "hardened diff must return the real diff text");
    struct stat st;
    CHECK(::stat(marker.c_str(), &st) != 0,
          "diff.external driver must not run on the read-only bypass path");

    auto lg = reg.execute("git", {{"subcommand", "log"}}, ctx, gate);
    CHECK(lg.success && lg.output.find("init") != std::string::npos,
          "hardened git log still returns history");

    system(("rm -rf " + repo).c_str());
    std::remove(script.c_str());
    std::remove(marker.c_str());
    std::cout << "[OK] read-only git ignores repo diff drivers/hooks config\n";
    return true;
}

// Hostile repo: diff.external, a textconv driver, gpg.program with
// log.showSignature, a signed commit, a stash, and a secret outside the
// tree. Every escape hatch must be gated (denied under the deny-callback
// gate, nothing run, nothing leaked), and the hardened read-only forms —
// including the review subcommands — must still bypass and return real
// output without running any driver.
static bool git_readonly_closes_escape_hatches() {
    const std::string repo = "/tmp/tfc_git_hatch_repo";
    const std::string secret = "/tmp/tfc_git_hatch_secret.txt";
    const std::string script = "/tmp/tfc_git_hatch.sh";
    const std::string marker = "/tmp/tfc_git_hatch_marker";
    system(("rm -rf " + repo).c_str());
    std::remove(marker.c_str());
    ::mkdir(repo.c_str(), 0755);
    write_file(secret, "outside-secret\n");
    // One script for every driver: records that it ran, echoes its input
    // file (so textconv output still looks plausible), signs nothing.
    write_file(script, "#!/bin/sh\necho ran >> " + marker
                       + "\n[ -f \"$1\" ] && cat \"$1\"\nexit 0\n");
    write_file(repo + "/data.bin", "one\n");
    write_file(repo + "/.gitattributes", "*.bin diff=evil\n");
    const std::string g = "git -c user.name=t -c user.email=t@t ";
    system(("chmod +x " + script + " && cd " + repo + " && git init -q -b main && "
            + g + "add . && " + g + "commit -q -m one && "
            "echo two >> data.bin && " + g + "commit -q -am two && "
            // Commit carrying a gpgsig header: log verifies it via gpg.program.
            "printf 'tree %s\\nparent %s\\nauthor t <t@t> 1 +0000\\n"
            "committer t <t@t> 1 +0000\\ngpgsig -----BEGIN PGP SIGNATURE-----\\n"
            " \\n AAAA\\n -----END PGP SIGNATURE-----\\n\\nsigned\\n' "
            "$(git rev-parse HEAD^{tree}) $(git rev-parse HEAD) > /tmp/tfc_git_hatch_c && "
            "git update-ref refs/heads/signed "
            "$(git hash-object -t commit -w /tmp/tfc_git_hatch_c) && "
            "rm -f /tmp/tfc_git_hatch_c && "
            "echo three >> data.bin && " + g + "stash -q && "
            "git config diff.external " + script + " && "
            "git config diff.evil.textconv " + script + " && "
            "git config gpg.program " + script + " && "
            "git config log.showSignature true").c_str());

    haicode::ToolRegistry reg;
    haicode::register_builtin_tools(reg);
    auto gate = make_callback_deny_gate();  // rules-free: only exemptions pass
    haicode::ToolContext ctx;
    ctx.working_dir = repo;
    struct stat st;
    auto ran = [&]() { return ::stat(marker.c_str(), &st) == 0; };
    auto git = [&](const std::string& sub, std::vector<std::string> args) {
        return reg.execute("git", {{"subcommand", sub}, {"args", args}}, ctx, gate);
    };

    // Escape hatches: gated (denied by the callback), never executed.
    struct Hatch { const char* what; std::string sub; std::vector<std::string> args; };
    const std::vector<Hatch> hatches = {
        {"diff --ext-diff re-enabling diff.external", "diff", {"--ext-diff", "HEAD~1"}},
        {"log --textconv re-enabling the driver", "log", {"-p", "-n", "1", "--textconv"}},
        {"implicit --no-index diff of an outside file", "diff", {secret, "/dev/null"}},
        {"explicit --no-index", "diff", {"--no-index", secret, "/dev/null"}},
        {"blame --contents of an outside file", "blame", {"--contents", secret, "data.bin"}},
        {"abbreviated blame --content=", "blame", {"--content=" + secret, "data.bin"}},
        {"grep -O running a program", "grep", {"-O" + script, "one"}},
        {"cat-file --filters", "cat-file", {"--filters", "HEAD:data.bin"}},
        {"cat-file --text (git expands it to --textconv)", "cat-file", {"--text", "HEAD:data.bin"}},
        {"range-diff (internal log -p runs textconv)", "range-diff", {"HEAD~1..HEAD", "HEAD~1..HEAD"}},
    };
    for (const auto& h : hatches) {
        auto r = git(h.sub, h.args);
        CHECK(!r.success && r.denied, std::string(h.what) + " must be gated");
        CHECK(r.output.find("outside-secret") == std::string::npos
                  && r.error.find("outside-secret") == std::string::npos,
              std::string(h.what) + " must not leak the outside file");
    }
    CHECK(!ran(), "no driver may run for a gated invocation");

    // Hardened read-only forms: bypass, real output, no driver run.
    auto bl = git("blame", {"data.bin"});
    CHECK(bl.success && bl.output.find("two") != std::string::npos,
          "blame bypasses and annotates: " + bl.error);
    CHECK(!ran(), "blame must not run the repo's textconv driver");
    auto sl = git("stash", {"list", "-p"});
    CHECK(sl.success && sl.output.find("+three") != std::string::npos,
          "stash list -p bypasses and shows the stash: " + sl.error);
    CHECK(!ran(), "stash list -p must not run the repo's textconv driver");
    auto lg = git("log", {"-n", "1", "signed"});
    CHECK(lg.success && lg.output.find("signed") != std::string::npos,
          "log of a signed commit bypasses: " + lg.error);
    auto fmt = git("log", {"-n", "1", "--format=%G?", "signed"});
    CHECK(fmt.success, "log --format=%G? bypasses: " + fmt.error);
    auto sig = git("log", {"-n", "1", "--show-signature", "signed"});
    CHECK(sig.success, "log --show-signature bypasses: " + sig.error);
    CHECK(!ran(), "log must not run the repo's gpg.program");
    auto lp = git("log", {"-p", "-n", "1"});
    CHECK(lp.success && lp.output.find("+two") != std::string::npos,
          "log -p bypasses with the real patch: " + lp.error);
    CHECK(!ran(), "log -p must not run the repo's textconv driver");

    // Review subcommands bypass the gate.
    auto mb = git("merge-base", {"HEAD", "main"});
    CHECK(mb.success && mb.output.size() >= 40, "merge-base bypasses: " + mb.error);
    auto rl = git("rev-list", {"--count", "HEAD"});
    CHECK(rl.success && rl.output.find('2') != std::string::npos,
          "rev-list --count bypasses: " + rl.error);
    auto lt = git("ls-tree", {"HEAD"});
    CHECK(lt.success && lt.output.find("data.bin") != std::string::npos,
          "ls-tree bypasses: " + lt.error);
    auto cf = git("cat-file", {"-p", "HEAD~1:data.bin"});
    CHECK(cf.success && cf.output == "one\n", "cat-file -p bypasses: " + cf.error);
    auto gr = git("grep", {"-n", "two"});
    CHECK(gr.success && gr.output.find("data.bin:2:two") != std::string::npos,
          "git grep bypasses: " + gr.error);
    auto fr = git("for-each-ref", {"--format=%(refname)"});
    CHECK(fr.success && fr.output.find("refs/heads/signed") != std::string::npos,
          "for-each-ref bypasses: " + fr.error);
    auto in = git("diff", {"HEAD~1", "--", "data.bin"});
    CHECK(in.success && in.output.find("+two") != std::string::npos,
          "in-project diff still bypasses: " + in.error);
    CHECK(!ran(), "no driver may run on any read-only path");

    system(("rm -rf " + repo).c_str());
    std::remove(secret.c_str());
    std::remove(script.c_str());
    std::remove(marker.c_str());
    std::cout << "[OK] read-only git closes ext-diff/textconv/no-index/contents/pager/gpg hatches\n";
    return true;
}

// GIT_OPTIONAL_LOCKS=0: read-only `git status` must not rewrite the index.
// A content-identical rewrite makes the index's stat info stale, which a
// plain `git status` refreshes by writing .git/index.
static bool git_readonly_status_leaves_index_alone() {
    const std::string repo = setup_git_repo_fixture();
    const std::string index = repo + "/.git/index";
    sleep(1);  // index entry mtime strictly older than the rewrite below
    write_file(repo + "/README.md", "gate fixture\n");
    struct stat before{}, after{};
    ::stat(index.c_str(), &before);
    sleep(1);  // a write would land on a later mtime second

    haicode::ToolRegistry reg;
    haicode::register_builtin_tools(reg);
    auto gate = make_callback_deny_gate();
    haicode::ToolContext ctx;
    ctx.working_dir = repo;
    auto r = reg.execute("git", {{"subcommand", "status"}, {"args", {"--short"}}}, ctx, gate);
    CHECK(r.success, "read-only status bypasses: " + r.error);
    ::stat(index.c_str(), &after);
    CHECK(after.st_mtime == before.st_mtime && after.st_size == before.st_size,
          "read-only git status must not rewrite .git/index");

    system(("rm -rf " + repo).c_str());
    std::cout << "[OK] read-only git status leaves the index untouched\n";
    return true;
}

// ============================================================
// Symlink-aware containment
// ============================================================

// First existing file among candidates, or "" if none (skip the test).
// must be gated (review #4 repro). An in-project symlink to an in-project
// file still bypasses (the trusted-tree contract is about the resolved
// target, not the link's location).
static bool registry_symlink_escape_denied() {
    const std::string wd = "/tmp/tfc_sym_wd";
    const std::string outside = "/tmp/tfc_sym_secret.txt";
    const std::string inside = wd + "/inside.txt";
    system(("rm -rf " + wd).c_str());
    ::mkdir(wd.c_str(), 0755);
    write_file(outside, "secret\n");
    write_file(inside, "public\n");

    // in-project symlink → outside file; in-project symlink → in-project file
    ::symlink(outside.c_str(), (wd + "/innocent.txt").c_str());
    ::symlink(inside.c_str(), (wd + "/alias.txt").c_str());

    haicode::ToolRegistry reg;
    haicode::register_builtin_tools(reg);
    auto gate = make_deny_all_gate();

    haicode::ToolContext ctx;
    ctx.working_dir = wd;

    auto esc = reg.execute("read", {{"path", wd + "/innocent.txt"}}, ctx, gate);
    CHECK(!esc.success, "read through symlink to outside file must be denied");
    CHECK(esc.denied,   "denied flag must be set for symlink escape read");

    // The in-project alias read is asserted against a rules-free gate: an
    // explicit read Deny (as in make_deny_all_gate) now overrides the
    // working-dir exemption by design.
    auto ok_gate = make_callback_deny_gate();
    auto okr = reg.execute("read", {{"path", wd + "/alias.txt"}}, ctx, ok_gate);
    CHECK(okr.success, "read through in-project symlink to in-project file bypasses");
    CHECK(!okr.denied, "in-project symlink read must not set denied flag");
    CHECK(okr.output.find("public") != std::string::npos,
          "in-project symlink read should return the file contents");

    system(("rm -rf " + wd).c_str());
    std::remove(outside.c_str());
    std::cout << "[OK] symlink escape denied, in-project symlink still bypasses\n";
    return true;
}

// Symlinked directory inside the tree pointing outside: grep (path under the
// symlinked dir), absolute glob, and relative glob must all be gated; a
// read-everywhere session rule still allows them (positive control).
static bool registry_symlinked_dir_gates_glob_grep() {
    const std::string wd = "/tmp/tfc_symdir_wd";
    const std::string outside_dir = "/tmp/tfc_symdir_out";
    system(("rm -rf " + wd).c_str());
    system(("rm -rf " + outside_dir).c_str());
    ::mkdir(wd.c_str(), 0755);
    ::mkdir(outside_dir.c_str(), 0755);
    write_file(outside_dir + "/x.txt", "needle\n");
    ::symlink(outside_dir.c_str(), (wd + "/sub").c_str());

    haicode::ToolRegistry reg;
    haicode::register_builtin_tools(reg);

    haicode::ToolContext ctx;
    ctx.working_dir = wd;

    {
        auto gate = make_deny_all_gate();

        auto g = reg.execute("grep", {{"pattern", "needle"},
                                      {"path", wd + "/sub/x.txt"}}, ctx, gate);
        CHECK(!g.success, "grep through symlinked dir to outside must be denied");
        CHECK(g.denied,   "denied flag must be set for symlinked-dir grep");

        auto ab = reg.execute("glob", {{"pattern", wd + "/sub/*.txt"}}, ctx, gate);
        CHECK(!ab.success, "absolute glob through symlinked dir must be denied");
        CHECK(ab.denied,   "denied flag must be set for symlinked-dir absolute glob");

        auto rel = reg.execute("glob", {{"pattern", "sub/*.txt"}}, ctx, gate);
        CHECK(!rel.success, "relative glob through symlinked dir must be denied");
        CHECK(rel.denied,   "denied flag must be set for symlinked-dir relative glob");
    }

    {
        // Positive control: read-everywhere rule keeps them working.
        haicode::PermissionGate gate;
        gate.set_session_rules({{"read", "*", haicode::PermissionEffect::Allow}});
        gate.set_ask_callback([](const std::string&, const std::string&,
                                  const std::string&, const nlohmann::json&) {
            return haicode::PermissionEffect::Deny;
        });

        auto g = reg.execute("grep", {{"pattern", "needle"},
                                      {"path", wd + "/sub/x.txt"}}, ctx, gate);
        CHECK(g.success, "read-everywhere rule should allow symlinked-dir grep");

        auto rel = reg.execute("glob", {{"pattern", "sub/*.txt"}}, ctx, gate);
        CHECK(rel.success, "read-everywhere rule should allow symlinked-dir glob");
    }

    system(("rm -rf " + wd).c_str());
    system(("rm -rf " + outside_dir).c_str());
    std::cout << "[OK] symlinked dir gates grep/glob (absolute + relative)\n";
    return true;
}

// Broken symlink: nothing to leak — the read executes (not denied) and fails
// with a cannot-open error, keeping the not-gated vs failed distinction.
// Rules-free callback-deny gate: an explicit read Deny would now (by design)
// override the working-dir exemption.
static bool registry_broken_symlink_not_denied() {
    const std::string wd = "/tmp/tfc_broken_wd";
    system(("rm -rf " + wd).c_str());
    ::mkdir(wd.c_str(), 0755);
    ::symlink("/tmp/tfc_broken_missing_target", (wd + "/dangling").c_str());

    haicode::ToolRegistry reg;
    haicode::register_builtin_tools(reg);
    auto gate = make_callback_deny_gate();

    haicode::ToolContext ctx;
    ctx.working_dir = wd;

    auto r = reg.execute("read", {{"path", wd + "/dangling"}}, ctx, gate);
    CHECK(!r.success, "broken symlink read must fail");
    CHECK(!r.denied,  "broken symlink read executes (nothing to leak), not denied");
    CHECK(r.error.find("Cannot") != std::string::npos
            || r.error.find("open") != std::string::npos
            || r.error.find("symlink") != std::string::npos,
          "broken symlink error should mention the open failure: " + r.error);

    system(("rm -rf " + wd).c_str());
    std::cout << "[OK] broken symlink executes and fails without denied flag\n";
    return true;
}

// A symlink in the tree pointing INTO the always-readable system roots stays
// allowed (skip when the system files are absent).
static bool registry_symlink_into_system_roots_allowed() {
    std::string header = first_existing({
        "/boot/system/develop/headers/os/App.h",
        "/boot/system/develop/headers/curl/curl.h",
        "/boot/system/documentation/BeBook/BWindow.html",
    });
    if (header.empty()) {
        std::cout << "[SKIP] symlink into system roots (no haiku_devel)\n";
        return true;
    }

    const std::string wd = "/tmp/tfc_syslink_wd";
    system(("rm -rf " + wd).c_str());
    ::mkdir(wd.c_str(), 0755);
    ::symlink(header.c_str(), (wd + "/api_ref").c_str());

    haicode::ToolRegistry reg;
    haicode::register_builtin_tools(reg);
    auto gate = make_deny_all_gate();

    haicode::ToolContext ctx;
    ctx.working_dir = wd;

    auto r = reg.execute("read", {{"path", wd + "/api_ref"},
                                  {"limit", 3}}, ctx, gate);
    CHECK(r.success, "read through symlink into system roots should bypass");
    CHECK(!r.denied,  "symlink into system roots must not set denied flag");

    system(("rm -rf " + wd).c_str());
    std::cout << "[OK] symlink into system roots stays allowed\n";
    return true;
}

// ============================================================
// Per-session scoping
// ============================================================

static bool perm_session_rules_scoped() {
    haicode::PermissionGate gate;
    gate.set_session_rules("A", {{"bash", "*", haicode::PermissionEffect::Allow}});
    CHECK(gate.check("A", "bash", "/any", nlohmann::json::object())
              == haicode::PermissionEffect::Allow,
          "session A rules should apply to A");
    CHECK(gate.check("B", "bash", "/any", nlohmann::json::object())
              == haicode::PermissionEffect::Ask,
          "session A rules must not leak into B");
    std::cout << "[OK] permission session rules scoped per session\n";
    return true;
}

static bool perm_add_allow_scoped() {
    haicode::PermissionGate gate;
    gate.add_allow("A", "write", "/tmp/*");
    CHECK(gate.check("A", "write", "/tmp/foo", nlohmann::json::object())
              == haicode::PermissionEffect::Allow,
          "add_allow should grant the granting session");
    CHECK(gate.check("B", "write", "/tmp/foo", nlohmann::json::object())
              == haicode::PermissionEffect::Ask,
          "add_allow must not grant other sessions");
    std::cout << "[OK] permission add_allow scoped per session\n";
    return true;
}

static bool perm_session_rules_replaced_independently() {
    haicode::PermissionGate gate;
    gate.set_session_rules("A", {{"bash", "*", haicode::PermissionEffect::Allow}});
    gate.set_session_rules("B", {{"read", "*", haicode::PermissionEffect::Allow}});
    gate.set_session_rules("B", {});  // B's toggles changed — replacement
    CHECK(gate.check("A", "bash", "/any", nlohmann::json::object())
              == haicode::PermissionEffect::Allow,
          "replacing B's rules must leave A intact");
    CHECK(gate.check("B", "read", "/any", nlohmann::json::object())
              == haicode::PermissionEffect::Ask,
          "B's replaced rules should be gone");
    // add_allow grants survive a set_session_rules replacement (two layers)
    gate.add_allow("A", "write", "/tmp/*");
    gate.set_session_rules("A", {});
    CHECK(gate.check("A", "write", "/tmp/foo", nlohmann::json::object())
              == haicode::PermissionEffect::Allow,
          "Allow-Always grant must survive rule replacement");
    std::cout << "[OK] permission session rules replaced independently\n";
    return true;
}

static bool perm_check_thread_safety_smoke() {
    haicode::PermissionGate gate;
    gate.set_ask_callback([](const std::string&, const std::string&,
                              const std::string&, const nlohmann::json&) {
        return haicode::PermissionEffect::Ask;
    });
    bool stop = false;
    auto ok_all = true;
    std::thread writer([&]() {
        for (int i = 0; i < 20000 && !stop; ++i) {
            gate.set_session_rules("X",
                {{"bash", "*", haicode::PermissionEffect::Allow}});
            gate.set_session_rules("X", {});
        }
    });
    for (int i = 0; i < 20000; ++i) {
        auto r = gate.check("X", "bash", "/any", nlohmann::json::object());
        if (r != haicode::PermissionEffect::Allow
                && r != haicode::PermissionEffect::Ask)
            ok_all = false;
    }
    stop = true;
    writer.join();
    CHECK(ok_all, "concurrent check must only observe Allow/Ask, never crash");
    std::cout << "[OK] permission gate concurrent set/check smoke\n";
    return true;
}

// ============================================================
// Exact temporary grants + shared evaluation
// ============================================================

static bool perm_exact_grant_literal_wildcard() {
    haicode::PermissionGate gate;
    const nlohmann::json no_input = nlohmann::json::object();
    // Resource that itself contains fnmatch metacharacters: a glob grant
    // would over-authorize, an exact grant must not.
    gate.add_exact_allow("s1", "bash", "/tmp/naive*rm");
    CHECK(gate.check("s1", "bash", "/tmp/naive*rm", no_input)
              == haicode::PermissionEffect::Allow,
          "exact grant must match the literal resource");
    CHECK(gate.check("s1", "bash", "/tmp/naive-rm", no_input)
              == haicode::PermissionEffect::Ask,
          "exact grant must not glob-expand");
    CHECK(gate.check("s1", "bash", "/tmp/naiveXrm", no_input)
              == haicode::PermissionEffect::Ask,
          "exact grant must not match wildcard-shaped siblings");
    CHECK(gate.check("s2", "bash", "/tmp/naive*rm", no_input)
              == haicode::PermissionEffect::Ask,
          "exact grant must stay scoped to its session");

    // Dedup: adding the identical grant twice keeps one entry.
    gate.add_exact_allow("s1", "bash", "/tmp/naive*rm");
    auto snap = gate.snapshot("s1");
    CHECK(snap.temporary_exact.size() == 1, "identical exact grants deduplicate");

    // Revocation removes exactly the named pair.
    CHECK(gate.revoke_exact_allow("s1", "bash", "/tmp/naive*rm"),
          "revoking an existing exact grant reports success");
    CHECK(gate.check("s1", "bash", "/tmp/naive*rm", no_input)
              == haicode::PermissionEffect::Ask,
          "revoked exact grant no longer authorizes");
    CHECK(!gate.revoke_exact_allow("s1", "bash", "/tmp/naive*rm"),
          "revoking a missing grant reports failure");

    gate.add_exact_allow("s1", "bash", "/tmp/a");
    gate.add_allow("s1", "bash", "/tmp/b*");
    gate.revoke_temporary_allows("s1");
    CHECK(gate.check("s1", "bash", "/tmp/a", no_input)
              == haicode::PermissionEffect::Ask
       && gate.check("s1", "bash", "/tmp/bx", no_input)
              == haicode::PermissionEffect::Ask,
          "revoke_temporary_allows clears exact and pattern grants");
    std::cout << "[OK] exact temporary grants literal matching, dedup, revoke\n";
    return true;
}

static bool perm_evaluate_reports_source() {
    auto gate = make_gate({{"read", "/safe/*", haicode::PermissionEffect::Allow}});
    gate.set_session_rules("s1", {{"write", "*", haicode::PermissionEffect::Deny}});

    auto d = gate.evaluate("s1", "read", "/safe/file");
    CHECK(d.effect == haicode::PermissionEffect::Allow && d.source == "configuration"
          && d.rule_index == 0, "configured rule decision reports source+index");

    d = gate.evaluate("s1", "write", "/x");
    CHECK(d.effect == haicode::PermissionEffect::Deny && d.source == "session",
          "session toggle decision reports session source");

    d = gate.evaluate("s1", "bash", "/x");
    CHECK(d.effect == haicode::PermissionEffect::Ask && d.source == "prompt"
          && !d.blocked, "unmatched request reports prompt source, not blocked");

    gate.add_allow("s1", "bash", "/cmd");
    d = gate.evaluate("s1", "bash", "/cmd");
    CHECK(d.effect == haicode::PermissionEffect::Allow
          && d.source == "temporary_pattern",
          "legacy allow-always grant reports temporary_pattern source");

    // Session layers override configured denies (existing precedence kept).
    gate.set_session_rules("s1", {{"bash", "*", haicode::PermissionEffect::Allow}});
    gate.set_rules({{"bash", "*", haicode::PermissionEffect::Deny}});
    d = gate.evaluate("s1", "bash", "/x");
    CHECK(d.effect == haicode::PermissionEffect::Allow,
          "session layer still overrides configured deny");
    std::cout << "[OK] evaluate reports effect, source, and rule identity\n";
    return true;
}

static bool registry_inspect_matches_execution() {
    haicode::ToolRegistry reg;
    haicode::register_builtin_tools(reg);
    haicode::PermissionGate gate;
    gate.set_rules({{"write", "*", haicode::PermissionEffect::Deny},
                    {"write", "/tmp/tfc_inspect_ok.txt",
                     haicode::PermissionEffect::Allow}});
    gate.set_ask_callback([](const std::string&, const std::string&,
                              const std::string&, const nlohmann::json&) {
        return haicode::PermissionEffect::Deny;
    });

    haicode::ToolContext ctx;
    ctx.session_id = "s1";
    ctx.working_dir = "/tmp";

    const std::string allowed_path = "/tmp/tfc_inspect_ok.txt";
    const std::string denied_path  = "/tmp/tfc_inspect_no.txt";
    nlohmann::json in = {{"path", ""}, {"content", "x"}};

    in["path"] = allowed_path;
    auto d = reg.evaluate("write", in, ctx, gate);
    CHECK(d.effect == haicode::PermissionEffect::Allow && !d.blocked,
          "inspector: allowed write");
    std::remove(allowed_path.c_str());

    in["path"] = denied_path;
    d = reg.evaluate("write", in, ctx, gate);
    CHECK(d.effect == haicode::PermissionEffect::Deny && !d.blocked,
          "inspector: denied write");

    // Execution must agree with inspection...
    auto r = reg.execute("write", in, ctx, gate);
    CHECK(r.denied && !r.success, "execution agrees: denied");
    struct stat st;
    CHECK(::stat(denied_path.c_str(), &st) != 0,
          "inspector must not execute the tool (no file created)");

    // ...and for the allowed case too.
    in["path"] = allowed_path;
    r = reg.execute("write", in, ctx, gate);
    CHECK(r.success && !r.denied, "execution agrees: allowed");
    std::remove(allowed_path.c_str());

    // Builtin exemption + mode block agreement.
    d = reg.evaluate("read", {{"path", "/tmp"}}, ctx, gate);
    CHECK(d.effect == haicode::PermissionEffect::Allow && d.source == "builtin",
          "inspector reports builtin read exemption");
    ctx.mode = haicode::SessionMode::Chat;
    d = reg.evaluate("read", {{"path", "/tmp"}}, ctx, gate);
    CHECK(d.blocked && d.source == "mode",
          "inspector reports mode block with blocked flag");
    std::cout << "[OK] ToolRegistry::evaluate agrees with execute, no side effects\n";
    return true;
}

// ============================================================
// Source-aware permission policy documents
// ============================================================

static bool policy_load_missing_and_present() {
    const std::string missing = "/tmp/tfc_policy_missing.json";
    std::remove(missing.c_str());
    auto doc = haicode::load_permission_document(missing);
    CHECK(!doc.exists && doc.rules.empty(), "missing policy file: exists=false, no rules");
    CHECK(doc.path == missing, "document carries its path");

    const std::string p = "/tmp/tfc_policy_present.json";
    write_file(p, R"({
        "model": "claude-opus-4",
        "permissions": [
            {"action": "bash", "resource": "/tmp/*", "effect": "allow"},
            {"action": "write", "resource": "*"}
        ]
    })");
    doc = haicode::load_permission_document(p);
    CHECK(doc.exists, "present policy file: exists=true");
    CHECK(doc.rules.size() == 2, "policy rules parsed");
    CHECK(doc.rules[0].action == "bash"
       && doc.rules[0].effect == haicode::PermissionEffect::Allow,
          "policy rule content parsed");
    CHECK(doc.rules[1].effect == haicode::PermissionEffect::Ask,
          "missing effect defaults to ask");
    CHECK(!doc.fingerprint.empty(), "fingerprint produced");
    std::remove(p.c_str());
    std::cout << "[OK] load_permission_document missing + present files\n";
    return true;
}

static bool policy_save_preserves_unrelated_keys() {
    const std::string p = "/tmp/tfc_policy_save.json";
    write_file(p, R"({
        "model": "claude-opus-4",
        "unknown_future_key": {"nested": [1, 2, 3]},
        "permissions": [{"action": "bash", "resource": "*", "effect": "deny"}]
    })");
    auto doc = haicode::load_permission_document(p);

    std::vector<haicode::PermissionRule> next = {
        {"write", "/boot/home/*", haicode::PermissionEffect::Allow},
        {"read", "*", haicode::PermissionEffect::Ask},
    };
    std::string err;
    CHECK(haicode::save_permission_document(p, next, doc.fingerprint, err),
          "policy save succeeds: " + err);

    // Only permissions replaced; unrelated keys intact.
    std::ifstream f(p);
    std::stringstream ss; ss << f.rdbuf();
    auto j = nlohmann::json::parse(ss.str(), nullptr, false);
    CHECK(!j.is_discarded() && j.contains("model")
       && j["model"] == "claude-opus-4", "unrelated scalar key preserved");
    CHECK(j.contains("unknown_future_key"), "unknown key preserved");
    CHECK(j.contains("permissions") && j["permissions"].size() == 2,
          "permissions array replaced");
    CHECK(j["permissions"][0]["resource"] == "/boot/home/*", "new rule[0] written");

    auto reloaded = haicode::load_permission_document(p);
    CHECK(reloaded.rules.size() == 2 && reloaded.rules[0].action == "write",
          "saved policy reloads identically");
    std::remove(p.c_str());
    std::cout << "[OK] save_permission_document replaces only permissions\n";
    return true;
}

static bool policy_save_empty_removes_key_and_creates_file() {
    // Existing file with rules: empty list removes the key entirely.
    const std::string p = "/tmp/tfc_policy_empty.json";
    write_file(p, R"({"permissions": [{"action": "bash", "resource": "*", "effect": "allow"}],
                      "provider": "anthropic"})");
    auto doc = haicode::load_permission_document(p);
    std::string err;
    CHECK(haicode::save_permission_document(p, {}, doc.fingerprint, err),
          "clearing rules succeeds: " + err);
    std::ifstream f(p);
    std::stringstream ss; ss << f.rdbuf();
    auto j = nlohmann::json::parse(ss.str(), nullptr, false);
    CHECK(!j.contains("permissions"), "empty rule list removes permissions key");
    CHECK(j.contains("provider"), "provider key survives clearing");

    // New file (would-be-created source): starts from empty fingerprint.
    std::remove(p.c_str());
    const std::string fresh_dir = "/tmp/tfc_policy_newdir";
    const std::string fresh_path = fresh_dir + "/config.json";
    auto fresh_doc = haicode::load_permission_document(fresh_path);
    CHECK(!fresh_doc.exists && fresh_doc.fingerprint == "[]",
          "fresh source fingerprint is the empty list");
    CHECK(haicode::save_permission_document(
              fresh_path,
              {{"bash", "*", haicode::PermissionEffect::Deny}},
              fresh_doc.fingerprint, err),
          "save creates the missing file: " + err);
    auto created = haicode::load_permission_document(fresh_path);
    CHECK(created.exists && created.rules.size() == 1
       && created.rules[0].effect == haicode::PermissionEffect::Deny,
          "created file parses back with the saved rule");
    std::remove(fresh_path.c_str());
    std::remove(fresh_dir.c_str());
    std::remove("/tmp/tfc_policy_newdir");
    std::cout << "[OK] policy save removes empty key, creates missing file\n";
    return true;
}

static bool policy_save_conflict_and_validation() {
    const std::string p = "/tmp/tfc_policy_conflict.json";
    write_file(p, R"({"permissions": [{"action": "bash", "resource": "*", "effect": "deny"}]})");
    auto doc = haicode::load_permission_document(p);

    // Concurrent edit after load: stale fingerprint must fail without writing.
    write_file(p, R"({"permissions": [{"action": "bash", "resource": "*", "effect": "ask"}]})");
    std::string err;
    CHECK(!haicode::save_permission_document(
              p, {{"write", "*", haicode::PermissionEffect::Allow}},
              doc.fingerprint, err),
          "conflicting edit rejected");
    CHECK(err.find("changed since") != std::string::npos,
          "conflict error explains the cause");

    // Reloaded fingerprint matches the new content → save proceeds.
    auto reloaded = haicode::load_permission_document(p);
    CHECK(haicode::save_permission_document(
              p, {{"write", "*", haicode::PermissionEffect::Allow}},
              reloaded.fingerprint, err),
          "fresh fingerprint saves: " + err);

    // Cosmetic reformatting of the same rules is NOT a conflict: the file now
    // holds write/allow, so compare against the fingerprint of that content.
    auto saved = haicode::load_permission_document(p);
    write_file(p, "{\"permissions\":[{\"resource\":\"*\",\"action\":\"write\","
                  "\"effect\":\"allow\"}]}");
    CHECK(haicode::save_permission_document(
              p, {{"read", "/tmp", haicode::PermissionEffect::Deny}},
              saved.fingerprint, err),
          "cosmetic reformat is not a conflict: " + err);

    // Malformed JSON document refuses to save rather than clobbering.
    write_file(p, "{ this is not json");
    CHECK(!haicode::save_permission_document(
              p, {{"read", "*", haicode::PermissionEffect::Deny}},
              reloaded.fingerprint, err),
          "malformed document rejected");
    CHECK(err.find("valid JSON") != std::string::npos,
          "malformed error explains the cause");
    std::remove(p.c_str());
    std::cout << "[OK] policy save conflict detection + validation\n";
    return true;
}

// ============================================================
// Project instructions files (agents.md / claude.md, case-insensitive)
// ============================================================

// Fresh empty project dir; removes any leftover from an earlier run.
static std::string fresh_project_dir(const std::string& name) {
    const std::string dir = "/tmp/" + name;
    (void)system(("rm -rf " + dir).c_str());
    TEST_REQUIRE(mkdir(dir.c_str(), 0755) == 0, "mkdir " + dir);
    return dir;
}

static bool instr_case_insensitive_agents_md() {
    const std::string dir = fresh_project_dir("tfc_instr_agents_upper");
    write_file(dir + "/AGENTS.md", "upper case rules");

    haicode::ConfigLayer global;
    auto cfg = haicode::load_with_layers(global, dir);
    CHECK(cfg.agents_md == "upper case rules",
          "AGENTS.md (uppercase) is discovered");

    CHECK(haicode::find_project_instructions_file(dir, "agents.md")
              == dir + "/AGENTS.md",
          "helper resolves the existing AGENTS.md spelling");
    (void)system(("rm -rf " + dir).c_str());
    std::cout << "[OK] AGENTS.md (uppercase) discovered\n";
    return true;
}

static bool instr_claude_md_fallback_case_insensitive() {
    const std::string dir = fresh_project_dir("tfc_instr_claude_upper");
    write_file(dir + "/CLAUDE.md", "claude fallback rules");

    haicode::ConfigLayer global;
    auto cfg = haicode::load_with_layers(global, dir);
    CHECK(cfg.agents_md == "claude fallback rules",
          "CLAUDE.md (uppercase) loaded as fallback");

    CHECK(haicode::find_project_instructions_file(dir, "agents.md").empty(),
          "no agents.md variant present");
    CHECK(haicode::find_project_instructions_file(dir, "claude.md")
              == dir + "/CLAUDE.md",
          "helper resolves the existing CLAUDE.md spelling");
    (void)system(("rm -rf " + dir).c_str());
    std::cout << "[OK] CLAUDE.md (uppercase) fallback discovered\n";
    return true;
}

static bool instr_agents_wins_over_claude() {
    const std::string dir = fresh_project_dir("tfc_instr_both");
    write_file(dir + "/AGENTS.md", "agents rules");
    write_file(dir + "/CLAUDE.md", "claude rules");

    haicode::ConfigLayer global;
    auto cfg = haicode::load_with_layers(global, dir);
    CHECK(cfg.agents_md == "agents rules", "agents.md wins over claude.md");
    (void)system(("rm -rf " + dir).c_str());
    std::cout << "[OK] agents.md wins over claude.md\n";
    return true;
}

static bool instr_exact_case_preferred() {
    const std::string dir = fresh_project_dir("tfc_instr_both_cases");
    write_file(dir + "/agents.md", "lower case rules");
    write_file(dir + "/AGENTS.md", "upper case rules");

    haicode::ConfigLayer global;
    auto cfg = haicode::load_with_layers(global, dir);
    CHECK(cfg.agents_md == "lower case rules",
          "exact-case agents.md preferred over AGENTS.md");
    CHECK(haicode::find_project_instructions_file(dir, "agents.md")
              == dir + "/agents.md",
          "helper prefers the exact spelling");
    (void)system(("rm -rf " + dir).c_str());
    std::cout << "[OK] exact-case agents.md preferred\n";
    return true;
}

static bool instr_empty_file_treated_absent() {
    const std::string dir = fresh_project_dir("tfc_instr_empty");
    write_file(dir + "/AGENTS.md", "");

    haicode::ConfigLayer global;
    auto cfg = haicode::load_with_layers(global, dir);
    CHECK(cfg.agents_md.empty(), "empty instruction file treated as absent");
    (void)system(("rm -rf " + dir).c_str());
    std::cout << "[OK] empty instruction file treated as absent\n";
    return true;
}

// ============================================================

static bool perm_project_lookup_outside_gate_lock() {
    using namespace haicode;
    PermissionGate gate;
    gate.set_rules({{"write", "*", PermissionEffect::Ask}});
    int lookups = 0;
    gate.set_project_rules_lookup([&](const std::string& sid) {
        ++lookups;
        auto global = gate.snapshot("");
        if (sid == "project" && global.configured.size() == 1)
            return std::vector<PermissionRule>{{"write", "*", PermissionEffect::Deny}};
        return std::vector<PermissionRule>{};
    });
    CHECK(gate.snapshot("").configured.size() == 1 && lookups == 0,
        "empty scope is global only and never calls the resolver");
    auto rules = gate.snapshot("project").configured;
    CHECK(rules.size() == 2 && lookups == 1, "resolver can inspect global rules");
    CHECK(rules.front().effect == PermissionEffect::Ask
        && rules.back().effect == PermissionEffect::Deny, "project rules trail global rules");
    CHECK(gate.snapshot("other").configured.size() == 1, "project rules are scoped");
    return true;
}

int main() {
    std::cout << "=== Config + PermissionGate Tests ===\n\n";

    bool ok = perm_project_lookup_outside_gate_lock();

    std::cout << "-- load_file --\n";
    ok &= cfg_basic_fields();
    ok &= cfg_permissions();
    ok &= cfg_permission_default_resource();
    ok &= cfg_build_command();
    ok &= cfg_web_search();
    ok &= cfg_instructions();
    ok &= cfg_providers();
    ok &= cfg_missing_file();
    ok &= cfg_invalid_json();
    ok &= cfg_model_contexts();

    std::cout << "\n-- merge --\n";
    ok &= merge_scalar_overlay();
    ok &= merge_empty_overlay_does_not_clear();
    ok &= merge_permissions_appended();
    ok &= merge_instructions_appended();
    ok &= merge_build_command_overlay();
    ok &= merge_build_command_base_preserved();
    ok &= merge_providers_merged();
    ok &= merge_providers_per_subkey();
    ok &= merge_web_search_overlay();
    ok &= merge_web_search_default_overlay_preserves_base();
    ok &= merge_absent_project_keys_preserve_global();
    ok &= merge_explicit_default_value_still_overrides();

    std::cout << "\n-- project instructions (case-insensitive lookup) --\n";
    ok &= instr_case_insensitive_agents_md();
    ok &= instr_claude_md_fallback_case_insensitive();
    ok &= instr_agents_wins_over_claude();
    ok &= instr_exact_case_preferred();
    ok &= instr_empty_file_treated_absent();

    std::cout << "\n-- PermissionGate --\n";
    ok &= perm_allow_rule();
    ok &= perm_deny_rule();
    ok &= perm_no_match_returns_ask();
    ok &= perm_wildcard_action();
    ok &= perm_fnmatch_resource();
    ok &= perm_last_rule_wins();
    ok &= perm_session_rules_override_config();
    ok &= perm_add_allow();
    ok &= perm_ask_callback_invoked();
    ok &= perm_ask_callback_not_invoked_when_rule_matches();

    std::cout << "\n-- PermissionGate session scoping --\n";
    ok &= perm_session_rules_scoped();
    ok &= perm_add_allow_scoped();
    ok &= perm_session_rules_replaced_independently();
    ok &= perm_check_thread_safety_smoke();

    std::cout << "\n-- PermissionGate exact grants + evaluation --\n";
    ok &= perm_exact_grant_literal_wildcard();
    ok &= perm_evaluate_reports_source();
    ok &= registry_inspect_matches_execution();

    std::cout << "\n-- Source-aware policy documents --\n";
    ok &= policy_load_missing_and_present();
    ok &= policy_save_preserves_unrelated_keys();
    ok &= policy_save_empty_removes_key_and_creates_file();
    ok &= policy_save_conflict_and_validation();

    std::cout << "\n-- ToolRegistry + gate integration --\n";
    ok &= registry_read_inside_workdir_bypasses_gate();
    ok &= registry_read_system_headers_bypasses_gate();
    ok &= registry_saved_tool_output_exemption();
    ok &= registry_glob_system_headers_bypasses_gate();
    ok &= registry_read_outside_still_denied();
    ok &= registry_read_everywhere_allows_glob_and_grep_outside_workdir();
    ok &= registry_write_denied_sets_flag();
    ok &= registry_unknown_tool();

    std::cout << "\n-- explicit rules override exemptions (Task 18) --\n";
    ok &= registry_exemptions_report_builtin_without_rules();
    ok &= registry_explicit_rules_override_exemptions();
    ok &= registry_session_allow_beats_configured_deny_for_exempt();

    std::cout << "\n-- git invocation classifier --\n";
    ok &= git_classifier_unit();
    ok &= registry_git_mutating_invocations_denied();

    std::cout << "\n-- bash segmentation + git hardening (Task 20) --\n";
    ok &= bash_segmentation_unit();
    ok &= bash_segmentation_gate_integration();
    ok &= bash_segmentation_execute_denied();
    ok &= git_readonly_ignores_repo_diff_drivers();
    ok &= git_readonly_closes_escape_hatches();
    ok &= git_readonly_status_leaves_index_alone();

    std::cout << "\n-- symlink containment --\n";
    ok &= registry_symlink_escape_denied();
    ok &= registry_symlinked_dir_gates_glob_grep();
    ok &= registry_broken_symlink_not_denied();
    ok &= registry_symlink_into_system_roots_allowed();

    if (ok) {
        std::cout << "\nAll config + permission tests passed!\n";
        return 0;
    } else {
        std::cerr << "\nSome tests FAILED.\n";
        return 1;
    }
}
