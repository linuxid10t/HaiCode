// Robo-Buddy Settings controls: the reviewer checkbox, provider menu, and
// model field start from the saved config, and enabling the feature gates
// the pickers. Constructed offscreen; no model fetch is performed.
#include "Messages.h"
#include "SettingsWindow.h"

#include <Application.h>
#include <CheckBox.h>
#include <Menu.h>
#include <MenuField.h>
#include <MenuItem.h>
#include <Window.h>

#include <cstdio>
#include <cstdlib>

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

    std::printf("settings robo-buddy controls: all checks passed\n");
    return 0;
}
