#include "PlanCleanup.h"

#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <memory>
#include <set>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace plan_cleanup {
namespace {

namespace fs = std::filesystem;

bool IsPlanName(std::string_view name)
{
    return name.starts_with("plan_") && name.ends_with(".md");
}

std::string DescribeError(const fs::path& path, int error)
{
    return path.string() + ": " + std::strerror(error);
}

int OpenPlans(const fs::path& project)
{
    constexpr int flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC;
    int project_fd = open(project.c_str(), flags);
    if (project_fd < 0) return -1;
    int config_fd = openat(project_fd, ".haicode", flags | O_NOFOLLOW);
    int error = errno;
    close(project_fd);
    if (config_fd < 0) {
        errno = error;
        return -1;
    }
    int plans_fd = openat(config_fd, "plans", flags | O_NOFOLLOW);
    error = errno;
    close(config_fd);
    if (plans_fd < 0) errno = error;
    return plans_fd;
}

} // namespace

Preview Scan(const std::vector<std::string>& projects)
{
    Preview preview;
    std::set<std::string> paths;
    for (const std::string& project : std::set<std::string>(projects.begin(), projects.end())) {
        if (project.empty()) continue;
        const fs::path plans = fs::path(project) / ".haicode" / "plans";
        int fd = OpenPlans(project);
        if (fd < 0) {
            int error = errno;
            if (error != ENOENT) preview.errors.push_back(DescribeError(plans, error));
            continue;
        }
        std::unique_ptr<DIR, decltype(&closedir)> dir(fdopendir(fd), closedir);
        if (!dir) {
            int error = errno;
            close(fd);
            preview.errors.push_back(DescribeError(plans, error));
            continue;
        }

        for (;;) {
            errno = 0;
            const dirent* entry = readdir(dir.get());
            if (!entry) {
                if (errno != 0) preview.errors.push_back(DescribeError(plans, errno));
                break;
            }
            if (!IsPlanName(entry->d_name)) continue;
            struct stat info;
            if (fstatat(fd, entry->d_name, &info, AT_SYMLINK_NOFOLLOW) != 0) {
                int error = errno;
                preview.errors.push_back(DescribeError(plans / entry->d_name, error));
            } else if (S_ISREG(info.st_mode)) {
                paths.insert((plans / entry->d_name).string());
            }
        }
    }
    preview.paths.assign(paths.begin(), paths.end());
    return preview;
}

Result Delete(const std::vector<std::string>& paths)
{
    Result result;
    for (const fs::path path : paths) {
        const fs::path plans = path.parent_path();
        const fs::path config = plans.parent_path();
        const fs::path project = config.parent_path();
        const std::string name = path.filename().string();
        if (project.empty() || config.filename() != ".haicode"
            || plans.filename() != "plans" || !IsPlanName(name)) {
            result.errors.push_back(path.string() + ": Not a plan path.");
            continue;
        }
        int fd = OpenPlans(project);
        if (fd < 0) {
            result.errors.push_back(DescribeError(path, errno));
            continue;
        }
        struct stat info;
        const int status = fstatat(fd, name.c_str(), &info, AT_SYMLINK_NOFOLLOW);
        int error = errno;
        const bool regular = status == 0 && S_ISREG(info.st_mode);
        if (regular && unlinkat(fd, name.c_str(), 0) != 0) error = errno;
        else if (regular) error = 0;
        close(fd);
        if (status == 0 && !regular) {
            result.errors.push_back(path.string() + ": No longer a regular file.");
        } else if (error != 0) {
            result.errors.push_back(DescribeError(path, error));
        } else {
            ++result.deleted;
        }
    }
    return result;
}

} // namespace plan_cleanup
