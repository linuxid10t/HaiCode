#include "SetupWindow.h"
#include "Messages.h"
#include "ErrorPresenter.h"
#include "ProviderSetup.h"

#include <Button.h>
#include <Catalog.h>
#include <LayoutBuilder.h>
#include <MenuField.h>
#include <Menu.h>
#include <Message.h>
#include <Messenger.h>
#include <PopUpMenu.h>
#include <String.h>
#include <StringView.h>
#include <TextControl.h>

#include <haicode/codex_auth.h>
#include <haicode/error_report.h>
#include <haicode/haicode.h>

#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "SetupWindow"

namespace {

const uint32 MSG_SETUP_TYPE_CHANGED  = 'STtc';
const uint32 MSG_SETUP_TEST          = 'STts';
const uint32 MSG_SETUP_TEST_DONE     = 'STtd';
const uint32 MSG_SETUP_FINISH        = 'STfn';
const uint32 MSG_SETUP_MODEL_CHANGED = 'STmc';
const uint32 MSG_SETUP_DRAFT_CHANGED = 'STdc';

struct TypeEntry { const char* label; const char* value; const char* suggestion; };

// Same table as the Settings provider editor; `suggestion` is the fallback
// model offered when discovery is unavailable (labeled as unverified).
const TypeEntry kTypes[] = {
    {B_TRANSLATE("Anthropic"),              "anthropic", "claude-sonnet-4-5"},
    {B_TRANSLATE("OpenAI-compatible"),      "openai",    "gpt-5"},
    {B_TRANSLATE("ChatGPT (Experimental)"), "chatgpt",   "gpt-5"},
    {B_TRANSLATE("Ollama"),                 "ollama",    "llama3.1"},
    {B_TRANSLATE("vLLM"),                   "vllm",      ""},
    {B_TRANSLATE("OpenRouter"),             "openrouter", ""},
    {B_TRANSLATE("LM Studio"),              "lmstudio",  ""},
    {B_TRANSLATE("llama.cpp"),              "llamacpp",  ""},
};

std::string trim(std::string s) {
    size_t a = s.find_first_not_of(" \t");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t");
    return s.substr(a, b - a + 1);
}

const TypeEntry* type_entry(const std::string& value) {
    for (const auto& t : kTypes)
        if (value == t.value) return &t;
    return &kTypes[1];
}

} // namespace

