#include "GuiEventRelay.h"
#include "MainWindow.h"
#include "Messages.h"
#include "SessionListItem.h"

#include <Application.h>
#include <Handler.h>

#include <cstdio>
#include <cstdlib>
#include <string>

namespace {

#define REQUIRE(condition) do { \
    if (!(condition)) { \
        std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
        std::exit(1); \
    } \
} while (0)

using haicode::events::EventType;

class QueueFence : public BHandler {
public:
    void MessageReceived(BMessage* message) override { message->SendReply(B_REPLY); }
};

// Enter and return with the window locked. Everything queued before the
// fence has been dispatched on the window thread when the reply arrives.
void Drain(MainWindow& window, const BMessenger& fence)
{
    window.Unlock();
    BMessage request(1), reply;
    REQUIRE(fence.SendMessage(&request, &reply, 3000000, 3000000) == B_OK);
    REQUIRE(reply.what == B_REPLY);
    REQUIRE(window.Lock());
}

void Select(MainWindow& window, const std::string& sid)
{
    auto* list = dynamic_cast<BListView*>(window.FindView("session_list"));
    REQUIRE(list);
    for (int32 i = 0; i < list->CountItems(); ++i) {
        auto* item = dynamic_cast<SessionListItem*>(list->ItemAt(i));
        if (item && item->SessionId() == sid) {
            list->Select(i);
            BMessage message(MSG_SELECT_SESSION);
            window.MessageReceived(&message);
            REQUIRE(window.active_session_id() == sid);
            return;
        }
    }
    REQUIRE(false);
}

}  // namespace

int main()
{
    BApplication app("application/x-vnd.haicode-test-compaction-status");
    haicode::Database db(":memory:");
    db.migrate();
    haicode::SessionStore store(db);
    haicode::ProviderRegistry providers;
    haicode::ToolRegistry tools;
    haicode::PermissionGate permissions;
    haicode::SessionEventBus bus;
    haicode::AppConfig config;
    haicode::SessionEngine engine(store, providers, tools, permissions, bus, config);
    const auto a = engine.create_session("/tmp", "", "test", "anthropic");
    const auto b = engine.create_session("/tmp", "", "test", "anthropic");
    REQUIRE(!a.empty() && !b.empty());
    store.append_message(a, "user_prompted", R"({"text":"session A"})");
    const int seq = store.load_messages(a).front().seq;
    store.update_last_input_tokens(b, 123);

    auto* window = new MainWindow(engine, store, "/tmp", "test", "anthropic", a);
    GuiEventRelay relay(window->Messenger(), bus, window->active_session_id());
    relay.attach();
    window->SetEventRelay(&relay);
    QueueFence handler;
    window->AddHandler(&handler);
    const BMessenger fence(&handler, window);
    window->Hide();
    window->Show();
    REQUIRE(window->Lock());
    auto* strip = dynamic_cast<haicode_gui::StatusStripView*>(window->FindView("status_strip"));
    auto* compact = dynamic_cast<BButton*>(window->FindView("compact"));
    auto* chat = dynamic_cast<BTextView*>(window->FindView("chat_text"));
    REQUIRE(strip && compact && chat);
    auto status = [&] { return std::string(strip->Text()); };
    auto transcript = [&] { return std::string(chat->Text()); };
    auto start = [&](const std::string& sid) {
        bus.publish(EventType::CompactionStarted, {{"session_id", sid}});
    };
    auto progress = [&](const std::string& sid, int percent) {
        bus.publish(EventType::CompactionProgress, {{"session_id", sid}, {"percent", percent}});
    };
    auto complete = [&](const std::string& checkpoint) {
        bus.publish(EventType::CompactionEnded, {{"session_id", a}, {"status", "complete"},
            {"checkpoint_id", checkpoint}, {"summary", "summary A"}, {"context_tokens", 456}});
    };
    auto fail = [&](const std::string& sid) {
        bus.publish(EventType::CompactionEnded, {{"session_id", sid}, {"status", "failed"}});
    };

    REQUIRE(window->active_session_id() == a);
    start(a);
    Drain(*window, fence);
    REQUIRE(status().find("compacting context") != std::string::npos && !compact->IsEnabled());
    progress(a, 37);
    Drain(*window, fence);
    REQUIRE(status().find("37%") != std::string::npos);

    Select(*window, b);
    const auto idle_b = status();
    const auto chat_b = transcript();
    REQUIRE(idle_b.find("idle") != std::string::npos && compact->IsEnabled());
    REQUIRE(idle_b.find("context: 123") != std::string::npos);
    progress(a, 58);
    Drain(*window, fence);
    REQUIRE(status() == idle_b && transcript() == chat_b && compact->IsEnabled());
    Select(*window, a);
    REQUIRE(status().find("58%") != std::string::npos && !compact->IsEnabled());

    // Enqueue completion while A is selected, but dispatch it after switching.
    const auto checkpoint = store.insert_checkpoint(a, seq, "[]", "");
    store.complete_checkpoint(checkpoint, "summary A");
    store.update_last_input_tokens(a, 456);
    complete(checkpoint);
    Select(*window, b);
    Drain(*window, fence);
    REQUIRE(status() == idle_b && transcript() == chat_b && compact->IsEnabled());
    Select(*window, a);
    const auto replayed = transcript();
    REQUIRE(replayed.find("context compacted") != std::string::npos);
    REQUIRE(status().find("context: 456") != std::string::npos && compact->IsEnabled());

    // Select A while its successful completion is queued from the background.
    // The history reload renders its checkpoint before the event is dispatched.
    Select(*window, b);
    progress(a, 83);
    Drain(*window, fence);
    complete(checkpoint);
    Select(*window, a);
    REQUIRE(status().find("83%") != std::string::npos);
    Drain(*window, fence);
    REQUIRE(transcript() == replayed && compact->IsEnabled());

    // A late background failure neither clears B's progress nor adds a notice.
    start(a);
    Drain(*window, fence);
    fail(a);
    Select(*window, b);
    progress(b, 24);
    Drain(*window, fence);
    REQUIRE(status().find("24%") != std::string::npos && transcript() == chat_b);
    fail(a);
    Drain(*window, fence);
    REQUIRE(status().find("24%") != std::string::npos && transcript() == chat_b);
    Select(*window, a);
    REQUIRE(compact->IsEnabled());
    Select(*window, b);
    REQUIRE(status().find("24%") != std::string::npos && !compact->IsEnabled());

    BMessage new_session(MSG_NEW_SESSION);
    window->MessageReceived(&new_session);
    REQUIRE(window->active_session_id() != b && compact->IsEnabled());
    REQUIRE(status().find("idle") != std::string::npos);

    // Retire B with progress still tracked, then deliver already-queued events.
    const auto idle_new = status();
    const auto chat_new = transcript();
    progress(b, 99);
    std::string error;
    REQUIRE(engine.delete_session(b, error));
    BMessage deleted(MSG_SESSION_DELETED);
    deleted.AddString("session_id", b.c_str());
    deleted.AddBool("ok", true);
    window->MessageReceived(&deleted);
    fail(b);
    Drain(*window, fence);
    REQUIRE(status() == idle_new && transcript() == chat_new && compact->IsEnabled());

    window->RemoveHandler(&handler);
    REQUIRE(window->QuitRequested());
    window->Quit();
    return 0;
}
