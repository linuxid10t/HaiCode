// Failure presentation: every category/reason the classifier emits maps to
// a non-empty localized summary and action, the allowlisted detail is the
// only text rendered besides them, and the raw error — which may carry a
// credential, a token-bearing URL, or a command — never reaches the UI.

#include "ErrorPresenter.h"

#include <Application.h>

#include <haicode/error_report.h>

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

static int failures = 0;

#define CHECK(cond, what) do { \
    if (!(cond)) { \
        std::printf("FAIL %s:%d: %s (%s)\n", __FILE__, __LINE__, #cond, \
                    std::string(what).c_str()); \
        ++failures; \
    } \
} while (0)

static const char* kSecret = "SECRETKEY123";

static void check_no_secret(const std::string& text, const char* what) {
    CHECK(text.find(kSecret) == std::string::npos, what);
    CHECK(text.find("sk-ant") == std::string::npos, what);
    CHECK(text.find("https://") == std::string::npos, what);
    CHECK(text.find("curl") == std::string::npos, what);
}

// Every reason code classify_failure can produce.
static const char* kReasons[] = {
    "provider.auth", "provider.billing", "provider.not_found",
    "provider.rate_limited", "provider.transient", "provider.server_error",
    "provider.connection", "provider.overflow", "provider.invalid_request",
    "provider.http", "provider.error", "provider.empty_reply",
    "db.error",
    "config.no_provider", "config.read_failed", "config.unparseable",
    "config.permissions", "config.no_path", "config.no_settings_dir",
    "config.write_failed",
    "permission.denied", "budget.steps", "budget.ceiling",
    "internal.exception", "tool.unknown", "unknown",
};

int main() {
    BApplication app("application/x-vnd.haicode-test-errorpresenter");

    for (const char* reason : kReasons) {
        PresentedError e = present_failure("", reason, "");
        CHECK(!e.summary.empty() && !e.action.empty(),
              std::string("every reason needs wording: ") + reason);
        CHECK(e.text().find(reason) == std::string::npos,
              std::string("raw reason code must not be shown: ") + reason);
    }
    // An unlisted code falls back to the generic wording, not its raw text.
    {
        PresentedError e = present_failure("provider", "provider.from_the_future", "");
        CHECK(!e.summary.empty() && !e.action.empty(), "unknown code has wording");
        CHECK(e.text().find("from_the_future") == std::string::npos,
              "unknown code is not displayed verbatim");
    }

    // Detail: only the three allowlisted keys are rendered, humanized.
    {
        PresentedError e = present_failure("provider", "provider.auth",
                                           "status=401, type=invalid_api_key");
        CHECK(e.detail == "HTTP 401, invalid_api_key", "detail humanized: " + e.detail);
        CHECK(e.text().find("HTTP 401") != std::string::npos, "detail in text");
    }
    {
        PresentedError e = present_failure("provider", "provider.rate_limited",
                                           "status=529, type=overloaded_error, retry_after=8");
        CHECK(e.detail == "HTTP 529, overloaded_error, retry after 8 s",
              "retry-after humanized: " + e.detail);
    }
    {
        PresentedError e = present_failure("provider", "provider.connection", "");
        CHECK(e.detail.empty(), "no detail stays empty");
        CHECK(e.text().find("Details") == std::string::npos, "no Details label without detail");
    }
    // A key the classifier never emits is dropped even if something upstream
    // slipped it in.
    {
        PresentedError e = present_failure("provider", "provider.error",
            std::string("status=400, body=") + kSecret);
        CHECK(e.detail == "HTTP 400", "unknown detail keys dropped: " + e.detail);
        check_no_secret(e.text(), "detail filtering");
    }

    // End to end from raw failure strings: the raw text never reaches the
    // presented output.
    {
        const std::string raw = std::string("HTTP 401: {\"error\":{\"message\":\"Incorrect API key "
            "provided: sk-ant-api03-") + kSecret + " https://platform.example.test/keys\","
            "\"type\":\"invalid_request_error\",\"code\":\"invalid_api_key\"}}";
        haicode::ErrorReport r = haicode::classify_failure(raw, haicode::ErrorCategory::Provider);
        PresentedError e = present_failure(haicode::error_category_name(r.category),
                                           r.reason, r.detail);
        check_no_secret(e.text(), "http 401 raw");
        CHECK(e.summary.find("Authentication") == 0, "auth summary");
        CHECK(e.detail == "HTTP 401, invalid_api_key", "auth detail");
    }
    {
        const std::string raw = std::string("connection failed: Couldn't resolve host ") + kSecret;
        haicode::ErrorReport r = haicode::classify_failure(raw, haicode::ErrorCategory::Provider);
        PresentedError e = present_failure(haicode::error_category_name(r.category),
                                           r.reason, r.detail);
        check_no_secret(e.text(), "connection raw");
        CHECK(e.summary.find("Could not reach") == 0, "connection summary");
    }
    {
        const std::string raw = std::string("database error: step failed: ") + kSecret;
        haicode::ErrorReport r = haicode::classify_failure(raw);
        PresentedError e = present_failure(haicode::error_category_name(r.category),
                                           r.reason, r.detail);
        check_no_secret(e.text(), "database raw");
        CHECK(e.summary.find("database") != std::string::npos, "database summary");
    }
    {
        const std::string raw = std::string("HTTP 400: {\"error\":{\"message\":\"prompt is too long: ")
            + kSecret + "\",\"type\":\"invalid_request_error\"}}";
        haicode::ErrorReport r = haicode::classify_failure(raw, haicode::ErrorCategory::Provider);
        PresentedError e = present_failure(haicode::error_category_name(r.category),
                                           r.reason, r.detail);
        check_no_secret(e.text(), "overflow raw");
        CHECK(e.summary.find("context window") != std::string::npos, "overflow summary");
    }
    {
        const std::string raw = std::string("Totally novel failure mentioning ") + kSecret;
        haicode::ErrorReport r = haicode::classify_failure(raw, haicode::ErrorCategory::Provider);
        PresentedError e = present_failure(haicode::error_category_name(r.category),
                                           r.reason, r.detail);
        check_no_secret(e.text(), "novel raw");
        CHECK(!e.summary.empty() && !e.action.empty(), "novel failure has wording");
    }

    // Config-layer errors: the library's message (with paths) is classified,
    // not shown.
    {
        PresentedError e = present_config_error(
            std::string("cannot open /boot/home/config/settings/haicode/") + kSecret);
        check_no_secret(e.text(), "config read raw");
        CHECK(e.summary.find("could not be read") != std::string::npos, "config read summary");
    }
    {
        PresentedError e = present_config_error(
            "/boot/home/config/settings/haicode/config.json is not valid JSON — "
            "refusing to overwrite it");
        CHECK(e.summary.find("left unchanged") != std::string::npos, "unparseable summary");
    }
    {
        PresentedError e = present_config_error(std::string("cannot create temp file: ") + kSecret);
        check_no_secret(e.text(), "config write raw");
        CHECK(e.summary.find("could not be written") != std::string::npos, "config write summary");
    }

    if (failures == 0) std::printf("test_error_presenter: OK\n");
    return failures == 0 ? 0 : 1;
}
