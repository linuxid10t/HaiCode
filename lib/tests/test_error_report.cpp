// Categorized failure reports: every raw failure string that can reach the
// UI is reduced to a category, a stable reason code, and a detail built only
// from allowlisted tokens. Synthetic credentials, token-bearing URLs, and
// command text are seeded into every path and must never surface.

#include <haicode/error_report.h>

#include "test_check.h"

#include <string>

using haicode::ErrorCategory;
using haicode::ErrorReport;
using haicode::classify_config_error;
using haicode::classify_failure;

static const char* kSecret = "SECRETKEY123";

static void check_no_secret(const ErrorReport& r, const char* what) {
    TEST_REQUIRE(r.reason.find(kSecret) == std::string::npos, what);
    TEST_REQUIRE(r.detail.find(kSecret) == std::string::npos, what);
    TEST_REQUIRE(r.detail.find("sk-ant") == std::string::npos, what);
    TEST_REQUIRE(r.detail.find("api_key=") == std::string::npos, what);
    TEST_REQUIRE(r.detail.find("key=") == std::string::npos, what);
    TEST_REQUIRE(r.detail.find("https://") == std::string::npos, what);
    TEST_REQUIRE(r.detail.find("curl") == std::string::npos, what);
}

static void check(const ErrorReport& r, ErrorCategory cat, const char* reason,
                  const char* detail, const char* what) {
    TEST_REQUIRE(r.category == cat, std::string(what) + ": category");
    TEST_REQUIRE(r.reason == reason, std::string(what) + ": reason was " + r.reason);
    TEST_REQUIRE(r.detail == detail,
                 std::string(what) + ": detail was '" + r.detail + "'");
    check_no_secret(r, what);
}

