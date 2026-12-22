// Reported menu choices and their agreement with the actual request mapper.
#include "EffortMenu.h"
#include <haicode/model_capabilities.h>

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using haicode::ModelCapabilities;
using haicode_gui::effort_all_labels;
using haicode_gui::effort_label_to_value;
using haicode_gui::effort_menu_labels;
using haicode_gui::effort_value_to_label;
using haicode_gui::effective_effort_label;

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

    for (const auto& caps : {unknown, levels, onoff, nothink, both}) {
        for (const auto& label : all) {
            const auto requested = effort_label_to_value(label);
            auto mapped = haicode::llamacpp_map_effort("Hy3", requested,
                caps.effort_levels_reported, caps.effort_levels);
            const auto expected = mapped == "none" ? "Off" : effort_value_to_label(mapped);
            check(effective_effort_label(true, "Hy3", caps, requested) == expected,
                  "display agrees with the provider");
        }
    }
    check(effective_effort_label(true, "x", levels, "minimal") == "Default", "do not round up");
    check(effective_effort_label(true, "x", levels, "medium") == "Low", "round down");
    check(effective_effort_label(true, "x", levels, "max") == "High", "round down to High");
    check(effective_effort_label(true, "x", onoff, "high") == "Default", "do not turn On implicitly");
    check(effective_effort_label(true, "x", onoff, "on") == "On", "explicit On survives");
    check(effective_effort_label(false, "Hy3", unknown, "medium") == "Medium", "other providers unchanged");

    std::printf("All effort menu tests passed\n");
    return 0;
}
