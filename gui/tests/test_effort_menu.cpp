// Effort menu rules (gui/src/EffortMenu.cpp): the labels a server's report
// shows, and the nearest-setting fallback for a choice that is no longer
// offered. Default must never silently take the place of another setting.
#include "EffortMenu.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using haicode::ModelCapabilities;
using haicode_gui::effort_all_labels;
using haicode_gui::effort_label_to_value;
using haicode_gui::effort_menu_labels;
using haicode_gui::effort_value_to_label;
using haicode_gui::nearest_effort_label;

typedef std::vector<std::string> L;

static void check_at(bool value, int line, const char* what)
{
    if (!value) {
        std::fprintf(stderr, "effort menu check failed at line %d: %s\n", line, what);
        std::exit(1);
    }
}

#define check(value, what) check_at(value, __LINE__, what)

int main()
{
    // ---- label ↔ value -------------------------------------------------
    check(effort_label_to_value("Default") == "", "Default → \"\"");
    check(effort_label_to_value("Off") == "off", "Off → off");
    check(effort_label_to_value("On") == "on", "On → on");
    check(effort_label_to_value("XHigh") == "xhigh", "XHigh → xhigh");
    check(effort_value_to_label("") == "Default", "\"\" → Default specifically");
    check(effort_value_to_label("on") == "On", "on → On");
    check(effort_value_to_label("max") == "Max", "max → Max");
    check(effort_value_to_label("bogus") == "Default", "unknown → Default");
    L all = effort_all_labels();
    check(all == L({"Default", "Off", "On", "Minimal", "Low", "Medium", "High", "XHigh", "Max"}),
          "full set in display order");

    // ---- what a report shows ---------------------------------------------
    ModelCapabilities unknown;    // nothing reported
    check(effort_menu_labels(unknown) == all,
          "unknown report shows the full set (matches the engine's heuristics)");

    ModelCapabilities levels;
    levels.effort_levels_reported = true;
    levels.effort_levels = {"low", "high"};
    check(effort_menu_labels(levels) == L({"Default", "Off", "Low", "High"}),
          "reported levels: exactly those, after Default/Off");

    // A template whose only control is a thinking switch.
    ModelCapabilities onoff;
    onoff.effort_levels_reported = true;
    onoff.supports_thinking = 1;
    check(effort_menu_labels(onoff) == L({"Default", "Off", "On"}),
          "no levels + thinking switch → Default/Off/On");

    // Reported no levels, and no switch detected: just the two that always
    // apply. Thinking can't be raised, but Off is still a real instruction.
    ModelCapabilities nothink;
    nothink.effort_levels_reported = true;
    nothink.supports_thinking = 0;
    check(effort_menu_labels(nothink) == L({"Default", "Off"}),
          "no levels, no switch → Default/Off");

    // Thinking switch detected but levels exist: On is not added, the
    // levels already say how to turn thinking up.
    ModelCapabilities both;
    both.effort_levels_reported = true;
    both.supports_thinking = 1;
    both.effort_levels = {"high"};
    check(effort_menu_labels(both) == L({"Default", "Off", "High"}),
          "levels present: no On even with a switch");

    // ---- nearest setting: Default never substitutes ----------------------
    check(nearest_effort_label(L({"Default", "Off"}), "") == "",
          "Default stays Default");
    check(nearest_effort_label(L({"Default", "Off"}), "off") == "Off",
          "Off is never moved");

    // A vanished level steps DOWN to the nearest offered one.
    check(nearest_effort_label(L({"Default", "Off", "Low", "High"}), "medium") == "Low",
          "medium on {low,high} → low (down, never up to high)");
    check(nearest_effort_label(L({"Default", "Off", "Low", "High"}), "max") == "High",
          "max on {low,high} → high");
    check(nearest_effort_label(L({"Default", "Off", "High"}), "xhigh") == "High",
          "xhigh on {high} → high");
    check(nearest_effort_label(L({"Default", "Off", "Medium", "High"}), "high") == "High",
          "an offered level is itself (exact)");

    // Nothing at or below: the LOWEST offered level, not Default. The user
    // asked for thinking; "Default" would silently send nothing.
    check(nearest_effort_label(L({"Default", "Off", "High"}), "minimal") == "High",
          "minimal on {high} → high (never Default)");
    check(nearest_effort_label(L({"Default", "Off", "Medium", "Max"}), "low") == "Medium",
          "low on {medium,max} → medium (the lowest offered)");

    // "On" vanishing from an on/off template that gained levels: the lowest
    // real level is the closest instruction, never Default.
    check(nearest_effort_label(L({"Default", "Off", "Low", "High"}), "on") == "Low",
          "on on {low,high} → low");
    // "On" is offered on a switch template: a vanished level becomes On
    // only if nothing else is offered — which is the right floor there.
    check(nearest_effort_label(L({"Default", "Off", "On"}), "max") == "On",
          "max on an on/off template → On (the only thinking setting left)");
    check(nearest_effort_label(L({"Default", "Off", "On"}), "minimal") == "On",
          "minimal on an on/off template → On");

    // A template with nothing but Default/Off: nothing to fall to. Caller
    // keeps Default as the only valid radio state — it did not REPLACE a
    // setting, there was no setting to keep.
    check(nearest_effort_label(L({"Default", "Off"}), "high") == "",
          "nothing offered: no nearest (caller keeps Default)");

    std::printf("All effort menu tests passed\n");
    return 0;
}
