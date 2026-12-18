#include <haicode/tool.h>
#include <haicode/util.h>
#include <haicode/subprocess.h>
#include <haicode/config.h>
#include <haicode/default_prompt.h>
#include <haicode/tool_output.h>
#include <cstdio>
#include <cstring>
#include <cerrno>
#include <ctime>
#include <algorithm>
#include <array>
#include <memory>
#include <stdexcept>
#include <fstream>
#include <sstream>
#include <regex>
#include <set>
#include <map>
#include <mutex>
#include <unistd.h>
#include <fcntl.h>
#include <glob.h>
#include <fnmatch.h>
#include <dirent.h>
#include <sys/wait.h>
#include <FindDirectory.h>
#include <Path.h>
#include <sys/stat.h>
#include <csignal>

namespace haicode {

// Defined in web_tools.cpp — registered through register_builtin_tools.
void register_web_tools(ToolRegistry& registry);

// How much the text tools collect before they stop reading. Enough that the
// saved file (tool_output.h) is complete for any bounded command; the shared
// cut step in ToolRegistry::execute brings the model's copy under the
// configured limits, and past this cap the collected text carries kCollectCut
// so the saved file itself says it is incomplete.
static const size_t MAX_OUTPUT = kToolCollectCap;
static const char kCollectCut[] = "\n[collection stopped at 1 MiB — this output is incomplete; narrow the command]";

// Append the collection-cap note to `output` when the producer flagged an
// overflow (run_subprocess's `truncated`). The shared cut step saves the
// result with the note in place.
static void mark_collected_cut(std::string& output, bool truncated) {
    if (truncated) output += kCollectCut;
}

// Single-quote a string for safe shell embedding: 'value' with ' → '\''
static std::string sq(const std::string& s) {
    std::string r = "'";
    for (char c : s) {
        if (c == '\'') r += "'\\''";
        else r += c;
    }
    r += "'";
    return r;
}

// Resolve `path` against `working_dir` when relative. Empty path stays empty.
static std::string resolve_path(const std::string& path, const std::string& working_dir) {
    if (path.empty()) return path;
    if (path[0] == '/') return path;
    std::string base = working_dir;
    while (!base.empty() && base.back() == '/') base.pop_back();
    return (base.empty() ? "." : base) + "/" + path;
}

// Build an error string for a missing/empty required field. If `input` is an
// empty object, the most likely cause is lost streaming arguments — say so
// so the model retries rather than guessing what it did wrong.
static std::string missing_field(const std::string& tool, const std::string& field,
                                 const nlohmann::json& input) {
    std::string err = tool + ": missing or empty '" + field + "'.";
    if (input.is_object() && input.empty())
        err += " Input is empty — the tool arguments were likely lost in streaming. Retry the tool call.";
    else
        err += " Received input: " + input.dump();
    return err;
}

// ---- symbols tool helpers ----

static const std::set<std::string> g_source_exts = {
    ".cpp", ".cc", ".cxx", ".c", ".h", ".hpp", ".hxx", ".hh"
};

static bool has_source_ext(const std::string& path) {
    size_t dot = path.rfind('.');
    if (dot == std::string::npos) return false;
    std::string ext = path.substr(dot);
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
    return g_source_exts.count(ext) != 0;
}

// Recursively collect source files under `root`. If `include_glob` is non-empty
// it overrides the extension filter via fnmatch. Skips paths containing /build/
// or /.git/. Uses opendir/readdir (same primitive as the rest of the file).
static void walk_source_files(const std::string& root,
                              const std::string& include_glob,
                              std::vector<std::string>& out) {
    struct stat rst{};
    if (stat(root.c_str(), &rst) != 0) return;
    // Single-file root: accept it directly (extension/glob filtered).
    if (S_ISREG(rst.st_mode)) {
        std::string base = root;
        size_t slash = base.rfind('/');
        std::string name = (slash == std::string::npos) ? base : base.substr(slash + 1);
        if (!include_glob.empty()) {
            if (fnmatch(include_glob.c_str(), name.c_str(), 0) != 0) return;
        } else if (!has_source_ext(name)) {
            return;
        }
        out.push_back(root);
        return;
    }
    DIR* dir = opendir(root.c_str());
    if (!dir) return;
    struct dirent* ent;
    std::vector<std::string> entries;
    while ((ent = readdir(dir)) != nullptr) {
        std::string n = ent->d_name;
        if (n == "." || n == "..") continue;
        entries.push_back(n);
    }
    closedir(dir);
    std::sort(entries.begin(), entries.end());
    for (const std::string& n : entries) {
        std::string full = root;
        if (full.back() != '/') full += '/';
        full += n;
        struct stat st{};
        if (stat(full.c_str(), &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            // Skip build dirs and version control
            if (n == "build" || n == ".git") continue;
            if (full.find("/build/") != std::string::npos) continue;
            if (full.find("/.git/") != std::string::npos) continue;
            walk_source_files(full, include_glob, out);
        } else if (S_ISREG(st.st_mode)) {
            if (!include_glob.empty()) {
                if (fnmatch(include_glob.c_str(), n.c_str(), 0) != 0) continue;
            } else if (!has_source_ext(n)) {
                continue;
            }
            out.push_back(full);
        }
    }
}

// Tokenizer state that persists across lines (block comments / strings can
// span multiple lines).
struct TokenizerState {
    bool in_block_comment = false;
    bool in_string = false;
};

// Return the CODE-only substring of `line` — comments and string/char literals
// are blanked out (replaced with spaces so column offsets are preserved). The
// `state` struct carries block-comment / string state across lines.
static std::string strip_non_code(const std::string& line, TokenizerState& state) {
    std::string out = line;
    for (size_t i = 0; i < out.size(); i++) {
        if (state.in_block_comment) {
            if (i + 1 < out.size() && out[i] == '*' && out[i + 1] == '/') {
                out[i] = ' ';
                out[i + 1] = ' ';
                state.in_block_comment = false;
                i++;  // skip the '/'
            } else {
                out[i] = ' ';
            }
            continue;
        }
        if (state.in_string) {
            if (out[i] == '\\' && i + 1 < out.size()) {
                // escape: blank both chars
                out[i] = ' ';
                out[i + 1] = ' ';
                i++;
                continue;
            }
            if (out[i] == '"') {
                out[i] = ' ';
                state.in_string = false;
            } else {
                out[i] = ' ';
            }
            continue;
        }
        // Not in block comment or string.
        if (out[i] == '/' && i + 1 < out.size() && out[i + 1] == '/') {
            // line comment — blank to EOL
            for (size_t j = i; j < out.size(); j++) out[j] = ' ';
            return out;
        }
        if (out[i] == '/' && i + 1 < out.size() && out[i + 1] == '*') {
            out[i] = ' ';
            out[i + 1] = ' ';
            state.in_block_comment = true;
            i++;
            continue;
        }
        if (out[i] == '"') {
            out[i] = ' ';
            state.in_string = true;
            continue;
        }
        if (out[i] == '\'') {
            // char literal — blank until closing unescaped quote
            out[i] = ' ';
            size_t j = i + 1;
            while (j < out.size()) {
                if (out[j] == '\\' && j + 1 < out.size()) {
                    out[j] = ' ';
                    out[j + 1] = ' ';
                    j += 2;
                    continue;
                }
                if (out[j] == '\'') {
                    out[j] = ' ';
                    break;
                }
                out[j] = ' ';
                j++;
            }
            i = j;
            continue;
        }
    }
    return out;
}

// ---- BashTool ----

class BashTool : public Tool {
public:
    std::string name() const override { return "bash"; }
    bool truncates_output() const override { return true; }
    std::string description() const override {
        return "Execute a bash command and return its output. "
               "Use for running code, file operations, git, etc.";
    }
    nlohmann::json input_schema() const override {
        return {
            {"type", "object"},
            {"properties", {
                {"command", {{"type", "string"}, {"description", "The bash command to run. Runs from the project directory. stderr is merged into stdout. Output over the per-result limits is cut from the middle (start and end kept) with the full output saved to a file named in a cut note."}}},
                {"timeout", {{"type", "integer"}, {"description", "Timeout in seconds (default 30, clamped to 600). Run-interruption cancels the command."}}}
            }},
            {"required", nlohmann::json::array({"command"})}
        };
    }
    std::string resource(const nlohmann::json& input, const ToolContext& ctx) const override {
        (void)ctx;
        return input.value("command", "");
    }

    ToolResult execute(const nlohmann::json& input, const ToolContext& ctx) override {
        std::string command = input.value("command", "");
        if (command.empty())
            return {false, "", missing_field("bash", "command", input)};

        // Clamp the model-supplied timeout: sane floor, hard 600 s ceiling.
        int timeout_sec = input.value("timeout", 30);
        if (timeout_sec <= 0) timeout_sec = 30;
        if (timeout_sec > 600) timeout_sec = 600;

        util::SubprocessResult r = util::run_subprocess(
            "{ " + command + "; }", ctx.working_dir, timeout_sec, ctx.interrupt,
            {}, kToolCollectCap);

        if (r.interrupted)
            return {false, r.output, "Command interrupted"};
        if (r.timed_out)
            return {false, r.output,
                    "Command timed out after " + std::to_string(timeout_sec) + "s"};
        mark_collected_cut(r.output, r.truncated);
        return {r.exit_code == 0, r.output,
                r.exit_code != 0 ? "Exit code: " + std::to_string(r.exit_code) : ""};
    }
};

// ---- ReadTool ----

static bool is_binary(FILE* f) {
    char buf[8192];
    size_t n = fread(buf, 1, sizeof(buf), f);
    for (size_t i = 0; i < n; i++) {
        if (buf[i] == '\0') return true;
    }
    rewind(f);
    return false;
}

// Lines longer than this are shortened with an explicit marker so one
// minified or data-bearing line can't spend the whole page budget.
static const size_t kReadMaxLineChars = 2000;

class ReadTool : public Tool {
public:
    std::string name() const override { return "read"; }
    std::string description() const override {
        return "Read a file's contents. Optionally specify line range with offset (1-based start line) and limit (line count). "
               "Long output is paged: when it stops early a note gives the next offset to continue from.";
    }
    nlohmann::json input_schema() const override {
        return {
            {"type", "object"},
            {"properties", {
                {"path",   {{"type", "string"}, {"description", "File path to read. Absolute, or relative to the project directory."}}},
                {"offset", {{"type", "integer"}, {"description", "First line to read, 1-based. Default 1 (start of file). Use this to skip into a file you've already partially read."}}},
                {"limit",  {{"type", "integer"}, {"description", "Maximum number of lines to read. Default (and cap): 2000 lines. The result also stays under the per-result byte limit; when it stops early a note gives the next offset."}}}
            }},
            {"required", nlohmann::json::array({"path"})}
        };
    }
    std::string required_permission() const override { return "read"; }
    std::string resource(const nlohmann::json& input, const ToolContext& ctx) const override {
        std::string path = input.value("path", "");
        return path.empty() ? ctx.working_dir : resolve_path(path, ctx.working_dir);
    }

    ToolResult execute(const nlohmann::json& input, const ToolContext& ctx) override {
        std::string path = input.value("path", "");
        if (path.empty())
            return {false, "", missing_field("read", "path", input)};

        // Resolve relative paths
        if (path[0] != '/') {
            std::string base = ctx.working_dir;
            while (!base.empty() && base.back() == '/') base.pop_back();
            path = (base.empty() ? "." : base) + "/" + path;
        }

        const ToolOutputLimits limits = tool_output_limits(ctx.config);
        // Page size: the model's `limit`, clamped to max_lines. No limit =
        // max_lines (the file is read in pages, never whole).
        int offset = input.value("offset", 1);
        int limit  = input.value("limit", limits.max_lines);
        if (offset < 1) offset = 1;
        if (limit <= 0 || limit > limits.max_lines) limit = limits.max_lines;

        // O_NOFOLLOW closes the gate→open TOCTOU race for the final path
        // component: a symlink swapped in after the gate check fails the
        // open instead of leaking the target. On ELOOP (the caller pointed
        // at a symlink), re-verify the resolved target against the same
        // always-readable policy and open that; otherwise the read stays
        // gated.
        int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0 && errno == ELOOP) {
            char resolved[8192];
            if (realpath(path.c_str(), resolved)
                    && path_is_always_readable(resolved, ctx.working_dir)) {
                fd = ::open(resolved, O_RDONLY | O_CLOEXEC);
            } else {
                return {false, "",
                        "Cannot read through symlink: " + path};
            }
        }
        if (fd < 0)
            return {false, "", "Cannot open file: " + path + ": " + strerror(errno)};

        // fdopen takes ownership of fd; fclose closes both.
        FILE* f = fdopen(fd, "rb");
        if (!f) {
            ::close(fd);
            return {false, "", "Cannot open file: " + path};
        }

        if (is_binary(f)) {
            fclose(f);
            return {false, "", "Binary file, cannot display: " + path};
        }

        // STREAM the file in one pass; memory stays bounded by the page,
        // never the file (a multi-MiB log or generated source used to be
        // read whole, and offsets past the first 1 MiB were unreachable).
        // Lines before `offset` are skipped; the page is kept under
        // `limit`, the page byte budget, and the per-line cap; the rest is
        // only counted, for the continuation note's total.
        const size_t page_budget = limits.max_bytes > 256
            ? limits.max_bytes - 256 : limits.max_bytes / 2;
        std::string output;
        int lineno = 0;        // current line, 1-based
        int printed = 0;
        int last = offset - 1;
        bool page_full = false;
        const size_t keep = kReadMaxLineChars;

        // Read one line: its first `keep` bytes in `line`, its full byte
        // length in `len`. Returns false at EOF with nothing read.
        auto read_line = [&](std::string& line, size_t& len) -> bool {
            line.clear();
            len = 0;
            int c = fgetc(f);
            if (c == EOF) return false;
            for (; c != EOF && c != '\n'; c = fgetc(f)) {
                ++len;
                if (line.size() < keep) line += static_cast<char>(c);
            }
            return true;
        };
        {
            std::string line;
            size_t len = 0;
            while (read_line(line, len)) {
                ++lineno;
                if (lineno < offset || page_full) continue;
                std::string shown = line;
                if (len > keep)
                    shown += " [" + std::to_string(len - shown.size())
                          + " more characters on this line]";
                std::string rendered = std::to_string(lineno) + "\t" + shown + "\n";
                if (printed > 0 && output.size() + rendered.size() > page_budget) {
                    // This line starts the next page; it still counts.
                    page_full = true;
                    continue;
                }
                output += rendered;
                ++printed;
                last = lineno;
                if (printed >= limit) page_full = true;
            }
        }
        fclose(f);
        const int total = lineno;
        if (printed > 0 && last < total) {
            if (!output.empty() && output.back() != '\n') output += '\n';
            output += "[showing lines " + std::to_string(offset) + "\xE2\x80\x93"
                    + std::to_string(last) + " of " + std::to_string(total)
                    + "; continue with offset=" + std::to_string(last + 1) + "]\n";
        }
        if (output.empty() && !(total == 0 && offset == 1))
            output = "[no lines at offset " + std::to_string(offset) + " of "
                    + std::to_string(total) + "]\n";
        return {true, output, ""};
    }
};

// ---- WriteTool ----

static bool make_parent_dirs(const std::string& path) {
    size_t pos = path.rfind('/');
    if (pos == std::string::npos || pos == 0) return true;
    std::string dir = path.substr(0, pos);

    // Walk the path and create each missing component
    for (size_t i = 1; i <= dir.size(); i++) {
        if (i == dir.size() || dir[i] == '/') {
            std::string component = dir.substr(0, i);
            struct stat st{};
            if (stat(component.c_str(), &st) != 0) {
                if (mkdir(component.c_str(), 0755) != 0 && errno != EEXIST)
                    return false;
            }
        }
    }
    return true;
}

class WriteTool : public Tool {
public:
    std::string name() const override { return "write"; }
    std::string description() const override {
        return "Write content to a file, creating or overwriting it. Parent directories are created automatically.";
    }
    nlohmann::json input_schema() const override {
        return {
            {"type", "object"},
            {"properties", {
                {"path",    {{"type", "string"}, {"description", "File to write. Absolute, or relative to the project directory. Missing parent directories are created. Overwrites the existing file entirely."}}},
                {"content", {{"type", "string"}, {"description", "Full new contents of the file. The entire file becomes this string."}}}
            }},
            {"required", nlohmann::json::array({"path", "content"})}
        };
    }
    std::string required_permission() const override { return "write"; }
    std::string resource(const nlohmann::json& input, const ToolContext& ctx) const override {
        std::string path = input.value("path", "");
        return path.empty() ? ctx.working_dir : resolve_path(path, ctx.working_dir);
    }

