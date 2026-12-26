#include "MainWindow.h"
#include "Messages.h"
#include "SessionListItem.h"
#include <haicode/haicode.h>
#include <Application.h>
#include <MessageQueue.h>
#include <cstdio>
#include <cstdlib>

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #expr); std::exit(1); } } while (0)

static BMessage provider_item(MainWindow& window, const std::string& id, bool marked)
{
    auto* field = dynamic_cast<BMenuField*>(window.FindView("provider_field"));
    CHECK(field);
    auto* menu = field->Menu();
    menu->AddDynamicItem(BMenu::B_INITIAL_ADD);
    for (int32 i = 0; i < menu->CountItems(); ++i) {
        auto* item = menu->ItemAt(i);
        const char* value = nullptr;
        if (item->Message() && item->Message()->FindString("provider_id", &value) == B_OK
                && id == value) {
            CHECK(item->IsMarked() == marked);
            return *item->Message();
        }
    }
    std::exit(1);
}

// The reply to the oldest queued model request. An empty `model` is a server
// that lists none.
static BMessage next_reply(const std::string& sid, const std::string& provider,
                           const char* model = "listed-model")
{
    auto* queue = be_app->MessageQueue();
    auto* request = queue->FindMessage(MSG_FETCH_MODELS, 0);
    CHECK(request);
    CHECK(request->GetString("session_id", "") == sid);
    CHECK(request->GetString("provider_id", "") == provider);
    CHECK(request->GetInt64("model_request", 0) > 0);
    BMessage reply(*request);
    queue->RemoveMessage(request);
    delete request;
    reply.what = MSG_MODELS_LOADED;
    if (*model) reply.AddString("model", model);
    return reply;
}

// How often the window asked be_app to change the global default since the
// last call.
static int persisted_defaults()
{
    auto* queue = be_app->MessageQueue();
    int count = 0;
    while (auto* message = queue->FindMessage(MSG_PERSIST_PM, 0)) {
        queue->RemoveMessage(message);
        delete message;
        ++count;
    }
    return count;
}

static std::string stored_pair(haicode::SessionStore& store, const std::string& sid)
{
    const auto model = nlohmann::json::parse(store.get(sid)->model_json);
    return model.value("provider_id", "") + "/" + model.value("id", "");
}

static void select_session(MainWindow& window, const std::string& sid)
{
    auto* list = dynamic_cast<BListView*>(window.FindView("session_list"));
    CHECK(list);
    for (int32 i = 0; i < list->CountItems(); ++i) {
        auto* item = dynamic_cast<SessionListItem*>(list->ItemAt(i));
        if (!item || item->SessionId() != sid) continue;
        list->Select(i);
        BMessage select(MSG_SELECT_SESSION);
        window.MessageReceived(&select);
    }
    CHECK(window.active_session_id() == sid);
}

