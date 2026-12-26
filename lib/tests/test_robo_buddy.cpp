// Robo-Buddy: the request_review tool, budget/dedup enforcement, the A2A
// wire shapes pinned to v0.3.0, and the reviewer's scoped cancellation and
// separate usage accounting inside the engine.
#include <haicode/compaction.h>
#include <haicode/default_prompt.h>
#include <haicode/engine.h>
#include <haicode/haicode.h>
#include <haicode/robo_buddy.h>
#include <haicode/util.h>
#include "test_check.h"

#include <chrono>
#include <condition_variable>
#include <fstream>
#include <mutex>
#include <thread>

using namespace haicode;
using json = nlohmann::json;

#define CHECK(cond, msg) \
    do { if (!(cond)) { std::cerr << "[FAIL] " << (msg) << "\n"; return false; } } while(0)

static const char* kFixtures = HAICODE_ROBO_BUDDY_FIXTURES;

static json load_fixtures() {
    std::ifstream f(kFixtures);
    TEST_REQUIRE(f.is_open(), std::string("open ") + kFixtures);
    return json::parse(f);
}

// ---- pure helpers ----

static bool parse_rejects_malformed() {
    ReviewRequest req;
    std::string err;
    CHECK(!parse_review_input(json::object(), req, err) && err.find("criterion") != std::string::npos,
          "criterion required");
    CHECK(!parse_review_input({{"criterion", "c"}, {"question", 1}}, req, err), "question must be a string");
    CHECK(!parse_review_input({{"criterion", "c"}, {"question", "q"},
                               {"evidence", {json{{"path", "a"}}}}}, req, err), "hunk required");
    json many = {{"criterion", "c"}, {"question", "q"}, {"evidence", json::array()}};
    for (int i = 0; i < kReviewMaxEvidence + 1; ++i)
        many["evidence"].push_back({{"path", "f"}, {"hunk", "h"}});
    CHECK(!parse_review_input(many, req, err) && err.find("narrow") != std::string::npos,
          "too many hunks refused with guidance");
    json big = {{"criterion", "c"}, {"question", "q"},
                {"evidence", json::array({{{"path", "f"},
                    {"hunk", std::string(kReviewMaxEvidenceChars + 1, 'x')}}})}};
    CHECK(!parse_review_input(big, req, err) && err.find("characters") != std::string::npos,
          "oversized evidence refused");
    json ok = {{"criterion", "c"}, {"question", "q"}, {"tests", "t"},
               {"evidence", json::array({{{"path", "f"}, {"hunk", "h"},
                                          {"start_line", 3}, {"end_line", 9}}})}};
    CHECK(parse_review_input(ok, req, err), "valid packet accepted");
    CHECK(req.evidence.size() == 1 && req.evidence[0].start_line == 3
          && req.evidence[0].end_line == 9, "fields carried");
    std::cout << "[OK] parse_review_input rejects malformed and oversized packets\n";
    return true;
}

static bool dedup_and_budget_are_stable() {
    ReviewRequest a;
    a.criterion = "c"; a.question = "q";
    a.evidence.push_back({"f.cpp", 1, 2, "x"});
    ReviewRequest b = a;
    b.tests = "other";
    CHECK(review_dedup_key(a) != review_dedup_key(b), "tests change identity");
    b = a;
    CHECK(review_dedup_key(a) == review_dedup_key(b), "identical packet shares identity");
    RoboBuddyConfig cfg;
    LLMRequest r = make_review_llm_request(a, cfg);
    CHECK(r.tools.empty() && !r.max_tokens.has_value(),
          "default: no tools and no output cap (max_tokens left unset)");
    cfg.output_tokens = 400;
    r = make_review_llm_request(a, cfg);
    CHECK(r.max_tokens == std::make_optional(400), "a positive cap reaches the wire");
    cfg.output_tokens = 0;
    r = make_review_llm_request(a, cfg);
    CHECK(!r.max_tokens.has_value(),
          "0 is the no-cap sentinel: it must clear max_tokens, not send 0");
    CHECK(r.messages.size() == 1 && r.messages[0]["role"] == "user"
          && r.messages[0]["content"][0]["text"].get<std::string>().find("f.cpp") != std::string::npos,
          "packet rendered as one user message");
    CHECK(review_input_tokens(a) > 0, "token estimate is positive");
    std::cout << "[OK] dedup key, LLM request shape, token estimate\n";
    return true;
}