    ToolResult execute(const nlohmann::json& input, const ToolContext& ctx) override {
        std::string path = input.value("path", "");
        if (path.empty())
            return {false, "", missing_field("write", "path", input)};
        // `content` must be present and a string. A missing key must NOT
        // default to "" — that would empty the target file. An explicitly
        // empty string stays legal (writing an empty file).
        if (!input.contains("content") || !input["content"].is_string())
            return {false, "", missing_field("write", "content", input)};
        std::string content = input["content"].get<std::string>();

        // Resolve relative paths
        if (path[0] != '/') {
            std::string base = ctx.working_dir;
            while (!base.empty() && base.back() == '/') base.pop_back();
            path = (base.empty() ? "." : base) + "/" + path;
        }

        if (!make_parent_dirs(path))
            return {false, "", "Cannot create parent directories for: " + path + ": " + strerror(errno)};

        std::string err = util::atomic_write_file(path, content);
        if (!err.empty())
            return {false, "", err};

        return {true, "Written " + std::to_string(content.size()) + " bytes to " + path, ""};
    }
};

// ---- GlobTool ----

// Recursive ("globstar") expansion for patterns with a `**` segment, which
// POSIX glob() reads as a plain `*` — `src/**/*.cpp` silently matched only
// src/<one dir>/*.cpp. A whole `**` segment matches zero or more directories
// (bash globstar semantics); `**` inside a segment stays a plain `*`.
// Like glob(): leading dots must be matched explicitly (FNM_PERIOD), and `**`
// never enters hidden directories (keeps recursion out of .git). Below the
// pattern's literal prefix NO segment descends through a symlinked
// directory: the permission gate resolves only that prefix (glob_base_dir),
// so following a deeper link could read outside the checked tree — and
// skipping links also rules out link loops.
// Results are sorted and unique. Stops at kGlobMaxVisits directory entries
// (`*stopped` set) so `/**/x` can't walk the whole volume.
static const size_t kGlobMaxVisits = 200000;

namespace {
struct GlobstarWalk {
    std::vector<std::string> segs;
    std::set<std::string> out;
    size_t visits = 0;
    bool stopped = false;
    const std::atomic<bool>* interrupt = nullptr;

    static std::string join(const std::string& dir, const std::string& name) {
        if (dir == "/") return "/" + name;
        return dir + "/" + name;
    }
    static bool has_magic(const std::string& seg) {
        return seg.find_first_of("*?[\\") != std::string::npos;
    }
    // Following symlinks: only for the start directory (the literal prefix
    // the gate already resolved).
    static bool is_dir(const std::string& path) {
        struct stat st;
        return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
    }
    // A real (non-symlink) directory: the only kind the walk descends into.
    static bool is_real_dir(const std::string& path) {
        struct stat st;
        return ::lstat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
    }
    bool halted() {
        if (interrupt && interrupt->load()) stopped = true;
        return stopped;
    }
    // Directory entries minus . and .., counted against the visit budget.
    std::vector<std::string> list(const std::string& dir) {
        std::vector<std::string> names;
        DIR* d = opendir(dir.c_str());
        if (!d) return names;
        struct dirent* ent;
        while ((ent = readdir(d)) != nullptr) {
            if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
                continue;
            if (++visits > kGlobMaxVisits) { stopped = true; break; }
            names.push_back(ent->d_name);
        }
        closedir(d);
        return names;
    }

    void walk(const std::string& dir, size_t i) {
        if (halted()) return;
        const std::string& seg = segs[i];
        const bool last = i + 1 == segs.size();
        if (seg == "**") {
            // Zero directories: the rest of the pattern applies right here.
            // A trailing `**` matches everything below `dir` instead.
            if (!last) walk(dir, i + 1);
            for (const auto& name : list(dir)) {
                if (halted()) return;
                if (name[0] == '.') continue;
                std::string path = join(dir, name);
                if (last) out.insert(path);
                if (is_real_dir(path)) walk(path, i);  // one more directory
            }
            return;
        }
        if (!has_magic(seg)) {
            std::string path = join(dir, seg);
            struct stat st;
            if (::lstat(path.c_str(), &st) != 0) return;
            if (last) out.insert(path);
            else if (is_real_dir(path)) walk(path, i + 1);
            return;
        }
        for (const auto& name : list(dir)) {
            if (halted()) return;
            if (fnmatch(seg.c_str(), name.c_str(), FNM_PERIOD) != 0) continue;
            std::string path = join(dir, name);
            if (last) out.insert(path);
            else if (is_real_dir(path)) walk(path, i + 1);
        }
    }
};
}  // namespace

static bool pattern_has_globstar(const std::string& pattern) {
    size_t pos = 0;
    while ((pos = pattern.find("**", pos)) != std::string::npos) {
        bool starts = pos == 0 || pattern[pos - 1] == '/';
        bool ends = pos + 2 == pattern.size() || pattern[pos + 2] == '/';
        if (starts && ends) return true;
        pos += 2;
    }
    return false;
}

// Expand `full_pattern` (absolute, or relative to the cwd) with globstar
// semantics. The leading run of wildcard-free segments is the start
// directory; the walk matches the rest.
static std::vector<std::string> globstar_expand(const std::string& full_pattern,
                                                const std::atomic<bool>* interrupt,
                                                bool* stopped) {
    GlobstarWalk w;
    w.interrupt = interrupt;
    std::string root = full_pattern[0] == '/' ? "/" : "";
    std::vector<std::string> segs;
    size_t pos = 0;
    while (pos <= full_pattern.size()) {
        size_t slash = full_pattern.find('/', pos);
        if (slash == std::string::npos) slash = full_pattern.size();
        std::string seg = full_pattern.substr(pos, slash - pos);
        if (!seg.empty()) segs.push_back(seg);
        pos = slash + 1;
    }
    // Collapse `**/**` runs — same match set, exponentially less walking.
    for (const auto& seg : segs) {
        if (seg == "**" && !w.segs.empty() && w.segs.back() == "**") continue;
        w.segs.push_back(seg);
    }
    size_t first_magic = 0;
    while (first_magic < w.segs.size()
           && !GlobstarWalk::has_magic(w.segs[first_magic]))
        ++first_magic;
    std::string start = root;
    for (size_t i = 0; i < first_magic; ++i)
        start = start.empty() ? w.segs[i] : GlobstarWalk::join(start, w.segs[i]);
    if (start.empty()) start = ".";
    w.segs.erase(w.segs.begin(), w.segs.begin() + first_magic);
    if (!w.segs.empty() && GlobstarWalk::is_dir(start))
        w.walk(start, 0);
    *stopped = w.stopped;
    return {w.out.begin(), w.out.end()};
}

class GlobTool : public Tool {
public:
    std::string name() const override { return "glob"; }
    bool truncates_output() const override { return true; }
    std::string description() const override {
        return "Find files and directories whose paths match a glob pattern. "
               "A `**` path segment matches zero or more directories, so "
               "'**/*.cpp' finds .cpp files at any depth (`**` skips hidden "
               "directories, and `**` patterns do not descend through "
               "symlinked directories). Results are full paths, sorted.";
    }
    nlohmann::json input_schema() const override {
        return {
            {"type", "object"},
            {"properties", {
                {"pattern", {{"type", "string"}, {"description", "Glob pattern (e.g. '*.cpp', 'src/*.h', 'lib/**/*.cpp', '**/CMakeLists.txt'). `*`, `?`, and `[...]` match within one path segment; a whole `**` segment matches any number of directories. Patterns starting with '/' are treated as absolute."}}},
                {"path",    {{"type", "string"}, {"description", "Base directory to search. Default: the project directory."}}}
            }},
            {"required", nlohmann::json::array({"pattern"})}
        };
    }
    // Report the "read" action (not "glob") so the "Allow Read Everywhere"
    // session rule covers out-of-tree patterns.
    std::string required_permission() const override { return "read"; }
    std::string resource(const nlohmann::json& input, const ToolContext& ctx) const override {
        (void)ctx;
        return input.value("pattern", "");
    }