int main()
{
    BApplication app("application/x-vnd.HaiCode-SessionPickerTest");
    haicode::Database db(":memory:");
    db.migrate();
    haicode::SessionStore store(db);
    haicode::ProviderRegistry providers;
    haicode::ToolRegistry tools;
    haicode::PermissionGate gate;
    haicode::SessionEventBus bus;
    haicode::AppConfig cfg;
    cfg.providers["alpha"] = {"alpha", "openai", "", ""};
    cfg.providers["beta"] = {"beta", "openai", "", ""};
    haicode::SessionEngine engine(store, providers, tools, gate, bus, cfg);
    const auto a = engine.create_session("/tmp", "", "alpha-alias", "alpha");
    const auto b = engine.create_session("/tmp", "", "beta-alias", "beta");
    const auto bare = engine.create_session("/tmp", "", "unused", "alpha");
    CHECK(!a.empty() && !b.empty() && !bare.empty());
    store.update_provider_model(bare, "alpha", "");
    const auto original_a = store.get(a)->model_json;
    const auto original_b = store.get(b)->model_json;
    MainWindow window(engine, store, "/tmp", "global-model", "alpha", b);
    window.RebuildProviderMenu(cfg.providers);
    CHECK(window.active_session_id() == b);
    provider_item(window, "beta", true);
    BMessage startup = next_reply(b, "beta");
    window.MessageReceived(&startup);
    CHECK(store.get(b)->model_json == original_b);

    BMessage pick = provider_item(window, "alpha", false);
    window.MessageReceived(&pick);
    BMessage late = next_reply(b, "alpha");
    CHECK(store.get(b)->model_json == original_b);
    select_session(window, a);
    provider_item(window, "alpha", true);
    BMessage current = next_reply(a, "alpha");
    auto* model = dynamic_cast<BMenuField*>(window.FindView("model_field"));
    CHECK(model && model->MenuItem());
    CHECK(std::string(model->MenuItem()->Label()) == "alpha-alias");
    window.MessageReceived(&late);
    model->Menu()->AddDynamicItem(BMenu::B_INITIAL_ADD);
    CHECK(model->Menu()->CountItems() == 1);
    window.MessageReceived(&current);
    model->Menu()->AddDynamicItem(BMenu::B_INITIAL_ADD);
    CHECK(model->Menu()->CountItems() == 2);
    CHECK(std::string(model->MenuItem()->Label()) == "alpha-alias");
    CHECK(store.get(a)->model_json == original_a);
    CHECK(store.get(b)->model_json == original_b);

    auto* send = dynamic_cast<BButton*>(window.FindView("send"));
    CHECK(send && send->IsEnabled());
    BMessage change = provider_item(window, "beta", false);
    window.MessageReceived(&change);
    BMessage superseded = next_reply(a, "beta");
    CHECK(!send->IsEnabled());
    BMessage cancel = provider_item(window, "alpha", false);
    window.MessageReceived(&cancel);
    next_reply(a, "alpha");
    CHECK(send->IsEnabled());
    BMessage retry = provider_item(window, "beta", false);
    window.MessageReceived(&retry);
    BMessage valid = next_reply(a, "beta");
    window.MessageReceived(&superseded);
    CHECK(!send->IsEnabled());
    CHECK(store.get(a)->model_json == original_a);
    CHECK(persisted_defaults() == 0);
    window.MessageReceived(&valid);
    CHECK(persisted_defaults() == 1);  // the user picked beta
    CHECK(send->IsEnabled());
    const auto saved = nlohmann::json::parse(store.get(a)->model_json);
    CHECK(saved.at("provider_id") == "beta");
    CHECK(saved.at("id") == "listed-model");
    CHECK(store.get(b)->model_json == original_b);

    // A picked provider without a usable model list goes back to the pair the
    // session still uses, and Send works again.
    for (const char* error : {"connection failed (check base_url / network)", ""}) {
        BMessage dead = provider_item(window, "alpha", false);
        window.MessageReceived(&dead);
        BMessage failed = next_reply(a, "alpha", "");
        if (*error) failed.AddString("error", error);
        CHECK(!send->IsEnabled());
        window.MessageReceived(&failed);
        CHECK(send->IsEnabled());
        provider_item(window, "beta", true);
        CHECK(std::string(model->MenuItem()->Label()) == "listed-model");
        next_reply(a, "beta");
        CHECK(stored_pair(store, a) == "beta/listed-model");
    }

    // A session with no stored model takes the first listed one, but that is
    // nobody's choice: the global default stays.
    select_session(window, bare);
    BMessage empty = next_reply(bare, "alpha", "");
    window.MessageReceived(&empty);
    CHECK(!send->IsEnabled());

    // Submitting without a model says why and keeps the text.
    auto* input = dynamic_cast<BTextView*>(window.FindView("input_view"));
    auto* chat = dynamic_cast<BTextView*>(window.FindView("chat_text"));
    CHECK(input && chat);
    input->SetText("hello");
    BMessage submit(MSG_SUBMIT_PROMPT);
    window.MessageReceived(&submit);
    CHECK(std::string(input->Text()) == "hello");
    CHECK(std::string(chat->Text()).find("choose a model first") != std::string::npos);
    CHECK(store.load_messages(bare).empty());

    window.RebuildProviderMenu(cfg.providers);
    BMessage first = next_reply(bare, "alpha");
    window.MessageReceived(&first);
    CHECK(send->IsEnabled());
    CHECK(stored_pair(store, bare) == "alpha/listed-model");
    CHECK(persisted_defaults() == 0);

    // The pair chosen in the setup window is used at once, whether or not the
    // server lists that model, or anything at all.
    window.ApplySetup("beta", "typed-model");
    CHECK(send->IsEnabled());
    CHECK(stored_pair(store, bare) == "beta/typed-model");
    provider_item(window, "beta", true);
    BMessage other = next_reply(bare, "beta");
    window.MessageReceived(&other);
    CHECK(std::string(model->MenuItem()->Label()) == "typed-model");
    window.RebuildProviderMenu(cfg.providers);
    BMessage none = next_reply(bare, "beta", "");
    window.MessageReceived(&none);
    CHECK(send->IsEnabled());
    CHECK(stored_pair(store, bare) == "beta/typed-model");
    return 0;
}
