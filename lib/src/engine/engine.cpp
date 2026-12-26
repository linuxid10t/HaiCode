#include <haicode/engine.h>
#include <haicode/util.h>
#include <haicode/subprocess.h>
#include <haicode/default_prompt.h>
#include <haicode/pricing.h>
#include <haicode/model_info.h>
#include <haicode/model_context_parse.h>
#include <haicode/provider_error.h>
#include <haicode/compaction.h>
#include <haicode/skills.h>
#include <haicode/codex_params.h>
#include <haicode/tool_output.h>
#include <nlohmann/json.hpp>
#include <cctype>
#include <chrono>
#include <thread>
#include <condition_variable>
#include <sys/utsname.h>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <fstream>
#include <sstream>
#include <set>
#include <dirent.h>
#include <poll.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <sys/wait.h>
#include <cerrno>
#include <cstring>

#include <haicode/permission_requests.h>

namespace haicode {

std::pair<int, std::string> detail::run_build_hook(const std::string& command,
                                                    const std::string& directory,
                                                    int timeout_sec,
                                                    const std::atomic<bool>* interrupted) {
    // Thin wrapper over the shared cancellable runner (lib/src/util/subprocess.cpp):
    // preserves this function's 124/130 exit-code contract while gaining the
    // runner's fd hygiene, output-cap draining, and prompt-return-on-orphan
    // semantics. Collects up to kToolCollectCap so the saved file is
    // complete; the caller applies the shared middle cut to the result.
    util::SubprocessResult r = util::run_subprocess(command, directory,
                                                    timeout_sec, interrupted,
                                                    {}, kToolCollectCap);
    if (r.timed_out) return {124, r.output};
    if (r.interrupted) return {130, r.output};
    if (r.truncated)
        return {r.exit_code, r.output
            + "\n[collection stopped at 1 MiB — this output is incomplete]"};
    return {r.exit_code, r.output};
}

// Hard per-turn ceiling multiplier for the renewable step budget: even a
// turn that keeps earning renewals (each newly completed todo refills the
// window) terminates after this many iterations. Loop-runaway protection
// that renewal must not be able to lift.
static constexpr int kStepCeilingMultiplier = 4;

// The most recently written *active* plan file under
// <project_dir>/.haicode/plans/: its file name, full path, and content, or
// all-empty if none exists. Plans tagged <!-- haicode-status: active --> are
// live; any other status (implemented, discarded, …) is treated as retired
// and skipped. The status header line is stripped from the content.
struct ActivePlan {
    std::string name;
    std::string path;
    std::string content;
};

std::string SessionEngine::approved_path(const std::string& sid, const std::string& directory) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = approved_plans_.find(sid);
    if (it == approved_plans_.end() || it->second.directory != directory) return {};
    return it->second.path;
}

static ActivePlan load_latest_plan(const std::string& project_dir, const std::string& bound = {}) {
    std::string base = project_dir;
    while (!base.empty() && base.back() == '/') base.pop_back();
    std::string plans_dir = base + "/.haicode/plans";
    DIR* d = opendir(plans_dir.c_str());
    if (!d) return {};

    std::string latest_name;
    struct dirent* ent;
    while ((ent = readdir(d)) != nullptr) {
        std::string n = ent->d_name;
        if (!bound.empty() && plans_dir + "/" + n != bound) continue;
        if (n.size() < 4 || n.substr(n.size() - 3) != ".md") continue;
        if (n <= latest_name) continue;
        // Only consider plans marked active.
        std::ifstream probe(plans_dir + "/" + n);
        std::string first_line;
        if (std::getline(probe, first_line) &&
            first_line.find("haicode-status: active") != std::string::npos) {
            latest_name = n;
        }
    }
    closedir(d);

    if (latest_name.empty()) return {};

    ActivePlan plan;
    plan.name = latest_name;
    plan.path = plans_dir + "/" + latest_name;
    std::ifstream f(plan.path);
    if (!f.is_open()) return {};
    std::ostringstream ss;
    ss << f.rdbuf();
    std::string content = ss.str();

    // Strip the status header line so it doesn't appear in the prompt.
    auto newline = content.find('\n');
    if (newline != std::string::npos &&
        content.substr(0, newline).find("haicode-status:") != std::string::npos) {
        content = content.substr(newline + 1);
    }
    plan.content = std::move(content);
    return plan;
}

std::string SessionEngine::retirement_path(const std::string& sid, const std::string& directory) {
    auto bound = approved_path(sid, directory);
    if (!bound.empty()) return bound;
    auto candidate = load_latest_plan(directory).path;
    if (candidate.empty()) return {};
    std::lock_guard<std::mutex> lock(mu_);
    for (const auto& [owner, proposal] : pending_plans_)
        if (proposal.path == candidate) return {};
    for (const auto& [owner, proposal] : approved_plans_)
        if (owner != sid && proposal.path == candidate) return {};
    return candidate;
}

std::string SessionEngine::discard_path(const std::string& sid, const std::string& directory) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = pending_plans_.find(sid);
        // A queued approval is the user's decision; the model can't undo it.
        if (it != pending_plans_.end() && !it->second.queued
            && it->second.directory == directory) return it->second.path;
    }
    return retirement_path(sid, directory);
}

void SessionEngine::release_plan(const std::string& sid, const std::string& path) {
    bool withdrawn = false;
    {
        std::lock_guard<std::mutex> lock(mu_);
        auto approved = approved_plans_.find(sid);
        if (approved != approved_plans_.end() && approved->second.path == path)
            approved_plans_.erase(approved);
        auto pending = pending_plans_.find(sid);
        if (pending != pending_plans_.end() && pending->second.path == path) {
            pending_plans_.erase(pending);
            withdrawn = true;
        }
    }
    if (withdrawn)
        bus_.publish(events::EventType::PlanWithdrawn,
                     {{"session_id", sid}, {"path", path}});
}

void SessionEngine::reopen_review(const std::string& sid, const std::string& path) {
    nlohmann::json ev;
    {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = pending_plans_.find(sid);
        if (it == pending_plans_.end() || it->second.path != path) return;
        it->second.queued = false;
        if (shutting_down_ || retiring_sessions_.count(sid)) return;
        ev = {{"session_id", sid}, {"call_id", it->second.call},
              {"directory", it->second.directory}, {"path", path},
              {"plan", it->second.markdown}};
    }
    // Show what a second approval would accept, edits included.
    auto plan = load_latest_plan(ev["directory"], path);
    if (!plan.path.empty()) ev["plan"] = plan.content;
    bus_.publish(events::EventType::PlanProposed, ev);
}

// True when the propose_plan call that wrote `plan` is in `messages` with the
// same text. A plan edited since it was proposed is not "in context": the
// model has only seen the old version.
static bool plan_proposed_in_context(const std::vector<SessionMessage>& messages,
                                     const ActivePlan& plan) {
    std::string call_id;
    for (auto m = messages.rbegin(); m != messages.rend(); ++m) {
        auto data = nlohmann::json::parse(m->data_json, nullptr, false);
        if (!data.is_object()) continue;
        if (call_id.empty()) {
            if (m->type != "tool_result" || !data.value("success", false)) continue;
            auto out = nlohmann::json::parse(data.value("output", ""), nullptr, false);
            if (out.is_object() && out.value("path", "") == plan.path)
                call_id = data.value("call_id", "");
        } else if (m->type == "assistant_text" && data.contains("tool_calls")
                   && data["tool_calls"].is_array()) {
            for (const auto& call : data["tool_calls"])
                if (call.value("id", "") == call_id && call.contains("input")
                    && call["input"].is_object())
                    return call["input"].value("plan", "") == plan.content;
        }
    }
    return false;
}

// Identity of a plan's state for status-update diffing: file name plus a
// content hash (FNV-1a), so an edited plan file counts as a change.
static std::string plan_state_key(const ActivePlan& plan) {
    if (plan.name.empty()) return {};
    uint64_t h = 1469598103934665603ULL;
    for (unsigned char c : plan.content) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    char hex[17];
    std::snprintf(hex, sizeof(hex), "%016llx",
                  static_cast<unsigned long long>(h));
    return plan.name + "#" + hex;
}

static void substitute_all(std::string& s, const std::string& from, const std::string& to) {
    if (from.empty()) return;
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
}

static std::string render_prompt(const std::string& tmpl,
                                 const std::string& model,
                                 const std::string& os_info,
                                 const std::string& project_dir,
                                 int steps_left) {
    std::string out = tmpl;
    substitute_all(out, "{{MODEL}}", model);
    substitute_all(out, "{{OS}}", os_info);
    substitute_all(out, "{{PROJECT_DIR}}", project_dir);
    substitute_all(out, "{{STEPS_LEFT}}", std::to_string(steps_left));
    return out;
}

// Wire label for a SessionMode. Shared by the skills-block build (mode
// capability note) and log lines so the strings never drift apart.
static std::string mode_label(SessionMode mode) {
    switch (mode) {
        case SessionMode::Plan: return "plan";
        case SessionMode::Chat: return "chat";
        default:                return "build";
    }
}

std::string render_dynamic_prompt(const std::string& model,
                                  const std::string& os_info,
                                  const std::string& project_dir,
                                  int steps_left,
                                  int max_steps) {
    // Emit the budget sentence only in the final stretch: the last
    // min(10, max_steps/2) steps (floor of 1 so a tiny budget still gets a
    // final CRITICAL). Outside that window the budget is plentiful and the
    // block is pure noise — and per-step churn for prefix caches.
    // Because the threshold is capped at 10 and the "getting tight" line
    // fires at <= 14, the first appearance always lands inside that band;
    // the base sentence never appears without an escalation line.
    int threshold = std::max(1, std::min(10, max_steps / 2));
    if (steps_left > threshold) return {};

    std::string base = render_prompt(kDynamicSystemPromptNeutral, model,
                                     os_info, project_dir, steps_left);
    if (steps_left <= 4) {
        base += "\nCRITICAL: only " + std::to_string(steps_left)
              + " step(s) left. Stop exploring. Produce your final answer now, "
                "or summarize what is done and what remains.";
    } else if (steps_left <= 14) {
        base += "\nBudget is getting tight (" + std::to_string(steps_left)
              + " steps left). Wrap up the current sub-task and avoid starting "
                "new exploratory reads.";
    }
    return base;
}

// Render the current todo list as a short markdown block, appended to the
// dynamic system text in Build mode. Returns "" when the list is empty so
// callers can blindly concatenate. Capped at 20 items.
static std::string render_todos_block(const std::vector<Todo>& todos) {
    if (todos.empty()) return {};
    // A fully-completed list must carry an explicit stop signal — rendering
    // bare [x] items gives weaker models no cue to wrap up.
    bool all_complete = true;
    for (const auto& t : todos) {
        if (t.status != "completed") { all_complete = false; break; }
    }
    if (all_complete) {
        return "\n\n# Active todos\n\nAll items complete. Wrap up and report "
               "the outcome to the user — do not start unlisted work.\n";
    }
    std::string out = "\n\n# Active todos\n\n";
    const size_t cap = 20;
    size_t shown = 0;
    for (const auto& t : todos) {
        if (shown >= cap) break;
        const std::string& s = t.status;
        const char* marker = (s == "completed")   ? "[x]"
                           : (s == "in_progress") ? "[in_progress]"
                                                  : "[ ]";
        out += "- ";
        out += marker;
        out += ' ';
        out += t.content;
        out += '\n';
        ++shown;
    }
    if (todos.size() > cap) {
        out += "- …and " + std::to_string(todos.size() - cap) + " more\n";
    }
    return out;
}

static std::string trim_ws(const std::string& s) {
    const char* ws = " \t\r\n";
    size_t a = s.find_first_not_of(ws);
    if (a == std::string::npos) return {};
    size_t b = s.find_last_not_of(ws);
    return s.substr(a, b - a + 1);
}

nlohmann::json next_status_update(const StepStatus& now,
                                  const nlohmann::json& previous) {
    const bool have_prev = previous.is_object();
    const std::string prev_budget  = have_prev ? previous.value("budget", "") : "";
    const std::string prev_todos   = have_prev ? previous.value("todos", "") : "";
    const bool        prev_offline = have_prev && previous.value("offline", false);
    const std::string prev_plan    = have_prev ? previous.value("plan", "") : "";

    const std::string budget = trim_ws(now.budget);
    // Plan mode doesn't show the list: carry the last known state forward so
    // leaving Plan doesn't read as a change (and entering it isn't "empty").
    const std::string todos = now.todos_tracked ? trim_ws(now.todos) : prev_todos;

    // Chat mode doesn't show the plan (no propose/discard tools there):
    // carry the last key forward so switching into Chat doesn't read as a
    // retirement and leaving it doesn't read as a new plan.
    const std::string plan_key = now.plans_tracked ? now.plan_key : prev_plan;

    std::vector<std::string> parts;
    if (budget != prev_budget) {
        if (!budget.empty())
            parts.push_back(budget);
        else
            parts.push_back("Step budget renewed: there is no step pressure "
                            "now — disregard earlier step-budget warnings.");
    }
    if (todos != prev_todos) {
        if (!todos.empty())
            parts.push_back(todos);
        else
            parts.push_back("# Active todos\n\nThe todo list is now empty.");
    }
    if (now.offline != prev_offline) {
        if (now.offline)
            parts.push_back("# Offline mode\n\n"
                "Offline mode is enabled: the web_search and web_extract tools "
                "are unavailable. Do not attempt web lookups or claim their "
                "results — answer from local files, project context, and your "
                "own knowledge.");
        else
            parts.push_back("# Offline mode\n\nOffline mode is now off: "
                            "web_search and web_extract are available again.");
    }
    if (plan_key != prev_plan) {
        if (!plan_key.empty())
            parts.push_back(trim_ws(now.plan));
        else
            parts.push_back("# Active plan\n\nNo plan is active any more (it "
                            "was implemented or discarded) — disregard earlier "
                            "active-plan notes.");
    }
    if (parts.empty()) return nullptr;

    // Labeled: it rides in a user turn, but the user didn't write it.
    std::string text = "[HaiCode status update — automatic, not written by "
                       "the user]";
    for (const auto& p : parts) text += "\n\n" + p;
    nlohmann::json update = {{"text", text}, {"budget", budget},
                             {"todos", todos}, {"offline", now.offline}};
    if (!plan_key.empty()) update["plan"] = plan_key;
    return update;
}

nlohmann::json last_status_update(const std::vector<SessionMessage>& messages) {
    for (size_t i = messages.size(); i > 0; --i) {
        const auto& m = messages[i - 1];
        if (m.type != "assistant_text") continue;
        auto data = nlohmann::json::parse(m.data_json, nullptr, false);
        if (data.is_object() && data.contains("status")
                && data["status"].is_object())
            return data["status"];
    }
    return nullptr;
}

void ContextBuilder::append_status_block(std::vector<nlohmann::json>& messages,
                                         const std::string& text) {
    if (text.empty()) return;
    nlohmann::json block = {{"type", "text"}, {"text", text}};
    if (!messages.empty() && messages.back().is_object()
            && messages.back().value("role", "") == "user") {
        auto& content = messages.back()["content"];
        if (content.is_string()) {
            std::string s = content.get<std::string>();
            content = nlohmann::json::array();
            if (!s.empty())  // empty text blocks are rejected by Anthropic
                content.push_back({{"type", "text"}, {"text", s}});
        }
        if (content.is_array()) {
            content.push_back(block);
            return;
        }
    }
    messages.push_back({{"role", "user"},
                        {"content", nlohmann::json::array({block})}});
}

LLMRequest build_step_request(const StepRequestShape& shape,
                              const std::vector<SessionMessage>& messages,
                              nlohmann::json* status_update_out) {
    // Status update for this request: only what changed since the last
    // update still in context (a compaction can drop earlier copies, so it
    // is recomputed from `messages` on every rebuild).
    nlohmann::json update = next_status_update(shape.status,
                                               last_status_update(messages));
    ContextBuilder builder;
    builder.replay_reasoning_model = shape.replay_reasoning_model;
    builder.replay_reasoning_text = shape.replay_reasoning_text;
    LLMRequest r = builder.build(messages, shape.system, "", shape.tools,
                                 shape.model_id, shape.provider_id,
                                 shape.accepts_images);
    if (update.is_object())
        ContextBuilder::append_status_block(r.messages, update.value("text", ""));
    const auto& inf = shape.inference;
    if (inf.is_object()) {
        if (int v = inf.value("max_tokens", 0); v > 0)
            r.max_tokens = clamp_max_tokens(shape.model_id, v);
        if (inf.contains("temperature"))
            r.temperature = inf.value("temperature", 0.0);
        if (inf.contains("top_p"))
            r.top_p = inf.value("top_p", 0.0);
        if (inf.contains("reasoning_effort"))
            r.reasoning_effort = inf.value("reasoning_effort", "");
    }
    r.cache_key = shape.cache_key;
    if (status_update_out) *status_update_out = std::move(update);
    return r;
}

// Derive a short, human-readable session title from the first user message.
// Takes the first non-empty line, collapses internal whitespace to single
// spaces, strips leading/trailing whitespace, and truncates to ~60 characters
// at a word boundary (appending an ellipsis when it truncates).
static std::string derive_heuristic_title(const std::string& text) {
    // Take the first non-empty line.
    std::string line;
    std::istringstream ss(text);
    std::string raw;
    while (std::getline(ss, raw)) {
        // Trim whitespace.
        size_t b = raw.find_first_not_of(" \t\r\n");
        if (b == std::string::npos) continue;
        size_t e = raw.find_last_not_of(" \t\r\n");
        line = raw.substr(b, e - b + 1);
        break;
    }
    if (line.empty()) return {};

    // Collapse runs of whitespace into single spaces.
    std::string collapsed;
    collapsed.reserve(line.size());
    bool in_ws = false;
    for (char c : line) {
        if (c == ' ' || c == '\t') {
            if (!in_ws && !collapsed.empty()) collapsed.push_back(' ');
            in_ws = true;
        } else {
            collapsed.push_back(c);
            in_ws = false;
        }
    }

    constexpr size_t kMax = 60;
    if (collapsed.size() <= kMax) return collapsed;

    // Truncate at the last word boundary at or before kMax.
    size_t cut = collapsed.find_last_of(' ', kMax);
    if (cut == std::string::npos || cut == 0) cut = kMax;
    return collapsed.substr(0, cut) + "…";
}

// Rough token estimate lives in compaction.cpp (estimate_request_tokens) so
// the engine, compaction, and tests share one arithmetic.

LLMRequest ContextBuilder::build(
    const std::vector<SessionMessage>& messages,
    const std::string& system_prompt,
    const std::string& system_dynamic,
    const std::vector<ToolDefinition>& tools,
    const std::string& model_id,
    const std::string& /*provider_id*/,
    bool model_accepts_images)
{
    LLMRequest req;
    req.model_id = model_id;
    req.system = system_prompt;
    req.system_dynamic = system_dynamic;
    req.tools = tools;
    req.messages = assemble_messages(messages, model_accepts_images);
    return req;
}

// Text stand-in for an image block when the primary model is text-only.
// Uses the persisted vision-fallback description when present; otherwise the
// same placeholder shape compaction renders for image attachments.
static std::string render_image_as_text(const nlohmann::json& att) {
    std::string path = att.value("path", "");
    if (att.contains("description") && att["description"].is_string()) {
        std::string d = att["description"].get<std::string>();
        if (!d.empty())
            return "[image" + (path.empty() ? "" : ": " + path)
                 + " — described by vision fallback: " + d + "]";
    }
    std::string name = path.empty() ? "unnamed" : path;
    return "[image attachment: " + name + ", "
         + att.value("media_type", "image/png") + "]";
}

// Marker row for an attachment whose file could not be read (or was empty):
// the transcript must show that something was attached rather than silently
// dropping it. Consumers render these as a short unavailable-text block.
static nlohmann::json absent_attachment_row(const Attachment& att) {
    return {
        {"kind",       att.kind.empty() ? "image" : att.kind},
        {"media_type", att.media_type},
        {"path",       att.path},
        {"absent",     true}
    };
}

// True for attachments ingested as text (code/plain files) rather than
// vision blocks. Defaults to "image" for rows persisted before text support.
static bool att_is_text(const nlohmann::json& att) {
    return att.value("kind", "image") == "text";
}

// Engine-side mirror of the GUI's 256 KB text-attachment cap, enforced at the
// submit boundary so programmatic callers can't flood context either. Same
// marker phrasing as compaction's tool-result truncation.
static constexpr size_t MAX_TEXT_ATTACHMENT_BYTES = 256 * 1024;
static constexpr size_t MAX_IMAGE_ATTACHMENT_BYTES = 4 * 1024 * 1024;

static bool image_payload_oversize(const std::string& b64) {
    if (b64.size() > ((MAX_IMAGE_ATTACHMENT_BYTES + 2) / 3) * 4) return true;
    return util::base64_decode(b64).size() > MAX_IMAGE_ATTACHMENT_BYTES;
}

static nlohmann::json oversize_attachment_row(const Attachment& att) {
    auto row = absent_attachment_row(att);
    row["unavailable_reason"] = "image exceeds 4 MiB limit";
    return row;
}

static std::string clamp_text_attachment(std::string raw) {
    if (raw.size() <= MAX_TEXT_ATTACHMENT_BYTES) return raw;
    size_t dropped = raw.size() - MAX_TEXT_ATTACHMENT_BYTES;
    raw.resize(MAX_TEXT_ATTACHMENT_BYTES);
    raw += "\n[truncated: " + std::to_string(dropped) + " more bytes]";
    return raw;
}

// Fenced, path-labeled text block carrying a decoded text attachment, so the
// model sees provenance as well as content.
static std::string render_text_attachment(const nlohmann::json& att) {
    std::string body = util::sanitize_utf8(
        util::base64_decode(att.value("data_b64", "")));
    std::string path = att.value("path", "");
    return "\n\nAttached file: " + (path.empty() ? "unnamed" : path)
         + "\n```\n" + body + "\n```\n";
}

static size_t recent_image_boundary(const std::vector<SessionMessage>& messages) {
    size_t boundary = 0;
    int prompts = 0;
    for (size_t i = messages.size(); i > 0; --i) {
        if (messages[i - 1].type != "user_prompted") continue;
        boundary = i - 1;
        if (++prompts == 2) break;
    }
    return boundary;
}