    ToolResult execute(const nlohmann::json& input, const ToolContext& ctx) override {
        std::string pattern = input.value("pattern", "");
        if (pattern.empty())
            return {false, "", missing_field("glob", "pattern", input)};

        std::string full_pattern;
        if (pattern[0] == '/') {
            // Absolute pattern: use as-is
            full_pattern = pattern;
        } else {
            std::string base = input.value("path", ctx.working_dir);
            if (base.empty()) base = ".";
            while (base.size() > 1 && base.back() == '/') base.pop_back();
            full_pattern = base + "/" + pattern;
        }

        std::vector<std::string> matches;
        bool stopped = false;
        if (pattern_has_globstar(full_pattern)) {
            matches = globstar_expand(full_pattern, ctx.interrupt, &stopped);
            if (ctx.interrupt && ctx.interrupt->load())
                return {false, "", "Glob interrupted"};
        } else {
            glob_t g{};
            // No GLOB_MARK to avoid trailing slash confusion
            int rc = glob(full_pattern.c_str(), GLOB_TILDE, nullptr, &g);
            if (rc == 0)
                matches.assign(g.gl_pathv, g.gl_pathv + g.gl_pathc);
            // globfree is always safe to call regardless of rc
            globfree(&g);
            if (rc != 0 && rc != GLOB_NOMATCH)
                return {false, "", "Glob error (code " + std::to_string(rc) + ")"};
        }

        std::string output;
        for (const auto& m : matches) {
            output += m;
            output += '\n';
            if (output.size() >= MAX_OUTPUT) {
                mark_collected_cut(output, true);
                break;
            }
        }
        if (stopped) {
            if (!output.empty() && output.back() != '\n') output += '\n';
            output += "[glob stopped after visiting " + std::to_string(kGlobMaxVisits)
                    + " directory entries — results are partial; narrow the pattern]";
        }

        return {true, output.empty() ? "(no matches)" : output, ""};
    }
};

// ---- GrepTool ----

class GrepTool : public Tool {
public:
    std::string name() const override { return "grep"; }
    bool truncates_output() const override { return true; }
    std::string description() const override {
        return "Search for a pattern in files using grep (recursive by default).";
    }
    nlohmann::json input_schema() const override {
        return {
            {"type", "object"},
            {"properties", {
                {"pattern",      {{"type", "string"}, {"description", "Regular expression (ERE/extended syntax) to search for. Passed to /bin/grep -E -e. Supports alternation (A|B), +, ?, {n,m}."}}},
                {"path",         {{"type", "string"}, {"description", "File or directory to search. Absolute, or relative to the project directory. Default: project directory."}}},
                {"include",      {{"type", "string"}, {"description", "Filename glob filter, e.g. '*.cpp' or '*.{h,cpp}'. Restricts which files are scanned."}}},
                {"line_numbers", {{"type", "boolean"}, {"description", "Prefix each match with `lineno:` (default true)."}}}
            }},
            {"required", nlohmann::json::array({"pattern"})}
        };
    }
    // Report the "read" action (not "grep") so the "Allow Read Everywhere"
    // session rule covers out-of-tree paths.
    std::string required_permission() const override { return "read"; }
    // Resource is the search path (where grep scans), not the regex — that's
    // what users typically want to scope with permission rules.
    std::string resource(const nlohmann::json& input, const ToolContext& ctx) const override {
        if (input.contains("path") && input["path"].is_string()) {
            std::string p = input["path"].get<std::string>();
            if (!p.empty()) return resolve_path(p, ctx.working_dir);
        }
        return ctx.working_dir.empty() ? "." : ctx.working_dir;
    }

    ToolResult execute(const nlohmann::json& input, const ToolContext& ctx) override {
        std::string pattern = input.value("pattern", "");
        if (pattern.empty())
            return {false, "", missing_field("grep", "pattern", input)};

        // Resolve search path
        std::string path;
        if (input.contains("path") && input["path"].is_string()) {
            path = input["path"].get<std::string>();
            if (!path.empty() && path[0] != '/') {
                std::string base = ctx.working_dir;
                while (!base.empty() && base.back() == '/') base.pop_back();
                path = (base.empty() ? "." : base) + "/" + path;
            }
        } else {
            path = ctx.working_dir.empty() ? "." : ctx.working_dir;
        }

        bool line_numbers = input.value("line_numbers", true);
        std::string include = input.value("include", "");

        // Build command with all arguments properly single-quoted
        std::string cmd = "/bin/grep -r -E --color=never";
        if (line_numbers) cmd += " -n";
        if (!include.empty()) cmd += " --include=" + sq(include);
        cmd += " -e " + sq(pattern);
        cmd += " " + sq(path);

        util::SubprocessResult r = util::run_subprocess(cmd, ".", 60, ctx.interrupt,
                                                        {}, kToolCollectCap);

        // grep exit codes: 0 = found, 1 = not found, 2 = error
        if (r.exit_code == 2 || r.timed_out || r.interrupted) {
            mark_collected_cut(r.output, r.truncated);
            return {false, r.output, r.timed_out ? "grep timed out"
                        : r.interrupted ? "grep interrupted" : "grep error"};
        }
        mark_collected_cut(r.output, r.truncated);

        return {true, r.output.empty() ? "(no matches)" : r.output, ""};
    }
};

// Atomic write: tmp file + rename. Creates parent dirs. Returns "" on success,
// True if the buffer looks binary (null byte in first 8 KB).
static bool looks_binary(const std::string& s) {
    size_t scan = std::min<size_t>(s.size(), 8192);
    for (size_t i = 0; i < scan; i++)
        if (s[i] == '\0') return true;
    return false;
}

// ---- EditTool ----

class EditTool : public Tool {
public:
    std::string name() const override { return "edit"; }
    std::string description() const override {
        return "Replace a unique string in a file with a new string. Use this for "
               "surgical edits instead of rewriting the whole file with `write`. "
               "Read the file first; never edit what you haven't read. "
               "old_string must match exactly (including whitespace and indentation) "
               "and must be unique unless replace_all=true.";
    }
    nlohmann::json input_schema() const override {
        return {
            {"type", "object"},
            {"properties", {
                {"path",        {{"type", "string"}, {"description", "File to edit. Absolute, or relative to the project directory."}}},
                {"old_string",  {{"type", "string"}, {"description", "Exact text to find. Copy it verbatim from the file (indentation, newlines, quotes). Include enough surrounding context to make the match unique."}}},
                {"new_string",  {{"type", "string"}, {"description", "Replacement text. Empty string deletes old_string."}}},
                {"replace_all", {{"type", "boolean"}, {"description", "Replace every occurrence instead of requiring a unique match. Default false."}}}
            }},
            {"required", nlohmann::json::array({"path", "old_string", "new_string"})}
        };
    }
    std::string required_permission() const override { return "write"; }
    std::string resource(const nlohmann::json& input, const ToolContext& ctx) const override {
        std::string path = input.value("path", "");
        return path.empty() ? ctx.working_dir : resolve_path(path, ctx.working_dir);
    }

    ToolResult execute(const nlohmann::json& input, const ToolContext& ctx) override {
        std::string path = input.value("path", "");
        std::string old_string = input.value("old_string", "");
        bool replace_all = input.value("replace_all", false);

        if (path.empty())
            return {false, "", missing_field("edit", "path", input)};
        if (old_string.empty())
            return {false, "", "edit: old_string is empty; nothing to find. "
                               "To delete text, provide both old_string and an empty new_string."};
        // `new_string` must be present and a string. A missing key must NOT
        // default to "" — that would delete old_string. An explicitly empty
        // string stays legal (deletion by design).
        if (!input.contains("new_string") || !input["new_string"].is_string())
            return {false, "", missing_field("edit", "new_string", input)};
        std::string new_string = input["new_string"].get<std::string>();

        path = resolve_path(path, ctx.working_dir);

        // Read whole file
        std::ifstream fin(path, std::ios::binary);
        if (!fin.is_open())
            return {false, "", "Cannot open file: " + path + ": " + strerror(errno)};
        std::ostringstream ss;
        ss << fin.rdbuf();
        std::string content = ss.str();
        fin.close();

        if (looks_binary(content))
            return {false, "", "Binary file, cannot edit: " + path};

        // Count occurrences
        size_t count = 0;
        for (size_t pos = 0; (pos = content.find(old_string, pos)) != std::string::npos; count++)
            pos += old_string.size();

        if (count == 0)
            return {false, "", "old_string not found in " + path + ". "
                               "Read the file and copy the exact text (including whitespace)."};
        if (!replace_all && count > 1)
            return {false, "", "old_string appears " + std::to_string(count) + " times in " + path + ". "
                               "Include more surrounding context to make it unique, or set replace_all=true."};

        // Perform replacement
        std::string new_content;
        if (replace_all) {
            new_content.reserve(content.size() + new_string.size());
            size_t last = 0, pos = 0;
            while ((pos = content.find(old_string, last)) != std::string::npos) {
                new_content.append(content, last, pos - last);
                new_content.append(new_string);
                last = pos + old_string.size();
            }
            new_content.append(content, last, std::string::npos);
        } else {
            size_t pos = content.find(old_string);
            new_content = content.substr(0, pos) + new_string + content.substr(pos + old_string.size());
        }

        std::string err = util::atomic_write_file(path, new_content);
        if (!err.empty())
            return {false, "", err};

        std::string summary = replace_all
            ? "Replaced " + std::to_string(count) + " occurrences in " + path
            : "Edited " + path;
        return {true, summary, ""};
    }
};

// ---- LsTool ----

class LsTool : public Tool {
public:
    std::string name() const override { return "ls"; }
    bool truncates_output() const override { return true; }
    std::string description() const override {
        return "List the contents of a directory. Returns one entry per line, "
               "alphabetically sorted, with a trailing '/' on directories. "
               "Prefer this over `bash ls` for quick codebase exploration.";
    }
    nlohmann::json input_schema() const override {
        return {
            {"type", "object"},
            {"properties", {
                {"path", {{"type", "string"}, {"description", "Directory to list. Absolute, or relative to the project directory. Default: the project directory."}}}
            }},
            {"required", nlohmann::json::array()}
        };
    }
    std::string required_permission() const override { return "read"; }
    std::string resource(const nlohmann::json& input, const ToolContext& ctx) const override {
        if (input.contains("path") && input["path"].is_string() && !input["path"].get<std::string>().empty())
            return resolve_path(input["path"].get<std::string>(), ctx.working_dir);
        return ctx.working_dir.empty() ? "." : ctx.working_dir;
    }

