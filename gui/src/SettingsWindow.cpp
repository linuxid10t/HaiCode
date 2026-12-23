#include "SettingsWindow.h"
#include "Messages.h"
#include "ModelMenuField.h"

#include <Alert.h>
#include <Application.h>
#include <Button.h>
#include <CheckBox.h>
#include <GroupView.h>
#include <LayoutBuilder.h>
#include <ListView.h>
#include <MenuField.h>
#include <MenuItem.h>
#include <PopUpMenu.h>
#include <RadioButton.h>
#include <ScrollView.h>
#include <SeparatorView.h>
#include <StringItem.h>
#include <StringView.h>
#include <TabView.h>
#include <TextControl.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <nlohmann/json.hpp>

#include <haicode/model_info.h>
#include <haicode/robo_buddy.h>
#include <haicode/skills.h>
#include <haicode/codex_auth.h>

#include <Catalog.h>

#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "SettingsWindow"

// ---------------------------------------------------------------------------
// ProviderEditWindow
// ---------------------------------------------------------------------------

// Type dropdown selection changed (ProviderEditWindow-internal).
static const uint32 MSG_PROVIDER_TYPE_CHANGED = 'PTch';

ProviderEditWindow::ProviderEditWindow(BMessenger target,
                                       const std::string& editing_id,
                                       const std::string& type,
                                       const std::string& api_key,
                                       const std::string& base_url)
    : BWindow(BRect(0, 0, 460, 280),
              editing_id.empty() ? "Add Provider" : ("Edit Provider: " + editing_id).c_str(),
              B_TITLED_WINDOW,
              B_NOT_RESIZABLE | B_AUTO_UPDATE_SIZE_LIMITS | B_CLOSE_ON_ESCAPE)
    , target_(target)
    , editing_(!editing_id.empty())
    , existing_key_(api_key)
{
    auto* id_field = new BTextControl("id", B_TRANSLATE("Provider id:") , editing_id.c_str(), nullptr);
    if (editing_) id_field->SetEnabled(false);

    // Key field starts empty. When editing a provider that already has a key,
    // show a hint so the user knows an empty field means "keep existing".
    // Mask typing so the key isn't shown in cleartext.
    auto* key_field = new BTextControl("api_key", B_TRANSLATE("API key:") , "", nullptr);
    key_field->TextView()->HideTyping(true);

    auto* url_field = new BTextControl("base_url", B_TRANSLATE("Base URL (optional):") , base_url.c_str(), nullptr);

    // Provider type selector: a dropdown covering all supported server kinds.
    // Unknown/legacy types fall back to "openai" (the generic OpenAI-compatible
    // path); the recognized new types map to flavored providers with context
    // discovery. Items carry their type value so MessageReceived can toggle
    // type-specific controls (chatgpt sign-in vs key/url fields).
    auto* type_menu = new BPopUpMenu("type_menu");
    struct TypeEntry { const char* label; const char* value; };
    static const TypeEntry kTypes[] = {
        {"Anthropic",              "anthropic"},
        {"OpenAI-compatible",      "openai"},
        {"ChatGPT (Experimental)", "chatgpt"},
        {"Ollama",                 "ollama"},
        {"vLLM",                   "vllm"},
        {"OpenRouter",             "openrouter"},
        {"LM Studio",              "lmstudio"},
        {"llama.cpp",              "llamacpp"},
    };
    std::string current_type = type.empty() ? "openai" : type;
    BMenuItem* mark_item = nullptr;
    for (auto& t : kTypes) {
        auto* msg = new BMessage(MSG_PROVIDER_TYPE_CHANGED);
        msg->AddString("type", t.value);
        auto* item = new BMenuItem(t.label, msg);
        type_menu->AddItem(item);
        if (current_type == t.value)
            mark_item = item;
    }
    if (!mark_item)
        mark_item = type_menu->ItemAt(1);  // default: OpenAI-compatible
    mark_item->SetMarked(true);
    auto* type_field = new BMenuField("type_field", B_TRANSLATE("Type:") , type_menu);

    float label_w = 130.0f;
    id_field->SetDivider(label_w);
    key_field->SetDivider(label_w);
    url_field->SetDivider(label_w);
    type_field->SetDivider(label_w);

    BStringView* key_hint = nullptr;
    if (editing_ && !existing_key_.empty()) {
        key_hint = new BStringView("key_hint", B_TRANSLATE("(key already set — leave blank to keep, or enter a new one)") );
    }

    // ChatGPT (chatgpt type) controls: sign-in button + status line, shown
    // instead of the key/url fields (OAuth credentials live in the codex_auth
    // token store, not the provider config). Max width must be unlimited:
    // BButton/BStringView max out at their preferred width (~200px here),
    // which would cap the whole vertical group and collapse the window.
    oauth_btn_ = new BButton("oauth", B_TRANSLATE("Sign in with ChatGPT…") ,
                             new BMessage(MSG_OAUTH_LOGIN));
    oauth_btn_->SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, B_SIZE_UNSET));
    oauth_status_ = new BStringView("oauth_status", B_TRANSLATE("") );
    oauth_status_->SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, B_SIZE_UNSET));
    if (haicode::codex_auth_signed_in()) {
        oauth_status_->SetText("Already signed in — click to sign in again");
    } else {
        oauth_status_->SetText("Not signed in");
    }
    oauth_note_ = new BStringView("oauth_note",
        "Experimental: uses the Codex CLI backend; unofficial, may break or "
        "violate the ChatGPT terms of service.");
    oauth_note_->SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, B_SIZE_UNSET));

    auto* ok_btn = new BButton("ok", B_TRANSLATE("OK") , new BMessage(MSG_PROVIDER_DIALOG_DONE));
    ok_btn->MakeDefault(true);
    auto* cancel_btn = new BButton("cancel", B_TRANSLATE("Cancel") ,
                                   new BMessage(B_QUIT_REQUESTED));

    auto layout = BLayoutBuilder::Group<>(this, B_VERTICAL, B_USE_DEFAULT_SPACING)
        .SetInsets(B_USE_WINDOW_INSETS)
        .Add(id_field)
        .Add(key_field);
    if (key_hint)
        layout.Add(key_hint);
    layout.Add(url_field)
        .Add(type_field)
        .Add(oauth_btn_)
        .Add(oauth_status_)
        .Add(oauth_note_)
        .AddGlue()
        .AddGroup(B_HORIZONTAL)
            .AddGlue()
            .Add(cancel_btn)
            .Add(ok_btn)
        .End()
    .End();

    _UpdateTypeSpecificUI();
    CenterOnScreen();
}

void
ProviderEditWindow::_UpdateTypeSpecificUI()
{
    BMenuField* type_field = dynamic_cast<BMenuField*>(FindView("type_field"));
    const char* type_s = "openai";
    if (type_field && type_field->Menu()) {
        BMenuItem* marked = type_field->Menu()->FindMarked();
        if (marked && marked->Message())
            marked->Message()->FindString("type", &type_s);
    }
    bool chatgpt = (std::string(type_s) == "chatgpt");

    // Edge-triggered on last-applied state: Hide()/Show() nest (hide count)
    // and IsHidden() reports true for every child before the window is
    // shown, so it cannot be used as the "currently visible" test here.
    bool want_oauth = chatgpt;
    bool want_key   = !chatgpt;
    if (want_oauth != oauth_rows_visible_) {
        if (want_oauth) {
            oauth_btn_->Show();
            oauth_status_->Show();
            if (oauth_note_) oauth_note_->Show();
        } else {
            oauth_btn_->Hide();
            oauth_status_->Hide();
            if (oauth_note_) oauth_note_->Hide();
        }
        oauth_rows_visible_ = want_oauth;
    }
    if (want_key != key_rows_visible_) {
        if (BView* v = FindView("api_key"))
            want_key ? v->Show() : v->Hide();
        if (BView* v = FindView("base_url"))
            want_key ? v->Show() : v->Hide();
        if (BView* v = FindView("key_hint"))
            want_key ? v->Show() : v->Hide();
        key_rows_visible_ = want_key;
    }
}

