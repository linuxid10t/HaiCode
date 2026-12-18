#pragma once

#include <Messenger.h>
#include <Window.h>

#include <haicode/config.h>
#include <haicode/provider.h>

#include <memory>
#include <string>
#include <thread>
#include <vector>

class BButton;
class BMenuField;
class BPopUpMenu;
class BStringView;
class BTextControl;

// Skippable first-run provider setup: pick a provider type, enter its key
// and base URL, test the connection on request (a GET /models through a
// draft provider — never a paid generation), pick or type a model, and
// Finish. Closing the window at any point leaves everything unchanged.
// Results from an earlier test generation are ignored after any edit.
class SetupWindow : public BWindow {
public:
    // `app` receives MSG_SETUP_APPLY when the user finishes.
    explicit SetupWindow(BMessenger app);

    void MessageReceived(BMessage* msg) override;
    bool QuitRequested() override;

private:
    void _UpdateTypeUI();
    bool _CollectDraft(std::string& id, haicode::ProviderConfig& cfg,
                       std::string& type) const;
    void _StartTest();
    // Invalidates any in-flight test, cancels its provider, and joins the
    // worker (bounded: the cancel aborts the transfer from any phase).
    void _CancelTest();
    void _FillModels(const std::vector<std::string>& models, bool live);
    void _Finish();
    void _SetStatus(const std::string& text);

    void _UpdateFields();
    void _UpdateModel();
    std::string _SelectedModel() const;
    void _Fit();
    class BCheckBox* advanced_ = nullptr;
    class BCheckBox* manual_ = nullptr;
    std::string current_type_;
    BMessenger app_;
    BTextControl* id_field_    = nullptr;
    BTextControl* key_field_   = nullptr;
    BTextControl* url_field_   = nullptr;
    BTextControl* model_field_ = nullptr;
    BMenuField*   type_field_  = nullptr;
    BPopUpMenu*   model_popup_ = nullptr;
    BMenuField*   model_menu_  = nullptr;
    class BTextView* status_   = nullptr;
    BStringView*  oauth_status_ = nullptr;
    BButton*      oauth_btn_   = nullptr;
    BButton*      test_btn_    = nullptr;
    BButton*      finish_btn_  = nullptr;

    bool apply_pending_ = false;
    bool models_live_   = false;
    std::thread worker_;
    std::shared_ptr<haicode::Provider> draft_;
    uint32_t generation_ = 0;
};
