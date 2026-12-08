#pragma once

#include <string>
#include <vector>

namespace plan_cleanup {

struct Preview {
    std::vector<std::string> paths;
    std::vector<std::string> errors;
};

struct Result {
    int deleted = 0;
    std::vector<std::string> errors;
};

Preview Scan(const std::vector<std::string>& projects);
Result Delete(const std::vector<std::string>& paths);

} // namespace plan_cleanup