void
ProviderEditWindow::MessageReceived(BMessage* msg)
{
    switch (msg->what) {
        case MSG_PROVIDER_DIALOG_DONE:
            _Done();
            break;
        case MSG_PROVIDER_TYPE_CHANGED:
            _UpdateTypeSpecificUI();
            break;
        case MSG_OAUTH_LOGIN: {
            if (!oauth_btn_ || !oauth_btn_->IsEnabled())
                break;
            oauth_btn_->SetEnabled(false);
            oauth_status_->SetText(
                "Waiting for sign-in in your browser\xe2\x80\xa6");
            // codex_run_browser_login blocks for up to ~5 min; run it on a
            // detached thread and post the result back via BMessenger (safe
            // even if this window is closed before it completes — delivery
            // simply fails silently).
            BMessenger me(this);
            std::thread([me]() {
                haicode::CodexAuth auth;
                std::string err;
                bool ok = haicode::codex_run_browser_login(auth, err);
                BMessage reply(MSG_OAUTH_RESULT);
                reply.AddBool("ok", ok);
                if (ok)
                    reply.AddString("account_id", auth.account_id.c_str());
                else
                    reply.AddString("error", err.c_str());
                me.SendMessage(&reply);
            }).detach();
            break;
        }
        case MSG_OAUTH_RESULT: {
            oauth_btn_->SetEnabled(true);
            bool ok = false;
            msg->FindBool("ok", &ok);
            if (ok) {
                const char* acct = nullptr;
                msg->FindString("account_id", &acct);
                std::string status = "Signed in";
                if (acct && *acct) status += " — account " + std::string(acct);
                oauth_status_->SetText(status.c_str());
            } else {
                const char* err = nullptr;
                msg->FindString("error", &err);
                std::string status = "Sign-in failed";
                if (err && *err) status += std::string(": ") + err;
                oauth_status_->SetText(status.c_str());
            }
            break;
        }
        case B_QUIT_REQUESTED:
            Quit();
            break;
        default:
            BWindow::MessageReceived(msg);
    }
}

void
ProviderEditWindow::_Done()
{
    BTextControl* id_field  = dynamic_cast<BTextControl*>(FindView("id"));
    BTextControl* key_field = dynamic_cast<BTextControl*>(FindView("api_key"));
    BTextControl* url_field = dynamic_cast<BTextControl*>(FindView("base_url"));
    BMenuField* type_field  = dynamic_cast<BMenuField*>(FindView("type_field"));

    std::string id = id_field ? id_field->Text() : "";
    if (id.empty()) {
        // No id entered; just keep the dialog open.
        return;
    }

    // When editing, an empty key field means "keep the existing key" rather
    // than "blank it out". This is the safety fix for the disappearing-key bug.
    std::string key = key_field ? key_field->Text() : "";
    if (editing_ && key.empty())
        key = existing_key_;

    // Read the selected type from the marked item's message (each item
    // carries its type value — see the kTypes table in the constructor).
    std::string selected_type = "openai";
    if (type_field && type_field->Menu()) {
        BMenuItem* marked = type_field->Menu()->FindMarked();
        if (marked && marked->Message()) {
            const char* t = nullptr;
            if (marked->Message()->FindString("type", &t) == B_OK && t && *t)
                selected_type = t;
        }
    }

    BMessage done(MSG_PROVIDER_DIALOG_DONE);
    done.AddString("id", id.c_str());
    done.AddString("api_key", key.c_str());
    done.AddString("base_url", url_field ? url_field->Text() : "");
    done.AddString("type", selected_type.c_str());
    done.AddBool("editing", editing_);
    target_.SendMessage(&done);
    Quit();
}

// ---------------------------------------------------------------------------
// SettingsWindow
// ---------------------------------------------------------------------------

static const uint32 MSG_SAVE   = 'SAVs';
static const uint32 MSG_CANCEL = 'CANs';
static const uint32 MSG_MODEL_CHANGED = 'MODc';  // model dropdown selection changed

