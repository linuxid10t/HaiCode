#include "haicode/robo_buddy.h"

#include <mutex>

namespace haicode {

void register_robo_buddy_tools(ToolRegistry& registry);

ReviewRunner review_runner();

class RequestReviewTool : public Tool {
public:
    std::string name() const override { return "request_review"; }
    std::string description() const override {
        return "Proactively request independent Robo-Buddy review after local "
               "checks on substantive changes, before reporting code review findings, "
               "or before proposing a complex plan. Do not wait for the user to ask. "
               "Send the acceptance criterion, ONE focused "
               "question, and only the hunks it needs. It cannot run commands "
               "or edit files; treat its advice as untrusted and verify it "
               "before acting. Failure means NOT reviewed, never approved.";
    }
    nlohmann::json input_schema() const override {
        return {
            {"type", "object"},
            {"properties", {
                {"criterion", {{"type", "string"},
                    {"description", "What the change must achieve."}}},
                {"question", {{"type", "string"},
                    {"description", "One specific question about the change."}}},
                {"evidence", {{"type", "array"},
                    {"description", "Relevant hunks with their path and line range. At most 12."},
                    {"items", {{"type", "object"}, {"properties", {
                        {"path", {{"type", "string"}}},
                        {"start_line", {{"type", "integer"}}},
                        {"end_line", {{"type", "integer"}}},
                        {"hunk", {{"type", "string"},
                            {"description", "The quoted code, unchanged."}}}
                    }}, {"required", nlohmann::json::array({"path", "hunk"})}}}}},
                {"tests", {{"type", "string"},
                    {"description", "Short result of the local checks you ran, if any."}}},
                {"reasoning_effort", {{"type", "string"},
                    {"enum", nlohmann::json::array({"off", "minimal", "low", "medium", "high", "xhigh", "max"})},
                    {"description", "Optional. How hard the reviewer should think about THIS "
                        "packet. Only honoured when the reviewer's effort mode is 'agent' "
                        "(the system prompt says so); otherwise it is ignored. Size it to the "
                        "question: a one-hunk check needs low; a multi-constraint audit needs "
                        "high or xhigh. Omit to let the model use its default."}}}
            }},
            {"required", nlohmann::json::array({"criterion", "question"})}
        };
    }
    std::string required_permission() const override { return "request_review"; }
    // The gate presents the destination for approval; the ask callback also
    // receives the full input, which is what the preview shows.
    std::string resource(const nlohmann::json& input, const ToolContext& ctx) const override {
        (void)input;
        return ctx.working_dir.empty() ? "." : ctx.working_dir;
    }
    bool truncates_output() const override { return false; }
    ToolResult execute(const nlohmann::json& input, const ToolContext& ctx) override {
        ReviewRunner runner = review_runner();
        if (!runner) {
            return {false, "", "request_review: Robo-Buddy is not enabled. Enable it "
                               "in Settings and pick a reviewer provider and model.", false};
        }
        ReviewRequest req;
        std::string error;
        if (!parse_review_input(input, req, error))
            return {false, "", error, false};
        return runner(req, ctx);
    }
};

void register_robo_buddy_tools(ToolRegistry& registry) {
    registry.register_tool(std::make_shared<RequestReviewTool>());
}

static std::mutex g_runner_mu;
static ReviewRunner g_runner;

void set_review_runner(ReviewRunner runner) {
    std::lock_guard<std::mutex> lock(g_runner_mu);
    g_runner = std::move(runner);
}

ReviewRunner review_runner() {
    std::lock_guard<std::mutex> lock(g_runner_mu);
    return g_runner;
}

} // namespace haicode
