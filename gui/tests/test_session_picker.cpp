#include "MainWindow.h"
#include "Messages.h"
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

static BMessage next_reply(const std::string& sid, const std::string& provider)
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
    reply.AddString("model", "listed-model");
    return reply;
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
    CHECK(!a.empty() && !b.empty());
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
    auto* list = dynamic_cast<BListView*>(window.FindView("session_list"));
    CHECK(list);
    for (int32 i = 0; i < list->CountItems() && window.active_session_id() != a; ++i) {
        list->Select(i);
        BMessage select(MSG_SELECT_SESSION);
        window.MessageReceived(&select);
    }
    CHECK(window.active_session_id() == a);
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
    window.MessageReceived(&valid);
    CHECK(send->IsEnabled());
    const auto saved = nlohmann::json::parse(store.get(a)->model_json);
    CHECK(saved.at("provider_id") == "beta");
    CHECK(saved.at("id") == "listed-model");
    CHECK(store.get(b)->model_json == original_b);
    return 0;
}