static void log_row_parse_failure(const SessionMessage& msg, const std::exception& error) {
    const auto* json_error = dynamic_cast<const nlohmann::json::exception*>(&error);
    fprintf(stderr, "[engine] row parse failed session=%s message=%s seq=%d: %s (code=%d)\n",
        msg.session_id.c_str(), msg.id.c_str(), msg.seq,
        json_error ? "invalid JSON or field type" : "row assembly exception",
        json_error ? json_error->id : 0);
}

std::vector<nlohmann::json> ContextBuilder::assemble_messages(
    const std::vector<SessionMessage>& msgs,
    bool model_accepts_images)
{
    // History is emitted APPEND-ONLY: a row renders the same bytes on every
    // request, whichever turn is current. Rewriting an earlier row (e.g. the
    // old turn-boundary truncation of past tool results) breaks the prompt
    // cache from that row onward — every later token is re-written instead
    // of read — and invalidates every later thinking block on models that
    // bind them to the conversation prefix (a 400 on enforced accounts).
    // Context growth is bounded by compaction instead, whose serializer
    // truncates large outputs when it summarizes them.

    const size_t image_boundary = recent_image_boundary(msgs);
    std::vector<nlohmann::json> result;
    // result index of an assistant turn → the status text its request
    // carried after the preceding message.
    std::map<size_t, std::string> status_tails;

    for (size_t i = 0; i < msgs.size(); ++i) {
        auto& msg = msgs[i];
        try {
            auto data = nlohmann::json::parse(msg.data_json);

            if (msg.type == "user_prompted") {
                nlohmann::json m;
                m["role"] = "user";
                // Deferred mode-change notice: set_mode queued it and
                // submit_prompt attached it here; it goes out with this
                // request only and is never rendered in the transcript.
                std::string notice = data.value("mode_notice", "");
                // One-shot slash-command skill invocation: submit_prompt
                // resolved "/<id> args" at submit time and stored the body
                // on this row. The framed body renders identically in every
                // turn (append-only — swapping it for a marker once the turn
                // is over rewrote the whole previous turn); its framing
                // scopes it to this one message. The model receives the
                // args, not the raw "/<id>" command text.
                std::string skill_prefix;
                std::string text_out = data.value("text", "");
                if (data.contains("skill")) {
                    std::string sid   = data.value("skill", "");
                    std::string sargs = data.value("skill_args", "");
                    if (data.contains("skill_block")) {
                        skill_prefix = "[skill invoked: /" + sid
                            + " — apply the following skill instructions "
                              "to this message; they override your "
                              "defaults for this turn only]\n"
                            + data.value("skill_block", "")
                            + "\n[end of skill /" + sid
                            + " instructions — they do not apply to "
                              "later turns]";
                    } else if (data.value("skill_active", false)) {
                        skill_prefix = "[skill '/" + sid
                            + "' invoked for this message; it is already "
                              "active this session — apply it now with "
                              "priority]";
                    } else {
                        // Matched at submit but the body could not be
                        // resolved (file vanished / unreadable).
                        skill_prefix = "[skill '/" + sid
                            + "' invoked but its file could not be read]";
                    }
                    text_out = sargs;
                }
                if (data.contains("attachments") && data["attachments"].is_array()
                        && !data["attachments"].empty()) {
                    // Mixed text + image content — Anthropic block style.
                    // OpenAI's translate_messages maps image blocks to
                    // image_url entries on the fly.
                    nlohmann::json content = nlohmann::json::array();
                    if (!notice.empty())
                        content.push_back({{"type", "text"}, {"text", notice}});
                    if (!skill_prefix.empty())
                        content.push_back({{"type", "text"},
                                           {"text", skill_prefix}});
                    if (!text_out.empty())
                        content.push_back({{"type", "text"}, {"text", text_out}});
                    for (const auto& att : data["attachments"]) {
                        if (att.value("absent", false)) {
                            content.push_back({{"type", "text"},
                                {"text", "[attachment unavailable: "
                                      + att.value("path", "")
                                      + (att.contains("unavailable_reason")
                                          ? ": " + att.value("unavailable_reason", "") : "") + "]"}});
                        } else if (att_is_text(att)) {
                            content.push_back({{"type", "text"},
                                {"text", render_text_attachment(att)}});
                        } else if (model_accepts_images && i >= image_boundary) {
                            content.push_back({
                                {"type", "image"},
                                {"source", {
                                    {"type", "base64"},
                                    {"media_type", att.value("media_type", "image/png")},
                                    {"data", att.value("data_b64", "")}
                                }}
                            });
                        } else {
                            content.push_back({{"type", "text"},
                                               {"text", render_image_as_text(att)}});
                        }
                    }
                    m["content"] = content;
                } else {
                    std::string combined = notice;
                    if (!skill_prefix.empty()) {
                        if (!combined.empty()) combined += "\n";
                        combined += skill_prefix;
                    }
                    if (!text_out.empty()) {
                        if (!combined.empty()) combined += "\n";
                        combined += text_out;
                    }
                    m["content"] = combined;
                }
                result.push_back(m);
            } else if (msg.type == "assistant_text") {
                nlohmann::json m;
                m["role"] = "assistant";
                std::string text = data.value("text", "");
                // Signed thinking blocks recorded on this row replay verbatim
                // and ahead of everything else — Anthropic requires them first
                // in the assistant content array when continuing a tool loop.
                nlohmann::json thinking_pre;
                if (data.contains("thinking_blocks")
                        && data["thinking_blocks"].is_array()) {
                    for (auto& tb : data["thinking_blocks"]) {
                        if (!tb.is_object()) continue;
                        thinking_pre.push_back({
                            {"type",      "thinking"},
                            {"thinking",  tb.value("thinking", "")},
                            {"signature", tb.value("signature", "")}
                        });
                    }
                }
                // Provider-native reasoning items (ChatGPT/Codex encrypted
                // reasoning) replay only to a provider that asked for them,
                // and only for the model that produced them — encrypted
                // content is not portable across models. Replayed on every
                // row (not just the current turn) so the request prefix stays
                // byte-stable across turns for the prompt cache.
                if (!replay_reasoning_model.empty()
                        && data.contains("reasoning_items")
                        && data["reasoning_items"].is_array()) {
                    for (auto& ri : data["reasoning_items"]) {
                        if (!ri.is_object()
                                || ri.value("model", "") != replay_reasoning_model
                                || !ri.contains("item"))
                            continue;
                        thinking_pre.push_back({
                            {"type", kOpenAIReasoningBlock},
                            {"item", ri["item"]}
                        });
                    }
                }
                // Plain reasoning text, for providers whose chat template
                // renders it (llama.cpp, vLLM, Ollama). Every row, like the items above.
                if (replay_reasoning_text) {
                    std::string reasoning = data.contains("reasoning")
                            && data["reasoning"].is_string()
                        ? data["reasoning"].get<std::string>() : "";
                    if (reasoning.find_first_not_of(" \t\r\n") != std::string::npos)
                        thinking_pre.push_back({
                            {"type", kReasoningTextBlock},
                            {"text", reasoning}
                        });
                }
                bool has_tools = data.contains("tool_calls")
                              && data["tool_calls"].is_array()
                              && !data["tool_calls"].empty();
                if (has_tools) {
                    // Build Anthropic-style content array: thinking + text +
                    // tool_use blocks. OpenAI's translate_messages() converts
                    // (and drops thinking) on the fly.
                    nlohmann::json content = nlohmann::json::array();
                    for (auto& tb : thinking_pre) content.push_back(tb);
                    if (!text.empty())
                        content.push_back({{"type","text"},{"text",text}});
                    for (auto& tc : data["tool_calls"]) {
                        nlohmann::json block;
                        block["type"]  = "tool_use";
                        block["id"]    = tc.value("id", "");
                        block["name"]  = tc.value("name", "");
                        block["input"] = tc.contains("input") ? tc["input"]
                                                               : nlohmann::json::object();
                        content.push_back(block);
                    }
                    m["content"] = content;
                } else if ((!replay_reasoning_model.empty() || replay_reasoning_text)
                           && !thinking_pre.empty()) {
                    // Text-only row carrying replayable reasoning (only
                    // reachable for a replaying provider). Anthropic thinking
                    // blocks stay dropped on text-only rows, as before.
                    nlohmann::json content = nlohmann::json::array();
                    for (auto& tb : thinking_pre)
                        if (std::string t = tb.value("type", "");
                                t == kOpenAIReasoningBlock || t == kReasoningTextBlock)
                            content.push_back(tb);
                    if (!text.empty())
                        content.push_back({{"type","text"},{"text",text}});
                    m["content"] = content;
                } else {
                    m["content"] = text;
                }
                // Status update the step's request carried at its tail;
                // re-attached in the repair pass below, ahead of this turn.
                if (data.contains("status") && data["status"].is_object())
                    status_tails[result.size()] =
                        data["status"].value("text", "");
                result.push_back(m);
            } else if (msg.type == "compaction_summary") {
                // A prior compaction's summary. Emit it as an assistant turn
                // (with a fixed lead-in) so the tail's first message — which
                // by construction is a user turn — produces a legal
                // user/assistant alternation. Emitting as `user` would put
                // two consecutive user messages on the wire, which Anthropic
                // rejects with "conversation roles must alternate".
                nlohmann::json m;
                m["role"] = "assistant";
                m["content"] = std::string(
                        "[compacted earlier turns — the context window was approaching "
                        "its limit, so the system summarized everything before this point. "
                        "Treat the following as the canonical record of what happened "
                        "earlier; the raw messages are no longer in context.]\n\n"
                        "Summary of the prior conversation:\n")
                             + data.value("text", "");
                result.push_back(m);
                // Single-turn fallback (Fix 2) can put the summary right
                // before an assistant_text turn, which would still violate
                // alternation. Look ahead at the next *renderable* message;
                // if it would emit as assistant, insert a stub user turn.
                for (size_t j = i + 1; j < msgs.size(); ++j) {
                    const auto& nx = msgs[j];
                    if (nx.type == "assistant_text") {
                        nlohmann::json stub;
                        stub["role"] = "user";
                        stub["content"] = "Continue from where the summary leaves off.";
                        result.push_back(stub);
                        break;
                    }
                    if (nx.type == "user_prompted" || nx.type == "tool_result"
                        || nx.type == "compaction_summary") {
                        break;  // already a user-emitting turn — no stub needed
                    }
                    // unknown type — keep looking
                }
            } else if (msg.type == "tool_result") {
                nlohmann::json m;
                m["role"] = "user";
                nlohmann::json content;
                content["type"] = "tool_result";
                content["tool_use_id"] = data.value("call_id", "");
                content["is_error"] = !data.value("success", true);
                // Verbatim in every turn (append-only — see the top of this
                // function). `model_output` is the one exception: the legacy
                // backfill (backfill_tool_output) records the cut text there
                // once, for a row stored before the per-result limits existed,
                // and from then on THIS value renders identically on every
                // request. `output` itself is never rewritten, so transcript
                // and exports keep the original.
                std::string output = data.value("model_output", "");
                if (output.empty()) output = data.value("output", "");
                // Images returned by tools (e.g. screenshot) are persisted in
                // an "attachments" array. Anthropic tool_result content
                // accepts mixed text + image blocks; OpenAI's
                // translate_messages splits the image blocks out on the fly.
                bool has_images = data.contains("attachments")
                               && data["attachments"].is_array()
                               && !data["attachments"].empty();
                if (has_images) {
                    nlohmann::json blocks = nlohmann::json::array();
                    if (!output.empty())
                        blocks.push_back({{"type", "text"}, {"text", output}});
                    for (const auto& att : data["attachments"]) {
                        if (model_accepts_images && i >= image_boundary) {
                            blocks.push_back({
                                {"type", "image"},
                                {"source", {
                                    {"type", "base64"},
                                    {"media_type", att.value("media_type", "image/png")},
                                    {"data", att.value("data_b64", "")}
                                }}
                            });
                        } else {
                            blocks.push_back({{"type", "text"},
                                              {"text", render_image_as_text(att)}});
                        }
                    }
                    content["content"] = blocks;
                } else {
                    content["content"] = output;
                }
                m["content"] = nlohmann::json::array({content});
                result.push_back(m);
            }
        } catch (const std::exception& error) {
            log_row_parse_failure(msg, error);
        }
    }

    std::map<size_t, std::map<std::string, nlohmann::json>> responses;
    std::map<std::string, size_t> owners;
    std::set<size_t> result_rows;
    for (size_t i = 0; i < result.size(); ++i) {
        const auto& message = result[i];
        if (!message["content"].is_array()) continue;
        for (const auto& block : message["content"]) {
            if (message.value("role", "") == "assistant"
                    && block.value("type", "") == "tool_use") {
                owners[block.value("id", "")] = i;
            } else if (block.value("type", "") == "tool_result") {
                result_rows.insert(i);
                auto owner = owners.find(block.value("tool_use_id", ""));
                if (owner != owners.end()) {
                    auto& batch = responses[owner->second];
                    batch.emplace(block.value("tool_use_id", ""), block);
                }
            }
        }
    }

    std::vector<nlohmann::json> repaired;
    for (size_t i = 0; i < result.size(); ++i) {
        if (result_rows.count(i)) continue;
        // Replay the step's status update exactly where its request put it:
        // at the tail of everything before this assistant turn (the regrouped
        // tool results or the user prompt). Same helper as the live tail.
        if (auto st = status_tails.find(i); st != status_tails.end())
            append_status_block(repaired, st->second);
        repaired.push_back(result[i]);
        const auto& message = result[i];
        if (message.value("role", "") != "assistant"
                || !message["content"].is_array()) continue;
        nlohmann::json blocks = nlohmann::json::array();
        for (const auto& call : message["content"]) {
            if (call.value("type", "") != "tool_use") continue;
            std::string id = call.value("id", "");
            auto found = responses[i].find(id);
            if (found != responses[i].end()) {
                blocks.push_back(found->second);
            } else {
                blocks.push_back({{"type", "tool_result"}, {"tool_use_id", id},
                    {"is_error", true},
                    {"content", "not run: missing result in stored history"}});
            }
        }
        if (!blocks.empty())
            repaired.push_back({{"role", "user"}, {"content", std::move(blocks)}});
    }
    return repaired;
}

SessionEngine::SessionEngine(SessionStore& store,
                              ProviderRegistry& providers,
                              ToolRegistry& tools,
                              PermissionGate& permissions,
                              SessionEventBus& bus,
                              const AppConfig& config)
    : store_(store)
    , providers_(&providers, [](const ProviderRegistry*) {})
    , tools_(tools)
    , permissions_(permissions)
    , bus_(bus)
    , config_(config)
    , model_db_(std::make_shared<const ModelOverrides>(
          model_overrides_from(config)))
{
    // Legacy mode until set_global_layer(): every directory resolves to the
    // constructor config, and no session carries project rules.
    auto legacy = std::make_shared<SessionConfig>();
    legacy->merged = config_;
    legacy_config_ = std::move(legacy);
    // The gate pulls each session's project rules at check time (outside its
    // own mutex), so a running session picks up a Deny on its next tool call
    // with nothing to re-install.
    project_lookup_ = std::make_shared<ProjectLookupState>();
    project_lookup_->engine = this;
    permissions_.set_project_rules_lookup([lookup = project_lookup_](const std::string& sid) {
        std::lock_guard<std::mutex> lock(lookup->mu);
        return lookup->engine ? lookup->engine->project_rules_for_session(sid)
                              : std::vector<PermissionRule>{};
    });
    // One process-wide hook: the request_review tool resolves its reviewer
    // through the session named in its ToolContext (see run_review).
    set_review_runner([this](const ReviewRequest& req, const ToolContext& ctx) {
        return run_review(req, ctx);
    });
}

void SessionEngine::reset_review_turn(const std::string& session_id) {
    std::lock_guard<std::mutex> lock(mu_);
    review_turn_.erase(session_id);
}

ToolResult SessionEngine::run_review(const ReviewRequest& req, const ToolContext& ctx) {
    const std::string& session_id = ctx.session_id;
    auto conf = session_config_for(session_id);
    if (!conf->merged.robo_buddy.ready()) {
        return {false, "", "request_review: Robo-Buddy is not enabled for this "
                           "session. Enable it in Settings and pick a reviewer "
                           "provider and model.", false};
    }
    const RoboBuddyConfig& buddy = conf->merged.robo_buddy;

    // Count attempted calls so failures cannot be retried for free.
    const int max_calls = buddy.max_calls_per_turn;
    std::string dedup = review_dedup_key(req);
    {
        std::lock_guard<std::mutex> lock(mu_);
        auto& state = review_turn_[session_id];
        auto done = state.completed.find(dedup);
        if (done != state.completed.end())
            return {true, done->second, "", false};
        if (state.calls >= max_calls) {
            return {false, "", "request_review: the per-turn reviewer budget ("
                               + std::to_string(max_calls) + " call"
                               + (max_calls == 1 ? "" : "s")
                               + ") is used. Finish the turn on your own, or "
                                 "ask the user to send another prompt.", false};
        }
        ++state.calls;
    }

    // Input budget: refuse rather than silently trim what the worker chose
    // to show. The error names the overage so the next packet is narrower.
    // 0 disables the cap.
    const int input_tokens = review_input_tokens(req);
    if (buddy.input_tokens > 0 && input_tokens > buddy.input_tokens) {
        return {false, "", "request_review: the packet is about "
                           + std::to_string(input_tokens) + " tokens, over the "
                           + std::to_string(buddy.input_tokens)
                           + "-token reviewer budget. Send only the hunks the "
                             "question needs and try again.", false};
    }

    auto provider = providers_snapshot()->get(buddy.provider);
    if (!provider) {
        return {false, "", "request_review: reviewer provider '" + buddy.provider
                           + "' is not registered.", false};
    }
    auto overrides = model_overrides();

    // Scoped cancellation: this session's run token, registered before the
    // call so interrupt()/shutdown()/delete cancel the reviewer too.
    std::string stream_token;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (shutting_down_ || retiring_sessions_.count(session_id)
                || (ctx.interrupt && ctx.interrupt->load()))
            return {false, "", "not run: session is stopping", false};
        auto tok = session_stream_tokens_.find(session_id);
        if (tok == session_stream_tokens_.end())
            return {false, "", "request_review: no active run for this session.", false};
        stream_token = tok->second;
        fallback_providers_[session_id] = provider;
    }
    auto release = [&] {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = fallback_providers_.find(session_id);
        if (it != fallback_providers_.end() && it->second == provider)
            fallback_providers_.erase(it);
    };

    LLMRequest llm_req = make_review_llm_request(req, buddy);
    // Clamp only a present cap. value_or(0) would re-materialize an unset
    // max_tokens as 0, which every backend rejects — the no-cap sentinel
    // must survive this path as "absent".
    if (llm_req.max_tokens)
        llm_req.max_tokens = clamp_max_tokens(buddy.model, *llm_req.max_tokens);

    std::string text;
    TokenUsage usage;
    bool failed = false;
    std::string err;
    auto start = std::chrono::steady_clock::now();

    StreamCallbacks cbs;
    cbs.on_text_delta = [&](const std::string& /*tid*/, const std::string& delta) {
        if (!(ctx.interrupt && ctx.interrupt->load())) text += delta;
    };
    cbs.on_finish = [&](FinishReason reason, TokenUsage tok, std::vector<ToolCall>) {
        usage = tok;
        if (reason == FinishReason::MaxTokens) {
            failed = true;
            err = "reviewer output hit its token cap";
        } else if (reason == FinishReason::Error) {
            failed = true;
            err = "reviewer stream reported an error";
        }
    };
    cbs.on_error = [&](const std::string& error) {
        failed = true;
        err = error;
    };
    cbs.on_usage = [&](const TokenUsage& so_far) { usage = so_far; };

    try {
        provider->stream(llm_req, cbs, stream_token);
    } catch (const std::exception& e) {
        failed = true;
        err = e.what();
    } catch (...) {
        failed = true;
        err = "unknown exception";
    }
    release();
    auto latency_ms = static_cast<int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count());

    // The reviewer's usage is billed to the session but never sets the
    // worker's context meter (sets_context=false), like the vision fallback.
    double cost = compute_step_cost(usage, buddy.provider, provider->kind(),
                                    buddy.model, overrides->pricing);
    record_usage(session_id, cost, usage, /*sets_context=*/false);

    if (ctx.interrupt && ctx.interrupt->load())
        return {false, "", "not run: review interrupted before it completed", false};
    if (failed) {
        fprintf(stderr, "[engine] robo-buddy review failed: %s\n", err.c_str());
        return {false, "", "request_review: the reviewer did not complete ("
                           + err + "). The change is NOT reviewed.", false};
    }

    // A2A response handling: the model's reply is the review data part of a
    // completed task. Extract JSON from the reply, tolerating a fenced block.
    ReviewResult review;
    std::string parse_error;
    nlohmann::json data = nlohmann::json::parse(text, nullptr, false);
    if (!data.is_object()) {
        // Tolerate ```json fences and leading prose: find the outermost braces.
        auto first = text.find('{');
        auto last = text.rfind('}');
        if (first != std::string::npos && last != std::string::npos && last > first)
            data = nlohmann::json::parse(text.substr(first, last - first + 1), nullptr, false);
    }
    if (!data.is_object() || !parse_review_data(data, review)) {
        return {false, "", "request_review: the reviewer's reply could not be "
                           "read as a review. The change is NOT reviewed.", false};
    }

    std::string out = format_review_result(review, buddy.model, latency_ms);
    {
        std::lock_guard<std::mutex> lock(mu_);
        review_turn_[session_id].completed[dedup] = out;
    }
    return {true, out, "", false};
}

std::shared_ptr<const ProviderRegistry> SessionEngine::providers_snapshot() const {
    std::lock_guard<std::mutex> lock(providers_mu_);
    return providers_;
}

void SessionEngine::set_providers(std::shared_ptr<const ProviderRegistry> providers) {
    std::lock_guard<std::mutex> lock(providers_mu_);
    providers_.swap(providers);
}

std::shared_ptr<const ModelOverrides> SessionEngine::model_overrides() const {
    std::lock_guard<std::mutex> lock(model_db_mu_);
    return model_db_;
}

void SessionEngine::set_model_overrides(ModelOverrides overrides) {
    auto next = std::make_shared<const ModelOverrides>(std::move(overrides));
    std::lock_guard<std::mutex> lock(model_db_mu_);
    model_db_ = std::move(next);
}

void SessionEngine::set_global_layer(const ConfigLayer& global_layer) {
    std::lock_guard<std::mutex> lock(config_cache_mu_);
    global_layer_ = global_layer;
    config_cache_.clear();
}

