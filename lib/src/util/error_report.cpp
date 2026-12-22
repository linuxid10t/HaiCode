#include <haicode/error_report.h>
#include <haicode/provider_error.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <nlohmann/json.hpp>

namespace haicode {

namespace {

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    return s;
}

bool has(const std::string& haystack, const char* needle) {
    return haystack.find(needle) != std::string::npos;
}

bool starts_with(const std::string& s, const char* prefix) {
    return s.rfind(prefix, 0) == 0;
}

// Provider error-type tokens that may be shown to the user and the reason
// they imply. Anything not listed here is dropped — never displayed — so an
// echoed credential or arbitrary body text cannot reach the UI through the
// type field.
struct TypeToken { const char* token; const char* reason; };

const TypeToken kTypeTokens[] = {
    {"authentication_error",                 "provider.auth"},
    {"permission_error",                     "provider.auth"},
    {"invalid_api_key",                      "provider.auth"},
    {"account_deactivated",                  "provider.auth"},
    {"account_not_found",                    "provider.auth"},
    {"unsupported_country_region_territory", "provider.auth"},
    {"billing_error",                        "provider.billing"},
    {"billing_hard_limit_reached",           "provider.billing"},
    {"credit_balance_too_low",               "provider.billing"},
    {"insufficient_quota",                   "provider.billing"},
    {"quota_exceeded",                       "provider.billing"},
    {"not_found_error",                      "provider.not_found"},
    {"model_not_found",                      "provider.not_found"},
    {"not_found",                            "provider.not_found"},
    {"request_too_large",                    "provider.overflow"},
    {"context_length_exceeded",              "provider.overflow"},
    {"prompt_too_long",                      "provider.overflow"},
    {"rate_limit_error",                     "provider.rate_limited"},
    {"rate_limit_exceeded",                  "provider.rate_limited"},
    {"requests_limit_reached",               "provider.rate_limited"},
    {"overloaded_error",                     "provider.transient"},
    {"api_error",                            "provider.transient"},
    {"server_error",                         "provider.transient"},
    {"timeout",                              "provider.transient"},
    {"service_unavailable",                  "provider.transient"},
    {"invalid_request_error",                "provider.invalid_request"},
};

// Free-text markers for provider-authored messages that carry no structured
// type (SSE error events). Deliberately few and specific.
struct Phrase { const char* text; const char* reason; };

const Phrase kPhrases[] = {
    {"context_length_exceeded",         "provider.overflow"},
    {"prompt is too long",              "provider.overflow"},
    {"maximum context length",          "provider.overflow"},
    {"credit balance",                  "provider.billing"},
    {"insufficient_quota",              "provider.billing"},
    {"billing",                         "provider.billing"},
    {"invalid api key",                 "provider.auth"},
    {"api key",                         "provider.auth"},
    {"x-api-key",                       "provider.auth"},
    {"authentication",                  "provider.auth"},
    {"unauthorized",                    "provider.auth"},
    {"does not exist",                  "provider.not_found"},
    {"model not found",                 "provider.not_found"},
    {"not found error",                 "provider.not_found"},
    {"not found at",                    "provider.not_found"},
    {"empty response",                  "provider.invalid_response"},
    {"invalid response",                "provider.invalid_response"},
    {"rate limit",                      "provider.rate_limited"},
    {"too many requests",               "provider.rate_limited"},
    {"quota",                           "provider.rate_limited"},
};

const char* reason_from_phrases(const std::string& lo) {
    for (const auto& p : kPhrases)
        if (has(lo, p.text)) return p.reason;
    return nullptr;
}

const char* reason_from_type_token(const std::string& token) {
    for (const auto& t : kTypeTokens)
        if (token == t.token) return t.reason;
    return nullptr;
}

const char* reason_from_status(long status) {
    if (status == 401 || status == 403) return "provider.auth";
    if (status == 402)                   return "provider.billing";
    if (status == 404)                   return "provider.not_found";
    if (status == 408)                   return "provider.transient";
    if (status == 413)                   return "provider.overflow";
    if (status == 429 || status == 529)  return "provider.rate_limited";
    if (status >= 500)                   return "provider.server_error";
    if (status >= 400)                   return "provider.http";
    return nullptr;
}

ErrorReport report(ErrorCategory cat, std::string reason, std::string detail = {}) {
    ErrorReport r;
    r.category = cat;
    r.reason = std::move(reason);
    r.detail = std::move(detail);
    return r;
}

// "HTTP <code>: <excerpt>[ [retry-after: N]]" → provider report. Only the
// status, Retry-After, and a known error.type / error.code token survive.
ErrorReport classify_http(const std::string& raw) {
    size_t colon = raw.find(':');
    long status = 0;
    try {
        status = std::stol(raw.substr(5, colon == std::string::npos ? std::string::npos : colon - 5));
    } catch (...) {
        status = 0;
    }
    std::string body = colon == std::string::npos ? "" : raw.substr(colon + 1);

    const char* reason = nullptr;
    std::string type_token;
    // Retry-After rides as a "[retry-after: N]" suffix on the excerpt.
    size_t ra = body.rfind(" [retry-after: ");
    std::string excerpt = ra == std::string::npos ? body : body.substr(0, ra);

    // Structured providers put a JSON document behind the status; the most
    // specific known token wins (OpenAI's `code` is more precise than its
    // generic `type`), and anything not in the table is dropped.
    nlohmann::json j = nlohmann::json::parse(excerpt, nullptr, false);
    std::string message;
    if (!j.is_discarded() && j.is_object() && j.contains("error") && j["error"].is_object()) {
        const auto& e = j["error"];
        for (const char* field : {"code", "type"}) {
            if (e.contains(field) && e[field].is_string()) {
                std::string tok = lower(e[field].get<std::string>());
                if (reason_from_type_token(tok)) {
                    type_token = tok;
                    reason = reason_from_type_token(tok);
                    break;
                }
            }
        }
        if (e.contains("message") && e["message"].is_string())
            message = lower(e["message"].get<std::string>());
    }
    // Narrow overflow markers beat everything: compaction is the fix.
    if (classify_provider_error(raw) == ProviderErrorKind::Overflow) {
        reason = "provider.overflow";
    } else {
        // A generic token ("invalid_request_error") says nothing useful;
        // a specific phrase in the provider's message is better.
        if (!reason || std::string(reason) == "provider.invalid_request") {
            if (!message.empty())
                if (const char* pr = reason_from_phrases(message)) reason = pr;
        }
        if (!reason) reason = reason_from_status(status);
    }

    std::string detail = "status=" + std::to_string(status);
    if (!type_token.empty()) detail += ", type=" + type_token;
    double retry_after = parse_retry_after_seconds(raw);
    if (retry_after > 0) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%g", retry_after);
        detail += std::string(", retry_after=") + buf;
    }
    return report(ErrorCategory::Provider, reason ? reason : "provider.error", detail);
}

} // namespace

