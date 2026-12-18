#include <haicode/engine.h>
#include <haicode/haicode.h>
#include <haicode/permission_requests.h>
#include <haicode/tool_output.h>
#include "test_check.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>

using namespace haicode;
using json = nlohmann::json;

static void wait_idle(SessionEngine& engine, const std::string& sid) {
    for (int i = 0; i < 500 && engine.is_running(sid); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    TEST_REQUIRE(!engine.is_running(sid), "bounded worker completion");
}

// True when `prefix` is an element-wise prefix of `full` — the append-only
// property the prompt cache depends on (same helper as test_tool_safety).
static bool is_prefix(const std::vector<json>& prefix, const std::vector<json>& full) {
    if (prefix.size() > full.size()) return false;
    for (size_t i = 0; i < prefix.size(); ++i)
        if (prefix[i] != full[i]) return false;
    return true;
}

struct Gate {
    std::mutex m;
    std::condition_variable cv;
    bool open = false;
    void wait() {
        std::unique_lock<std::mutex> lk(m);
        TEST_REQUIRE(cv.wait_for(lk, std::chrono::seconds(5), [&] { return open; }),
            "bounded gate wait");
    }
    void open_gate() {
        std::lock_guard<std::mutex> lk(m);
        open = true;
        cv.notify_all();
    }
};

// Scripts by the final user message: "PARK" → parktool call, "ASK" → an
// ask_user call, anything else ends the turn. Title requests park on their
// own gate and are released by scoped cancel (token prefix "t:").
class ParkingProvider : public Provider {
public:
    std::string id() const override { return "parking"; }
    void cancel(const std::string& token = "") override {
        if (token.empty() || token.rfind("t:", 0) == 0) title_gate->open_gate();
    }
    std::vector<std::string> list_models(std::string&) override { return {"p-model"}; }

    Gate title_entered;
    std::shared_ptr<Gate> title_gate = std::make_shared<Gate>();
    // "STREAM": reasoning "think" + text "hello ", park; then "world", park
    // again with everything streamed but the turn not yet finished.
    Gate stream_parked;
    std::shared_ptr<Gate> stream_gate = std::make_shared<Gate>();
    Gate stream_parked_final;
    std::shared_ptr<Gate> finish_gate = std::make_shared<Gate>();
    std::atomic<int> calls{0};
    std::atomic<int> title_calls{0};

    void stream(const LLMRequest& req, StreamCallbacks cb, const std::string& = "") override {
        if (req.system.find("generate short descriptive titles") != std::string::npos) {
            ++title_calls;
            title_entered.open_gate();
            title_gate->wait();
            cb.on_finish(FinishReason::EndTurn, {}, {});
            return;
        }
        ++calls;
        const nlohmann::json* tail = req.messages.empty() ? nullptr
                                                          : &req.messages.back();
        std::string text;
        bool is_user = tail && tail->value("role", "") == "user";
        if (is_user && (*tail)["content"].is_string())
            text = (*tail)["content"].get<std::string>();
        if (is_user && text.find("PARK") != std::string::npos) {
            ToolCall tc;
            tc.id = "park1";
            tc.name = "parktool";
            tc.input = json::object();
            cb.on_finish(FinishReason::ToolUse, {}, {tc});
            return;
        }
        if (is_user && text.find("STREAM") != std::string::npos) {
            cb.on_reasoning_delta("think");
            cb.on_text_delta("t", "hello ");
            stream_parked.open_gate();
            stream_gate->wait();
            cb.on_text_delta("t", "world");
            stream_parked_final.open_gate();
            finish_gate->wait();
            cb.on_finish(FinishReason::EndTurn, {}, {});
            return;
        }
        if (is_user && text.find("ASK") != std::string::npos) {
            ToolCall tc;
            tc.id = "ask1";
            tc.name = "ask_user";
            tc.input = {{"question", "Pick one"},
                        {"options", json::array({"a", "b"})}};
            cb.on_finish(FinishReason::ToolUse, {}, {tc});
            return;
        }
        cb.on_text_delta("t", "done");
        cb.on_finish(FinishReason::EndTurn, {}, {});
    }
};

class ParkingTool : public Tool {
public:
    Gate entered;
    std::shared_ptr<Gate> gate = std::make_shared<Gate>();
    std::atomic<int> executions{0};
    std::string name() const override { return "parktool"; }
    std::string description() const override { return "parks until released"; }
    json input_schema() const override { return json::object(); }
    ToolResult execute(const json&, const ToolContext& ctx) override {
        ++executions;
        entered.open_gate();
        std::unique_lock<std::mutex> lk(gate->m);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!gate->open && !(ctx.interrupt && ctx.interrupt->load())) {
            TEST_REQUIRE(std::chrono::steady_clock::now() < deadline,
                "bounded parked-tool wait");
            gate->cv.wait_for(lk, std::chrono::milliseconds(10));
        }
        if (gate->open) return {true, "parked ok", ""};
        return {false, "", "park interrupted"};
    }
};

struct Fixture {
    Database db{":memory:"};
    SessionStore store{db};
    std::shared_ptr<ParkingProvider> provider = std::make_shared<ParkingProvider>();
    ProviderRegistry registry;
    ToolRegistry tools;
    std::shared_ptr<ParkingTool> park = std::make_shared<ParkingTool>();
    PermissionGate gate;
    SessionEventBus bus;
    AppConfig config;
    std::unique_ptr<SessionEngine> engine;
    std::string sid;

    explicit Fixture(bool autotitle = false) {
        db.migrate();
        registry.register_provider(provider);
        register_builtin_tools(tools);
        tools.register_tool(park);
        config.default_mode = "build";
        config.autoname_sessions = autotitle;
        config.autoname_llm_refine = autotitle;
        engine = std::make_unique<SessionEngine>(store, registry, tools, gate,
                                                 bus, config);
        sid = create();
    }