// Effort resolution across the three modes, plus the parse-time guard that
// keeps a bad level off the wire.
static bool effort_modes_resolve() {
    using EM = RoboBuddyConfig::EffortMode;
    ReviewRequest r;
    r.criterion = "c"; r.question = "q";
    RoboBuddyConfig cfg;
    cfg.provider = "p"; cfg.model = "m"; cfg.enabled = true;

    // Default: nothing sent, regardless of what the worker asked for.
    cfg.effort_mode = EM::Default;
    r.reasoning_effort = "high";
    CHECK(resolve_review_effort(r, cfg).empty(), "Default ignores the agent's level");
    CHECK(make_review_llm_request(r, cfg).reasoning_effort.empty(), "…on the wire too");

    // User: the configured level wins over the agent's.
    cfg.effort_mode = EM::User; cfg.effort = "xhigh";
    CHECK(resolve_review_effort(r, cfg) == "xhigh", "User wins over the agent");
    // An unknown level from a hand-edited config maps to "send nothing".
    cfg.effort = "ultra";
    CHECK(resolve_review_effort(r, cfg).empty(), "unknown user level → default, not a 400");

    // Agent: the per-call argument is used; absent → default.
    cfg.effort_mode = EM::Agent;
    r.reasoning_effort = "low";
    CHECK(resolve_review_effort(r, cfg) == "low", "Agent honours the per-call level");
    CHECK(make_review_llm_request(r, cfg).reasoning_effort == "low", "…and it reaches the wire");
    // "minimal" is a real level (Codex native; others fold it to low) and
    // must survive the whole path rather than be rejected at parse.
    r.reasoning_effort = "minimal";
    CHECK(resolve_review_effort(r, cfg) == "minimal", "minimal is accepted and passed through");
    r.reasoning_effort = "";
    CHECK(resolve_review_effort(r, cfg).empty(), "Agent with no argument → default");

    // Parse rejects an unknown level so it never even reaches resolution.
    ReviewRequest parsed;
    std::string err;
    json bad = {{"criterion", "c"}, {"question", "q"}, {"reasoning_effort", "turbo"}};
    CHECK(!parse_review_input(bad, parsed, err) && err.find("reasoning_effort") != std::string::npos,
          "unknown level rejected at parse with a reason naming the field");
    std::cout << "[OK] effort modes: Default/User/Agent resolve as specified\n";
    return true;
}

