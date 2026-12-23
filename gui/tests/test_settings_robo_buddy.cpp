// Robo-Buddy Settings controls: the reviewer checkbox, provider menu, and
// model field start from the saved config, enabling the feature gates the
// pickers, and the saved reviewer model survives the save round-trip even
// when no model list arrives, the list omits it, or the fetch fails.
#include "Messages.h"
#include "SettingsWindow.h"

#include <Application.h>
#include <Button.h>
#include <CheckBox.h>
#include <Looper.h>
#include <Menu.h>
#include <MenuField.h>
#include <RadioButton.h>
#include <MenuItem.h>
#include <MessageQueue.h>
#include <Messenger.h>
#include <TextControl.h>
#include <Window.h>
#include <kernel/OS.h>

#include <cstdio>
#include <cstdlib>
#include <string>

static void check_at(bool value, int line)
{
    if (!value) {
        std::fprintf(stderr, "settings robo-buddy check failed at line %d\n", line);
        std::exit(1);
    }
}

#define check(value) check_at(value, __LINE__)

static BCheckBox* check_box(BWindow* w, const char* name)
{
    return dynamic_cast<BCheckBox*>(w->FindView(name));
}

static BMenuField* field(BWindow* w, const char* name)
{
    return dynamic_cast<BMenuField*>(w->FindView(name));
}

// Receives the MSG_SETTINGS_SAVED message _Save() posts to its target. A
// BLooper is used only as a message port: it is deliberately NOT Run(),
// because destroying a running BLooper crashes when BApplication::Run() was
// never called (as in this harness). The post lands in the looper's queue
// and the test drains it directly.
class SaveSink : public BLooper {
public:
    SaveSink() : BLooper("save_sink") {}
    // True once a MSG_SETTINGS_SAVED has been queued.
    bool wait()
    {
        for (int i = 0; i < 500; ++i) {
            if (Lock()) {
                BMessage* m = MessageQueue()->FindMessage(MSG_SETTINGS_SAVED, 0);
                Unlock();
                if (m) return true;
            }
            snooze(10 * 1000);
        }
        return false;
    }
    // Hands the queued save message to the caller (ownership transferred).
    BMessage take()
    {
        BMessage out{0u};
        if (Lock()) {
            BMessage* m = MessageQueue()->FindMessage(MSG_SETTINGS_SAVED, 0);
            if (m) {
                MessageQueue()->RemoveMessage(m);
                out = *m;
                delete m;
            }
            Unlock();
        }
        return out;
    }
};

static std::string str(const BMessage& m, const char* name)
{
    const char* s = nullptr;
    return m.FindString(name, &s) == B_OK && s ? std::string(s) : std::string();
}

static bool boolean(const BMessage& m, const char* name)
{
    bool b = false;
    m.FindBool(name, &b);
    return b;
}

// Drive Save and return what the window posted to its target. Without
// app.Run() a BWindow's looper does not dispatch, so — like the other
// scenarios here — deliver the button's own message straight to the window
// from the main thread. MSG_SAVE is file-local to SettingsWindow.cpp, so the
// message is taken from the button. _Save() posts to the sink asynchronously;
// the sink's bounded wait covers that hop.
static BMessage click_save(SettingsWindow& window, SaveSink& sink)
{
    auto* save = dynamic_cast<BButton*>(window.FindView("save"));
    check(save != nullptr && save->Message() != nullptr);
    BMessage click(*save->Message());
    window.MessageReceived(&click);
    check(sink.wait());
    return sink.take();
}

static haicode::AppConfig reviewer_config()
{
    haicode::AppConfig cfg;
    cfg.provider = "worker";
    cfg.model = "worker-model";
    cfg.providers["worker"] = {"worker", "openai", "k", ""};
    cfg.providers["strong"] = {"strong", "anthropic", "k", ""};
    cfg.robo_buddy.enabled = true;
    cfg.robo_buddy.provider = "strong";
    cfg.robo_buddy.model = "big-model";
    return cfg;
}

