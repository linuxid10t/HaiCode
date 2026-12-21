#pragma once
#include "config.h"
#include "provider.h"
#include "tool.h"
#include <nlohmann/json.hpp>

#include <optional>
#include <string>
#include <vector>

namespace haicode {

// Robo-Buddy: a stronger "reviewer" model that critiques the worker's work
// over the Agent2Agent (A2A) v0.3.0 message shapes. The worker owns all edits;
// the reviewer only answers a focused question with bounded evidence and has
// no tools. See lib/tests/fixtures/robo_buddy/README.md for the pinned schema.

inline constexpr const char* kA2AProtocolVersion = "0.3.0";
inline constexpr int kReviewMaxEvidence = 12;
inline constexpr int kReviewMaxFindings = 3;
inline constexpr int kReviewMaxEvidenceChars = 16000;
inline constexpr int kReviewMaxFieldChars = 2000;

// System text sent to the reviewer model on every call.
extern const char* kReviewerInstructions;

// The pinned A2A spec version, exposed for the agent card and diagnostics.
inline constexpr const char* a2a_protocol_version() { return kA2AProtocolVersion; }

struct ReviewEvidence {
    std::string path;
    int start_line = 0;
    int end_line = 0;
    std::string hunk;
};

// What the worker asks. Built from the tool call's input.
struct ReviewRequest {
    std::string criterion;
    std::string question;
    std::vector<ReviewEvidence> evidence;
    std::string tests;
    // Optional per-call effort, only honoured when the config's effort_mode
    // is Agent. Empty = "no opinion" (the backend default).
    std::string reasoning_effort;
};

struct ReviewFinding {
    std::string priority;
    std::string location;
    std::string consequence;
    std::string suggestion;
};

enum class ReviewStatus { Issues, NoIssues, NeedsContext };

struct ReviewResult {
    ReviewStatus status = ReviewStatus::NoIssues;
    std::vector<ReviewFinding> findings;
    std::string question;
    bool partial = false;
};

// ---- Pure helpers (no I/O) ----

// Normalizes and validates the worker's input. Returns false with a reason
// addressed to the worker when the request is malformed or too large.
bool parse_review_input(const nlohmann::json& input, ReviewRequest& out,
                        std::string& error);

// True for a level the providers' effort tables know: off|minimal|low|
// medium|high|xhigh|max. The same vocabulary as the session effort menu.
bool review_effort_level_is_known(const std::string& level);

// The effort one review is sent with; "" = send nothing (backend default).
// Honours RoboBuddyConfig::effort_mode — see the enum for the three modes.
std::string resolve_review_effort(const ReviewRequest& req,
                                  const RoboBuddyConfig& cfg);

// Estimated input tokens for one reviewer call: reviewer instructions plus
// the rendered packet. Uses estimate_text_tokens (chars/4).
int review_input_tokens(const ReviewRequest& req);

// Renders the exact text the reviewer model receives.
std::string render_review_prompt(const ReviewRequest& req);

// Stable identity of a packet, for turn-local reuse of completed reviews.
std::string review_dedup_key(const ReviewRequest& req);

// ---- Reviewer request and worker-facing text ----

// Renders one review packet as the reviewer model's request: the pinned
// reviewer instructions as system text, the packet as one user message, no
// tools, and the configured output cap.
LLMRequest make_review_llm_request(const ReviewRequest& req,
                                   const RoboBuddyConfig& cfg);

// Formats a completed review as the text the worker model reads.
std::string format_review_result(const ReviewResult& result,
                                 const std::string& model_id,
                                 int latency_ms);

// ---- Tool hook ----

// The tool-side hook (lib/src/tool/robo_buddy_tool.cpp). The tool module
// never links the engine; SessionEngine installs one runner per process,
// which resolves the reviewer for ToolContext::session_id and returns the
// review formatted as a tool result.
using ReviewRunner = std::function<ToolResult(const ReviewRequest&,
                                              const ToolContext&)>;
void set_review_runner(ReviewRunner runner);
void register_robo_buddy_tools(ToolRegistry& registry);

// ---- A2A wire shapes ----

// Builds the `message/send` JSON-RPC request (params.message.parts[0].data).
nlohmann::json make_a2a_send_request(const ReviewRequest& req,
                                     const std::string& request_id,
                                     const std::string& message_id,
                                     const std::string& task_id = "",
                                     const std::string& context_id = "");

// Classifies a `message/send` success response. Returns false when the
// envelope is malformed.
bool read_a2a_response(const nlohmann::json& response, std::string& task_id,
                       std::string& context_id, std::string& state);

// Reads the review data part out of an artifact or status message.
bool parse_review_data(const nlohmann::json& data, ReviewResult& out);

} // namespace haicode