    ToolResult execute(const nlohmann::json& input, const ToolContext& ctx) override {
        std::string path;
        if (input.contains("path") && input["path"].is_string() && !input["path"].get<std::string>().empty())
            path = resolve_path(input["path"].get<std::string>(), ctx.working_dir);
        else
            path = ctx.working_dir.empty() ? "." : ctx.working_dir;

        DIR* dir = opendir(path.c_str());
        if (!dir)
            return {false, "", "Cannot open directory: " + path + ": " + strerror(errno)};

        std::vector<std::string> entries;
        struct dirent* ent;
        while ((ent = readdir(dir)) != nullptr) {
            std::string name = ent->d_name;
            if (name == "." || name == "..") continue;

            std::string suffix;
            struct stat st{};
            std::string full = path + "/" + name;
            if (stat(full.c_str(), &st) == 0) {
                if (S_ISDIR(st.st_mode))         suffix = "/";
                else if (S_ISLNK(st.st_mode))    suffix = "@";
            }
            entries.push_back(name + suffix);
        }
        closedir(dir);

        std::sort(entries.begin(), entries.end());

        std::string output;
        for (auto& e : entries) {
            output += e;
            output += '\n';
            if (output.size() >= MAX_OUTPUT) {
                mark_collected_cut(output, true);
                break;
            }
        }
        return {true, output.empty() ? "(empty directory)" : output, ""};
    }
};

// ---- ExternalTerminalTool ----

class ExternalTerminalTool : public Tool {
public:
    std::string name() const override { return "external_terminal"; }
    std::string description() const override {
        return "Open a command in a new Haiku Terminal window. Use this for "
               "interactive full-screen terminal programs (editors like vim, "
               "ncurses apps, REPLs, shells) that cannot run inside the `bash` "
               "tool because `bash` merges stderr and reads output through a "
               "pipe. Returns immediately; the window closes when the "
               "command exits.";
    }
    nlohmann::json input_schema() const override {
        return {
            {"type", "object"},
            {"properties", {
                {"command",     {{"type", "string"}, {"description", "Command to run in the new Terminal window. Interactive programs are fine — output is not captured."}}},
                {"working_dir", {{"type", "string"}, {"description", "Working directory for the new window. Absolute, or relative to the project directory. Default: the project directory."}}}
            }},
            {"required", nlohmann::json::array({"command"})}
        };
    }
    // Distinct permission action from bash so the prompt makes clear which tool
    // is asking. Users who want a single rule covering both can use action "*".
    std::string required_permission() const override { return "external_terminal"; }
    std::string resource(const nlohmann::json& input, const ToolContext& ctx) const override {
        (void)ctx;
        return input.value("command", "");
    }

    ToolResult execute(const nlohmann::json& input, const ToolContext& ctx) override {
        std::string command = input.value("command", "");
        if (command.empty())
            return {false, "", missing_field("external_terminal", "command", input)};

        std::string dir;
        if (input.contains("working_dir") && input["working_dir"].is_string()
                && !input["working_dir"].get<std::string>().empty())
            dir = resolve_path(input["working_dir"].get<std::string>(), ctx.working_dir);
        else
            dir = ctx.working_dir.empty() ? "." : ctx.working_dir;

        // Run just the command — Terminal closes the window when it exits.
        std::string inner = command;

        pid_t pid = fork();
        if (pid < 0)
            return {false, "", std::string("fork failed: ") + strerror(errno)};

        if (pid == 0) {
            // First child: new session, drop the engine's stdio fds.
            setsid();
            close(0); close(1); close(2);

            // Double-fork so the engine doesn't have to reap the grandchild.
            pid_t grand = fork();
            if (grand < 0)  _exit(127);
            if (grand > 0)  _exit(0);

            // Grandchild: replace self with Terminal.
            execl("/boot/system/apps/Terminal", "Terminal",
                  "-w", dir.c_str(),
                  "/bin/sh", "-c", inner.c_str(),
                  (char*)nullptr);
            _exit(127);  // only reached if execl failed
        }

        // Parent: reap the intermediate child (exits immediately after fork).
        int status = 0;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}

        return {true, "Opened in new Terminal window (cwd=" + dir + ")", ""};
    }
};

// ---- AskUserTool ----
//
// Asks the user a focused disambiguation question with 2-5 preset
// options. The tool itself is synchronous and only records intent as
// JSON output — the engine detects it by name, publishes AskUserRequested,
// ends the turn, and blocks until the UI replies. The real answer appears
// as a subsequent tool_result replacement.

class AskUserTool : public Tool {
public:
    std::string name() const override { return "ask_user"; }
    std::string description() const override {
        return "Ask the user a focused disambiguation question when needed to "
               "resolve ambiguity. Supply 2-5 preset options; the user may also "
               "type a custom reply. The answer flows back as a tool result.";
    }
    nlohmann::json input_schema() const override {
        return {
            {"type", "object"},
            {"properties", {
                {"question", {{"type", "string"}, {"description", "The question text."}}},
                {"options", {
                    {"type", "array"},
                    {"items", {{"type", "string"}}},
                    {"description", "2-5 preset choices."}
                }}
            }},
            {"required", nlohmann::json::array({"question", "options"})}
        };
    }
    std::string required_permission() const override { return "ask_user"; }
    std::string resource(const nlohmann::json& /*input*/, const ToolContext& ctx) const override {
        return ctx.working_dir.empty() ? "." : ctx.working_dir;
    }

    ToolResult execute(const nlohmann::json& input, const ToolContext& /*ctx*/) override {
        std::string question = input.value("question", "");
        if (question.empty())
            return {false, "", missing_field("ask_user", "question", input)};

        if (!input.contains("options") || !input["options"].is_array())
            return {false, "", "ask_user: 'options' must be an array of strings."};

        std::vector<std::string> options;
        int idx = 0;
        for (const auto& o : input["options"]) {
            if (!o.is_string())
                return {false, "", "ask_user: options[" + std::to_string(idx)
                                  + "] must be a string."};
            std::string s = o.get<std::string>();
            if (s.empty())
                return {false, "", "ask_user: options[" + std::to_string(idx)
                                  + "] is empty."};
            options.push_back(s);
            ++idx;
        }
        if (options.size() < 2)
            return {false, "", "ask_user: 'options' must contain at least 2 choices."};
        if (options.size() > 5)
            return {false, "", "ask_user: 'options' may have at most 5 choices."};

        // Echo the request so the engine has the structured payload for the
        // AskUserRequested event. The real answer comes via tool_result
        // replacement after the UI replies.
        nlohmann::json out = {
            {"question", question},
            {"options",  options},
            {"status",   "asking"}
        };
        return {true, out.dump(2), ""};
    }
};

// ---- ProposePlanTool ----
//
// Only meaningful in Plan mode (the engine filters it out of tool_defs in
// Build mode). Writes the plan markdown to <project_dir>/.haicode/plans/
// and returns the path so the engine can surface it in the PlanProposed
// event. The engine ends the turn after this tool runs.

class ProposePlanTool : public Tool {
public:
    std::string name() const override { return "propose_plan"; }
    std::string description() const override {
        return "Submit an implementation plan for user approval. Only available "
               "in Plan mode. After calling this, stop and wait for the user "
               "to approve before making any changes.";
    }
    nlohmann::json input_schema() const override {
        return {
            {"type", "object"},
            {"properties", {
                {"plan", {{"type", "string"}, {"description", "Full plan as markdown. Cover context, recommended approach, files to modify (with paths), existing utilities to reuse (with paths), and verification steps."}}}
            }},
            {"required", nlohmann::json::array({"plan"})}
        };
    }
    std::string required_permission() const override { return "propose_plan"; }
    std::string resource(const nlohmann::json& /*input*/, const ToolContext& ctx) const override {
        // Fixed destination under the project's .haicode/plans/ — no user-controlled
        // path component to abuse, so we surface the directory as the resource.
        return ctx.working_dir.empty() ? "." : ctx.working_dir;
    }

    ToolResult execute(const nlohmann::json& input, const ToolContext& ctx) override {
        std::string plan = input.value("plan", "");
        if (plan.empty())
            return {false, "", "propose_plan: missing or empty 'plan'."};

        // Build <project_dir>/.haicode/plans/plan_YYYYMMDD_HHMMSS_<rand>.md
        std::string base = ctx.working_dir.empty() ? "." : ctx.working_dir;
        // Strip trailing slash from base for clean concatenation
        while (!base.empty() && base.back() == '/') base.pop_back();
        std::string plans_dir = base + "/.haicode/plans";

        char ts[32];
        time_t now_t = time(nullptr);
        struct tm tmv;
        localtime_r(&now_t, &tmv);
        strftime(ts, sizeof(ts), "%Y%m%d_%H%M%S", &tmv);

        // 4 hex chars of randomness to avoid collisions when two plans land
        // inside the same second.
        char rand_suffix[8];
        std::snprintf(rand_suffix, sizeof(rand_suffix), "%04x",
                      static_cast<unsigned>(util::now_ms() & 0xFFFF));

        std::string path = plans_dir + "/plan_" + ts + "_" + rand_suffix + ".md";

        // Created on demand (only a successful proposal needs it); the GUI
        // no longer pre-creates the directory at startup.
        errno = 0;
        if (!make_parent_dirs(path))
            return {false, "", "propose_plan: cannot create " + plans_dir + ": "
                              + strerror(errno)};

        std::string err = util::atomic_write_file(path,
            "<!-- haicode-status: active -->\n" + plan);
        if (!err.empty())
            return {false, "", err};

        nlohmann::json out = {
            {"path",          path},
            {"bytes_written", plan.size()}
        };
        return {true, out.dump(2), ""};
    }
};

// ---- WriteAgentsMdTool ----
//
// Creates or overwrites agents.md in the project root. The file is
// appended verbatim to HaiCode's system prompt for every session in the
// project, so the agent can self-document the project description, build
// commands, and conventions. Changes take effect from the next session.

class WriteAgentsMdTool : public Tool {
public:
    std::string name() const override { return "write_agents_md"; }
    std::string description() const override {
        return "Create or overwrite the project instructions file in the "
               "project root: agents.md, or the project's existing claude.md "
               "when that is the file HaiCode loads (it is updated in place, "
               "never shadowed by a new agents.md). The file is appended "
               "verbatim to HaiCode's system prompt for every session in this "
               "project — use it to record the project description, build/run "
               "commands, and coding conventions so future sessions start with "
               "full context. Content replaces the whole file. "
               "The file takes effect starting from the next session.";
    }
    nlohmann::json input_schema() const override {
        return {
            {"type", "object"},
            {"properties", {
                {"content", {
                    {"type", "string"},
                    {"description",
                     "Full markdown content for the instructions file. Should include at "
                     "minimum: a # Project section (what the project is), a "
                     "# Build & run section (how to build, test, run), and a "
                     "# Conventions section (style, naming, workflow rules)."}
                }}
            }},
            {"required", nlohmann::json::array({"content"})}
        };
    }
    std::string required_permission() const override { return "write"; }
    std::string resource(const nlohmann::json& /*input*/,
                         const ToolContext& ctx) const override {
        // Mirror execute() so the gate sees the file actually written.
        return target_path(ctx);
    }

    ToolResult execute(const nlohmann::json& input,
                       const ToolContext& ctx) override {
        std::string content = input.value("content", "");
        if (content.empty())
            return {false, "", "write_agents_md: content must not be empty."};

        // Update the file the loader reads in place (AGENTS.md stays
        // AGENTS.md, a populated CLAUDE.md stays CLAUDE.md); create agents.md
        // only when no instructions file exists, so the write never shadows
        // the file the loader actually reads.
        std::string path = target_path(ctx);

        std::string err = util::atomic_write_file(path, content);
        if (!err.empty())
            return {false, "", err};

        std::string file = path.substr(path.rfind('/') + 1);
        nlohmann::json out = {
            {"path",          path},
            {"bytes_written", static_cast<int>(content.size())},
            {"note", file + " written. It will be included in the system "
                     "prompt starting from the next session."}
        };
        return {true, out.dump(2), ""};
    }

private:
    static std::string target_path(const ToolContext& ctx) {
        std::string base = ctx.working_dir.empty() ? "." : ctx.working_dir;
        while (!base.empty() && base.back() == '/') base.pop_back();
        return project_instructions_write_target(base);
    }
};

// ---- DiscardPlanTool ----
//
// Marks the most recent active plan as discarded so it is no longer
// injected into the system prompt. Primary use: abandoning a plan (user
// rejected it, or work stopped before completion). A plan whose todos are
// all completed is retired automatically by the engine (status rewritten
// to "implemented"), so discard_plan is not needed after a finished
// implementation — a "no active plan found" result then is expected.

