// Plan review lifecycle through the engine: what Stop, Approve, Discard, a
// failed write, and the model's own discard_plan do to a proposal, its file,
// the todo list, and the session's claim on the plan.
#include <haicode/haicode.h>
#include <haicode/engine.h>
#include "test_check.h"
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <sstream>
#include <thread>

using namespace haicode;
using json = nlohmann::json;
namespace fs = std::filesystem;

static const std::string kActive = "<!-- haicode-status: active -->";

static std::string slurp(const std::string& path) {
    std::ifstream f(path);
    std::ostringstream out;
    out << f.rdbuf();
    return out.str();
}

static std::string header(const std::string& path) {
    auto text = slurp(path);
    return text.substr(0, text.find('\n'));
}

static void spit(const std::string& path, const std::string& text) {
    std::ofstream(path) << text;
}

// Plays one scripted step per request, then ends the turn with text. `park`
// holds the next request open until it is cancelled or released.
class ScriptProvider : public Provider {
public:
    std::string id() const override { return "script"; }
    std::vector<std::string> list_models(std::string&) override { return {}; }
    void cancel(const std::string& = "") override { release(); }
    void release() {
        std::lock_guard<std::mutex> lock(mu);
        park = false;
        cv.notify_all();
    }
    void wait_parked() {
        std::unique_lock<std::mutex> lock(mu);
        TEST_REQUIRE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return parked; }),
                     "provider parked");
    }
    void stream(const LLMRequest& req, StreamCallbacks cb, const std::string& = "") override {
        {
            std::unique_lock<std::mutex> lock(mu);
            last = req;
            if (park) {
                parked = true;
                cv.notify_all();
                cv.wait_for(lock, std::chrono::seconds(5), [&] { return !park; });
                parked = false;
            }
        }
        if (step < script.size()) {
            ToolCall call = script[step++];
            call.id = "call" + std::to_string(++ids);
            cb.on_finish(FinishReason::ToolUse, {}, {call});
            return;
        }
        cb.on_text_delta("t", "done");
        cb.on_finish(FinishReason::EndTurn, {}, {});
    }
    std::string sent() const {
        std::string out;
        for (const auto& m : last.messages) out += m.dump() + "\n";
        return out;
    }
    std::vector<ToolCall> script;
    size_t step = 0;
    int ids = 0;
    LLMRequest last;
    std::mutex mu;
    std::condition_variable cv;
    bool park = false, parked = false;
};

struct Fixture {
    Database db{":memory:"};
    SessionStore store{db};
    ProviderRegistry providers;
    ToolRegistry tools;
    PermissionGate gate;
    SessionEventBus bus;
    AppConfig config;
    std::shared_ptr<ScriptProvider> provider = std::make_shared<ScriptProvider>();
    std::string dir;
    std::unique_ptr<SessionEngine> engine;
    std::mutex mu;
    std::vector<json> proposed, withdrawn;
    std::vector<std::string> failures;