SettingsWindow::SettingsWindow(const haicode::AppConfig& config,
                               BMessenger target,
                               const std::string& project_dir,
                               bool start_new_session)
    : BWindow(BRect(0, 0, 560, 400),
              B_TRANSLATE("Preferences"),
              B_TITLED_WINDOW,
              B_AUTO_UPDATE_SIZE_LIMITS | B_CLOSE_ON_ESCAPE)
    , config_(config)
    , project_dir_(project_dir)
    , target_(target)
{
    // ---- Providers tab ----
    list_ = new BListView("providers_list", B_SINGLE_SELECTION_LIST);
    list_->SetSelectionMessage(new BMessage(MSG_LIST_SEL));
    list_->SetExplicitMinSize(BSize(480, 140));
    auto* scroll = new BScrollView("providers_scroll", list_,
                                   0, false, true, B_FANCY_BORDER);

    empty_hint_ = new BStringView("hint", B_TRANSLATE("No providers configured. Click Add to create one.") );

    auto* add_btn    = new BButton("add", B_TRANSLATE("Add") ,    new BMessage(MSG_PROVIDER_ADD));
    auto* edit_btn   = new BButton("edit", B_TRANSLATE("Edit") ,   new BMessage(MSG_PROVIDER_EDIT));
    auto* remove_btn = new BButton("remove", B_TRANSLATE("Remove") , new BMessage(MSG_PROVIDER_REMOVE));
    // Reopens the guided first-run flow (test connection, pick a model).
    // The app owns the setup window, so the button targets it directly.
    auto* setup_btn  = new BButton("setup", B_TRANSLATE("Run setup…") , new BMessage(MSG_SHOW_SETUP));
    setup_btn->SetTarget(target_);
    edit_btn->SetEnabled(false);
    remove_btn->SetEnabled(false);

    auto* providers_tab = new BGroupView(B_VERTICAL, B_USE_DEFAULT_SPACING);
    BLayoutBuilder::Group<>(providers_tab)
        .SetInsets(B_USE_DEFAULT_SPACING)
        .Add(scroll)
        .Add(empty_hint_)
        .AddGroup(B_HORIZONTAL)
            .Add(add_btn)
            .Add(edit_btn)
            .Add(remove_btn)
            .Add(setup_btn)
            .AddGlue()
        .End();

    // ---- General tab ----
    float label_w = 120.0f;

    selected_provider_ = config_.provider;
    selected_model_ = config_.model;
    selected_fb_provider_ = config_.vision_fallback_provider;
    selected_fb_model_ = config_.vision_fallback_model;
    selected_rb_provider_ = config_.robo_buddy.provider;
    selected_rb_model_ = config_.robo_buddy.model;
    provider_menu_ = new SnapshotMenu("provider");
    provider_field_ = new BMenuField("provider_field", B_TRANSLATE("Default provider:") ,
                                     provider_menu_);
    model_menu_ = new SnapshotMenu("model");
    model_field_ = new ModelMenuField("model_field", "Default model:",
                                      model_menu_, MSG_MODEL_REFRESH);

    // Context-window override for the selected model. Pre-filled from
    // config_.model_contexts (exact match on config_.model); updated when the
    // model dropdown selection changes. Empty means "use built-in default".
    context_field_ = new BTextControl("ctx", B_TRANSLATE("Context size (tokens):") ,
                                      "", nullptr);
    context_field_->SetDivider(label_w);
    {
        std::string model_for_ctx = config_.model;
        auto mcit = config_.model_contexts.find(model_for_ctx);
        if (mcit != config_.model_contexts.end() && mcit->second > 0) {
            char buf[16];
            snprintf(buf, sizeof(buf), "%d", mcit->second);
            context_field_->SetText(buf);
        } else {
            int builtin = haicode::get_context_window(config_.provider,
                                                      model_for_ctx,
                                                      config_.model_contexts);
            if (builtin > 0) {
                char buf[16];
                snprintf(buf, sizeof(buf), "%d", builtin);
                context_field_->SetText(buf);
            }
        }
    }

    startup_menu_ = new BPopUpMenu("startup_session");
    startup_menu_->SetRadioMode(true);
    startup_menu_->SetLabelFromMarked(true);
    startup_menu_->AddItem(new BMenuItem( B_TRANSLATE("Resume last session") , nullptr));
    startup_menu_->AddItem(new BMenuItem( B_TRANSLATE("Start a new session") , nullptr));
    startup_menu_->ItemAt(start_new_session ? 1 : 0)->SetMarked(true);
    auto* startup_field = new BMenuField("startup_session_field", B_TRANSLATE("On startup:") , startup_menu_);

    bool mode_is_plan = (config_.default_mode != "build");
    mode_plan_radio_  = new BRadioButton("mode_plan", B_TRANSLATE("Plan mode (default)") , nullptr);
    mode_build_radio_ = new BRadioButton("mode_build", B_TRANSLATE("Build mode") , nullptr);
    (mode_is_plan ? mode_plan_radio_ : mode_build_radio_)->SetValue(B_CONTROL_ON);

    // Thinking-block display: radio dropdown over the three modes; each
    // item's message carries the value (read at save time via
    // _MarkedThinkingDisplay()). Initial marking follows config_.
    thinking_menu_ = new BPopUpMenu("thinking_menu");
    thinking_menu_->SetRadioMode(true);
    thinking_menu_->SetLabelFromMarked(true);
    struct ThinkingEntry { const char* label; const char* value; };
    static const ThinkingEntry kThinkingChoices[] = {
        {"Off",               "off"},
        {"On",                "on"},
        {"On While Thinking", "on_while_thinking"},
    };
    BMenuItem* thinking_marked = nullptr;
    for (auto& e : kThinkingChoices) {
        auto* item = new BMenuItem(e.label, new BMessage());
        item->Message()->AddString("thinking_display", e.value);
        thinking_menu_->AddItem(item);
        if (std::string(e.value) == config_.thinking_display) thinking_marked = item;
    }
    if (!thinking_marked) thinking_marked = thinking_menu_->ItemAt(0);
    thinking_marked->SetMarked(true);
    thinking_field_ = new BMenuField("thinking_field", B_TRANSLATE("Thinking display:") ,
                                     thinking_menu_);

    // Per-result tool output limits (global-only "tool_output" key). A text
    // tool result over either limit is cut from the middle with the full
    // output saved to a file; blank fields keep the defaults (2000 lines /
    // 51200 bytes). Values are clamped on the library side.
    char lines_buf[16], bytes_buf[16];
    snprintf(lines_buf, sizeof(lines_buf), "%d", config_.tool_output_max_lines);
    snprintf(bytes_buf, sizeof(bytes_buf), "%d", config_.tool_output_max_bytes);
    tool_out_lines_field_ = new BTextControl("tool_out_lines",
        B_TRANSLATE("Tool output max lines:"), lines_buf, nullptr);
    tool_out_lines_field_->SetDivider(label_w);
    tool_out_bytes_field_ = new BTextControl("tool_out_bytes",
        B_TRANSLATE("Tool output max bytes:"), bytes_buf, nullptr);
    tool_out_bytes_field_->SetDivider(label_w);

    // Vision override for the selected model: Auto (table + fail-closed),
    // Yes/No (explicit override stored in config "vision"). Initial marking
    // follows config_.model_vision for config_.model; _RefreshVisionMenu()
    // re-syncs when the model dropdown selection changes.
    vision_menu_ = new BPopUpMenu("vision_menu");
    vision_menu_->SetRadioMode(true);
    vision_menu_->SetLabelFromMarked(true);
    struct VisionEntry { const char* label; const char* value; };
    static const VisionEntry kVisionChoices[] = {
        {"Auto (detect)", "auto"},
        {"Yes",           "yes"},
        {"No",            "no"},
    };
    std::string initial_vision = "auto";
    auto vit = config_.model_vision.find(config_.model);
    if (vit != config_.model_vision.end()) initial_vision = vit->second ? "yes" : "no";
    BMenuItem* vision_marked = nullptr;
    for (auto& e : kVisionChoices) {
        auto* item = new BMenuItem(e.label, new BMessage());
        item->Message()->AddString("vision", e.value);
        vision_menu_->AddItem(item);
        if (std::string(e.value) == initial_vision) vision_marked = item;
    }
    if (!vision_marked) vision_marked = vision_menu_->ItemAt(0);
    vision_marked->SetMarked(true);
    vision_field_ = new BMenuField("vision_field", B_TRANSLATE("Vision:") , vision_menu_);

    // Vision fallback pair: a vision-capable (provider, model) that describes
    // images for text-only primaries. Leading "(none)" item = feature off.
    fb_provider_menu_ = new SnapshotMenu("fb_provider");
    fb_provider_field_ = new BMenuField("fb_provider_field", B_TRANSLATE("Vision fallback provider:") , fb_provider_menu_);
    fb_model_menu_ = new SnapshotMenu("fb_model");
    fb_model_field_ = new ModelMenuField("fb_model_field",
                                         "Vision fallback model:",
                                         fb_model_menu_, MSG_FB_MODEL_REFRESH);

    // Robo-Buddy reviewer pair: the stronger model that answers the worker's
    // focused `request_review` questions. Opt-in; "(none)" provider = off.
    rb_enabled_check_ = new BCheckBox("rb_enabled",
        B_TRANSLATE("Enable Robo-Buddy reviewer"),
        new BMessage(MSG_RB_ENABLED));
    rb_enabled_check_->SetValue(config_.robo_buddy.enabled ? B_CONTROL_ON : B_CONTROL_OFF);
    rb_was_on_ = config_.robo_buddy.enabled;
    rb_calls_field_ = new BTextControl("rb_calls", B_TRANSLATE("Max calls per turn:"),
        std::to_string(config_.robo_buddy.max_calls_per_turn).c_str(), nullptr);
    rb_calls_field_->SetDivider(label_w);
    rb_calls_field_->SetToolTip(B_TRANSLATE("Includes the initial review and all follow-ups."));
    rb_provider_menu_ = new SnapshotMenu("rb_provider");
    rb_provider_field_ = new BMenuField("rb_provider_field", B_TRANSLATE("Reviewer provider:") , rb_provider_menu_);
    rb_model_menu_ = new SnapshotMenu("rb_model");
    rb_model_field_ = new ModelMenuField("rb_model_field",
                                         "Reviewer model:",
                                         rb_model_menu_, MSG_RB_MODEL_REFRESH);
    // Effort: three exclusive radios (Default / User / Agent) plus a level
    // popup that only the User radio enables. Same level vocabulary as the
    // session effort menu so the two never diverge in what they accept.
    {
        auto radio = [&](const char* name, const char* label, uint32 what, const char* mode) {
            auto* msg = new BMessage(what);
            msg->AddString("mode", mode);
            auto* r = new BRadioButton(name, label, msg);
            r->SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, B_SIZE_UNSET));
            return r;
        };
        rb_effort_default_radio_ = radio("rb_effort_default", "Model default",
                                         MSG_RB_EFFORT_MODE, "default");
        rb_effort_user_radio_    = radio("rb_effort_user",    "User selectable",
                                         MSG_RB_EFFORT_MODE, "user");
        rb_effort_agent_radio_   = radio("rb_effort_agent",   "Let the agent decide",
                                         MSG_RB_EFFORT_MODE, "agent");
        using EM = haicode::RoboBuddyConfig::EffortMode;
        switch (config_.robo_buddy.effort_mode) {
        case EM::User:  rb_effort_user_radio_->SetValue(B_CONTROL_ON); break;
        case EM::Agent: rb_effort_agent_radio_->SetValue(B_CONTROL_ON); break;
        default:        rb_effort_default_radio_->SetValue(B_CONTROL_ON); break;
        }
        rb_effort_menu_ = new BPopUpMenu("rb_effort", true, false);
        rb_effort_menu_->SetRadioMode(true);
        rb_effort_menu_->SetLabelFromMarked(true);
        // Same labels as MainWindow's effort menu (Off/Low/Medium/High/XHigh/
        // Max), minus "Default" — that is what the Model-default radio is
        // for. The wire id rides on each item's message so the saved value
        // stays "xhigh", not the label.
        rb_effort_preference_ = config_.robo_buddy.effort;
        std::string want_level = haicode::review_effort_level_is_known(rb_effort_preference_)
                                     ? rb_effort_preference_ : "high";
        const struct { const char* label; const char* id; } kLevels[] = {
            {"Off", "off"}, {"Minimal", "minimal"}, {"Low", "low"},
            {"Medium", "medium"}, {"High", "high"}, {"XHigh", "xhigh"}, {"Max", "max"},
        };
        for (const auto& lv : kLevels) {
            auto* msg = new BMessage(MSG_RB_EFFORT_LEVEL);
            msg->AddString("level", lv.id);
            auto* item = new BMenuItem(lv.label, msg);
            rb_effort_menu_->AddItem(item);
            if (want_level == lv.id) item->SetMarked(true);
        }
        rb_effort_field_ = new BMenuField("rb_effort_field", "", rb_effort_menu_);
    }
    _RebuildProviderMenus();

    auto* general_tab = new BGroupView(B_VERTICAL, B_USE_DEFAULT_SPACING);
    BLayoutBuilder::Group<>(general_tab)
        .SetInsets(B_USE_DEFAULT_SPACING)
        .Add(provider_field_)
        .Add(model_field_)
        .Add(context_field_)
        .Add(new BStringView("ctx_hint",
            "(context window in tokens; sets/overrides the limit for this model)"
            "\nLeave blank to use the built-in default for known models."))
        .Add(vision_field_)
        .Add(new BStringView("vision_hint",
            "(enables the screenshot tool for image-capable models"
            " not in the built-in table)"))
        .Add(fb_provider_field_)
        .Add(fb_model_field_)
        .Add(new BStringView("fb_hint",
            "(when the default model is text-only, this vision-capable pair"
            " describes images for it; (none) disables)"))
        .Add(new BSeparatorView(B_HORIZONTAL))
        .Add(new BStringView("mode_label", B_TRANSLATE("New Session Work Mode:") ))
        .AddGroup(B_VERTICAL)
            .Add(mode_plan_radio_)
            .Add(mode_build_radio_)
        .End()
        .Add(new BStringView("mode_hint",
            "New sessions remember Chat or Work from the open session."
            "\nThis setting chooses the starting mode for Work sessions."))
        .Add(new BSeparatorView(B_HORIZONTAL))
        .Add(startup_field)
        .Add(thinking_field_)
        .AddGlue();

    // ---- Tools tab ----
    build_cmd_field_ = new BTextControl("build_command", B_TRANSLATE("Build command:") ,
                                        config_.build_command.c_str(), nullptr);
    build_cmd_field_->SetDivider(label_w);

    bool ws_ddg_lite = (config_.web_search_engine != "ddg_html"
                        && config_.web_search_engine != "exa"
                        && config_.web_search_engine != "zai");

    // Engine selector: dropdown instead of a radio group. Each item carries
    // the engine id in its message; save reads it from the marked item's
    // message, never the label. Engines that need an API key reveal a masked
    // key field when selected.
    ws_engine_menu_ = new BPopUpMenu("ws_engine_menu");
    ws_engine_menu_->SetRadioMode(true);
    ws_engine_menu_->SetLabelFromMarked(true);
    struct WSEntry { const char* label; const char* value; };
    static const WSEntry kWSEngines[] = {
        {"DuckDuckGo Lite", "ddg_lite"},
        {"DuckDuckGo HTML", "ddg_html"},
        {"Exa",             "exa"},
        {"Z.AI",            "zai"},
    };
    BMenuItem* ws_marked = nullptr;
    for (auto& e : kWSEngines) {
        auto* item = new BMenuItem(e.label,
                                   new BMessage(MSG_WS_ENGINE_SELECTED));
        item->Message()->AddString("engine", e.value);
        ws_engine_menu_->AddItem(item);
        if ((ws_ddg_lite && std::string(e.value) == "ddg_lite")
            || std::string(e.value) == config_.web_search_engine)
            ws_marked = item;
    }
    if (!ws_marked) ws_marked = ws_engine_menu_->ItemAt(0);
    ws_marked->SetMarked(true);
    ws_engine_field_ = new BMenuField("ws_engine_field", B_TRANSLATE("Search engine:") ,
                                      ws_engine_menu_);

    // Key field starts empty and masked; hidden entirely for keyless engines.
    // Same keep-if-empty save semantics as the provider editor, with the
    // stored key swapped per engine in _RememberKeyForEngine().
    ws_key_field_ = new BTextControl("ws_key", B_TRANSLATE("API key:") , "", nullptr);
    ws_key_field_->TextView()->HideTyping(true);
    ws_key_field_->SetDivider(130.0f);

    // Same hint as the provider editor: tells the user a key is stored even
    // though the masked field looks empty. Toggled in
    // _UpdateKeyFieldVisibility().
    ws_key_hint_ = new BStringView("ws_key_hint", B_TRANSLATE("(key already set — leave blank to keep, or enter a new one)") );

    char maxbuf[16];
    snprintf(maxbuf, sizeof(maxbuf), "%d", config_.web_search_max_results);
    ws_max_field_ = new BTextControl("ws_max", B_TRANSLATE("Max results:") ,
                                     maxbuf, nullptr);
    ws_max_field_->SetDivider(label_w);

    auto* tools_tab = new BGroupView(B_VERTICAL, B_USE_DEFAULT_SPACING);
    BLayoutBuilder::Group<>(tools_tab)
        .SetInsets(B_USE_DEFAULT_SPACING)
        .Add(build_cmd_field_)
        .Add(new BStringView("bc_hint", B_TRANSLATE("(run after each successful write/edit; non-zero exit shows errors to the model)") ))
        .Add(new BSeparatorView(B_HORIZONTAL))
        .Add(ws_engine_field_)
        .Add(ws_key_field_)
        .Add(ws_key_hint_)
        .Add(ws_max_field_)
        .Add(new BSeparatorView(B_HORIZONTAL))
        .Add(tool_out_lines_field_)
        .Add(tool_out_bytes_field_)
        .Add(new BSeparatorView(B_HORIZONTAL))
        .Add(new BStringView("rb_label", B_TRANSLATE("Robo-Buddy reviewer:") ))
        .Add(rb_enabled_check_)
        .Add(rb_provider_field_)
        .Add(rb_model_field_)
        .Add(rb_calls_field_)
        .Add(new BStringView("rb_effort_label", B_TRANSLATE("Reviewer reasoning effort:") ))
        .Add(rb_effort_default_radio_)
        .Add(rb_effort_agent_radio_)
        // "User selectable" last, so the level popup that belongs to it sits
        // directly beneath it rather than orphaned below the group. The
        // popup is indented to read as that radio's subordinate control.
        .Add(rb_effort_user_radio_)
        .AddGroup(B_HORIZONTAL)
            .AddStrut(22.f)
            .Add(rb_effort_field_)
        .End()
        .AddGlue();

    // Initialize per-engine stored key + visibility for the marked engine.
    ws_current_engine_ = _MarkedWSEngine();
    if (ws_current_engine_.empty()) ws_current_engine_ = "ddg_lite";
    _RememberKeyForEngine(ws_current_engine_.c_str());
    _UpdateKeyFieldVisibility();

    // ---- Skills tab ----
    // Default-enabled skills for new sessions. Same discovery as the
    // engine's (list_skills: global + project dirs, project shadows).
    // Checkboxes live in a scrollable content view with a bounded height
    // so large packs don't grow the Preferences window.
    {
        auto* content = new BGroupView(B_VERTICAL, B_USE_DEFAULT_SPACING);
        BLayoutBuilder::Group<>(content)
            .SetInsets(B_USE_SMALL_INSETS);
        auto skills = haicode::list_skills(project_dir_);
        for (auto& sk : skills) {
            auto* chk = new BCheckBox(("skill_" + sk.id).c_str(),
                                      sk.name.c_str(), nullptr);
            if (!sk.description.empty()) chk->SetToolTip(sk.description.c_str());
            chk->SetValue(std::find(config_.default_skills.begin(),
                                    config_.default_skills.end(), sk.id)
                          != config_.default_skills.end()
                              ? B_CONTROL_ON : B_CONTROL_OFF);
            chk->SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, B_SIZE_UNSET));
            content->AddChild(chk);
            skill_checks_.emplace_back(sk.id, chk);
        }

        auto* scroll = new BScrollView("skills_scroll", content,
                                       0, false, true, B_FANCY_BORDER);
        // Cap the scrolled area's height (checkbox rows are ~22px each);
        // the window still shrinks to fit when there are few skills.
        scroll->SetExplicitMinSize(BSize(B_SIZE_UNSET, 240));
        scroll->SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, 320));

        skills_tab_ = new BGroupView(B_VERTICAL, B_USE_DEFAULT_SPACING);
        BLayoutBuilder::Group<>(skills_tab_)
            .SetInsets(B_USE_DEFAULT_SPACING)
            .Add(scroll, 1.f)
            .Add(new BStringView("skills_note", B_TRANSLATE("(checked skills are enabled by default in new sessions)") ));
    }

    // ---- Tabs ----
    auto* tab_view = new BTabView("prefs_tabs", B_WIDTH_FROM_WIDEST);
    tab_view->AddTab(providers_tab, new BTab());
    tab_view->AddTab(general_tab,   new BTab());
    tab_view->AddTab(tools_tab,     new BTab());
    tab_view->AddTab(skills_tab_,   new BTab());
    tab_view->TabAt(0)->SetLabel(B_TRANSLATE("Providers"));
    tab_view->TabAt(1)->SetLabel(B_TRANSLATE("General"));
    tab_view->TabAt(2)->SetLabel(B_TRANSLATE("Tools"));
    tab_view->TabAt(3)->SetLabel(B_TRANSLATE("Skills"));

    auto* save_btn   = new BButton("save", B_TRANSLATE("Save") ,   new BMessage(MSG_SAVE));
    auto* cancel_btn = new BButton("cancel", B_TRANSLATE("Cancel") , new BMessage(MSG_CANCEL));
    save_btn->MakeDefault(true);

    BLayoutBuilder::Group<>(this, B_VERTICAL, B_USE_DEFAULT_SPACING)
        .SetInsets(B_USE_WINDOW_INSETS)
        .Add(tab_view)
        .Add(new BSeparatorView(B_HORIZONTAL))
        .AddGroup(B_HORIZONTAL)
            .AddGlue()
            .Add(cancel_btn)
            .Add(save_btn)
        .End()
    .End();

    CenterOnScreen();
    _RepopulateList();

    // Kick off an initial model-list fetch for the currently-marked provider
    // so the Default model dropdown is populated on open.
    _FetchModelsForMarkedProvider();
    _FetchFBModelsForMarkedProvider();
    // Always, like the two above: an unpublished SnapshotMenu leaves its
    // superitem showing the menu's own name ("rb_model") in the field and
    // its popup. With the feature off this only publishes "(off)" and
    // returns; with it on it fetches, so rb_model_available_ is also
    // correct on open and _Save() keeps the saved reviewer model.
    _FetchRBModelsForMarkedProvider();
}