    std::string create() {
        auto s = engine->create_session("/tmp", "build", "p-model", "parking");
        TEST_REQUIRE(!s.empty(), "session created");
        return s;
    }

    size_t message_count(const std::string& s) {
        return store.load_messages(s).size();
    }
};

// Scratch tool-output root for one test: the real user data directory may
// be read-only on this image, so every storage-touching test redirects it.
struct ScratchToolOutputRoot {
    std::string dir;
    ScratchToolOutputRoot() {
        char buf[256];
        std::snprintf(buf, sizeof(buf), "/tmp/hc_lifecycle_tool_output_XXXXXX");
        TEST_REQUIRE(mkdtemp(buf) != nullptr, "mkdtemp tool-output root");
        dir = buf;
        set_tool_output_dir_for_testing(dir);
    }
    ~ScratchToolOutputRoot() {
        set_tool_output_dir_for_testing("");
        std::string cmd = "rm -rf '" + dir + "'";
        (void)std::system(cmd.c_str());
    }
};

// Idle deletion: rows gone, engine state cleared, gate layers erased for
// that session only, repeated delete safe, saved tool output removed.
static void test_delete_idle() {
    ScratchToolOutputRoot scratch;
    Fixture fx;
    std::string other = fx.create();
    fx.gate.set_session_rules(other, {{"*", "*", PermissionEffect::Allow}});
    fx.gate.add_allow(other, "bash", "/bin/true");
    // Both grant kinds for the doomed session: pattern and exact.
    fx.gate.add_allow(fx.sid, "bash", "/bin/pattern");
    fx.gate.add_exact_allow(fx.sid, "bash", "/bin/exact");
    const json no_input = json::object();
    TEST_REQUIRE(fx.gate.check(fx.sid, "bash", "/bin/pattern", no_input)
        == PermissionEffect::Allow, "pattern grant active before delete");
    TEST_REQUIRE(fx.gate.check(fx.sid, "bash", "/bin/exact", no_input)
        == PermissionEffect::Allow, "exact grant active before delete");
    // Each session's saved tool output; only the deleted one goes away.
    std::string path, error;
    TEST_REQUIRE(save_tool_output(fx.sid, "tool_1", "saved\n", path, error),
                 "seed doomed session's saved output: " + error);
    std::string other_path;
    TEST_REQUIRE(save_tool_output(other, "tool_1", "kept\n", other_path, error),
                 "seed other session's saved output: " + error);

    std::string err;
    TEST_REQUIRE(fx.engine->delete_session(fx.sid, err) && err.empty(),
        "idle delete succeeds");
    TEST_REQUIRE(!fx.store.get(fx.sid).has_value(), "rows removed");
    TEST_REQUIRE(fx.engine->queued_prompt_count(fx.sid) == 0, "queue cleared");
    TEST_REQUIRE(fx.gate.check(fx.sid, "bash", "/bin/pattern", no_input)
        == PermissionEffect::Ask, "deleted session's pattern grant erased");
    TEST_REQUIRE(fx.gate.check(fx.sid, "bash", "/bin/exact", no_input)
        == PermissionEffect::Ask, "deleted session's exact grant erased");
    TEST_REQUIRE(fx.gate.check(other, "bash", "/bin/true", no_input)
        == PermissionEffect::Allow, "other session's rules and grant intact");
    TEST_REQUIRE(fx.store.get(other).has_value(), "other session's rows intact");
    struct stat st{};
    TEST_REQUIRE(::stat(tool_output_session_dir(fx.sid).c_str(), &st) != 0,
        "deleted session's tool-output folder removed");
    TEST_REQUIRE(::stat(other_path.c_str(), &st) == 0,
        "other session's saved output untouched");

    TEST_REQUIRE(fx.engine->delete_session(fx.sid, err),
        "repeated delete is a safe no-op");
    TEST_REQUIRE(remove_tool_output_dir(other).empty(), "cleanup other");
}

// Orphan sweep: folders under tool-output/ whose session id is no longer in
// the store are removed; every stored session's folder survives.
static void test_tool_output_orphan_sweep() {
    ScratchToolOutputRoot scratch;
    Fixture fx;
    std::string live = fx.sid;
    std::string path, error;
    TEST_REQUIRE(save_tool_output(live, "tool_1", "live\n", path, error),
                 "seed live: " + error);
    const std::string dead_session = "ses_dead_" + std::to_string(util::now_ms());
    std::string dead_path;
    TEST_REQUIRE(save_tool_output(dead_session, "tool_1", "dead\n", dead_path, error),
                 "seed dead: " + error);
    std::set<std::string> live_ids;
    for (const auto& id : fx.store.sessions_matching({}))
        live_ids.insert(id);
    TEST_REQUIRE(live_ids.count(live) == 1, "the stored session is live");
    TEST_REQUIRE(live_ids.count(dead_session) == 0, "the unknown session is an orphan");

    std::string sweep_error;
    int removed = sweep_orphan_dirs(tool_output_dir(), live_ids, sweep_error);
    TEST_REQUIRE(sweep_error.empty(), "sweep error: " + sweep_error);
    TEST_REQUIRE(removed == 1, "exactly the orphan removed, got " + std::to_string(removed));
    struct stat st{};
    TEST_REQUIRE(::stat(path.c_str(), &st) == 0, "live folder kept");
    TEST_REQUIRE(::stat(dead_path.c_str(), &st) != 0, "orphan folder removed");
    TEST_REQUIRE(remove_tool_output_dir(live).empty(), "cleanup");
}

