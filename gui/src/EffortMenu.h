#pragma once

#include <haicode/provider.h>

#include <string>
#include <vector>

namespace haicode_gui {

// The effort menu's rules, free of BMenu so they are unit-testable.
//
// The menu offers "Default" (send nothing), "Off", "On" and up to six
// thinking levels. What it actually shows at any moment is decided by what
// the server said it honors — see effort_menu_labels() — and when the
// user's chosen setting is no longer offered, the mark moves to the nearest
// offered one (nearest_effort_label), never silently to Default.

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

// The label to mark when the chosen `wanted` is not among `labels`.
//
// Default NEVER substitutes for a lost setting. A vanished level lands on
// the nearest offered one: the highest offered level at or below it (less
// thinking — the direction the engine would have snapped anyway), and when
// nothing lower exists, the lowest offered level. "off" is never moved.
// Returns "" when `wanted` is Default, and "Off" when it was "off".
std::string nearest_effort_label(const std::vector<std::string>& labels,
                                 const std::string& wanted);

} // namespace haicode_gui
