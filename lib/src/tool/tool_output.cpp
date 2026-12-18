#include <haicode/tool_output.h>
#include <haicode/config.h>
#include <haicode/tool.h>
#include <haicode/util.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <FindDirectory.h>
#include <Path.h>

namespace haicode {

size_t count_lines(const std::string& text) {
    if (text.empty()) return 0;
    size_t n = 0;
    for (char c : text)
        if (c == '\n') ++n;
    // A trailing newline terminates the last line; anything after the last
    // newline is one more, unterminated line.
    if (text.back() != '\n') ++n;
    return n;
}

ToolOutputLimits clamp_tool_output_limits(ToolOutputLimits limits) {
    if (limits.max_lines < kToolOutputMinLines) limits.max_lines = kToolOutputMinLines;
    if (limits.max_lines > kToolOutputMaxLines) limits.max_lines = kToolOutputMaxLines;
    if (limits.max_bytes < kToolOutputMinBytes) limits.max_bytes = kToolOutputMinBytes;
    if (limits.max_bytes > kToolOutputMaxBytes) limits.max_bytes = kToolOutputMaxBytes;
    return limits;
}

ToolOutputLimits tool_output_limits(const AppConfig* config) {
    ToolOutputLimits limits;
    if (config) {
        limits.max_lines = config->tool_output_max_lines;
        limits.max_bytes = static_cast<size_t>(config->tool_output_max_bytes);
    }
    return clamp_tool_output_limits(limits);
}

bool tool_output_exceeds(const std::string& text, const ToolOutputLimits& limits) {
    return text.size() > limits.max_bytes
        || count_lines(text) > static_cast<size_t>(limits.max_lines);
}

std::string format_bytes(size_t bytes) {
    char buf[32];
    if (bytes < 1024) {
        std::snprintf(buf, sizeof(buf), "%zu B", bytes);
    } else if (bytes < 1024 * 1024) {
        std::snprintf(buf, sizeof(buf), "%zu KB", (bytes + 1023) / 1024);
    } else {
        std::snprintf(buf, sizeof(buf), "%.1f MB",
                      static_cast<double>(bytes) / (1024.0 * 1024.0));
    }
    return buf;
}

namespace {

// Largest offset <= `pos` that does not split a UTF-8 sequence (backs up
// over continuation bytes). The text is assumed valid UTF-8.
size_t utf8_boundary(const std::string& text, size_t pos) {
    while (pos > 0 && pos < text.size()
           && (static_cast<unsigned char>(text[pos]) & 0xC0) == 0x80)
        --pos;
    return pos;
}

// Byte offset of the start of every line; `starts[n]` is the end of the
// text. Line i (0-based) spans [starts[i], starts[i+1]) incl. its newline.
std::vector<size_t> line_starts(const std::string& text) {
    std::vector<size_t> starts;
    starts.push_back(0);
    for (size_t i = 0; i < text.size(); ++i)
        if (text[i] == '\n' && i + 1 < text.size()) starts.push_back(i + 1);
    starts.push_back(text.size());
    return starts;
}

std::string cut_note(size_t from, size_t to, size_t total,
                     const std::string& total_size, const std::string& saved_note) {
    if (total == 1)
        return "[one line of " + total_size + " cut in the middle; " + saved_note + "]";
    if (from > to)
        return "[parts of " + std::to_string(total) + " lines cut ("
             + total_size + "); " + saved_note + "]";
    return "[lines " + std::to_string(from) + "\u2013" + std::to_string(to) + " of "
         + std::to_string(total) + " cut (" + total_size + "); " + saved_note + "]";
}

} // namespace

TruncatedOutput truncate_tool_output(const std::string& text,
                                     const ToolOutputLimits& limits,
                                     const std::string& saved_note) {
    TruncatedOutput out;
    if (!tool_output_exceeds(text, limits)) {
        out.shown = text;
        return out;
    }

    const size_t total = count_lines(text);
    const std::vector<size_t> starts = line_starts(text);
    const std::string total_size = format_bytes(text.size());
    // Reserve enough room for any range of this input, including partial lines.
    const size_t note_bytes = 2 + std::max(
        cut_note(total, total, total, total_size, saved_note).size(),
        cut_note(2, 1, total, total_size, saved_note).size());
    const size_t budget = limits.max_bytes > note_bytes ? limits.max_bytes - note_bytes : 0;

    size_t head_lines = total == 1 ? 1 : total / 2;
    size_t tail_first = total / 2;
    const size_t line_budget = static_cast<size_t>(limits.max_lines) - 1;
    auto head_size = [&] { return starts[head_lines]; };
    auto tail_size = [&] { return text.size() - starts[tail_first]; };
    while (total > 1 && (head_size() + tail_size() > budget
                         || head_lines + total - tail_first > line_budget)) {
        if (head_lines > 1 && (tail_first == total - 1 || head_size() >= tail_size()))
            --head_lines;
        else if (tail_first < total - 1)
            ++tail_first;
        else
            break;
    }

    size_t head_bytes = head_size(), tail_bytes = tail_size();
    if (total == 1 || head_bytes + tail_bytes > budget) {
        // Only the first and last lines remain. Keep a prefix and a suffix,
        // sharing the same line when the input has no line break.
        head_bytes = std::min(head_bytes, budget / 2);
        tail_bytes = std::min(tail_bytes, budget - head_bytes);
        head_bytes = std::min(head_size(), budget - tail_bytes);
    }
    const std::string note = cut_note(head_lines + 1, tail_first, total, total_size, saved_note);
    if (total > 1 && head_lines < tail_first) {
        out.cut_from_line = head_lines + 1;
        out.cut_to_line = tail_first;
    }
    std::string head = text.substr(0, utf8_boundary(text, head_bytes));
    size_t tail_start = text.size() - tail_bytes;
    size_t tail_boundary = utf8_boundary(text, tail_start);
    if (tail_boundary != tail_start) {
        // Backing up can add bytes. Skip the entire split character instead.
        do { ++tail_start; } while (utf8_boundary(text, tail_start) == tail_boundary);
    }
    std::string tail = text.substr(tail_start);

    std::string shown;
    shown.reserve(head.size() + note.size() + tail.size() + 2);
    shown += head;
    if (!shown.empty() && shown.back() != '\n') shown += '\n';
    shown += note;
    shown += '\n';
    shown += tail;

    out.shown = std::move(shown);
    out.truncated = true;
    out.cut_bytes = text.size() - head.size() - tail.size();
    out.total_lines = total;
    return out;
}

void limit_text_tool_result(ToolResult& r, ToolOutputLimits limits,
                            const std::string& session_id, std::string stem) {
    auto cut = [&](std::string& text) {
        if (!tool_output_exceeds(text, limits)) return;
        for (char& c : stem)
            if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-'))
                c = '_';
        std::string path, error;
        std::string note = save_tool_output(session_id, stem, text, path, error)
            ? "full output saved to " + path + " \u2014 use read with offset/limit or grep"
            : "full output not saved: " + error;
        text = truncate_tool_output(text, limits, note).shown;
        r.output_limited = true;
    };

    if (r.success || r.error.empty()) {
        cut(r.output);
    } else if (r.output.empty()) {
        cut(r.error);
    } else if (r.error == r.output) {
        r.output.clear();
        cut(r.error);
    } else {
        const size_t error_bytes = r.error.size() + 1;
        const size_t error_lines = count_lines(r.error) + (r.error.back() == '\n');
        if (error_bytes <= limits.max_bytes / 2
                && error_lines <= static_cast<size_t>(limits.max_lines / 2)) {
            limits.max_bytes -= error_bytes;
            limits.max_lines -= static_cast<int>(error_lines);
            cut(r.output);
        } else if (r.output.size() + error_bytes > limits.max_bytes
                || count_lines(r.output) + error_lines > static_cast<size_t>(limits.max_lines)) {
            // An unusually large error and its output share one cut and one file.
            r.error += "\n" + r.output;
            r.output.clear();
            cut(r.error);
        }
    }
}

// ---- Storage ----

static std::string g_dir_override;

void set_tool_output_dir_for_testing(const std::string& dir) {
    g_dir_override = dir;
}

static std::string find_user_data_dir() {
    BPath p;
    if (find_directory(B_USER_DATA_DIRECTORY, &p) != B_OK || !p.Path())
        return "";
    return p.Path();
}

std::string tool_output_dir() {
    if (!g_dir_override.empty()) return g_dir_override;
    std::string base = find_user_data_dir();
    if (base.empty()) return "";
    while (!base.empty() && base.back() == '/') base.pop_back();
    return base + "/haicode/tool-output";
}

std::string tool_output_session_dir(const std::string& session_id) {
    if (session_id.empty()) return "";
    std::string dir = tool_output_dir();
    if (dir.empty()) return "";
    // Session ids are engine-generated (prefix + digits); refuse anything
    // that could escape the folder.
    if (session_id.find('/') != std::string::npos || session_id == "."
            || session_id.find("..") != std::string::npos)
        return "";
    return dir + "/" + session_id;
}

// Recursive removal that never follows a symlink: directories are entered,
// everything else (links included) is unlinked as itself.
static bool remove_tree(const std::string& path, std::string& error) {
    struct stat st{};
    if (lstat(path.c_str(), &st) != 0) return errno == ENOENT;
    if (!S_ISDIR(st.st_mode)) {
        if (unlink(path.c_str()) == 0) return true;
        error = "could not remove " + path + ": " + strerror(errno);
        return false;
    }
    if (DIR* d = opendir(path.c_str())) {
        while (struct dirent* ent = readdir(d)) {
            std::string name = ent->d_name;
            if (name == "." || name == "..") continue;
            remove_tree(path + "/" + name, error);
        }
        closedir(d);
    }
    if (rmdir(path.c_str()) != 0) {
        error = "could not remove " + path + ": " + strerror(errno);
        return false;
    }
    return true;
}

std::string remove_tool_output_dir(const std::string& session_id) {
    std::string dir = tool_output_session_dir(session_id);
    if (dir.empty())
        return session_id.empty() ? "" : "cannot locate the tool-output directory";
    std::string error;
    remove_tree(dir, error);
    return error;
}

static bool make_dirs(const std::string& path, std::string& error) {
    std::string cur;
    for (size_t i = 0; i <= path.size(); ++i) {
        if (i == path.size() || path[i] == '/') {
            cur = path.substr(0, i);
            if (cur.empty() || cur == "/") continue;
            if (mkdir(cur.c_str(), 0700) != 0 && errno != EEXIST) {
                error = "cannot create " + cur + ": " + strerror(errno);
                return false;
            }
        }
    }
    return true;
}

bool save_tool_output(const std::string& session_id,
                      const std::string& stem,
                      const std::string& text,
                      std::string& path_out,
                      std::string& error) {
    path_out.clear();
    error.clear();
    if (stem.empty() || stem.find('/') != std::string::npos
            || stem.find("..") != std::string::npos) {
        error = "invalid file name for saved tool output";
        return false;
    }
    std::string dir = tool_output_session_dir(session_id);
    if (dir.empty()) {
        error = session_id.empty() ? "no session to save tool output for"
                                   : "cannot locate the tool-output directory";
        return false;
    }
    if (!make_dirs(dir, error)) return false;
    std::string path = dir + "/" + stem + ".txt";
    std::string err = util::atomic_write_file(path, text, 0600);
    if (!err.empty()) {
        error = err;
        return false;
    }
    path_out = path;
    return true;
}

int sweep_orphan_dirs(const std::string& dir,
                      const std::set<std::string>& live_ids,
                      std::string& error) {
    error.clear();
    if (dir.empty()) return 0;
    DIR* d = opendir(dir.c_str());
    if (!d) {
        if (errno == ENOENT) return 0;
        error = "Cannot open " + dir + ": " + strerror(errno);
        return 0;
    }
    int removed = 0;
    while (struct dirent* ent = readdir(d)) {
        std::string name = ent->d_name;
        if (name == "." || name == "..") continue;
        if (live_ids.count(name)) continue;
        std::string path = dir + "/" + name;
        struct stat st{};
        if (lstat(path.c_str(), &st) != 0) continue;
        // Only directories are session folders; a symlink is unlinked as
        // itself, never followed into its target.
        if (S_ISLNK(st.st_mode)) {
            if (unlink(path.c_str()) == 0) ++removed;
            continue;
        }
        if (!S_ISDIR(st.st_mode)) continue;
        std::string err;
        if (remove_tree(path, err)) ++removed;
        else error = err;
    }
    closedir(d);
    return removed;
}

} // namespace haicode
