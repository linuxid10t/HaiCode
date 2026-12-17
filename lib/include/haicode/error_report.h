#pragma once
// Categorized, secret-free failure reports for user-facing presentation.
//
// The engine's raw failure strings (provider on_error payloads, DbError
// text, exception messages) are kept verbatim for retry policy
// (classify_provider_error / parse_retry_after_seconds) and for the stderr
// log, but they can carry response bodies, URLs, or echoed credentials, so
// they must never be rendered in the UI. classify_failure turns one into an
// ErrorCategory plus a stable reason code, and builds `detail` exclusively
// from allowlisted tokens: the HTTP status, the Retry-After seconds, and a
// provider error *type* that appears in the known-token table below.
#include <string>

namespace haicode {

enum class ErrorCategory {
    Config,      // settings/config file layer
    Provider,    // LLM endpoint: HTTP, transport, SSE error event
    Database,    // SQLite failure
    Tool,        // tool execution failure
    Permission,  // denied by the user or a policy rule
    Budget,      // step budget / hard ceiling exhausted
    Internal,    // exception inside the engine
    Unknown,
};

struct ErrorReport {
    ErrorCategory category = ErrorCategory::Unknown;
    // Stable machine-readable code, e.g. "provider.auth", "db.error",
    // "config.unparseable". The frontend maps it to a localized summary.
    std::string reason;
    // Allowlisted fields only ("status=401, type=invalid_api_key,
    // retry_after=12"). Empty when nothing safe is known.
    std::string detail;
};

// Classifies a raw failure string. `hint` is the origin the caller knows
// (the engine passes Provider for a stream's on_error payload); it only
// decides the category when the text itself matches no known form.
ErrorReport classify_failure(const std::string& raw,
                             ErrorCategory hint = ErrorCategory::Unknown);

// Failures reported by the config layer (update_config_file,
// sync_global_scope, store_trust_record): their messages are produced by
// this library, so they are recognized by their stable prefixes and the
// rest of the text (paths) is dropped.
ErrorReport classify_config_error(const std::string& err);

const char* error_category_name(ErrorCategory category);

} // namespace haicode