void SessionEngine::set_trust_store_path_for_testing(const std::string& path) {
    std::lock_guard<std::mutex> lock(config_cache_mu_);
    trust_store_path_for_testing_ = path;
    config_cache_.clear();
}

static std::string project_cache_key(const std::string& dir) {
    char* resolved = realpath(dir.c_str(), nullptr);
    std::string key = resolved ? std::string(resolved) : dir;
    free(resolved);
    return key;
}

void SessionEngine::invalidate_project_config(const std::string& dir) {
    std::lock_guard<std::mutex> lock(config_cache_mu_);
    config_cache_.erase(project_cache_key(dir));
}

std::shared_ptr<const SessionConfig> SessionEngine::config_for(
    const std::string& dir) const {
    std::lock_guard<std::mutex> lock(config_cache_mu_);
    if (!global_layer_)
        return legacy_config_;
    auto key = project_cache_key(dir);
    auto it = config_cache_.find(key);
    if (it != config_cache_.end())
        return it->second;
    auto sc = std::make_shared<const SessionConfig>(
        load_session_config(*global_layer_, key, trust_store_path_for_testing_));
    config_cache_.emplace(std::move(key), sc);
    return sc;
}

bool SessionEngine::update_session_directory(const std::string& session_id,
                                              const std::string& dir) {
    std::lock_guard<std::mutex> lock(mu_);
    if (shutting_down_ || retiring_sessions_.count(session_id)) return false;
    auto session = store_.get(session_id);
    if (!session || session->directory == dir) return false;
    auto running = session_running_.find(session_id);
    if (running != session_running_.end() && running->second) {
        auto flag = interrupt_flags_.find(session_id);
        if (flag == interrupt_flags_.end() || !flag->second->load()) return false;
    }
    store_.update_directory(session_id, dir);
    pending_plans_.erase(session_id);
    approved_plans_.erase(session_id);
    // Keep the move, cache refresh and grant revocation atomic with respect
    // to starting another turn. The gate releases its mutex before lookup.
    invalidate_project_config(dir);
    permissions_.revoke_temporary_allows(session_id);
    last_request_shape_.erase(session_id);
    return true;
}

std::vector<PermissionRule> SessionEngine::project_rules_for_session(
    const std::string& session_id) const {
    return session_config_for(session_id)->project_rules;
}

std::string SessionEngine::session_directory(const std::string& session_id) const {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = turn_dirs_.find(session_id);
    if (it != turn_dirs_.end()) return it->second;
    if (auto si = store_.get(session_id)) return si->directory;
    return {};
}

std::shared_ptr<const SessionConfig> SessionEngine::session_config_for(
    const std::string& session_id) const {
    return config_for(session_directory(session_id));
}

SessionEngine::~SessionEngine() {
    shutdown();
    std::lock_guard<std::mutex> lock(project_lookup_->mu);
    project_lookup_->engine = nullptr;
}

void SessionEngine::shutdown() {
    // 1. Snapshot everything the join needs, under mu_, and flip
    // shutting_down_ so submit_prompt/continue_session/compact_now refuse
    // to spawn new runners from this point on.
    std::vector<std::shared_ptr<Provider>> providers;
    std::vector<std::thread> threads;
    std::vector<std::unique_ptr<TitleJob>> retiring_title_jobs;
    std::vector<std::pair<std::shared_ptr<Provider>, std::string>> title_streams;
    std::vector<std::atomic<bool>*> flags;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (shutting_down_) return;
        shutting_down_ = true;
        for (auto& [id, flag] : interrupt_flags_)
            if (flag) flag->store(true);
        for (auto& [id, provider] : session_providers_)
            providers.push_back(provider);
        for (auto& [id, provider] : fallback_providers_)
            providers.push_back(provider);
        for (auto& [id, t] : runner_threads_)
            if (t.joinable()) threads.push_back(std::move(t));
        for (auto& [id, flag] : interrupt_flags_)
            flags.push_back(flag);
        // The moved-from thread handles are gone; drop the map entries so
        // nothing can join them twice.
        runner_threads_.clear();
        retiring_title_jobs = std::move(title_jobs_);
        title_jobs_.clear();
        for (auto& j : retiring_title_jobs) {
            j->cancel->store(true);
            title_streams.emplace_back(j->provider, j->stream_token);
        }
    }

    // 2. Release the ask waits and cancel in-flight HTTP requests (no locks
    // held — cancel can block on network teardown). Permission waits are
    // released the same way BEFORE the join below: a worker parked on an
    // approval cannot be joined out, and shutdown must not hang on one.
    // Title streams are cancelled through their scoped tokens too — the
    // cancel flag alone cannot interrupt a parked HTTP transfer, and the
    // joins in 3b would hang on it.
    cancel_pending_asks();
    if (perm_broker_)
        perm_broker_->cancel_all("engine shutdown");
    for (auto& provider : providers)
        provider->cancel();
    for (auto& [provider, token] : title_streams)
        if (provider) provider->cancel(token);

    // 3. Join runners after cancelling broker waits and streams.
    for (auto& t : threads)
        t.join();

    // 3b. Join tracked title workers (cancel flags were set under mu_ in
    // step 1, so each job aborts promptly instead of streaming on).
    for (auto& j : retiring_title_jobs)
        if (j->worker.joinable()) j->worker.join();

    // 4. Free per-session interrupt flags (workers are gone by now).
    for (auto* flag : flags)
        delete flag;
    {
        std::lock_guard<std::mutex> lock(mu_);
        interrupt_flags_.clear();
        session_providers_.clear();
        fallback_providers_.clear();
        session_stream_tokens_.clear();
    }
}

void SessionEngine::cancel_pending_asks() {
    cancel_pending_asks("");
}

void SessionEngine::cancel_pending_asks(const std::string& session_id) {
    std::lock_guard<std::mutex> lock(ask_mu_);
    for (auto& [call_id, pa] : pending_ask_) {
        if (!session_id.empty() && pa.session_id != session_id) continue;
        if (!pa.replied) {
            pa.answer = "(interrupted)";
            pa.replied = true;
        }
    }
    asking_cv_.notify_all();
}

std::string SessionEngine::create_session(const std::string& project_dir,
                                           const std::string& agent_id,
                                           const std::string& model_id,
                                           const std::string& provider_id,
                                           std::optional<SessionMode> initial_mode) {
    // The new session's defaults (model, agent, mode, skills) come from the
    // project it is created in, not the one the app happens to have loaded.
    auto cfg = config_for(project_dir);
    const AppConfig& conf = cfg->merged;
    std::string eff_model = model_id.empty() ? conf.model : model_id;
    std::string eff_agent = agent_id.empty() ? conf.agent : agent_id;

    // Determine provider: use explicit arg, then fall back to registered providers
    std::string eff_provider = provider_id;
    if (eff_provider.empty()) {
        const auto registry = providers_snapshot();
        if (registry->get("anthropic"))      eff_provider = "anthropic";
        else if (registry->get("openai"))    eff_provider = "openai";
        else {
            auto ids = registry->available_ids();
            if (!ids.empty()) eff_provider = ids.front();
        }
    }

    if (eff_provider.empty()) {
        publish_failure("", "No provider available: none registered");
        return "";
    }

    nlohmann::json model_json;
    model_json["id"]          = eff_model;
    model_json["provider_id"] = eff_provider;
    model_json["mode"]        = initial_mode
        ? (*initial_mode == SessionMode::Plan ? "plan"
           : *initial_mode == SessionMode::Chat ? "chat" : "build")
        : conf.default_mode;
    model_json["skills"]      = conf.default_skills;

    try {
        auto session = store_.create(project_dir, eff_agent, model_json.dump());
        return session.id;
    } catch (const DbError& e) {
        // Runs on the GUI looper thread; a failure must surface, not escape
        // into BApplication::MessageReceived.
        publish_db_error("", e.what());
        return "";
    }
}

void SessionEngine::submit_prompt(const std::string& session_id,
                                   const std::string& text) {
    submit_prompt(session_id, text, {});
}

void SessionEngine::submit_prompt(const std::string& session_id,
                                   const std::string& text,
                                   const std::vector<Attachment>& attachments) {
    // Pop any queued mode-change notice. It rides as metadata on this row
    // (ContextBuilder prepends it to the outgoing text) instead of being
    // persisted as its own message. First message of a session: dropped —
    // the system prompt's mode block already states the mode.
    std::string mode_notice;
    {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = pending_mode_notice_.find(session_id);
        if (it != pending_mode_notice_.end()) {
            if (!store_.load_messages(session_id).empty())
                mode_notice = it->second;
            pending_mode_notice_.erase(session_id);
        }
    }

    // Slash-command skill invocation ("/caveman fix the commit"): one-shot.
    // The skill body is resolved now (submit time) so the row is immutable
    // even if the file changes mid-session, and rides this row as metadata
    // exactly like mode_notice. The transcript keeps the raw text. When the
    // skill is already enabled for the session (model_json["skills"]) the
    // system prompt carries it — record that instead of duplicating the
    // body.
    std::string skill_id, skill_args, skill_block;
    bool skill_active = false;
    try {
        auto sess = store_.get(session_id);
        if (sess) {
            SkillInfo sk;
            std::string args;
            if (parse_skill_invocation(sess->directory, text, sk, args)) {
                skill_id = sk.id;
                skill_args = args;
                auto mj = nlohmann::json::parse(sess->model_json, nullptr,
                                                false);
                if (mj.is_object() && mj.contains("skills")
                        && mj["skills"].is_array()) {
                    for (auto& s : mj["skills"]) {
                        if (s.is_string() && s.get<std::string>() == sk.id) {
                            skill_active = true;
                            break;
                        }
                    }
                }
                if (!skill_active)
                    skill_block = build_skills_block(sess->directory, {sk.id},
                                                     mode_label(get_mode(session_id)));
            }
        }
    } catch (const DbError& e) {
        // GUI-thread read needed to build the row; abort the turn before
        // publishing Prompted (same contract as the append below).
        publish_db_error(session_id, e.what());
        return;
    }

    // Persist the user message
    nlohmann::json data;
    data["role"] = "user";
    data["text"] = text;
    if (!mode_notice.empty())
        data["mode_notice"] = mode_notice;
    if (!skill_id.empty()) {
        data["skill"] = skill_id;
        data["skill_args"] = skill_args;
        if (skill_active)
            data["skill_active"] = true;
        else if (!skill_block.empty())
            data["skill_block"] = skill_block;
    }
    if (!attachments.empty()) {
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& att : attachments) {
            // Text payloads are clamped to MAX_TEXT_ATTACHMENT_BYTES no
            // matter which side of the boundary supplied them, so a
            // programmatic caller can't flood context either.
            const bool is_text = att.kind == "text";
            std::string b64 = att.data_b64;
            if (!is_text && !b64.empty() && image_payload_oversize(b64)) {
                arr.push_back(oversize_attachment_row(att));
                continue;
            }
            if (!b64.empty() && is_text) {
                b64 = util::base64_encode(
                    clamp_text_attachment(util::base64_decode(b64)));
            }
            if (b64.empty() && !att.path.empty()) {
                std::ifstream f(att.path, std::ios::binary);
                if (!f) {
                    fprintf(stderr, "haicode: attachment unreadable, marking absent: %s\n",
                            att.path.c_str());
                    arr.push_back(absent_attachment_row(att));
                    continue;
                }
                std::string raw;
                if (is_text) {
                    std::ostringstream ss;
                    ss << f.rdbuf();
                    raw = clamp_text_attachment(ss.str());
                } else {
                    raw.resize(MAX_IMAGE_ATTACHMENT_BYTES + 1);
                    f.read(raw.data(), raw.size());
                    raw.resize(static_cast<size_t>(f.gcount()));
                    if (raw.size() > MAX_IMAGE_ATTACHMENT_BYTES) {
                        arr.push_back(oversize_attachment_row(att));
                        continue;
                    }
                }
                b64 = util::base64_encode(raw);
            }
            if (b64.empty()) {
                // 0-byte file (or neither payload nor path): keep a marker
                // so the transcript shows something was attached instead of
                // silently dropping it.
                arr.push_back(absent_attachment_row(att));
                continue;
            }
            arr.push_back({
                {"kind",       att.kind},
                {"media_type", att.media_type},
                {"path",       att.path},
                {"data_b64",   b64}
            });
        }
        if (!arr.empty())
            data["attachments"] = arr;
    }
    // Persist-or-queue, atomically under mu_. A prompt submitted while
    // foreground work runs is queued as a fully prepared row (attachments
    // and skill metadata were inlined above, so nothing depends on files
    // staying unchanged); its user_prompted row is written only when the
    // turn actually starts, so it can never land between a tool_use row and
    // its results. The idle path claims the session and hands the row to a
    // fresh runner.
    bool queued = false;
    size_t queued_count = 0;
    std::thread retired;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (shutting_down_ || retiring_sessions_.count(session_id)) return;
        bool running = session_running_.count(session_id)
                    && session_running_[session_id];
        if (running) {
            prompt_queue_[session_id].push_back(data.dump());
            queued_count = prompt_queue_[session_id].size();
            queued = true;
        } else {
            retired = spawn_runner_locked(session_id, data.dump());
        }
    }
    // Both joins and publishes happen outside mu_: the retired runner's final
    // acts are a publish and a mu_-scoped clear, and handlers may re-enter
    // the engine (std::mutex is not recursive).
    if (retired.joinable()) retired.join();
    if (queued) {
        nlohmann::json qev;
        qev["session_id"] = session_id;
        qev["text"] = text;
        qev["queued_count"] = queued_count;
        bus_.publish(events::EventType::PromptQueued, qev);
    }
}

void SessionEngine::inject_message(const std::string& session_id,
                                   const std::string& text) {
    // An explicit injection (plan approval) supersedes any queued mode
    // notice: its own text already tells the model the mode changed.
    nlohmann::json data;
    data["role"] = "user";
    data["text"] = text;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (shutting_down_ || retiring_sessions_.count(session_id)) return;
        pending_mode_notice_.erase(session_id);
        // The approving runner may not have cleared session_running_ yet
        // (it is between the plan-proposal break and its idle flip). Queue
        // instead of appending: a row written now could interleave with a
        // queued prompt's turn, and continue_session's spawn would no-op
        // against the still-running flag — stranding the approval. The
        // drain persists and runs it as its own turn.
        if (!shutting_down_) {
            bool running = session_running_.count(session_id)
                        && session_running_[session_id];
            if (running) {
                prompt_queue_[session_id].push_back(data.dump());
                return;
            }
        }
    }
    try {
        uint64_t gen = append_transcript_row(session_id, "user_prompted",
                                             data.dump());

        nlohmann::json ev;
        ev["session_id"] = session_id;
        ev["text"] = text;
        ev["row_gen"] = gen;
        bus_.publish(events::EventType::Prompted, ev);
    } catch (const DbError& e) {
        // GUI-thread persist; surface instead of escaping into the looper.
        publish_db_error(session_id, e.what());
    }
}

bool SessionEngine::plan_pending(const std::string& sid, const std::string& call,
                                 const std::string& path) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = pending_plans_.find(sid);
    return !shutting_down_ && !retiring_sessions_.count(sid) && it != pending_plans_.end()
        && !it->second.queued && it->second.call == call && it->second.path == path;
}

bool SessionEngine::decide_plan(const std::string& sid, const std::string& call,
                                const std::string& path, bool approved) {
    std::thread retired;
    {
        std::unique_lock<std::mutex> lock(mu_);
        auto it = pending_plans_.find(sid);
        if (shutting_down_ || retiring_sessions_.count(sid) || it == pending_plans_.end()
            || it->second.queued || it->second.call != call || it->second.path != path)
            return false;
        it->second.queued = true;
        if (!approved) {
            const std::string directory = it->second.directory;
            lock.unlock();
            // Retire whatever the file says now: the user may have edited it
            // since the proposal. A missing or already retired file is done.
            auto plan = load_latest_plan(directory, path);
            if (!plan.path.empty()
                && !util::atomic_write_file(path, "<!-- haicode-status: discarded -->\n"
                                            + plan.content).empty()) {
                reopen_review(sid, path);
                return false;
            }
            lock.lock();
            it = pending_plans_.find(sid);
            if (it != pending_plans_.end() && it->second.path == path)
                pending_plans_.erase(it);
            return true;
        }
        auto row = nlohmann::json{{"approval_path", path}}.dump();
        if (session_running_[sid]) prompt_queue_[sid].push_back(row);
        else retired = spawn_runner_locked(sid, row);
    }
    if (retired.joinable()) retired.join();
    return true;
}

void SessionEngine::continue_session(const std::string& session_id) {
    std::thread retired;
    {
        std::lock_guard<std::mutex> lock(mu_);
        // No new runners during destruction (see submit_prompt); a retiring
        // session was deleted — refuse rather than resurrect it.
        if (shutting_down_ || retiring_sessions_.count(session_id)) return;
        bool running = session_running_.count(session_id) && session_running_[session_id];
        if (!running)
            retired = spawn_runner_locked(session_id, "");
    }
    if (retired.joinable()) retired.join();
}

void SessionEngine::retry_last_turn(const std::string& session_id) {
    std::thread retired;
    try {
        // Read the stored history before taking mu_ (same discipline as
        // compact_now) — SQLite work does not belong inside the engine lock.
        int last_prompt_seq = -1;
        for (const auto& m : store_.load_messages(session_id))
            if (m.type == "user_prompted")
                last_prompt_seq = m.seq;
        if (last_prompt_seq < 0) return;

        {
            std::lock_guard<std::mutex> lock(mu_);
            // No new runners during destruction (see submit_prompt).
            if (shutting_down_ || retiring_sessions_.count(session_id)) return;
            // Refuse while the agentic loop is mid-run: deleting rows under a
            // live runner would corrupt the turn it is still writing.
            if (session_running_.count(session_id) && session_running_[session_id])
                return;

            store_.delete_messages_after(session_id, last_prompt_seq);
            // Rearm the compaction hysteresis so the retried turn's first
            // step is allowed to compact if needed (same as submit_prompt).
            last_compaction_step_[session_id] = -1;

            retired = spawn_runner_locked(session_id, "");
        }
    } catch (const DbError& e) {
        // GUI-thread reads/writes; surface instead of escaping into the looper.
        publish_db_error(session_id, e.what());
    }
    if (retired.joinable()) retired.join();
}

void SessionEngine::set_permission_broker(PermissionRequestBroker* broker) {
    perm_broker_ = broker;
    if (broker) {
        // Route unresolved gate Asks through the broker so they carry full
        // context and become cancellable.
        permissions_.set_ask_callback_ex(
            [broker](const ToolContext& ctx, const std::string& tool_name,
                     const std::string& action, const std::string& resource,
                     const nlohmann::json& input) -> PermissionEffect {
                PermissionRequest req;
                req.session_id = ctx.session_id;
                req.call_id = ctx.call_id;
                req.tool_name = tool_name;
                req.action = action;
                req.resource = resource;
                req.working_dir = ctx.working_dir;
                req.input = input;
                return broker->submit(std::move(req)).effect;
            });
    } else {
        permissions_.set_ask_callback_ex(PermissionGate::AskCallbackEx());
    }
}

void SessionEngine::interrupt(const std::string& session_id) {
    // 1. Set interrupt flag and fetch this session's provider + stream token
    // (under lock). The token scopes the cancel to THIS session's in-flight
    // stream: two sessions can share one Provider object, and an unscoped
    // cancel() aborted the other session's transfer too.
    std::shared_ptr<Provider> active_provider;
    std::shared_ptr<Provider> fallback_provider;
    std::string stream_token;
    size_t discarded = 0;
    std::string unapproved;  // plan whose queued approval is dropped below
    {
        std::lock_guard<std::mutex> lock(mu_);

        auto run_it = session_running_.find(session_id);
        bool running = run_it != session_running_.end() && run_it->second;
        auto qit = prompt_queue_.find(session_id);
        bool queued = qit != prompt_queue_.end() && !qit->second.empty();
        auto flag = interrupt_flags_.find(session_id);
        if (!running && !queued) return;
        // Do not send another cancellation for an unwinding turn or drop a
        // prompt submitted after that turn was already cancelled.
        if (running && flag != interrupt_flags_.end() && flag->second->load())
            return;
        ++interrupts_in_progress_[session_id];
        if (flag != interrupt_flags_.end()) flag->second->store(true);

        if (queued) {
            discarded = qit->second.size();
            for (const auto& row : qit->second) {
                auto data = nlohmann::json::parse(row, nullptr, false);
                if (data.is_object() && data.contains("approval_path"))
                    unapproved = data["approval_path"].get<std::string>();
            }
            prompt_queue_.erase(qit);
        }

        auto tok_it = session_stream_tokens_.find(session_id);
        if (tok_it != session_stream_tokens_.end())
            stream_token = tok_it->second;

        auto prov_it = session_providers_.find(session_id);
        if (prov_it != session_providers_.end())
            active_provider = prov_it->second;
        auto fallback = fallback_providers_.find(session_id);
        if (fallback != fallback_providers_.end()) fallback_provider = fallback->second;
    }

    // 2. Cancel THIS session's in-flight stream — the provider aborts the
    // matching transfer immediately so the agentic loop can break out.
    // We do NOT join the runner thread here: interrupt() is called from the
    // UI thread, and the runner may be blocked on a permission future (which
    // would deadlock the join). The thread will be joined lazily on the next
    // submit_prompt()/continue_session() call, and the Interrupted event
    // below gives the UI immediate feedback.
    if (active_provider && !stream_token.empty())
        active_provider->cancel(stream_token);
    if (fallback_provider && !stream_token.empty())
        fallback_provider->cancel(stream_token);

    // Title refinement is maintenance work, not foreground state: cancel any
    // in-flight job for THIS session (flag + scoped token) without joining.
    std::vector<std::shared_ptr<Provider>> title_providers;
    std::vector<std::string> title_tokens;
    std::vector<std::shared_ptr<std::atomic<bool>>> title_cancels;
    {
        std::lock_guard<std::mutex> lock(mu_);
        for (auto& j : title_jobs_) {
            if (j->session_id != session_id) continue;
            title_providers.push_back(j->provider);
            title_tokens.push_back(j->stream_token);
            title_cancels.push_back(j->cancel);
        }
    }
    for (size_t i = 0; i < title_providers.size(); ++i) {
        title_cancels[i]->store(true);
        if (title_providers[i]) title_providers[i]->cancel(title_tokens[i]);
    }

    // 3. Release any ask_user wait for THIS session: mark it replied with
    // "(interrupted)" and wake asking_cv_. The worker overwrites the
    // placeholder row and the post-wait interrupt_flag check breaks the
    // loop — without this, a session parked on a question would hang until
    // engine destruction. Scoped so stopping one session never answers
    // another session's open question.
    cancel_pending_asks(session_id);

    // 3b. Deny any permission approval THIS session is parked on, and
    // auto-deny its requests until the next run re-arms submissions. Same
    // scoping rationale as cancel_pending_asks.
    if (perm_broker_)
        perm_broker_->cancel_session(session_id, "run interrupted");

    {
        std::lock_guard<std::mutex> lock(mu_);
        --interrupts_in_progress_[session_id];
        run_cv_.notify_all();
    }

    // 4. Publish Interrupted event so UIs know the interrupt was processed.
    // `discarded` counts prompts that were queued before the interrupt and
    // are now gone, so the UI can say so instead of silently dropping them.
    nlohmann::json ev;
    ev["session_id"] = session_id;
    ev["discarded"] = discarded;
    bus_.publish(events::EventType::Interrupted, ev);

    // A proposal outlives an interrupt: Stop cancels the running turn, not a
    // plan that is still waiting for review. An approval that was only queued
    // never ran, so ask for it again.
    if (!unapproved.empty()) reopen_review(session_id, unapproved);
}

