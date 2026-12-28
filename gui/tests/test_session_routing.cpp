#include "GuiEventRelay.h"
#include "Messages.h"
#include "PlanReviewWindow.h"
#include "AskUserWindow.h"
#include <Application.h>
#include <vector>
#include <cstdio>

using haicode::events::EventType;

class Recorder : public BApplication {
public:
    Recorder() : BApplication("application/x-vnd.HaiCode-routing-test") {}
    std::vector<BMessage> messages;
    void MessageReceived(BMessage* msg) override {
        if (msg->what == 'done') Quit();
        else if (msg->what == MSG_PLAN_PROPOSED || msg->what == MSG_ASK_USER_REQ
                 || msg->HasString("session_id")) messages.push_back(*msg);
        else BApplication::MessageReceived(msg);
    }
};

int main() {
    Recorder app;
    haicode::SessionEventBus bus;
    GuiEventRelay relay(BMessenger(&app), bus, "B");
    relay.attach();
    nlohmann::json request = {{"session_id", "A"}, {"call_id", "same"},
        {"path", "/a/plan.md"}, {"plan", "review"}, {"question", "choose"}};
    bus.publish(EventType::PlanProposed, {{"call_id", "missing-session"}});
    bus.publish(EventType::AskUserRequested, {{"session_id", "A"}});
    bus.publish(EventType::PlanProposed, request);
    bus.publish(EventType::AskUserRequested, request);
    request["session_id"] = "B";
    bus.publish(EventType::AskUserRequested, request);
    for (auto type : {EventType::TurnEnded, EventType::PromptQueued, EventType::StepEnded,
                      EventType::StepFailed, EventType::TodoUpdated, EventType::CostUpdated,
                      EventType::CostProgress}) {
        bus.publish(type, {{"session_id", "A"}});
        bus.publish(type, {{"session_id", "B"}});
    }
    // Not gated on the active session either: A's review window must close.
    bus.publish(EventType::PlanWithdrawn, {{"session_id", "A"}, {"path", "/a/plan.md"}});
    bus.publish(EventType::PlanWithdrawn, {{"path", "/a/plan.md"}});
    relay.set_active_session("C");
    auto* first = new PlanReviewWindow("First", "/a/plan.md", "A", BMessenger(&app));
    auto* second = new PlanReviewWindow("Second", "/b/plan.md", "B", BMessenger(&app));
    first->SetOrigin("First — /a", "same", "/a/plan.md");
    second->SetOrigin("Second — /b", "same", "/b/plan.md");
    if (std::string(first->Title()).find("First — /a") == std::string::npos) return 4;
    auto finish = [](BWindow* window, BMessage decision) {
        window->PostMessage(&decision);
        auto thread = window->Run();
        status_t exit;
        wait_for_thread(thread, &exit);
    };
    BMessage approve(MSG_PLAN_DECISION);
    approve.AddBool("approved", true);
    finish(second, approve);
    finish(first, BMessage(B_QUIT_REQUESTED));
    auto* question = new AskUserWindow("Choose", {"one", "two"}, "A", "same", BMessenger(&app));
    question->SetOrigin("First — /a", 42);
    finish(question, BMessage(B_QUIT_REQUESTED));
    app.PostMessage('done');
    app.Run();
    if (app.messages.size() != 14) {
        fprintf(stderr, "Expected 11 tagged messages and 3 replies, got %zu\n", app.messages.size());
        return 1;
    }
    const auto& b = app.messages[11];
    const auto& a = app.messages[12];
    const auto& q = app.messages[13];
    if (!b.GetBool("approved", false) || std::string(b.GetString("session_id", "")) != "B"
        || std::string(b.GetString("path", "")) != "/b/plan.md" || a.GetBool("approved", true)
        || std::string(a.GetString("session_id", "")) != "A" || !q.GetBool("cancelled", false)
        || q.GetInt64("request_id", 0) != 42) return 5;
    const auto& w = app.messages[10];
    if (w.what != MSG_PLAN_WITHDRAWN || std::string(w.GetString("session_id", "")) != "A"
        || std::string(w.GetString("path", "")) != "/a/plan.md") return 6;
    for (size_t i = 0; i < 10; ++i) {
        auto& msg = app.messages[i];
        if (std::string(msg.GetString("session_id", "")) != (i < 2 ? "A" : "B")) return 2;
        if (i < 3 && std::string(msg.GetString("call_id", "")) != "same") return 3;
    }
    return app.messages[0].what != MSG_PLAN_PROPOSED || app.messages[1].what != MSG_ASK_USER_REQ;
}
