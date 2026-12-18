#pragma once
#include "types.h"
#include "provider.h"
#include "config.h"
#include <string>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <vector>
#include <nlohmann/json.hpp>

namespace haicode {

struct ToolContext {
    std::string session_id;
    std::string agent_id;
    std::string assistant_message_id;
    std::string call_id;
    std::string tool_name;
    std::string working_dir;
    // Read-only view of the merged AppConfig. Set by SessionEngine before tool
    // execution; tools that need configurable behaviour (e.g. web_search)
    // read from this pointer. May be null in tests.
    const AppConfig* config = nullptr;
    // Session mode at the time of the call. ToolRegistry::execute_impl
    // enforces the Plan/Chat allowlists against this, so a tool hidden from
    // the wire request can never be executed by a provider that returns it
    // anyway. Defaults to Build so direct-call test sites keep full access.
    SessionMode mode = SessionMode::Build;
    // Run-interruption flag owned by the engine's runner. When an approval
    // wait resolves, execute_impl re-checks this: an interrupt that landed
    // while the user was deciding must stop the call before it executes.
    const std::atomic<bool>* interrupt = nullptr;
};

struct ToolResult {
    bool success = true;
    std::string output;
    std::string error;
    bool denied  = false;  // true when stopped by PermissionGate (not an execution error)
    // Set by ToolRegistry::execute when it cut `output` to the per-result
    // limits (tool_output.h). The engine records it on the stored row so the
    // legacy backfill never re-cuts a result the new path already limited.
    // Keep LAST: the four fields above are brace-initialized positionally.
    bool output_limited = false;
};

class Tool {
public:
    virtual ~Tool() = default;
    virtual std::string name() const = 0;
    virtual std::string description() const = 0;
    virtual nlohmann::json input_schema() const = 0;
    virtual std::string required_permission() const { return name(); }
    // Resource string presented to the permission gate. Default is the working
    // directory; tools override to return a meaningful target (command, path,
    // search pattern, etc.) so permission rules can scope by `resource`.
    virtual std::string resource(const nlohmann::json& input,
                                 const ToolContext& ctx) const {
        (void)input;
        return ctx.working_dir;
    }
    // True for tools whose output is plain text that may be cut from the
    // middle by ToolRegistry::execute when it exceeds the configured limits
    // (tool_output.h); the full output is saved to a file first. JSON-
    // returning tools must leave this false — a cut would corrupt the JSON.
    // `read` pages through the real file itself and is never cut here.
    virtual bool truncates_output() const { return false; }
    virtual ToolResult execute(const nlohmann::json& input, const ToolContext& ctx) = 0;
};

struct AuthorizationDecision {
    PermissionEffect effect = PermissionEffect::Ask;
    std::string reason;
    std::string source;
    int rule_index = -1;
    bool blocked = false;
};

struct PermissionSnapshot {
    std::vector<PermissionRule> configured;
    std::vector<PermissionRule> session;
    std::vector<PermissionRule> temporary_patterns;
    std::vector<PermissionRule> temporary_exact;
};

class PermissionGate {
public:
    AuthorizationDecision evaluate(const std::string& session_id,
        const std::string& action, const std::string& resource) const;
    PermissionSnapshot snapshot(const std::string& session_id) const;
    void add_exact_allow(const std::string& session_id,
        const std::string& action, const std::string& resource);
    bool revoke_exact_allow(const std::string& session_id,
        const std::string& action, const std::string& resource);
    // Remove one legacy pattern grant created by add_allow() (the old
    // "Allow Always"); returns false when no such grant exists.
    bool revoke_pattern_allow(const std::string& session_id,
        const std::string& action, const std::string& resource);
    void revoke_temporary_allows(const std::string& session_id);
    // Erase every layer a session owns: toggle rules, legacy pattern grants,
    // and exact grants. Used when the session itself is deleted; other
    // sessions' layers are untouched.
    void erase_session_state(const std::string& session_id);
    // session_id is the id of the session the check runs for ("" = unscoped,
    // used by tests and legacy callers).
    using AskCallback = std::function<PermissionEffect(
        const std::string& session_id,
        const std::string& action,
        const std::string& resource,
        const nlohmann::json& input)>;

    void set_rules(const std::vector<PermissionRule>& rules);
    // Per-session PROJECT rules, pulled at check time rather than pushed in
    // on every change: `lookup` maps a session id to the permission rules of
    // the project directory that session is working in (after the trust
    // boundary), and the gate's configured layer becomes the global rules
    // (set_rules) followed by that list — the same order a merged config had,
    // so the LAST matching rule still wins. The lookup is consulted OUTSIDE
    // the gate's mutex and may read the engine's per-directory cache. An
    // empty session id, or a lookup returning nothing, yields the global
    // rules alone. Passing nullptr detaches.
    using ProjectRulesLookup =
        std::function<std::vector<PermissionRule>(const std::string& session_id)>;
    void set_project_rules_lookup(ProjectRulesLookup lookup);
    // Un-keyed forms operate on the "" scope (tests / legacy callers).
    void set_session_rules(const std::vector<PermissionRule>& rules);
    void set_session_rules(const std::string& session_id,
                           const std::vector<PermissionRule>& rules);
    void add_allow(const std::string& action, const std::string& resource);
    void add_allow(const std::string& session_id,
                   const std::string& action,
                   const std::string& resource);
    // Context-aware ask: receives everything an approval UI needs (tool
    // identity, call id, working dir). Used in preference to AskCallback
    // when set; check_tool() routes through it.
    using AskCallbackEx = std::function<PermissionEffect(const ToolContext&,
        const std::string& tool_name, const std::string& action,
        const std::string& resource, const nlohmann::json& input)>;