bool SessionEngine::is_running(const std::string& session_id) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = session_running_.find(session_id);
    return it != session_running_.end() && it->second;
}

bool SessionEngine::can_interrupt(const std::string& session_id) {
    std::lock_guard<std::mutex> lock(mu_);
    auto run = session_running_.find(session_id);
    if (run == session_running_.end() || !run->second) return false;
    auto flag = interrupt_flags_.find(session_id);
    return flag != interrupt_flags_.end() && !flag->second->load();
}

size_t SessionEngine::queued_prompt_count(const std::string& session_id) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = prompt_queue_.find(session_id);
    return it == prompt_queue_.end() ? 0 : it->second.size();
}

std::vector<std::string> SessionEngine::running_sessions() {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<std::string> ids;
    for (const auto& [id, running] : session_running_)
        if (running) ids.push_back(id);
    return ids;
}

bool SessionEngine::try_running_sessions(std::vector<std::string>& out) {
    std::unique_lock<std::mutex> lock(mu_, std::try_to_lock);
    if (!lock.owns_lock()) return false;
    out.clear();
    for (const auto& [id, running] : session_running_)
        if (running) out.push_back(id);
    return true;
}

InFlightStream SessionEngine::load_with_in_flight(
        const std::string& session_id, const std::function<void()>& load) {
    std::lock_guard<std::mutex> lock(in_flight_mu_);
    load();
    auto it = in_flight_.find(session_id);
    InFlightStream snapshot = it == in_flight_.end() ? InFlightStream{} : it->second;
    auto gen = row_gen_.find(session_id);
    snapshot.row_gen = gen == row_gen_.end() ? 0 : gen->second;
    return snapshot;
}

uint64_t SessionEngine::append_transcript_row(const std::string& session_id,
                                              const std::string& type,
                                              const std::string& data_json,
                                              bool end_stream) {
    std::lock_guard<std::mutex> lock(in_flight_mu_);
    store_.append_message(session_id, type, data_json);
    if (end_stream) in_flight_.erase(session_id);
    return ++row_gen_[session_id];
}

bool SessionEngine::run_when_idle(const std::function<void()>& work) {
    std::lock_guard<std::mutex> lock(mu_);
    if (shutting_down_) return false;
    for (const auto& [id, running] : session_running_)
        if (running) return false;
    for (const auto& job : title_jobs_)
        if (!job->done->load()) return false;
    work();
    return true;
}

bool SessionEngine::delete_session(const std::string& session_id,
                                   std::string& error) {
    error.clear();

    // 1. Mark retiring and snapshot everything that must be joined, under
    //    mu_. From here every spawn path refuses the session and its queued
    //    prompts are discarded, so no new foreground work can appear while
    //    we tear it down.
    std::thread runner;
    std::vector<std::unique_ptr<TitleJob>> retiring_title_jobs;
    std::vector<std::pair<std::shared_ptr<Provider>, std::string>> title_streams;
    std::atomic<bool>* flag = nullptr;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (shutting_down_) {
            error = "engine is shutting down";
            return false;
        }
        if (retiring_sessions_.count(session_id)) {
            // A previous delete already retired (and removed) the session —
            // repeated cleanup is a safe no-op.
            if (!store_.get(session_id)) return true;
            // Retired but still present: an earlier DB delete failed and the
            // mark was rolled back; treat this call as a fresh attempt.
        }
        retiring_sessions_.insert(session_id);
        prompt_queue_.erase(session_id);

        auto fit = interrupt_flags_.find(session_id);
        if (fit != interrupt_flags_.end() && fit->second) {
            flag = fit->second;
            flag->store(true);
        }
        auto th = runner_threads_.find(session_id);
        if (th != runner_threads_.end() && th->second.joinable())
            runner = std::move(th->second);
        runner_threads_.erase(session_id);

        std::vector<std::unique_ptr<TitleJob>> live;
        live.reserve(title_jobs_.size());
        for (auto& j : title_jobs_) {
            if (j->session_id != session_id) {
                live.push_back(std::move(j));
                continue;
            }
            j->cancel->store(true);
            title_streams.emplace_back(j->provider, j->stream_token);
            retiring_title_jobs.push_back(std::move(j));
        }
        title_jobs_.swap(live);
    }

    // 2. Release waits and cancel streams outside mu_ (network teardown can
    //    block). Mirrors interrupt() but never re-arms: a retiring session's
    //    approvals stay denied and its asks are answered "(interrupted)".
    std::string stream_token;
    std::shared_ptr<Provider> active_provider;
    std::shared_ptr<Provider> fallback_provider;
    {
        std::lock_guard<std::mutex> lock(mu_);
        auto tok = session_stream_tokens_.find(session_id);
        if (tok != session_stream_tokens_.end()) stream_token = tok->second;
        auto pit = session_providers_.find(session_id);
        if (pit != session_providers_.end()) active_provider = pit->second;
        auto fitb = fallback_providers_.find(session_id);
        if (fitb != fallback_providers_.end()) fallback_provider = fitb->second;
    }
    if (active_provider && !stream_token.empty())
        active_provider->cancel(stream_token);
    if (fallback_provider && !stream_token.empty())
        fallback_provider->cancel(stream_token);
    for (auto& [provider, token] : title_streams)
        if (provider) provider->cancel(token);
    cancel_pending_asks(session_id);
    if (perm_broker_)
        perm_broker_->cancel_session(session_id, "session deleted");

    // 3. Joins — never under an engine lock. The interrupt flag, cancelled
    //    approvals/asks, and scoped stream cancels above guarantee the
    //    workers reach their exit instead of parking forever.
    if (runner.joinable()) runner.join();
    for (auto& j : retiring_title_jobs)
        if (j->worker.joinable()) j->worker.join();

    // 4. Rows go last: the DB delete happens only after every worker that
    //    could write them has exited. A failure surfaces through `error`,
    //    rolls the retiring mark back, and leaves the session usable.
    try {
        store_.delete_session(session_id);
    } catch (const DbError& e) {
        error = e.what();
        fprintf(stderr, "[engine] session delete failed: %s\n", e.what());
        fflush(stderr);
        std::lock_guard<std::mutex> lock(mu_);
        retiring_sessions_.erase(session_id);
        session_running_[session_id] = false;
        if (flag) flag->store(false);
        return false;
    }

    // 4b. The rows are gone, so the session's saved tool output has nothing
    //     left to serve. A failure here is logged only — the delete itself
    //     succeeded and must not be reported as failed; the orphan sweep in
    //     the GUI's housekeeping collects leftovers.
    if (std::string rm_err = remove_tool_output_dir(session_id); !rm_err.empty()) {
        fprintf(stderr, "[engine] tool-output folder not removed for %s: %s\n",
                session_id.c_str(), rm_err.c_str());
        fflush(stderr);
    }

    // 5. Clear every in-memory trace, then free the interrupt flag (its
    //    worker is joined). Other sessions' entries are untouched.
    {
        std::lock_guard<std::mutex> lock(mu_);
        session_running_.erase(session_id);
        pending_plans_.erase(session_id);
        approved_plans_.erase(session_id);
        session_modes_.erase(session_id);
        session_providers_.erase(session_id);
        fallback_providers_.erase(session_id);
        session_stream_tokens_.erase(session_id);
        turn_dirs_.erase(session_id);
        review_turn_.erase(session_id);
        last_compaction_step_.erase(session_id);
        last_request_shape_.erase(session_id);
        pending_mode_notice_.erase(session_id);
        prompt_queue_.erase(session_id);
        compaction_in_progress_.erase(session_id);
        interrupts_in_progress_.erase(session_id);
        if (flag) {
            auto it = interrupt_flags_.find(session_id);
            if (it != interrupt_flags_.end() && it->second == flag)
                interrupt_flags_.erase(it);
        }
    }
    {
        std::lock_guard<std::mutex> lock(ask_mu_);
        for (auto it = pending_ask_.begin(); it != pending_ask_.end();)
            if (it->second.session_id == session_id) it = pending_ask_.erase(it);
            else ++it;
    }
    {
        std::lock_guard<std::mutex> lock(in_flight_mu_);
        in_flight_.erase(session_id);
        row_gen_.erase(session_id);
    }
    permissions_.erase_session_state(session_id);
    delete flag;
    return true;
}

void SessionEngine::set_mode(const std::string& session_id, SessionMode mode) {
    // Resolve the previous mode before either copy is overwritten (get_mode
    // reads the in-memory cache, else the DB value update_mode is about to
    // replace).
    SessionMode prev = get_mode(session_id);
    {
        std::lock_guard<std::mutex> lock(mu_);
        session_modes_[session_id] = mode;
        if (prev != mode) {
            pending_mode_notice_[session_id] =
                mode == SessionMode::Plan ? kSwitchedToPlanMessage
              : mode == SessionMode::Chat ? kSwitchedToChatMessage
                                          : kSwitchedToBuildMessage;
        }
    }
    try {
        store_.update_mode(session_id, mode == SessionMode::Plan ? "plan"
                                                       : mode == SessionMode::Chat ? "chat"
                                                                                   : "build");
    } catch (const DbError& e) {
        // GUI-thread persist; surface instead of escaping into the looper.
        publish_db_error(session_id, e.what());
    }
}

void SessionEngine::update_provider_model(const std::string& session_id,
                                           const std::string& provider_id,
                                           const std::string& model_id) {
    try {
        store_.update_provider_model(session_id, provider_id, model_id);
    } catch (const DbError& e) {
        publish_db_error(session_id, e.what());
    }
}

void SessionEngine::update_inference(const std::string& session_id,
                                     const InferenceParams& params) {
    try {
        store_.update_inference(session_id, params);
    } catch (const DbError& e) {
        publish_db_error(session_id, e.what());
    }
}

std::vector<Todo> SessionEngine::get_todos(const std::string& session_id) {
    return store_.load_todos(session_id);
}

SessionMode SessionEngine::get_mode(const std::string& session_id) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = session_modes_.find(session_id);
        if (it != session_modes_.end()) return it->second;
    }
    // Not in memory (no prompt submitted yet this run): read from DB. The
    // fallback default comes from the session's own project config.
    std::string default_mode = session_config_for(session_id)->merged.default_mode;
    if (auto si = store_.get(session_id)) {
        try {
            auto mj = nlohmann::json::parse(si->model_json, nullptr, false);
            std::string ms = mj.value("mode", default_mode);
            if (ms == "plan") return SessionMode::Plan;
            if (ms == "chat") return SessionMode::Chat;
            return SessionMode::Build;
        } catch (...) {}
    }
    if (default_mode == "plan") return SessionMode::Plan;
    if (default_mode == "chat") return SessionMode::Chat;
    return SessionMode::Build;
}

void SessionEngine::publish_db_error(const std::string& session_id,
                                     const std::string& what) {
    fprintf(stderr, "[engine] database error: %s\n", what.c_str());
    fflush(stderr);
    publish_failure(session_id, "database error: " + what);
}

void SessionEngine::publish_failure(const std::string& session_id,
                                    const std::string& raw,
                                    ErrorCategory hint) {
    // The raw text can carry response bodies or echoed credentials; only
    // the classified report is safe to show, the raw string stays in the
    // log and in the retry classifier.
    const ErrorReport rep = classify_failure(raw, hint);
    nlohmann::json ev;
    ev["session_id"] = session_id;
    ev["error"] = raw;
    ev["category"] = error_category_name(rep.category);
    ev["reason"] = rep.reason;
    ev["detail"] = rep.detail;
    bus_.publish(events::EventType::StepFailed, ev);
}

void SessionEngine::runner_main(const std::string& session_id,
                                const std::string& initial_row) {
    {
        std::unique_lock<std::mutex> lock(mu_);
        run_cv_.wait(lock, [&] { return interrupts_in_progress_[session_id] == 0; });
        if (perm_broker_) perm_broker_->allow_submissions(session_id);
    }
    run_turn_barried(session_id, initial_row);
    drain_queue_and_finish(session_id);
}

bool SessionEngine::start_approval(const std::string& sid, const std::string& path) {
    Proposal proposal;
    try {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = pending_plans_.find(sid);
        if (shutting_down_ || retiring_sessions_.count(sid) || it == pending_plans_.end()
            || !it->second.queued || it->second.path != path) return false;
        auto session = store_.get(sid);
        if (!session || session->directory != it->second.directory) {
            pending_plans_.erase(it);
            return false;
        }
        store_.update_mode(sid, "build");
        session_modes_[sid] = SessionMode::Build;
        pending_mode_notice_.erase(sid);
        proposal = it->second;
        approved_plans_[sid] = std::move(it->second);
        pending_plans_.erase(it);
    } catch (const DbError&) {
        reopen_review(sid, path);
        throw;
    }
    // The file is what the user approved: they may have edited it during
    // review. A plan without a task list leaves the current todos alone.
    auto plan = load_latest_plan(proposal.directory, path);
    auto todos = parse_plan_tasks(plan.path.empty() ? proposal.markdown : plan.content);
    if (!todos.empty()) seed_todos(sid, todos);
    return true;
}

void SessionEngine::run_turn_barried(const std::string& session_id,
                                     const std::string& prompt_row) {
    try {
        if (!prompt_row.empty()) {
            auto data = nlohmann::json::parse(prompt_row, nullptr, false);
            if (data.is_discarded() || !data.is_object()) return;
            if (data.contains("approval_path")) {
                if (!start_approval(session_id, data.at("approval_path").get<std::string>())) {
                    publish_failure(session_id, "The proposed plan is no longer pending");
                    return;
                }
                data = {{"role", "user"}, {"text", kPlanApprovedMessage}};
            }
            if (!store_prompt_row(session_id, data)) return;
        }
        agentic_loop(session_id);
    } catch (const DbError& e) {
        // Loop-thread persist failures get their own clause so the message
        // reads "database error: …" rather than "internal error: …".
        publish_db_error(session_id, e.what());
    } catch (const std::exception& e) {
        // Exception barrier: anything escaping the loop (e.g. nlohmann
        // type_error.316 on invalid UTF-8) must surface as a failed step,
        // not propagate out of the thread and abort the whole app.
        fprintf(stderr, "[engine] internal error in agentic loop: %s\n",
                e.what());
        fflush(stderr);
        publish_failure(session_id, std::string("internal error: ") + e.what());
    } catch (...) {
        fprintf(stderr, "[engine] internal error in agentic loop "
                        "(unknown exception)\n");
        fflush(stderr);
        publish_failure(session_id, "internal error: unknown exception");
    }
    std::lock_guard<std::mutex> lock(mu_);
    turn_dirs_.erase(session_id);
    session_providers_.erase(session_id);
    session_stream_tokens_.erase(session_id);
}

void SessionEngine::drain_queue_and_finish(const std::string& session_id) {
    bool stopping = false;
    for (;;) {
        // Run every currently queued prompt as its own turn. FIFO order is
        // preserved; each gets a fresh interruption state and re-armed
        // broker submissions so an interrupt that stopped the previous turn
        // does not poison (or silently deny) the next one.
        for (;;) {
            std::string row;
            {
                std::unique_lock<std::mutex> lock(mu_);
                run_cv_.wait(lock, [&] { return interrupts_in_progress_[session_id] == 0; });
                if (shutting_down_) { stopping = true; break; }
                // Retiring: the session was deleted mid-drain. Do not reset
                // the interrupt flag or re-arm approvals for another queued
                // turn — exit and let the flag clear read false.
                if (retiring_sessions_.count(session_id)) { stopping = true; break; }
                auto qit = prompt_queue_.find(session_id);
                if (qit == prompt_queue_.end() || qit->second.empty()) break;
                row = qit->second.front();
                qit->second.pop_front();
                auto fit = interrupt_flags_.find(session_id);
                if (fit != interrupt_flags_.end() && fit->second)
                    fit->second->store(false);
                if (perm_broker_) perm_broker_->allow_submissions(session_id);
            }
            run_turn_barried(session_id, row);
        }
        if (stopping) break;

        // Announce completion, then decide atomically under mu_. The flag is
        // still true here, so a prompt racing in during publication —
        // including one submitted synchronously from a TurnEnded handler on
        // THIS thread — queues instead of spawning, and the re-check below
        // drains it. Only when the queue is empty does the session go idle,
        // so a submission at runner exit can never be stranded.
        nlohmann::json ev;
        ev["session_id"] = session_id;
        bus_.publish(events::EventType::TurnEnded, ev);
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (shutting_down_) {
                // Shutdown discards queued work and must not restart it.
                prompt_queue_.erase(session_id);
                session_running_[session_id] = false;
                return;
            }
            auto qit = prompt_queue_.find(session_id);
            if (qit == prompt_queue_.end() || qit->second.empty()) {
                prompt_queue_.erase(session_id);
                // The runner's last engine-touching act: a submitter that
                // observes idle joins this already-exiting thread in
                // spawn_runner_locked's caller (never a self-join — this
                // thread no longer takes engine locks afterwards).
                session_running_[session_id] = false;
                return;
            }
        }
    }
    if (stopping) {
        // Shutdown discards queued work and must not restart it; the flag
        // clears so post-shutdown observers never see the session running.
        std::lock_guard<std::mutex> lock(mu_);
        prompt_queue_.erase(session_id);
        session_running_[session_id] = false;
    }
}std::thread SessionEngine::spawn_runner_locked(const std::string& session_id,
                                        const std::string& initial_row) {
    // Caller holds mu_ and has confirmed the session is idle. The previous
    // thread is detached from its slot here and joined by the caller after
    // mu_ is released (see header).
    std::thread retired;
    auto th_it = runner_threads_.find(session_id);
    if (th_it != runner_threads_.end() && th_it->second.joinable())
        retired = std::move(th_it->second);

    if (interrupt_flags_.count(session_id))
        delete interrupt_flags_[session_id];
    interrupt_flags_[session_id] = new std::atomic<bool>(false);
    session_running_[session_id] = true;

    std::string row = initial_row;
    runner_threads_[session_id] = std::thread([this, session_id, row]() {
        runner_main(session_id, row);
    });
    return retired;
}

bool SessionEngine::store_prompt_row(const std::string& session_id,
                                     const nlohmann::json& data) {
    uint64_t gen = 0;
    try {
        gen = append_transcript_row(session_id, "user_prompted", data.dump());
    } catch (const DbError& e) {
        // The persisted row is the source of truth for the turn: without it
        // there is nothing to run, so surface the failure and skip the turn.
        publish_db_error(session_id, e.what());
        return false;
    }

    // Immediate heuristic autonaming: if the session still has no title,
    // derive one from this first user message so the sidebar is descriptive
    // without waiting for an LLM round-trip.
    if (session_config_for(session_id)->merged.autoname_sessions) {
        try {
            auto sess = store_.get(session_id);
            if (sess && sess->title.empty()) {
                std::string title =
                    derive_heuristic_title(data.value("text", ""));
                if (!title.empty()) {
                    store_.update_title(session_id, title);
                    nlohmann::json rev;
                    rev["session_id"] = session_id;
                    rev["title"] = title;
                    bus_.publish(events::EventType::SessionRenamed, rev);
                }
            }
        } catch (const DbError& e) {
            // Cosmetic write; the turn itself is already persisted.
            publish_db_error(session_id, e.what());
        }
    }

    // A fresh user turn rearms the compaction hysteresis so the first step
    // of this turn is allowed to compact again if needed.
    {
        std::lock_guard<std::mutex> lock(mu_);
        last_compaction_step_[session_id] = -1;
    }
    // Robo-Buddy budget and completed-review reuse are per user turn.
    reset_review_turn(session_id);

    auto todos = store_.load_todos(session_id);
    if (!todos.empty() && std::all_of(todos.begin(), todos.end(),
            [](const Todo& t) { return t.status == "completed"; }))
        seed_todos(session_id, {});

    // Prompted is published only now that the row is actually persisted —
    // never as a claim of persistence at enqueue time.
    nlohmann::json ev;
    ev["session_id"] = session_id;
    ev["text"] = data.value("text", "");
    ev["row_gen"] = gen;
    if (data.contains("attachments")) {
        nlohmann::json names = nlohmann::json::array();
        for (const auto& a : data["attachments"]) {
            std::string p = a.value("path", "");
            size_t slash = p.find_last_of('/');
            names.push_back(slash == std::string::npos ? p : p.substr(slash + 1));
        }
        ev["attachments"] = names;
    }
    bus_.publish(events::EventType::Prompted, ev);
    return true;
}

