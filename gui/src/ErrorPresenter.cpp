#include "ErrorPresenter.h"

#include <Alert.h>
#include <Catalog.h>
#include <String.h>

#include <haicode/error_report.h>

#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "ErrorPresenter"

namespace {

struct Wording {
    const char* summary;
    const char* action;
};

// Every reason code haicode::classify_failure can emit. The default for an
// unlisted code is the generic "unknown" wording, so a new code is never
// shown as its raw identifier.
const Wording& wording_for(const std::string& category, const std::string& reason) {
    static const Wording kUnknown = {
        B_TRANSLATE("Something went wrong."),
        B_TRANSLATE("The conversation is saved. The terminal log has details.")
    };
    static const Wording kAuth = {
        B_TRANSLATE("Authentication with the provider failed."),
        B_TRANSLATE("Check the API key under Settings, Providers.")
    };
    static const Wording kBilling = {
        B_TRANSLATE("The provider reports a billing or quota problem."),
        B_TRANSLATE("Check the account's credit balance or quota with the provider.")
    };
    static const Wording kNotFound = {
        B_TRANSLATE("The provider does not know the requested model or endpoint."),
        B_TRANSLATE("Pick a listed model, or check the base URL under Settings, Providers.")
    };
    static const Wording kRateLimited = {
        B_TRANSLATE("The provider rate-limited this request."),
        B_TRANSLATE("Wait a moment and send the message again.")
    };
    static const Wording kTransient = {
        B_TRANSLATE("The provider is temporarily unavailable."),
        B_TRANSLATE("Send the message again in a moment.")
    };
    static const Wording kServerError = {
        B_TRANSLATE("The provider returned a server error."),
        B_TRANSLATE("Send the message again; if it persists, check the provider's status page.")
    };
    static const Wording kConnection = {
        B_TRANSLATE("Could not reach the provider."),
        B_TRANSLATE("Check the base URL and network, or that a local server is running.")
    };
    static const Wording kOverflow = {
        B_TRANSLATE("The conversation no longer fits in the model's context window."),
        B_TRANSLATE("Compact the context with /compact or start a new session.")
    };
    static const Wording kInvalidRequest = {
        B_TRANSLATE("The provider rejected the request."),
        B_TRANSLATE("Check the model and inference settings for this session.")
    };
    static const Wording kProviderError = {
        B_TRANSLATE("The provider reported an error."),
        B_TRANSLATE("Check the provider settings; the terminal log has details.")
    };
    static const Wording kInvalidResponse = {
        B_TRANSLATE("The server answered, but not with a usable model list."),
        B_TRANSLATE("Check that the base URL includes the API path (for example /v1), or enter the model id by hand.")
    };
    static const Wording kEmptyReply = {
        B_TRANSLATE("The model ended its turn without a reply."),
        B_TRANSLATE("Send the message again. If it keeps happening, set the reasoning effort to Off or start a new session.")
    };
    static const Wording kDatabase = {
        B_TRANSLATE("The session database rejected an operation."),
        B_TRANSLATE("Check free disk space and the permissions of the settings directory.")
    };
    static const Wording kNoProvider = {
        B_TRANSLATE("No provider is configured."),
        B_TRANSLATE("Add a provider under Settings, Providers.")
    };
    static const Wording kConfigRead = {
        B_TRANSLATE("The settings file could not be read."),
        B_TRANSLATE("Check that the settings directory exists and is readable.")
    };
    static const Wording kConfigUnparseable = {
        B_TRANSLATE("The settings file is not valid JSON and was left unchanged."),
        B_TRANSLATE("Fix the syntax error in config.json and try again.")
    };
    static const Wording kConfigPermissions = {
        B_TRANSLATE("The saved permission policy conflicts with the new one."),
        B_TRANSLATE("Review the Policies tab in the Permissions window.")
    };
    static const Wording kConfigLocation = {
        B_TRANSLATE("The settings location could not be determined."),
        B_TRANSLATE("Check that the home and settings directories exist.")
    };
    static const Wording kConfigSettingsDir = {
        B_TRANSLATE("The settings directory could not be created."),
        B_TRANSLATE("Check that the home directory is writable and the disk is not full.")
    };
    static const Wording kDatabaseOpen = {
        B_TRANSLATE("The session database could not be opened."),
        B_TRANSLATE("Check free disk space and the settings directory permissions. "
                    "If the file is damaged, restore it from a backup (see docs/sessions.md).")
    };
    static const Wording kConfigWrite = {
        B_TRANSLATE("The settings file could not be written."),
        B_TRANSLATE("Check free disk space and that the settings directory is writable.")
    };
    static const Wording kPermissionDenied = {
        B_TRANSLATE("Stopped: a tool call was denied."),
        B_TRANSLATE("Adjust the permission rules, or allow the call next time.")
    };
    static const Wording kBudgetSteps = {
        B_TRANSLATE("The turn stopped: the step budget was used up without completing a todo."),
        B_TRANSLATE("Send another message to continue.")
    };
    static const Wording kBudgetCeiling = {
        B_TRANSLATE("The turn stopped: the hard step ceiling was reached."),
        B_TRANSLATE("Send another message to continue.")
    };
    static const Wording kInternal = {
        B_TRANSLATE("An internal error interrupted the turn."),
        B_TRANSLATE("The conversation is saved; send the message again. The terminal log has details.")
    };
    static const Wording kTool = {
        B_TRANSLATE("A tool failed."),
        B_TRANSLATE("Check the tool's settings; the terminal log has details.")
    };
    static const Wording kExportDeleted = {
        B_TRANSLATE("The session no longer exists."),
        B_TRANSLATE("It was deleted while the export was running.")
    };
    static const Wording kExportWrite = {
        B_TRANSLATE("The export file could not be written."),
        B_TRANSLATE("Check that the destination folder is writable and the disk has space.")
    };

    if (reason == "provider.auth")                        return kAuth;
    if (reason == "provider.billing")                     return kBilling;
    if (reason == "provider.not_found")                   return kNotFound;
    if (reason == "provider.rate_limited")                return kRateLimited;
    if (reason == "provider.transient")                   return kTransient;
    if (reason == "provider.server_error")                return kServerError;
    if (reason == "provider.connection")                  return kConnection;
    if (reason == "provider.overflow")                    return kOverflow;
    if (reason == "provider.invalid_request"
        || reason == "provider.http")                     return kInvalidRequest;
    if (reason == "provider.invalid_response")            return kInvalidResponse;
    if (reason == "provider.empty_reply")                 return kEmptyReply;
    if (reason == "provider.error")                       return kProviderError;
    if (reason == "db.error")                             return kDatabase;
    if (reason == "db.open_failed")                       return kDatabaseOpen;
    if (reason == "config.no_provider")                   return kNoProvider;
    if (reason == "config.read_failed")                   return kConfigRead;
    if (reason == "config.unparseable")                   return kConfigUnparseable;
    if (reason == "config.permissions")                   return kConfigPermissions;
    if (reason == "config.no_path"
        || reason == "config.no_settings_dir")            return kConfigLocation;
    if (reason == "config.settings_dir")                  return kConfigSettingsDir;
    if (reason == "config.write_failed")                  return kConfigWrite;
    if (reason == "permission.denied")                    return kPermissionDenied;
    if (reason == "budget.steps")                         return kBudgetSteps;
    if (reason == "budget.ceiling")                       return kBudgetCeiling;
    if (reason == "internal.exception")                   return kInternal;
    if (category == "tool")                               return kTool;
    if (reason == "export.deleted")                       return kExportDeleted;
    if (reason == "export.write_failed")                  return kExportWrite;
    return kUnknown;
}

// "status=401, type=invalid_api_key, retry_after=8" → "HTTP 401,
// invalid_api_key, retry after 8 s". Only these three keys are produced by
// the classifier; anything else in the string is dropped.
std::string human_detail(const std::string& detail) {
    BString out;
    size_t pos = 0;
    while (pos < detail.size()) {
        size_t comma = detail.find(", ", pos);
        std::string item = detail.substr(pos, comma == std::string::npos
            ? std::string::npos : comma - pos);
        BString piece;
        if (item.rfind("status=", 0) == 0)
            piece << "HTTP " << item.c_str() + 7;
        else if (item.rfind("type=", 0) == 0)
            piece << item.c_str() + 5;
        else if (item.rfind("retry_after=", 0) == 0)
            piece << B_TRANSLATE("retry after ") << (item.c_str() + 12) << " s";
        if (piece.Length() > 0) {
            if (out.Length() > 0) out << ", ";
            out << piece;
        }
        if (comma == std::string::npos) break;
        pos = comma + 2;
    }
    return out.String();
}

} // namespace

std::string PresentedError::text() const
{
    std::string out = summary;
    if (!action.empty()) out += "\n" + action;
    if (!detail.empty())
        out += std::string("\n") + B_TRANSLATE("Details: ") + detail;
    return out;
}

PresentedError present_failure(const std::string& category,
                               const std::string& reason,
                               const std::string& detail)
{
    const Wording& w = wording_for(category, reason);
    PresentedError e;
    e.summary = w.summary;
    e.action = w.action;
    e.detail = human_detail(detail);
    return e;
}

PresentedError present_config_error(const std::string& library_error)
{
    const haicode::ErrorReport r = haicode::classify_config_error(library_error);
    return present_failure(haicode::error_category_name(r.category), r.reason, r.detail);
}

void show_error_alert(const char* title, const PresentedError& error)
{
    BAlert* alert = new BAlert(title, error.text().c_str(), B_TRANSLATE("OK"));
    alert->Go();
}
