#include "SetupWindow.h"
#include "Messages.h"
#include "ErrorPresenter.h"
#include "ProviderSetup.h"
#include "SetupWindowState.h"

#include <Box.h>
#include <Button.h>
#include <Catalog.h>
#include <CheckBox.h>
#include <GridLayout.h>
#include <LayoutBuilder.h>
#include <MenuField.h>
#include <Menu.h>
#include <Message.h>
#include <Messenger.h>
#include <PopUpMenu.h>
#include <String.h>
#include <StringView.h>
#include <TextControl.h>
#include <TextView.h>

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
const uint32 MSG_ADVANCED = 'STad';
const uint32 MSG_MANUAL = 'STma';

struct TypeEntry { const char* label; const char* value; };
const TypeEntry kTypes[] = {
    {B_TRANSLATE("Anthropic"), "anthropic"},
    {B_TRANSLATE("OpenAI-compatible"), "openai"},
    {B_TRANSLATE("ChatGPT (Experimental)"), "chatgpt"},
    {B_TRANSLATE("Ollama"), "ollama"},
    {B_TRANSLATE("vLLM"), "vllm"},
    {B_TRANSLATE("OpenRouter"), "openrouter"},
    {B_TRANSLATE("LM Studio"), "lmstudio"},
    {B_TRANSLATE("llama.cpp"), "llamacpp"},
};

std::string trim(std::string s) {
    size_t a = s.find_first_not_of(" \t");
    if (a == std::string::npos) return "";
    return s.substr(a, s.find_last_not_of(" \t") - a + 1);
}

void show_field(BView* view, bool visible)
{
    // Ignore the window's visibility before Show(); Hide() calls nest.
    if (view->IsHidden(view) == visible) {
        if (visible) view->Show(); else view->Hide();
    }
}

} // namespace

