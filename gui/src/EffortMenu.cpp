#include "EffortMenu.h"
#include <haicode/model_capabilities.h>

namespace haicode_gui {

namespace {
const char* const kLabels[] = {
    "Default", "Off", "On", "Minimal", "Low", "Medium", "High", "XHigh", "Max"
};
} // namespace

std::vector<std::string> effort_all_labels() {
    return {std::begin(kLabels), std::end(kLabels)};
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
    return "";
}

std::string effort_value_to_label(const std::string& value) {
    for (const char* lbl : kLabels) {
        if (effort_label_to_value(lbl) == value) return lbl;
    }
    return "Default";
}

std::vector<std::string> effort_menu_labels(const haicode::ModelCapabilities& caps) {
    if (!caps.effort_levels_reported) return effort_all_labels();
    std::vector<std::string> out = {"Default", "Off"};
    if (caps.effort_levels.empty() && caps.supports_thinking == 1) out.push_back("On");
    for (const auto& lvl : caps.effort_levels)
        out.push_back(effort_value_to_label(lvl));
    return out;
}

std::string effective_effort_label(bool llamacpp, const std::string& model,
                                   const haicode::ModelCapabilities& caps,
                                   const std::string& requested) {
    if (!llamacpp) return effort_value_to_label(requested);
    const auto mapped = haicode::llamacpp_map_effort(model, requested,
        caps.effort_levels_reported, caps.effort_levels);
    return mapped == "none" ? "Off" : effort_value_to_label(mapped);
}

} // namespace haicode_gui
