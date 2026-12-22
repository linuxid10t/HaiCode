#pragma once

#include <haicode/provider.h>

#include <string>
#include <vector>

namespace haicode_gui {

// The effort menu's rules, free of BMenu so they are unit-testable.
// The effective mark does not replace the saved request.

// The full item set in display order.
std::vector<std::string> effort_all_labels();

// A menu label ↔ the UI effort value the engine sends ("" = Default).
std::string effort_label_to_value(const std::string& label);
std::string effort_value_to_label(const std::string& value);

// The labels to show for a server's report:
//   - nothing reported (older build, offline, non-llama.cpp): the full set,
//     matching the engine's per-model heuristics;
//   - levels reported: exactly those, after Default/Off;
//   - levels reported but empty, and the template has an on/off thinking
//     switch: Default / Off / On — the only three settings that mean
//     anything to that template;
//   - levels reported but empty, no thinking switch: Default / Off (thinking
//     can't be raised, but "Off" is still a real instruction).
std::vector<std::string> effort_menu_labels(const haicode::ModelCapabilities& caps);

// The effective label; the caller keeps `requested` independently.
std::string effective_effort_label(bool llamacpp, const std::string& model,
                                   const haicode::ModelCapabilities& caps,
                                   const std::string& requested);

} // namespace haicode_gui
