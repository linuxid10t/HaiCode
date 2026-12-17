#pragma once

#include <string>

// Localized, secret-free rendering of a failure. Built only from the
// category / reason / detail that haicode::classify_failure produces —
// never from the raw error text, which can carry response bodies or echoed
// credentials.
struct PresentedError {
    std::string summary;  // one line: what happened
    std::string action;   // one line: what the user can do next
    std::string detail;   // human-readable allowlisted fields, may be empty

    // summary + action (+ detail), each on its own line.
    std::string text() const;
};

// Maps a StepFailed's "category"/"reason"/"detail" message fields to
// localized text. Unknown codes fall back to a generic message.
PresentedError present_failure(const std::string& category,
                               const std::string& reason,
                               const std::string& detail);

// Config-layer failures: classifies the library's error text (which is
// never displayed) and presents it.
PresentedError present_config_error(const std::string& library_error);

// Modal alert showing a presented error under `title`.
void show_error_alert(const char* title, const PresentedError& error);