class DiscardPlanTool : public Tool {
public:
    std::string name() const override { return "discard_plan"; }
    std::string description() const override {
        return "Retire the most recent active plan when abandoning it (user "
               "rejected the plan, or work stopped before completion). Note: "
               "the engine retires a plan automatically once all its todos "
               "are completed, so calling this after finishing implementation "
               "normally returns 'no active plan found' — that is expected, "
               "not an error. Retired plans are no longer injected into "
               "future sessions.";
    }
    nlohmann::json input_schema() const override {
        return {
            {"type", "object"},
            {"properties", {
                {"reason", {
                    {"type", "string"},
                    {"description", "Brief reason: 'abandoned' (or 'implemented' for a manual early retire)."}
                }}
            }},
            {"required", nlohmann::json::array({"reason"})}
        };
    }
    std::string required_permission() const override { return "write"; }
    std::string resource(const nlohmann::json& /*input*/,
                         const ToolContext& ctx) const override {
        std::string base = ctx.working_dir.empty() ? "." : ctx.working_dir;
        while (!base.empty() && base.back() == '/') base.pop_back();
        return base + "/.haicode/plans/";
    }

    ToolResult execute(const nlohmann::json& input,
                       const ToolContext& ctx) override {
        std::string reason = input.value("reason", "discarded");

        std::string base = ctx.working_dir.empty() ? "." : ctx.working_dir;
        while (!base.empty() && base.back() == '/') base.pop_back();
        std::string plans_dir = base + "/.haicode/plans";

        // Find the latest active plan (lexicographic = chronological).
        DIR* d = opendir(plans_dir.c_str());
        if (!d)
            return {false, "", "discard_plan: no plans directory found."};

        std::string latest_name;
        struct dirent* ent;
        while ((ent = readdir(d)) != nullptr) {
            std::string n = ent->d_name;
            if (n.size() < 4 || n.substr(n.size() - 3) != ".md") continue;
            if (n <= latest_name) continue;
            // Peek at the status header.
            std::string path = plans_dir + "/" + n;
            std::ifstream f(path);
            std::string first_line;
            if (std::getline(f, first_line) &&
                first_line.find("haicode-status: active") != std::string::npos) {
                latest_name = n;
            }
        }
        closedir(d);

        if (latest_name.empty())
            return {false, "", "discard_plan: no active plan found (plans are auto-retired once all todos complete, so there is likely nothing to do)."};

        std::string path = plans_dir + "/" + latest_name;

        // Read the file, swap the status line, rewrite atomically.
        std::ifstream f(path);
        if (!f.is_open())
            return {false, "", "discard_plan: cannot read " + path};
        std::ostringstream ss;
        ss << f.rdbuf();
        f.close();
        std::string content = ss.str();

        const std::string old_header = "<!-- haicode-status: active -->";
        const std::string new_header = "<!-- haicode-status: " + reason + " -->";
        auto pos = content.find(old_header);
        if (pos != std::string::npos)
            content.replace(pos, old_header.size(), new_header);

        std::string err = util::atomic_write_file(path, content);
        if (!err.empty())
            return {false, "", err};

        nlohmann::json out = {{"path", path}, {"status", reason}};
        return {true, out.dump(2), ""};
    }
};

// ---- TodoWriteTool ----
//
// Whole-list replace. The engine detects this tool by name and writes
// the parsed todos to the session_todo table + publishes a TodoUpdated
// event. The tool itself only validates and echoes the input so the
// engine has a structured result to consume.

class TodoWriteTool : public Tool {
public:
    std::string name() const override { return "todo_write"; }
    std::string description() const override {
        return "Replace the task list atomically. Use for multi-step work: "
               "decompose the task, mark exactly one item in_progress at a "
               "time, flip items to completed as you finish them. Send the "
               "FULL list every call — not a delta. An empty list clears "
               "everything.";
    }
    nlohmann::json input_schema() const override {
        return {
            {"type", "object"},
            {"properties", {
                {"todos", {
                    {"type", "array"},
                    {"description", "Full todo list. Order is preserved as displayed."},
                    {"items", {
                        {"type", "object"},
                        {"properties", {
                            {"content",    {{"type", "string"},  {"description", "Imperative form of the task, e.g. 'Add foo.cpp'."}}},
                            {"activeForm", {{"type", "string"},  {"description", "Present-continuous form for the spinner, e.g. 'Adding foo.cpp'."}}},
                            {"status",     {{"type", "string"},  {"enum", {"pending", "in_progress", "completed"}}}}
                        }},
                        {"required", nlohmann::json::array({"content", "activeForm", "status"})}
                    }}
                }}
            }},
            {"required", nlohmann::json::array({"todos"})}
        };
    }
    std::string required_permission() const override { return "todo_write"; }
    std::string resource(const nlohmann::json& /*input*/, const ToolContext& ctx) const override {
        return ctx.working_dir.empty() ? "." : ctx.working_dir;
    }

    ToolResult execute(const nlohmann::json& input, const ToolContext& /*ctx*/) override {
        if (!input.contains("todos") || !input["todos"].is_array())
            return {false, "", "todo_write: 'todos' must be an array."};

        nlohmann::json echoed = nlohmann::json::array();
        int completed = 0;
        int in_progress = 0;
        int idx = 0;
        for (auto& t : input["todos"]) {
            if (!t.is_object())
                return {false, "", "todo_write: todos[" + std::to_string(idx)
                                  + "] must be an object."};
            std::string status = t.value("status", "");
            if (status != "pending" && status != "in_progress" && status != "completed")
                return {false, "", "todo_write: todos[" + std::to_string(idx)
                                  + "].status must be 'pending', 'in_progress', "
                                  "or 'completed' (got '" + status + "')."};
            std::string content = t.value("content", "");
            if (content.empty())
                return {false, "", "todo_write: todos[" + std::to_string(idx)
                                  + "].content must be non-empty."};

            echoed.push_back({
                {"content",    content},
                {"activeForm", t.value("activeForm", "")},
                {"status",     status}
            });
            if (status == "completed")   ++completed;
            else if (status == "in_progress") ++in_progress;
            ++idx;
        }

        nlohmann::json out = {
            {"todos",     echoed},
            {"count",     echoed.size()},
            {"completed", completed}
        };
        // Surface a single warning line if more than one item is in_progress —
        // the schema allows it but the spec calls for exactly one.
        if (in_progress > 1)
            out["warning"] = "Multiple in_progress items; the spec calls for one at a time.";

        return {true, out.dump(2), ""};
    }
};

// ---- DiffTool ----

class DiffTool : public Tool {
public:
    std::string name() const override { return "diff"; }
    bool truncates_output() const override { return true; }
    std::string description() const override {
        return "Show a unified diff between the current contents of a file and proposed "
               "new content. Useful for previewing edits before applying them.";
    }
    nlohmann::json input_schema() const override {
        return {
            {"type", "object"},
            {"properties", {
                {"path",    {{"type", "string"}, {"description", "File to compare. Absolute or relative to the project directory."}}},
                {"content", {{"type", "string"}, {"description", "Proposed new file contents."}}}
            }},
            {"required", nlohmann::json::array({"path", "content"})}
        };
    }
    std::string required_permission() const override { return "read"; }
    std::string resource(const nlohmann::json& input, const ToolContext& ctx) const override {
        std::string path = input.value("path", "");
        return path.empty() ? ctx.working_dir : resolve_path(path, ctx.working_dir);
    }

    ToolResult execute(const nlohmann::json& input, const ToolContext& ctx) override {
        std::string path = input.value("path", "");
        std::string content = input.value("content", "");
        if (path.empty())
            return {false, "", missing_field("diff", "path", input)};

        path = resolve_path(path, ctx.working_dir);

        // Write proposed content to a securely-created scratch file in the
        // SYSTEM TEMP DIRECTORY, never beside the target: mkstemp picks a
        // unique name (O_EXCL), and diffing must stay read-only for the
        // target's location — a read-only directory (Plan mode against
        // /boot/system/develop/headers, say) must not fail the preview.
        // Unlinked on every exit path below.
        BPath temp_path;
        std::string tmpdir = "/tmp";
        if (find_directory(B_SYSTEM_TEMP_DIRECTORY, &temp_path) == B_OK
                && temp_path.Path())
            tmpdir = temp_path.Path();
        std::string tmp;
        int tfd = util::make_secure_temp(tmpdir + "/haicode_diff_", tmp);
        if (tfd < 0)
            return {false, "", "Cannot create temp file in " + tmpdir + ": " + strerror(errno)};
        {
            const char* data = content.data();
            size_t remaining = content.size();
            bool wfail = false;
            while (remaining > 0) {
                ssize_t n = ::write(tfd, data, remaining);
                if (n < 0) {
                    if (errno == EINTR) continue;
                    wfail = true;
                    break;
                }
                data += n;
                remaining -= static_cast<size_t>(n);
            }
            if (wfail || close(tfd) != 0) {
                ::unlink(tmp.c_str());
                return {false, "", "Write failed: " + tmp};
            }
        }

        std::string cmd = "diff -u " + sq(path) + " " + sq(tmp);
        util::SubprocessResult r = util::run_subprocess(cmd, ".", 30, ctx.interrupt,
                                                        {}, kToolCollectCap);
        ::unlink(tmp.c_str());

        if (r.timed_out || r.interrupted)
            return {false, "", r.timed_out ? "diff timed out" : "diff interrupted"};
        if (r.exit_code == 2)
            return {false, r.output, "diff error (exit 2)"};
        std::string output = r.output;
        mark_collected_cut(output, r.truncated);

        return {true, output.empty() ? "(no differences)" : output, ""};
    }
};

// ---- GitTool ----

class GitTool : public Tool {
    // Which subcommands may run AT ALL (gated). This is a separate concern
    // from read-only classification: git_invocation_is_readonly()
    // (lib/src/permission/permission.cpp) decides which invocations bypass
    // the gate; everything here can still be reached through an explicit
    // Allow rule. `range-diff` is never classified read-only: its internal
    // `git log -p` runs repo textconv drivers and no flag reaches it, so it
    // always asks (and is refused in Plan mode).
    static constexpr const char* kAllowed[] = {
        "status", "diff", "log", "show", "branch", "blame",
        "stash", "add", "commit", "checkout", "reset", "remote",
        "merge", "rebase", "pull", "push", "fetch", "tag",
        "shortlog", "describe", "rev-parse", "ls-files",
        "merge-base", "rev-list", "ls-tree", "cat-file", "grep",
        "range-diff", "for-each-ref",
    };

    static bool is_allowed(const std::string& sub) {
        for (auto* s : kAllowed) if (sub == s) return true;
        return false;
    }

public:
    std::string name() const override { return "git"; }
    bool truncates_output() const override { return true; }
    std::string description() const override {
        return "Run a git subcommand (status, diff, log, show, blame, grep, add, commit, "
               "branch, stash, checkout, reset, remote, merge, rebase, pull, push, fetch, "
               "tag, shortlog, describe, rev-parse, rev-list, merge-base, ls-files, "
               "ls-tree, cat-file, for-each-ref, range-diff) in the project directory. "
               "Pass extra flags via the args array. Output over the per-result limits is "
               "cut from the middle (start and end kept) with the full output saved to a "
               "file named in a cut note, so keep it bounded: always pass -n N to log; to "
               "review a branch, find the base (merge-base HEAD main), list commits "
               "(log --oneline <base>..HEAD), get the shape (diff --stat <base>...HEAD), "
               "then diff one file at a time (diff <base>...HEAD -- <path>). "
               "show <rev>:<path> prints a file as of a revision; "
               "blame -L <start>,<end> <path> narrows blame to lines.";
    }
    nlohmann::json input_schema() const override {
        return {
            {"type", "object"},
            {"properties", {
                {"subcommand", {{"type", "string"}, {"description", "Git subcommand to run."}}},
                {"args",       {{"type", "array"},  {"items", {{"type", "string"}}},
                                {"description", "Additional arguments and flags passed to git after the subcommand."}}}
            }},
            {"required", nlohmann::json::array({"subcommand"})}
        };
    }
    std::string required_permission() const override { return "git"; }
    std::string resource(const nlohmann::json& input, const ToolContext&) const override {
        return input.value("subcommand", "");
    }

