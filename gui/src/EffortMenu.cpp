#include "EffortMenu.h"

#include <algorithm>

namespace haicode_gui {

namespace {

const char* const kLabels[] = {
    "Default", "Off", "On", "Minimal", "Low", "Medium", "High", "XHigh", "Max"
};

// Thinking-intensity rank for "nearest setting" fallbacks. "on" sits between
// off and minimal: a real instruction (more thinking than off) but below
// every named level.
int rank_of(const std::string& v) {
    static const char* const kOrder[] =
        {"off", "on", "minimal", "low", "medium", "high", "xhigh", "max"};
    for (int i = 0; i < 8; ++i)
        if (v == kOrder[i]) return i;
    return -1;
}

} // namespace

std::vector<std::string> effort_all_labels() {
    std::vector<std::string> out;
    for (const char* lbl : kLabels) out.push_back(lbl);
    return out;
}

std::string effort_label_to_value(const std::string& label) {
    if (label == "Off")     return "off";
    if (label == "On")      return "on";
    if (label == "Minimal") return "minimal";
    if (label == "Low")     return "low";
    if (label == "Medium")  return "medium";
    if (label == "High")    return "high";
    if (label == "XHigh")   return "xhigh";
    if (label == "Max")     return "max";
    return "";   // Default
}

std::string effort_value_to_label(const std::string& value) {
    for (const char* lbl : kLabels) {
        // "" maps to Default specifically, not to the first label that
        // happens to round-trip through an empty value.
        if (effort_label_to_value(lbl) == value
                && (!value.empty() || lbl[0] == 'D'))
            return lbl;
    }
    return "Default";
}

std::vector<std::string> effort_menu_labels(const haicode::ModelCapabilities& caps) {
    std::vector<std::string> out = {"Default", "Off"};
    if (!caps.effort_levels_reported) {
        for (const char* lbl : kLabels) {
            std::string s = lbl;
            if (s != "Default" && s != "Off") out.push_back(s);
        }
        return out;
    }
    if (caps.effort_levels.empty()) {
        if (caps.supports_thinking == 1) out.push_back("On");
        return out;
    }
    for (const auto& lvl : caps.effort_levels)
        out.push_back(effort_value_to_label(lvl));
    return out;
}

std::string nearest_effort_label(const std::vector<std::string>& labels,
                                 const std::string& wanted) {
    if (wanted.empty()) return "";
    if (wanted == "off") return "Off";

    const int want = rank_of(wanted);
    std::string best;
    int best_rank = -1;
    // First pass: the highest offered level at or below the request.
    for (const auto& lbl : labels) {
        std::string v = effort_label_to_value(lbl);
        if (v.empty() || v == "off") continue;
        int r = rank_of(v);
        if (r < 0 || r > want) continue;
        if (r > best_rank) { best_rank = r; best = v; }
    }
    // Nothing at or below it: the lowest offered level is the closest real
    // setting. Default would silently mean "send nothing", which is not
    // what the user chose.
    if (best.empty()) {
        for (const auto& lbl : labels) {
            std::string v = effort_label_to_value(lbl);
            if (v.empty() || v == "off") continue;
            int r = rank_of(v);
            if (r >= 0 && (best.empty() || r < rank_of(best))) best = v;
        }
    }
    return best.empty() ? "" : effort_value_to_label(best);
}

} // namespace haicode_gui