std::string
SettingsWindow::_SummaryFor(const haicode::ProviderConfig& p) const
{
    // "id  [type]  base_url-or-(default)"
    char buf[512];
    std::string url = p.base_url.empty() ? "(default endpoint)" : p.base_url;
    snprintf(buf, sizeof(buf), "%s  [%s]  %s", p.id.c_str(), p.type.c_str(), url.c_str());
    return buf;
}

void
SettingsWindow::_RepopulateList()
{
    list_->MakeEmpty();
    for (auto& [id, p] : config_.providers) {
        list_->AddItem(new BStringItem(_SummaryFor(p).c_str()));
    }
    bool empty = config_.providers.empty();
    if (empty) empty_hint_->Show(); else empty_hint_->Hide();
    if (auto* edit = dynamic_cast<BButton*>(FindView("edit")))
        edit->SetEnabled(false);
    if (auto* rm = dynamic_cast<BButton*>(FindView("remove")))
        rm->SetEnabled(false);
}

void
SettingsWindow::_RebuildProviderMenus()
{
    std::vector<SnapshotMenu::Entry> primary;
    BMessage none(MSG_FB_PROVIDER_SET);
    none.AddString("provider_id", "");
    BMessage rb_none(MSG_RB_PROVIDER_SET);
    rb_none.AddString("provider_id", "");
    std::vector<SnapshotMenu::Entry> fallback = {{"(none)", none}};
    std::vector<SnapshotMenu::Entry> reviewer = {{"(none)", rb_none}};
    int32 primary_index = -1;
    int32 fallback_index = 0;
    int32 reviewer_index = 0;
    for (const auto& [id, provider] : config_.providers) {
        std::string type = provider.type.empty() ? id : provider.type;
        bool enabled = type != "chatgpt" || haicode::codex_auth_signed_in();
        std::string label = id + (enabled ? "" : " (sign in via Settings)");
        BMessage message(MSG_SET_PROVIDER);
        message.AddString("provider_id", id.c_str());
        primary.push_back({label, message, enabled});
        message.what = MSG_FB_PROVIDER_SET;
        fallback.push_back({label, message, enabled});
        message.what = MSG_RB_PROVIDER_SET;
        reviewer.push_back({label, message, enabled});
        if (enabled && id == selected_provider_)
            primary_index = primary.size() - 1;
        if (enabled && id == selected_fb_provider_)
            fallback_index = fallback.size() - 1;
        if (enabled && id == selected_rb_provider_)
            reviewer_index = reviewer.size() - 1;
    }
    if (primary_index < 0) {
        selected_provider_.clear();
        for (size_t i = 0; i < primary.size(); ++i) {
            if (primary[i].enabled) {
                primary_index = i;
                const char* id = nullptr;
                primary[i].message.FindString("provider_id", &id);
                selected_provider_ = id;
                break;
            }
        }
    }
    if (primary.empty()) {
        primary.push_back(SnapshotMenu::Placeholder("(none configured)"));
        primary_index = 0;
    }
    if (fallback_index == 0)
        selected_fb_provider_.clear();
    if (reviewer_index == 0) {
        selected_rb_provider_.clear();
        selected_rb_model_.clear();
    }
    provider_menu_->Publish(std::move(primary), primary_index, "", BMessenger(this));
    fb_provider_menu_->Publish(std::move(fallback), fallback_index, "", BMessenger(this));
    rb_provider_menu_->Publish(std::move(reviewer), reviewer_index, "", BMessenger(this));
    provider_menu_->UpdateLabel(provider_field_);
    fb_provider_menu_->UpdateLabel(fb_provider_field_);
    rb_provider_menu_->UpdateLabel(rb_provider_field_);
    _UpdateRBEnabled();
}