    void set_ask_callback(AskCallback cb);
    void set_ask_callback_ex(AskCallbackEx cb);

    PermissionEffect check(const std::string& action, const std::string& resource,
                           const nlohmann::json& input = nlohmann::json::object());
    PermissionEffect check(const std::string& session_id,
                           const std::string& action, const std::string& resource,
                           const nlohmann::json& input);
    // Context-aware check used by ToolRegistry::execute_impl: same rule
    // layers as check(), but an unresolved Ask routes through AskCallbackEx
    // (which receives tool identity, call id, and working dir).
    PermissionEffect check_tool(const ToolContext& ctx,
                                const std::string& action,
                                const std::string& resource,
                                const nlohmann::json& input);

private:
    PermissionEffect match_rules(const std::vector<PermissionRule>& rules,
                                  const std::string& action,
                                  const std::string& resource) const;

    // Held via unique_ptr so the gate remains movable (test helpers return it
    // by value); the pointed-to mutex itself is never relocated.
    mutable std::unique_ptr<std::mutex> mu_ = std::make_unique<std::mutex>();
    std::vector<PermissionRule> rules_;               // config rules, global
    // Pull-time resolver for each session's project rules (see
    // set_project_rules_lookup); called outside *mu_.
    ProjectRulesLookup project_rules_lookup_;
    // Toggle-derived rules per session, replaced wholesale per session.
    std::map<std::string, std::vector<PermissionRule>> session_rules_;
    // Allow-Always grants per session, kept separate so replacing a session's
    // rules never wipes its accumulated grants.
    std::map<std::string, std::vector<PermissionRule>> session_allows_;
    std::map<std::string, std::vector<PermissionRule>> exact_allows_;
    AskCallback ask_cb_;
    AskCallbackEx ask_cb_ex_;
};

// Single source of truth for per-mode tool allowlists. Build mode allows
// everything; Plan and Chat use fail-closed allowlists. Used both to filter
// the wire request (engine) and to validate each returned tool call before
// execution (ToolRegistry::execute_impl) — so the two can never diverge.
// Plan mode lists `git`, but ToolRegistry::evaluate additionally refuses
// any git invocation git_invocation_is_readonly() does not accept.
bool tool_allowed_in_mode(const std::string& tool_name, SessionMode mode);

void set_offline_mode(bool offline);
bool offline_mode();
bool tool_available(const std::string& tool_name, SessionMode mode);

// Classify a complete git invocation (subcommand + args) as read-only or not.
// Fail-closed: anything that could mutate the repo, write a file, run a
// program, or read a file outside `working_dir` (branch with a positional
// arg, `stash pop/clear`, `git tag v1`, `--output=...`, `--ext-diff`,
// `--textconv`, `--no-index`, `blame --contents`, `grep -O`, a `diff` path
// outside the project) returns false and must go through the permission
// gate. Used by the read-only always-allow path in ToolRegistry::evaluate
// and by Plan mode's read-only git restriction. With an empty `working_dir`
// the outside-path check is lexical (absolute or `..`-escaping paths fail).
bool git_invocation_is_readonly(const std::string& subcommand,
                                const std::vector<std::string>& args,
                                const std::string& working_dir = std::string());

// True when a bash Allow pattern carrying glob metacharacters authorizes the
// whole `command`: the command is split quote-aware at `;`, `&&`/`||`, `|`,
// and newline separators, and EVERY non-empty segment must fnmatch the
// pattern — so `make*` allows `make -j4` but not `make; rm -rf ~`. A segment
// containing command substitution (`$(...)`, backticks) only ever matches the
// pattern `*` (its output is unknowable at match time). Literal patterns
// (no `*?[`) are exact-match by nature and must not be routed here.
bool bash_pattern_authorizes(const std::string& pattern, const std::string& command);

// Symlink-aware readability check shared by the gate's read-only always-allow
// path and ReadTool's O_NOFOLLOW fallback: true when `path` resolves (realpath
// on both sides) inside `working_dir` or one of the always-readable system
// roots. A missing/broken target falls back to the lexical verdict.
bool path_is_always_readable(const std::string& path,
                             const std::string& working_dir);

class ToolRegistry {
public:
    void register_tool(std::shared_ptr<Tool> tool);
    std::vector<ToolDefinition> definitions() const;
    std::shared_ptr<Tool> get(const std::string& name) const;
    AuthorizationDecision evaluate(const std::string& name, const nlohmann::json& input,
        const ToolContext& ctx, const PermissionGate& gate) const;
    // Executes a tool, converting any exception thrown by the tool into a
    // failed ToolResult and sanitizing output/error to valid UTF-8 — so a
    // misbehaving tool can never crash the engine.
    ToolResult execute(const std::string& name, const nlohmann::json& input,
                       const ToolContext& ctx, PermissionGate& gate);

private:
    ToolResult execute_impl(const std::string& name, const nlohmann::json& input,
                            const ToolContext& ctx, PermissionGate& gate);
    std::map<std::string, std::shared_ptr<Tool>> tools_;
};

} // namespace haicode
