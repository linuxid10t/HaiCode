#include "PlanCleanup.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <system_error>

namespace fs = std::filesystem;

static void Check(bool ok, const char* what)
{
    if (!ok) throw std::runtime_error(what);
}

struct TempDirectory {
    fs::path path;

    TempDirectory()
    {
        char pattern[] = "/tmp/haicode_plan_cleanup_XXXXXX";
        Check(mkdtemp(pattern) != nullptr, "create temporary directory");
        path = pattern;
    }

    ~TempDirectory()
    {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
};

static void Write(const fs::path& path, const char* status = "active")
{
    std::ofstream out(path);
    out << "<!-- haicode-status: " << status << " -->\n";
    out.close();
    Check(out.good(), "write fixture file");
}

int main()
try {
    TempDirectory temp;
    const auto first = temp.path / "first";
    const auto second = temp.path / "second";
    const auto first_plans = first / ".haicode/plans";
    const auto second_plans = second / ".haicode/plans";
    fs::create_directories(first_plans);
    fs::create_directories(second_plans);

    const auto original = first_plans / "plan_original.md";
    const auto replaced = first_plans / "plan_replaced.md";
    const auto removed = first_plans / "plan_removed.md";
    const auto retired = second_plans / "plan_retired.md";
    const auto nonplan = first_plans / "notes.md";
    const auto nonmarkdown = first_plans / "plan_other.txt";
    const auto matching_dir = first_plans / "plan_directory.md";
    const auto matching_link = first_plans / "plan_link.md";
    Write(original);
    Write(replaced);
    Write(removed);
    Write(retired, "implemented");
    Write(nonplan);
    Write(nonmarkdown);
    fs::create_directory(matching_dir);
    fs::create_symlink(nonplan, matching_link);

    auto preview = plan_cleanup::Scan({first.string()});
    Check(preview.errors.empty(), "current project scans without errors");
    Check(preview.paths == std::vector<std::string>{original.string(), removed.string(),
                                                    replaced.string()},
          "preview lists only regular plans from the selected project");

    const auto empty = temp.path / "empty";
    fs::create_directory(empty);
    preview = plan_cleanup::Scan({empty.string()});
    Check(preview.paths.empty() && preview.errors.empty(), "missing plans directory is not an error");

    const auto blocked = temp.path / "blocked" / ".haicode/plans";
    fs::create_directories(blocked.parent_path());
    Write(blocked);
    const auto linked = temp.path / "linked" / ".haicode/plans";
    fs::create_directories(linked.parent_path());
    fs::create_directory_symlink(second_plans, linked);
    preview = plan_cleanup::Scan({second.string(), first.string(), first.string(), empty.string(),
                                  blocked.parent_path().parent_path().string(),
                                  linked.parent_path().parent_path().string()});
    Check(preview.paths == std::vector<std::string>{original.string(), removed.string(),
                                                    replaced.string(), retired.string()},
          "all-project preview deduplicates inputs and includes retired plans");
    Check(preview.errors.size() == 2
              && preview.errors[0].find(blocked.string()) != std::string::npos
              && preview.errors[1].find(linked.string()) != std::string::npos,
          "unscannable plans directories are reported with their paths");

    const auto new_plan = first_plans / "plan_new.md";
    Write(new_plan);
    Check(fs::remove(replaced) && fs::remove(removed), "remove two confirmed fixture files");
    fs::create_directory(replaced);
    const auto result = plan_cleanup::Delete(preview.paths);
    Check(result.deleted == 2 && !fs::exists(original) && !fs::exists(retired),
          "confirmed plans from both projects are deleted");
    Check(result.errors.size() == 2
              && result.errors[0].find(removed.string()) != std::string::npos
              && result.errors[1].find(replaced.string()) != std::string::npos,
          "missing or replaced confirmed paths are reported as failures");
    Check(fs::is_directory(replaced) && fs::is_directory(matching_dir) && fs::is_symlink(matching_link),
          "directories and symlinks are not deleted");
    Check(fs::exists(new_plan) && fs::exists(nonplan) && fs::exists(nonmarkdown),
          "files outside the confirmed preview are untouched");
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "plan cleanup check failed: %s\n", e.what());
    return 1;
}
