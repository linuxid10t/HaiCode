#include "haicode/robo_buddy.h"
#include "haicode/compaction.h"
#include "haicode/util.h"

#include <algorithm>

namespace haicode {

static void push_evidence(nlohmann::json& data, nlohmann::json item) {
    if (!data.contains("evidence")) data["evidence"] = nlohmann::json::array();
    data["evidence"].push_back(std::move(item));
}

const char* kReviewerInstructions =
    "You are the reviewer half of a two-model coding team. A weaker worker "
    "model changed code and is asking you a focused question about it. You "
    "cannot run commands, read files, or edit anything; you only see the "
    "evidence quoted in the message.\n"
    "Reply with ONLY a JSON object, no prose, with one of these shapes:\n"
    "{\"status\":\"issues\",\"findings\":[{\"priority\":\"high|medium|low\","
    "\"location\":\"path:line\",\"consequence\":\"what goes wrong\","
    "\"suggestion\":\"a fix or a test that would catch it\"}]} (at most "
    "3 findings, most severe first)\n"
    "{\"status\":\"no_issues_found\"}\n"
    "{\"status\":\"needs_context\",\"question\":\"the one thing you need\"}\n"
    "Review only what the evidence shows. If the evidence is insufficient to "
    "answer, say so instead of guessing. Do not restate the code.";

bool review_effort_level_is_known(const std::string& level) {
    return level == "off" || level == "minimal" || level == "low"
        || level == "medium" || level == "high" || level == "xhigh" || level == "max";
}

// The effort actually sent for one review. "" means "send nothing" so the
// backend applies its own default. Resolution:
//   User   — the configured level, always.
//   Agent  — the per-call argument, if the worker supplied one.
//   Default — nothing.
// An unknown level can only arrive via a hand-edited config (the tool
// argument is validated on parse); that too maps to "" rather than risk a
// provider rejection.
std::string resolve_review_effort(const ReviewRequest& req,
                                  const RoboBuddyConfig& cfg) {
    std::string level;
    switch (cfg.effort_mode) {
    case RoboBuddyConfig::EffortMode::User:  level = cfg.effort; break;
    case RoboBuddyConfig::EffortMode::Agent: level = req.reasoning_effort; break;
    case RoboBuddyConfig::EffortMode::Default: return "";
    }
    return review_effort_level_is_known(level) ? level : "";
}

bool parse_review_input(const nlohmann::json& input, ReviewRequest& out,
                        std::string& error) {
    if (!input.is_object()) {
        error = "request_review: input must be a JSON object.";
        return false;
    }
    auto read_text = [&](const char* field, std::string& dst, bool required) {
        if (!input.contains(field)) {
            if (required) error = std::string("request_review: '") + field + "' is required.";
            return !required;
        }
        const auto& v = input[field];
        if (!v.is_string()) {
            error = std::string("request_review: '") + field + "' must be a string.";
            return false;
        }
        dst = v.get<std::string>();
        if (required && dst.empty()) {
            error = std::string("request_review: '") + field + "' must not be empty.";
            return false;
        }
        return true;
    };
    ReviewRequest req;
    if (!read_text("criterion", req.criterion, true)) return false;
    if (!read_text("question", req.question, true)) return false;
    if (!read_text("tests", req.tests, false)) return false;
    // Optional per-call effort. Validated here so a bad level never reaches
    // a provider; whether it is honoured at all is run_review's decision
    // (only Agent mode consults it).
    if (!read_text("reasoning_effort", req.reasoning_effort, false)) return false;
    if (!req.reasoning_effort.empty()
            && !review_effort_level_is_known(req.reasoning_effort)) {
        error = "request_review: 'reasoning_effort' must be one of "
                "off, minimal, low, medium, high, xhigh, max.";
        return false;
    }

    if (input.contains("evidence")) {
        const auto& ev = input["evidence"];
        if (!ev.is_array()) {
            error = "request_review: 'evidence' must be an array.";
            return false;
        }
        if (ev.size() > static_cast<size_t>(kReviewMaxEvidence)) {
            error = "request_review: at most " + std::to_string(kReviewMaxEvidence)
                    + " evidence hunks fit one review; narrow the question.";
            return false;
        }
        for (const auto& item : ev) {
            if (!item.is_object() || !item.contains("path") || !item["path"].is_string()
                    || !item.contains("hunk") || !item["hunk"].is_string()) {
                error = "request_review: each evidence item needs string 'path' and 'hunk'.";
                return false;
            }
            ReviewEvidence e;
            e.path = item["path"].get<std::string>();
            e.hunk = item["hunk"].get<std::string>();
            if (e.path.empty() || e.hunk.empty()) {
                error = "request_review: evidence 'path' and 'hunk' must not be empty.";
                return false;
            }
            auto line = [&](const char* field, int& dst) {
                if (!item.contains(field)) return true;
                if (!item[field].is_number_integer()) return false;
                long n = item[field].get<long>();
                if (n < 0 || n > 10000000) return false;
                dst = static_cast<int>(n);
                return true;
            };
            if (!line("start_line", e.start_line) || !line("end_line", e.end_line)) {
                error = "request_review: evidence line numbers must be non-negative integers.";
                return false;
            }
            req.evidence.push_back(std::move(e));
        }
    }

    const int limit = kReviewMaxFieldChars;
    if (static_cast<int>(req.criterion.size()) > limit
            || static_cast<int>(req.question.size()) > limit) {
        error = "request_review: 'criterion' and 'question' are limited to "
                + std::to_string(limit) + " characters each.";
        return false;
    }
    size_t evidence_chars = 0;
    for (const auto& e : req.evidence)
        evidence_chars += e.path.size() + e.hunk.size();
    if (static_cast<int>(evidence_chars) > kReviewMaxEvidenceChars) {
        error = "request_review: evidence is limited to "
                + std::to_string(kReviewMaxEvidenceChars)
                + " characters; send only the hunks the question needs.";
        return false;
    }
    out = std::move(req);
    return true;
}

static std::string render_evidence(const ReviewRequest& req) {
    std::string out;
    int n = 0;
    for (const auto& e : req.evidence) {
        if (n++ >= kReviewMaxEvidence) {
            out += "\n[evidence truncated at " + std::to_string(kReviewMaxEvidence) + " hunks]\n";
            break;
        }
        out += "\n--- " + e.path;
        if (e.start_line > 0)
            out += ":" + std::to_string(e.start_line)
                 + (e.end_line > e.start_line
                        ? "-" + std::to_string(e.end_line) : "");
        out += " ---\n" + e.hunk + "\n";
    }
    return out;
}

std::string render_review_prompt(const ReviewRequest& req) {
    std::string out = "Acceptance criterion:\n" + req.criterion;
    out += "\n\nQuestion:\n" + req.question;
    if (!req.tests.empty()) out += "\n\nLocal checks:\n" + req.tests;
    out += "\n\nEvidence:" + render_evidence(req);
    return out;
}

int review_input_tokens(const ReviewRequest& req) {
    return estimate_text_tokens(kReviewerInstructions) + estimate_text_tokens(render_review_prompt(req));
}

std::string review_dedup_key(const ReviewRequest& req) {
    nlohmann::json j;
    j["criterion"] = req.criterion;
    j["question"]  = req.question;
    j["tests"]     = req.tests;
    for (const auto& e : req.evidence) {
        j["evidence"].push_back({{"path", e.path}, {"start_line", e.start_line},
                                 {"end_line", e.end_line}, {"hunk", e.hunk}});
    }
    return util::sha256_hex(j.dump());
}

LLMRequest make_review_llm_request(const ReviewRequest& req,
                                   const RoboBuddyConfig& cfg) {
    LLMRequest out;
    out.model_id       = cfg.model;
    out.system         = kReviewerInstructions;
    out.messages       = {nlohmann::json{{"role", "user"},
        {"content", nlohmann::json::array({{{"type", "text"},
                                           {"text", render_review_prompt(req)}}})}}};
    // 0 = no output cap: leave max_tokens unset so the provider applies its
    // own default. A present-but-zero value would be sent verbatim and
    // rejected by every backend, so the sentinel must clear the field.
    if (cfg.output_tokens > 0)
        out.max_tokens = cfg.output_tokens;
    // Review is deliberation, but the budget is bounded by the output cap;
    // let the model choose its effort rather than forcing the most expensive.
    // That is the Default mode; User/Agent override it via resolve_review_effort.
    out.reasoning_effort = resolve_review_effort(req, cfg);
    return out;
}

std::string format_review_result(const ReviewResult& result,
                                 const std::string& model_id,
                                 int latency_ms) {
    std::string header = "Robo-Buddy review (" + model_id + ", "
                         + std::to_string(latency_ms) + " ms). ";
    if (result.status == ReviewStatus::NeedsContext) {
        return header + "Needs context: " + result.question
            + "\nIf review calls remain, send the original question and requested evidence"
              " in a follow-up request_review call. Otherwise investigate independently.";
    }
    if (result.status == ReviewStatus::NoIssues) {
        return header + "No issues found in the evidence shown. This is not an"
                        " approval of the whole change: only the quoted hunks"
                        " were reviewed.";
    }
    std::string out = header + "Found " + std::to_string(result.findings.size());
    if (result.partial)
        out += " or more issues (showing the first "
             + std::to_string(kReviewMaxFindings) + ")";
    else
        out += result.findings.size() == 1 ? " issue" : " issues";
    out += ". Verify each against the code before acting; the reviewer saw only"
           " the evidence quoted.\n";
    int n = 0;
    for (const auto& f : result.findings) {
        out += "\n" + std::to_string(++n) + ". [" + f.priority + "] "
             + (f.location.empty() ? "(no location)" : f.location) + "\n"
             + "   " + f.consequence + "\n";
        if (!f.suggestion.empty()) out += "   Suggestion: " + f.suggestion + "\n";
    }
    return out;
}

nlohmann::json make_a2a_send_request(const ReviewRequest& req,
                                     const std::string& request_id,
                                     const std::string& message_id,
                                     const std::string& task_id,
                                     const std::string& context_id) {
    nlohmann::json data;
    data["criterion"] = req.criterion;
    data["question"]  = req.question;
    if (!req.tests.empty()) data["tests"] = req.tests;
    for (const auto& e : req.evidence) {
        nlohmann::json item = {{"path", e.path}, {"hunk", e.hunk}};
        if (e.start_line > 0) item["start_line"] = e.start_line;
        if (e.end_line > 0) item["end_line"] = e.end_line;
        push_evidence(data, item);
    }
    nlohmann::json msg = {{"kind", "message"}, {"messageId", message_id},
                          {"role", "user"},
                          {"parts", nlohmann::json::array({{{"kind", "data"}, {"data", data}}})}};
    if (!task_id.empty()) msg["taskId"] = task_id;
    if (!context_id.empty()) msg["contextId"] = context_id;
    return {{"jsonrpc", "2.0"}, {"id", request_id}, {"method", "message/send"},
            {"params", {{"configuration", {{"blocking", true}}}, {"message", msg}}}};
}

bool read_a2a_response(const nlohmann::json& response, std::string& task_id,
                       std::string& context_id, std::string& state) {
    if (!response.is_object() || !response.contains("result")
            || !response["result"].is_object())
        return false;
    const auto& result = response["result"];
    // A direct reply Message is a completed exchange with no task.
    if (result.value("kind", "") == "message") {
        state = "completed";
        return true;
    }
    if (result.value("kind", "") != "task") return false;
    if (!result.contains("status") || !result["status"].is_object()
            || !result["status"].contains("state")
            || !result["status"]["state"].is_string())
        return false;
    task_id    = result.value("id", "");
    context_id = result.value("contextId", "");
    state      = result["status"]["state"].get<std::string>();
    return !task_id.empty();
}

bool parse_review_data(const nlohmann::json& data, ReviewResult& out) {
    if (!data.is_object()) return false;
    const std::string status = data.value("status", "");
    if (status == "needs_context") {
        out.status = ReviewStatus::NeedsContext;
        out.question = util::truncate_utf8(data.value("question", ""), kReviewMaxFieldChars);
        return !out.question.empty();
    }
    if (status == "no_issues_found") {
        out.status = ReviewStatus::NoIssues;
        return true;
    }
    if (status == "issues") {
        out.status = ReviewStatus::Issues;
        if (!data.contains("findings") || !data["findings"].is_array()) return false;
        for (const auto& f : data["findings"]) {
            if (!f.is_object()) continue;
            ReviewFinding finding;
            finding.priority     = f.value("priority", "medium");
            finding.location     = f.value("location", "");
            finding.consequence  = f.value("consequence", "");
            finding.suggestion   = f.value("suggestion", "");
            if (finding.location.empty() && finding.consequence.empty()) continue;
            out.findings.push_back(std::move(finding));
        }
        out.partial = data["findings"].size() > static_cast<size_t>(kReviewMaxFindings);
        if (out.findings.size() > static_cast<size_t>(kReviewMaxFindings))
            out.findings.resize(kReviewMaxFindings);
        return !out.findings.empty();
    }
    return false;
}

} // namespace haicode
