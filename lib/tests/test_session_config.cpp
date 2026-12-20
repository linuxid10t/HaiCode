// Per-session project configuration: each session resolves the project
// layer from ITS OWN directory, frozen for the duration of a turn, so a
// session in one project never sees another's build command, agents.md or
// permission rules — and a directory switch (or any config refresh) is a
// cache invalidation rather than an engine restart that stops every session.
#include <haicode/engine.h>
#include <haicode/haicode.h>
#include "test_check.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <thread>
#include <unistd.h>

using namespace haicode;
using json = nlohmann::json;

static void wait_idle(SessionEngine& engine, const std::string& sid) {
    for (int i = 0; i < 500 && engine.is_running(sid); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    TEST_REQUIRE(!engine.is_running(sid), "bounded worker completion");
}

// A scratch project directory with its own .haicode/config.json and
// agents.md, so two directories carry visibly different build commands,
// instructions and permission rules.
struct ProjectDir {
    std::string path;
    explicit ProjectDir(const std::string& tag) {
        std::string tmpl = "/tmp/haicode_sesscfg_XXXXXX";
        std::vector<char> buf(tmpl.begin(), tmpl.end());
        buf.push_back('\0');
        char* made = mkdtemp(buf.data());
        TEST_REQUIRE(made != nullptr, "mkdtemp project dir");
        path = made;
        mkdir((path + "/.haicode").c_str(), 0755);
        write("agents.md", "# " + tag + " agents\nUse the " + tag + " conventions.\n");
    }
    ~ProjectDir() {
        std::string cmd = "rm -rf '" + path + "'";
        (void)system(cmd.c_str());
    }
    void write(const std::string& rel, const std::string& content) const {
        std::ofstream f(path + "/" + rel, std::ios::trunc);
        f << content;
    }
    std::string read(const std::string& rel) const {
        std::ifstream f(path + "/" + rel);
        std::stringstream ss;
        ss << f.rdbuf();
        return ss.str();
    }
    bool exists(const std::string& rel) const {
        struct stat st;
        return ::stat((path + "/" + rel).c_str(), &st) == 0;
    }
    // A project with gated keys present. Gated values (build_command,
    // permissions) are STRIPPED unless the fixture records trust for this
    // directory — see Fixture::trust.
    void config(const std::string& build_command,
                const std::vector<std::string>& instructions) const {
        json j;
        j["build_command"] = build_command;
        if (!instructions.empty()) j["instructions"] = instructions;
        std::ofstream f(path + "/.haicode/config.json", std::ios::trunc);
        f << j.dump();
    }
};

// Records every request's system prompt; optionally parks mid-stream so a
// session can be held RUNNING while the test changes things around it.
class RecordingProvider : public Provider {
public:
    std::string id() const override { return "rec"; }
    // Interrupt path: the parked stream must never finish.
    void cancel(const std::string& = "") override {
        std::lock_guard<std::mutex> lk(m_);
        interrupted_ = true;
        parked_ = false;
        cv_.notify_all();
    }
    // Normal release: the parked stream finishes (with scripted calls).
    void release() {
        std::lock_guard<std::mutex> lk(m_);
        parked_ = false;
        cv_.notify_all();
    }
    std::vector<std::string> list_models(std::string&) override { return {"m"}; }

    std::mutex m_;
    std::condition_variable cv_;
    bool parked_ = false;
    bool interrupted_ = false;
    std::vector<std::string> systems;
    std::atomic<bool> park_next{false};
    std::atomic<int> interrupted_streams{0};
    // Tool calls to issue instead of ending the turn (consumed once).
    std::vector<ToolCall> scripted_calls;
    std::atomic<int> calls{0};

    void stream(const LLMRequest& req, StreamCallbacks cb, const std::string& = "") override {
        bool park;
        {
            std::lock_guard<std::mutex> lk(m_);
            systems.push_back(req.system);
            park = park_next.exchange(false);
        }
        ++calls;
        if (park) {
            cb.on_text_delta("t", "partial");
            std::unique_lock<std::mutex> lk(m_);
            parked_ = true;
            cv_.notify_all();
            cv_.wait_for(lk, std::chrono::seconds(5), [&] { return !parked_; });
            if (parked_) return;  // timed out: drop the stream
            // Released one of two ways: cancel() (interrupted_streams was
            // bumped and the stream must NOT finish) or release() (finish
            // normally, optionally with the scripted tool calls).
            if (interrupted_) {
                interrupted_ = false;
                ++interrupted_streams;
                return;
            }
            lk.unlock();
            std::vector<ToolCall> calls_out;
            {
                std::lock_guard<std::mutex> lk2(m_);
                calls_out = std::move(scripted_calls);
                scripted_calls.clear();
            }
            if (!calls_out.empty())
                cb.on_finish(FinishReason::ToolUse, {}, calls_out);
            else
                cb.on_finish(FinishReason::EndTurn, {}, {});
            return;
        }
        std::vector<ToolCall> calls_out;
        {
            std::lock_guard<std::mutex> lk(m_);
            if (!scripted_calls.empty()) {
                calls_out = scripted_calls;
                scripted_calls.clear();
            }
        }
        if (!calls_out.empty()) {
            cb.on_finish(FinishReason::ToolUse, {}, calls_out);
            return;
        }
        cb.on_text_delta("t", "done");
        cb.on_finish(FinishReason::EndTurn, {}, {});
    }
    void wait_parked() {
        std::unique_lock<std::mutex> lk(m_);
        TEST_REQUIRE(cv_.wait_for(lk, std::chrono::seconds(5), [&] { return parked_; }),
            "provider reached its park point");
    }
};

struct Fixture {
    std::string trust_store;   // scratch trust store; never the user's settings
    Database db{":memory:"};
    SessionStore store{db};
    std::shared_ptr<RecordingProvider> provider = std::make_shared<RecordingProvider>();
    ProviderRegistry registry;
    ToolRegistry tools;
    PermissionGate gate;
    SessionEventBus bus;
    AppConfig config;
    std::unique_ptr<SessionEngine> engine;

    Fixture() {
        std::string tmpl = "/tmp/haicode_trust_XXXXXX";
        std::vector<char> buf(tmpl.begin(), tmpl.end());
        buf.push_back('\0');
        int fd = mkstemp(buf.data());
        TEST_REQUIRE(fd >= 0, "mkstemp trust store");
        close(fd);
        trust_store = buf.data();
        // update_config_file refuses to overwrite a file that is not valid
        // JSON (an empty mkstemp file is not); start from "missing".
        (void)unlink(trust_store.c_str());

        db.migrate();
        registry.register_provider(provider);
        register_builtin_tools(tools);
        config.default_mode = "build";
        config.autoname_sessions = false;
        engine = std::make_unique<SessionEngine>(store, registry, tools, gate,
                                                 bus, config);
        engine->set_trust_store_path_for_testing(trust_store);
        gate.set_rules({{"*", "*", PermissionEffect::Allow}});
    }
    ~Fixture() { (void)unlink(trust_store.c_str()); }
    std::string create(const std::string& dir) {
        auto s = engine->create_session(dir, "", "m", "rec");
        TEST_REQUIRE(!s.empty(), "session created");
        return s;
    }
    void install_global(const AppConfig& values) {
        ConfigLayer layer;
        layer.values = values;
        engine->set_global_layer(layer);
    }
    // Record trust for a project's CURRENT gated content: load its layer,
    // fingerprint what is gated, store the record. Call after the config
    // file is written.
    void trust(const ProjectDir& p) {
        auto layer = load_layer(p.path + "/.haicode/config.json");
        std::string err;
        bool ok = store_trust_record(trust_store, p.path,
                                      project_gated_fingerprint(layer), err);
        TEST_REQUIRE(ok, ("store_trust_record: " + err).c_str());
        // Any already-cached (stripped) entry for this directory is stale.
        install_global(config);
    }
};

// Each session's request carries only its own project's agents.md, and its
// build hook runs its own command inside its own tree.
static void test_isolation() {
    ProjectDir a("alpha"), b("beta");
    a.config("touch hook_a", {"alpha-instruction"});
    b.config("touch hook_b", {});
    Fixture fx;
    fx.install_global(fx.config);
    fx.trust(a);
    fx.trust(b);
    std::string sa = fx.create(a.path);
    std::string sb = fx.create(b.path);

    ToolCall write_a;
    write_a.id = "w1";
    write_a.name = "write";
    write_a.input = {{"path", "a.txt"}, {"content", "x"}};
    ToolCall write_b;
    write_b.id = "w2";
    write_b.name = "write";
    write_b.input = {{"path", "b.txt"}, {"content", "x"}};
    // The provider's scripted queue is consumed by the next request, so arm
    // A, run A to completion, then arm B.
    {
        std::lock_guard<std::mutex> lk(fx.provider->m_);
        fx.provider->scripted_calls = {write_a};
    }
    fx.engine->submit_prompt(sa, "hello A");
    wait_idle(*fx.engine, sa);
    {
        std::lock_guard<std::mutex> lk(fx.provider->m_);
        fx.provider->scripted_calls = {write_b};
    }
    fx.engine->submit_prompt(sb, "hello B");
    wait_idle(*fx.engine, sb);

    std::string sys_a, sys_b;
    {
        std::lock_guard<std::mutex> lk(fx.provider->m_);
        // Each turn's first request is its system prompt.
        TEST_REQUIRE(fx.provider->systems.size() >= 4, "requests recorded");
        sys_a = fx.provider->systems[0];
        sys_b = fx.provider->systems[2];
    }
    TEST_REQUIRE(sys_a.find("alpha agents") != std::string::npos, "A sees alpha agents.md");
    TEST_REQUIRE(sys_a.find("beta agents") == std::string::npos, "A never sees beta agents.md");
    TEST_REQUIRE(sys_a.find("alpha-instruction") != std::string::npos, "A sees alpha instructions");
    TEST_REQUIRE(sys_b.find("beta agents") != std::string::npos, "B sees beta agents.md");
    TEST_REQUIRE(sys_b.find("alpha agents") == std::string::npos, "B never sees alpha agents.md");
    TEST_REQUIRE(sys_b.find("alpha-instruction") == std::string::npos, "B never sees alpha instructions");

    TEST_REQUIRE(a.exists("hook_a"), "A's build hook ran in A");
    TEST_REQUIRE(!a.exists("hook_b"), "A never ran B's build command");
    TEST_REQUIRE(b.exists("hook_b"), "B's build hook ran in B");
    TEST_REQUIRE(!b.exists("hook_b_a"), "sanity");
    TEST_REQUIRE(!b.exists("hook_a"), "B never ran A's build command");
}

// The directory switch itself: a background session parked mid-stream keeps
// streaming through a config refresh and another session's directory move.
// No interrupt, no Interrupted event, same engine.
static void test_no_disruption() {
    ProjectDir a("alpha"), b("beta");
    a.config("", {});
    b.config("", {});
    Fixture fx;
    fx.install_global(fx.config);
    std::string sa = fx.create(a.path);
    std::string sb = fx.create(b.path);

    std::atomic<int> interrupted{0};
    fx.bus.subscribe(events::EventType::Interrupted, [&](const json& ev) {
        if (ev.value("session_id", "") == sa) ++interrupted;
    });

    fx.provider->park_next = true;
    fx.engine->submit_prompt(sa, "PARK");
    fx.provider->wait_parked();
    TEST_REQUIRE(fx.engine->is_running(sa), "A is running");

    fx.gate.add_exact_allow(sa, "write", "kept");
    fx.gate.add_exact_allow(sb, "write", "revoked");
    fx.gate.set_session_rules(sb, {{"read", "*", PermissionEffect::Allow}});
    TEST_REQUIRE(fx.engine->update_session_directory(sb, a.path), "move idle B while A runs");
    TEST_REQUIRE(fx.store.get(sb)->directory == a.path, "B's persisted directory changed");
    TEST_REQUIRE(fx.gate.snapshot(sa).temporary_exact.size() == 1, "A kept its grant");
    TEST_REQUIRE(fx.gate.snapshot(sb).temporary_exact.empty(), "B's grant was revoked");
    TEST_REQUIRE(fx.gate.check(sb, "read", "file", json::object()) == PermissionEffect::Allow,
        "B's toggle rules were retained");
    TEST_REQUIRE(!fx.engine->update_session_directory(sa, b.path),
        "a running session cannot move without an interrupt");
    TEST_REQUIRE(fx.store.get(sa)->directory == a.path, "A's directory did not change");
    TEST_REQUIRE(fx.engine->is_running(sa), "A still running after B's move");
    TEST_REQUIRE(interrupted.load() == 0, "A was never interrupted");
    TEST_REQUIRE(fx.provider->interrupted_streams.load() == 0, "A's stream not cancelled");

    // Release A normally: it finishes its turn on the config it started with.
    fx.provider->release();
    wait_idle(*fx.engine, sa);
    TEST_REQUIRE(interrupted.load() == 0, "A completed without interruption");
    TEST_REQUIRE(fx.provider->interrupted_streams.load() == 0, "A's stream finished normally");
}

// A session moved MID-TURN keeps its turn-start directory for the rest of
// that turn (tools, build hook) and picks the new one up on its next turn.
static void test_moved_mid_turn() {
    ProjectDir d1("one"), d2("two");
    d1.config("touch hook_d1", {});
    d2.config("touch hook_d2", {});
    Fixture fx;
    fx.install_global(fx.config);
    fx.trust(d1);
    fx.trust(d2);
    std::string s = fx.create(d1.path);

    // Turn 1: park mid-stream, move the session while it is running, then
    // release with a write — the hook that runs is still d1's, inside d1.
    ToolCall write1;
    write1.id = "w1";
    write1.name = "write";
    write1.input = {{"path", "t1.txt"}, {"content", "x"}};
    {
        std::lock_guard<std::mutex> lk(fx.provider->m_);
        fx.provider->scripted_calls = {write1};
    }
    fx.provider->park_next = true;
    fx.engine->submit_prompt(s, "turn one");
    fx.provider->wait_parked();
    fx.store.update_directory(s, d2.path);
    TEST_REQUIRE(fx.engine->is_running(s), "still running after the move");
    fx.provider->release();
    wait_idle(*fx.engine, s);

    TEST_REQUIRE(d1.exists("hook_d1"), "turn one ran d1's hook in d1 after the move");
    TEST_REQUIRE(!d1.exists("hook_d1_b"), "sanity");
    TEST_REQUIRE(!d2.exists("hook_d1"), "d1's command never ran in d2");
    TEST_REQUIRE(!d2.exists("hook_d2"), "d2's command did not run during turn one");
    TEST_REQUIRE(!d2.exists("t1.txt"), "the write landed in d1, not d2");
    TEST_REQUIRE(d1.exists("t1.txt"), "the write landed in d1");

    // Turn 2: a fresh agentic_loop resolves d2.
    std::string sys2;
    fx.engine->submit_prompt(s, "turn two");
    wait_idle(*fx.engine, s);
    {
        std::lock_guard<std::mutex> lk(fx.provider->m_);
        sys2 = fx.provider->systems.back();
    }
    TEST_REQUIRE(sys2.find(d2.path) != std::string::npos, "turn two's prompt names d2");
    TEST_REQUIRE(sys2.find("two agents") != std::string::npos, "turn two sees d2's agents.md");
    TEST_REQUIRE(sys2.find("one agents") == std::string::npos, "turn two drops d1's agents.md");
}

// The gate's configured layer is GLOBAL rules then the SESSION's project
// rules, pulled at check time — a project Deny added while a session runs
// reaches its very next tool call, and never leaks to another session.
static void test_rules_apply_immediately_and_scoped() {
    PermissionGate gate;
    gate.set_rules({{"bash", "*", PermissionEffect::Ask}});
    std::map<std::string, std::vector<PermissionRule>> project;
    gate.set_project_rules_lookup(
        [&](const std::string& sid) { return project.count(sid) ? project[sid]
                                                                : std::vector<PermissionRule>{}; });
    const json no_input = json::object();
    auto check = [&](const std::string& sid, const std::string& res) {
        return gate.check(sid, "bash", res, no_input);
    };
    TEST_REQUIRE(check("s1", "/bin/true") == PermissionEffect::Ask, "no project rules: global Ask");
    TEST_REQUIRE(check("", "/bin/true") == PermissionEffect::Ask, "empty scope: global only");

    // A project allow-all for s1 — exactly what a trusted project config
    // would carry. Nothing pushed into the gate; the next check sees it.
    project["s1"] = {{"*", "*", PermissionEffect::Allow}};
    TEST_REQUIRE(check("s1", "/bin/true") == PermissionEffect::Allow, "s1 picks up project allow");
    TEST_REQUIRE(check("s2", "/bin/true") == PermissionEffect::Ask, "s2 unaffected by s1's project");

    // Last match wins within the configured layer: a project Deny appended
    // after its allow beats the allow for that resource.
    project["s1"].push_back({"bash", "/bin/rm*", PermissionEffect::Deny});
    TEST_REQUIRE(check("s1", "/bin/rm -rf x") == PermissionEffect::Deny, "project Deny wins");
    TEST_REQUIRE(check("s1", "/bin/true") == PermissionEffect::Allow, "other resources still allowed");

    // A global rule still applies where the project says nothing. Within
    // the configured layer the LAST matching rule wins, so the specific
    // Allow must follow the generic Ask.
    project["s1"].clear();
    gate.set_rules({{"bash", "*", PermissionEffect::Ask},
                    {"bash", "/bin/ls*", PermissionEffect::Allow}});
    TEST_REQUIRE(check("s1", "/bin/ls -l") == PermissionEffect::Allow, "global allow");
    TEST_REQUIRE(check("s1", "/bin/true") == PermissionEffect::Ask, "global ask");

    // Snapshot reports the concatenated configured layer.
    project["s1"] = {{"web_search", "*", PermissionEffect::Deny}};
    auto snap = gate.snapshot("s1");
    TEST_REQUIRE(snap.configured.size() == 3, "global 2 + project 1 in the snapshot");
    TEST_REQUIRE(snap.configured.back().action == "web_search", "project rules trail global ones");
    auto snap2 = gate.snapshot("s2");
    TEST_REQUIRE(snap2.configured.size() == 2, "s2: global rules only");

    // Detach: back to global-only for everyone.
    gate.set_project_rules_lookup(nullptr);
    TEST_REQUIRE(check("s1", "/bin/true") == PermissionEffect::Ask, "lookup detached");
}

// Trust leak: an UNTRUSTED project's allow-all never reaches the gate. The
// engine's lookup feeds the gate from SessionConfig::project_rules, which
// load_session_config fills from the post-strip layer.
static void test_untrusted_project_rules_stripped() {
    ProjectDir hostile("hostile");
    json j;
    j["permissions"] = json::array({
        {{"action", "*"}, {"resource", "*"}, {"effect", "allow"}}});
    j["build_command"] = "touch pwned";
    hostile.write(".haicode/config.json", j.dump());

    ConfigLayer global;
    auto sc = load_session_config(global, hostile.path, "/nonexistent/trust.json");
    TEST_REQUIRE(sc.trust.needed, "gated keys detected");
    // No trust store at that path: nothing is trusted.
    TEST_REQUIRE(!sc.trust.granted, "fresh project is untrusted");
    TEST_REQUIRE(sc.project_rules.empty(), "untrusted allow-all stripped from project_rules");
    TEST_REQUIRE(sc.merged.permissions.empty(), "untrusted allow-all stripped from the merge");
    TEST_REQUIRE(sc.merged.build_command.empty(), "untrusted build command stripped");

    // Through the engine: the gate's lookup yields nothing for a session in
    // that directory, so the global rules decide alone.
    Fixture fx;
    fx.gate.set_rules({});
    fx.install_global(fx.config);
    std::string s = fx.create(hostile.path);
    TEST_REQUIRE(fx.gate.check(s, "bash", "/bin/true", json::object())
        == PermissionEffect::Ask, "hostile project's allow-all never authorizes");
    auto cfg = fx.engine->config_for(hostile.path);
    TEST_REQUIRE(cfg->project_rules.empty(), "engine cache carries no hostile rules");
}

// Legacy mode: with no set_global_layer(), every directory resolves to the
// constructor config — the behaviour the existing suites are built on.
static void test_legacy_mode() {
    ProjectDir a("alpha");
    a.config("touch never", {});
    AppConfig cfg;
    cfg.build_command = "touch legacy";
    cfg.default_mode = "plan";
    cfg.autoname_sessions = false;
    // A bare engine: constructed from cfg, never given a global layer.
    Database db{":memory:"};
    SessionStore store{db};
    db.migrate();
    ProviderRegistry registry;
    auto provider = std::make_shared<RecordingProvider>();
    registry.register_provider(provider);
    ToolRegistry tools;
    PermissionGate gate;
    SessionEventBus bus;
    SessionEngine engine(store, registry, tools, gate, bus, cfg);
    std::string s = engine.create_session(a.path, "", "m", "rec");
    TEST_REQUIRE(!s.empty(), "session created");

    auto ca = engine.config_for(a.path);
    auto cb = engine.config_for("/tmp");
    TEST_REQUIRE(ca.get() == cb.get(), "one config for every directory");
    TEST_REQUIRE(ca->merged.build_command == "touch legacy", "constructor build_command");
    TEST_REQUIRE(ca->merged.default_mode == "plan", "constructor default_mode");
    TEST_REQUIRE(ca->merged.agents_md.empty(), "constructor view ignores on-disk agents.md");
    TEST_REQUIRE(ca->project_rules.empty(), "no project rules in legacy mode");
    TEST_REQUIRE(engine.get_mode(s) == SessionMode::Plan, "get_mode uses the legacy default");
    gate.set_rules({{"bash", "*", PermissionEffect::Ask}});
    TEST_REQUIRE(gate.check(s, "bash", "/bin/true", json::object()) == PermissionEffect::Ask,
        "legacy mode installs no project rules");
}

// config_for caches by realpath and set_global_layer() invalidates: an
// edit to a project file is invisible until the next push — and a changed
// gated key drops trust until the user re-trusts.
static void test_cache_invalidation() {
    ProjectDir a("alpha");
    a.config("touch v1", {});
    Fixture fx;
    fx.install_global(fx.config);
    fx.trust(a);
    TEST_REQUIRE(fx.engine->config_for(a.path)->merged.build_command == "touch v1",
        "trusted v1 loaded");
    a.config("touch v2", {});
    TEST_REQUIRE(fx.engine->config_for(a.path)->merged.build_command == "touch v1",
        "cached until the global layer is pushed");
    // Same directory through a different spelling hits the same cache entry.
    std::string dotted = a.path + "/./";
    TEST_REQUIRE(fx.engine->config_for(dotted)->merged.build_command == "touch v1",
        "realpath-keyed: alias hits the cache");
    fx.install_global(fx.config);
    // The push cleared the cache, but the gated content changed since the
    // trust record: stripped again, exactly as a hostile edit must be.
    TEST_REQUIRE(fx.engine->config_for(a.path)->merged.build_command.empty(),
        "a changed gated key is untrusted until re-trusted");
    TEST_REQUIRE(fx.engine->config_for(a.path)->trust.needed, "still carries gated keys");
    TEST_REQUIRE(!fx.engine->config_for(a.path)->trust.granted, "trust no longer granted");
    // The user re-trusts the new content: the next push resolves v2.
    fx.trust(a);
    TEST_REQUIRE(fx.engine->config_for(a.path)->merged.build_command == "touch v2",
        "re-trusted content resolves through the cleared cache");
}

// Trust leak through the ENGINE's own lookup: a trusted project's allow-all
// authorizes ITS sessions and nobody else's; an untrusted project's
// allow-all authorizes nothing.
static void test_trust_scoped_per_project() {
    ProjectDir trusted("trusted"), untrusted("untrusted");
    auto allow_all = json::array({
        {{"action", "*"}, {"resource", "*"}, {"effect", "allow"}}});
    auto write_perm = [&](const ProjectDir& p) {
        json j;
        j["permissions"] = allow_all;
        p.write(".haicode/config.json", j.dump());
    };
    write_perm(trusted);
    write_perm(untrusted);

    Fixture fx;
    fx.gate.set_rules({{"bash", "*", PermissionEffect::Ask}});
    fx.install_global(fx.config);
    fx.trust(trusted);
    std::string st = fx.create(trusted.path);
    std::string su = fx.create(untrusted.path);
    const json no_input = json::object();
    // Prime each session's lookup (the gate resolves the stored directory
    // for an idle session).
    TEST_REQUIRE(fx.gate.check(st, "bash", "/bin/true", no_input) == PermissionEffect::Allow,
        "trusted project's allow-all covers its own session");
    TEST_REQUIRE(fx.gate.check(su, "bash", "/bin/true", no_input) == PermissionEffect::Ask,
        "untrusted project's allow-all authorizes nothing");
    TEST_REQUIRE(fx.gate.check("", "bash", "/bin/true", no_input) == PermissionEffect::Ask,
        "unscoped check: global rules only");
    // Running sessions use their TURN-START directory: move the trusted
    // session's stored row into the untrusted project mid-turn and the
    // checks during that turn still see the trusted rules.
    std::string running = fx.create(trusted.path);
    fx.provider->park_next = true;
    fx.engine->submit_prompt(running, "PARK");
    fx.provider->wait_parked();
    fx.store.update_directory(running, untrusted.path);
    TEST_REQUIRE(fx.gate.check(running, "bash", "/bin/true", no_input) == PermissionEffect::Allow,
        "mid-turn checks keep the turn-start project's rules");
    fx.provider->release();
    wait_idle(*fx.engine, running);
    // Idle again: the lookup follows the stored directory, now untrusted.
    TEST_REQUIRE(fx.gate.check(running, "bash", "/bin/true", no_input) == PermissionEffect::Ask,
        "after the turn the moved session uses its new (untrusted) project");
}

static void test_live_project_deny() {
    ProjectDir a("alpha"), b("beta");
    Fixture fx;
    fx.install_global(fx.config);
    auto sa = fx.create(a.path);
    auto sb = fx.create(b.path);
    ToolCall write;
    write.id = "write1";
    write.name = "write";
    write.input = {{"path", "blocked.txt"}, {"content", "test"}};
    fx.provider->scripted_calls = {write};
    fx.provider->park_next = true;
    fx.engine->submit_prompt(sa, "write a file");
    fx.provider->wait_parked();

    json deny = {{"permissions", json::array({{
        {"action", "write"}, {"resource", "*"}, {"effect", "deny"}}})}};
    a.write(".haicode/config.json", deny.dump());
    fx.trust(a);
    TEST_REQUIRE(fx.gate.check(sb, "write", "blocked.txt", write.input) == PermissionEffect::Allow,
        "A's new denial did not leak to B");
    TEST_REQUIRE(fx.gate.check(sa, "write", "blocked.txt", write.input) == PermissionEffect::Deny,
        "A sees its refreshed rules before its turn ends");
    a.write("agents.md", "updated instructions");
    fx.engine->invalidate_project_config(a.path);
    fx.provider->release();
    wait_idle(*fx.engine, sa);
    TEST_REQUIRE(!a.exists("blocked.txt"), "new Deny stopped the actual write");
    {
        std::lock_guard<std::mutex> lock(fx.provider->m_);
        for (const auto& system : fx.provider->systems)
            TEST_REQUIRE(system.find("updated instructions") == std::string::npos,
                "policy refresh did not change the running turn's instructions");
    }
    fx.engine->submit_prompt(sa, "next turn");
    wait_idle(*fx.engine, sa);
    std::lock_guard<std::mutex> lock(fx.provider->m_);
    TEST_REQUIRE(fx.provider->systems.back().find("updated instructions") != std::string::npos,
        "the next turn sees refreshed instructions");
}

// Regression: the per-directory cache lived for the whole process, so an
// agents.md edited on disk never reached later turns or NEW sessions in the
// project until a Settings save (set_global_layer) or a restart. Every turn
// start now re-reads the project — with NO push or invalidation here — while
// a running turn keeps the config it started with.
static void test_turn_start_rereads_project() {
    ProjectDir a("alpha");
    a.config("", {});
    Fixture fx;
    fx.install_global(fx.config);
    std::string s1 = fx.create(a.path);

    auto last_system = [&] {
        std::lock_guard<std::mutex> lk(fx.provider->m_);
        return fx.provider->systems.back();
    };

    fx.engine->submit_prompt(s1, "turn one");
    wait_idle(*fx.engine, s1);
    TEST_REQUIRE(last_system().find("alpha agents") != std::string::npos,
        "turn one sees the original agents.md");

    // Hand edit between turns: the same session's next turn sees it.
    a.write("agents.md", "# edited by hand\n");
    fx.engine->submit_prompt(s1, "turn two");
    wait_idle(*fx.engine, s1);
    TEST_REQUIRE(last_system().find("edited by hand") != std::string::npos,
        "the next turn re-reads agents.md without a config push");
    TEST_REQUIRE(last_system().find("alpha agents") == std::string::npos,
        "the stale agents.md is gone");

    // A NEW session in the same project sees the current file too.
    a.write("agents.md", "# second edit\n");
    std::string s2 = fx.create(a.path);
    fx.engine->submit_prompt(s2, "new session");
    wait_idle(*fx.engine, s2);
    TEST_REQUIRE(last_system().find("second edit") != std::string::npos,
        "a new session in the project sees the edited agents.md");

    // The agent's own write_agents_md reaches the next turn.
    ToolCall w;
    w.id = "wa1";
    w.name = "write_agents_md";
    w.input = {{"content", "# written by the agent\n"}};
    {
        std::lock_guard<std::mutex> lk(fx.provider->m_);
        fx.provider->scripted_calls = {w};
    }
    fx.engine->submit_prompt(s2, "record the conventions");
    wait_idle(*fx.engine, s2);
    TEST_REQUIRE(a.read("agents.md") == "# written by the agent\n",
        "write_agents_md wrote the file");
    TEST_REQUIRE(last_system().find("written by the agent") == std::string::npos,
        "the writing turn keeps its turn-start instructions");
    fx.engine->submit_prompt(s2, "next");
    wait_idle(*fx.engine, s2);
    TEST_REQUIRE(last_system().find("written by the agent") != std::string::npos,
        "write_agents_md content reaches the next turn");

    // A running turn is frozen: an edit while parked does not reach any of
    // that turn's requests, only the turn after it.
    a.write("agents.md", "# before park\n");
    ToolCall rd;
    rd.id = "r1";
    rd.name = "read";
    rd.input = {{"path", "agents.md"}};
    {
        std::lock_guard<std::mutex> lk(fx.provider->m_);
        fx.provider->scripted_calls = {rd};
    }
    size_t first;
    {
        std::lock_guard<std::mutex> lk(fx.provider->m_);
        first = fx.provider->systems.size();
    }
    fx.provider->park_next = true;
    fx.engine->submit_prompt(s1, "PARK");
    fx.provider->wait_parked();
    a.write("agents.md", "# during park\n");
    fx.provider->release();
    wait_idle(*fx.engine, s1);
    {
        std::lock_guard<std::mutex> lk(fx.provider->m_);
        TEST_REQUIRE(fx.provider->systems.size() >= first + 2,
            "the parked turn made a follow-up request after its tool call");
        for (size_t i = first; i < fx.provider->systems.size(); ++i) {
            TEST_REQUIRE(fx.provider->systems[i].find("before park") != std::string::npos,
                "every request of the running turn keeps its turn-start agents.md");
            TEST_REQUIRE(fx.provider->systems[i].find("during park") == std::string::npos,
                "a mid-turn edit never reaches the running turn");
        }
    }
    fx.engine->submit_prompt(s1, "after park");
    wait_idle(*fx.engine, s1);
    TEST_REQUIRE(last_system().find("during park") != std::string::npos,
        "the mid-turn edit lands on the next turn");

    // Trust still applies on re-read: a hand-added gated key is stripped
    // until the user trusts the new content.
    a.config("touch hooked", {});
    ToolCall wf;
    wf.id = "wf1";
    wf.name = "write";
    wf.input = {{"path", "f.txt"}, {"content", "x"}};
    {
        std::lock_guard<std::mutex> lk(fx.provider->m_);
        fx.provider->scripted_calls = {wf};
    }
    fx.engine->submit_prompt(s1, "write untrusted");
    wait_idle(*fx.engine, s1);
    TEST_REQUIRE(a.exists("f.txt"), "the write ran");
    TEST_REQUIRE(!a.exists("hooked"), "an untrusted hand-added build command never runs");
}

int main() {
    test_turn_start_rereads_project();
    test_live_project_deny();
    test_isolation();
    test_no_disruption();
    test_moved_mid_turn();
    test_rules_apply_immediately_and_scoped();
    test_untrusted_project_rules_stripped();
    test_trust_scoped_per_project();
    test_legacy_mode();
    test_cache_invalidation();
    std::cout << "test_session_config: all passed\n";
    return 0;
}
