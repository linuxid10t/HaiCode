#include <haicode/tool_output.h>
#include <haicode/config.h>
#include <haicode/util.h>

#include <algorithm>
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

// The note placed where the middle was. `from`/`to` are the 1-based
// inclusive removed range; `from == 0` renders a same-length placeholder for
// the first split pass (the range depends on the note's own length). A
// single oversized line (to == 0 with from == 1) was trimmed at both ends
// rather than having whole lines removed.
std::string cut_note(size_t from, size_t to, size_t total,
                     const std::string& total_size, const std::string& saved_note) {
    if (from == 0 || (to == 0 && from != 1))
        return "[lines 0000\u20130000 of " + std::to_string(total) + " cut ("
             + total_size + "); " + saved_note + "]";
    if (to == 0)
        return "[one line of " + total_size + " cut in the middle; " + saved_note + "]";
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
    // The note names the removed range, which depends on the note's own
    // length. Start from a same-length placeholder and refine until the
    // range stops moving (it converges in two or three passes; the bound
    // keeps a pathological digit-length oscillation finite).
    std::string note = cut_note(0, 0, total, total_size, saved_note);

    // Kept lines: head [0, head_lines) and tail [tail_first, total), both
    // 0-based with the tail's first line index. Removed: the lines between.
    // Each side's LAST line may be kept only in part (head_bytes/tail_bytes
    // cap it at a UTF-8 boundary) when a single line is too big to keep
    // whole — a line is never dropped whole for being long, so the first and
    // last bytes of the input always reach the model.
    size_t head_lines = 0, tail_first = 0;
    size_t head_bytes = 0, tail_bytes = 0;   // room granted to the partial line
    size_t budget = 0;

    for (int pass = 0; pass < 4; ++pass) {
        head_lines = total / 2;
        tail_first = total / 2;
        const size_t note_bytes = note.size() + 2;  // note + framing newlines
        budget = limits.max_bytes > note_bytes ? limits.max_bytes - note_bytes : 0;
        // The note is itself one line of the shown text.
        const size_t line_budget = static_cast<size_t>(limits.max_lines) > 0
            ? static_cast<size_t>(limits.max_lines) - 1 : 0;

        // Whole lines kept on each side (the partial line excluded). With a
        // single line the head and the tail SHARE it (a prefix and a
        // suffix), so both ends of the input survive.
        auto head_whole = [&]() { return head_lines <= 1 ? 0 : starts[head_lines - 1]; };
        auto tail_whole = [&]() { return tail_first + 1 >= total ? 0 : text.size() - starts[tail_first + 1]; };
        // The boundary (partially kept) line on each side: the head's is
        // line head_lines-1 (line 0 when total == 1); the tail's is line
        // tail_first.
        auto head_edge = [&]() -> size_t {
            size_t ln = total == 1 ? 0 : head_lines - 1;
            if (total == 0 || (total > 1 && head_lines == 0)) return 0;
            return starts[ln + 1] - starts[ln];
        };
        auto tail_edge = [&]() -> size_t {
            if (total == 0 || tail_first >= total) return 0;
            return starts[tail_first + 1] - starts[tail_first];
        };
        auto kept_lines = [&]() { return head_lines + (total - tail_first); };

        // Shrink: give up whole lines until the whole lines fit both limits.
        // The side over its half of the byte budget gives up a line; when
        // neither is over (only the LINE limit binds) drop from the longer
        // side so the kept ends stay balanced. A side never gives up its
        // LAST line: that line is kept (trimmed in part below), so the first
        // and last bytes of the input always survive.
        while (total > 1 && kept_lines() > 0
               && (head_whole() + tail_whole() + head_edge() + tail_edge() > budget
                   || kept_lines() > line_budget)) {
            bool can_drop_head = head_lines > 1;
            bool can_drop_tail = tail_first + 1 < total && tail_first + 1 > head_lines;
            bool drop_head;
            if (!can_drop_head && !can_drop_tail) break;
            else if (!can_drop_head) drop_head = false;
            else if (!can_drop_tail) drop_head = true;
            else {
                size_t half = budget / 2;
                bool head_over = head_whole() > half;
                bool tail_over = tail_whole() > half;
                if (head_over != tail_over) drop_head = head_over;
                else drop_head = head_whole() >= tail_whole();
            }
            if (drop_head) --head_lines;
            else ++tail_first;
        }
        // Single line: both ends keep a share of it.
        if (total == 1) { head_lines = 0; tail_first = 0; }

        // Grant the two edge lines their partial room: each side gets its
        // whole lines plus whatever is left of its half of the budget (the
        // spare of a shorter side flows to the other), capped by the edge
        // line's own size. One shared line (total == 1): the two parts must
        // not overlap, so together they take at most the line's size.
        size_t half = budget / 2;
        size_t head_cap = head_edge(), tail_cap = tail_edge();
        if (total == 1 && head_cap + tail_cap > head_edge()) tail_cap = head_cap = head_edge() / 2;
        size_t head_room = head_whole() >= half ? 0 : std::min(half - head_whole(), head_cap);
        size_t tail_room = tail_whole() >= half ? 0 : std::min(half - tail_whole(), tail_cap);
        // Re-distribute whatever the caps left unused.
        size_t used = head_whole() + head_room + tail_whole() + tail_room;
        size_t spare = budget > used ? budget - used : 0;
        if (spare > 0 && total > 1) {
            size_t head_more = std::min(spare, head_cap - head_room);
            head_room += head_more;
            spare -= head_more;
            tail_room += std::min(spare, tail_cap - tail_room);
        }
        head_bytes = head_whole() + head_room;
        tail_bytes = tail_whole() + tail_room;

        std::string next = cut_note(head_lines + 1, tail_first, total, total_size, saved_note);
        out.cut_from_line = head_lines + 1;
        out.cut_to_line = tail_first;
        if (next == note) break;
        note = std::move(next);
    }

    // Head: the kept whole lines, then a prefix of the edge line at a UTF-8
    // boundary. Tail: a suffix of the edge line (its boundary back-off only
    // ever moves the start EARLIER, so it can outgrow its room by a few
    // bytes at most — re-clamped below), then the kept whole lines.
    std::string head = text.substr(0, utf8_boundary(text, head_bytes));
    std::string tail;
    if (tail_bytes > 0) {
        size_t begin = utf8_boundary(text, text.size() - tail_bytes);
        // utf8_boundary backed begin up to a character start, which may have
        // handed the tail more than its room; take that back off the front.
        if (text.size() - begin > tail_bytes)
            begin = utf8_boundary(text, begin + (text.size() - begin - tail_bytes));
        tail = text.substr(begin);
    }
    // Final guard: both ends together must fit the budget, note included.
    if (head.size() + tail.size() > budget) {
        if (head.size() > budget / 2) head = text.substr(0, utf8_boundary(text, budget / 2));
        size_t tail_room = budget > head.size() ? budget - head.size() : 0;
        if (tail.size() > tail_room) {
            size_t begin = utf8_boundary(text, text.size() - tail_room);
            tail = text.substr(begin);
        }
    }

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
