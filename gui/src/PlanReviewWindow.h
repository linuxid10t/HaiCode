#pragma once

#include <Window.h>
#include <Messenger.h>

#include <string>

class PlanReviewWindow : public BWindow {
public:
    PlanReviewWindow(const std::string& plan_markdown,
                     const std::string& plan_path,
                     const std::string& session_id,
                     BMessenger reply_target);

    void MessageReceived(BMessage* msg) override;
    bool QuitRequested() override;

    void SetOrigin(const std::string& label, const std::string& call, const std::string& path) {
        SetTitle((std::string(Title()) + " — " + label).c_str());
        call_id_ = call;
        path_ = path;
    }

private:
    std::string call_id_, path_;
    void _SendDecision(bool approved);

    BMessenger   reply_target_;
    std::string  session_id_;
    bool         decided_ = false;
};