    Fixture() {
        char tmp[] = "/tmp/hc_plan_review_XXXXXX";
        TEST_REQUIRE(mkdtemp(tmp), "temporary project");
        dir = tmp;
        db.migrate();
        providers.register_provider(provider);
        register_builtin_tools(tools);
        gate.set_rules({{"*", "*", PermissionEffect::Allow}});
        config.autoname_sessions = false;
        config.auto_compact = false;
        auto record = [this](std::vector<json>& into) {
            return [this, &into](const json& ev) {
                std::lock_guard<std::mutex> lock(mu);
                into.push_back(ev);
            };
        };
        bus.subscribe(events::EventType::PlanProposed, record(proposed));
        bus.subscribe(events::EventType::PlanWithdrawn, record(withdrawn));
        bus.subscribe(events::EventType::StepFailed, [this](const json& ev) {
            std::lock_guard<std::mutex> lock(mu);
            failures.push_back(ev.value("reason", ""));
        });
        engine = std::make_unique<SessionEngine>(store, providers, tools, gate, bus, config);
    }
    ~Fixture() {
        engine->shutdown();
        std::error_code ignored;
        fs::remove_all(dir, ignored);
    }
    std::string session(SessionMode mode = SessionMode::Plan) {
        auto sid = engine->create_session(dir, "build", "model", "script");
        engine->set_mode(sid, mode);
        return sid;
    }
    void idle(const std::string& sid) {
        for (int i = 0; i < 500 && engine->is_running(sid); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        TEST_REQUIRE(!engine->is_running(sid), "bounded completion");
    }
    void run(const std::string& sid, std::vector<ToolCall> script = {}) {
        provider->script = std::move(script);
        provider->step = 0;
        engine->submit_prompt(sid, "go");
        idle(sid);
    }
    static ToolCall call(const std::string& name, const json& input) {
        ToolCall c;
        c.name = name;
        c.input = input;
        return c;
    }
    // Runs a turn that proposes `plan`; returns the PlanProposed event.
    json propose(const std::string& sid, const std::string& plan) {
        run(sid, {call("propose_plan", {{"plan", plan}})});
        TEST_REQUIRE(!proposed.empty(), "plan proposed");
        auto ev = proposed.back();
        TEST_REQUIRE(pending(sid, ev), "proposal waits for review");
        TEST_REQUIRE(header(ev["path"]) == kActive, "proposal file is active");
        return ev;
    }
    bool pending(const std::string& sid, const json& ev) {
        return engine->plan_pending(sid, ev["call_id"], ev["path"]);
    }
    bool decide(const std::string& sid, const json& ev, bool approved) {
        bool ok = engine->decide_plan(sid, ev["call_id"], ev["path"], approved);
        idle(sid);
        return ok;
    }
    static ToolCall all_done() {
        return call("todo_write", {{"todos", json::array({
            {{"content", "x"}, {"activeForm", "x"}, {"status", "completed"}}})}});
    }
    std::vector<std::string> todos(const std::string& sid) {
        std::vector<std::string> out;
        for (const auto& t : store.load_todos(sid)) out.push_back(t.content);
        return out;
    }
};

// Stop on a follow-up question must not cancel the plan under review.
static void test_interrupt_keeps_review() {
    Fixture fx;
    auto sid = fx.session();
    auto ev = fx.propose(sid, "## Tasks\n- [ ] One\n");
    fx.provider->park = true;
    fx.engine->submit_prompt(sid, "what about tests?");
    fx.provider->wait_parked();
    fx.engine->interrupt(sid);
    fx.idle(sid);
    TEST_REQUIRE(fx.pending(sid, ev), "interrupting a later turn keeps the proposal");
    TEST_REQUIRE(fx.proposed.size() == 1, "the open review is not published twice");
    TEST_REQUIRE(fx.decide(sid, ev, true), "the plan can still be approved");
    TEST_REQUIRE(fx.engine->get_mode(sid) == SessionMode::Build, "approval took effect");
}

// Approving while a turn runs only queues the approval. If Stop drops it, the
// plan must come back for review instead of staying undecidable.
static void test_interrupt_reopens_queued_approval() {
    Fixture fx;
    auto sid = fx.session();
    auto ev = fx.propose(sid, "## Tasks\n- [ ] One\n");
    fx.provider->park = true;
    fx.engine->submit_prompt(sid, "what about tests?");
    fx.provider->wait_parked();
    TEST_REQUIRE(fx.engine->decide_plan(sid, ev["call_id"], ev["path"], true), "approval queued");
    TEST_REQUIRE(!fx.pending(sid, ev), "a decided plan is not pending");
    fx.engine->interrupt(sid);
    fx.idle(sid);
    TEST_REQUIRE(fx.engine->get_mode(sid) == SessionMode::Plan, "dropped approval had no effect");
    TEST_REQUIRE(fx.pending(sid, ev), "dropped approval returns to review");
    TEST_REQUIRE(fx.proposed.size() == 2 && fx.proposed[1] == ev, "review published again");
    TEST_REQUIRE(fx.decide(sid, ev, true), "second approval accepted");
    TEST_REQUIRE(fx.engine->get_mode(sid) == SessionMode::Build, "second approval took effect");
}

static void test_approval_todos() {
    Fixture fx;
    auto sid = fx.session();
    fx.engine->seed_todos(sid, {{"Keep me", "Keeping me", "pending"}});
    auto ev = fx.propose(sid, "Just prose, no task list.\n");
    TEST_REQUIRE(fx.decide(sid, ev, true), "prose plan approved");
    TEST_REQUIRE(fx.todos(sid) == std::vector<std::string>{"Keep me"},
                 "a plan without tasks keeps the current todos");

    // The file is what gets approved, edits included — for the todo list and
    // for the model, which has only seen the original text.
    auto other = fx.session();
    ev = fx.propose(other, "## Tasks\n- [ ] One\n- [ ] Two\n");
    spit(ev["path"], kActive + "\n## Tasks\n- [ ] Two only\n");
    TEST_REQUIRE(fx.decide(other, ev, true), "edited plan approved");
    TEST_REQUIRE(fx.todos(other) == std::vector<std::string>{"Two only"},
                 "todos come from the edited file");
    TEST_REQUIRE(fx.provider->sent().find("- [ ] Two only") != std::string::npos,
                 "the model is sent the edited plan");

    // A deleted file falls back to the proposed text.
    auto third = fx.session();
    ev = fx.propose(third, "## Tasks\n- [ ] From memory\n");
    std::remove(ev["path"].get<std::string>().c_str());
    TEST_REQUIRE(fx.decide(third, ev, true), "plan without a file approved");
    TEST_REQUIRE(fx.todos(third) == std::vector<std::string>{"From memory"},
                 "missing file falls back to the proposal");
}

static void test_discard() {
    Fixture fx;
    auto sid = fx.session();
    auto ev = fx.propose(sid, "original\n");
    spit(ev["path"], kActive + "\nedited\n");
    TEST_REQUIRE(fx.decide(sid, ev, false), "an edited plan can be discarded");
    TEST_REQUIRE(slurp(ev["path"]) == "<!-- haicode-status: discarded -->\nedited\n",
                 "only the status changes, the user's edit stays");
    TEST_REQUIRE(!fx.pending(sid, ev), "discarded plan leaves review");
    TEST_REQUIRE(!fx.decide(sid, ev, true), "a discarded plan can't be approved");
}

// A write that fails for every user, root included (Haiku's only user): the
// plan is a link to a file whose name leaves no room for the temporary
// sibling an atomic write needs.
static void test_discard_write_failure() {
    Fixture fx;
    auto sid = fx.session();
    auto ev = fx.propose(sid, "plan\n");
    const std::string path = ev["path"], target = fx.dir + "/" + std::string(250, 'p');
    fs::rename(path, target);
    fs::create_symlink(target, path);
    TEST_REQUIRE(!fx.decide(sid, ev, false), "a failed write is reported");
    TEST_REQUIRE(header(path) == kActive, "the file is unchanged");
    TEST_REQUIRE(fx.pending(sid, ev) && fx.proposed.size() == 2, "the plan returns to review");
    fs::remove(path);
    fs::rename(target, path);
    TEST_REQUIRE(fx.decide(sid, ev, false), "discarding again works");
    TEST_REQUIRE(header(path) != kActive, "file retired on the second try");
}

static void test_approval_database_failure() {
    Fixture fx;
    auto sid = fx.session();
    auto ev = fx.propose(sid, "## Tasks\n- [ ] One\n");
    fx.db.exec("CREATE TRIGGER fail_mode BEFORE UPDATE ON session "
               "BEGIN SELECT RAISE(ABORT, 'disk full'); END;");
    fx.decide(sid, ev, true);
    TEST_REQUIRE(fx.failures == std::vector<std::string>{"db.error"}, "the failure is reported");
    TEST_REQUIRE(fx.engine->get_mode(sid) == SessionMode::Plan, "a failed approval changes nothing");
    TEST_REQUIRE(fx.pending(sid, ev) && fx.proposed.size() == 2, "the plan returns to review");
    fx.db.exec("DROP TRIGGER fail_mode;");
    TEST_REQUIRE(fx.decide(sid, ev, true), "approval accepted after recovery");
    TEST_REQUIRE(fx.engine->get_mode(sid) == SessionMode::Build, "approval took effect");
}

// "Forget that plan": the model retires its own unapproved proposal, and only
// that one.
static void test_model_discards_own_proposal() {
    Fixture fx;
    auto other = fx.session();
    auto others = fx.propose(other, "other session's plan\n");
    auto sid = fx.session();
    fx.run(sid, {Fixture::call("discard_plan", {{"reason", "abandoned"}})});
    TEST_REQUIRE(header(others["path"]) == kActive && fx.pending(other, others),
                 "another session's proposal is out of reach");
    auto ev = fx.propose(sid, "my plan\n");
    fx.run(sid, {Fixture::call("discard_plan", {{"reason", "abandoned"}})});
    TEST_REQUIRE(header(ev["path"]) == "<!-- haicode-status: abandoned -->", "own proposal retired");
    TEST_REQUIRE(!fx.pending(sid, ev), "a retired proposal can't be approved");
    TEST_REQUIRE(fx.withdrawn.size() == 1 && fx.withdrawn[0]["session_id"] == sid
                 && fx.withdrawn[0]["path"] == ev["path"], "the open review is told to close");
    TEST_REQUIRE(header(others["path"]) == kActive, "the other proposal is untouched");
}

// Finishing todos never retires a plan that is still under review.
static void test_todos_keep_unapproved_plan() {
    Fixture fx;
    auto sid = fx.session();
    auto ev = fx.propose(sid, "not approved yet\n");
    fx.run(sid, {Fixture::all_done()});
    TEST_REQUIRE(header(ev["path"]) == kActive && fx.pending(sid, ev), "unapproved plan stays");
}

// A finished plan releases the session: it sees the project's next plan. The
// turn that finished it must not go on to retire that next plan.
static void test_finished_plan_releases_session() {
    Fixture fx;
    auto sid = fx.session();
    auto ev = fx.propose(sid, "## Tasks\n- [ ] One\n");
    TEST_REQUIRE(fx.decide(sid, ev, true), "approved");
    const std::string next = fx.dir + "/.haicode/plans/plan_99990101_000000_aaaa.md";
    spit(next, kActive + "\nNEXT PLAN\n");
    fx.run(sid);
    TEST_REQUIRE(fx.provider->sent().find("NEXT PLAN") == std::string::npos,
                 "an approved plan hides its siblings");
    fx.run(sid, {Fixture::all_done(), Fixture::all_done()});
    TEST_REQUIRE(header(ev["path"]) == "<!-- haicode-status: implemented -->", "own plan implemented");
    TEST_REQUIRE(header(next) == kActive, "repeating the finished list retires nothing else");
    fx.run(sid);
    TEST_REQUIRE(fx.provider->sent().find("NEXT PLAN") != std::string::npos,
                 "the next plan is visible once the session is released");
}

int main() {
    test_interrupt_keeps_review();
    test_interrupt_reopens_queued_approval();
    test_approval_todos();
    test_discard();
    test_discard_write_failure();
    test_approval_database_failure();
    test_model_discards_own_proposal();
    test_todos_keep_unapproved_plan();
    test_finished_plan_releases_session();
    std::cout << "plan review tests passed\n";
}