SetupWindow::SetupWindow(BMessenger app)
    : BWindow(BRect(0, 0, 540, 0), B_TRANSLATE("Set up a provider"),
              B_TITLED_WINDOW,
              B_NOT_RESIZABLE | B_AUTO_UPDATE_SIZE_LIMITS | B_CLOSE_ON_ESCAPE)
    , app_(app)
{
    auto* intro1 = new BStringView("intro1",
        B_TRANSLATE("HaiCode needs a model provider before the first conversation."));
    auto* intro2 = new BStringView("intro2",
        B_TRANSLATE("Fill one in, test it, pick a model — or close this window to skip."));
    intro1->SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, B_SIZE_UNSET));
    intro2->SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, B_SIZE_UNSET));

    model_popup_ = new BPopUpMenu("model_popup");
    auto* type_menu = new BPopUpMenu("type_menu");
    for (const auto& t : kTypes) {
        auto* m = new BMessage(MSG_SETUP_TYPE_CHANGED);
        m->AddString("type", t.value);
        type_menu->AddItem(new BMenuItem(t.label, m));
    }
    type_menu->ItemAt(0)->SetMarked(true);

    type_field_ = new BMenuField("type_field", B_TRANSLATE("Provider type:"), type_menu);
    id_field_   = new BTextControl("id", B_TRANSLATE("Provider id:"), "anthropic",
                                   new BMessage(MSG_SETUP_DRAFT_CHANGED));
    key_field_  = new BTextControl("api_key", B_TRANSLATE("API key:"), "",
                                   new BMessage(MSG_SETUP_DRAFT_CHANGED));
    key_field_->TextView()->HideTyping(true);
    url_field_  = new BTextControl("base_url", B_TRANSLATE("Base URL:"),
                                   haicode::provider_default_base_url("anthropic").c_str(),
                                   new BMessage(MSG_SETUP_DRAFT_CHANGED));
    url_hint_   = new BStringView("url_hint",
        B_TRANSLATE("The default for this type is filled in; change it only for your own endpoint."));
    url_hint_->SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, B_SIZE_UNSET));

    oauth_btn_   = new BButton("oauth", B_TRANSLATE("Sign in with ChatGPT…"),
                               new BMessage(MSG_OAUTH_LOGIN));
    oauth_btn_->SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, B_SIZE_UNSET));
    oauth_status_ = new BStringView("oauth_status", B_TRANSLATE("") );
    oauth_status_->SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, B_SIZE_UNSET));

    test_btn_ = new BButton("test", B_TRANSLATE("Test connection"),
                            new BMessage(MSG_SETUP_TEST));
    status_   = new BStringView("status", B_TRANSLATE("") );
    status_->SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, B_SIZE_UNSET));

    model_menu_  = new BMenuField("model_menu", B_TRANSLATE("Model:"), model_popup_);
    model_field_ = new BTextControl("model", B_TRANSLATE("Model id (if not listed):"), "",
                                    new BMessage(MSG_SETUP_MODEL_CHANGED));

    finish_btn_ = new BButton("finish", B_TRANSLATE("Finish"), new BMessage(MSG_SETUP_FINISH));
    finish_btn_->MakeDefault(true);
    finish_btn_->SetEnabled(false);
    auto* skip_btn = new BButton("skip", B_TRANSLATE("Skip for now"),
                                 new BMessage(B_QUIT_REQUESTED));

    const float label_w = 150.0f;
    id_field_->SetDivider(label_w);
    key_field_->SetDivider(label_w);
    url_field_->SetDivider(label_w);
    type_field_->SetDivider(label_w);
    model_menu_->SetDivider(label_w);
    model_field_->SetDivider(label_w);

    BLayoutBuilder::Group<>(this, B_VERTICAL, B_USE_DEFAULT_SPACING)
        .SetInsets(B_USE_WINDOW_INSETS)
        .Add(intro1)
        .Add(intro2)
        .Add(type_field_)
        .Add(id_field_)
        .Add(key_field_)
        .Add(url_field_)
        .Add(url_hint_)
        .Add(oauth_btn_)
        .Add(oauth_status_)
        .AddGroup(B_HORIZONTAL)
            .Add(test_btn_)
            .Add(status_)
            .End()
        .Add(model_menu_)
        .Add(model_field_)
        .AddGlue()
        .AddGroup(B_HORIZONTAL)
            .AddGlue()
            .Add(skip_btn)
            .Add(finish_btn_)
            .End()
        .End();

    _UpdateTypeUI();
    CenterOnScreen();
}

void
SetupWindow::_SetStatus(const std::string& text)
{
    status_->SetText(text.c_str());
}

bool
SetupWindow::_CollectDraft(std::string& id, haicode::ProviderConfig& cfg,
                           std::string& type) const
{
    const char* type_s = "anthropic";
    if (BMenuItem* marked = type_field_->Menu()->FindMarked())
        if (marked->Message())
            marked->Message()->FindString("type", &type_s);
    type = type_s;
    id = trim(id_field_->Text());
    if (id.empty()) id = type;
    cfg.type = type;
    cfg.api_key = type == "chatgpt" ? "" : trim(key_field_->Text());
    cfg.base_url = type == "chatgpt" ? "" : trim(url_field_->Text());
    return true;
}

