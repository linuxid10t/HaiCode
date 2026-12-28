#pragma once
#include "types.h"
#include <string>
#include <functional>
#include <map>
#include <vector>
#include <mutex>
#include <nlohmann/json.hpp>

namespace haicode {
namespace events {

enum class EventType {
    Prompted,
    PromptQueued,
    TurnEnded,
    StepStarted,
    StepEnded,
    StepFailed,
    TextStarted,
    TextDelta,
    TextEnded,
    ReasoningStarted,
    ReasoningDelta,
    ReasoningEnded,
    ToolInputStarted,
    ToolInputDelta,
    ToolInputEnded,
    ToolCalled,
    ToolProgress,
    ToolSuccess,
    ToolFailed,
    CompactionStarted,
    CompactionProgress,
    CompactionEnded,
    InterruptRequested,
    Interrupted,
    PermissionRequested,
    PermissionGranted,
    PlanProposed,
    // The session's proposal was retired without a user decision (the model
    // called discard_plan), so an open review is stale. {session_id, path}
    PlanWithdrawn,
    TodoUpdated,
    BuildHookStarted,
    BuildHookResult,
    AskUserRequested,
    SessionRenamed,
    // Authoritative session totals (cost + token buckets) re-read from the
    // store after EVERY cost write — agentic steps and maintenance calls
    // (title, compaction summary, image description) alike — so frontends
    // never drift from the persisted total.
    CostUpdated,
    // Throttled provisional cost of the in-flight request while it streams
    // ("provisional_cost_usd", an estimate); superseded by CostUpdated.
    CostProgress,
};

struct BaseEvent {
    EventType type;
    std::string session_id;
    int64_t timestamp_ms = 0;
};

struct Prompted : BaseEvent {
    std::string user_message_id;
    std::string text;
};

// A prompt arrived while the session's turn was still running; the engine
// queued it and will run it as its own turn when the current one ends.
struct PromptQueued : BaseEvent {
    std::string text;
    int queued_count = 0;
};

// The session's foreground runner finished its final step (after all tool
// results are persisted) and no queued prompt followed it. Usage accounting
// arrives per step in StepEnded; this only signals worker completion.
struct TurnEnded : BaseEvent {
};

struct StepStarted : BaseEvent {
    std::string assistant_message_id;
    std::string model_id;
};

struct StepEnded : BaseEvent {
    std::string assistant_message_id;
    std::string finish_reason;  // "end_turn", "tool_use", "max_tokens"
    TokenUsage usage;
    int context_tokens = 0;
};

struct StepFailed : BaseEvent {
    std::string error;
};

struct TextDelta : BaseEvent {
    std::string assistant_message_id;
    std::string text_id;
    std::string delta;
};

struct TextEnded : BaseEvent {
    std::string assistant_message_id;
    std::string text_id;
    std::string full_text;
};

struct ToolCalled : BaseEvent {
    std::string assistant_message_id;
    std::string call_id;
    std::string tool_name;
    nlohmann::json input;
};

struct ToolSuccess : BaseEvent {
    std::string call_id;
    std::string output;
};

struct ToolFailed : BaseEvent {
    std::string call_id;
    std::string error;
};

struct PermissionRequested : BaseEvent {
    std::string call_id;
    std::string action;
    std::string resource;
    nlohmann::json tool_input;
};

} // namespace events

// Thread-safe event bus
class SessionEventBus {
public:
    using Handler = std::function<void(const nlohmann::json&)>;

    void subscribe(events::EventType type, Handler handler);
    void unsubscribe_all();

    void publish(events::EventType type, const nlohmann::json& data);

private:
    std::map<events::EventType, std::vector<Handler>> handlers_;
    std::mutex mu_;
};

} // namespace haicode