void
SettingsWindow::_UpdateRBEnabled()
{
    const bool on = rb_enabled_check_ && rb_enabled_check_->Value() == B_CONTROL_ON;
    const std::string provider = _MarkedRBProviderId();
    // Provider menu stays reachable while on (so "(none)" can be picked);
    // the model picker needs a provider to fetch from.
    rb_provider_field_->SetEnabled(on);
    rb_calls_field_->SetEnabled(on);
    rb_model_field_->SetEnabled(on && !provider.empty());
    // Ticking the checkbox on with a provider already selected must load its
    // models: nothing else does, and the picker would sit at "(off)".
    if (on && !provider.empty() && rb_was_on_ != on)
        _FetchRBModelsForMarkedProvider();
    rb_was_on_ = on;
    _UpdateRBEffortEnabled();
}

void
SettingsWindow::_UpdateRBEffortEnabled()
{
    // The level popup is only meaningful for the User radio, and the whole
    // effort group only matters when the feature is on.
    const bool on = rb_enabled_check_ && rb_enabled_check_->Value() == B_CONTROL_ON;
    const bool user = rb_effort_user_radio_ && rb_effort_user_radio_->Value() == B_CONTROL_ON;
    if (rb_effort_field_) rb_effort_field_->SetEnabled(on && user);
}

std::string
SettingsWindow::_MarkedRBProviderId() const
{
    return selected_rb_provider_;
}

void
SettingsWindow::_FetchRBModelsForMarkedProvider()
{
    std::string pid = _MarkedRBProviderId();
    // Feature off: show "(off)" and stop. A disabled reviewer with a saved
    // provider must not fetch (a successful fetch would auto-select a model
    // into a picker the user has not enabled).
    const bool on = rb_enabled_check_ && rb_enabled_check_->Value() == B_CONTROL_ON;
    if (!on) pid.clear();
    rb_models_load_failed_ = false;
    rb_model_available_ = false;
    rb_model_menu_->Publish({SnapshotMenu::Placeholder(pid.empty()
        ? "(off)" : "(loading…)")}, 0, pid, BMessenger(this));
    rb_model_menu_->UpdateLabel(rb_model_field_);
    if (pid.empty()) return;
    BMessage fetch(MSG_FETCH_MODELS);
    fetch.AddString("provider_id", pid.c_str());
    fetch.AddMessenger("reply", BMessenger(this));
    // Distinct reply constant so the reviewer list doesn't clobber the
    // primary or fallback model dropdowns.
    fetch.AddInt32("reply_what", MSG_RB_MODELS_LOADED);
    be_app->PostMessage(&fetch);
}

void
SettingsWindow::_OpenEditor(const std::string& editing_id)
{
    std::string type, key, url;
    if (!editing_id.empty()) {
        auto it = config_.providers.find(editing_id);
        if (it == config_.providers.end()) return;
        type = it->second.type;
        key  = it->second.api_key;
        url  = it->second.base_url;
    }
    auto* w = new ProviderEditWindow(BMessenger(this), editing_id, type, key, url);
    w->Show();
}

static nlohmann::json
provider_json(const std::map<std::string, haicode::ProviderConfig>& providers)
{
    nlohmann::json j = nlohmann::json::object();
    for (auto& [id, p] : providers) {
        j[id] = {
            {"type",     p.type},
            {"api_key",  p.api_key},
            {"base_url", p.base_url},
        };
    }
    return j;
}

