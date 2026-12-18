#include <haicode/compaction.h>
#include <haicode/engine.h>
#include <haicode/haicode.h>
#include <haicode/util.h>

#include "test_check.h"

#include <atomic>
#include <barrier>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

using namespace haicode;
using namespace std::chrono_literals;
using nlohmann::json;

class FakeProvider : public Provider {
public:
    explicit FakeProvider(std::string id) : id_(std::move(id)) {}
    std::string id() const override { return id_; }
    std::vector<std::string> list_models(std::string&) override { return {}; }

    void cancel(const std::string& token = "") override {
        std::lock_guard<std::mutex> lock(mu_);
        ++cancels;
        if (token.empty() || token == parked_token_) {
            cancelled_ = true;
            cv_.notify_all();
        }
    }

    void stream(const LLMRequest& request, StreamCallbacks cb,
                const std::string& token = "") override {
        if (request.system == "You are a precise conversation summarizer."
            || is_inline_summary_request(request)) {
            ++summaries;
            cb.on_text_delta("t", "## Objective\no\n## Constraints & Decisions\nc\n"
                "## Completed Work\nw\n## Active Work\na\n## Blockers\nb\n"
                "## Next Actions\nn\n## Relevant Files\nf\n");
        } else if (request.system == "You describe images for a text-only coding assistant.") {
            ++descriptions;
            cb.on_text_delta("t", "image description");
        } else {
            int call = ++calls;
            cb.on_text_delta("t", "reply from " + id_);
            if (call == 1 && park_first) {
                std::unique_lock<std::mutex> lock(mu_);
                TEST_REQUIRE(!token.empty(), "stream has a scoped token");
                parked_token_ = token;
                cv_.notify_all();
                TEST_REQUIRE(cv_.wait_for(lock, 10s, [&] { return released_ || cancelled_; }),
                    "parked stream released or cancelled");
                if (cancelled_) return;
            }
            if (call == 1 && tool_first) {
                ToolCall tc;
                tc.id = "todo-1";
                tc.name = "todo_write";
                tc.input = {{"todos", json::array()}};
                cb.on_finish(FinishReason::ToolUse, {}, {tc});
                return;
            }
            ++finished;
        }
        cb.on_finish(FinishReason::EndTurn, {}, {});
    }

    void wait_parked() {
        std::unique_lock<std::mutex> lock(mu_);
        TEST_REQUIRE(cv_.wait_for(lock, 5s, [&] { return !parked_token_.empty(); }),
            "stream parked after a text delta");
    }
    void release() {
        std::lock_guard<std::mutex> lock(mu_);
        released_ = true;
        cv_.notify_all();
    }

    bool park_first = false;
    bool tool_first = false;
    std::atomic<int> calls{0}, finished{0}, cancels{0}, summaries{0}, descriptions{0};

private:
    std::string id_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::string parked_token_;
    bool released_ = false, cancelled_ = false;
};

struct Fixture {
    Database db{":memory:"};
    SessionStore store{db};
    ProviderRegistry initial;
    ToolRegistry tools;
    PermissionGate gate;
    SessionEventBus bus;
    std::atomic<int> interrupted{0}, missing_provider{0};
    std::unique_ptr<SessionEngine> engine;

    Fixture() {
        db.migrate();
        register_builtin_tools(tools);
        bus.subscribe(events::EventType::Interrupted, [&](const json&) { ++interrupted; });
        bus.subscribe(events::EventType::StepFailed, [&](const json& ev) {
            if (ev.value("error", "") == "No provider available for: p") ++missing_provider;
        });
        AppConfig cfg;
        cfg.provider = "p";
        cfg.model = "text-test-model";
        cfg.default_mode = "build";
        cfg.model_vision[cfg.model] = false;
        cfg.autoname_sessions = false;
        cfg.auto_compact = false;
        cfg.vision_fallback_provider = "vision";
        cfg.vision_fallback_model = "vision-model";
        engine = std::make_unique<SessionEngine>(store, initial, tools, gate, bus, cfg);
    }