void SessionEngine::agentic_loop(const std::string& session_id) {
    // No global lock anymore: concurrent sessions run their loops in
    // parallel. Lifetime is guaranteed by ~SessionEngine()'s snapshot-join —
    // it flips shutting_down_ (closing the spawn paths), sets interrupt
    // flags, then joins exactly the threads it snapshotted under mu_ before
    // any engine state is freed. See engine.h.
    auto session_opt = store_.get(session_id);
    if (!session_opt) return;

    auto session = *session_opt;
    // Freeze this turn's project configuration to the session's directory as
    // of turn start. The pointer is kept for the whole turn, so the directory
    // the tools run in and the config they read (build command, agents.md,
    // instructions) always belong to the SAME project — a directory change
    // that lands mid-turn reaches the session's next turn, never half of
    // this one.
    //
    // Re-read the project from disk at EVERY turn start: the cache is a
    // within-turn sharing device (the gate's per-check lookups reuse this
    // entry), not a process-lifetime one. Without the drop, an agents.md
    // edited on disk — by the user, or by this agent's own write_agents_md —
    // stayed invisible to every later session in the project until a
    // Settings save or restart. load_session_config re-applies the trust
    // boundary, so a hand-edited gated key is stripped until re-trusted.
    invalidate_project_config(session.directory);
    auto cfg = config_for(session.directory);
    const AppConfig& conf = cfg->merged;
    {
        std::lock_guard<std::mutex> lock(mu_);
        turn_dirs_[session_id] = session.directory;
    }
    auto model_json = nlohmann::json::parse(session.model_json, nullptr, false);
    std::string model_id = model_json.value("id", conf.model);
    std::string provider_id = model_json.value("provider_id", "anthropic");

    // Resolve session mode. The in-memory cache (set_mode) wins; otherwise we
    // fall back to the value persisted in model_json (covers a fresh process
    // start with no toggling yet this run).
    SessionMode mode;
    {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = session_modes_.find(session_id);
        if (it != session_modes_.end()) {
            mode = it->second;
        } else {
            std::string mode_str = model_json.value("mode", conf.default_mode);
            mode = (mode_str == "plan") ? SessionMode::Plan
                 : (mode_str == "chat") ? SessionMode::Chat
                                        : SessionMode::Build;
            session_modes_[session_id] = mode;
        }
    }

    auto provider = providers_snapshot()->get(provider_id);
    if (!provider) {
        publish_failure(session_id, "No provider available for: " + provider_id);
        return;
    }
    // The registry key the provider object above was fetched under. The
    // per-step re-read below compares against this (not just provider_id)
    // so a mid-loop switch re-fetches the object and refreshes the cancel
    // map exactly once.
    std::string fetched_provider_id = provider_id;

    // Store active provider so interrupt() can cancel in-flight HTTP requests,
    // scoped to this run's stream token (Provider::stream/cancel): interrupting
    // this session must not abort another session streaming through the same
    // shared provider object. The token lives until the loop exits; the
    // mid-loop provider re-fetch keeps it (only the object changes).
    std::string run_token;
    std::atomic<bool>* interrupt_flag = nullptr;
    {
        std::lock_guard<std::mutex> lock(mu_);
        interrupt_flag = interrupt_flags_.at(session_id);
        session_providers_[session_id] = provider;
        run_token = "s:" + session_id + ":r" + std::to_string(next_run_seq_++);
        session_stream_tokens_[session_id] = run_token;
    }

    std::string prompt_tmpl = kDefaultSystemPrompt;
    constexpr int DEFAULT_MAX_STEPS = 50;
    int max_steps = DEFAULT_MAX_STEPS;
    auto ait = conf.agents.find(session.agent);
    if (ait != conf.agents.end()) {
        if (ait->second.system_prompt)
            prompt_tmpl = *ait->second.system_prompt;
        if (ait->second.max_steps && *ait->second.max_steps > 0)
            max_steps = *ait->second.max_steps;
    }
    // Per-session override (from the Inference tab) wins over agent/config.
    if (model_json.contains("max_steps") && model_json["max_steps"].is_number()) {
        int sess_ms = model_json.value("max_steps", 0);
        if (sess_ms > 0) max_steps = sess_ms;
    }
    // {{STEPS_LEFT}} in the stable template is re-substituted every step, so
    // the "byte-stable" body varies and defeats Anthropic prefix caching.
    // The dynamic block already shows the live count; warn, don't fail.
    if (prompt_tmpl.find("{{STEPS_LEFT}}") != std::string::npos) {
        fprintf(stderr, "[engine] warning: agent '%s' system_prompt contains "
                        "{{STEPS_LEFT}}; it will change every step and break "
                        "Anthropic prefix caching. Remove it — the dynamic "
                        "sentence already renders the count in the final "
                        "stretch of the session.\n",
                session.agent.c_str());
        fflush(stderr);
    }

    std::string os_info;
    struct utsname uts {};
    if (uname(&uts) == 0)
        os_info = std::string(uts.sysname) + " " + uts.release
              + " (" + uts.machine + ")";

    // Build the static instruction block once. Appended to the system prompt
    // every step so it survives the {{STEPS_LEFT}} re-render.
    std::string instructions_block;
    if (!conf.instructions.empty()) {
        instructions_block = "\n\n# Additional instructions\n\n";
        for (auto& s : conf.instructions) {
            if (s.empty()) continue;
            instructions_block += "- ";
            instructions_block += s;
            instructions_block += "\n";
        }
    }

    // Build the agents.md block once. Project-only; read by ConfigLoader.
    // Placed before instructions_block so per-config instructions can add to
    // or override what the project file says.
    std::string agents_md_block;
    if (!conf.agents_md.empty()) {
        agents_md_block = "\n\n# Project instructions (agents.md)\n\n"
                        + conf.agents_md;
    } else {
        agents_md_block = "\n\n# Project instructions\n\n"
            "No agents.md found for this project. If the user asks you to set "
            "up project instructions, or if you think a persistent record of "
            "build commands and conventions would help, use the "
            "`write_agents_md` tool to create one. It will be appended to "
            "your system prompt from the next turn on, in every session in "
            "this project.";
    }

    // Skills block: markdown files enabled for this session (persisted in
    // model_json["skills"]). Rebuilt each step so mid-session toggles in the
    // UI take effect on the next step. Part of the stable prompt body, like
    // agents.md — skill changes are rare, so prefix-cache impact matches.
    // The block carries a mode capability note, so it is also rebuilt when
    // the mode flips mid-loop (block_mode caches what the current block
    // was built with).
    std::vector<std::string> enabled_skills;
    if (model_json.contains("skills") && model_json["skills"].is_array()) {
        for (auto& s : model_json["skills"])
            if (s.is_string()) enabled_skills.push_back(s.get<std::string>());
    }
    std::string block_mode = mode_label(mode);
    std::string skills_block = build_skills_block(session.directory,
                                                  enabled_skills,
                                                  block_mode);

    // Plan-mode block: appended only when the session is in Plan mode. Tells
    // the model it must research and propose_plan rather than modify files.
    // The engine separately filters out state-modifying tools when this block
    // is active, so the model literally cannot call them.
    std::string plan_mode_block;
    if (mode == SessionMode::Plan) {
        plan_mode_block = kPlanModeInstructions;
    }

    // Chat-mode block: appended only when the session is in Chat mode.
    // Conversation + web research only; the engine separately strips every
    // tool except the chat allowlist, so there is zero local computer access.
    std::string chat_mode_block;
    if (mode == SessionMode::Chat) {
        chat_mode_block = kChatModeInstructions;
    }

    auto reviewer_instructions = [&]() -> std::string {
        const auto& buddy = conf.robo_buddy;
        if (!buddy.ready() || !tool_available("request_review", mode)
                || !tools_.get("request_review")) return {};
        // A Deny rule would refuse every call, so don't offer the tool.
        ToolContext review_ctx;
        review_ctx.session_id = session_id;
        review_ctx.working_dir = session.directory;
        review_ctx.mode = mode;
        if (tools_.evaluate("request_review", nlohmann::json::object(), review_ctx,
                            permissions_).effect == PermissionEffect::Deny) return {};
        std::string block = kRoboBuddyInstructions;
        block += mode == SessionMode::Plan ? kRoboBuddyPlanModeNote : kRoboBuddyBuildModeNote;
        if (buddy.max_calls_per_turn == 1) {
            block += "Only one review call per user turn. No follow-ups.\n";
        } else {
            block += "Limit: " + std::to_string(buddy.max_calls_per_turn)
                + " review calls per user turn, including the initial review. ";
            block += kRoboBuddyClarificationNote;
        }
        if (buddy.effort_mode == RoboBuddyConfig::EffortMode::Agent)
            block += kRoboBuddyAgentEffortNote;
        return block;
    };
    std::string robo_buddy_block = reviewer_instructions();

    std::string system = render_prompt(prompt_tmpl, model_id, os_info, session.directory, max_steps)
                       + agents_md_block
                       + skills_block
                       + instructions_block
                       + plan_mode_block
                       + chat_mode_block
                       + robo_buddy_block;

    // Dynamic per-step state ({{STEPS_LEFT}}, todos, offline note) is not
    // part of the system prompt: each step's changes ride the conversation
    // as a status update at the request's tail and stay there (persisted on
    // the step's assistant row), so the stable body AND the history stay
    // byte-identical across steps — prompt cache and thinking-block binding
    // both depend on it. Rebuilt every step below.
    StepStatus step_status;

    fprintf(stderr, "[engine] session=%s dir='%s' agent=%s mode=%s max_steps=%d (renewable, ceiling=%d) instructions=%zu\n",
            session_id.c_str(), session.directory.c_str(), session.agent.c_str(),
            mode_label(mode).c_str(),
            max_steps, kStepCeilingMultiplier * max_steps, conf.instructions.size());
    // The full prompt embeds project agents.md content; dump it only when
    // explicitly debugging prompt assembly. HAICODE_DEBUG_PROMPT is the
    // current name; the pre-rename HPCODE_DEBUG_PROMPT is accepted for one
    // release.
    const char* dbg_prompt = std::getenv("HAICODE_DEBUG_PROMPT");
    if (!dbg_prompt || !*dbg_prompt)
        dbg_prompt = std::getenv("HPCODE_DEBUG_PROMPT");
    if (dbg_prompt && *dbg_prompt) {
        fprintf(stderr, "[engine] system prompt:\n%s\n---\n", system.c_str());
    }
    fflush(stderr);

    // Once per turn, before the first request: shrink any pre-limits
    // tool_result rows still in context (see backfill_tool_output). Runs
    // before the interrupt flag is consulted so an interrupted turn still
    // makes progress on old rows; the store writes are idempotent.
    {
        auto context_rows = load_context_messages(session_id);
        backfill_tool_output(conf, session_id, context_rows);
    }

    // Agentic loop. The step budget is renewable: each todo completion above
    // the turn's high-water mark refills steps_left to max_steps, so a large
    // multi-file turn doesn't die mid-work while the model is still
    // performing normally. Two guards keep renewal loop-proof: only NEW
    // completions renew (completed_high_water), and ceiling_left caps the
    // turn at kStepCeilingMultiplier * max_steps iterations no matter what.
    // iter is the monotonic counter the compaction hysteresis keys off — it
    // must never go backwards, or step - last_compaction_step would go
    // negative and silently suppress auto-compaction for the rest of the
    // turn.
    int iter = 0;
    int steps_left = max_steps;
    int ceiling_left = kStepCeilingMultiplier * max_steps;
    // Completed todos at loop start: items finished in earlier turns must
    // not be "re-completed" for a renewal.
    int completed_high_water = 0;
    for (const auto& td : store_.load_todos(session_id))
        if (td.status == "completed") ++completed_high_water;
    // Input-token count reported by the provider on the previous step. The true
    // prompt size is input + cache_read + cache_write (cache reads/writes still
    // occupy the context window). Used to decide whether to compact.
    int prev_total_input = 0;
    // Once per loop: the first step that runs in Build/Plan marks the
    // session as having used its project directory (chat-only sessions
    // hide it in the sidebar).
    bool project_marked = false;
    // The user declined a review this turn: later requests are refused
    // without asking again.
    bool review_declined = false;
    // One plan at most is auto-retired per turn. Its session no longer owns a
    // plan afterwards, so repeating the finished todo list must not retire
    // somebody else's.
    bool plan_retired = false;
    // The previous step gave its answer beside nothing but bookkeeping calls,
    // so the model may end the turn without more text.
    bool answered = false;
    while (steps_left > 0 && ceiling_left > 0) {
        if (interrupt_flag && interrupt_flag->load()) break;

        // Re-read mode each step, before the skills re-read below (the
        // skills-block rebuild depends on it). The user can toggle Plan/Build
        // mid-loop (the GUI's _ToggleMode calls set_mode, which updates the
        // in-memory cache + DB synchronously); the tool allowlist and the
        // plan-mode system block below must reflect the flip on the next step,
        // not on the next turn.
        mode = get_mode(session_id);
        if (mode != SessionMode::Chat && !project_marked) {
            store_.mark_project_used(session_id);
            project_marked = true;
        }

        // Re-read model_id/provider_id (and inference params) from the session
        // each step. The user can change either via the dropdown mid-loop, and
        // the system prompt (re-rendered below) plus the outgoing request must
        // reflect the new values on the very next step.
        nlohmann::json mj_now;
        bool skills_changed = false;
        if (auto s_now = store_.get(session_id)) {
            mj_now = nlohmann::json::parse(s_now->model_json, nullptr, false);
            if (mj_now.is_object()) {
                if (auto v = mj_now.value("id", ""); !v.empty())        model_id    = v;
                if (auto v = mj_now.value("provider_id", ""); !v.empty()) provider_id = v;
                // Mid-loop provider switch: the strings above are not enough —
                // the provider OBJECT (connection, auth, base_url) and the
                // interrupt cancel map must follow. Re-fetch on change;
                // overwriting the same session_providers_ key drops the stale
                // entry. Unknown id: keep the old object and warn (review #7).
                if (provider_id != fetched_provider_id) {
                    auto next = providers_snapshot()->get(provider_id);
                    if (next) {
                        provider = next;
                        fetched_provider_id = provider_id;
                        std::lock_guard<std::mutex> lock(mu_);
                        session_providers_[session_id] = provider;
                        fprintf(stderr, "[engine] session=%s switched provider "
                                        "mid-loop -> %s\n",
                                session_id.c_str(), provider_id.c_str());
                    } else {
                        fprintf(stderr, "[engine] session=%s provider switch to "
                                        "unknown id '%s'; keeping %s\n",
                                session_id.c_str(), provider_id.c_str(),
                                fetched_provider_id.c_str());
                        provider_id = fetched_provider_id;
                    }
                }
                // Skills can be toggled mid-session from the UI; rebuild the
                // block so the change lands on the next step.
                std::vector<std::string> skills_now;
                if (mj_now.contains("skills") && mj_now["skills"].is_array()) {
                    for (auto& s : mj_now["skills"])
                        if (s.is_string())
                            skills_now.push_back(s.get<std::string>());
                }
                if (skills_now != enabled_skills) {
                    enabled_skills = std::move(skills_now);
                    skills_changed = true;
                }
            }
        }

        plan_mode_block = (mode == SessionMode::Plan) ? kPlanModeInstructions
                                                       : std::string{};
        chat_mode_block = (mode == SessionMode::Chat) ? kChatModeInstructions
                                                       : std::string{};
        robo_buddy_block = reviewer_instructions();

        // The skills block carries a mode capability note: rebuild it when
        // either the enabled set or the mode flipped this step.
        if (skills_changed || mode_label(mode) != block_mode) {
            block_mode = mode_label(mode);
            skills_block = build_skills_block(session.directory,
                                              enabled_skills, block_mode);
        }

        // Re-render the system prompt each step so {{MODEL}} and {{STEPS_LEFT}}
        // stay current. steps_left is renewable: a todo completion mid-turn
        // refills it to max_steps, so it can move up as well as down. Keep
        // this concatenation in lockstep with the initial one above — the
        // reviewer block was once dropped here, so every request the worker
        // saw lacked the reviewer instructions while still offering the tool.
        system = render_prompt(prompt_tmpl, model_id, os_info, session.directory,
                               steps_left) + agents_md_block + skills_block
                              + instructions_block + plan_mode_block + chat_mode_block
                              + robo_buddy_block;
        // steps_left changes each step (and resets on renewal) → re-render the
        // budget text too (empty outside the final stretch).
        step_status.budget = render_dynamic_prompt(model_id, os_info,
                                                   session.directory,
                                                   steps_left, max_steps);

        // The current todo list (Build and Chat modes) keeps the model
        // anchored to outstanding work. Chat allows todo_write, so it must
        // also see the list. Plan mode doesn't track it.
        step_status.todos_tracked = (mode != SessionMode::Plan);
        step_status.todos = step_status.todos_tracked
            ? render_todos_block(store_.load_todos(session_id))
            : std::string{};

        // Offline note: the tool list is filtered above, but the model is not
        // told why. State it explicitly so it doesn't hallucinate web lookups.
        // Re-checked every step, so a mid-turn toggle reaches the very next
        // request without touching the cached body.
        step_status.offline = offline_mode();

        auto messages = load_context_messages(session_id);

        // Active plan (.haicode/plans/): rides the history as a status
        // update, never the system prompt — a propose_plan in Build mode
        // (or a plan retiring) would otherwise rewrite the cached prefix on
        // the next turn. When this conversation proposed the plan, its full
        // text is already in context (the propose_plan call), so the update
        // only names it; a plan from another session is sent in full.
        // Chat mode has no propose/discard tools, so it never shows a plan
        // (the directory isn't even scanned); next_status_update carries the
        // last key forward so a mode switch is not read as a retirement.
        step_status.plans_tracked = (mode != SessionMode::Chat);
        if (!step_status.plans_tracked) {
            step_status.plan.clear();
            step_status.plan_key.clear();
        } else {
            ActivePlan plan = load_latest_plan(session.directory,
                                               approved_path(session_id, session.directory));
            step_status.plan_key = plan_state_key(plan);
            if (step_status.plan_key.empty())
                step_status.plan.clear();
            else if (plan_proposed_in_context(messages, plan))
                step_status.plan = "# Active plan\n\nThe plan proposed above "
                    "via propose_plan (" + plan.path + ") is the active plan.";
            else
                step_status.plan = "# Active plan (" + plan.path + ")\n\n"
                                 + plan.content;
        }

        // Vision fallback: when the primary is text-only and a fallback is
        // configured, describe any not-yet-described attachments (once,
        // persisted) so assembly below emits text instead of image bytes.
        // The provider's report (/props on llama.cpp) fills in where the
        // static tables lack local model data, without blocking here.
        bool primary_supports_vision =
            model_supports_vision(model_id, model_overrides()->vision, provider.get());
        if (!primary_supports_vision)
            backfill_attachment_descriptions(conf, session_id, messages, interrupt_flag, run_token);
        if (interrupt_flag && interrupt_flag->load()) break;

        auto tool_defs = tools_.definitions();
        // Filter tools by mode and current offline state at every step. The
        // registry applies the same predicate when a returned call executes.
        std::erase_if(tool_defs, [&](const ToolDefinition& td) {
            // Reuse the prompt's offline snapshot for this request.
            if (td.name == "request_review") return robo_buddy_block.empty();
            return !tool_available(td.name, mode);
        });
        // Vision gate: the screenshot tool returns an image the model must be
        // able to see. Hide it from text-only models unless a vision fallback
        // is configured (the returned PNG gets described by the backfill pass
        // above). model_id was re-read from the session above, so a mid-loop
        // model switch re-evaluates on the next step.
        std::erase_if(tool_defs, [&](const ToolDefinition& td) {
            return td.name == "screenshot"
                && !primary_supports_vision && !vision_fallback_ready(conf);
        });
        // Everything but the messages that shapes this step's request. Kept
        // per session so a manual compact_now can rebuild the request the
        // provider's prompt cache holds (inline summarization).
        StepRequestShape shape;
        shape.system = system;
        shape.tools = tool_defs;
        shape.model_id = model_id;
        shape.provider_id = provider_id;
        shape.accepts_images = primary_supports_vision;
        if (provider->replays_reasoning_items())
            shape.replay_reasoning_model = model_id;
        shape.replay_reasoning_text = provider->replays_reasoning_text(model_id);
        shape.status = step_status;
        if (mj_now.is_object()) {
            for (const char* key : {"max_tokens", "temperature", "top_p",
                                    "reasoning_effort"})
                if (mj_now.contains(key)) shape.inference[key] = mj_now[key];
        }
        shape.cache_key = session_id;
        {
            std::lock_guard<std::mutex> lock(mu_);
            last_request_shape_[session_id] = shape;
        }
        // Status update for this request (see build_step_request): persisted
        // on this step's assistant row so later requests replay it in place.
        nlohmann::json status_update;
        auto build_request = [&] {
            return build_step_request(shape, messages, &status_update);
        };
        LLMRequest req = build_request();

        // Auto-compaction: if the context is approaching the model's window,
        // summarize the older portion of the conversation before sending the
        // request. Disabled when the window is unknown (0) or auto_compact is off.
        //
        // Token count source: prefer the provider's reported usage from the
        // previous step (prev_total_input) since it's exact. It is a local
        // reset to 0 at the start of every turn, so step 0 of each turn falls
        // back to the chars/4 estimate (system + tools + messages); from
        // step 1 onward the real usage takes over.
        if (conf.auto_compact) {
            int window = haicode::get_context_window(provider_id, model_id,
                                                     model_overrides()->contexts,
                                                     provider.get());
            if (window > 0) {
                int threshold = usable_input_tokens(window,
                                                    req.max_tokens.value_or(kDefaultMaxTokens),
                                                    conf.compaction_buffer,
                                                    conf.auto_compact_threshold);
                int current_tokens = prev_total_input;
                if (current_tokens == 0) {
                    current_tokens = estimate_request_tokens(system, "",
                                                             req.messages,
                                                             tool_defs);
                }
                int lcs;
                bool already_compacting;
                {
                    std::lock_guard<std::mutex> lock(mu_);
                    auto it = last_compaction_step_.find(session_id);
                    lcs = (it != last_compaction_step_.end()) ? it->second : -1;
                    already_compacting =
                        compaction_in_progress_.count(session_id) > 0;
                }
                if (!already_compacting
                        && should_compact_with_hysteresis(current_tokens, threshold,
                                                          iter, lcs)) {
                    // Pass this step's request: the summary is generated
                    // inline on top of it, so the prompt cache covers the
                    // history instead of a full re-prefill.
                    if (compact_history(conf, session_id, *provider, model_id,
                                        provider_id, interrupt_flag,
                                        current_tokens, threshold, run_token,
                                        &req)) {
                        {
                            std::lock_guard<std::mutex> lock(mu_);
                            last_compaction_step_[session_id] = iter;
                        }
                        messages = load_context_messages(session_id);
                        req = build_request();
                    }
                }
            }
        }

        if (interrupt_flag && interrupt_flag->load()) break;

        std::string assistant_msg_id = haicode::util::make_id("amsg");

        // Register the step's in-flight stream BEFORE announcing it: a
        // frontend snapshot taken in between then already knows the step id,
        // so the deltas that follow are recognised as this step's. The guard
        // drops the entry on every exit from this iteration (failure,
        // interruption, exceptions); the success path drops it atomically
        // with the persist below.
        {
            std::lock_guard<std::mutex> lock(in_flight_mu_);
            in_flight_[session_id] = InFlightStream{assistant_msg_id, {}, {}};
        }
        struct InFlightGuard {
            SessionEngine& engine;
            const std::string& sid;
            ~InFlightGuard() {
                std::lock_guard<std::mutex> lock(engine.in_flight_mu_);
                engine.in_flight_.erase(sid);
            }
        } in_flight_guard{*this, session_id};

        // Publish step started
        {
            nlohmann::json ev;
            ev["session_id"] = session_id;
            ev["assistant_message_id"] = assistant_msg_id;
            ev["model_id"] = model_id;
            bus_.publish(events::EventType::StepStarted, ev);
        }

        std::string full_text;
        std::string full_reasoning;
        std::string text_id = haicode::util::make_id("txt");
        std::vector<ToolCall> tool_calls;
        // Finished thinking blocks (thinking text + encrypted signature) in
        // arrival order; persisted on the assistant row so later tool-loop
        // turns replay them verbatim.
        nlohmann::json thinking_blocks = nlohmann::json::array();
        // Provider-native reasoning items ({model, item}), persisted for
        // replay to the same provider/model on later steps.
        nlohmann::json reasoning_items = nlohmann::json::array();
        FinishReason finish_reason = FinishReason::EndTurn;
        TokenUsage usage;
        bool step_failed = false;
        std::string step_error;

        // In-flight usage tracking. on_finish carries the authoritative
        // usage; until it arrives (or when it never does — interrupt, or a
        // failure mid-stream) the cost is estimated from what the provider
        // reported so far plus the characters streamed. That estimate
        // drives the live provisional cost and prices partial responses,
        // which are billed by the provider even though they never finish.
        TokenUsage reported_usage;   // latest on_usage report
        bool usage_final = false;    // on_finish arrived
        size_t streamed_chars = 0;   // text + reasoning + tool input
        int est_request_tokens = -1; // lazily computed chars/4 estimate
        auto progress_due = std::chrono::steady_clock::time_point{};
        auto inflight_usage = [&]() {
            if (est_request_tokens < 0)
                est_request_tokens = estimate_request_tokens(
                    req.system, req.system_dynamic, req.messages, req.tools);
            return estimate_inflight_usage(reported_usage, streamed_chars,
                                           est_request_tokens,
                                           prev_total_input);
        };
        auto reset_attempt = [&]() {
            reported_usage = TokenUsage{};
            streamed_chars = 0;
            est_request_tokens = -1;
        };
        // Throttled (2/s): each publish re-prices the estimate and posts a
        // GUI message.
        auto publish_progress = [&]() {
            auto now = std::chrono::steady_clock::now();
            if (now < progress_due) return;
            progress_due = now + std::chrono::milliseconds(500);
            nlohmann::json ev;
            ev["session_id"] = session_id;
            ev["provisional_cost_usd"] = compute_step_cost(
                inflight_usage(), provider_id, provider->kind(), model_id,
                model_overrides()->pricing);
            bus_.publish(events::EventType::CostProgress, ev);
        };

        StreamCallbacks cbs;
        // Each delta lands in in_flight_ (under its lock) before it is
        // published (outside it), tagged with the byte offset it starts at.
        auto record_in_flight = [&](bool reasoning, const std::string& delta) {
            std::lock_guard<std::mutex> lock(in_flight_mu_);
            InFlightStream& f = in_flight_[session_id];
            std::string& buf = reasoning ? f.reasoning : f.text;
            size_t offset = buf.size();
            buf += delta;
            return offset;
        };
        cbs.on_text_delta = [&](const std::string& /*tid*/, const std::string& delta) {
            full_text += delta;
            size_t offset = record_in_flight(false, delta);
            nlohmann::json ev;
            ev["session_id"] = session_id;
            ev["assistant_message_id"] = assistant_msg_id;
            ev["text_id"] = text_id;
            ev["delta"] = delta;
            ev["offset"] = offset;
            bus_.publish(events::EventType::TextDelta, ev);
            streamed_chars += delta.size();
            publish_progress();
        };
        cbs.on_reasoning_delta = [&](const std::string& delta) {
            if (full_reasoning.empty()) {
                nlohmann::json ev;
                ev["session_id"] = session_id;
                ev["assistant_message_id"] = assistant_msg_id;
                bus_.publish(events::EventType::ReasoningStarted, ev);
            }
            full_reasoning += delta;
            size_t offset = record_in_flight(true, delta);
            nlohmann::json ev;
            ev["session_id"] = session_id;
            ev["assistant_message_id"] = assistant_msg_id;
            ev["delta"] = delta;
            ev["offset"] = offset;
            bus_.publish(events::EventType::ReasoningDelta, ev);
            streamed_chars += delta.size();
            publish_progress();
        };
        cbs.on_thinking_block = [&](const std::string& thinking,
                                    const std::string& signature) {
            thinking_blocks.push_back({
                {"thinking", thinking},
                {"signature", signature}
            });
        };
        cbs.on_reasoning_item = [&](const nlohmann::json& item) {
            reasoning_items.push_back({{"model", model_id}, {"item", item}});
        };
        cbs.on_tool_input_delta = [&](const std::string& call_id,
                                       const std::string& name,
                                       const std::string& delta) {
            // Tool calls are collected fully via on_finish; only the
            // streamed size matters here (cost estimate).
            (void)call_id; (void)name;
            streamed_chars += delta.size();
            publish_progress();
        };
        cbs.on_usage = [&](const TokenUsage& so_far) {
            reported_usage = so_far;
            publish_progress();
        };
        cbs.on_finish = [&](FinishReason reason, TokenUsage tok,
                             std::vector<ToolCall> calls) {
            finish_reason = reason;
            usage = tok;
            usage_final = true;
            tool_calls = std::move(calls);
        };
        cbs.on_error = [&](const std::string& error) {
            step_failed = true;
            step_error = error;
        };

        provider->stream(req, cbs, run_token);

        // Transient errors (provider overload, gateway timeout, dropped
        // connection, rate limits) are retried with exponential backoff, but
        // only while nothing has streamed — if the UI has already received
        // text deltas, retrying would emit them again. Three attempts total
        // (0.5s/2s/8s); a server-sent Retry-After extends the wait.
        for (int attempt = 0; attempt < 3
                              && step_failed
                              && full_text.empty() && full_reasoning.empty()
                              && tool_calls.empty()
                              && !(interrupt_flag && interrupt_flag->load())
                              && classify_provider_error(step_error)
                                     == ProviderErrorKind::Transient;
             ++attempt) {
            double wait_s = retry_backoff_ms(attempt) / 1000.0;
            double ra = parse_retry_after_seconds(step_error);
            if (ra > wait_s) wait_s = ra;
            if (wait_s > 10.0) wait_s = 10.0;
            fprintf(stderr, "[engine] transient provider error: %s — retry %d/3 "
                            "in %.1fs\n", step_error.c_str(), attempt + 1, wait_s);
            std::this_thread::sleep_for(
                std::chrono::duration<double>(wait_s));
            if (interrupt_flag && interrupt_flag->load()) break;
            step_failed = false;
            step_error.clear();
            // Surface the retry in the UI so the user sees fresh activity.
            {
                nlohmann::json ev;
                ev["session_id"] = session_id;
                ev["assistant_message_id"] = assistant_msg_id;
                ev["model_id"] = model_id;
                bus_.publish(events::EventType::StepStarted, ev);
            }
            reset_attempt();
            provider->stream(req, cbs, run_token);
        }

        // Context-overflow recovery: if the provider rejected the request as
        // too large AND nothing streamed (no side effects), compact once
        // through the same checkpoint path and retry once. No loop — a second
        // overflow falls through to StepFailed. classify_provider_error uses
        // provider-specific markers, so unrelated "exceeds ..." errors (e.g.
        // quota) never trigger compaction.
        if (step_failed
                && classify_provider_error(step_error) == ProviderErrorKind::Overflow
                && full_text.empty() && full_reasoning.empty()
                && tool_calls.empty()
                && !(interrupt_flag && interrupt_flag->load())) {
            fprintf(stderr, "[engine] context overflow: %s — compacting and "
                    "retrying once\n", step_error.c_str());
            if (compact_history(conf, session_id, *provider, model_id, provider_id,
                                interrupt_flag, prev_total_input, 0, run_token)) {
                messages = load_context_messages(session_id);
                req = build_request();
                step_failed = false;
                step_error.clear();
                {
                    nlohmann::json ev;
                    ev["session_id"] = session_id;
                    ev["assistant_message_id"] = assistant_msg_id;
                    ev["model_id"] = model_id;
                    bus_.publish(events::EventType::StepStarted, ev);
                }
                reset_attempt();
                provider->stream(req, cbs, run_token);
            }
        }

        if (step_failed) {
            // A stream that failed after producing output was still billed
            // (input plus what streamed); errors before any output are not
            // counted — the request was rejected or never processed.
            if (streamed_chars > 0) {
                TokenUsage partial = inflight_usage();
                record_usage(session_id,
                             compute_step_cost(partial, provider_id,
                                               provider->kind(), model_id,
                                               model_overrides()->pricing),
                             partial, /*sets_context=*/false);
            }
            // The transcript shows only the classified report; the raw
            // provider text (which may echo request data) stays in the log.
            fprintf(stderr, "[engine] step failed: %s\n", step_error.c_str());
            fflush(stderr);
            publish_failure(session_id, step_error, ErrorCategory::Provider);
            break;
        }

        if (!full_reasoning.empty()) {
            nlohmann::json ev;
            ev["session_id"] = session_id;
            ev["assistant_message_id"] = assistant_msg_id;
            ev["full_text"] = full_reasoning;
            bus_.publish(events::EventType::ReasoningEnded, ev);
        }
        // Split off tool calls whose streamed input failed to parse. We don't
        // execute them, and crucially we don't persist them — otherwise the
        // next iteration would send the model its own phantom empty tool_use
        // block, which is what causes the "stumble on empty toolcall" loop.
        bool had_parse_failure = false;
        std::vector<std::string> failed_names;
        for (auto it = tool_calls.begin(); it != tool_calls.end(); ) {
            if (it->parse_failed) {
                had_parse_failure = true;
                failed_names.push_back(it->name);
                fprintf(stderr,
                    "[engine] dropping malformed tool_call %s (%s); raw=%zu bytes: %.200s\n",
                    it->id.c_str(), it->name.c_str(),
                    it->raw_input.size(), it->raw_input.c_str());

                nlohmann::json ev;
                ev["session_id"] = session_id;
                ev["call_id"]    = it->id;
                ev["tool_name"]  = it->name;
                ev["input"]      = it->input;
                ev["error"]      = "Tool input could not be parsed (likely lost during "
                                   "streaming). Not executed — retry the tool call.";
                bus_.publish(events::EventType::ToolFailed, ev);
                it = tool_calls.erase(it);
            } else {
                ++it;
            }
        }

        // If any tool calls were dropped, embed a synthetic note into the
        // assistant turn so the model sees on its next iteration that the calls
        // failed and need to be retried. Encoded as assistant text (not a
        // separate user message) to keep role alternation clean and avoid
        // forging a fake user turn in the chat history.
        if (had_parse_failure) {
            std::string names_str;
            for (size_t k = 0; k < failed_names.size(); ++k) {
                if (k) names_str += ", ";
                names_str += failed_names[k];
            }
            std::string note = "\n\n[SYSTEM NOTE: tool call input JSON failed to "
                               "parse during streaming (calls: " + names_str +
                               "). Those calls were dropped. Retry them on the "
                               "next turn.]";
            if (full_text.empty()) full_text = note;
            else full_text += note;
        }

        // Persist the complete batch even when interrupted; every recorded call
        // receives either its real result or an explicit skipped result below.
        uint64_t assistant_row_gen = 0;
        if (!full_text.empty() || !tool_calls.empty()) {
            nlohmann::json data;
            data["role"] = "assistant";
            data["text"] = full_text;
            if (!full_reasoning.empty())
                data["reasoning"] = full_reasoning;
            // Signed thinking blocks ride on the row for verbatim replay in
            // later tool-loop turns; `reasoning` above stays as the
            // transcript-facing text.
            if (!thinking_blocks.empty())
                data["thinking_blocks"] = thinking_blocks;
            if (!reasoning_items.empty())
                data["reasoning_items"] = reasoning_items;
            // The status update this step's request carried; replayed ahead
            // of this turn on every later request (append-only history).
            if (status_update.is_object())
                data["status"] = status_update;
            if (!tool_calls.empty()) {
                auto calls_arr = nlohmann::json::array();
                for (auto& tc : tool_calls)
                    calls_arr.push_back({{"id",tc.id},{"name",tc.name},{"input",tc.input}});
                data["tool_calls"] = calls_arr;
            }
            // Persist and retire the in-flight copy as one step against
            // load_with_in_flight: a concurrent transcript load sees the
            // streamed text either as this row or as the snapshot.
            assistant_row_gen = append_transcript_row(
                session_id, "assistant_text", data.dump(), /*end_stream=*/true);
        } else {
            std::lock_guard<std::mutex> lock(in_flight_mu_);
            in_flight_.erase(session_id);
        }

        // Compute per-turn cost from token usage and resolved pricing
        // (kind-aware fallback chain + long-context tiers). Unknown models
        // and local servers fall back to 0.0 — silent, no warning.
        // No on_finish means the stream was interrupted. If it got far
        // enough to be billed (the provider reported input, or output
        // streamed), price the partial usage instead of recording nothing.
        bool have_usage = usage_final;
        if (!usage_final
                && (streamed_chars > 0 || reported_usage.total_input() > 0)) {
            usage = inflight_usage();
            have_usage = true;
        }
        // Only a real report moves the context meter / compaction input.
        const bool exact_context = usage_final
                                || reported_usage.total_input() > 0;
        double step_cost = compute_step_cost(usage, provider_id,
                                             provider->kind(), model_id,
                                             model_overrides()->pricing);

        if (have_usage)
            record_usage(session_id, step_cost, usage, exact_context);

        // Track the prompt size this step reported, for next iteration's
        // compaction decision. Cache reads/writes still occupy the window, so
        // the sum is the true prompt size.
        if (exact_context)
            prev_total_input = usage.total_input();

        // Publish step ended
        {
            nlohmann::json ev;
            ev["session_id"] = session_id;
            // Absent when no provider report arrived (interrupted early):
            // frontends keep their current meter instead of showing 0.
            if (exact_context)
                ev["context_tokens"] = usage.total_input();
            ev["assistant_message_id"] = assistant_msg_id;
            ev["finish_reason"] =
                (finish_reason == FinishReason::ToolUse)    ? "tool_use"
                : (finish_reason == FinishReason::MaxTokens) ? "max_tokens"
                                                             : "end_turn";
            ev["usage"] = {
                {"input",       usage.input},
                {"output",      usage.output},
                {"reasoning",   usage.reasoning},
                {"cache_read",  usage.cache_read},
                {"cache_write", usage.cache_write},
                {"cost_usd",    step_cost}
            };
            bus_.publish(events::EventType::StepEnded, ev);
        }

        // The stream finished normally with nothing to show: no text, no tool
        // call (reasoning alone doesn't answer the user). Say so instead of
        // going idle in silence. A max_tokens stop has its own notice.
        if (usage_final && full_text.empty() && tool_calls.empty()
                && finish_reason != FinishReason::MaxTokens && !answered
                && !(interrupt_flag && interrupt_flag->load())) {
            fprintf(stderr, "[engine] empty reply (reasoning: %zu bytes)\n",
                    full_reasoning.size());
            publish_failure(session_id, "The model returned an empty reply",
                            ErrorCategory::Provider);
        }

        // Break unless the model wanted to call tools and we have at least one
        // valid call to run. If every call was dropped due to a parse failure,
        // continue the loop so the model gets another turn to retry.
        if (finish_reason != FinishReason::ToolUse) break;
        if (tool_calls.empty() && !had_parse_failure) break;

        // Text beside any other tool is usually narration ("let me check"),
        // and an empty step after that is still an unanswered prompt.
        answered = !full_text.empty() && !tool_calls.empty()
            && std::all_of(tool_calls.begin(), tool_calls.end(), [](const ToolCall& c) {
                   return c.name == "todo_write" || c.name == "discard_plan";
               });

        // Execute tool calls
        bool any_denied = false;
        bool any_proposed = false;
        std::string stopped_reason;
        for (auto& call : tool_calls) {
            if (stopped_reason.empty() && interrupt_flag && interrupt_flag->load())
                stopped_reason = "interrupted";
            {
                nlohmann::json ev;
                ev["session_id"] = session_id;
                ev["call_id"] = call.id;
                ev["tool_name"] = call.name;
                ev["input"] = call.input;
                // The call is shown from the assistant row on reload.
                ev["row_gen"] = assistant_row_gen;
                bus_.publish(events::EventType::ToolCalled, ev);
            }

            ToolContext ctx;
            ctx.session_id = session_id;
            ctx.call_id = call.id;
            ctx.tool_name = call.name;
            ctx.working_dir = session.directory;
            if (call.name == "discard_plan")
                ctx.approved_plan_path = discard_path(session_id, session.directory);
            ctx.config = &conf;
            ctx.mode = mode;
            ctx.interrupt = interrupt_flag;

            ToolResult result;
            if (stopped_reason.empty() && interrupt_flag && interrupt_flag->load())
                stopped_reason = "interrupted";
            if (!stopped_reason.empty())
                result = {false, "", "not run: " + stopped_reason};
            else if (call.name == "request_review" && review_declined)
                result = {false, "", "not run: a review was already declined this turn. "
                                     "The change is NOT reviewed."};
            else
                result = tools_.execute(call.name, call.input, ctx, permissions_);

            // A review is optional advice the model asks for on its own, so
            // declining it must not cost the user the rest of the turn.
            if (call.name == "request_review" && result.denied
                    && !(interrupt_flag && interrupt_flag->load())) {
                result.denied = false;
                result.error += ". The change is NOT reviewed. Do not ask again this "
                                "turn; finish the work and say it was not reviewed.";
                review_declined = true;
            }
            if (call.name == "discard_plan" && result.success)
                release_plan(session_id, *ctx.approved_plan_path);

            // After a successful write or edit, run the configured build command
            // so compile errors reach the model in the same tool result. Both
            // the command and the directory come from this turn's frozen
            // config/session, so they always describe the same project.
            if (result.success && !conf.build_command.empty()
                    && (call.name == "write" || call.name == "edit")) {
                nlohmann::json started;
                started["session_id"] = session_id;
                started["call_id"] = call.id;
                bus_.publish(events::EventType::BuildHookStarted, started);
                constexpr int kBuildHookTimeoutSec = 300;
                auto [bec, build_out] = detail::run_build_hook(conf.build_command,
                    session.directory, kBuildHookTimeoutSec, interrupt_flag);
                nlohmann::json bev;
                bev["session_id"] = session_id;
                bev["call_id"] = call.id;
                bev["success"] = (bec == 0);
                bev["exit_code"] = bec;
                bus_.publish(events::EventType::BuildHookResult, bev);

                if (bec != 0) {
                    result.success = false;
                    result.error = bec == 124
                        ? "[build_hook] Build timed out after " + std::to_string(kBuildHookTimeoutSec) + "s"
                        : "[build_hook] Build failed (exit " + std::to_string(bec) + "):";
                    if (!build_out.empty())
                        result.output += "\n\n" + util::sanitize_utf8(build_out);
                    limit_text_tool_result(result, tool_output_limits(&conf), session_id,
                                           "build_" + call.id);
                }
            }

            // Persist tool result. Tools may return a JSON object with a
            // reserved "attachments" array (screenshot): the array is moved
            // onto the row alongside the output text so it persists like user
            // attachments, and the stored output becomes the summary text.
            nlohmann::json data;
            data["call_id"] = call.id;
            data["success"] = result.success;
            // Every new row is final, even if it fit the limits at write time.
            data["output_limited"] = true;
            if (result.success) {
                nlohmann::json out_json = nlohmann::json::parse(result.output,
                                                                nullptr, false);
                if (out_json.is_object() && out_json.contains("attachments")
                        && out_json["attachments"].is_array()
                        && !out_json["attachments"].empty()) {
                    data["output"] = out_json.value("summary", "");
                    data["attachments"] = out_json["attachments"];
                } else {
                    data["output"] = result.output;
                }
            } else {
                // A failed tool may still have produced output (bash stdout,
                // timeout captures) — that diagnostics text is what lets the
                // model recover. Persist it alongside the failure status.
                data["output"] = result.error.empty() ? result.output
                    : result.output.empty() ? result.error
                    : result.error + "\n" + result.output;
            }
            uint64_t result_row_gen =
                append_transcript_row(session_id, "tool_result", data.dump());

            {
                nlohmann::json ev;
                ev["session_id"] = session_id;
                ev["call_id"] = call.id;
                ev["output"] = data["output"];
                ev["success"] = result.success;
                ev["row_gen"] = result_row_gen;
                if (!result.success) ev["error"] = data["output"];
                bus_.publish(result.success ? events::EventType::ToolSuccess
                                            : events::EventType::ToolFailed, ev);
            }

            // A successful plan proposal stops execution, but the remaining
            // calls still need skipped results before the turn ends.
            if (call.name == "propose_plan" && result.success) {
                std::string plan_path;
                try {
                    auto out_j = nlohmann::json::parse(result.output, nullptr, false);
                    if (out_j.is_object())
                        plan_path = out_j.value("path", "");
                } catch (...) {}

                nlohmann::json ev;
                ev["session_id"] = session_id;
                ev["call_id"]    = call.id;
                ev["directory"]  = session.directory;
                ev["path"]       = plan_path;
                ev["plan"]       = call.input.value("plan", "");
                {
                    std::lock_guard<std::mutex> lock(mu_);
                    if (!shutting_down_ && !retiring_sessions_.count(session_id)
                        && !(interrupt_flag && interrupt_flag->load()) && !plan_path.empty()) {
                        pending_plans_[session_id] = {call.id, plan_path, session.directory,
                                                       call.input.value("plan", "")};
                    }
                }
                bus_.publish(events::EventType::PlanProposed, ev);
                any_proposed = true;
                stopped_reason = "plan proposed";
                continue;
            }

            // ask_user: the tool returned a placeholder. Publish
            // AskUserRequested so the UI shows a dialog, then block until the
            // user replies via reply_to_ask(). Once replied, overwrite the
            // placeholder tool_result with the real answer and re-publish
            // ToolSuccess so the UI's tool bubble shows the picked answer.
            if (call.name == "ask_user" && result.success) {
                std::string question = call.input.value("question", "");
                std::vector<std::string> options;
                if (call.input.contains("options") && call.input["options"].is_array()) {
                    for (auto& opt : call.input["options"]) {
                        if (opt.is_string()) options.push_back(opt.get<std::string>());
                    }
                }

                {
                    std::lock_guard<std::mutex> lock(ask_mu_);
                    PendingAsk pa;
                    pa.session_id = session_id;
                    pa.call_id    = call.id;
                    pa.question   = question;
                    pa.options    = options;
                    pa.request_id = result_row_gen;
                    pa.replied = interrupt_flag && interrupt_flag->load();
                    if (pa.replied) pa.answer = "(interrupted)";
                    pending_ask_[ask_key(session_id, call.id)] = pa;
                }

                nlohmann::json ev;
                ev["request_id"] = result_row_gen;
                ev["session_id"] = session_id;
                ev["call_id"]    = call.id;
                ev["question"]   = question;
                ev["options"]    = options;
                bus_.publish(events::EventType::AskUserRequested, ev);

                std::string answer;
                {
                    std::unique_lock<std::mutex> lock(ask_mu_);
                    const std::string key = ask_key(session_id, call.id);
                    asking_cv_.wait(lock, [this, &key]() {
                        auto it = pending_ask_.find(key);
                        return it != pending_ask_.end() && it->second.replied;
                    });
                    answer = pending_ask_[key].answer;
                    pending_ask_.erase(key);
                }

                // Overwrite the placeholder tool_result row with the real answer.
                nlohmann::json reply_out = {{"answer", answer}};
                uint64_t answer_row_gen = 0;
                {
                    // A rewrite moves the generation too: a load from before
                    // it showed the placeholder and still needs this event.
                    std::lock_guard<std::mutex> lock(in_flight_mu_);
                    store_.update_tool_result_by_call_id(session_id, call.id,
                                                         reply_out.dump(2));
                    answer_row_gen = ++row_gen_[session_id];
                }

                // Re-publish ToolSuccess so the UI swaps the placeholder bubble
                // for the user's picked answer.
                {
                    nlohmann::json rev;
                    rev["session_id"] = session_id;
                    rev["call_id"]    = call.id;
                    rev["output"]     = reply_out.dump(2);
                    rev["success"]    = true;
                    rev["row_gen"]    = answer_row_gen;
                    // An update of the placeholder result, not a new one.
                    rev["replaces_result"] = true;
                    bus_.publish(events::EventType::ToolSuccess, rev);
                }
                continue;
            }

            // todo_write: persist the parsed list to the session_todo
            // table and publish a TodoUpdated event so the UI can refresh.
            // Unlike propose_plan, this does NOT end the turn — the model
            // typically calls todo_write then continues with the first
            // in_progress item.
            if (call.name == "todo_write" && result.success) {
                std::vector<Todo> todos;
                try {
                    auto out_j = nlohmann::json::parse(result.output, nullptr, false);
                    if (out_j.is_object() && out_j.contains("todos")
                        && out_j["todos"].is_array()) {
                        for (auto& t : out_j["todos"]) {
                            Todo td;
                            td.content     = t.value("content", "");
                            td.active_form = t.value("activeForm", "");
                            td.status      = t.value("status", "pending");
                            todos.push_back(std::move(td));
                        }
                    }
                } catch (...) {}

                store_.replace_todos(session_id, todos);

                nlohmann::json ev;
                ev["session_id"] = session_id;
                nlohmann::json arr = nlohmann::json::array();
                for (auto& t : todos) {
                    arr.push_back({
                        {"content",    t.content},
                        {"activeForm", t.active_form},
                        {"status",     t.status}
                    });
                }
                ev["todos"] = arr;
                bus_.publish(events::EventType::TodoUpdated, ev);

                // Renewable step budget: a todo completion above the turn's
                // high-water mark refills the window to max_steps. Only NEW
                // completions count — re-completing the same items (or
                // flip-flopping a status) must never renew. ceiling_left is
                // deliberately untouched: renewal cannot lift the hard cap.
                int completed_now = 0;
                for (const auto& t : todos)
                    if (t.status == "completed") ++completed_now;
                if (completed_now > completed_high_water) {
                    completed_high_water = completed_now;
                    if (steps_left < max_steps) {
                        steps_left = max_steps;
                        fprintf(stderr, "[engine] session=%s todo progress "
                                        "(%d completed) — step budget renewed "
                                        "to %d\n",
                                session_id.c_str(), completed_now, max_steps);
                        fflush(stderr);
                    }
                }

                // Auto-retire the active plan when every todo is completed.
                if (!plan_retired && !todos.empty() &&
                    std::all_of(todos.begin(), todos.end(),
                                [](const Todo& t){ return t.status == "completed"; })) {
                    auto path = retirement_path(session_id, session.directory);
                    if (!path.empty()) {
                        auto plan = load_latest_plan(session.directory, path);
                        if (!plan.path.empty()
                            && util::atomic_write_file(plan.path,
                                "<!-- haicode-status: implemented -->\n"
                                + plan.content).empty()) {
                            plan_retired = true;
                            release_plan(session_id, plan.path);
                        }
                    }
                }
            }

            if (result.denied) {
                any_denied = true;
                stopped_reason = interrupt_flag && interrupt_flag->load()
                    ? "interrupted" : "permission denied";
            }
        }

        if (any_proposed) break;

        if (any_denied) {
            publish_failure(session_id, "Stopped: permission denied by user.");
            break;
        }

        // Budget bookkeeping at the end of each iteration. Every non-depletion
        // exit breaks mid-body before reaching here, so reaching the loop
        // condition with steps_left == 0 (or ceiling_left == 0) is unambiguous.
        --steps_left;
        --ceiling_left;
        ++iter;
    }

    // Loop exited by depleting a budget (no break fired — every other exit
    // breaks mid-body above). The last iteration would have left the UI in
    // "tool_use ended, waiting for next step" state with no follow-up ever
    // coming — surface a clear message so the user isn't left staring at
    // silence.
    if (ceiling_left <= 0) {
        publish_failure(session_id, "Hard step ceiling reached ("
                         + std::to_string(kStepCeilingMultiplier * max_steps)
                         + " steps this turn). Send another message to continue.");
    } else if (steps_left <= 0) {
        publish_failure(session_id, "Turn step budget exhausted ("
                         + std::to_string(max_steps)
                         + " steps without completing a todo)."
                           " Send another message to continue.");
    }

    // Periodic LLM title refinement. Fires on turn 1 (generates a fresh title)
    // and again every 5 turns (6, 11, 16, …) so the model can reconsider the
    // title as the conversation's focus shifts. The 1/6/11/… cadence comes
    // from `user_count % 5 == 1`. Runs on its own tracked maintenance worker
    // so a slow request never keeps the session's foreground state busy and
    // never delays a queued prompt. Skipped when the run was interrupted.
    if (conf.autoname_sessions && conf.autoname_llm_refine
            && !(interrupt_flag && interrupt_flag->load())) {
        int user_count = 0;
        for (const auto& m : store_.load_messages(session_id)) {
            if (m.type == "user_prompted") ++user_count;
        }
        if (user_count >= 1 && user_count % 5 == 1) {
            spawn_title_refinement(session_id, provider, model_id);
        }
    }

}