void
SetupWindow::_UpdateTypeUI()
{
    std::string id, type;
    haicode::ProviderConfig cfg;
    _CollectDraft(id, cfg, type);
    // Switching type resets the endpoint to that type's default and the id
    // to the type when it still carries the previous type's name.
    if (id_field_->Text()[0] == '\0' || type_entry(id)->value == id)
        id_field_->SetText(type.c_str());
    url_field_->SetText(haicode::provider_default_base_url(type).c_str());
    if (haicode::codex_auth_signed_in())
        oauth_status_->SetText(B_TRANSLATE("Signed in"));
    else
        oauth_status_->SetText(B_TRANSLATE("Not signed in"));

    const bool chatgpt = type == "chatgpt";
    // Edge-triggered on last-applied state: Hide()/Show() nest (hide count)
    // and IsHidden() is true for every child before the window is shown.
    if (chatgpt != oauth_visible_) {
        if (chatgpt) oauth_btn_->Show(); else oauth_btn_->Hide();
        if (chatgpt) oauth_status_->Show(); else oauth_status_->Hide();
        oauth_visible_ = chatgpt;
    }
    if (chatgpt == key_visible_) {
        for (BView* v : {static_cast<BView*>(key_field_), static_cast<BView*>(url_field_),
                         static_cast<BView*>(url_hint_)})
            chatgpt ? v->Hide() : v->Show();
        key_visible_ = !chatgpt;
    }
    _FillModels({}, false);
    _SetStatus("");
}

void
SetupWindow::_FillModels(const std::vector<std::string>& models, bool live)
{
    // Keep what the user picked, if it is still offered.
    std::string picked;
    if (BMenuItem* marked = model_popup_->FindMarked())
        picked = marked->Label();
    while (BMenuItem* item = model_popup_->RemoveItem((int32)0))
        delete item;
    for (const auto& m : models) {
        auto* mi = new BMenuItem(m.c_str(), new BMessage(MSG_SETUP_MODEL_CHANGED));
        model_popup_->AddItem(mi);
        if (mi->Label() == picked) mi->SetMarked(true);
    }
    if (!model_popup_->FindMarked() && model_popup_->CountItems() > 0)
        model_popup_->ItemAt(0)->SetMarked(true);
    const char* const* label = live
        ? nullptr : nullptr;
    (void)label;
    BString title(B_TRANSLATE("Model:"));
    if (live)
        title << " " << B_TRANSLATE("(from server)");
    else if (!models.empty())
        title << " " << B_TRANSLATE("(suggested, not verified)");
    model_menu_->SetLabel(title.String());
    models_live_ = live;
    finish_btn_->SetEnabled(model_popup_->FindMarked() != nullptr
                            || !trim(model_field_->Text()).empty());
}

void
SetupWindow::_StartTest()
{
    if (worker_.joinable()) return;
    std::string id, type;
    haicode::ProviderConfig cfg;
    _CollectDraft(id, cfg, type);
    // A draft registry owns a private HttpClient per provider, so the test
    // never touches the live engine's providers.
    auto registry = make_provider_registry({{id, cfg}});
    auto provider = registry->get(id);
    if (!provider) {
        _SetStatus(type == "chatgpt" ? B_TRANSLATE("Sign in with ChatGPT first.")
                                     : B_TRANSLATE("Enter an API key first."));
        return;
    }
    draft_ = provider;
    const uint32_t gen = ++generation_;
    test_btn_->SetEnabled(false);
    _SetStatus(B_TRANSLATE("Testing the connection…"));
    BMessenger me(this);
    worker_ = std::thread([provider, gen, me]() {
        std::string err;
        auto models = provider->list_models(err);
        BMessage reply(MSG_SETUP_TEST_DONE);
        reply.AddInt32("generation", (int32_t)gen);
        reply.AddString("error", err.c_str());
        for (auto& m : models) reply.AddString("model", m.c_str());
        me.SendMessage(&reply);
    });
}