// Deleting a running session parked in a tool: interrupt releases it, the
// join completes, queued work never restarts, and no rows appear afterwards.
static void test_delete_running_parked_tool() {
    Fixture fx;
    fx.gate.set_rules({{"*", "*", PermissionEffect::Allow}});
    std::string other = fx.create();
    fx.engine->submit_prompt(fx.sid, "PARK here");
    fx.park->entered.wait();
    fx.engine->submit_prompt(fx.sid, "never runs");
    TEST_REQUIRE(fx.engine->queued_prompt_count(fx.sid) == 1, "prompt queued");
    fx.engine->submit_prompt(other, "PARK too");
    for (int i = 0; i < 500 && fx.park->executions != 2; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    TEST_REQUIRE(fx.park->executions == 2, "both sessions reached the tool");

    std::string err;
    TEST_REQUIRE(fx.engine->delete_session(fx.sid, err) && err.empty(),
        "running delete succeeds");
    TEST_REQUIRE(fx.park->executions == 2, "deleted session's tool not re-run");
    TEST_REQUIRE(!fx.engine->is_running(fx.sid), "deleted session idle");
    TEST_REQUIRE(fx.engine->is_running(other), "other session still running");
    const int calls_after = fx.provider->calls.load();
    size_t rows = fx.message_count(fx.sid);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    TEST_REQUIRE(fx.message_count(fx.sid) == rows, "no rows after deletion");
    TEST_REQUIRE(fx.provider->calls.load() == calls_after,
        "no provider calls after deletion");
    size_t user_rows = 0;
    for (const auto& r : fx.store.load_messages(fx.sid))
        if (r.type == "user_prompted") ++user_rows;
    TEST_REQUIRE(user_rows == 0,
        "rows fully removed; queued prompt never persisted or run");
    fx.engine->submit_prompt(fx.sid, "rejected");
    TEST_REQUIRE(fx.message_count(fx.sid) == rows,
        "submissions refused after deletion");
    fx.park->gate->open_gate();
    wait_idle(*fx.engine, other);
    fx.engine->shutdown();
}

// Deleting while parked on a permission approval: the wait is denied, the
// join completes, and the stale approval can never grant anything.
static void test_delete_parked_approval() {
    Fixture fx;
    PermissionRequestBroker broker(&fx.gate);
    Gate delivered;
    broker.set_delivery_callback([&](const PermissionRequest&) {
        delivered.open_gate();
        return true;
    });
    fx.gate.set_rules({});
    fx.engine->set_permission_broker(&broker);
    fx.engine->submit_prompt(fx.sid, "PARK approval");
    delivered.wait();
    auto pending = broker.pending_requests();
    TEST_REQUIRE(pending.size() == 1, "one parked approval");
    TEST_REQUIRE(pending[0].session_id == fx.sid, "approval belongs to session");

    std::string err;
    TEST_REQUIRE(fx.engine->delete_session(fx.sid, err) && err.empty(),
        "delete while parked on approval succeeds");
    TEST_REQUIRE(!broker.resolve(pending[0].id, PermissionDecision::AllowForSession),
        "stale approval refused");
    const json no_input = json::object();
    TEST_REQUIRE(fx.gate.check(fx.sid, "parktool", "/tmp", no_input)
        == PermissionEffect::Ask, "stale approval installed no grant");
    TEST_REQUIRE(!fx.store.get(fx.sid).has_value(), "rows removed");
    fx.engine->shutdown();
}

// Deleting while parked on ask_user: the wait is answered "(interrupted)",
// the runner exits, and no further rows are written.
static void test_delete_parked_ask() {
    Fixture fx;
    fx.gate.set_rules({{"*", "*", PermissionEffect::Allow}});
    Gate asked;
    fx.bus.subscribe(events::EventType::AskUserRequested, [&](const json&) {
        asked.open_gate();
    });
    fx.engine->submit_prompt(fx.sid, "ASK me");
    asked.wait();

    std::string err;
    TEST_REQUIRE(fx.engine->delete_session(fx.sid, err) && err.empty(),
        "delete while parked on ask_user succeeds");
    TEST_REQUIRE(!fx.store.get(fx.sid).has_value(), "rows removed");
    size_t rows = 0;
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    rows = fx.message_count(fx.sid);
    TEST_REQUIRE(rows == 0, "no rows after deletion");
    fx.engine->shutdown();
}

// A parked title-refinement job is cancelled and joined; a late stale write
// can never rename the (now deleted) session.
static void test_delete_with_pending_title() {
    Fixture fx(/*autotitle=*/true);
    fx.gate.set_rules({{"*", "*", PermissionEffect::Allow}});
    fx.engine->submit_prompt(fx.sid, "first prompt");
    fx.provider->title_entered.wait();
    wait_idle(*fx.engine, fx.sid);
    const std::string baseline = fx.store.get(fx.sid)->title;
    TEST_REQUIRE(!baseline.empty(), "heuristic title applied");
    const int title_calls = fx.provider->title_calls.load();

    std::string err;
    TEST_REQUIRE(fx.engine->delete_session(fx.sid, err) && err.empty(),
        "delete with pending title job succeeds");
    TEST_REQUIRE(!fx.store.get(fx.sid).has_value(), "rows removed");
    TEST_REQUIRE(fx.provider->title_calls.load() == title_calls,
        "title job cancelled, not completed");
    bool renamed = false;
    fx.bus.subscribe(events::EventType::SessionRenamed, [&](const json& data) {
        if (data.value("session_id", "") == fx.sid) renamed = true;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    TEST_REQUIRE(!renamed, "no title event after deletion");
    fx.engine->shutdown();
}

// The DB delete runs only after the workers exited; a failure surfaces
// through `error`, rolls the retirement back, and leaves the session usable.
static void test_delete_db_failure() {
    const char* path = "/tmp/haicode_test_lifecycle.db";
    remove(path);
    Database db(path);
    db.migrate();
    SessionStore store(db);
    auto provider = std::make_shared<ParkingProvider>();
    ProviderRegistry registry;
    registry.register_provider(provider);
    ToolRegistry tools;
    PermissionGate gate;
    SessionEventBus bus;
    AppConfig config;
    config.default_mode = "build";
    config.autoname_sessions = false;
    SessionEngine engine(store, registry, tools, gate, bus, config);    std::string sid = engine.create_session("/tmp", "build", "p-model", "parking");
    TEST_REQUIRE(!sid.empty(), "session created");
    engine.submit_prompt(sid, "hello");
    wait_idle(engine, sid);
    const size_t rows = store.load_messages(sid).size();
    TEST_REQUIRE(rows >= 2, "turn completed before the failure test");

    // Second connection holds the database exclusive; the engine's short
    // busy timeout turns the delete into a prompt DbError, not a hang.
    db.set_busy_timeout(100);
    Database blocker(path);
    blocker.exec("BEGIN EXCLUSIVE;");

    std::string err;
    TEST_REQUIRE(!engine.delete_session(sid, err), "delete fails politely");
    TEST_REQUIRE(!err.empty(), "failure explained");
    blocker.exec("ROLLBACK;");

    TEST_REQUIRE(store.get(sid).has_value(), "session survives the failure");
    TEST_REQUIRE(!engine.is_running(sid), "not running after rollback");
    engine.submit_prompt(sid, "still works");
    wait_idle(engine, sid);
    TEST_REQUIRE(store.load_messages(sid).size() > rows,
        "session usable after the failed delete");
    std::string err2;
    TEST_REQUIRE(engine.delete_session(sid, err2) && err2.empty(),
        "delete succeeds once the DB is free");
    TEST_REQUIRE(!store.get(sid).has_value(), "rows removed on retry");
    engine.shutdown();
}

// Bulk cleanup is a loop over the same retirement path (HaiCodeApp::_RunCleanup).
// One running session in the matched set must not disturb a session the filter
// did not match: it keeps running, keeps its grants, and its rows survive.
static void test_bulk_delete_loop() {
    Fixture fx;
    fx.gate.set_rules({});
    std::string running = fx.create();     // matched, parked in a tool
    std::string survivor = fx.create();    // NOT matched, keeps running

    // parktool runs under a per-session grant rather than a global allow-all,
    // so the grant-erasure assertions below can tell the two apart.
    fx.gate.add_allow(fx.sid, "parktool", "/tmp");
    fx.gate.add_allow(running, "parktool", "/tmp");
    fx.gate.add_allow(survivor, "parktool", "/tmp");

    fx.engine->submit_prompt(fx.sid, "PARK doomed");
    fx.park->entered.wait();
    fx.engine->submit_prompt(survivor, "PARK survivor");
    for (int i = 0; i < 500 && fx.park->executions != 2; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    TEST_REQUIRE(fx.park->executions == 2, "both sessions reached the tool");

    // Give the doomed sessions grants that must disappear with them, and the
    // survivor grants that must not.
    const json no_input = json::object();
    fx.gate.add_allow(fx.sid, "bash", "/bin/doomed");
    fx.gate.add_allow(running, "bash", "/bin/doomed");
    fx.gate.add_allow(survivor, "bash", "/bin/keep");
    TEST_REQUIRE(fx.gate.check(running, "bash", "/bin/doomed", no_input)
        == PermissionEffect::Allow, "doomed grants active before deletion");

    SessionFilter filter;
    filter.directory = "/tmp";
    auto matched = fx.store.sessions_matching(filter);
    TEST_REQUIRE(matched.size() == 3, "filter matches the doomed sessions and the survivor");
    matched.erase(std::remove(matched.begin(), matched.end(), survivor), matched.end());
    TEST_REQUIRE(matched.size() == 2, "two sessions targeted");

    int deleted = 0, failed = 0;
    for (const std::string& sid : matched) {
        std::string err;
        if (fx.engine->delete_session(sid, err)) ++deleted; else ++failed;
    }
    TEST_REQUIRE(deleted == 2 && failed == 0, "bulk loop deleted both");

    TEST_REQUIRE(!fx.store.get(fx.sid).has_value(), "first doomed session gone");
    TEST_REQUIRE(!fx.store.get(running).has_value(), "second doomed session gone");
    TEST_REQUIRE(!fx.engine->is_running(fx.sid) && !fx.engine->is_running(running),
        "retired sessions no longer running");
    TEST_REQUIRE(fx.park->executions == 2, "no parked tool re-ran after retirement");

    // The untouched session is unaffected by the loop.
    TEST_REQUIRE(fx.engine->is_running(survivor), "survivor still running");
    TEST_REQUIRE(fx.gate.check(survivor, "bash", "/bin/keep", no_input)
        == PermissionEffect::Allow, "survivor's grant intact");
    TEST_REQUIRE(fx.gate.check(fx.sid, "bash", "/bin/doomed", no_input)
        == PermissionEffect::Ask, "doomed grants erased");

    fx.park->gate->open_gate();
    wait_idle(*fx.engine, survivor);
    TEST_REQUIRE(fx.store.get(survivor).has_value(), "survivor's rows intact");
    fx.engine->shutdown();
}

static void test_idle_maintenance() {
    Fixture fx;
    fx.gate.set_rules({{"*", "*", PermissionEffect::Allow}});
    bool called = false;
    TEST_REQUIRE(fx.engine->run_when_idle([&] {
        called = true;
        TEST_REQUIRE(fx.store.get(fx.sid).has_value(), "maintenance may read the store");
    }), "idle maintenance may access the store");
    TEST_REQUIRE(called, "idle callback ran");

    // try_running_sessions never waits behind maintenance (the sidebar polls
    // it from the GUI looper while housekeeping may hold mu_ across a VACUUM).
    std::vector<std::string> polled{"stale"};
    TEST_REQUIRE(fx.engine->try_running_sessions(polled) && polled.empty(),
        "idle poll succeeds with no running sessions");
    bool poll_during_maintenance = true;
    polled = {"stale"};
    TEST_REQUIRE(fx.engine->run_when_idle([&] {
        std::thread poller([&] {
            poll_during_maintenance = fx.engine->try_running_sessions(polled);
        });
        poller.join();
    }), "maintenance ran");
    TEST_REQUIRE(!poll_during_maintenance, "poll refuses while maintenance holds the engine");
    TEST_REQUIRE(polled.size() == 1 && polled[0] == "stale",
        "refused poll leaves the output untouched");

    fx.engine->submit_prompt(fx.sid, "PARK foreground");
    fx.park->entered.wait();
    TEST_REQUIRE(fx.engine->try_running_sessions(polled)
        && polled.size() == 1 && polled[0] == fx.sid,
        "poll reports the running session");
    called = false;
    TEST_REQUIRE(!fx.engine->run_when_idle([&] { called = true; }),
        "foreground work defers maintenance");
    TEST_REQUIRE(!called, "busy callback never ran");
    fx.park->gate->open_gate();
    wait_idle(*fx.engine, fx.sid);
    TEST_REQUIRE(fx.engine->run_when_idle([&] { called = true; }),
        "maintenance retries after foreground completion");
    TEST_REQUIRE(called, "retry ran");
    fx.engine->shutdown();
    TEST_REQUIRE(!fx.engine->run_when_idle([] {}), "shutdown refuses maintenance");

    Fixture titled(true);
    titled.gate.set_rules({{"*", "*", PermissionEffect::Allow}});
    titled.engine->submit_prompt(titled.sid, "finish and name this session");
    titled.provider->title_entered.wait();
    wait_idle(*titled.engine, titled.sid);
    TEST_REQUIRE(!titled.engine->run_when_idle([] {}),
        "title maintenance also defers database maintenance");
    titled.provider->title_gate->open_gate();
    bool ran = false;
    for (int i = 0; i < 500 && !ran; ++i) {
        ran = titled.engine->run_when_idle([] {});
        if (!ran) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    TEST_REQUIRE(ran, "maintenance retries after title completion");
    titled.engine->shutdown();
}

// A frontend joining mid-stream: load_with_in_flight hands back exactly what
// streamed but isn't persisted, deltas carry (step id, offset) so the joiner
// can skip what its snapshot covers, and the persist cannot land while a
// load is in progress (no gap, no duplicate).
static void test_load_with_in_flight() {
    Fixture fx;
    std::mutex ev_mu;
    std::vector<json> text_events;
    fx.bus.subscribe(events::EventType::TextDelta, [&](const json& ev) {
        std::lock_guard<std::mutex> lk(ev_mu);
        text_events.push_back(ev);
    });

    auto idle = fx.engine->load_with_in_flight(fx.sid, [] {});
    TEST_REQUIRE(idle.step_id.empty() && idle.text.empty(), "idle session: nothing in flight");

    fx.engine->submit_prompt(fx.sid, "STREAM please");
    fx.provider->stream_parked.wait();

    std::vector<SessionMessage> rows;
    auto snap = fx.engine->load_with_in_flight(fx.sid, [&] { rows = fx.store.load_messages(fx.sid); });
    TEST_REQUIRE(!snap.step_id.empty(), "streaming step reported");
    TEST_REQUIRE(snap.reasoning == "think" && snap.text == "hello ",
        "snapshot holds exactly what streamed so far");
    TEST_REQUIRE(std::none_of(rows.begin(), rows.end(),
        [](const SessionMessage& m) { return m.type == "assistant_text"; }),
        "streamed step not yet persisted");

    fx.provider->stream_gate->open_gate();
    fx.provider->stream_parked_final.wait();
    auto full = fx.engine->load_with_in_flight(fx.sid, [] {});
    TEST_REQUIRE(full.step_id == snap.step_id && full.text == "hello world",
        "snapshot grows with the stream, same step");

    // Hold a load open while the stream finishes: the persist (and the
    // in-flight drop that goes with it) must wait, so the load never sees the
    // row AND the snapshot, or neither.
    size_t assistant_rows_during_load = 0;
    auto held = fx.engine->load_with_in_flight(fx.sid, [&] {
        fx.provider->finish_gate->open_gate();
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        for (const auto& m : fx.store.load_messages(fx.sid))
            if (m.type == "assistant_text") ++assistant_rows_during_load;
    });
    TEST_REQUIRE(assistant_rows_during_load == 0, "persist waits for an in-progress load");
    TEST_REQUIRE(held.text == "hello world", "held snapshot still carries the stream");

    wait_idle(*fx.engine, fx.sid);
    auto after = fx.engine->load_with_in_flight(fx.sid, [&] { rows = fx.store.load_messages(fx.sid); });
    TEST_REQUIRE(after.step_id.empty() && after.text.empty(), "finished step leaves nothing in flight");
    std::string persisted;
    for (const auto& m : rows)
        if (m.type == "assistant_text")
            persisted = json::parse(m.data_json).value("text", "");
    TEST_REQUIRE(persisted == "hello world", "persisted row holds the whole stream");

    std::lock_guard<std::mutex> lk(ev_mu);
    TEST_REQUIRE(text_events.size() == 2, "two text deltas published");
    TEST_REQUIRE(text_events[0].value("offset", -1) == 0
        && text_events[1].value("offset", -1) == 6, "deltas carry their start offsets");
    TEST_REQUIRE(text_events[1].value("assistant_message_id", "") == snap.step_id,
        "deltas carry the step id the snapshot reported");
    fx.engine->shutdown();
}

// ---- legacy tool-output backfill (engine e2e) ----

// Records every request's serialized messages so consecutive turns can be
// compared byte for byte (append-only history).
class CapturingProvider : public Provider {
public:
    std::string id() const override { return "capture"; }
    void cancel(const std::string& = "") override {}
    std::vector<std::string> list_models(std::string&) override { return {"c-model"}; }
    int get_model_context(const std::string&) const override { return 0; }
    void stream(const LLMRequest& req, StreamCallbacks cb,
                const std::string& = "") override {
        std::lock_guard<std::mutex> lock(mu);
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& m : req.messages) arr.push_back(m);
        requests.push_back(arr.dump());
        cb.on_text_delta("t", "ok");
        cb.on_finish(FinishReason::EndTurn, {}, {});
    }
    std::mutex mu;
    std::vector<std::string> requests;
};

static bool wait_turn_done(SessionEngine& engine, const std::string& sid) {
    for (int i = 0; i < 500; ++i) {
        if (!engine.is_running(sid)) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

// A tool_result row stored before the per-result limits existed, still in
// context and over the limits, is shrunk ONCE on the turn's first request:
// the full output is saved, `model_output` (cut text + note) and
// `full_output_path` are recorded, `output` itself is never modified, and the
// next turn replays the same bytes (the earlier request is an exact prefix
// of the later one). A row that cannot be saved is left for the next turn.
static void test_legacy_tool_output_backfill() {
    char root_buf[256];
    std::snprintf(root_buf, sizeof(root_buf), "/tmp/hc_lifecycle_tool_output_XXXXXX");
    TEST_REQUIRE(mkdtemp(root_buf) != nullptr, "mkdtemp tool-output root");
    set_tool_output_dir_for_testing(root_buf);
    {
        Fixture fx;
        // Replace the engine with one whose provider captures requests.
        auto capture = std::make_shared<CapturingProvider>();
        ProviderRegistry registry;
        registry.register_provider(capture);
        ToolRegistry tools;
        PermissionGate gate;
        SessionEventBus bus;
        AppConfig config;
        config.default_mode = "build";
        config.autoname_sessions = false;
        SessionEngine engine(fx.store, registry, tools, gate, bus, config);

        std::string sid = engine.create_session("/tmp", "build", "c-model", "capture");
        TEST_REQUIRE(!sid.empty(), "session created");
        // A legacy oversized tool_result: 5,000 lines, no model_output.
        std::string big;
        for (int i = 1; i <= 5000; ++i) big += "legacy line " + std::to_string(i) + "\n";
        json row = {{"call_id", "call_old"}, {"success", true}, {"output", big}};
        fx.store.append_message(sid, "user_prompted", json{{"text", "q"}}.dump());
        fx.store.append_message(sid, "assistant_text",
            json{{"text", ""}, {"tool_calls", json::array({
                {{"id", "call_old"}, {"name", "bash"}, {"input", json::object()}}})}}.dump());
        fx.store.append_message(sid, "tool_result", row.dump());
        int legacy_seq = fx.store.load_messages(sid).back().seq;

        std::string err;
        engine.submit_prompt(sid, "second turn");
        TEST_REQUIRE(wait_turn_done(engine, sid), "first turn completes");

        auto rows = fx.store.load_messages(sid);
        TEST_REQUIRE(legacy_seq <= static_cast<int>(rows.size()), "row still present");
        auto data = json::parse(rows[legacy_seq - 1].data_json, nullptr, false);
        TEST_REQUIRE(data.contains("model_output"), "legacy row backfilled (model_output stored)");
        TEST_REQUIRE(data.contains("full_output_path"), "saved path recorded");
        TEST_REQUIRE(data.value("output", "") == big, "`output` is never modified");
        std::string model_output = data.value("model_output", "");
        TEST_REQUIRE(count_lines(model_output) <= 2000, "model_output is cut");
        TEST_REQUIRE(model_output.find("legacy line 1\n") == 0, "cut keeps the start");
        TEST_REQUIRE(model_output.find("legacy line 5000\n") != std::string::npos,
            "cut keeps the end");
        TEST_REQUIRE(model_output.find("full output saved to ") != std::string::npos,
            "note names the saved file");
        std::string saved = data.value("full_output_path", "");
        struct stat st{};
        TEST_REQUIRE(::stat(saved.c_str(), &st) == 0, "saved file exists: " + saved);
        TEST_REQUIRE(saved.find("legacy_") != std::string::npos, "named after the message id");
        std::ifstream f(saved, std::ios::binary);
        std::stringstream ss;
        ss << f.rdbuf();
        TEST_REQUIRE(ss.str() == big, "saved file holds the complete original");

        // The request carried the cut text, not the original.
        std::string first_req;
        {
            std::lock_guard<std::mutex> lock(capture->mu);
            TEST_REQUIRE(capture->requests.size() == 1, "one request so far");
            first_req = capture->requests[0];
        }
        TEST_REQUIRE(first_req.find("[lines ") != std::string::npos,
            "the cut note IS on the wire");
        {
            auto arr = json::parse(first_req, nullptr, false);
            bool found = false;
            for (const auto& m : arr) {
                if (!m.contains("content") || !m["content"].is_array()) continue;
                for (const auto& block : m["content"]) {
                    if (block.value("type", "") != "tool_result"
                            || block.value("tool_use_id", "") != "call_old") continue;
                    found = true;
                    std::string c = block.value("content", "");
                    TEST_REQUIRE(c.find("legacy line 2500\n") == std::string::npos,
                        "the middle of the legacy output is NOT on the wire");
                    TEST_REQUIRE(c == model_output, "the wire carries the stored model_output");
                }
            }
            TEST_REQUIRE(found, "the legacy tool_result is on the wire");
        }

        // Second turn: the backfilled row renders identically. Turn 2's
        // messages are turn 1's plus this turn's assistant reply plus the
        // new prompt, all appended at the END — so turn 1's whole message
        // array must be an element-wise prefix of turn 2's (the append-only
        // property the prompt cache depends on), and the row is untouched.
        auto rendered_tool_result = [](const std::string& dumped) -> std::string {
            auto arr = json::parse(dumped, nullptr, false);
            for (const auto& m : arr) {
                if (!m.contains("content") || !m["content"].is_array()) continue;
                for (const auto& block : m["content"]) {
                    if (block.value("type", "") == "tool_result"
                            && block.value("tool_use_id", "") == "call_old")
                        return block.value("content", "");
                }
            }
            return "";
        };
        std::string data_before = rows[legacy_seq - 1].data_json;
        engine.submit_prompt(sid, "third turn");
        TEST_REQUIRE(wait_turn_done(engine, sid), "second turn completes");
        {
            std::lock_guard<std::mutex> lock(capture->mu);
            TEST_REQUIRE(capture->requests.size() == 2, "two requests total");
            std::string r1 = rendered_tool_result(capture->requests[0]);
            std::string r2 = rendered_tool_result(capture->requests[1]);
            TEST_REQUIRE(!r1.empty() && r1 == r2,
                "the backfilled row's rendered bytes are identical in both requests");
            TEST_REQUIRE(r1 == model_output, "and equal the stored model_output");
            TEST_REQUIRE(r2.find("legacy line 2500\n") == std::string::npos,
                "the original middle never reaches the wire on turn 2");
            // Cross-turn: turn 1's messages are a prefix of turn 2's.
            auto t1 = json::parse(capture->requests[0], nullptr, false);
            auto t2 = json::parse(capture->requests[1], nullptr, false);
            TEST_REQUIRE(t1.is_array() && t2.is_array() && t1.size() < t2.size(),
                "turn 2 carries more messages than turn 1");
            TEST_REQUIRE(is_prefix(t1.get<std::vector<json>>(), t2.get<std::vector<json>>()),
                "turn 1's messages are an exact prefix of turn 2's (append-only)");
        }
        rows = fx.store.load_messages(sid);
        TEST_REQUIRE(rows[legacy_seq - 1].data_json == data_before, "row untouched on turn 2");
        engine.shutdown();
    }
    set_tool_output_dir_for_testing("");
    std::string cleanup = "rm -rf '" + std::string(root_buf) + "'";
    (void)std::system(cleanup.c_str());
    std::puts("[OK] legacy tool output backfilled once, output untouched, prefix stable");
}

// Lowering the limit later must NOT re-cut a result the new path already
// limited when it was stored: such rows carry output_limited, the backfill
// skips them, so the row's data_json is unchanged and the earlier turn's
// messages are an exact prefix of the later turn's (no cache miss, and no
// "legacy" file holding an already-cut text).
static void test_lowered_limit_never_recuts_new_rows() {
    ScratchToolOutputRoot scratch;
    Fixture fx;
    // A provider that runs one big bash command, then ends the turn.
    class BashOnceProvider : public Provider {
    public:
        std::string id() const override { return "bashonce"; }
        void cancel(const std::string& = "") override {}
        std::vector<std::string> list_models(std::string&) override { return {"b-model"}; }
        int get_model_context(const std::string&) const override { return 0; }
        std::mutex mu;
        std::vector<std::string> requests;
        void stream(const LLMRequest& req, StreamCallbacks cb,
                    const std::string& = "") override {
            {
                std::lock_guard<std::mutex> lock(mu);
                nlohmann::json arr = nlohmann::json::array();
                for (const auto& m : req.messages) arr.push_back(m);
                requests.push_back(arr.dump());
            }
            // After a tool result arrives (the last message carries one), end.
            if (!req.messages.empty()) {
                const auto& tail = req.messages.back();
                bool after_tool = tail.value("role", "") == "user"
                    && tail.contains("content") && tail["content"].is_array()
                    && !tail["content"].empty()
                    && tail["content"][0].value("type", "") == "tool_result";
                if (after_tool) {
                    cb.on_text_delta("t", "done");
                    cb.on_finish(FinishReason::EndTurn, {}, {});
                    return;
                }
            }
            ToolCall tc;
            tc.id = "call_big";
            tc.name = "bash";
            tc.input = {{"command", "i=1; while [ $i -le 5000 ]; do echo line $i; i=$((i+1)); done"},
                        {"timeout", 60}};
            cb.on_finish(FinishReason::ToolUse, {}, {tc});
        }
    };
    auto provider = std::make_shared<BashOnceProvider>();
    ProviderRegistry registry;
    registry.register_provider(provider);
    ToolRegistry tools;
    register_builtin_tools(tools);
    PermissionGate gate;
    gate.set_rules({{"*", "*", PermissionEffect::Allow}});
    SessionEventBus bus;
    AppConfig config;
    config.default_mode = "build";
    config.autoname_sessions = false;
    {
        SessionEngine engine(fx.store, registry, tools, gate, bus, config);
        std::string sid = engine.create_session("/tmp", "build", "b-model", "bashonce");
        TEST_REQUIRE(!sid.empty(), "session created");
        engine.submit_prompt(sid, "run it");
        TEST_REQUIRE(wait_turn_done(engine, sid), "turn 1 completes");
        engine.shutdown();

        auto rows = fx.store.load_messages(sid);
        int cut_seq = -1;
        std::string cut_data;
        for (const auto& r : rows) {
            auto d = json::parse(r.data_json, nullptr, false);
            if (r.type == "tool_result" && d.value("call_id", "") == "call_big") {
                cut_seq = r.seq;
                cut_data = r.data_json;
                TEST_REQUIRE(d.value("output_limited", false), "the cut row is marked output_limited");
                TEST_REQUIRE(!d.contains("model_output"), "a new-path row has no model_output");
                std::string out = d.value("output", "");
                TEST_REQUIRE(count_lines(out) <= 2000 && out.find("[lines ") != std::string::npos,
                    "the row holds the cut text");
            }
        }
        TEST_REQUIRE(cut_seq > 0, "the big bash result row exists");

        // Lower the byte limit far below the stored cut, then run another
        // turn on a second engine sharing the store (the engine freezes its
        // config at construction): the row must be left alone.
        AppConfig tight;
        tight.default_mode = "build";
        tight.autoname_sessions = false;
        tight.tool_output_max_bytes = 4096;
        {
            SessionEngine engine2(fx.store, registry, tools, gate, bus, tight);
            engine2.submit_prompt(sid, "again");
            TEST_REQUIRE(wait_turn_done(engine2, sid), "turn 2 completes");
            engine2.shutdown();
        }
        rows = fx.store.load_messages(sid);
        for (const auto& r : rows) {
            if (r.seq == cut_seq)
                TEST_REQUIRE(r.data_json == cut_data,
                    "a lowered limit never re-cuts a row the new path already limited");
            auto d = json::parse(r.data_json, nullptr, false);
            (void)d;
        }
        bool legacy_written = false;
        for (const auto& r : rows) {
            auto d = json::parse(r.data_json, nullptr, false);
            if (d.contains("full_output_path")
                    && d.value("full_output_path", "").find("legacy_") != std::string::npos)
                legacy_written = true;
        }
        TEST_REQUIRE(!legacy_written, "no legacy file was written for a new-path row");
        // And the earlier turn's messages are still an exact prefix of the
        // later's: turn 1's first request vs turn 2's first request.
        {
            std::lock_guard<std::mutex> lock(provider->mu);
            TEST_REQUIRE(provider->requests.size() >= 3, "requests from both turns captured");
            auto t1 = json::parse(provider->requests[0], nullptr, false);
            auto t2 = json::parse(provider->requests[2], nullptr, false);
            TEST_REQUIRE(t1.is_array() && t2.is_array(), "message arrays parse");
            TEST_REQUIRE(is_prefix(t1.get<std::vector<json>>(), t2.get<std::vector<json>>()),
                "turn 1's messages are an exact prefix of turn 2's after lowering the limit");
        }
        (void)remove_tool_output_dir(sid);
    }
    std::puts("[OK] lowered limit never re-cuts a new-path row; prefix stable");
}

// A failed save leaves the row unchanged (no model_output, output intact)
// so it is retried on a later turn — never recorded without its file.
static void test_legacy_backfill_save_failure_leaves_row() {
    // A root path that runs through a regular FILE: every mkdir below it
    // fails, so every save fails and the backfill must skip the row.
    const std::string blocker = "/tmp/hc_lifecycle_blocker_"
                              + std::to_string(util::now_ms());
    {
        std::ofstream(blocker) << "x";
    }
    set_tool_output_dir_for_testing(blocker + "/nested/tool-output");
    {
        Fixture fx;
        auto capture = std::make_shared<CapturingProvider>();
        ProviderRegistry registry;
        registry.register_provider(capture);
        ToolRegistry tools;
        PermissionGate gate;
        SessionEventBus bus;
        AppConfig config;
        config.default_mode = "build";
        config.autoname_sessions = false;
        SessionEngine engine(fx.store, registry, tools, gate, bus, config);
        std::string sid = engine.create_session("/tmp", "build", "c-model", "capture");
        TEST_REQUIRE(!sid.empty(), "session created");
        std::string big;
        for (int i = 1; i <= 5000; ++i) big += "legacy line " + std::to_string(i) + "\n";
        fx.store.append_message(sid, "user_prompted", json{{"text", "q"}}.dump());
        fx.store.append_message(sid, "assistant_text",
            json{{"text", ""}, {"tool_calls", json::array({
                {{"id", "call_old"}, {"name", "bash"}, {"input", json::object()}}})}}.dump());
        fx.store.append_message(sid, "tool_result",
            json{{"call_id", "call_old"}, {"success", true}, {"output", big}}.dump());
        int legacy_seq = fx.store.load_messages(sid).back().seq;

        engine.submit_prompt(sid, "go");
        TEST_REQUIRE(wait_turn_done(engine, sid), "turn completes");
        auto rows = fx.store.load_messages(sid);
        auto data = json::parse(rows[legacy_seq - 1].data_json, nullptr, false);
        TEST_REQUIRE(!data.contains("model_output"), "failed save → row not backfilled");
        TEST_REQUIRE(data.value("output", "") == big, "output intact after failed save");
        engine.shutdown();
    }
    set_tool_output_dir_for_testing("");
    std::string cleanup = "rm -f '" + blocker + "'";
    (void)std::system(cleanup.c_str());
    std::puts("[OK] failed save leaves the legacy row unchanged");
}

int main() {
    test_load_with_in_flight();
    test_idle_maintenance();
    test_delete_idle();
    test_tool_output_orphan_sweep();
    test_legacy_tool_output_backfill();
    test_lowered_limit_never_recuts_new_rows();
    test_legacy_backfill_save_failure_leaves_row();
    test_delete_running_parked_tool();
    test_delete_parked_approval();
    test_delete_parked_ask();
    test_delete_with_pending_title();
    test_delete_db_failure();
    test_bulk_delete_loop();
    std::puts("session lifecycle tests passed");
}
