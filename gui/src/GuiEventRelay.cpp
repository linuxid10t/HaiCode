#include "GuiEventRelay.h"
#include "Messages.h"

#include <Message.h>
#include <Messenger.h>

#include <haicode/events.h>

#include <string>
#include <mutex>
#include <nlohmann/json.hpp>

using json = nlohmann::json;
using namespace haicode;
using namespace haicode::events;

GuiEventRelay::GuiEventRelay(BMessenger main_window,
                             SessionEventBus& bus,
                             const std::string& active_session_id)
    : main_window_(main_window)
    , bus_(bus)
    , active_session_id_(active_session_id)
{
}

void
GuiEventRelay::set_active_session(const std::string& sid)
{
    std::lock_guard<std::mutex> lock(mu_);
    active_session_id_ = sid;
}

bool
GuiEventRelay::is_active_session(const std::string& sid)
{
    std::lock_guard<std::mutex> lock(mu_);
    return sid == active_session_id_;
}

// Where a delta sits in its step's stream: MainWindow uses (session, step,
// offset) to drop deltas that a mid-stream transcript load already covers.
void
GuiEventRelay::_AddStreamPosition(BMessage& msg, const std::string& sid,
                                  const json& data)
{
    msg.AddString("session_id", sid.c_str());
    msg.AddString("step_id", data.value("assistant_message_id", "").c_str());
    msg.AddInt64("offset", data.value("offset", int64_t(-1)));
}