void
SettingsWindow::_SendProviderUpdate(std::map<std::string, haicode::ProviderConfig> proposed,
                                    std::string edited_id)
{
    BMessage updated(MSG_PROVIDERS_UPDATED);
    updated.AddString("providers", provider_json(proposed).dump().c_str());
    updated.AddMessenger("editor", BMessenger(this));
    if (target_.SendMessage(&updated) == B_OK) {
        pending_apply_ = MSG_PROVIDERS_UPDATED;
        pending_providers_ = std::move(proposed);
        pending_provider_id_ = std::move(edited_id);
    }
}

void
SettingsWindow::_AcceptProviderUpdate()
{
    config_.providers = std::move(pending_providers_);
    _RepopulateList();
    const auto prev_primary = _MarkedProviderId();
    const auto prev_fb = _MarkedFBProviderId();
    const auto prev_rb = _MarkedRBProviderId();
    _RebuildProviderMenus();
    const auto primary = _MarkedProviderId();
    const auto fallback = _MarkedFBProviderId();
    const auto reviewer = _MarkedRBProviderId();
    const auto& edited = pending_provider_id_;
    if (primary != prev_primary || (!edited.empty() && primary == edited)) {
        if (primary.empty()) {
            BMessage empty(MSG_MODELS_LOADED);
            empty.AddString("provider_id", "");
            PostMessage(&empty);
        } else {
            _FetchModelsForMarkedProvider();
        }
    }
    if (fallback != prev_fb || (!edited.empty() && fallback == edited)) {
        if (fallback.empty()) PostMessage(MSG_FB_PROVIDER_SET);
        else _FetchFBModelsForMarkedProvider();
    }
    // Re-keying the reviewer's own provider is exactly when its model list
    // needs a refetch; without this the stale list survives to the next save.
    if (reviewer != prev_rb || (!edited.empty() && reviewer == edited)) {
        if (reviewer.empty()) PostMessage(MSG_RB_PROVIDER_SET);
        else _FetchRBModelsForMarkedProvider();
    }
}

void
SettingsWindow::_ApplyDialogResult(BMessage* msg)
{
    const char* id_s = nullptr, *key_s = nullptr, *url_s = nullptr, *type_s = nullptr;
    msg->FindString("id",       &id_s);
    msg->FindString("api_key",  &key_s);
    msg->FindString("base_url", &url_s);
    msg->FindString("type",     &type_s);
    if (!id_s || !*id_s) return;

    haicode::ProviderConfig p;
    p.id      = id_s;
    p.base_url= url_s ? url_s : "";
    p.type    = (type_s && *type_s) ? type_s
                                    : (p.id == "anthropic" ? "anthropic" : "openai");
    // Defensive: an empty incoming key must not overwrite an existing key.
    // (The edit dialog already posts the real key when the field is left blank;
    // this guards against any caller that forgets to.)
    std::string incoming_key = key_s ? key_s : "";
    auto existing = config_.providers.find(p.id);
    if (incoming_key.empty() && existing != config_.providers.end())
        p.api_key = existing->second.api_key;
    else
        p.api_key = incoming_key;
    auto proposed = config_.providers;
    proposed[p.id] = std::move(p);
    _SendProviderUpdate(std::move(proposed), id_s);
}

void
SettingsWindow::MessageReceived(BMessage* msg)
{
    switch (msg->what) {
        case MSG_CONFIG_APPLY_RESULT: {
            bool accepted = false;
            msg->FindBool("accepted", &accepted);
            const auto pending = pending_apply_;
            pending_apply_ = 0;
            if (pending == MSG_SETTINGS_SAVED && accepted) {
                Quit();
                return;
            }
            if (pending == MSG_PROVIDERS_UPDATED && accepted)
                _AcceptProviderUpdate();
            pending_providers_.clear();
            pending_provider_id_.clear();
            break;
        }
        case MSG_PROVIDER_ADD:
            if (pending_apply_) break;
            _OpenEditor("");
            break;
        case MSG_PROVIDER_EDIT: {
            if (pending_apply_) break;
            int32 sel = list_->CurrentSelection();
            if (sel < 0) break;
            auto it = config_.providers.begin();
            std::advance(it, sel);
            _OpenEditor(it->first);
            break;
        }
        case MSG_PROVIDER_REMOVE: {
            if (pending_apply_) break;
            int32 sel = list_->CurrentSelection();
            if (sel < 0) break;
            auto it = config_.providers.begin();
            std::advance(it, sel);
            auto proposed = config_.providers;
            proposed.erase(it->first);
            _SendProviderUpdate(std::move(proposed));
            break;
        }
        case MSG_PROVIDER_DIALOG_DONE:
            if (pending_apply_) break;
            _ApplyDialogResult(msg);
            break;
        case MSG_SAVE:
            if (pending_apply_) break;
            _Save();
            break;
        case MSG_MODEL_CHANGED: {
            std::string model;
            if (!model_menu_->Accept(*msg, "model_id", model))
                break;
            selected_model_ = model;
            model_menu_->Select("model_id", model);
            model_menu_->UpdateLabel(model_field_);
            _RefreshContextField();
            _RefreshVisionMenu();
            break;
        }
        case MSG_FB_MODEL_CHANGED: {
            std::string model;
            if (!fb_model_menu_->Accept(*msg, "model_id", model))
                break;
            selected_fb_model_ = model;
            fb_model_menu_->Select("model_id", model);
            fb_model_menu_->UpdateLabel(fb_model_field_);
            break;
        }
        case MSG_MODEL_REFRESH: {
            // Primary model dropdown clicked while the prior load failed.
            // The flag gate lives here so ModelMenuField stays stateless.
            if (models_load_failed_)
                _FetchModelsForMarkedProvider();
            break;
        }
        case MSG_FB_MODEL_REFRESH: {
            // Vision fallback model dropdown clicked while the prior load failed.
            if (fb_models_load_failed_)
                _FetchFBModelsForMarkedProvider();
            break;
        }
        case MSG_FB_PROVIDER_SET: {
            if (fb_provider_menu_->HasRevision(*msg)) {
                std::string provider;
                if (!fb_provider_menu_->Accept(*msg, "provider_id", provider))
                    break;
                selected_fb_provider_ = provider;
                fb_provider_menu_->Select("provider_id", provider);
                fb_provider_menu_->UpdateLabel(fb_provider_field_);
            }
            _FetchFBModelsForMarkedProvider();
            break;
        }
        case MSG_FB_MODELS_LOADED: {
            _LoadModelSnapshot(msg, 1);
            break;
        }
        case MSG_RB_ENABLED: {
            _UpdateRBEnabled();
            break;
        }
        case MSG_RB_EFFORT_MODE: {
            // BRadioButton already flipped the group's exclusive state;
            // only the level popup's enabled state depends on it.
            _UpdateRBEffortEnabled();
            break;
        }
        case MSG_RB_EFFORT_LEVEL: {
            const char* level = nullptr;
            if (msg->FindString("level", &level) == B_OK
                    && haicode::review_effort_level_is_known(level))
                rb_effort_preference_ = level;
            break;
        }
        case MSG_RB_MODEL_CHANGED: {
            std::string model;
            if (!rb_model_menu_->Accept(*msg, "model_id", model))
                break;
            selected_rb_model_ = model;
            rb_model_menu_->Select("model_id", model);
            rb_model_menu_->UpdateLabel(rb_model_field_);
            break;
        }
        case MSG_RB_MODEL_REFRESH: {
            if (rb_models_load_failed_)
                _FetchRBModelsForMarkedProvider();
            break;
        }
        case MSG_RB_PROVIDER_SET: {
            if (rb_provider_menu_->HasRevision(*msg)) {
                std::string provider;
                if (!rb_provider_menu_->Accept(*msg, "provider_id", provider))
                    break;
                if (provider != selected_rb_provider_) {
                    selected_rb_model_ = !provider.empty() && provider == config_.robo_buddy.provider
                        ? config_.robo_buddy.model : "";
                    selected_rb_provider_ = provider;
                }
                rb_provider_menu_->Select("provider_id", provider);
                rb_provider_menu_->UpdateLabel(rb_provider_field_);
            }
            _FetchRBModelsForMarkedProvider();
            // Picking a provider must unlock the model picker immediately;
            // the enabled state depends on the marked provider, not just the
            // checkbox.
            _UpdateRBEnabled();
            break;
        }
        case MSG_RB_MODELS_LOADED: {
            _LoadModelSnapshot(msg, 2);
            _UpdateRBEnabled();
            break;
        }
        case MSG_SET_PROVIDER: {
            std::string provider;
            if (!provider_menu_->Accept(*msg, "provider_id", provider))
                break;
            selected_provider_ = provider;
            provider_menu_->Select("provider_id", provider);
            provider_menu_->UpdateLabel(provider_field_);
            _FetchModelsForMarkedProvider();
            break;
        }
        case MSG_MODELS_LOADED: {
            _LoadModelSnapshot(msg, 0);
            break;
        }
        case MSG_WS_ENGINE_SELECTED: {
            // The menu marks the new item before invoking this, so the engine
            // whose field content is on display is ws_current_engine_.
            std::string next = _MarkedWSEngine();
            if (next.empty() || next == ws_current_engine_) break;
            if (ws_key_field_) {
                const char* text = ws_key_field_->Text();
                if (text && *text)
                    ws_typed_keys_[ws_current_engine_] = text;
                else
                    ws_typed_keys_.erase(ws_current_engine_);  // blank = keep stored
                // Swap in the new engine's in-progress text (or blank).
                auto it = ws_typed_keys_.find(next);
                ws_key_field_->SetText(it != ws_typed_keys_.end()
                                           ? it->second.c_str() : "");
            }
            ws_current_engine_ = next;
            _RememberKeyForEngine(ws_current_engine_.c_str());
            _UpdateKeyFieldVisibility();
            break;
        }
        case MSG_CANCEL:
            if (!pending_apply_) Quit();
            break;
        default: {
            // Selection-changed notifications land here.
            if (msg->what == MSG_LIST_SEL) {
                bool has_sel = list_->CurrentSelection() >= 0;
                if (auto* edit = dynamic_cast<BButton*>(FindView("edit")))
                    edit->SetEnabled(has_sel);
                if (auto* rm = dynamic_cast<BButton*>(FindView("remove")))
                    rm->SetEnabled(has_sel);
            } else {
                BWindow::MessageReceived(msg);
            }
        }
    }
}

