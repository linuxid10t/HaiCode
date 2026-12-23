#pragma once

#include <Message.h>
#include <Messenger.h>

#include <haicode/events.h>

#include <string>
#include <mutex>

class GuiEventRelay {
public:
    GuiEventRelay(BMessenger main_window,
                  haicode::SessionEventBus& bus,
                  const std::string& active_session_id);

    void attach();
    void set_active_session(const std::string& sid);

private:
    void _Send(BMessage& msg, const nlohmann::json& data) {
        if (!msg.HasString("session_id"))
            msg.AddString("session_id", data.value("session_id", "").c_str());
        main_window_.SendMessage(&msg);
    }
    bool is_active_session(const std::string& sid);
    static void _AddStreamPosition(BMessage& msg, const std::string& sid,
                                   const nlohmann::json& data);

    BMessenger               main_window_;
    haicode::SessionEventBus& bus_;
    std::string              active_session_id_;
    std::mutex               mu_;
};