void
GuiEventRelay::attach()
{
    bus_.subscribe(EventType::Prompted, [this](const json& data) {
        std::string sid = data.value("session_id", "");
        if (!is_active_session(sid)) return;
        BMessage msg(MSG_PROMPT_STARTED);
        msg.AddString("session_id", sid.c_str());
        msg.AddInt64("row_gen", data.value("row_gen", int64_t(0)));
        msg.AddString("text", data.value("text", "").c_str());
        if (data.contains("attachments"))
            for (const auto& name : data["attachments"])
                msg.AddString("attachment", name.get<std::string>().c_str());
        main_window_.SendMessage(&msg);
    });

    // TextDelta → MSG_TEXT_DELTA
    bus_.subscribe(EventType::TextDelta, [this](const json& data) {
        std::string sid = data.value("session_id", "");
        if (!is_active_session(sid)) return;

        std::string delta = data.value("delta", "");
        BMessage msg(MSG_TEXT_DELTA);
        msg.AddString("delta", delta.c_str());
        _AddStreamPosition(msg, sid, data);
        main_window_.SendMessage(&msg);
    });

    // ReasoningDelta → MSG_REASONING_DELTA (thinking bubble)
    bus_.subscribe(EventType::ReasoningDelta, [this](const json& data) {
        std::string sid = data.value("session_id", "");
        if (!is_active_session(sid)) return;

        std::string delta = data.value("delta", "");
        BMessage msg(MSG_REASONING_DELTA);
        msg.AddString("delta", delta.c_str());
        _AddStreamPosition(msg, sid, data);
        main_window_.SendMessage(&msg);
    });

    // TextEnded → MSG_TEXT_DELTA with empty string signals end (use MSG_STEP_ENDED handling)
    // We use a separate EndStreaming signal via MSG_STEP_ENDED

    // ToolCalled → MSG_TOOL_CALLED
    bus_.subscribe(EventType::ToolCalled, [this](const json& data) {
        std::string sid = data.value("session_id", "");
        if (!is_active_session(sid)) return;

        std::string tool_name   = data.value("tool_name", "");
        std::string input_json;
        if (data.contains("input")) {
            try { input_json = data["input"].dump(2); } catch (...) {}
        }

        BMessage msg(MSG_TOOL_CALLED);
        msg.AddString("session_id", sid.c_str());
        msg.AddInt64("row_gen", data.value("row_gen", int64_t(0)));
        msg.AddString("tool_name",  tool_name.c_str());
        msg.AddString("input_json", input_json.c_str());
        main_window_.SendMessage(&msg);
    });

    // ToolSuccess → MSG_TOOL_RESULT (success)
    bus_.subscribe(EventType::ToolSuccess, [this](const json& data) {
        std::string sid = data.value("session_id", "");
        if (!is_active_session(sid)) return;

        std::string output = data.value("output", "");
        BMessage msg(MSG_TOOL_RESULT);
        msg.AddString("session_id", sid.c_str());
        msg.AddInt64("row_gen", data.value("row_gen", int64_t(0)));
        msg.AddString("output",  output.c_str());
        msg.AddBool("success",   true);
        msg.AddString("call_id", data.value("call_id", "").c_str());
        msg.AddBool("replaces_result", data.value("replaces_result", false));
        main_window_.SendMessage(&msg);
    });

    // ToolFailed → MSG_TOOL_RESULT (failure)
    bus_.subscribe(EventType::ToolFailed, [this](const json& data) {
        std::string sid = data.value("session_id", "");
        if (!is_active_session(sid)) return;

        std::string error = data.value("error", "");
        BMessage msg(MSG_TOOL_RESULT);
        msg.AddString("session_id", sid.c_str());
        msg.AddInt64("row_gen", data.value("row_gen", int64_t(0)));
        msg.AddString("output",  error.c_str());
        msg.AddBool("success",   false);
        msg.AddString("call_id", data.value("call_id", "").c_str());
        main_window_.SendMessage(&msg);
    });

    // StepEnded → MSG_STEP_ENDED
    bus_.subscribe(EventType::StepEnded, [this](const json& data) {
        std::string sid = data.value("session_id", "");
        if (!is_active_session(sid)) return;

        std::string finish_reason = data.value("finish_reason", "");
        int32 input_tokens  = 0;
        int32 output_tokens = 0;
        int32 cache_read    = 0;
        int32 cache_write   = 0;
        double cost_usd = 0.0;
        if (data.contains("usage") && data["usage"].is_object()) {
            // "input" is the UNCACHED bucket; the cache buckets ride along
            // so the strip can show the whole prompt and its hit rate.
            input_tokens  = data["usage"].value("input",  0);
            cache_read    = data["usage"].value("cache_read",  0);
            cache_write   = data["usage"].value("cache_write", 0);
            // Generated tokens shown to the user include reasoning (the
            // usage buckets keep them separate for pricing).
            output_tokens = data["usage"].value("output", 0)
                          + data["usage"].value("reasoning", 0);
            cost_usd      = data["usage"].value("cost_usd", 0.0);
        }
        BMessage msg(MSG_STEP_ENDED);
        msg.AddString("finish_reason", finish_reason.c_str());
        msg.AddInt32("usage_input",  input_tokens);
        msg.AddInt32("usage_output", output_tokens);
        msg.AddInt32("usage_cache_read",  cache_read);
        msg.AddInt32("usage_cache_write", cache_write);
        // Absent when the step was interrupted before any usage report.
        if (data.contains("context_tokens"))
            msg.AddInt32("context_tokens", data.value("context_tokens", 0));
        msg.AddDouble("cost_usd",    cost_usd);
        main_window_.SendMessage(&msg);
    });

    // CostUpdated → MSG_COST_UPDATED (persisted totals after every cost
    // write, including title/compaction/image-description calls).
    bus_.subscribe(EventType::CostUpdated, [this](const json& data) {
        std::string sid = data.value("session_id", "");
        if (!is_active_session(sid)) return;
        BMessage msg(MSG_COST_UPDATED);
        msg.AddDouble("cost_usd", data.value("cost_usd", 0.0));
        msg.AddInt32("input",  data.value("input", 0));
        msg.AddInt32("output", data.value("output", 0)
                             + data.value("reasoning", 0));
        msg.AddInt32("cache_read",  data.value("cache_read", 0));
        msg.AddInt32("cache_write", data.value("cache_write", 0));
        main_window_.SendMessage(&msg);
    });

    // CostProgress → MSG_COST_PROGRESS (throttled in-flight estimate).
    bus_.subscribe(EventType::CostProgress, [this](const json& data) {
        std::string sid = data.value("session_id", "");
        if (!is_active_session(sid)) return;
        BMessage msg(MSG_COST_PROGRESS);
        msg.AddDouble("provisional_cost_usd",
                      data.value("provisional_cost_usd", 0.0));
        main_window_.SendMessage(&msg);
    });

    // StepStarted → MSG_STEP_STARTED (so the UI can flip the thinking
    // indicator on before the first text delta arrives)
    bus_.subscribe(EventType::StepStarted, [this](const json& data) {
        std::string sid = data.value("session_id", "");
        if (!is_active_session(sid)) return;

        BMessage msg(MSG_STEP_STARTED);
        msg.AddString("session_id", sid.c_str());
        msg.AddString("step_id", data.value("assistant_message_id", "").c_str());
        main_window_.SendMessage(&msg);
    });

    // PromptQueued → MSG_PROMPT_QUEUED: submitted while the turn runs; the
    // engine will run it as its own turn when the current one ends.
    bus_.subscribe(EventType::PromptQueued, [this](const json& data) {
        std::string sid = data.value("session_id", "");
        if (!is_active_session(sid)) return;

        BMessage msg(MSG_PROMPT_QUEUED);
        msg.AddInt32("queued_count", data.value("queued_count", 1));
        main_window_.SendMessage(&msg);
    });

    // TurnEnded → MSG_TURN_ENDED: the foreground runner (including any
    // queued turns) finished and the session went idle. Authoritative idle
    // signal — StepEnded only reports per-step usage.
    bus_.subscribe(EventType::TurnEnded, [this](const json& data) {
        std::string sid = data.value("session_id", "");
        if (!is_active_session(sid)) return;

        BMessage msg(MSG_TURN_ENDED);
        main_window_.SendMessage(&msg);
    });

    // StepFailed → MSG_STEP_FAILED. The raw "error" text can carry response
    // bodies or echoed credentials, so MainWindow renders only the
    // classified category/reason/detail; "error" rides along for the log.
    bus_.subscribe(EventType::StepFailed, [this](const json& data) {
        std::string sid = data.value("session_id", "");
        if (!is_active_session(sid)) return;

        std::string error = data.value("error", "");
        BMessage msg(MSG_STEP_FAILED);
        msg.AddString("error", error.c_str());
        msg.AddString("category", data.value("category", "").c_str());
        msg.AddString("reason", data.value("reason", "").c_str());
        msg.AddString("detail", data.value("detail", "").c_str());
        main_window_.SendMessage(&msg);
    });

    // PlanProposed → MSG_PLAN_PROPOSED
    bus_.subscribe(EventType::PlanProposed, [this](const json& data) {
        std::string sid = data.value("session_id", "");
        if (!is_active_session(sid)) return;

        std::string plan = data.value("plan", "");
        std::string path = data.value("path", "");
        BMessage msg(MSG_PLAN_PROPOSED);
        msg.AddString("plan", plan.c_str());
        msg.AddString("path", path.c_str());
        main_window_.SendMessage(&msg);
    });

    // TodoUpdated → MSG_TODOS_UPDATED
    // Pack the list as parallel repeated-string fields; MainWindow rebuilds.
    bus_.subscribe(EventType::TodoUpdated, [this](const json& data) {
        std::string sid = data.value("session_id", "");
        if (!is_active_session(sid)) return;

        BMessage msg(MSG_TODOS_UPDATED);
        if (data.contains("todos") && data["todos"].is_array()) {
            for (auto& t : data["todos"]) {
                msg.AddString("todo_content", t.value("content",    "").c_str());
                msg.AddString("todo_active", t.value("activeForm", "").c_str());
                msg.AddString("todo_status", t.value("status",     "pending").c_str());
            }
        }
        main_window_.SendMessage(&msg);
    });

    bus_.subscribe(EventType::BuildHookStarted, [this](const json& data) {
        std::string sid = data.value("session_id", "");
        if (!is_active_session(sid)) return;
        BMessage msg(MSG_BUILD_HOOK_START);
        msg.AddString("session_id", sid.c_str());
        msg.AddString("call_id", data.value("call_id", "").c_str());
        main_window_.SendMessage(&msg);
    });

    // BuildHookResult → MSG_BUILD_HOOK
    bus_.subscribe(EventType::BuildHookResult, [this](const json& data) {
        std::string sid = data.value("session_id", "");
        if (!is_active_session(sid)) return;

        BMessage msg(MSG_BUILD_HOOK);
        msg.AddString("session_id", sid.c_str());
        msg.AddString("call_id", data.value("call_id", "").c_str());
        msg.AddBool("success",   data.value("success", false));
        msg.AddInt32("exit_code", data.value("exit_code", -1));
        main_window_.SendMessage(&msg);
    });

    // Compaction stays live across session switches; MainWindow scopes its effects.
    bus_.subscribe(EventType::CompactionStarted, [this](const json& data) {
        std::string sid = data.value("session_id", "");
        if (sid.empty()) return;

        BMessage msg(MSG_COMPACTION);
        msg.AddString("session_id", sid.c_str());
        msg.AddString("phase", "start");
        msg.AddInt32("prev_input_tokens", data.value("prev_input_tokens", 0));
        msg.AddInt32("threshold", data.value("threshold", 0));
        main_window_.SendMessage(&msg);
    });
    bus_.subscribe(EventType::CompactionProgress, [this](const json& data) {
        std::string sid = data.value("session_id", "");
        if (sid.empty()) return;

        BMessage msg(MSG_COMPACTION);
        msg.AddString("session_id", sid.c_str());
        msg.AddString("phase", "progress");
        msg.AddInt32("percent", data.value("percent", 0));
        main_window_.SendMessage(&msg);
    });
    bus_.subscribe(EventType::CompactionEnded, [this](const json& data) {
        std::string sid = data.value("session_id", "");
        if (sid.empty()) return;

        BMessage msg(MSG_COMPACTION);
        msg.AddString("session_id", sid.c_str());
        msg.AddString("phase", "end");
        msg.AddString("status", data.value("status", "").c_str());
        msg.AddString("checkpoint_id", data.value("checkpoint_id", "").c_str());
        msg.AddString("summary", data.value("summary", "").c_str());
        msg.AddInt32("messages_before", data.value("messages_before", 0));
        msg.AddInt32("messages_after",  data.value("messages_after",  0));
        msg.AddInt32("context_tokens",  data.value("context_tokens",  0));
        main_window_.SendMessage(&msg);
    });

    // Interrupted acknowledges cancellation; TurnEnded signals completion.
    bus_.subscribe(EventType::Interrupted, [this](const json& data) {
        std::string sid = data.value("session_id", "");
        if (!is_active_session(sid)) return;

        BMessage msg(MSG_INTERRUPTED);
        msg.AddString("session_id", sid.c_str());
        msg.AddInt32("discarded", data.value("discarded", 0));
        main_window_.SendMessage(&msg);
    });

    // AskUserRequested → MSG_ASK_USER_REQ (question with radio options + custom text)
    bus_.subscribe(EventType::AskUserRequested, [this](const json& data) {
        std::string sid = data.value("session_id", "");
        if (!is_active_session(sid)) return;

        std::string call_id = data.value("call_id", "");
        std::string question = data.value("question", "");

        // Pack options as repeated string fields
        BMessage msg(MSG_ASK_USER_REQ);
        msg.AddString("call_id", call_id.c_str());
        msg.AddString("question", question.c_str());
        if (data.contains("options") && data["options"].is_array()) {
            for (auto& opt : data["options"]) {
                msg.AddString("option", opt.get<std::string>().c_str());
            }
        }
        main_window_.SendMessage(&msg);
    });

    // PermissionRequested → published by the engine for activity logging.
    // Approval delivery does NOT flow through the bus: the PermissionGate's
    // ask callback routes through PermissionRequestBroker (owned by
    // HaiCodeApp), whose delivery callback posts MSG_PERMISSION_REQ straight
    // to MainWindow. This subscription only feeds the activity log.
    bus_.subscribe(EventType::PermissionRequested, [this](const json& data) {
        std::string sid = data.value("session_id", "");
        if (!is_active_session(sid)) return;
    });

    // SessionRenamed → MSG_SESSION_RENAMED. Not gated on is_active_session:
    // the renamed session may not be the active one but still appears in the
    // sidebar, so the list must refresh regardless.
    bus_.subscribe(EventType::SessionRenamed, [this](const json& data) {
        std::string title = data.value("title", "");
        BMessage msg(MSG_SESSION_RENAMED);
        msg.AddString("title", title.c_str());
        main_window_.SendMessage(&msg);
    });
}