    ToolResult execute(const nlohmann::json& input, const ToolContext& ctx) override {
        std::string sub = input.value("subcommand", "");
        if (sub.empty())
            return {false, "", missing_field("git", "subcommand", input)};
        if (!is_allowed(sub))
            return {false, "", "git: subcommand not allowed: " + sub};

        std::vector<std::string> args;
        if (input.contains("args") && input["args"].is_array()) {
            for (const auto& a : input["args"])
                if (a.is_string()) args.push_back(a.get<std::string>());
        }

        // Read-only invocations (the gate's bypass path, and everything git
        // may run in Plan mode) must not honor repo-local config that can
        // execute programs: blank core.fsmonitor and core.hooksPath, point
        // the signature verifiers at `false` (a repo setting gpg.program plus
        // log.showSignature would otherwise run its program on a plain
        // `git log`), and disable external diff drivers / textconv filters
        // for the subcommands that render diffs or blame — a repo that sets
        // diff.external to a script must not have it run by `git diff`.
        // Global -c precedes the subcommand; --no-ext-diff and --no-textconv
        // are subcommand options (for stash, after its list/show verb). The
        // classifier refuses the re-enabling --ext-diff/--textconv, so the
        // model's args, appended after these, can't override them.
        // GIT_OPTIONAL_LOCKS=0 keeps `git status` from refreshing the index
        // behind a read-only label.
        std::string cmd;
        std::map<std::string, std::string> env = {
            // A credential prompt (push/pull/fetch over https) must fail fast
            // instead of hanging the 300 s timeout on a terminal that will
            // never answer.
            {"GIT_TERMINAL_PROMPT", "0"},
        };
        const bool readonly = git_invocation_is_readonly(sub, args, ctx.working_dir);
        if (readonly) {
            cmd = "git -c core.fsmonitor= -c core.hooksPath=/dev/null"
                  " -c gpg.program=false -c gpg.ssh.program=false"
                  " -c gpg.x509.program=false -c log.showSignature=false -C "
                + sq(ctx.working_dir) + " " + sub;
            if (sub == "diff" || sub == "log" || sub == "show")
                cmd += " --no-ext-diff --no-textconv";
            else if (sub == "blame")
                cmd += " --no-textconv";
            env["GIT_OPTIONAL_LOCKS"] = "0";
        } else {
            cmd = "git -C " + sq(ctx.working_dir) + " " + sub;
        }
        for (size_t i = 0; i < args.size(); ++i) {
            cmd += " " + sq(args[i]);
            // Classified read-only, stash's only verbs are list and show.
            if (i == 0 && sub == "stash" && readonly)
                cmd += " --no-ext-diff --no-textconv";
        }

        util::SubprocessResult r = util::run_subprocess(
            cmd, ".", 300, ctx.interrupt, env, kToolCollectCap);
        int exit_code = r.exit_code;
        std::string output = r.output;
        if (r.timed_out) {
            return {false, output, "git timed out after 300s"};
        }
        if (r.interrupted) {
            return {false, output, "git interrupted"};
        }
        mark_collected_cut(output, r.truncated);

        if (exit_code != 0 && output.empty())
            return {false, "", "git exited with code " + std::to_string(exit_code)};

        // Diagnostics ride in `output` ONLY. The engine stores a failed
        // result as error + "\n" + output, so duplicating the text in
        // `error` would store the (up to 1 MiB) output twice and bypass the
        // registry's per-result cut, which trims `output` alone.
        return {exit_code == 0, output,
                exit_code == 0 ? "" : "git exited with code " + std::to_string(exit_code)};
    }
};

// ---- FindTool ----

class FindTool : public Tool {
public:
    std::string name() const override { return "find"; }
    bool truncates_output() const override { return true; }
    std::string description() const override {
        return "Recursively search for files and directories. Supports filtering by name "
               "pattern, type (f/d/l), max depth, modification time (mtime), and size. "
               "Use this instead of glob when you need recursive matching or time/size filters.";
    }
    nlohmann::json input_schema() const override {
        return {
            {"type", "object"},
            {"properties", {
                {"path",     {{"type", "string"}, {"description", "Directory to search. Defaults to the project directory."}}},
                {"name",     {{"type", "string"}, {"description", "Filename glob pattern, e.g. \"*.cpp\"."}}},
                {"type",     {{"type", "string"}, {"enum", {"f", "d", "l"}},
                              {"description", "Limit to files (f), directories (d), or symlinks (l)."}}},
                {"maxdepth", {{"type", "integer"}, {"description", "Maximum directory depth to descend."}}},
                {"mtime",    {{"type", "string"}, {"description", "Filter by modification time in days, e.g. \"-1\" = modified in last day, \"+7\" = older than 7 days."}}},
                {"size",     {{"type", "string"}, {"description", "Filter by size, e.g. \"+1M\" = larger than 1 MB, \"-100k\" = smaller than 100 KB."}}}
            }},
            {"required", nlohmann::json::array()}
        };
    }
    std::string required_permission() const override { return "read"; }
    std::string resource(const nlohmann::json& input, const ToolContext& ctx) const override {
        std::string path = input.value("path", "");
        return path.empty() ? ctx.working_dir : resolve_path(path, ctx.working_dir);
    }

    ToolResult execute(const nlohmann::json& input, const ToolContext& ctx) override {
        std::string path = input.value("path", "");
        path = path.empty() ? ctx.working_dir : resolve_path(path, ctx.working_dir);

        std::string cmd = "find " + sq(path);

        if (input.contains("maxdepth") && input["maxdepth"].is_number_integer())
            cmd += " -maxdepth " + std::to_string(input["maxdepth"].get<int>());

        if (input.contains("type") && input["type"].is_string()) {
            std::string t = input["type"].get<std::string>();
            if (t == "f" || t == "d" || t == "l")
                cmd += " -type " + t;
        }

        if (input.contains("name") && input["name"].is_string())
            cmd += " -name " + sq(input["name"].get<std::string>());

        if (input.contains("mtime") && input["mtime"].is_string())
            cmd += " -mtime " + sq(input["mtime"].get<std::string>());

        if (input.contains("size") && input["size"].is_string())
            cmd += " -size " + sq(input["size"].get<std::string>());

        util::SubprocessResult r = util::run_subprocess(cmd, ".", 60, ctx.interrupt,
                                                        {}, kToolCollectCap);

        if (r.timed_out || r.interrupted || r.exit_code != 0) {
            // Diagnostics in `output` only (see GitTool): the engine stores
            // error + "\n" + output, and only `output` is cut per-result.
            mark_collected_cut(r.output, r.truncated);
            return {false, r.output,
                    r.timed_out ? "find timed out"
                    : r.interrupted ? "find interrupted"
                    : "find error (exit " + std::to_string(r.exit_code) + ")"};
        }
        std::string output = r.output;
        mark_collected_cut(output, r.truncated);

        return {true, output.empty() ? "(no matches)" : output, ""};
    }
};

// ---- SymbolsTool ----

namespace {

struct SymbolHit {
    enum class Kind { Definition, Call, MemberAccess, Declaration, Mention };
    Kind kind;
    std::string file;
    int line;
    std::string text;            // trimmed CODE-only line
    std::string cls;             // enclosing class, or "<global>"
    const char* matched_pattern; // which branch in classify() fired
};

const char* kind_str(SymbolHit::Kind k) {
    switch (k) {
        case SymbolHit::Kind::Definition:     return "definition";
        case SymbolHit::Kind::Call:           return "call";
        case SymbolHit::Kind::MemberAccess:   return "member_access";
        case SymbolHit::Kind::Declaration:    return "declaration";
        case SymbolHit::Kind::Mention:        return "mention";
    }
    return "mention";
}

// Trim leading/trailing whitespace.
std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

// Process-wide compiled-pattern cache, keyed by the full pattern string.
// SymbolsTool helpers previously declared parameter-derived patterns as
// function-local statics — initialized once, so the first symbols query froze
// the regex and every later query with a different symbol matched the wrong
// pattern (test_symbols: Foo-then-Bar regression). Plain locals are correct
// but recompile per line; this cache keeps the compile cost down without any
// parameter-dependent statics. Returning shared_ptr by value (not a
// reference) keeps a returned regex alive even if another thread's insert
// clears the map mid-search.
static std::shared_ptr<const std::regex> cached_regex(const std::string& pattern) {
    static std::mutex mu;
    static std::map<std::string, std::shared_ptr<const std::regex>> cache;
    std::lock_guard<std::mutex> lock(mu);
    constexpr size_t kMaxEntries = 512;
    if (cache.size() >= kMaxEntries) cache.clear();
    auto it = cache.find(pattern);
    if (it != cache.end()) return it->second;
    auto re = std::make_shared<const std::regex>(pattern);
    cache.emplace(pattern, re);
    return re;
}

// Does a CODE-only line declare/define `name` as a class/struct?
bool is_class_def(const std::string& code, const std::string& name) {
    auto re = cached_regex(R"(^(class|struct)\s+)" + name + R"(\b)");
    return std::regex_search(code, *re);
}

// Does a CODE-only line define `name` as a method on `cls`?
bool is_method_def(const std::string& code, const std::string& name, const std::string& cls) {
    if (cls == "<global>") return false;
    // Match  ClassName::name(  possibly with whitespace.
    std::string pat = R"(^\w[\w:&*<>,\s]*\s+)" + cls + "::" + name + R"(\s*\()" ;
    try {
        auto re = cached_regex(pat);
        return std::regex_search(code, *re);
    } catch (...) { return false; }
}

// Does a CODE-only line define `name` as a free function (depth 0, no class)?
// Requires a real return type (an identifier char before whitespace+name) and
// rejects qualified names (`::name`) — those are calls, not definitions.
bool is_free_func_def(const std::string& code, const std::string& name) {
    // Must start with an identifier char (return type), not whitespace/punct.
    std::string pat = R"(^\w[\w:&*<>,\s]*\s+)" + name + R"(\s*\()" ;
    try {
        auto re = cached_regex(pat);
        if (!std::regex_search(code, *re)) return false;
    } catch (...) { return false; }
    // Reject if the name is qualified (Class::name) — that's a call/def handled
    // by is_method_def, not a free function.
    std::string qual = "::" + name + R"(\s*\()" ;
    try {
        auto qre = cached_regex(qual);
        if (std::regex_search(code, *qre)) return false;
    } catch (...) {}
    return true;
}

// Does a CODE-only line declare `name` as a member field of a class?
bool is_member_field(const std::string& code, const std::string& name) {
    std::string pat = R"(^\s+[\w:&*<>\[\]]+\s+)" + name + R"(\s*[;=])" ;
    try {
        auto re = cached_regex(pat);
        return std::regex_search(code, *re);
    } catch (...) { return false; }
}

// Does a CODE-only line declare `name` as a typedef/using?
bool is_typedef_def(const std::string& code, const std::string& name) {
    auto re = cached_regex(R"(^\s*(typedef|using)\s+)" + name + R"(\b)");
    return std::regex_search(code, *re);
}

// Does a CODE-only line define `name` as a method (ClassName::name) at any
// scope? Detects structurally by the qualified-name pattern.
bool is_qualified_method_def(const std::string& code, const std::string& name) {
    // ^ <return-type> ClassName::name(  — return type optional but if present
    // must start with a word char (not pure whitespace, which would be a call).
    std::string pat = std::string(R"(^\w[\w:&*<>,\s]*\s+)") + R"(\w+::)" + name + R"(\s*\()" ;
    try {
        auto re = cached_regex(pat);
        if (std::regex_search(code, *re)) return true;
    } catch (...) {}
    // also: ClassName::name( with no return type (ctor/dtor/operator) at col 0
    pat = R"(^\w+::)" + name + R"(\s*\()" ;
    try {
        auto re = cached_regex(pat);
        return std::regex_search(code, *re);
    } catch (...) { return false; }
}

// Does a CODE-only line declare `name` as a method prototype inside a class
// body? Pattern: indented RetType name( ... ) ;  (no ::, no { body).
bool is_method_decl(const std::string& code, const std::string& name) {
    std::string pat = R"(^\s+\w[\w:&*<>,\s]*\s+)" + name + R"(\s*\()" ;
    try {
        auto re = cached_regex(pat);
        if (!std::regex_search(code, *re)) return false;
    } catch (...) { return false; }
    // Must end with ';' (prototype), not '{' (inline def, which is a def).
    std::string trimmed = code;
    while (!trimmed.empty() && isspace(trimmed.back())) trimmed.pop_back();
    if (trimmed.empty() || trimmed.back() != ';') return false;
    // Reject qualified names — those are out-of-class definitions.
    try {
        auto qre = cached_regex("::" + name + R"(\s*\()");
        if (std::regex_search(code, *qre)) return false;
    } catch (...) {}
    return true;
}

// Determine the kind of a hit on `name` in a CODE-only line.
// Returns {kind, pattern_name} where pattern_name identifies which branch fired.
std::pair<SymbolHit::Kind, const char*> classify(const std::string& code,
                                                   const std::string& name,
                                                   const std::string& cls) {
    if (is_class_def(code, name))            return {SymbolHit::Kind::Definition, "class_def"};
    if (is_qualified_method_def(code, name)) return {SymbolHit::Kind::Definition, "qualified_method_def"};
    if (is_method_def(code, name, cls))      return {SymbolHit::Kind::Definition, "method_def"};
    if (cls == "<global>" && is_free_func_def(code, name))
                                             return {SymbolHit::Kind::Definition, "free_func_def"};
    if (is_typedef_def(code, name))          return {SymbolHit::Kind::Definition, "typedef_def"};
    if (cls != "<global>" && is_member_field(code, name))
                                             return {SymbolHit::Kind::Declaration, "member_field"};
    if (cls != "<global>" && is_method_decl(code, name))
                                             return {SymbolHit::Kind::Declaration, "method_decl"};
    // usage detection
    // call: name( possibly preceded by :: . -> or start/space
    auto call_re = cached_regex(R"((::|\.|->|^|[\s(,.]))" + name + R"(\s*\()");
    if (std::regex_search(code, *call_re))
                                             return {SymbolHit::Kind::Call, "call_re"};
    // member access via explicit operator: .name ->name ::name
    auto mem_re = cached_regex(R"((\.|->|::))" + name + R"(\b)");
    if (std::regex_search(code, *mem_re))
                                             return {SymbolHit::Kind::MemberAccess, "mem_re"};
    // name used as an object: name. or name-> (accessing a sub-member)
    try {
        auto obj_re = cached_regex("\\b" + name + R"(\s*(\.|->))");
        if (std::regex_search(code, *obj_re))
                                         return {SymbolHit::Kind::MemberAccess, "obj_re"};
    } catch (...) {}
    return {SymbolHit::Kind::Mention, "mention_fallthrough"};
}

// Find the enclosing method name for the (in Foo::bar) annotation by scanning
// backward for a method-definition header that opens the scope containing idx.
// Conservative: only returns qualified method names (Class::method), since free
// function headers are too easily confused with calls/control flow. Returns ""
// when no confident enclosing method is found.
std::string enclosing_method(const std::vector<std::string>& lines, int idx) {
    int depth = 0;  // net unclosed '{' between idx and the current scan line
    for (int i = idx; i >= 0; i--) {
        const std::string& l = lines[i];
        int opens = 0, closes = 0;
        for (char c : l) {
            if (c == '{') opens++;
            else if (c == '}') closes++;
        }
        // A method definition header that opens a scope covering idx: it has
        // more '{' than '}' and, scanning back from idx, we haven't closed it.
        static const std::regex method_hdr(
            R"(^\w[\w:&*<>,\s]*\s+(\w+)::(\w+)\s*\([^)]*\)\s*(const)?\s*\{?)");
        std::smatch m;
        if (std::regex_search(l, m, method_hdr) && opens > closes &&
            depth - (opens - closes) < 0) {
            return std::string(m[1]) + "::" + std::string(m[2]);
        }
        depth += opens - closes;
    }
    return "";
}

} // namespace