SetupWindow::SetupWindow(BMessenger app)
    : BWindow(BRect(0, 0, 540, 0), B_TRANSLATE("Set up a provider"),
              B_TITLED_WINDOW,
              B_NOT_RESIZABLE | B_AUTO_UPDATE_SIZE_LIMITS | B_CLOSE_ON_ESCAPE)
    , app_(app)
{
    auto* heading = new BStringView("heading", B_TRANSLATE("Welcome to HaiCode"));
    heading->SetFont(be_bold_font);
    auto* intro = new BStringView("intro",
        B_TRANSLATE("Choose a model provider to get started. You can change these settings later."));
    auto* types = new BPopUpMenu("type_menu");
    for (const auto& t : kTypes) {
        auto* m = new BMessage(MSG_SETUP_TYPE_CHANGED);
        m->AddString("type", t.value);
        types->AddItem(new BMenuItem(t.label, m));
    }
    types->ItemAt(0)->SetMarked(true);
    type_field_ = new BMenuField("type_field", B_TRANSLATE("Provider:"), types);
    id_field_ = new BTextControl("id", B_TRANSLATE("Provider ID:"), "", nullptr);
    key_field_ = new BTextControl("api_key", B_TRANSLATE("API key:"), "", nullptr);
    key_field_->TextView()->HideTyping(true);
    url_field_ = new BTextControl("base_url", B_TRANSLATE("Base URL:"), "", nullptr);
    for (auto* field : {id_field_, key_field_, url_field_})
        field->SetModificationMessage(new BMessage(MSG_SETUP_DRAFT_CHANGED));
    oauth_btn_ = new BButton("oauth", B_TRANSLATE("Sign in with ChatGPT…"),
                             new BMessage(MSG_OAUTH_LOGIN));
    oauth_status_ = new BStringView("oauth_status", "");
    advanced_ = new BCheckBox("advanced", B_TRANSLATE("Advanced settings"),
                              new BMessage(MSG_ADVANCED));
    test_btn_ = new BButton("test", B_TRANSLATE("Test connection"), new BMessage(MSG_SETUP_TEST));
    status_ = new BTextView("status");
    status_->MakeEditable(false);
    status_->SetWordWrap(true);
    status_->SetViewUIColor(B_PANEL_BACKGROUND_COLOR);
    status_->SetLowUIColor(B_PANEL_BACKGROUND_COLOR);
    auto color = ui_color(B_PANEL_TEXT_COLOR);
    status_->SetFontAndColor(be_plain_font, B_FONT_ALL, &color);

    model_popup_ = new BPopUpMenu(B_TRANSLATE("Test connection to load models"));
    model_menu_ = new BMenuField("model_menu", B_TRANSLATE("Model:"), model_popup_);
    model_field_ = new BTextControl("model", B_TRANSLATE("Model ID:"), "", nullptr);
    model_field_->SetModificationMessage(new BMessage(MSG_SETUP_MODEL_CHANGED));
    manual_ = new BCheckBox("manual", B_TRANSLATE("Enter model ID manually"),
                            new BMessage(MSG_MANUAL));
    finish_btn_ = new BButton("finish", B_TRANSLATE("Finish"), new BMessage(MSG_SETUP_FINISH));
    finish_btn_->MakeDefault(true);
    auto* skip = new BButton("skip", B_TRANSLATE("Skip for now"), new BMessage(B_QUIT_REQUESTED));

    auto* provider = new BBox("provider");
    provider->SetLabel(B_TRANSLATE("Provider"));
    auto* model = new BBox("model_box");
    model->SetLabel(B_TRANSLATE("Model"));
    BGridLayout *connectionGrid, *modelGrid;
    BLayoutBuilder::Grid<>(provider)
        .GetLayout(&connectionGrid)
        .SetInsets(B_USE_DEFAULT_SPACING)
        .SetColumnWeight(0, 0)
        .AddMenuField(type_field_, 0, 0)
        .AddTextControl(key_field_, 0, 1)
        .AddTextControl(url_field_, 0, 2)
        .Add(oauth_btn_, 1, 3)
        .Add(oauth_status_, 1, 4)
        .Add(advanced_, 1, 5)
        .AddTextControl(id_field_, 0, 6)
        .Add(test_btn_, 1, 7);
    BLayoutBuilder::Grid<>(model)
        .GetLayout(&modelGrid)
        .SetInsets(B_USE_DEFAULT_SPACING)
        .SetColumnWeight(0, 0)
        .AddMenuField(model_menu_, 0, 0)
        .AddTextControl(model_field_, 0, 1)
        .Add(manual_, 1, 2);
    float labelWidth = 0;
    for (auto* grid : {connectionGrid, modelGrid}) {
        for (int32 row = 0; row < grid->CountRows(); ++row) {
            auto* label = grid->ItemAt(0, row);
            if (label && label != grid->ItemAt(1, row) && label->MinSize().width > labelWidth)
                labelWidth = label->MinSize().width;
        }
    }
    for (auto* grid : {connectionGrid, modelGrid}) {
        grid->SetMinColumnWidth(0, labelWidth);
        grid->SetMaxColumnWidth(0, labelWidth);
        grid->SetColumnWeight(1, 1);
        grid->SetMinColumnWidth(1, be_plain_font->Size() * 25);
    }
    connectionGrid->AlignLayoutWith(modelGrid, B_HORIZONTAL);
    BLayoutBuilder::Group<>(this, B_VERTICAL, B_USE_DEFAULT_SPACING)
        .SetInsets(B_USE_WINDOW_INSETS)
        .Add(heading)
        .Add(intro)
        .Add(provider)
        .Add(status_)
        .Add(model)
        .AddGroup(B_HORIZONTAL)
            .AddGlue()
            .Add(skip)
            .Add(finish_btn_)
        .End();
    _UpdateTypeUI();
    CenterOnScreen();
}

void SetupWindow::_Fit()
{
    InvalidateLayout();
    ResizeToPreferred();
    if (!IsHidden()) MoveOnScreen();
}