static bool a2a_shapes_match_fixtures() {
    json fx = load_fixtures();
    ReviewRequest req;
    req.criterion = "Clear the pending flag when a request stops.";
    req.question  = "Does the cleanup run when the request is canceled?";
    req.evidence.push_back({"src/job.cpp", 11, 13, "+    clear_pending();"});
    req.tests = "Normal completion passes.";
    json send = make_a2a_send_request(req, "request-1", "worker-1");
    CHECK(send == fx["send"], "initial message/send matches the pinned fixture");
    json clarify = make_a2a_send_request(req, "request-2", "worker-2", "task-1", "context-1");
    CHECK(clarify["params"]["message"]["taskId"] == "task-1"
          && clarify["params"]["message"]["contextId"] == "context-1",
          "clarification correlates task and context");

    std::string task, context, state;
    CHECK(read_a2a_response(fx["input_required"], task, context, state) && state == "input-required"
          && task == "task-1" && context == "context-1", "input-required read");
    CHECK(read_a2a_response(fx["completed"], task, context, state) && state == "completed",
          "completed read");
    CHECK(read_a2a_response(fx["failed"], task, context, state) && state == "failed", "failed read");
    CHECK(read_a2a_response(fx["canceled"], task, context, state) && state == "canceled",
          "canceled read");
    CHECK(!read_a2a_response(json{{"error", {{"code", -32601}}}}, task, context, state),
          "error envelope rejected");
    CHECK(!read_a2a_response(json{{"result", {{"kind", "task"}, {"id", "t"}}}}, task, context, state),
          "task without status rejected");

    ReviewResult r;
    CHECK(parse_review_data(fx["completed"]["result"]["artifacts"][0]["parts"][0]["data"], r)
          && r.status == ReviewStatus::Issues && r.findings.size() == 1
          && r.findings[0].priority == "high", "issues artifact parsed");
    CHECK(parse_review_data(fx["input_required"]["result"]["status"]["message"]["parts"][0]["data"], r)
          && r.status == ReviewStatus::NeedsContext, "needs_context parsed");
    CHECK(parse_review_data({{"status", "no_issues_found"}}, r) && r.status == ReviewStatus::NoIssues,
          "no_issues parsed");
    CHECK(!parse_review_data({{"status", "issues", "findings", json::array()}}, r),
          "issues without findings rejected");
    CHECK(!parse_review_data({{"status", "approved"}}, r), "unknown status rejected");
    json four = {{"status", "issues"}, {"findings", json::array()}};
    for (int i = 0; i < 4; ++i)
        four["findings"].push_back({{"priority", "low"}, {"location", "a:" + std::to_string(i)},
                                    {"consequence", "x"}});
    CHECK(parse_review_data(four, r) && r.partial && r.findings.size() == kReviewMaxFindings,
          "findings capped and flagged partial");
    std::string text = format_review_result(r, "strong", 12);
    CHECK(text.find("or more issues") != std::string::npos, "partial review is labeled");
    CHECK(format_review_result(ReviewResult{ReviewStatus::NoIssues, {}, "", false}, "strong", 5)
          .find("not an") != std::string::npos, "no-issues text says it is not an approval");
    std::cout << "[OK] A2A wire shapes match v0.3.0 fixtures\n";
    return true;
}

// ---- engine lifecycle ----