int main() {
    // --- Provider HTTP failures: body excerpts echo the key and a URL ---
    {
        std::string raw = std::string("HTTP 401: {\"error\":{\"message\":\"Incorrect API key "
            "provided: sk-ant-api03-") + kSecret + ". You can find your API key at "
            "https://platform.example.test/account/api-keys.\",\"type\":\"invalid_request_error\","
            "\"param\":null,\"code\":\"invalid_api_key\"}}";
        check(classify_failure(raw), ErrorCategory::Provider, "provider.auth",
              "status=401, type=invalid_api_key", "openai bad key");
    }
    {
        std::string raw = std::string("HTTP 400: {\"type\":\"error\",\"error\":{\"type\":"
            "\"authentication_error\",\"message\":\"invalid x-api-key SECRETKEY123\"}}");
        check(classify_failure(raw), ErrorCategory::Provider, "provider.auth",
              "status=400, type=authentication_error", "anthropic bad key");
    }
    {
        std::string raw = std::string("HTTP 529: {\"type\":\"error\",\"error\":{\"type\":"
            "\"overloaded_error\",\"message\":\"Overloaded\"}} [retry-after: 8]");
        check(classify_failure(raw), ErrorCategory::Provider, "provider.transient",
              "status=529, type=overloaded_error, retry_after=8", "overload with retry-after");
    }
    {
        // Anthropic's context-overflow phrasing: the narrow marker wins over
        // the generic invalid_request_error type so the UI can say
        // "context too long" rather than "invalid request".
        std::string raw = "HTTP 400: {\"type\":\"error\",\"error\":{\"type\":"
            "\"invalid_request_error\",\"message\":\"prompt is too long: 250000 tokens "
            "> 200000 maximum " + std::string(kSecret) + "\"}}";
        check(classify_failure(raw), ErrorCategory::Provider, "provider.overflow",
              "status=400, type=invalid_request_error", "context overflow");
    }
    {
        // HTML gateway page: no JSON, no known token — status only.
        std::string raw = std::string("HTTP 502: <html><body><h1>502 Bad Gateway</h1>"
            "<p>upstream https://api.example.test/v1?key=") + kSecret + "</p></body></html>";
        check(classify_failure(raw), ErrorCategory::Provider, "provider.server_error",
              "status=502", "gateway html");
    }
    {
        // An unknown type token is never displayed, even though it is a
        // well-formed identifier: only table entries may appear in detail.
        std::string raw = std::string("HTTP 400: {\"error\":{\"type\":\"") + kSecret
            + "\",\"message\":\"x\"}}";
        check(classify_failure(raw), ErrorCategory::Provider, "provider.http",
              "status=400", "unknown type token dropped");
    }
    {
        // Truncated JSON excerpt (the HTTP path keeps 500 bytes) still
        // yields the status and Retry-After.
        std::string raw = std::string("HTTP 429: {\"error\":{\"message\":\"Rate limit reached "
            "for key ") + kSecret + " in org org-" + std::string(600, 'x');
        auto r = classify_failure(raw);
        TEST_REQUIRE(r.category == ErrorCategory::Provider, "429 category");
        TEST_REQUIRE(r.reason == "provider.rate_limited", "429 reason");
        TEST_REQUIRE(r.detail == "status=429", "429 detail");
        check_no_secret(r, "truncated body");
    }
    {
        std::string raw = std::string("HTTP 404: {\"error\":{\"message\":\"The model does not "
            "exist ") + kSecret + "\",\"type\":\"invalid_request_error\",\"code\":\"model_not_found\"}}";
        check(classify_failure(raw), ErrorCategory::Provider, "provider.not_found",
              "status=404, type=model_not_found", "model not found by code");
    }
    {
        std::string raw = std::string("HTTP 402: {\"error\":{\"message\":\"" + std::string(kSecret)
            + "\",\"type\":\"insufficient_quota\"}}");
        check(classify_failure(raw), ErrorCategory::Provider, "provider.billing",
              "status=402, type=insufficient_quota", "billing by type");
    }

    // --- Transport ---
    {
        std::string raw = std::string("connection failed: Couldn't resolve host api-") + kSecret
            + ".example.test (check base_url / network)";
        check(classify_failure(raw), ErrorCategory::Provider, "provider.connection", "",
              "connection failure");
    }

    // --- Bare SSE error messages (hint = Provider) ---
    {
        auto r = classify_failure("Overloaded", ErrorCategory::Provider);
        check(r, ErrorCategory::Provider, "provider.transient", "", "sse overloaded");
    }
    {
        auto r = classify_failure(std::string("Your credit balance is too low to access the "
            "Anthropic API. Please visit https://console.example.test/settings/usage?key=")
            + kSecret, ErrorCategory::Provider);
        check(r, ErrorCategory::Provider, "provider.billing", "", "sse credit balance");
    }
    {
        auto r = classify_failure("The model returned an empty reply", ErrorCategory::Provider);
        check(r, ErrorCategory::Provider, "provider.empty_reply", "", "empty reply");
    }
    {
        auto r = classify_failure("The model does not exist", ErrorCategory::Provider);
        check(r, ErrorCategory::Provider, "provider.not_found", "", "sse model missing");
    }
    {
        auto r = classify_failure(std::string("prompt is too long: ") + kSecret,
                                  ErrorCategory::Provider);
        check(r, ErrorCategory::Provider, "provider.overflow", "", "sse overflow");
    }
    {
        auto r = classify_failure(std::string("Something odd happened with ") + kSecret
            + " at https://api.example.test", ErrorCategory::Provider);
        check(r, ErrorCategory::Provider, "provider.error", "", "sse unknown");
    }
    // Without the provider hint, unrecognized text is reported under the
    // caller's category — never guessed from the content.
    {
        auto r = classify_failure(std::string("curl -H 'x-api-key: ") + kSecret + "' http://x");
        check(r, ErrorCategory::Unknown, "unknown", "", "unhinted unknown");
    }
    {
        auto r = classify_failure(std::string("write failed: ") + kSecret,
                                  ErrorCategory::Tool);
        check(r, ErrorCategory::Tool, "tool.unknown", "", "tool hint");
    }

    // --- Engine-authored strings ---
    {
        check(classify_failure("database error: step failed: UNIQUE constraint failed: "
                               "session_message.session_id, session_message.seq"),
              ErrorCategory::Database, "db.error", "", "db error");
    }
    {
        check(classify_failure("internal error: [json.exception.type_error.316] invalid UTF-8 "
                               "byte at index 47"),
              ErrorCategory::Internal, "internal.exception", "", "internal error");
    }
    {
        check(classify_failure("No provider available: none registered"),
              ErrorCategory::Config, "config.no_provider", "", "no provider registered");
    }
    {
        check(classify_failure("No provider available for: " + std::string(kSecret)),
              ErrorCategory::Config, "config.no_provider", "", "no provider for id");
    }
    {
        check(classify_failure("Stopped: permission denied by user."),
              ErrorCategory::Permission, "permission.denied", "", "permission denied");
    }
    {
        check(classify_failure("Hard step ceiling reached (150 steps this turn). Send another "
                               "message to continue."),
              ErrorCategory::Budget, "budget.ceiling", "", "ceiling");
    }
    {
        check(classify_failure("Turn step budget exhausted (50 steps without completing a "
                               "todo). Send another message to continue."),
              ErrorCategory::Budget, "budget.steps", "", "budget");
    }
    {
        check(classify_failure(""), ErrorCategory::Unknown, "unknown", "", "empty");
    }

    // --- Config layer ---
    {
        check(classify_config_error(std::string("cannot open /boot/home/config/settings/haicode/")
                                    + kSecret),
              ErrorCategory::Config, "config.read_failed", "", "config cannot open");
    }
    {
        check(classify_config_error("/boot/home/config/settings/haicode/config.json is not valid "
                                    "JSON — refusing to overwrite it"),
              ErrorCategory::Config, "config.unparseable", "", "config unparseable");
    }
    {
        check(classify_config_error(std::string("the permissions in ") + kSecret
                                    + " conflict with the saved policy"),
              ErrorCategory::Config, "config.permissions", "", "config permissions");
    }
    {
        check(classify_config_error("empty config path"),
              ErrorCategory::Config, "config.no_path", "", "config empty path");
    }
    {
        check(classify_config_error("cannot determine the settings directory"),
              ErrorCategory::Config, "config.no_settings_dir", "", "config settings dir");
    }
    {
        check(classify_config_error(std::string("cannot create temp file in /boot/home/") + kSecret
                                    + ": Permission denied"),
              ErrorCategory::Config, "config.write_failed", "", "config write failure");
    }

    std::printf("test_error_report: OK\n");
    return 0;
}