bool SessionEngine::ask_pending(const std::string& sid, const std::string& call,
                                uint64_t request) {
    std::lock_guard<std::mutex> lock(ask_mu_);
    auto it = pending_ask_.find(ask_key(sid, call));
    return it != pending_ask_.end() && !it->second.replied && it->second.request_id == request;
}

void SessionEngine::reply_to_ask(const std::string& session_id,
                                  const std::string& call_id,
                                  const std::string& answer) {
    answer_question(session_id, call_id, 0, answer);
}

bool SessionEngine::answer_question(const std::string& sid, const std::string& call,
                                    uint64_t request, const std::string& answer) {
    std::lock_guard<std::mutex> lock(ask_mu_);
    auto it = pending_ask_.find(ask_key(sid, call));
    if (it == pending_ask_.end() || it->second.replied
        || (request && request != it->second.request_id)) return false;
    it->second.answer = answer;
    it->second.replied = true;
    asking_cv_.notify_all();
    return true;
}

bool should_compact_with_hysteresis(int prev_total_input,
                                    int threshold_tokens,
                                    int step,
                                    int last_compaction_step) {
    if (threshold_tokens <= 0) return false;
    if (prev_total_input < threshold_tokens) return false;
    // First time we've ever crossed threshold this turn — fire.
    if (last_compaction_step < 0) return true;
    // Already compacted recently. Enforce a 2-step minimum gap so a tail that
    // remains above threshold doesn't trigger compaction on every single step.
    if (step - last_compaction_step < 2) return false;
    return true;
}