void SetupWindow::_SetStatus(const std::string& text)
{
    status_->SetText(text.c_str());
    show_field(status_, !text.empty());
    _Fit();
}

bool SetupWindow::_CollectDraft(std::string& id, haicode::ProviderConfig& cfg,
                                std::string& type) const
{
    type = current_type_;
    id = trim(id_field_->Text());
    if (id.empty()) id = type;
    cfg.type = type;
    cfg.api_key = type == "chatgpt" ? "" : trim(key_field_->Text());
    cfg.base_url = type == "chatgpt" ? "" : trim(url_field_->Text());
    return true;
}

void SetupWindow::_UpdateFields()
{
    auto fields = setup::visible_fields(current_type_, advanced_->Value() == B_CONTROL_ON);
    show_field(id_field_, fields.id);
    show_field(key_field_, fields.key);
    show_field(url_field_, fields.url);
    show_field(oauth_btn_, fields.oauth);
    show_field(oauth_status_, fields.oauth);
}

void SetupWindow::_UpdateTypeUI()
{
    auto* marked = type_field_->Menu()->FindMarked();
    const char* type = nullptr;
    if (!marked || marked->Message()->FindString("type", &type) != B_OK || current_type_ == type)
        return;
    if (trim(id_field_->Text()).empty() || trim(id_field_->Text()) == current_type_)
        id_field_->SetText(type);
    current_type_ = type;
    key_field_->SetText("");
    url_field_->SetText(haicode::provider_default_base_url(type).c_str());
    if (current_type_ == "chatgpt" && oauth_btn_->IsEnabled())
        oauth_status_->SetText(haicode::codex_auth_signed_in() ? B_TRANSLATE("Signed in")
                                                             : B_TRANSLATE("Not signed in"));
    _UpdateFields();
    manual_->SetValue(B_CONTROL_OFF);
    model_field_->SetText("");
    _FillModels({}, false);
    _SetStatus("");
}

std::string SetupWindow::_SelectedModel() const
{
    auto* item = models_live_ ? model_popup_->FindMarked() : nullptr;
    return setup::selected_model(manual_->Value() == B_CONTROL_ON, model_field_->Text(),
                                 item ? item->Label() : "");
}

void SetupWindow::_UpdateModel()
{
    bool manual = manual_->Value() == B_CONTROL_ON;
    show_field(model_menu_, !manual);
    show_field(model_field_, manual);
    finish_btn_->SetEnabled(!_SelectedModel().empty());
}

void SetupWindow::_FillModels(const std::vector<std::string>& models, bool live)
{
    std::string picked;
    if (models_live_ && model_popup_->FindMarked()) picked = model_popup_->FindMarked()->Label();
    while (auto* item = model_popup_->RemoveItem((int32)0)) delete item;
    for (const auto& model : models) {
        auto* item = new BMenuItem(model.c_str(), new BMessage(MSG_SETUP_MODEL_CHANGED));
        model_popup_->AddItem(item);
        if (model == picked) item->SetMarked(true);
    }
    models_live_ = live && !models.empty();
    if (!models_live_) model_popup_->AddItem(new BMenuItem(model_popup_->Name(), nullptr));
    if (!model_popup_->FindMarked()) model_popup_->ItemAt(0)->SetMarked(true);
    model_menu_->SetEnabled(models_live_);
    _UpdateModel();
}

