#pragma once

#include <algorithm>
#include <vector>
#include <nlohmann/json.hpp>

inline bool is_prefix(const std::vector<nlohmann::json>& prefix,
                      const std::vector<nlohmann::json>& full) {
    return prefix.size() <= full.size() && std::equal(prefix.begin(), prefix.end(), full.begin());
}