std::vector<SessionMessage> SessionEngine::load_context_messages(
    const std::string& session_id)
{
    auto msgs = store_.load_messages(session_id);
    auto cp = store_.latest_complete_checkpoint(session_id);
    if (!cp) return msgs;
    return apply_checkpoint(msgs, *cp);
}

bool SessionEngine::compact_history(const AppConfig& conf,
                                     const std::string& session_id,
                                     Provider& provider,
                                     const std::string& model_id,
                                     const std::string& provider_id,
                                     std::atomic<bool>* interrupt_flag,
                                     int prev_input_tokens,
                                     int threshold_tokens,
                                     const std::string& stream_token,
                                     const LLMRequest* cached_request)
{
    // Single-flight: the auto path (agentic loop thread) and compact_now
    // (background worker) both check/set this under mu_.
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (compaction_in_progress_.count(session_id)) return false;
        compaction_in_progress_.insert(session_id);
    }
    auto clear_guard = [this, &session_id]() {
        std::lock_guard<std::mutex> lock(mu_);
        compaction_in_progress_.erase(session_id);
    };

    auto prev_cp_opt = store_.latest_complete_checkpoint(session_id);
    int prev_through_seq = prev_cp_opt ? prev_cp_opt->through_seq : 0;

    auto messages = store_.load_messages(session_id);
    // Inline summaries cover the whole conversation, retained tail included,
    // so that tail is kept shorter: it is context the summary duplicates.
    const int recent_budget = cached_request
        ? conf.compaction_recent_context / 2
        : conf.compaction_recent_context;
    int through_seq = split_history(messages, recent_budget, prev_through_seq,
                                    provider.replays_reasoning_text(model_id));
    if (through_seq < 0) { clear_guard(); return false; }

    std::vector<SessionMessage> older, recent;
    for (auto& m : messages) {
        if (m.seq <= 0) continue;                      // legacy summary rows
        if (m.seq <= prev_through_seq) continue;       // already summarized
        (m.seq <= through_seq ? older : recent).push_back(m);
    }
    if (older.empty()) { clear_guard(); return false; }

    {
        nlohmann::json ev;
        ev["session_id"]        = session_id;
        ev["prev_input_tokens"] = prev_input_tokens;
        ev["threshold"]         = threshold_tokens;
        ev["messages_before"]   = older.size();
        ev["through_seq"]       = through_seq;
        bus_.publish(events::EventType::CompactionStarted, ev);
    }

    std::string checkpoint_id;  // set once the pending row exists

    auto fail = [&](const char* why, const std::string& err) {
        fprintf(stderr, "[engine] compaction failed: %s (%s)\n", why, err.c_str());
        if (!checkpoint_id.empty()) store_.fail_checkpoint(checkpoint_id);
        nlohmann::json ev;
        ev["session_id"]      = session_id;
        ev["status"]          = "failed";
        ev["messages_before"] = older.size();
        ev["messages_after"]  = older.size();
        ev["through_seq"]     = through_seq;
        bus_.publish(events::EventType::CompactionEnded, ev);
        clear_guard();
        return false;
    };

    const size_t max_tool_out = 10 * 1024;
    std::string serialized_older = serialize_history(older, max_tool_out);
    std::string recent_context   = serialize_history(recent, max_tool_out);
    std::string previous_summary = prev_cp_opt ? prev_cp_opt->summary : "";
    std::string aged_context     = prev_cp_opt ? prev_cp_opt->recent_context : "";

    // Pending row first — the visible crash marker. Messages arriving during
    // summarization get higher seqs and stay after the boundary.
    checkpoint_id = store_.insert_checkpoint(
        session_id, through_seq, recent_context,
        prev_cp_opt ? prev_cp_opt->id : "");

    const int summary_cap = conf.compaction_summary_max_tokens;

    // Progress: map the summarizer's streamed output onto a percent of the
    // output cap, rescaled into [lo, hi] so a chunked two-pass merge can give
    // each pass its slice of the range. Published only when the percent
    // changes, so a fast stream doesn't flood the bus.
    int progress_lo = 0, progress_hi = 99;
    int last_progress = -1;
    auto emit_progress = [&](const std::string& acc) {
        int tokens = estimate_text_tokens(acc);
        int pct = summary_cap > 0 ? (tokens * 100) / summary_cap : 100;
        if (pct > 100) pct = 100;
        int scaled = progress_lo
                   + (pct * (progress_hi - progress_lo) + 50) / 100;
        if (scaled == last_progress) return;
        last_progress = scaled;
        nlohmann::json ev;
        ev["session_id"] = session_id;
        ev["percent"]    = scaled;
        bus_.publish(events::EventType::CompactionProgress, ev);
    };

    // One summarizer call; `out` collects the streamed text. Tool calls and
    // reasoning are ignored — only the text is the summary.
    auto stream_summary = [&](const LLMRequest& r, std::string& out,
                              std::string& err) -> bool {
        out.clear();
        bool failed = false;
        StreamCallbacks cbs;
        cbs.on_text_delta = [&](const std::string&, const std::string& d) {
            out += d;
            emit_progress(out);
        };
        // Providers invoke on_finish unconditionally; leaving it unset makes
        // an empty std::function call (std::bad_function_call → abort). The
        // summarizer's tokens are also billed to the session like any other
        // step (Task 26: maintenance usage accounting).
        cbs.on_finish = [&](FinishReason, TokenUsage tok, std::vector<ToolCall>) {
            double cost = compute_step_cost(tok, provider_id, provider.kind(),
                                            model_id, model_overrides()->pricing);
            record_usage(session_id, cost, tok, /*sets_context=*/false);
        };
        cbs.on_error = [&](const std::string& e) { failed = true; err = e; };
        provider.stream(r, cbs, stream_token);
        return !failed;
    };

    // Standalone summarizer: a fresh request carrying the serialized history.
    auto run_summary = [&](const std::string& prompt, std::string& out,
                           std::string& err) -> bool {
        LLMRequest r;
        r.model_id   = model_id;
        r.system     = "You are a precise conversation summarizer.";
        r.max_tokens = summary_cap;
        nlohmann::json m;
        m["role"] = "user";
        m["content"] = prompt;
        r.messages = {m};
        return stream_summary(r, out, err);
    };

    // Inline summarizer: the conversation's own request (system prompt,
    // tools, messages, inference settings untouched, so the provider's prompt
    // cache still matches) with the summary instruction appended to the
    // tail. One corrective retry appends the invalid draft as an assistant
    // turn plus a correction — still a cached-prefix extension.
    auto summarize_inline = [&](std::string& out, std::string& err) -> bool {
        LLMRequest r = *cached_request;
        ContextBuilder::append_status_block(r.messages,
                                            build_inline_summary_instruction());
        if (!stream_summary(r, out, err)) return false;
        if (validate_summary(out, summary_cap)) return true;
        if (interrupt_flag && interrupt_flag->load()) return false;
        fprintf(stderr, "[engine] inline summary failed validation; retrying once\n");
        last_progress = -1;
        // Anthropic rejects empty text content; a tool-call-only reply
        // leaves `out` empty.
        r.messages.push_back({{"role", "assistant"},
                              {"content", out.empty() ? std::string("(no summary)")
                                                      : out}});
        ContextBuilder::append_status_block(r.messages,
                                            build_inline_summary_correction());
        if (!stream_summary(r, out, err)) return false;
        return validate_summary(out, summary_cap);
    };

    // Generate + validate, with one corrective retry re-sending the template
    // plus the invalid draft.
    auto summarize_validated = [&](const std::string& prompt, std::string& out,
                                   std::string& err) -> bool {
        if (!run_summary(prompt, out, err)) return false;
        if (validate_summary(out, summary_cap)) return true;
        fprintf(stderr, "[engine] summary failed validation; retrying once\n");
        last_progress = -1;  // the retry restarts the stream; re-emit from low
        std::string retry = prompt +
            "\n\n--- YOUR PREVIOUS ATTEMPT (invalid — fix its structure, keep "
            "its content) ---\n" + out;
        if (!run_summary(retry, out, err)) return false;
        return validate_summary(out, summary_cap);
    };

    int window = haicode::get_context_window(provider_id, model_id,
                                             model_overrides()->contexts, &provider);
    if (window <= 0) {
        // Manual compaction (and overflow recovery) must work even when the
        // window is unknown: estimate it from the current context size + 20%.
        // The auto-trigger is NOT affected — it stays gated on a known window.
        size_t chars = 0;
        for (const auto& m : messages) chars += m.data_json.size();
        int base = static_cast<int>(chars / 4) + 8192;  // + system/tools overhead
        window = base + base / 5;
    }
    int room = window - std::max(summary_cap, conf.compaction_buffer);

    auto fit_serialized = [&](const std::string& prev,
                              const std::string& serialized) {
        if (room <= 0) return serialized;
        size_t overhead = 1600 + prev.size();
        size_t allowed  = static_cast<size_t>(room) * 4;
        if (overhead >= allowed) allowed = overhead + 1;
        if (serialized.size() + overhead <= allowed) return serialized;
        std::string t = serialized.substr(0, allowed - overhead);
        t += "\n[truncated: " + std::to_string(serialized.size() - t.size())
           + " more bytes — older content omitted]";
        return t;
    };

    std::string summary, err;
    bool generated = false;
    if (cached_request) {
        generated = summarize_inline(summary, err);
        if (interrupt_flag && interrupt_flag->load())
            return fail("interrupted", "");
        if (!generated) {
            fprintf(stderr, "[engine] inline summary unusable (%s); falling back "
                            "to the standalone summarizer\n",
                    err.empty() ? "invalid summary" : err.c_str());
            err.clear();
            last_progress = -1;
        }
    }
    if (!generated) {
        std::string prompt = build_summary_prompt(previous_summary, aged_context,
                                                  serialized_older);
        if (room <= 0 || estimate_text_tokens(prompt) < room) {
            generated = summarize_validated(prompt, summary, err);
        } else {
            // Bounded two-pass chunked merge, each pass clamped to fit.
            size_t mid = older.size() / 2;
            while (mid < older.size() - 1 && older[mid].type == "tool_result")
                ++mid;  // don't split an assistant from its tool results
            std::vector<SessionMessage> first(older.begin(), older.begin() + mid),
                                        second(older.begin() + mid, older.end());
            progress_lo = 0;  progress_hi = 49;  last_progress = -1;
            std::string pass1, p1 = build_summary_prompt(
                previous_summary, aged_context,
                fit_serialized(previous_summary + aged_context,
                               serialize_history(first, max_tool_out)));
            if (!summarize_validated(p1, pass1, err))
                return fail("chunked pass 1 failed", err);
            if (interrupt_flag && interrupt_flag->load())
                return fail("interrupted", "");
            progress_lo = 50; progress_hi = 99;  last_progress = -1;
            std::string p2 = build_summary_prompt(
                pass1, "",
                fit_serialized(pass1, serialize_history(second, max_tool_out)));
            generated = summarize_validated(p2, summary, err);
        }
    }

    if (interrupt_flag && interrupt_flag->load())
        return fail("interrupted", "");
    if (!generated)
        return fail("summarizer call failed", err);
    if (!validate_summary(summary, summary_cap))
        return fail("summary still invalid after retry", "");

    // Atomic commit: one UPDATE flips pending → complete.
    store_.complete_checkpoint(checkpoint_id, summary);

    // Refresh the context meter: no provider usage will arrive until the next
    // step, so estimate the post-compaction request (checkpoint block +
    // retained tail — exactly what load_context_messages now returns) with
    // the same chars/4 + overhead approximation the unknown-window path uses.
    // Persisted to tok_last_input so a relaunch shows it; the next StepEnded
    // replaces it with the exact reported usage.
    int post_context_tokens = 0;
    {
        size_t chars = 0;
        for (const auto& m : load_context_messages(session_id))
            chars += m.data_json.size();
        post_context_tokens = static_cast<int>(chars / 4) + 8192;
    }
    store_.update_last_input_tokens(session_id, post_context_tokens);

    {
        nlohmann::json ev;
        ev["session_id"]      = session_id;
        ev["status"]          = "complete";
        ev["checkpoint_id"]   = checkpoint_id;
        ev["through_seq"]     = through_seq;
        ev["messages_before"] = older.size() + recent.size();
        ev["messages_after"]  = recent.size() + 1;
        ev["summary"]         = summary;
        ev["context_tokens"]  = post_context_tokens;
        bus_.publish(events::EventType::CompactionEnded, ev);
    }

    clear_guard();
    return true;
}

void SessionEngine::record_usage(const std::string& session_id, double cost,
                                 const TokenUsage& usage, bool sets_context) {
    store_.update_cost(session_id, cost, usage, sets_context);
    auto s = store_.get(session_id);
    if (!s) return;  // deleted concurrently — nothing to show
    nlohmann::json ev;
    ev["session_id"]  = session_id;
    ev["cost_usd"]    = s->cost;
    ev["input"]       = s->tokens.input;
    ev["output"]      = s->tokens.output;
    ev["reasoning"]   = s->tokens.reasoning;
    ev["cache_read"]  = s->tokens.cache_read;
    ev["cache_write"] = s->tokens.cache_write;
    bus_.publish(events::EventType::CostUpdated, ev);
}