class SymbolsTool : public Tool {
public:
    std::string name() const override { return "symbols"; }
    bool truncates_output() const override { return true; }
    std::string description() const override {
        return "Find C/C++ symbol definitions and references. Skips comments/strings "
               "and classifies hits. Faster than grep for tracing fields and functions. "
               "query: \"definition\", \"references\", or \"callers\".";
    }
    nlohmann::json input_schema() const override {
        return {
            {"type", "object"},
            {"properties", {
                {"name",    {{"type", "string"}, {"description", "Symbol name to search for."}}},
                {"query",   {{"type", "string"}, {"enum", {"definition", "references", "callers"}},
                             {"description", "\"definition\": find where name is defined. \"references\": every occurrence with classification. \"callers\": usage sites only (call + member_access)."}}},
                {"path",    {{"type", "string"}, {"description", "File or directory to scope the search. Absolute, or relative to the project directory. Default: project directory."}}},
                {"include", {{"type", "string"}, {"description", "Filename glob filter overriding the default source-extension set, e.g. '*.cpp'."}}},
                {"verbose", {{"type", "boolean"}, {"description", "When true, appends [matched: <pattern>] to each hit line showing which regex branch produced the classification. Useful for debugging misclassifications."}}}
            }},
            {"required", nlohmann::json::array({"name", "query"})}
        };
    }
    std::string required_permission() const override { return "read"; }
    std::string resource(const nlohmann::json& input, const ToolContext& ctx) const override {
        if (input.contains("path") && input["path"].is_string()) {
            std::string p = input["path"].get<std::string>();
            if (!p.empty()) return resolve_path(p, ctx.working_dir);
        }
        return ctx.working_dir.empty() ? "." : ctx.working_dir;
    }

    ToolResult execute(const nlohmann::json& input, const ToolContext& ctx) override {
        std::string sym = input.value("name", "");
        if (sym.empty())
            return {false, "", missing_field("symbols", "name", input)};
        std::string query = input.value("query", "");
        if (query != "definition" && query != "references" && query != "callers")
            return {false, "", missing_field("symbols", "query", input)};
        bool verbose = input.value("verbose", false);

        std::string root;
        if (input.contains("path") && input["path"].is_string()) {
            std::string p = input["path"].get<std::string>();
            root = p.empty() ? ctx.working_dir : resolve_path(p, ctx.working_dir);
        } else {
            root = ctx.working_dir.empty() ? "." : ctx.working_dir;
        }
        std::string include_glob = input.value("include", "");

        std::vector<std::string> files;
        walk_source_files(root, include_glob, files);

        const size_t MAX_HITS = 200;
        std::vector<SymbolHit> hits;
        std::regex name_re("\\b" + sym + "\\b");

        for (const std::string& file : files) {
            std::ifstream f(file);
            if (!f.is_open()) continue;
            std::vector<std::string> lines;
            std::string l;
            while (std::getline(f, l)) lines.push_back(l);

            TokenizerState tstate;
            int brace_depth = 0;
            std::vector<std::pair<int, std::string>> class_stack;  // (depth, name)

            for (size_t i = 0; i < lines.size(); i++) {
                std::string code = strip_non_code(lines[i], tstate);
                std::string cls = class_stack.empty() ? "<global>" : class_stack.back().second;

                // Track class/struct scope entry.
                std::smatch cm;
                static const std::regex class_open(R"(^(class|struct)\s+(\w+))");
                if (std::regex_search(code, cm, class_open)) {
                    std::string cname = cm[2];
                    if (cm[1] == "sym" && cm[2] == sym) {
                        // handled below as a hit
                    }
                    class_stack.push_back({brace_depth, cname});
                }

                // Count braces in CODE-only text for scope tracking.
                if (!std::regex_search(code, name_re)) {
                    for (char c : code) {
                        if (c == '{') brace_depth++;
                        else if (c == '}') {
                            brace_depth--;
                            while (!class_stack.empty() && class_stack.back().first >= brace_depth)
                                class_stack.pop_back();
                        }
                    }
                    continue;
                }

                // We have a hit — classify it.
                auto [k, kpat] = classify(code, sym, cls);

                // For definition queries keep definitions + declarations; for
                // callers keep only call + member_access.
                if (query == "definition" &&
                    k != SymbolHit::Kind::Definition &&
                    k != SymbolHit::Kind::Declaration)
                    k = SymbolHit::Kind::Mention;  // dropped below
                if (query == "callers" &&
                    k != SymbolHit::Kind::Call &&
                    k != SymbolHit::Kind::MemberAccess) {
                    // still need brace tracking; skip recording
                    for (char c : code) {
                        if (c == '{') brace_depth++;
                        else if (c == '}') {
                            brace_depth--;
                            while (!class_stack.empty() && class_stack.back().first >= brace_depth)
                                class_stack.pop_back();
                        }
                    }
                    continue;
                }
                if (query == "definition" && k == SymbolHit::Kind::Mention) {
                    for (char c : code) {
                        if (c == '{') brace_depth++;
                        else if (c == '}') {
                            brace_depth--;
                            while (!class_stack.empty() && class_stack.back().first >= brace_depth)
                                class_stack.pop_back();
                        }
                    }
                    continue;
                }

                SymbolHit h;
                h.kind = k;
                h.matched_pattern = kpat;
                h.file = file;
                h.line = static_cast<int>(i + 1);
                h.text = trim(code);
                h.cls  = cls;
                if (k == SymbolHit::Kind::Call || k == SymbolHit::Kind::MemberAccess) {
                    std::string m = enclosing_method(lines, static_cast<int>(i));
                    if (!m.empty()) h.cls = m;  // render as (in method)
                }
                hits.push_back(h);
                if (hits.size() >= MAX_HITS) break;

                for (char c : code) {
                    if (c == '{') brace_depth++;
                    else if (c == '}') {
                        brace_depth--;
                        while (!class_stack.empty() && class_stack.back().first >= brace_depth)
                            class_stack.pop_back();
                    }
                }
            }
            if (hits.size() >= MAX_HITS) break;
        }

        // Sort by (file, line).
        std::sort(hits.begin(), hits.end(), [](const SymbolHit& a, const SymbolHit& b) {
            if (a.file != b.file) return a.file < b.file;
            return a.line < b.line;
        });

        std::set<std::string> files_hit;
        std::string out;
        for (const auto& h : hits) {
            files_hit.insert(h.file);
            out += h.file + ":" + std::to_string(h.line);
            // pad kind column
            std::string k = kind_str(h.kind);
            while (k.size() < 12) k += ' ';
            out += "   " + k;
            if (h.kind == SymbolHit::Kind::Definition) {
                out += "   " + h.text;
            } else if (h.kind == SymbolHit::Kind::Call || h.kind == SymbolHit::Kind::MemberAccess) {
                if (!h.cls.empty() && h.cls != "<global>") out += "   (in " + h.cls + ")";
            }
            if (verbose) out += "   [matched: " + std::string(h.matched_pattern) + "]";
            out += "\n";
        }
        if (hits.size() >= MAX_HITS)
            out += "[truncated]\n";
        out += std::to_string(hits.size()) + " hits in " +
               std::to_string(files_hit.size()) + " files";

        if (hits.empty())
            return {true, "No symbols found for '" + sym + "' (" + query + ")", ""};
        return {true, out, ""};
    }
};

// ---- ProcessTool ----

class ProcessTool : public Tool {
    static int parse_signal(const std::string& name) {
        if (name == "TERM" || name == "15") return SIGTERM;
        if (name == "KILL" || name == "9")  return SIGKILL;
        if (name == "HUP"  || name == "1")  return SIGHUP;
        if (name == "INT"  || name == "2")  return SIGINT;
        if (name == "USR1" || name == "10") return SIGUSR1;
        if (name == "USR2" || name == "12") return SIGUSR2;
        if (name == "STOP" || name == "19") return SIGSTOP;
        if (name == "CONT" || name == "18") return SIGCONT;
        return -1;
    }

public:
    std::string name() const override { return "process"; }
    bool truncates_output() const override { return true; }
    std::string description() const override {
        return "Inspect and manage running processes. "
               "Actions: \"list\" — show running processes (optional \"filter\" substring match on name); "
               "\"kill\" — send a signal to a process by \"pid\" (default signal: TERM; "
               "supported: TERM, KILL, HUP, INT, USR1, USR2, STOP, CONT); "
               "\"check_port\" — show which process (if any) is listening on \"port\".";
    }
    nlohmann::json input_schema() const override {
        return {
            {"type", "object"},
            {"properties", {
                {"action", {{"type", "string"}, {"enum", {"list", "kill", "check_port"}},
                            {"description", "Action to perform."}}},
                {"filter", {{"type", "string"}, {"description", "Substring filter on process name (list only)."}}},
                {"pid",    {{"type", "integer"}, {"description", "Process ID to signal (kill only)."}}},
                {"signal", {{"type", "string"}, {"description", "Signal name or number (kill only, default: TERM)."}}},
                {"port",   {{"type", "integer"}, {"description", "TCP/UDP port number (check_port only)."}}}
            }},
            {"required", nlohmann::json::array({"action"})}
        };
    }
    std::string required_permission() const override { return "process"; }
    std::string resource(const nlohmann::json& input, const ToolContext&) const override {
        std::string action = input.value("action", "");
        if (action == "kill" && input.contains("pid"))
            return "pid:" + std::to_string(input["pid"].get<int>());
        if (action == "check_port" && input.contains("port"))
            return "port:" + std::to_string(input["port"].get<int>());
        return action;
    }