void
SetupWindow::_CancelTest()
{
    ++generation_;  // any reply still in flight is stale
    if (draft_) draft_->cancel();
    if (worker_.joinable()) worker_.join();
    draft_.reset();
    if (test_btn_) test_btn_->SetEnabled(true);
}

void
SetupWindow::_Finish()
{
    std::string id, type;
    haicode::ProviderConfig cfg;
    _CollectDraft(id, cfg, type);
    std::string model = trim(model_field_->Text());
    if (model.empty()) {
        if (BMenuItem* marked = model_popup_->FindMarked())
            model = marked->Label();
    }
    if (model.empty()) return;
    BMessage apply(MSG_SETUP_APPLY);
    apply.AddString("provider_id", id.c_str());
    apply.AddString("type", type.c_str());
    apply.AddString("api_key", cfg.api_key.c_str());
    apply.AddString("base_url", cfg.base_url.c_str());
    apply.AddString("model", model.c_str());
    app_.SendMessage(&apply);
    Quit();
}

void
SetupWindow::MessageReceived(BMessage* msg)
{
    switch (msg->what) {
        case MSG_SETUP_TYPE_CHANGED:
            _CancelTest();
            _UpdateTypeUI();
            break;
        case MSG_SETUP_DRAFT_CHANGED:
            // An edit invalidates an earlier test's results.
            if (worker_.joinable()) _CancelTest();
            _SetStatus("");
            _FillModels({}, false);
            break;
        case MSG_SETUP_MODEL_CHANGED:
            finish_btn_->SetEnabled(model_popup_->FindMarked() != nullptr
                                    || !trim(model_field_->Text()).empty());
            break;
        case MSG_SETUP_TEST:
            _StartTest();
            break;
        case MSG_SETUP_TEST_DONE: {
            int32 gen = 0;
            msg->FindInt32("generation", &gen);
            if (worker_.joinable()) worker_.join();
            draft_.reset();
            test_btn_->SetEnabled(true);
            if ((uint32_t)gen != generation_) break;  // stale: edited since
            const char* err = nullptr;
            msg->FindString("error", &err);
            std::vector<std::string> models;
            const char* m = nullptr;
            for (int32 i = 0; msg->FindString("model", i, &m) == B_OK; ++i)
                if (m) models.push_back(m);
            if (err && *err) {
                const haicode::ErrorReport r =
                    haicode::classify_failure(err, haicode::ErrorCategory::Provider);
                _SetStatus(present_failure(haicode::error_category_name(r.category),
                                           r.reason, r.detail).text());
                _FillModels({}, false);
            } else if (models.empty()) {
                _SetStatus(B_TRANSLATE("Connected, but the server listed no models."));
                _FillModels({}, false);
            } else {
                BString ok(B_TRANSLATE("Connected — "));
                ok << (uint32)models.size() << B_TRANSLATE(" models found.");
                _SetStatus(ok.String());
                _FillModels(models, true);
            }
            break;
        }
        case MSG_SETUP_FINISH:
            _Finish();
            break;
        case MSG_OAUTH_LOGIN: {
            if (!oauth_btn_->IsEnabled()) break;
            oauth_btn_->SetEnabled(false);
            oauth_status_->SetText(B_TRANSLATE("Waiting for sign-in in your browser…"));
            BMessenger me(this);
            std::thread([me]() {
                haicode::CodexAuth auth;
                std::string err;
                bool ok = haicode::codex_run_browser_login(auth, err);
                BMessage reply(MSG_OAUTH_RESULT);
                reply.AddBool("ok", ok);
                if (ok) reply.AddString("account_id", auth.account_id.c_str());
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
                BString s(B_TRANSLATE("Signed in"));
                if (acct && *acct) s << " — " << acct;
                oauth_status_->SetText(s.String());
            } else {
                oauth_status_->SetText(B_TRANSLATE("Sign-in failed"));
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

bool
SetupWindow::QuitRequested()
{
    _CancelTest();
    return true;
}