ErrorReport classify_failure(const std::string& raw,
                             ErrorCategory hint) {
    if (raw.empty()) return report(ErrorCategory::Unknown, "unknown");

    if (starts_with(raw, "database error: "))
        return report(ErrorCategory::Database, "db.error");
    if (starts_with(raw, "internal error: "))
        return report(ErrorCategory::Internal, "internal.exception");
    if (starts_with(raw, "No provider available"))
        return report(ErrorCategory::Config, "config.no_provider");
    if (starts_with(raw, "Stopped: permission denied"))
        return report(ErrorCategory::Permission, "permission.denied");
    if (starts_with(raw, "Hard step ceiling reached"))
        return report(ErrorCategory::Budget, "budget.ceiling");
    if (starts_with(raw, "Turn step budget exhausted"))
        return report(ErrorCategory::Budget, "budget.steps");

    if (starts_with(raw, "The model returned an empty reply"))
        return report(ErrorCategory::Provider, "provider.empty_reply");

    if (starts_with(raw, "HTTP ")) return classify_http(raw);

    if (starts_with(raw, "connection failed: "))
        return report(ErrorCategory::Provider, "provider.connection");

    // Bare provider text (an SSE error event's message, or an engine
    // string we do not know). Nothing from it is ever shown.
    if (hint == ErrorCategory::Provider) {
        const std::string lo = lower(raw);
        if (const char* r = reason_from_phrases(lo))
            return report(ErrorCategory::Provider, r);
        switch (classify_provider_error(raw)) {
            case ProviderErrorKind::Overflow:   return report(ErrorCategory::Provider, "provider.overflow");
            case ProviderErrorKind::Transient:  return report(ErrorCategory::Provider, "provider.transient");
            case ProviderErrorKind::Fatal:      break;
        }
        return report(ErrorCategory::Provider, "provider.error");
    }

    if (hint == ErrorCategory::Unknown)
        return report(ErrorCategory::Unknown, "unknown");
    const char* cat = error_category_name(hint);
    return report(hint, std::string(cat) + ".unknown");
}

ErrorReport classify_config_error(const std::string& err) {
    if (starts_with(err, "cannot open "))          return report(ErrorCategory::Config, "config.read_failed");
    if (has(err, "is not a valid JSON object")
        || has(err, "is not valid JSON"))          return report(ErrorCategory::Config, "config.unparseable");
    if (starts_with(err, "the permissions in "))   return report(ErrorCategory::Config, "config.permissions");
    if (err == "empty config path")                return report(ErrorCategory::Config, "config.no_path");
    if (starts_with(err, "cannot determine the settings directory"))
                                                   return report(ErrorCategory::Config, "config.no_settings_dir");
    return report(ErrorCategory::Config, "config.write_failed");
}

const char* error_category_name(ErrorCategory category) {
    switch (category) {
        case ErrorCategory::Config:     return "config";
        case ErrorCategory::Provider:   return "provider";
        case ErrorCategory::Database:   return "database";
        case ErrorCategory::Tool:       return "tool";
        case ErrorCategory::Permission: return "permission";
        case ErrorCategory::Budget:     return "budget";
        case ErrorCategory::Internal:   return "internal";
        case ErrorCategory::Unknown:    break;
    }
    return "unknown";
}

} // namespace haicode