void SessionEngine::refine_title_llm(const std::string& session_id,
                                      Provider& provider,
                                      const std::string& model_id,
                                      const std::string& baseline_title,
                                      const std::atomic<bool>* cancel,
                                      const std::string& stream_token)
{
    // Load the full message history so we can summarize the conversation's
    // actual subject, not just the first prompt. We take the latest user
    // prompt and a sample of recent assistant text to keep the call cheap.
    auto messages = store_.load_messages(session_id);
    std::vector<std::string> user_texts;
    for (const auto& m : messages) {
        if (m.type != "user_prompted") continue;
        auto j = nlohmann::json::parse(m.data_json, nullptr, false);
        if (j.is_object()) user_texts.push_back(j.value("text", ""));
    }
    if (user_texts.empty()) return;

    // Baseline captured when the job spawned; the stored title is re-read at
    // the write site and must still equal it, so a stale job can never
    // overwrite a newer title.
    const std::string& current_title = baseline_title;

    // Build a compact digest of the user's prompts so the model has the real
    // subject matter. Clamp each to keep the request small.
    auto clamp = [](std::string s) -> std::string {
        if (s.size() > 400) s = s.substr(0, 400) + "…";
        return s;
    };
    std::string digest;
    for (size_t i = 0; i < user_texts.size(); ++i) {
        digest += std::to_string(i + 1) + ". " + clamp(user_texts[i]) + "\n";
    }

    nlohmann::json user_msg;
    user_msg["role"] = "user";
    if (current_title.empty()) {
        user_msg["content"] =
            "Write a concise session title (at most 6 words, no quotes, no "
            "trailing punctuation) summarizing what the user wants based on "
            "these prompts. Respond with only the title.\n\n"
            "Prompts:\n" + digest;
    } else {
        user_msg["content"] =
            "The current session title is: \"" + current_title + "\"\n\n"
            "Here are the user's prompts so far:\n" + digest +
            "\nReconsider the title. If it still fits the conversation, "
            "repeat it verbatim. If it no longer reflects what the session is "
            "about, write a better concise title (at most 6 words, no quotes, "
            "no trailing punctuation). Respond with only the title.";
    }

    LLMRequest req;
    req.model_id    = model_id;
    req.system      = "You generate short descriptive titles for chat sessions.";
    req.messages    = {std::move(user_msg)};
    // A title needs no deliberation. Without an explicit effort, reasoning
    // models (gpt-5*/codex on the ChatGPT backend) reason at their default
    // level — billed output for a six-word answer — and their reasoning
    // counts toward max_tokens, so the old 48-token cap could be spent
    // entirely on reasoning and yield an empty title (a wasted call). Only
    // the first line of the reply is used, so the larger cap costs nothing
    // on models that answer directly.
    req.reasoning_effort = "low";
    req.max_tokens  = 512;

    std::string raw_title;
    bool failed = false;
    std::string err;

    StreamCallbacks cbs;
    cbs.on_text_delta = [&](const std::string& /*tid*/, const std::string& delta) {
        if (cancel && cancel->load()) return;
        raw_title += delta;
    };
    // Title refinement's tokens are billed to the session (Task 26):
    // maintenance calls are real usage on the same bill.
    cbs.on_finish = [&](FinishReason, TokenUsage tok, std::vector<ToolCall>) {
        double cost = compute_step_cost(tok, provider.id(), provider.kind(),
                                        model_id, model_overrides()->pricing);
        record_usage(session_id, cost, tok, /*sets_context=*/false);
    };
    cbs.on_error = [&](const std::string& error) {
        failed = true;
        err = error;
    };

    if (cancel && cancel->load()) return;
    provider.stream(req, cbs, stream_token);
    if (cancel && cancel->load()) return;

    if (failed) {
        fprintf(stderr, "[engine] title refinement failed: %s\n", err.c_str());
        return;
    }

    // Trim surrounding whitespace and stray quotes the model sometimes adds.
    auto trim = [](std::string s) {
        size_t b = s.find_first_not_of(" \t\r\n\"'");
        if (b == std::string::npos) return std::string();
        size_t e = s.find_last_not_of(" \t\r\n\"'");
        return s.substr(b, e - b + 1);
    };
    // The model may emit a trailing newline or a second line; keep only the first.
    size_t nl = raw_title.find('\n');
    if (nl != std::string::npos) raw_title = raw_title.substr(0, nl);
    std::string title = trim(raw_title);
    if (title.empty()) return;

    // On reconsideration, skip the write if the model echoed the existing title
    // verbatim — avoids a needless DB update and sidebar flicker.
    if (!current_title.empty() && title == current_title) return;

    // Stale guard: re-read the stored title and write only while it still
    // equals the baseline captured at spawn. A newer title (heuristic rename
    // from a newer prompt row, or a newer refinement job) must never be
    // overwritten by this one.
    if (cancel && cancel->load()) return;
    if (!store_.update_title_if_current(session_id, title, baseline_title)) return;
    nlohmann::json ev;
    ev["session_id"] = session_id;
    ev["title"] = title;
    bus_.publish(events::EventType::SessionRenamed, ev);
}

void SessionEngine::sweep_title_jobs() {
    std::vector<std::unique_ptr<TitleJob>> finished;
    {
        std::lock_guard<std::mutex> lock(mu_);
        std::vector<std::unique_ptr<TitleJob>> live;
        live.reserve(title_jobs_.size());
        for (auto& j : title_jobs_) {
            if (j->done->load()) finished.push_back(std::move(j));
            else live.push_back(std::move(j));
        }
        title_jobs_.swap(live);
    }
    // Joins happen outside mu_ (a finishing worker never takes mu_, but
    // keeping the lock out of join paths is the standing discipline).
    for (auto& j : finished)
        if (j->worker.joinable()) j->worker.join();
}

void SessionEngine::spawn_title_refinement(
    const std::string& session_id,
    const std::shared_ptr<Provider>& provider,
    const std::string& model_id)
{
    if (!provider) return;
    // Baseline: the stored title at spawn time ("" on turn 1).
    std::string baseline;
    if (auto sess = store_.get(session_id)) baseline = sess->title;

    sweep_title_jobs();

    auto job = std::make_unique<TitleJob>();
    job->session_id = session_id;
    job->provider  = provider;
    auto cancel = job->cancel;
    auto done   = job->done;

    // Create, register, and arm the worker under one mu_ hold: shutdown
    // snapshots title_jobs_ under the same lock, so a job is either in the
    // snapshot (joined there) or created after shutting_down_ flipped (never
    // created — the check below refuses). No window for an unjoined worker.
    std::lock_guard<std::mutex> lock(mu_);
    if (shutting_down_) return;
    auto flag = interrupt_flags_.find(session_id);
    if (flag != interrupt_flags_.end() && flag->second && flag->second->load()) return;
    job->stream_token = "t:" + session_id + ":r"
                      + std::to_string(next_run_seq_++);
    std::string token = job->stream_token;
    job->worker = std::thread([this, session_id, provider, model_id, baseline,
                               cancel, done, token]() {
        // Maintenance barrier: a throwing refinement is logged, never
        // propagated out of the thread.
        try {
            refine_title_llm(session_id, *provider, model_id, baseline,
                             cancel.get(), token);
        } catch (const std::exception& e) {
            fprintf(stderr, "[engine] title refinement failed: %s\n", e.what());
        } catch (...) {
            fprintf(stderr, "[engine] title refinement failed (unknown)\n");
        }
        done->store(true);
    });
    title_jobs_.push_back(std::move(job));
}

bool SessionEngine::vision_fallback_ready(const AppConfig& conf)
{
    std::string pid;
    return resolve_vision_fallback(conf, pid) != nullptr;
}

std::shared_ptr<Provider> SessionEngine::resolve_vision_fallback(
    const AppConfig& conf, std::string& pid)
{
    if (conf.vision_fallback_model.empty()) return nullptr;
    pid = conf.vision_fallback_provider.empty() ? conf.provider : conf.vision_fallback_provider;
    auto provider = providers_snapshot()->get(pid);
    if (!provider) {
        static std::atomic<bool> warned{false};
        if (!warned.exchange(true)) {
            fprintf(stderr, "[engine] vision fallback provider not registered: %s\n",
                    pid.c_str());
        }
    }
    // The model is an explicit user choice and need not be in the vision table.
    return provider;
}

std::string SessionEngine::describe_image(Provider& provider,
                                          const std::string& provider_id,
                                          const std::string& session_id,
                                          const std::string& model_id,
                                          const nlohmann::json& att,
                                          const std::atomic<bool>* interrupted,
                                          const std::string& stream_token)
{
    nlohmann::json content = nlohmann::json::array();
    content.push_back({{"type", "text"}, {"text",
        "Describe this image factually and concisely for a text-only coding "
        "assistant. Cover: UI elements and their layout, any text content "
        "visible in the image (error messages verbatim), relevant colors or "
        "state indicators. Plain text only, no markdown headers."}});
    content.push_back({
        {"type", "image"},
        {"source", {
            {"type", "base64"},
            {"media_type", att.value("media_type", "image/png")},
            {"data", att.value("data_b64", "")}
        }}
    });
    nlohmann::json user_msg;
    user_msg["role"] = "user";
    user_msg["content"] = content;

    LLMRequest req;
    req.model_id  = model_id;
    req.system    = "You describe images for a text-only coding assistant.";
    req.messages  = {std::move(user_msg)};
    req.max_tokens = 1024;
    // Description is perception, not deliberation: keep reasoning models
    // from spending their default effort (billed output) on it.
    req.reasoning_effort = "low";

    std::string text;
    bool failed = false;
    std::string err;

    StreamCallbacks cbs;
    cbs.on_text_delta = [&](const std::string& /*tid*/, const std::string& delta) {
        if (!(interrupted && interrupted->load())) text += delta;
    };
    cbs.on_finish = [&](FinishReason, TokenUsage tok, std::vector<ToolCall>) {
        // Vision-fallback descriptions are billed to the session (Task 26).
        double cost = compute_step_cost(tok, provider_id, provider.kind(),
                                        model_id, model_overrides()->pricing);
        record_usage(session_id, cost, tok, /*sets_context=*/false);
    };
    cbs.on_error = [&](const std::string& error) {
        failed = true;
        err = error;
    };

    if (interrupted && interrupted->load()) return "";
    provider.stream(req, cbs, stream_token);
    if (interrupted && interrupted->load()) return "";

    if (failed) {
        fprintf(stderr, "[engine] vision fallback describe failed: %s\n",
                err.c_str());
        return "";
    }
    return text;
}

void SessionEngine::backfill_tool_output(const AppConfig& conf,
                                         const std::string& session_id,
                                         std::vector<SessionMessage>& messages) {
    const ToolOutputLimits limits = tool_output_limits(&conf);
    try {
        for (auto& msg : messages) {
            if (msg.type != "tool_result") continue;
            auto data = nlohmann::json::parse(msg.data_json, nullptr, false);
            if (!data.is_object()) continue;
            // Already backfilled: stable from then on.
            if (data.contains("model_output")) continue;
            // Written by the per-result cut: already limited when stored,
            // so a lowered limit must not re-cut it (that would cost a cache
            // miss and save an already-cut text as the "full" output).
            if (data.value("output_limited", false)) continue;
            // Screenshot rows carry attachments that ride beside the text;
            // leave those alone (the text is a short summary anyway).
            if (data.contains("attachments")) continue;
            if (!data.contains("output") || !data["output"].is_string()) continue;
            std::string output = data["output"].get<std::string>();
            if (!tool_output_exceeds(output, limits)) continue;

            // Save the ORIGINAL first; only a successful save is recorded, so
            // a failed one leaves the row unchanged and is retried next turn.
            std::string path, save_error;
            if (!save_tool_output(session_id, "legacy_" + msg.id, output,
                                  path, save_error)) {
                fprintf(stderr, "[engine] tool-output backfill: save failed for "
                                "session %s seq %d: %s\n",
                        session_id.c_str(), msg.seq, save_error.c_str());
                fflush(stderr);
                continue;
            }
            std::string saved_note = "full output saved to " + path
                                   + " \u2014 use read with offset/limit or grep";
            std::string model_output =
                truncate_tool_output(output, limits, saved_note).shown;
            data["model_output"] = model_output;
            data["full_output_path"] = path;
            std::string updated = data.dump();
            store_.update_message_data(session_id, msg.seq, updated);
            msg.data_json = std::move(updated);
        }
    } catch (const DbError& e) {
        fprintf(stderr, "[engine] tool-output backfill: %s\n", e.what());
        fflush(stderr);
    }
}

void SessionEngine::backfill_attachment_descriptions(
    const AppConfig& conf,
    const std::string& session_id,
    std::vector<SessionMessage>& messages,
    const std::atomic<bool>* interrupted,
    const std::string& stream_token)
{
    std::string pid;
    auto provider = resolve_vision_fallback(conf, pid);
    if (!provider) return;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (shutting_down_ || (interrupted && interrupted->load())) return;
        fallback_providers_[session_id] = provider;
    }
    auto unregister = [&] {
        std::lock_guard<std::mutex> lock(mu_);
        fallback_providers_.erase(session_id);
    };
    try {
        const size_t boundary = recent_image_boundary(messages);
        for (size_t i = boundary; i < messages.size(); ++i) {
            if (interrupted && interrupted->load()) break;
            auto& msg = messages[i];
            if (msg.type != "user_prompted" && msg.type != "tool_result") continue;
            auto data = nlohmann::json::parse(msg.data_json, nullptr, false);
            if (!data.is_object() || !data.contains("attachments")
                    || !data["attachments"].is_array()) continue;

            bool changed = false;
            for (auto& att : data["attachments"]) {
                if (interrupted && interrupted->load()) break;
                if (!att.is_object()) continue;
                if (att.value("absent", false) || att_is_text(att)) continue;
                if (att.contains("description") || att.contains("description_status")) continue;
                std::string desc;
                try {
                    desc = describe_image(*provider, pid, session_id,
                        conf.vision_fallback_model,
                        att, interrupted, stream_token);
                } catch (const std::exception&) {
                    fprintf(stderr, "[engine] vision fallback describe threw\n");
                }
                if (interrupted && interrupted->load()) break;
                if (!desc.empty()) {
                    att["description"] = util::truncate_utf8(util::sanitize_utf8(desc), 4096);
                    att["description_status"] = "complete";
                } else {
                    att["description_status"] = "failed";
                }
                changed = true;
            }
            if (changed) {
                std::string updated = data.dump();
                store_.update_message_data(session_id, msg.seq, updated);
                msg.data_json = std::move(updated);
            }
        }
    } catch (...) {
        unregister();
        throw;
    }
    unregister();
}

void SessionEngine::seed_todos(const std::string& session_id,
                               const std::vector<Todo>& todos)
{
    try {
        store_.replace_todos(session_id, todos);
    } catch (const DbError& e) {
        // GUI-thread persist; surface instead of escaping into the looper.
        publish_db_error(session_id, e.what());
        return;
    }

    nlohmann::json ev;
    ev["session_id"] = session_id;
    ev["todos"] = nlohmann::json::array();
    for (auto& t : todos) {
        nlohmann::json item;
        item["content"]    = t.content;
        item["activeForm"] = t.active_form;
        item["status"]     = t.status;
        ev["todos"].push_back(item);
    }
    bus_.publish(events::EventType::TodoUpdated, ev);
}

void SessionEngine::compact_now(const std::string& session_id) {
    auto session_opt = store_.get(session_id);
    if (!session_opt) return;
    auto session = *session_opt;
    auto model_json = nlohmann::json::parse(session.model_json, nullptr, false);
    auto cfg = config_for(session.directory);
    std::string model_id = model_json.value("id", cfg->merged.model);
    std::string provider_id = model_json.value("provider_id", "anthropic");

    auto provider = providers_snapshot()->get(provider_id);
    if (!provider) {
        nlohmann::json ev;
        ev["session_id"] = session_id;
        ev["error"] = "No provider available for: " + provider_id;
        bus_.publish(events::EventType::CompactionEnded, ev);
        return;
    }

    // Acquire the same lock submit_prompt / continue_session use, and mark
    // the session as running for the duration of the worker thread. This
    // closes the race where compact_now used to release mu_ before spawning
    // a detached worker, letting a subsequent submit_prompt also start the
    // agentic_loop and trample the same SQLite rows.
    std::thread retired;
    std::unique_lock<std::mutex> lock(mu_);
    if (shutting_down_ || retiring_sessions_.count(session_id)) return;
    if (session_running_.count(session_id) && session_running_[session_id]) {
        lock.unlock();
        nlohmann::json ev;
        ev["session_id"] = session_id;
        ev["error"] = "Cannot compact while the session is running.";
        bus_.publish(events::EventType::CompactionEnded, ev);
        return;
    }

    // The last agentic step's request shape, when it targeted the model and
    // provider this compaction uses: rebuilding it over the current context
    // reproduces the request the provider's prompt cache holds, so the
    // summary can be generated inline. A different model (or no step yet in
    // this process) means no usable cache — the standalone summarizer runs.
    std::optional<StepRequestShape> shape;
    if (auto sh = last_request_shape_.find(session_id);
            sh != last_request_shape_.end()
            && sh->second.model_id == model_id
            && sh->second.provider_id == provider_id)
        shape = sh->second;

    auto th_it = runner_threads_.find(session_id);
    if (th_it != runner_threads_.end() && th_it->second.joinable())
        retired = std::move(th_it->second);
    if (interrupt_flags_.count(session_id)) delete interrupt_flags_[session_id];
    auto* flag = new std::atomic<bool>(false);
    interrupt_flags_[session_id] = flag;
    session_providers_[session_id] = provider;
    session_running_[session_id] = true;
    runner_threads_[session_id] = std::thread(
        [this, session_id, provider, model_id, provider_id, flag, cfg,
         shape = std::move(shape)]() {
            // Exception barrier, same contract as runner_main: a throw out
            // of compact_history must surface as CompactionEnded, never
            // escape the thread (std::terminate → abort).
            try {
                // Mint and register this worker's own stream token so interrupt()
                // resolves this session (and only this session) — the empty
                // default would instead sweep every session's stream on the
                // shared provider. Same contract as agentic_loop.
                std::string run_token;
                {
                    std::lock_guard<std::mutex> g(mu_);
                    run_token = "s:" + session_id + ":r" + std::to_string(next_run_seq_++);
                    session_stream_tokens_[session_id] = run_token;
                }
                std::optional<LLMRequest> cached;
                if (shape)
                    cached = build_step_request(*shape,
                                                load_context_messages(session_id));
                // Sentinel threshold of 0 — compact_history only echoes it in the
                // CompactionStarted payload, not in the decision logic.
                bool committed = compact_history(cfg->merged, session_id, *provider, model_id,
                                                 provider_id, flag, 0, 0, run_token,
                                                 cached ? &*cached : nullptr);
                if (!committed) {
                    // Manual compactions must not fail silently: the user pressed
                    // a button. Explain why nothing changed.
                    auto cp = store_.latest_complete_checkpoint(session_id);
                    nlohmann::json ev;
                    ev["session_id"] = session_id;
                    ev["status"]     = "skipped";
                    ev["messages_before"] = store_.load_messages(session_id).size();
                    ev["messages_after"]  = ev["messages_before"];
                    bus_.publish(events::EventType::CompactionEnded, ev);
                }
            } catch (const std::exception& e) {
                fprintf(stderr, "[engine] internal error in compact worker: %s\n",
                        e.what());
                fflush(stderr);
                nlohmann::json ev;
                ev["session_id"] = session_id;
                ev["error"] = std::string("internal error: ") + e.what();
                bus_.publish(events::EventType::CompactionEnded, ev);
            } catch (...) {
                fprintf(stderr, "[engine] internal error in compact worker "
                                "(unknown exception)\n");
                fflush(stderr);
                nlohmann::json ev;
                ev["session_id"] = session_id;
                ev["error"] = "internal error: unknown exception";
                bus_.publish(events::EventType::CompactionEnded, ev);
            }
            // Same completion discipline as the agentic runner: erase this
            // worker's token, then drain any prompts queued during the
            // compaction as their own turns. The queue check and the
            // running-flag clear are atomic under mu_ (see
            // drain_queue_and_finish), so a submission racing the worker's
            // exit can never be stranded.
            {
                std::lock_guard<std::mutex> g(mu_);
                session_stream_tokens_.erase(session_id);
                session_providers_.erase(session_id);
            }
            drain_queue_and_finish(session_id);
        });
    lock.unlock();
    if (retired.joinable()) retired.join();
}

static std::string to_active_form(const std::string& content) {
    auto sp = content.find(' ');
    if (sp == std::string::npos) return content;
    std::string verb = content.substr(0, sp);
    std::string rest = content.substr(sp);
    static const std::map<std::string, std::string> g = {
        {"Add","Adding"}, {"Write","Writing"}, {"Fix","Fixing"},
        {"Update","Updating"}, {"Remove","Removing"}, {"Delete","Deleting"},
        {"Create","Creating"}, {"Implement","Implementing"}, {"Refactor","Refactoring"},
        {"Test","Testing"}, {"Move","Moving"}, {"Rename","Renaming"},
        {"Check","Checking"}, {"Run","Running"}, {"Build","Building"},
        {"Install","Installing"}, {"Parse","Parsing"}, {"Handle","Handling"},
        {"Set","Setting"}, {"Make","Making"}, {"Enable","Enabling"},
        {"Disable","Disabling"}, {"Read","Reading"}, {"Load","Loading"},
        {"Save","Saving"}, {"Edit","Editing"}, {"Patch","Patching"},
        {"Clean","Cleaning"}, {"Migrate","Migrating"}, {"Deploy","Deploying"},
        {"Configure","Configuring"}, {"Register","Registering"},
        {"Subscribe","Subscribing"}, {"Publish","Publishing"},
        {"Emit","Emitting"}, {"Send","Sending"}, {"Fetch","Fetching"},
        {"Wire","Wiring"}, {"Connect","Connecting"}, {"Expose","Exposing"},
        {"Extend","Extending"}, {"Declare","Declaring"},
    };
    auto it = g.find(verb);
    return it != g.end() ? it->second + rest : content;
}

std::vector<Todo> parse_plan_tasks(const std::string& markdown) {
    std::vector<Todo> todos;
    bool in_tasks = false;
    std::istringstream ss(markdown);
    std::string line;
    while (std::getline(ss, line)) {
        if (line.rfind("## Task", 0) == 0) { in_tasks = true; continue; }
        if (in_tasks && line.size() >= 2 && line[0] == '#' && line[1] == '#') break;
        if (!in_tasks) continue;
        std::string content;
        if      (line.rfind("- [ ] ", 0) == 0) content = line.substr(6);
        else if (line.rfind("- [x] ", 0) == 0) content = line.substr(6);
        else if (line.rfind("- [X] ", 0) == 0) content = line.substr(6);
        else if (line.rfind("- ", 0) == 0)     content = line.substr(2);
        else continue;
        while (!content.empty() && (content.back() == ' ' || content.back() == '\r'))
            content.pop_back();
        if (content.empty()) continue;
        Todo t;
        t.content     = content;
        t.active_form = to_active_form(content);
        t.status      = "pending";
        todos.push_back(t);
    }
    return todos;
}

} // namespace haicode