void SetupWindow::_StartTest()
{
    if (worker_.joinable()) return;
    std::string id, type;
    haicode::ProviderConfig cfg;
    _CollectDraft(id, cfg, type);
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

void SetupWindow::_CancelTest()
{
    ++generation_;
    if (draft_) draft_->cancel();
    if (worker_.joinable()) worker_.join();
    draft_.reset();
    test_btn_->SetEnabled(true);
}

void SetupWindow::_Finish()
{
    auto model = _SelectedModel();
    if (model.empty() || apply_pending_) return;
    std::string id, type;
    haicode::ProviderConfig cfg;
    _CollectDraft(id, cfg, type);
    BMessage apply(MSG_SETUP_APPLY);
    apply.AddString("provider_id", id.c_str());
    apply.AddString("type", type.c_str());
    apply.AddString("api_key", cfg.api_key.c_str());
    apply.AddString("base_url", cfg.base_url.c_str());
    apply.AddString("model", model.c_str());
    apply.AddMessenger("editor", BMessenger(this));
    apply_pending_ = app_.SendMessage(&apply) == B_OK;
}

void SetupWindow::MessageReceived(BMessage* msg)
{
    switch (msg->what) {
        case MSG_ADVANCED:
            _UpdateFields();
            _Fit();
            break;
        case MSG_MANUAL:
            _UpdateModel();
            _Fit();
            if (manual_->Value()) model_field_->MakeFocus();
            break;
        case MSG_SETUP_TYPE_CHANGED:
            _CancelTest();
            _UpdateTypeUI();
            break;
        case MSG_SETUP_DRAFT_CHANGED:
            if (worker_.joinable()) _CancelTest();
            _FillModels({}, false);
            _SetStatus("");
            break;
        case MSG_SETUP_MODEL_CHANGED:
            _UpdateModel();
            break;
        case MSG_SETUP_TEST:
            _StartTest();
            break;
        case MSG_SETUP_TEST_DONE: {
            int32 gen;
            if (msg->FindInt32("generation", &gen) != B_OK || (uint32_t)gen != generation_) break;
            if (worker_.joinable()) worker_.join();
            draft_.reset();
            test_btn_->SetEnabled(true);
            const char* err = nullptr;
            msg->FindString("error", &err);
            std::vector<std::string> models;
            const char* m = nullptr;
            for (int32 i = 0; msg->FindString("model", i, &m) == B_OK; ++i)
                if (m && *m) models.emplace_back(m);
            if (err && *err) {
                auto r = haicode::classify_failure(err, haicode::ErrorCategory::Provider);
                _FillModels({}, false);
                _SetStatus(present_failure(haicode::error_category_name(r.category),
                                           r.reason, r.detail).text());
            } else if (models.empty()) {
                _FillModels({}, false);
                _SetStatus(B_TRANSLATE("Connected, but no models were listed. Enter a model ID manually."));
            } else {
                _FillModels(models, true);
                BString ok(B_TRANSLATE("Connected — "));
                ok << (uint32)models.size() << (models.size() == 1 ? B_TRANSLATE(" model found.")
                                                                   : B_TRANSLATE(" models found."));
                _SetStatus(ok.String());
            }
            break;
        }
        case MSG_SETUP_FINISH:
            _Finish();
            break;
        case MSG_OAUTH_LOGIN: {
            if (current_type_ != "chatgpt" || !oauth_btn_->IsEnabled()) break;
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
            if (current_type_ != "chatgpt") break;
            bool ok = false;
            msg->FindBool("ok", &ok);
            if (ok) {
                _CancelTest();
                _FillModels({}, false);
                const char* acct = nullptr;
                msg->FindString("account_id", &acct);
                BString s(B_TRANSLATE("Signed in"));
                if (acct && *acct) s << " — " << acct;
                oauth_status_->SetText(s.String());
                _SetStatus("");
            } else {
                oauth_status_->SetText(B_TRANSLATE("Sign-in failed"));
            }
            break;
        }
        case MSG_CONFIG_APPLY_RESULT: {
            bool accepted = false;
            if (!apply_pending_) break;
            apply_pending_ = false;
            if (msg->FindBool("accepted", &accepted) == B_OK && accepted
                && QuitRequested()) Quit();
            break;
        }
        case B_QUIT_REQUESTED:
            if (QuitRequested()) Quit();
            break;
        default:
            BWindow::MessageReceived(msg);
    }
}

bool SetupWindow::QuitRequested()
{
    if (apply_pending_) return false;
    _CancelTest();
    return true;
}