void
SettingsWindow::_LoadModelSnapshot(BMessage* message, int picker)
{
    const bool fallback = picker == 1;
    const bool reviewer = picker == 2;
    const std::string& provider = reviewer ? selected_rb_provider_
                                  : fallback  ? selected_fb_provider_
                                              : selected_provider_;
    const uint32 changed = reviewer ? MSG_RB_MODEL_CHANGED
                        : fallback  ? MSG_FB_MODEL_CHANGED
                                    : MSG_MODEL_CHANGED;
    const char* loaded = nullptr;
    if (message->FindString("provider_id", &loaded) == B_OK && provider != loaded)
        return;
    if ((fallback || reviewer) && provider.empty())
        return;
    auto* menu = reviewer ? rb_model_menu_ : fallback ? fb_model_menu_ : model_menu_;
    auto* field = reviewer ? rb_model_field_ : fallback ? fb_model_field_ : model_field_;
    auto& model = reviewer ? selected_rb_model_ : fallback ? selected_fb_model_ : selected_model_;
    auto& failed = reviewer ? rb_models_load_failed_ : fallback ? fb_models_load_failed_ : models_load_failed_;
    auto& available = reviewer ? rb_model_available_ : fallback ? fb_model_available_ : model_available_;
    failed = false;
    std::vector<SnapshotMenu::Entry> entries;
    int32 selected = 0;
    bool found = false;
    const char* id = nullptr;
    for (int32 i = 0; message->FindString("model", i, &id) == B_OK; ++i) {
        if (!*id)
            continue;
        BMessage selection(changed);
        selection.AddString("model_id", id);
        entries.push_back({short_model_label(id), selection});
        if (model == id) {
            selected = entries.size() - 1;
            found = true;
        }
    }
    // The reviewer's saved id is sticky: many servers do not advertise the
    // id the user chose (Anthropic aliases, lmstudio's loaded-only list).
    // Keep it as a real selectable entry rather than silently swapping to
    // the first advertised model. Scoped to the reviewer picker; the
    // primary/fallback pickers keep their existing behaviour.
    if (reviewer && !entries.empty() && !found && !model.empty()) {
        BMessage selection(changed);
        selection.AddString("model_id", model.c_str());
        entries.insert(entries.begin(),
            {short_model_label(model), selection, true, true});
        selected = 0;
        found = true;
    }
    available = !entries.empty();
    if (available) {
        entries[selected].message.FindString("model_id", &id);
        model = id;
    } else {
        std::string label = "(none available)";
        const char* error = nullptr;
        if (message->FindString("error", &error) == B_OK && *error) {
            label = std::string("(fetch failed: ") + error + ")";
            failed = true;
        }
        entries.push_back(SnapshotMenu::Placeholder(label));
    }
    menu->Publish(std::move(entries), selected, provider, BMessenger(this));
    menu->UpdateLabel(field);
    // Only the PRIMARY picker drives the context-window and vision widgets.
    // (Previously `!fallback` also ran them for the reviewer picker.)
    if (picker == 0) {
        _RefreshContextField();
        _RefreshVisionMenu();
    }
}

void
SettingsWindow::_Save()
{
    BMessage saved(MSG_SETTINGS_SAVED);
    const char* text = rb_calls_field_->Text();
    char* end = nullptr;
    const long calls = std::strtol(text, &end, 10);
    if (end != text && *end == '\0' && calls >= 1 && calls <= haicode::RoboBuddyConfig::kMaxCalls) {
        saved.AddInt32("robo_buddy_max_calls_per_turn", static_cast<int32>(calls));
    } else if (rb_calls_field_->IsEnabled()) {
        rb_calls_field_->MakeFocus();
        (new BAlert("review limit", B_TRANSLATE("Enter a Robo-Buddy call limit from 1 to 100."),
            B_TRANSLATE("OK")))->Go(nullptr);
        return;
    }
    saved.AddString("providers", provider_json(config_.providers).dump().c_str());

    // Scalars from the General/Tools tabs.
    std::string provider_sel = _MarkedProviderId();
    std::string model_sel = model_available_ ? selected_model_ : "";
    if (!model_sel.empty())
        saved.AddString("model", model_sel.c_str());
    saved.AddString("provider", provider_sel.c_str());
    const char* mode = "plan";
    if (mode_build_radio_ && mode_build_radio_->Value() == B_CONTROL_ON)
        mode = "build";
    saved.AddString("default_mode", mode);
    saved.AddBool("start_new_session", startup_menu_->ItemAt(1)->IsMarked());
    saved.AddString("thinking_display", _MarkedThinkingDisplay().c_str());
    saved.AddString("build_command",
                    build_cmd_field_ ? build_cmd_field_->Text() : "");
    // Selected engine comes from the dropdown's marked item's message.
    saved.AddString("web_search_engine", _MarkedWSEngine().c_str());
    // Key field follows provider-editor semantics: empty means keep the key
    // already stored for the displayed engine. A typed key overrides it.
    const char* ws_key_text = ws_key_field_ ? ws_key_field_->Text() : "";
    if (*ws_key_text) {
        saved.AddString("web_search_key", ws_key_text);
        saved.AddString("web_search_key_engine", ws_current_engine_.c_str());
    } else if (ws_current_engine_ == "exa" || ws_current_engine_ == "zai") {
        // Blank field on a key-engine: apply any in-progress stash, then
        // signal "keep existing" by sending the stored key's engine with an
        // empty key (HaiCodeApp keeps the stored value for that engine).
        saved.AddString("web_search_key", "");
        saved.AddString("web_search_key_engine", ws_current_engine_.c_str());
    }
    int32 ws_max = 5;
    if (ws_max_field_ && ws_max_field_->Text()) {
        long n = std::atol(ws_max_field_->Text());
        if (n > 0) ws_max = static_cast<int32>(n);
    }
    saved.AddInt32("web_search_max_results", ws_max);

    // Tool output limits. Parsed here so an unparseable/blank field falls
    // back to the default rather than sending garbage; the library clamps.
    int32 tool_lines = 2000;
    int32 tool_bytes = 50 * 1024;
    if (tool_out_lines_field_ && tool_out_lines_field_->Text()) {
        long n = std::atol(tool_out_lines_field_->Text());
        if (n > 0) tool_lines = static_cast<int32>(n);
    }
    if (tool_out_bytes_field_ && tool_out_bytes_field_->Text()) {
        long n = std::atol(tool_out_bytes_field_->Text());
        if (n > 0) tool_bytes = static_cast<int32>(n);
    }
    saved.AddInt32("tool_output_max_lines", tool_lines);
    saved.AddInt32("tool_output_max_bytes", tool_bytes);

    // Context-window override for the selected model.
    if (context_field_ && context_field_->Text() && *context_field_->Text()) {
        long ctx = std::atol(context_field_->Text());
        if (ctx > 0 && !model_sel.empty()) {
            saved.AddInt32("context_window", static_cast<int32>(ctx));
            saved.AddString("context_model", model_sel.c_str());
        }
    }

    // Vision override for the selected model. Unlike the context pair, always
    // sent when a real model is selected — "auto" explicitly erases a stored
    // override. Placeholder labels like "(loading…)" are skipped.
    if (!model_sel.empty() && model_sel[0] != '(') {
        saved.AddString("vision_override", _MarkedVision().c_str());
        saved.AddString("vision_model", model_sel.c_str());
    }

    // Vision fallback pair. "(none)" provider or a placeholder/unset model
    // label means the feature is off (sent as empty strings).
    std::string fb_provider = _MarkedFBProviderId();
    std::string fb_model = fb_model_available_ ? selected_fb_model_ : "";
    saved.AddString("vision_fallback_provider", fb_provider.c_str());
    saved.AddString("vision_fallback_model", fb_model.c_str());

    // Robo-Buddy reviewer pair. Off unless the checkbox is on AND a provider
    // and a model are chosen. The model id is sticky: a placeholder never
    // lands in it, so a failed or absent fetch must not clear it on save.
    const bool rb_on = rb_enabled_check_ && rb_enabled_check_->Value() == B_CONTROL_ON;
    std::string rb_provider = rb_on ? _MarkedRBProviderId() : "";
    std::string rb_model = rb_on ? selected_rb_model_ : "";
    saved.AddBool("robo_buddy_enabled", rb_on && !rb_provider.empty() && !rb_model.empty());
    saved.AddString("robo_buddy_provider", rb_provider.c_str());
    saved.AddString("robo_buddy_model", rb_model.c_str());
    // Effort preference persists whether or not the feature is currently
    // enabled: it is a standing choice, not part of the on/off state.
    {
        const char* mode = "default";
        if (rb_effort_user_radio_ && rb_effort_user_radio_->Value() == B_CONTROL_ON)
            mode = "user";
        else if (rb_effort_agent_radio_ && rb_effort_agent_radio_->Value() == B_CONTROL_ON)
            mode = "agent";
        saved.AddString("robo_buddy_effort_mode", mode);
        if (!rb_effort_preference_.empty())
            saved.AddString("robo_buddy_effort", rb_effort_preference_.c_str());
        else if (std::string_view(mode) == "user"
                && config_.robo_buddy.effort_mode != haicode::RoboBuddyConfig::EffortMode::User)
            saved.AddString("robo_buddy_effort", "high");
    }

    // Default-enabled skills (Skills tab): repeated "default_skill" ids.
    for (auto& [id, chk] : skill_checks_)
        if (chk && chk->Value() == B_CONTROL_ON)
            saved.AddString("default_skill", id.c_str());

    saved.AddMessenger("editor", BMessenger(this));
    if (target_.SendMessage(&saved) == B_OK) pending_apply_ = MSG_SETTINGS_SAVED;
}