    void install(std::initializer_list<std::shared_ptr<Provider>> providers) {
        auto registry = std::make_shared<ProviderRegistry>();
        for (const auto& provider : providers) registry->register_provider(provider);
        engine->set_providers(std::move(registry));
    }
    std::string create() {
        auto sid = engine->create_session("/tmp");
        TEST_REQUIRE(!sid.empty(), "session creation resolves a registered provider");
        return sid;
    }
    void idle(const std::string& sid) {
        const auto deadline = std::chrono::steady_clock::now() + 10s;
        while (engine->is_running(sid) && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(2ms);
        TEST_REQUIRE(!engine->is_running(sid), "worker completed within deadline");
    }
    void turn(const std::string& sid) {
        engine->submit_prompt(sid, "test prompt");
        idle(sid);
    }
};

static void test_turn_keeps_old_provider() {
    Fixture f;
    auto old = std::make_shared<FakeProvider>("p");
    auto next = std::make_shared<FakeProvider>("p");
    old->park_first = old->tool_first = true;
    f.install({old});
    auto sid = f.create();
    f.engine->submit_prompt(sid, "park old provider");
    old->wait_parked();
    f.install({next});
    TEST_REQUIRE(f.engine->is_running(sid), "swap leaves the old stream running");
    old->release();
    f.idle(sid);
    TEST_REQUIRE(f.interrupted == 0 && old->cancels == 0, "no interruption after swap");
    TEST_REQUIRE(old->calls == 2 && old->finished == 1 && next->calls == 0,
        "a further step in the same turn still uses the old object");
    f.turn(sid);
    TEST_REQUIRE(next->finished == 1 && old->calls == 2, "next turn uses the new object");
    f.install({});
    f.turn(sid);
    TEST_REQUIRE(f.missing_provider == 1 && next->calls == 1,
        "removed provider fails the next turn with the existing error");
}

static void test_interrupt_old_stream() {
    Fixture f;
    auto old = std::make_shared<FakeProvider>("p");
    auto next = std::make_shared<FakeProvider>("p");
    old->park_first = true;
    f.install({old});
    auto sid = f.create();
    f.engine->submit_prompt(sid, "park before interrupt");
    old->wait_parked();
    f.install({next});
    f.engine->interrupt(sid);
    f.idle(sid);
    TEST_REQUIRE(f.interrupted == 1 && old->cancels == 1 && old->finished == 0
        && next->cancels == 0, "interrupt uses the old provider and its stream token");
}

static void test_mid_turn_switch() {
    Fixture f;
    auto old = std::make_shared<FakeProvider>("p");
    auto next = std::make_shared<FakeProvider>("q");
    old->park_first = old->tool_first = true;
    f.install({old});
    auto sid = f.create();
    f.engine->submit_prompt(sid, "switch mid-turn");
    old->wait_parked();
    f.install({next});
    f.engine->update_provider_model(sid, "q", "new-model");
    old->release();
    f.idle(sid);
    TEST_REQUIRE(old->calls == 1 && next->finished == 1, "mid-turn switch sees new registry");
}

static void test_maintenance() {
    Fixture f;
    auto old = std::make_shared<FakeProvider>("p");
    auto next = std::make_shared<FakeProvider>("p");
    auto vision = std::make_shared<FakeProvider>("vision");
    f.install({old});
    auto sid = f.create();
    f.turn(sid);
    f.turn(sid);
    f.turn(sid);
    f.install({next, vision});
    f.engine->compact_now(sid);
    f.idle(sid);
    TEST_REQUIRE(f.store.latest_complete_checkpoint(sid).has_value()
        && next->summaries == 1 && old->summaries == 0, "compact uses current provider");

    auto image_sid = f.create();
    json att = {{"kind", "image"}, {"media_type", "image/png"},
        {"path", "test.png"}, {"data_b64", util::base64_encode("fake image bytes")}};
    f.store.append_message(image_sid, "user_prompted",
        json{{"text", "describe"}, {"attachments", json::array({att})}}.dump());
    f.engine->continue_session(image_sid);
    f.idle(image_sid);
    TEST_REQUIRE(vision->descriptions == 1 && next->finished == 1,
        "vision fallback and primary resolve in the swapped registry");
}

static void test_concurrent_swaps() {
    Fixture f;
    auto a = std::make_shared<FakeProvider>("p");
    auto b = std::make_shared<FakeProvider>("p");
    f.install({a});
    std::barrier start(3);
    std::atomic<int> done{0};
    auto create_and_stream = [&] {
        start.arrive_and_wait();
        for (int i = 0; i < 24; ++i) f.turn(f.create());
        ++done;
    };
    std::thread first(create_and_stream), second(create_and_stream);
    std::thread swapper([&] {
        start.arrive_and_wait();
        while (done != 2) {
            f.install({b});
            f.install({a});
            std::this_thread::sleep_for(1ms);
        }
    });
    first.join();
    second.join();
    swapper.join();
    TEST_REQUIRE(a->finished + b->finished == 48, "concurrent turns all streamed");
}

int main() {
    test_turn_keeps_old_provider();
    test_interrupt_old_stream();
    test_mid_turn_switch();
    test_maintenance();
    test_concurrent_swaps();
}