int main()
{
    BApplication app("application/x-vnd.HaiCode-SettingsRoboBuddyTest");

    haicode::AppConfig config;
    config.provider = "worker";
    config.model = "worker-model";
    config.providers["worker"] = {"worker", "openai", "k", ""};
    config.providers["strong"] = {"strong", "anthropic", "k", ""};
    config.robo_buddy.enabled = true;
    config.robo_buddy.provider = "strong";
    config.robo_buddy.model = "big-model";

    {
        SettingsWindow window(config, BMessenger(&app), "/tmp", false);
        window.Hide();
        auto* enabled = check_box(&window, "rb_enabled");
        auto* provider = field(&window, "rb_provider_field");
        auto* model = field(&window, "rb_model_field");
        check(enabled && provider && model);
        check(enabled->Value() == B_CONTROL_ON);
        // SnapshotMenu populates lazily; materialize the items, then read
        // the marked provider by the id its message carries.
        provider->Menu()->AddDynamicItem(BMenu::B_INITIAL_ADD);
        auto* marked = provider->Menu()->FindMarked();
        const char* marked_provider = nullptr;
        check(marked && marked->Message()
              && marked->Message()->FindString("provider_id", &marked_provider) == B_OK
              && std::string(marked_provider ? marked_provider : "") == "strong");
        // Enabled with a provider marked: both pickers are reachable.
        check(provider->IsEnabled() && model->IsEnabled());
        // The model menu holds the saved id until a fetch replaces it.
        check(model->Menu()->FindMarked() == nullptr
              || std::string(model->Menu()->FindMarked()->Label()).find("big-model") != std::string::npos
              || std::string(model->Menu()->FindMarked()->Label()).find("loading") != std::string::npos);
        // Turning the feature off disables both pickers. The handler reads
        // the checkbox, so flip the value first, then deliver the message the
        // way the window looper would.
        enabled->SetValue(B_CONTROL_OFF);
        {
            BMessage toggle(MSG_RB_ENABLED);
            window.MessageReceived(&toggle);
        }
        check(!provider->IsEnabled() && !model->IsEnabled());
        // Back on re-enables both.
        enabled->SetValue(B_CONTROL_ON);
        {
            BMessage toggle(MSG_RB_ENABLED);
            window.MessageReceived(&toggle);
        }
        check(provider->IsEnabled() && model->IsEnabled());
    }

    // Off by default: checkbox off, pickers disabled, nothing marked.
    {
        haicode::AppConfig off;
        off.provider = "worker";
        off.model = "worker-model";
        off.providers["worker"] = {"worker", "openai", "k", ""};
        SettingsWindow window(off, BMessenger(&app), "/tmp", false);
        window.Hide();
        auto* enabled = check_box(&window, "rb_enabled");
        auto* provider = field(&window, "rb_provider_field");
        check(enabled && enabled->Value() == B_CONTROL_OFF);
        check(!provider->IsEnabled());
        provider->Menu()->AddDynamicItem(BMenu::B_INITIAL_ADD);
        auto* marked = provider->Menu()->FindMarked();
        const char* marked_provider = "unset";
        check(marked && marked->Message()
              && marked->Message()->FindString("provider_id", &marked_provider) == B_OK
              && !*marked_provider);
    }

    // The reported bug: enable, then pick a provider. The model picker must
    // unlock from the provider change alone, without re-toggling the checkbox.
    {
        haicode::AppConfig cfg;
        cfg.provider = "worker";
        cfg.model = "worker-model";
        cfg.providers["worker"] = {"worker", "openai", "k", ""};
        cfg.providers["strong"] = {"strong", "anthropic", "k", ""};
        SettingsWindow window(cfg, BMessenger(&app), "/tmp", false);
        window.Hide();
        auto* enabled = check_box(&window, "rb_enabled");
        auto* provider = field(&window, "rb_provider_field");
        auto* model = field(&window, "rb_model_field");
        check(enabled && provider && model);
        // Off: provider field disabled, model field disabled.
        check(enabled->Value() == B_CONTROL_OFF);
        check(!provider->IsEnabled() && !model->IsEnabled());

        // Enable: provider unlocks, model stays locked until a provider exists.
        enabled->SetValue(B_CONTROL_ON);
        BMessage on(MSG_RB_ENABLED);
        window.MessageReceived(&on);
        check(provider->IsEnabled() && !model->IsEnabled());

        // Pick a provider through the menu's own message so the snapshot
        // revision matches what Publish() issued.
        provider->Menu()->AddDynamicItem(BMenu::B_INITIAL_ADD);
        BMessage* pick = nullptr;
        for (int i = 0; i < provider->Menu()->CountItems(); ++i) {
            auto* item = provider->Menu()->ItemAt(i);
            const char* id = nullptr;
            if (item && item->Message()
                    && item->Message()->FindString("provider_id", &id) == B_OK
                    && std::string(id) == "strong")
                pick = item->Message();
        }
        check(pick != nullptr);
        BMessage selected(*pick);
        window.MessageReceived(&selected);
        check(model->IsEnabled());

        // Back to "(none)" locks the model picker again.
        enabled->SetValue(B_CONTROL_OFF);
        BMessage off(MSG_RB_ENABLED);
        window.MessageReceived(&off);
        check(!provider->IsEnabled() && !model->IsEnabled());
    }

    // ---- Saved reviewer model must survive the Settings round-trip ----
    //
    // Regression 1: open Settings, never receive a reviewer model list
    // (offline, slow provider, or simply no fetch yet), change nothing,
    // Save. Before the fix rb_model_available_ gated the save, so the saved
    // reviewer model was written back as "" and the feature switched off.
    {
        SaveSink sink;
        SettingsWindow window(reviewer_config(), BMessenger(&sink), "/tmp", false);
        window.Hide();
        auto* calls = dynamic_cast<BTextControl*>(window.FindView("rb_calls"));
        check(calls && calls->IsEnabled() && std::string(calls->Text()) == "5");
        calls->SetText("9");
        BMessage saved = click_save(window, sink);
        check(saved.GetInt32("robo_buddy_max_calls_per_turn", 0) == 9);
        check(str(saved, "robo_buddy_provider") == "strong");
        check(str(saved, "robo_buddy_model") == "big-model");
        check(boolean(saved, "robo_buddy_enabled"));
    }

    // Regression 2: the provider's list does not advertise the saved id
    // (Anthropic aliases, lmstudio's loaded-only list). The picker must keep
    // the saved id as a selectable entry instead of swapping to entries[0].
    {
        SaveSink sink;
        SettingsWindow window(reviewer_config(), BMessenger(&sink), "/tmp", false);
        window.Hide();
        BMessage loaded(MSG_RB_MODELS_LOADED);
        loaded.AddString("provider_id", "strong");
        loaded.AddString("model", "other-a");
        loaded.AddString("model", "other-b");
        window.MessageReceived(&loaded);

        auto* model = field(&window, "rb_model_field");
        check(model != nullptr);
        model->Menu()->AddDynamicItem(BMenu::B_INITIAL_ADD);
        auto* marked = model->Menu()->FindMarked();
        check(marked != nullptr);
        const char* marked_id = nullptr;
        check(marked->Message() != nullptr
              && marked->Message()->FindString("model_id", &marked_id) == B_OK
              && std::string(marked_id) == "big-model");
        // The kept entry is real and selectable, and the list is intact.
        check(model->Menu()->CountItems() == 3);
        check(model->Menu()->ItemAt(0)->IsEnabled());

        BMessage saved = click_save(window, sink);
        check(str(saved, "robo_buddy_model") == "big-model");
        check(boolean(saved, "robo_buddy_enabled"));
    }

    // A saved model belongs to its provider, even while the new list is pending.
    for (bool loaded : {false, true}) {
        SaveSink sink;
        SettingsWindow window(reviewer_config(), BMessenger(&sink), "/tmp", false);
        window.Hide();
        auto* providers = field(&window, "rb_provider_field")->Menu();
        providers->AddDynamicItem(BMenu::B_INITIAL_ADD);
        for (int32 i = 0; i < providers->CountItems(); ++i) {
            auto* msg = providers->ItemAt(i)->Message();
            if (msg && str(*msg, "provider_id") == "worker") {
                BMessage pick(*msg);
                window.MessageReceived(&pick);
                break;
            }
        }
        BMessage late(MSG_RB_MODELS_LOADED);
        late.AddString("provider_id", "strong");
        late.AddString("model", "big-model");
        window.MessageReceived(&late);
        if (loaded) {
            BMessage models(MSG_RB_MODELS_LOADED);
            models.AddString("provider_id", "worker");
            models.AddString("model", "worker-model");
            window.MessageReceived(&models);
            auto* menu = field(&window, "rb_model_field")->Menu();
            menu->AddDynamicItem(BMenu::B_INITIAL_ADD);
            check(menu->CountItems() == 1);
            check(menu->FindMarked() && menu->FindMarked()->Message());
            check(str(*menu->FindMarked()->Message(), "model_id") == "worker-model");
        }
        BMessage saved = click_save(window, sink);
        check(str(saved, "robo_buddy_provider") == "worker");
        check(str(saved, "robo_buddy_model") == (loaded ? "worker-model" : ""));
        check(boolean(saved, "robo_buddy_enabled") == loaded);
    }

    // Regression 3: the fetch fails outright. The saved model is still the
    // user's choice and must be written back unchanged.
    {
        SaveSink sink;
        SettingsWindow window(reviewer_config(), BMessenger(&sink), "/tmp", false);
        window.Hide();
        BMessage failed(MSG_RB_MODELS_LOADED);
        failed.AddString("provider_id", "strong");
        failed.AddString("error", "network down");
        window.MessageReceived(&failed);

        auto* model = field(&window, "rb_model_field");
        check(model != nullptr);
        model->Menu()->AddDynamicItem(BMenu::B_INITIAL_ADD);
        auto* marked = model->Menu()->FindMarked();
        // The menu shows the failure, but the selection id is untouched.
        check(marked != nullptr && marked->IsMarked());
        check(std::string(marked->Label()).find("fetch failed") != std::string::npos);

        BMessage saved = click_save(window, sink);
        check(str(saved, "robo_buddy_model") == "big-model");
        check(str(saved, "robo_buddy_provider") == "strong");
        check(boolean(saved, "robo_buddy_enabled"));
    }

    // Turning the checkbox off still clears the pair on save, whatever the
    // pickers hold: sticky must not mean "impossible to disable".
    {
        SaveSink sink;
        SettingsWindow window(reviewer_config(), BMessenger(&sink), "/tmp", false);
        window.Hide();
        auto* enabled = check_box(&window, "rb_enabled");
        check(enabled != nullptr);
        enabled->SetValue(B_CONTROL_OFF);
        BMessage off(MSG_RB_ENABLED);
        window.MessageReceived(&off);

        BMessage saved = click_save(window, sink);
        check(!boolean(saved, "robo_buddy_enabled"));
        check(str(saved, "robo_buddy_provider").empty());
        check(str(saved, "robo_buddy_model").empty());
    }

    // Empty saved model + successful fetch: like the primary picker, the
    // first advertised id is auto-selected (visible in the picker before
    // Save). This pins that behaviour deliberately — the sticky id is
    // "never a placeholder", not "only ever an explicit pick".
    {
        SaveSink sink;
        haicode::AppConfig cfg = reviewer_config();
        cfg.robo_buddy.model = "";
        SettingsWindow window(cfg, BMessenger(&sink), "/tmp", false);
        window.Hide();
        BMessage loaded(MSG_RB_MODELS_LOADED);
        loaded.AddString("provider_id", "strong");
        loaded.AddString("model", "advertised-a");
        loaded.AddString("model", "advertised-b");
        window.MessageReceived(&loaded);

        BMessage saved = click_save(window, sink);
        check(str(saved, "robo_buddy_model") == "advertised-a");
        check(str(saved, "robo_buddy_provider") == "strong");
        check(boolean(saved, "robo_buddy_enabled"));
    }

    // Internal names must never surface in the picker. An unpublished
    // SnapshotMenu shows its own name ("rb_model") as the field label and as
    // the marked popup item; with the feature off the field must read
    // "(off)" instead, both in the field and when the popup is opened.
    {
        SaveSink sink;
        haicode::AppConfig cfg = reviewer_config();
        cfg.robo_buddy.enabled = false;
        SettingsWindow window(cfg, BMessenger(&sink), "/tmp", false);
        window.Hide();
        auto* model = field(&window, "rb_model_field");
        check(model != nullptr);
        check(model->MenuItem() != nullptr);
        check(std::string(model->MenuItem()->Label()) != "rb_model");
        check(std::string(model->MenuItem()->Label()).find("off") != std::string::npos);
        model->Menu()->AddDynamicItem(BMenu::B_INITIAL_ADD);
        for (int32 i = 0; i < model->Menu()->CountItems(); ++i)
            check(std::string(model->Menu()->ItemAt(i)->Label()) != "rb_model");
        // Disabled with a saved provider: still no fetch, so Save keeps the
        // pair empty (the checkbox, not the saved provider, gates it).
        BMessage saved = click_save(window, sink);
        check(!boolean(saved, "robo_buddy_enabled"));
    }

    // Effort radios + level popup reach the save message, and the preference
    // persists even with the feature off (it is a standing choice).
    {
        SaveSink sink;
        haicode::AppConfig cfg = reviewer_config();
        cfg.robo_buddy.enabled = false;
        SettingsWindow window(cfg, BMessenger(&sink), "/tmp", false);
        window.Hide();
        auto* agent = dynamic_cast<BRadioButton*>(window.FindView("rb_effort_agent"));
        check(agent != nullptr);
        agent->SetValue(B_CONTROL_ON);
        BMessage saved = click_save(window, sink);
        check(str(saved, "robo_buddy_effort_mode") == "agent");
        check(!saved.HasString("robo_buddy_effort"));
        check(!boolean(saved, "robo_buddy_enabled"));
    }
    {
        SaveSink sink;
        SettingsWindow window(reviewer_config(), BMessenger(&sink), "/tmp", false);
        window.Hide();
        auto* user = dynamic_cast<BRadioButton*>(window.FindView("rb_effort_user"));
        check(user != nullptr);
        user->SetValue(B_CONTROL_ON);
        auto* field_menu = field(&window, "rb_effort_field");
        check(field_menu != nullptr);
        // Items carry the main window's display labels; the saved value must
        // still be the wire id.
        auto* item = field_menu->Menu()->FindItem("XHigh");
        check(item && item->Message());
        BMessage pick(*item->Message());
        window.MessageReceived(&pick);
        BMessage saved = click_save(window, sink);
        check(str(saved, "robo_buddy_effort_mode") == "user");
        check(str(saved, "robo_buddy_effort") == "xhigh");
    }

    std::printf("settings robo-buddy controls: all checks passed\n");
    return 0;
}