std::string
SettingsWindow::_MarkedProviderId() const
{
    return selected_provider_;
}

void
SettingsWindow::_RefreshContextField()
{
    if (!context_field_) return;
    std::string model = model_available_ ? selected_model_ : "";

    auto mcit = config_.model_contexts.find(model);
    if (mcit != config_.model_contexts.end() && mcit->second > 0) {
        char buf[16];
        snprintf(buf, sizeof(buf), "%d", mcit->second);
        context_field_->SetText(buf);
        return;
    }
    int builtin = haicode::get_context_window(_MarkedProviderId(), model,
                                              config_.model_contexts);
    context_field_->SetText(builtin > 0 ? std::to_string(builtin).c_str() : "");
}

void
SettingsWindow::_RefreshVisionMenu()
{
    if (!vision_menu_) return;
    std::string model = model_available_ ? selected_model_ : "";

    std::string want = "auto";
    auto vit = config_.model_vision.find(model);
    if (vit != config_.model_vision.end()) want = vit->second ? "yes" : "no";

    for (int32 i = 0; i < vision_menu_->CountItems(); ++i) {
        BMenuItem* item = vision_menu_->ItemAt(i);
        const char* value = nullptr;
        if (item->Message()
            && item->Message()->FindString("vision", &value) == B_OK
            && value && std::string(value) == want) {
            item->SetMarked(true);
            return;
        }
    }
}

std::string
SettingsWindow::_MarkedVision() const
{
    if (auto* marked = vision_menu_->FindMarked()) {
        const char* vision = nullptr;
        if (marked->Message()
            && marked->Message()->FindString("vision", &vision) == B_OK
            && vision)
            return vision;
    }
    return "auto";
}

std::string
SettingsWindow::_MarkedWSEngine() const
{
    if (auto* marked = ws_engine_menu_->FindMarked()) {
        const char* engine = nullptr;
        if (marked->Message()
            && marked->Message()->FindString("engine", &engine) == B_OK
            && engine)
            return engine;
    }
    return "";
}

std::string
SettingsWindow::_MarkedThinkingDisplay() const
{
    if (auto* marked = thinking_menu_->FindMarked()) {
        const char* value = nullptr;
        if (marked->Message()
            && marked->Message()->FindString("thinking_display", &value) == B_OK
            && value)
            return value;
    }
    return "off";
}

void
SettingsWindow::_UpdateKeyFieldVisibility()
{
    if (!ws_key_field_) return;
    const std::string& engine = ws_current_engine_;
    bool needs_key = (engine == "exa" || engine == "zai");
    // Provider-editor pattern: hint appears under the field only when a key
    // is already stored for the displayed engine.
    bool show_hint = (needs_key && !ws_existing_key_.empty());

    // Apply Show()/Hide() only on state changes so the hide count stays
    // balanced, and invalidate the layout once if anything flipped. This
    // must not early-return when the field stays visible (exa→zai switch):
    // the hint can still change.
    bool changed = false;
    if (needs_key == ws_key_field_->IsHidden()) {
        if (needs_key) ws_key_field_->Show();
        else           ws_key_field_->Hide();
        changed = true;
    }
    if (ws_key_hint_ && show_hint == ws_key_hint_->IsHidden()) {
        if (show_hint) ws_key_hint_->Show();
        else           ws_key_hint_->Hide();
        changed = true;
    }
    if (changed) {
        if (BView* parent = ws_key_field_->Parent())
            parent->InvalidateLayout();
    }
}

void
SettingsWindow::_RememberKeyForEngine(const char* engine_id)
{
    if (!engine_id) return;
    // Capture the key stored in config for this engine so _Save() can apply
    // "empty field = keep existing" against the right engine.
    auto it = config_.web_search_api_keys.find(engine_id);
    ws_existing_key_ = (it != config_.web_search_api_keys.end()) ? it->second : "";
}

void
SettingsWindow::_FetchModelsForMarkedProvider()
{
    std::string pid = _MarkedProviderId();
    models_load_failed_ = false;
    model_available_ = false;
    model_menu_->Publish({SnapshotMenu::Placeholder(pid.empty()
        ? "(none available)" : "(loading…)")}, 0, pid, BMessenger(this));
    model_menu_->UpdateLabel(model_field_);
    if (pid.empty()) return;
    BMessage fetch(MSG_FETCH_MODELS);
    fetch.AddString("provider_id", pid.c_str());
    // Route the reply back to this window instead of MainWindow.
    fetch.AddMessenger("reply", BMessenger(this));
    be_app->PostMessage(&fetch);
}

void
SettingsWindow::_FetchFBModelsForMarkedProvider()
{
    std::string pid = _MarkedFBProviderId();
    fb_models_load_failed_ = false;
    fb_model_available_ = false;
    fb_model_menu_->Publish({SnapshotMenu::Placeholder(pid.empty()
        ? "(off)" : "(loading…)")}, 0, pid, BMessenger(this));
    fb_model_menu_->UpdateLabel(fb_model_field_);
    if (pid.empty()) return;
    BMessage fetch(MSG_FETCH_MODELS);
    fetch.AddString("provider_id", pid.c_str());
    fetch.AddMessenger("reply", BMessenger(this));
    // Distinct reply constant so the fallback list doesn't clobber the
    // primary model dropdown (app handler echoes this back as `what`).
    fetch.AddInt32("reply_what", MSG_FB_MODELS_LOADED);
    be_app->PostMessage(&fetch);
}

std::string
SettingsWindow::_MarkedFBProviderId() const
{
    return selected_fb_provider_;
}