static void wait_idle(SessionEngine& engine, const std::string& sid) {
    for (int i = 0; i < 3000 && engine.is_running(sid); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    TEST_REQUIRE(!engine.is_running(sid), "bounded worker completion");
}

class Worker : public Provider {
public:
    std::string id() const override { return "worker"; }
    std::vector<std::string> list_models(std::string&) override { return {}; }
    void cancel(const std::string& = "") override {}
    // Each scripted turn is one list of tool calls; then a final text turn.
    std::vector<std::vector<ToolCall>> script;
    // Last request the worker was sent, so tests can inspect the system
    // prompt and the tool list the engine actually offered.
    LLMRequest last_request;
    std::function<void()> after_first_request;
    void stream(const LLMRequest& req, StreamCallbacks cb, const std::string& = "") override {
        last_request = req;
        if (turn == 0 && after_first_request) after_first_request();
        cb.on_usage({10, 0, 0, 0, 0});
        if (turn < script.size()) {
            cb.on_finish(FinishReason::ToolUse, {10, 5, 0, 0, 0}, script[turn++]);
            return;
        }
        ++turn;
        cb.on_text_delta("t", "done");
        cb.on_finish(FinishReason::EndTurn, {10, 5, 0, 0, 0}, {});
    }
    int turn = 0;
};

class Reviewer : public Provider {
public:
    std::string id() const override { return "reviewer"; }
    std::string kind() const override { return "anthropic"; }
    std::vector<std::string> list_models(std::string&) override { return {}; }
    void cancel(const std::string& token = "") override {
        std::lock_guard<std::mutex> lock(mu);
        cancelled_token = token;
        cancelled = true;
        cv.notify_all();
    }
    void stream(const LLMRequest& req, StreamCallbacks cb, const std::string& token = "") override {
        std::unique_lock<std::mutex> lock(mu);
        requests.push_back(req);
        tokens.push_back(token);
        entered = true;
        cv.notify_all();
        if (park)
            cv.wait_for(lock, std::chrono::seconds(5), [&] { return cancelled; });
        if (fail || park) {
            cb.on_error("reviewer unavailable");
            cb.on_finish(FinishReason::Error, {}, {});
            return;
        }
        cb.on_text_delta("t", reply);
        cb.on_finish(FinishReason::EndTurn, {100, 50, 20, 30, 0}, {});
    }
    std::string reply = R"({"status":"issues","findings":[{"priority":"high","location":"a.cpp:3","consequence":"leak","suggestion":"free it"}]})";
    bool park = false, fail = false;
    std::vector<LLMRequest> requests;
    std::vector<std::string> tokens;
    std::mutex mu;
    std::condition_variable cv;
    bool entered = false, cancelled = false;
    std::string cancelled_token;
};

struct Fixture {
    Database db{":memory:"};
    SessionStore store{db};
    ProviderRegistry registry;
    ToolRegistry tools;
    PermissionGate permissions;
    SessionEventBus bus;
    AppConfig config;
    std::shared_ptr<Worker> worker = std::make_shared<Worker>();
    std::shared_ptr<Reviewer> reviewer = std::make_shared<Reviewer>();
    std::unique_ptr<SessionEngine> engine;
    std::string sid;
    int cost_events = 0;
    int asks = 0;
    Fixture() {
        db.migrate();
        register_builtin_tools(tools);
        registry.register_provider(worker);
        registry.register_provider(reviewer);
        config.default_mode = "build";
        config.autoname_sessions = false;
        config.auto_compact = false;
        config.model = "text-model";
        config.provider = "worker";
        config.robo_buddy.enabled = true;
        config.robo_buddy.provider = "reviewer";
        config.robo_buddy.model = "strong-model";
        bus.subscribe(events::EventType::CostUpdated, [this](const json&) { ++cost_events; });
        // request_review has no built-in exemption: every call is an Ask.
        // The fixture plays the user approving the previewed packet.
        permissions.set_ask_callback([this](const std::string&, const std::string& action,
                                            const std::string&, const json&) {
            ++asks;
            return action == "request_review" ? PermissionEffect::Allow
                                              : PermissionEffect::Deny;
        });
    }
    void start() {
        engine = std::make_unique<SessionEngine>(store, registry, tools, permissions, bus, config);
        sid = engine->create_session("/tmp", "build");
        TEST_REQUIRE(!sid.empty(), "session created");
        // Pin the primary explicitly, as the GUI's provider menu does, so the
        // reviewer can never be mistaken for the worker.
        engine->update_provider_model(sid, "worker", "text-model");
    }
    void run(const std::vector<ToolCall>& calls) {
        worker->script = {calls};
        worker->turn = 0;
        engine->submit_prompt(sid, "do it");
        wait_idle(*engine, sid);
    }
    static ToolCall review(const std::string& q = "Does cancellation clean up?") {
        ToolCall tc;
        tc.id = "c" + std::to_string(++ids);
        tc.name = "request_review";
        tc.input = {{"criterion", "c"}, {"question", q},
                    {"evidence", json::array({{{"path", "a.cpp"}, {"hunk", "x"}}})}};
        return tc;
    }
    static int ids;
    std::vector<SessionMessage> results() {
        std::vector<SessionMessage> out;
        for (auto& m : store.load_messages(sid))
            if (m.type == "tool_result") out.push_back(m);
        return out;
    }
};
int Fixture::ids = 0;

static bool review_tool_end_to_end() {
    Fixture fx;
    // An explicit cap so this test proves a configured limit reaches the wire;
    // the default (0 = no cap, max_tokens absent) is covered in
    // input_budget_and_disabled.
    fx.config.robo_buddy.output_tokens = 400;
    fx.start();
    fx.run({Fixture::review()});
    TEST_REQUIRE(fx.reviewer->requests.size() == 1, "exactly one reviewer call");
    const LLMRequest& req = fx.reviewer->requests[0];
    CHECK(req.system == kReviewerInstructions, "reviewer gets the pinned instructions");
    CHECK(req.tools.empty() && req.messages.size() == 1, "no tools, one message");
    CHECK(req.max_tokens == std::make_optional(fx.config.robo_buddy.output_tokens),
          "output cap applied");
    CHECK(fx.reviewer->tokens.size() == 1 && !fx.reviewer->tokens[0].empty(),
          "reviewer ran under a scoped stream token");
    auto rs = fx.results();
    TEST_REQUIRE(rs.size() == 1, "one tool result");
    CHECK(fx.asks == 1, "the user was asked to approve the outbound packet exactly once");
    auto data = json::parse(rs[0].data_json);
    CHECK(data["success"] == true, "review succeeded");
    CHECK(data["output"].get<std::string>().find("a.cpp:3") != std::string::npos
          && data["output"].get<std::string>().find("Verify each") != std::string::npos,
          "findings relayed with the verify caveat");
    auto info = fx.store.get(fx.sid);
    // Worker: two steps (tool call + final text) × {10 in, 5 out}; reviewer:
    // one call × {100 in, 50 out, 20 reasoning, 30 cache_read}.
    CHECK(info->tokens.input == 120 && info->tokens.output == 60
          && info->tokens.reasoning == 20 && info->tokens.cache_read == 30
          && info->tokens.cache_write == 0, "reviewer usage added once to session totals");
    CHECK(fx.cost_events >= 3, "cost published for worker steps and the review");
    std::cout << "[OK] request_review end to end with separate accounting\n";
    return true;
}

static bool budget_and_dedup() {
    Fixture fx;
    fx.start();
    // Two identical calls in one turn: one reviewer request, two cached results.
    fx.run({Fixture::review("same"), Fixture::review("same")});
    TEST_REQUIRE(fx.reviewer->requests.size() == 1, "identical packet reuses the completed review");
    CHECK(fx.results().size() == 2, "both tool calls answered");
    fx.run({Fixture::review("first"), Fixture::review("second"), Fixture::review("third"),
            Fixture::review("fourth"), Fixture::review("fifth"), Fixture::review("sixth")});
    TEST_REQUIRE(fx.reviewer->requests.size() == 6, "five more calls allowed, sixth refused");
    auto rs = fx.results();
    auto refused = json::parse(rs.back().data_json);
    CHECK(refused["success"] == false
          && refused["output"].get<std::string>().find("5 calls") != std::string::npos,
          "over-budget call reports the limit without a reviewer request");
    Fixture custom;
    custom.config.robo_buddy.max_calls_per_turn = 3;
    custom.start();
    custom.worker->script = {{Fixture::review("a")}, {Fixture::review("b")},
                             {Fixture::review("c")}, {Fixture::review("d")}};
    custom.engine->submit_prompt(custom.sid, "review and follow up");
    wait_idle(*custom.engine, custom.sid);
    CHECK(custom.reviewer->requests.size() == 3 && custom.results().size() == 4
          && custom.worker->last_request.system.find("Limit: 3 review calls") != std::string::npos,
          "custom limit advertised and enforced across steps");
    custom.run({Fixture::review("a")});
    CHECK(custom.reviewer->requests.size() == 4, "new turn resets budget and deduplication");
    Fixture single;
    single.config.robo_buddy.max_calls_per_turn = 1;
    single.start();
    single.run({Fixture::review("a"), Fixture::review("b")});
    TEST_REQUIRE(single.reviewer->requests.size() == 1, "one-call limit disables follow-ups");
    std::cout << "[OK] per-turn budget and identical-packet reuse\n";
    return true;
}

static bool input_budget_and_disabled() {
    Fixture fx;
    fx.start();
    fx.config.robo_buddy.input_tokens = 10;
    Fixture::ids = 0;
    fx.engine = std::make_unique<SessionEngine>(fx.store, fx.registry, fx.tools,
                                                fx.permissions, fx.bus, fx.config);
    fx.run({Fixture::review()});
    CHECK(fx.reviewer->requests.empty(), "over-budget packet never reaches the reviewer");
    CHECK(json::parse(fx.results().back().data_json)["output"].get<std::string>()
          .find("token") != std::string::npos, "overage named");
    // Sentinel 0: the same packet is admitted when no cap is configured.
    fx.config.robo_buddy.input_tokens = 0;
    fx.reviewer->requests.clear();
    Fixture::ids = 0;
    fx.engine = std::make_unique<SessionEngine>(fx.store, fx.registry, fx.tools,
                                                fx.permissions, fx.bus, fx.config);
    fx.run({Fixture::review()});
    TEST_REQUIRE(fx.reviewer->requests.size() == 1, "input cap 0 admits the packet");
    CHECK(!fx.reviewer->requests.back().max_tokens.has_value(),
          "output cap 0 leaves max_tokens unset on the wire");
    // Disabled: tool hidden from the wire and refused if the model calls it.
    fx.config.robo_buddy.enabled = false;
    fx.engine = std::make_unique<SessionEngine>(fx.store, fx.registry, fx.tools,
                                                fx.permissions, fx.bus, fx.config);
    fx.run({Fixture::review()});
    CHECK(json::parse(fx.results().back().data_json)["output"].get<std::string>()
          .find("not enabled") != std::string::npos, "disabled → not enabled");
    std::cout << "[OK] input budget and disabled feature\n";
    return true;
}

static bool denial_and_failure_are_not_passes() {
    Fixture fx;
    fx.start();
    // A configured Deny rule on request_review wins over everything.
    PermissionRule deny;
    deny.action = "request_review"; deny.resource = "*"; deny.effect = PermissionEffect::Deny;
    fx.permissions.set_rules({deny});
    fx.run({Fixture::review()});
    CHECK(fx.reviewer->requests.empty(), "denied call makes no reviewer request");
    CHECK(json::parse(fx.results().back().data_json)["output"].get<std::string>()
          .find("Permission denied") != std::string::npos, "denial surfaces");
    fx.permissions.set_rules({});
    // Reviewer failure is reported as not reviewed, never a pass.
    fx.reviewer->fail = true;
    fx.run({Fixture::review()});
    auto out = json::parse(fx.results().back().data_json);
    CHECK(out["success"] == false
          && out["output"].get<std::string>().find("NOT reviewed") != std::string::npos,
          "failure means NOT reviewed");
    // Malformed reply likewise.
    fx.reviewer->fail = false;
    fx.reviewer->reply = "Looks fine to me!";
    fx.run({Fixture::review()});
    out = json::parse(fx.results().back().data_json);
    CHECK(out["success"] == false
          && out["output"].get<std::string>().find("NOT reviewed") != std::string::npos,
          "unreadable reply means NOT reviewed");
    // Needs-context reply is a success with the question relayed.
    fx.reviewer->reply = R"(```json{"status":"needs_context","question":"Show the cancel branch."}```)";
    fx.run({Fixture::review()});
    out = json::parse(fx.results().back().data_json);
    CHECK(out["success"] == true
          && out["output"].get<std::string>().find("Show the cancel branch.") != std::string::npos,
          "fenced needs_context parsed and relayed");
    std::cout << "[OK] denial, failure, malformed replies never read as a pass\n";
    return true;
}

// A review is optional: declining it costs the review, not the turn.
static bool declined_review_keeps_the_turn() {
    Fixture fx;
    fx.permissions.set_ask_callback([&fx](const std::string&, const std::string&,
                                          const std::string&, const json&) {
        ++fx.asks;
        return PermissionEffect::Deny;
    });
    std::vector<std::string> failures;
    fx.bus.subscribe(events::EventType::StepFailed, [&](const json& data) {
        failures.push_back(data.value("error", ""));
    });
    fx.start();
    ToolCall tick;
    tick.id = "tick";
    tick.name = "date_time";
    tick.input = json::object();
    fx.run({Fixture::review("first?"), Fixture::review("second?"), tick});
    CHECK(failures.empty() && fx.worker->turn == 2, "the turn goes on to its reply");
    CHECK(fx.asks == 1, "a declined review is not asked for again in the same turn");
    CHECK(fx.reviewer->requests.empty(), "nothing is sent to the reviewer");
    auto rows = fx.results();
    TEST_REQUIRE(rows.size() == 3, "every call has a result");
    for (int i = 0; i < 2; ++i) {
        auto out = json::parse(rows[i].data_json);
        CHECK(out["success"] == false
              && out["output"].get<std::string>().find("NOT reviewed") != std::string::npos,
              "a declined review never reads as a pass");
    }
    CHECK(json::parse(rows[2].data_json)["success"] == true, "later calls in the batch still run");
    fx.run({Fixture::review("third?")});
    CHECK(fx.asks == 2, "the next turn may ask again");

    // Declining any other tool still stops the turn.
    ToolCall write;
    write.id = "write";
    write.name = "write";
    write.input = {{"path", "/tmp/hc_robo_buddy_denied.txt"}, {"content", "x"}};
    fx.run({write});
    CHECK(failures.size() == 1 && fx.worker->turn == 1, "a denied write still ends the turn");
    std::cout << "[OK] a declined review does not stop the turn\n";
    return true;
}

static bool interrupt_cancels_reviewer() {
    Fixture fx;
    fx.start();
    fx.reviewer->park = true;
    fx.worker->script.push_back({Fixture::review()});
    fx.engine->submit_prompt(fx.sid, "go");
    for (int i = 0; i < 500 && !fx.reviewer->entered; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    TEST_REQUIRE(fx.reviewer->entered, "reviewer entered");
    std::string live_token = fx.reviewer->tokens.back();
    fx.engine->interrupt(fx.sid);
    wait_idle(*fx.engine, fx.sid);
    {
        std::lock_guard<std::mutex> lock(fx.reviewer->mu);
        CHECK(fx.reviewer->cancelled, "interrupt cancelled the parked reviewer");
        CHECK(fx.reviewer->cancelled_token == live_token,
              "cancellation used the session's run token, not a blanket cancel");
    }
    auto rs = fx.results();
    TEST_REQUIRE(!rs.empty(), "tool result recorded");
    auto out = json::parse(rs.back().data_json);
    CHECK(out["success"] == false, "interrupted review is not a success");
    std::cout << "[OK] interrupt cancels the reviewer through its scoped token\n";
    return true;
}

static const ToolDefinition* review_tool(const LLMRequest& req) {
    for (const auto& tool : req.tools)
        if (tool.name == "request_review") return &tool;
    return nullptr;
}

static bool review_hidden(const LLMRequest& req) {
    return !review_tool(req) && req.system.find("request_review") == std::string::npos
        && req.system.find("Robo-Buddy") == std::string::npos;
}

static bool review_guidance_tracks_availability() {
    struct RestoreOffline {
        bool saved = offline_mode();
        ~RestoreOffline() { set_offline_mode(saved); }
    } restore;
    set_offline_mode(false);
    {
        Fixture fx;
        fx.config.robo_buddy.enabled = false;
        fx.start();
        fx.run({});
        CHECK(review_hidden(fx.worker->last_request), "disabled reviewer hidden");
    }
    {
        Fixture fx;
        fx.config.robo_buddy.max_calls_per_turn = 1;
        fx.start();
        fx.run({});
        const auto& req = fx.worker->last_request;
        const auto* tool = review_tool(req);
        CHECK(tool && tool->description.find("Proactively request") != std::string::npos,
              "Build tool description prompts proactive review");
        CHECK(req.system.find("Do not wait for the user to ask") != std::string::npos
              && req.system.find("Respect requests to skip review") != std::string::npos
              && req.system.find("Skip trivial fixes") != std::string::npos,
              "proactive review respects opt-out and trivial work");
        CHECK(req.system.find("before completing the final todo") != std::string::npos
              && req.system.find(kRoboBuddyPlanModeNote) == std::string::npos,
              "Build review before completion");
        CHECK(req.system.find(kRoboBuddyClarificationNote) == std::string::npos
              && req.system.find(kRoboBuddyAgentEffortNote) == std::string::npos,
              "no clarification or agent effort advertised");
    }
    {
        // Every call would be refused, so the tool isn't offered. A session
        // choice that overrides the rule (YOLO) brings it back.
        Fixture fx;
        PermissionRule deny;
        deny.action = "request_review"; deny.resource = "*"; deny.effect = PermissionEffect::Deny;
        fx.permissions.set_rules({deny});
        fx.start();
        fx.run({});
        CHECK(review_hidden(fx.worker->last_request), "Deny rule hides prompt and tool");
        fx.permissions.set_session_rules(fx.sid, {{"*", "*", PermissionEffect::Allow}});
        fx.run({});
        CHECK(review_tool(fx.worker->last_request), "a session bypass offers the tool again");
    }
    Fixture fx;
    fx.config.robo_buddy.effort_mode = RoboBuddyConfig::EffortMode::Agent;
    fx.start();
    ToolCall tick;
    tick.name = "date_time";
    tick.input = json::object();
    tick.id = "switch-plan";
    fx.worker->after_first_request = [&] { fx.engine->set_mode(fx.sid, SessionMode::Plan); };
    fx.run({tick});
    const auto& req = fx.worker->last_request;
    CHECK(fx.worker->turn == 2 && review_tool(req) && req.system.find(kRoboBuddyInstructions) != std::string::npos,
          "Plan offers proactive review after mid-turn switch");
    CHECK(req.system.find("before reporting findings") != std::string::npos
          && req.system.find("before calling `propose_plan`") != std::string::npos
          && req.system.find(kRoboBuddyBuildModeNote) == std::string::npos
          && req.system.find("Available tools this turn:") == std::string::npos,
          "Plan timing without stale Build guidance or static list");
    CHECK(req.system.find(kRoboBuddyClarificationNote) != std::string::npos
          && req.system.find(kRoboBuddyAgentEffortNote) != std::string::npos,
          "clarification and agent effort advertised when enabled");
    tick.id = "switch-offline";
    fx.worker->after_first_request = [] { set_offline_mode(true); };
    fx.run({tick});
    CHECK(fx.worker->turn == 2 && review_hidden(req), "offline switch hides prompt and tool");
    set_offline_mode(false);
    tick.id = "switch-chat";
    fx.worker->after_first_request = [&] { fx.engine->set_mode(fx.sid, SessionMode::Chat); };
    fx.run({tick});
    CHECK(fx.worker->turn == 2 && review_hidden(req), "Chat switch hides prompt and tool");
    CHECK(fx.asks == 0 && fx.reviewer->requests.empty(), "advertising never forces a review");
    std::cout << "[OK] proactive review guidance tracks tool availability\n";
    return true;
}

int main() {
    bool ok = true;
    ok &= parse_rejects_malformed();
    ok &= dedup_and_budget_are_stable();
    ok &= effort_modes_resolve();
    ok &= a2a_shapes_match_fixtures();
    ok &= review_tool_end_to_end();
    ok &= budget_and_dedup();
    ok &= input_budget_and_disabled();
    ok &= denial_and_failure_are_not_passes();
    ok &= declined_review_keeps_the_turn();
    ok &= interrupt_cancels_reviewer();
    ok &= review_guidance_tracks_availability();
    if (ok) {
        std::cout << "\nAll robo-buddy tests passed!\n";
        return 0;
    }
    std::cerr << "\nSome robo-buddy tests FAILED.\n";
    return 1;
}