    ToolResult execute(const nlohmann::json& input, const ToolContext& ctx) override {
        std::string action = input.value("action", "");
        if (action.empty())
            return {false, "", missing_field("process", "action", input)};

        if (action == "list") {
            std::string filter = input.value("filter", "");
            util::SubprocessResult r = util::run_subprocess("ps", ".", 30,
                                                            ctx.interrupt, {},
                                                            kToolCollectCap);
            std::string raw = r.output;
            mark_collected_cut(raw, r.truncated);
            if (r.timed_out || r.interrupted)
                return {false, raw, r.timed_out ? "ps timed out" : "ps interrupted"};

            if (filter.empty())
                return {true, raw, ""};

            // Keep the header line plus any line containing the filter string
            std::string header, out;
            std::istringstream ss(raw);
            std::string line;
            bool first = true;
            while (std::getline(ss, line)) {
                if (first) { header = line + "\n"; first = false; continue; }
                if (line.find(filter) != std::string::npos)
                    out += line + "\n";
            }
            return {true, out.empty() ? "(no matching processes)" : header + out, ""};
        }

        if (action == "kill") {
            if (!input.contains("pid") || !input["pid"].is_number_integer())
                return {false, "", "process kill: \"pid\" (integer) is required"};
            int pid = input["pid"].get<int>();
            std::string sig_name = input.value("signal", "TERM");
            int sig = parse_signal(sig_name);
            if (sig < 0)
                return {false, "", "process kill: unknown signal: " + sig_name};
            if (::kill(static_cast<pid_t>(pid), sig) != 0)
                return {false, "", "kill(" + std::to_string(pid) + ", " + sig_name + ") failed: " + strerror(errno)};
            return {true, "Signal " + sig_name + " sent to pid " + std::to_string(pid), ""};
        }

        if (action == "check_port") {
            if (!input.contains("port") || !input["port"].is_number_integer())
                return {false, "", "process check_port: \"port\" (integer) is required"};
            int port = input["port"].get<int>();
            util::SubprocessResult r = util::run_subprocess("netstat -n", ".", 30,
                                                            ctx.interrupt, {},
                                                            kToolCollectCap);
            std::string raw = r.output;
            mark_collected_cut(raw, r.truncated);
            if (r.timed_out || r.interrupted)
                return {false, raw,
                        r.timed_out ? "netstat timed out" : "netstat interrupted"};

            std::string port_str = ":" + std::to_string(port);
            std::string out;
            std::istringstream ss(raw);
            std::string line;
            bool first = true;
            while (std::getline(ss, line)) {
                if (first) { out += line + "\n"; first = false; continue; }
                if (line.find(port_str) != std::string::npos)
                    out += line + "\n";
            }
            return {true, out.size() <= (out.find('\n') + 1) ? "Nothing listening on port " + std::to_string(port) : out, ""};
        }

        return {false, "", "process: unknown action: " + action};
    }
};

// Registration function
// ---- screenshot tool ----

// Parse width/height from a PNG file's IHDR chunk (bytes 16-23, big-endian).
// Returns false when unreadable or missing the PNG signature.
static bool png_dimensions(const std::string& path, int& width, int& height) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::array<unsigned char, 24> hdr{};
    f.read(reinterpret_cast<char*>(hdr.data()), hdr.size());
    if (f.gcount() < 24) return false;
    static const unsigned char kSig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    if (memcmp(hdr.data(), kSig, 8) != 0) return false;
    width  = (hdr[16] << 24) | (hdr[17] << 16) | (hdr[18] << 8) | hdr[19];
    height = (hdr[20] << 24) | (hdr[21] << 16) | (hdr[22] << 8) | hdr[23];
    return true;
}

class ScreenshotTool : public Tool {
public:
    std::string name() const override { return "screenshot"; }
    std::string description() const override {
        return "Capture the current screen (or the active window) to a PNG in the"
               " temporary directory and attach it to the conversation so you can"
               " see it. Use it to inspect GUI programs you are building or"
               " debugging, read error dialogs, or verify visual output.";
    }
    nlohmann::json input_schema() const override {
        return {
            {"type", "object"},
            {"properties", {
                {"window", {{"type", "boolean"},
                    {"description", "Capture the active window instead of the whole screen (default false)"}}},
                {"delay", {{"type", "integer"},
                    {"description", "Seconds to wait before capturing, 0-10 (default 0) — lets windows finish drawing"}}}},
            },
        };
    }
    std::string resource(const nlohmann::json&, const ToolContext&) const override {
        return "screen";
    }
    ToolResult execute(const nlohmann::json& input, const ToolContext& ctx) override {
        ToolResult r;
        BPath temp_path;
        std::string tmp = "/tmp";
        if (find_directory(B_SYSTEM_TEMP_DIRECTORY, &temp_path) == B_OK
                && temp_path.Path())
            tmp = temp_path.Path();
        std::string path = tmp + "/haicode_shot_"
                         + std::to_string(util::now_ms()) + "_"
                         + std::to_string((long)getpid()) + ".png";

        bool window = input.value("window", false);
        int delay = input.value("delay", 0);
        if (delay < 0) delay = 0;
        if (delay > 10) delay = 10;

        std::string cmd = "screenshot --silent --format=png";
        if (window) cmd += " --window";
        if (delay > 0) cmd += " --delay=" + std::to_string(delay);
        cmd += " " + sq(path);

        util::SubprocessResult spr = util::run_subprocess(cmd, ".", 15,
                                                          ctx.interrupt);
        std::string stderr_text = spr.output;
        if (spr.truncated) stderr_text += "\n[output truncated]";

        // The system CLI returns nonzero exit codes even on success (B_OK
        // errors reported through its own error path), so validate the output
        // file instead of the exit status.
        std::ifstream f(path, std::ios::binary);
        if (!f) {
            r.success = false;
            r.error = "screenshot: no image was written"
                    + (stderr_text.empty() ? "" : (": " + stderr_text));
            return r;
        }
        std::string raw((std::istreambuf_iterator<char>(f)),
                         std::istreambuf_iterator<char>());
        f.close();
        if (raw.size() < 24 || memcmp(raw.data(), "\x89PNG\r\n\x1a\n", 8) != 0) {
            r.success = false;
            r.error = "screenshot: output is not a valid PNG"
                    + (stderr_text.empty() ? "" : (": " + stderr_text));
            remove(path.c_str());
            return r;
        }
        // Same cap as GUI image attachments — larger captures would dominate
        // the context window.
        static const size_t MAX_IMAGE = 4 * 1024 * 1024;
        if (raw.size() > MAX_IMAGE) {
            r.success = false;
            r.error = "screenshot: captured image is " + std::to_string(raw.size())
                    + " bytes, over the 4 MB attachment cap. Retry with window=true"
                      " to capture only the active window.";
            remove(path.c_str());
            return r;
        }

        int w = 0, h = 0;
        png_dimensions(path, w, h);

        // Reserved "attachments" key: the engine strips this array from the
        // output and persists it on the tool_result row so the image reaches
        // the model as an image block (survives /tmp cleanup).
        nlohmann::json out;
        out["summary"] = "Screenshot saved to " + path + " ("
                       + std::to_string(w) + "x" + std::to_string(h)
                       + ", image/png) — attached to context.";
        out["attachments"] = nlohmann::json::array({
            {{"media_type", "image/png"}, {"path", path},
             {"data_b64", util::base64_encode(raw)}}
        });
        r.output = out.dump();
        return r;
    }
};

class DateTimeTool : public Tool {
public:
    std::string name() const override { return "date_time"; }
    std::string description() const override {
        return "Get the current date and time, including local time with UTC offset, "
               "UTC time, timezone, and Unix timestamp. No parameters required.";
    }
    nlohmann::json input_schema() const override {
        return {{"type", "object"}, {"properties", nlohmann::json::object()},
                {"additionalProperties", false}};
    }
    std::string resource(const nlohmann::json&, const ToolContext&) const override {
        return "current time";
    }
    ToolResult execute(const nlohmann::json& input, const ToolContext&) override {
        if (!input.is_object() || !input.empty())
            return {false, "", "date_time: expected an empty object (no parameters)"};

        const std::time_t now = std::time(nullptr);
        std::tm local{}, utc{};
        if (now == static_cast<std::time_t>(-1)
                || !localtime_r(&now, &local) || !gmtime_r(&now, &utc))
            return {false, "", "date_time: unable to obtain current date and time"};

        char local_text[32], utc_text[32], offset[16], timezone[128]{};
        if (!std::strftime(local_text, sizeof(local_text), "%Y-%m-%dT%H:%M:%S", &local)
                || !std::strftime(utc_text, sizeof(utc_text), "%Y-%m-%dT%H:%M:%SZ", &utc))
            return {false, "", "date_time: unable to format current date and time"};
        if (!std::strftime(timezone, sizeof(timezone), "%Z", &local))
            timezone[0] = '\0';

        // Haiku strftime(%z) renders negative offsets as unsigned values.
        const long offset_minutes = static_cast<long>(local.tm_gmtoff) / 60;
        const long magnitude = offset_minutes < 0 ? -offset_minutes : offset_minutes;
        const int length = std::snprintf(offset, sizeof(offset), "%c%02ld:%02ld",
            offset_minutes < 0 ? '-' : '+', magnitude / 60, magnitude % 60);
        if (length != 6)
            return {false, "", "date_time: unable to format UTC offset"};
        nlohmann::json output = {
            {"local", std::string(local_text) + offset},
            {"utc", utc_text},
            {"timezone", timezone},
            {"unix_timestamp", now}
        };
        return {true, output.dump(), ""};
    }
};

void register_builtin_tools(ToolRegistry& registry) {
    registry.register_tool(std::make_shared<DateTimeTool>());
    registry.register_tool(std::make_shared<BashTool>());
    registry.register_tool(std::make_shared<ReadTool>());
    registry.register_tool(std::make_shared<WriteTool>());
    registry.register_tool(std::make_shared<EditTool>());
    registry.register_tool(std::make_shared<GlobTool>());
    registry.register_tool(std::make_shared<GrepTool>());
    registry.register_tool(std::make_shared<LsTool>());
    registry.register_tool(std::make_shared<ExternalTerminalTool>());
    registry.register_tool(std::make_shared<ProposePlanTool>());
    registry.register_tool(std::make_shared<DiscardPlanTool>());
    registry.register_tool(std::make_shared<WriteAgentsMdTool>());
    registry.register_tool(std::make_shared<TodoWriteTool>());
    registry.register_tool(std::make_shared<AskUserTool>());
    registry.register_tool(std::make_shared<DiffTool>());
    registry.register_tool(std::make_shared<GitTool>());
    registry.register_tool(std::make_shared<FindTool>());
    registry.register_tool(std::make_shared<SymbolsTool>());
    registry.register_tool(std::make_shared<ProcessTool>());
    registry.register_tool(std::make_shared<ScreenshotTool>());
    // web_search and web_extract live in web_tools.cpp; pull them in through
    // their own registration entry point so this file doesn't need to know
    // about HttpClient.
    register_web_tools(registry);
}

} // namespace haicode
