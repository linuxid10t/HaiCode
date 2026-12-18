// Per-result tool output limits (tool_output.h): the middle cut keeps the
// start and the end at line boundaries within the byte/line budget, the note
// names the removed range and the saved file, cuts never split UTF-8, and
// the storage helpers (paths, owner-only save, orphan sweep) behave.
#include <haicode/tool_output.h>
#include <haicode/config.h>
#include <haicode/util.h>
#include "test_check.h"

#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <set>
#include <sstream>
#include <string>

using namespace haicode;

#define CHECK(cond, msg) \
    do { if (!(cond)) { std::cerr << "[FAIL] " << (msg) << "\n"; return false; } } while(0)

static std::string make_lines(size_t n, const char* prefix = "line") {
    std::string s;
    for (size_t i = 1; i <= n; ++i)
        s += std::string(prefix) + " " + std::to_string(i) + "\n";
    return s;
}

static std::string read_file(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

static void write_file(const std::string& path, const std::string& content) {
    std::ofstream f(path, std::ios::binary);
    TEST_REQUIRE(f.is_open(), "open " + path);
    f.write(content.data(), static_cast<std::streamsize>(content.size()));
}

// ---- count_lines ----

static bool count_lines_edges() {
    CHECK(count_lines("") == 0, "empty → 0");
    CHECK(count_lines("a") == 1, "no trailing newline → 1");
    CHECK(count_lines("a\n") == 1, "trailing newline → 1");
    CHECK(count_lines("a\nb") == 2, "a\\nb → 2");
    CHECK(count_lines("a\nb\n") == 2, "a\\nb\\n → 2");
    CHECK(count_lines("\n") == 1, "one empty line → 1");
    CHECK(count_lines("\n\n\n") == 3, "three empty lines → 3");
    std::cout << "[OK] count_lines edge cases\n";
    return true;
}

// ---- tool_output_limits ----

static bool limits_defaults_and_clamp() {
    auto d = tool_output_limits(nullptr);
    CHECK(d.max_lines == 2000 && d.max_bytes == 50 * 1024, "null config → defaults");
    AppConfig cfg;
    CHECK(tool_output_limits(&cfg).max_lines == 2000, "default struct → defaults");
    cfg.tool_output_max_lines = 1;
    cfg.tool_output_max_bytes = 10;
    auto c = tool_output_limits(&cfg);
    CHECK(c.max_lines == kToolOutputMinLines, "lines clamp to the floor");
    CHECK(c.max_bytes == kToolOutputMinBytes, "bytes clamp to the floor");
    cfg.tool_output_max_lines = 999999;
    cfg.tool_output_max_bytes = 99999999;
    c = tool_output_limits(&cfg);
    CHECK(c.max_lines == kToolOutputMaxLines, "lines clamp to the ceiling");
    CHECK(c.max_bytes == kToolOutputMaxBytes, "bytes clamp to the ceiling");
    std::cout << "[OK] tool_output_limits defaults + clamping\n";
    return true;
}

// ---- truncate_tool_output ----

static bool under_limits_unchanged() {
    std::string text = make_lines(50);
    auto r = truncate_tool_output(text, {2000, 50 * 1024}, "saved to X");
    CHECK(!r.truncated, "small text is not truncated");
    CHECK(r.shown == text, "small text passes through byte-identical");
    CHECK(r.cut_from_line == 0 && r.cut_to_line == 0, "no range reported");
    std::cout << "[OK] under both limits → unchanged\n";
    return true;
}

static bool over_lines_only() {
    // 5,000 short lines (well under 50 KiB): only the line limit binds.
    std::string text = make_lines(5000);
    ToolOutputLimits lim{1000, 50 * 1024};
    auto r = truncate_tool_output(text, lim, "full output saved to /p");
    CHECK(r.truncated, "over the line limit → truncated");
    CHECK(count_lines(r.shown) <= static_cast<size_t>(lim.max_lines),
          "shown within the line limit (note included), got "
          + std::to_string(count_lines(r.shown)));
    CHECK(r.shown.find("line 1\n") == 0, "starts with the first line");
    CHECK(r.shown.find("line 5000\n") != std::string::npos, "ends with the last line");
    // Note in the middle, naming the range and the saved file.
    size_t note = r.shown.find("[lines ");
    CHECK(note != std::string::npos, "cut note present");
    CHECK(r.shown.find(" of 5000 cut (", note) != std::string::npos, "note names the total");
    CHECK(r.shown.find("full output saved to /p]", note) != std::string::npos, "note carries the saved text");
    CHECK(r.shown.find("line 1\n") < note && note < r.shown.find("line 5000\n"),
          "note sits between the head and the tail");
    // The reported range is the one actually removed.
    CHECK(r.cut_from_line >= 1 && r.cut_to_line <= 5000 && r.cut_from_line <= r.cut_to_line,
          "reported range is sane");
    CHECK(r.shown.find("line " + std::to_string(r.cut_from_line) + "\n") == std::string::npos,
          "first removed line is not shown");
    CHECK(r.shown.find("line " + std::to_string(r.cut_to_line) + "\n") == std::string::npos,
          "last removed line is not shown");
    CHECK(r.shown.find("line " + std::to_string(r.cut_from_line - 1) + "\n") != std::string::npos,
          "line before the cut is shown");
    CHECK(r.shown.find("line " + std::to_string(r.cut_to_line + 1) + "\n") != std::string::npos,
          "line after the cut is shown");
    std::cout << "[OK] over the line limit only\n";
    return true;
}

static bool over_bytes_only() {
    // A few huge lines: only the byte limit binds.
    std::string text;
    for (int i = 1; i <= 40; ++i)
        text += "row" + std::to_string(i) + " " + std::string(2000, 'a' + (i % 26)) + "\n";
    ToolOutputLimits lim{2000, 8192};
    auto r = truncate_tool_output(text, lim, "saved");
    CHECK(r.truncated, "over the byte limit → truncated");
    CHECK(r.shown.size() <= lim.max_bytes, "shown within the byte limit");
    CHECK(r.shown.find("row1 ") == 0, "starts with the first row");
    CHECK(r.shown.rfind("row40 ") != std::string::npos
              && r.shown.rfind("row40 ") > r.shown.size() - 2200, "ends with the last row");
    CHECK(r.shown.find(" of 40 cut (") != std::string::npos, "note names the total");
    std::cout << "[OK] over the byte limit only (huge lines)\n";
    return true;
}

static bool single_huge_line() {
    // One line larger than the whole budget: no line boundary exists, so
    // the cut keeps a prefix AND a suffix of the line at UTF-8 boundaries,
    // and the result still fits.
    std::string text(64 * 1024, 'x');
    ToolOutputLimits lim{2000, 4096};
    auto r = truncate_tool_output(text, lim, "saved");
    CHECK(r.truncated, "one huge line → truncated");
    CHECK(r.shown.size() <= lim.max_bytes, "shown within the byte limit");
    CHECK(r.shown.find("saved") != std::string::npos, "note present");
    CHECK(r.shown.find("one line of") != std::string::npos, "note says one line was trimmed");
    std::cout << "[OK] single line over the whole budget\n";
    return true;
}

// Regression: long lines were dropped WHOLE by the shrink loop (one side
// emptied to nothing), so the start or the end of the output vanished and
// the post-loop trim could never run. Each case must keep BOTH the first
// and the last bytes of the input, stay within max_bytes, and be valid UTF-8.
static bool huge_lines_keep_both_ends() {
    struct Case { const char* name; std::string text; };
    std::string one(1024 * 1024, 'a');
    std::string two = std::string(40 * 1024, 'b') + "\n" + std::string(40 * 1024, 'c') + "\n";
    std::string ten;
    for (int i = 0; i < 10; ++i) ten += std::string(30 * 1024, 'd' + i) + "\n";
    Case cases[] = {{"one 1 MiB line", one}, {"two 40 KB lines", two}, {"ten 30 KB lines", ten}};
    const ToolOutputLimits lim{2000, 50 * 1024};
    for (const auto& c : cases) {
        auto r = truncate_tool_output(c.text, lim, "saved");
        CHECK(r.truncated, std::string(c.name) + ": truncated");
        CHECK(r.shown.size() <= lim.max_bytes, std::string(c.name) + ": within max_bytes, got "
              + std::to_string(r.shown.size()));
        CHECK(r.shown.size() > lim.max_bytes / 4, std::string(c.name) + ": substantial text kept, got "
              + std::to_string(r.shown.size()));
        // First and last bytes of the input are on the wire.
        CHECK(r.shown.find(c.text.substr(0, 256)) == 0, std::string(c.name) + ": starts with the input's first bytes");
        std::string last = c.text.substr(c.text.size() - 256);
        CHECK(r.shown.size() >= last.size()
                  && r.shown.compare(r.shown.size() - last.size(), last.size(), last) == 0,
              std::string(c.name) + ": ends with the input's last bytes");
        CHECK(util::sanitize_utf8(r.shown) == r.shown, std::string(c.name) + ": valid UTF-8");
        CHECK(r.shown.find("saved") != std::string::npos, std::string(c.name) + ": note present");
    }
    // Two 40 KB lines: the first line's prefix is in the head and the
    // second line's suffix in the tail — each line contributes.
    auto r2 = truncate_tool_output(two, lim, "saved");
    size_t note = r2.shown.find("[parts of 2 lines cut");
    CHECK(note != std::string::npos && r2.shown.find('b') < note && r2.shown.find('c') > note,
          "two huge lines: head from line 1, tail from line 2");
    std::cout << "[OK] huge lines keep both ends (1 MiB line, 2 x 40 KB, 10 x 30 KB)\n";
    return true;
}

static bool both_ends_balanced_and_short_end_gets_room() {
    // Head: 3,000 tiny lines. Tail: 3 lines of 2 KB each (the compiler
    // errors). The tail is far shorter than its half; it must survive whole
    // while the head takes the spare room — the end is what matters.
    std::string text = make_lines(3000, "l");
    for (int i = 1; i <= 3; ++i)
        text += "ERROR" + std::to_string(i) + " " + std::string(2048, 'e') + "\n";
    ToolOutputLimits lim{100000, 24 * 1024};
    auto r = truncate_tool_output(text, lim, "saved");
    CHECK(r.truncated, "truncated");
    CHECK(r.shown.size() <= lim.max_bytes, "within the byte limit");
    CHECK(r.shown.find("ERROR1 ") != std::string::npos
              && r.shown.find("ERROR2 ") != std::string::npos
              && r.shown.find("ERROR3 ") != std::string::npos, "all three tail lines kept");
    CHECK(r.shown.find("l 1\n") == 0, "head starts at line 1");
    std::cout << "[OK] short end keeps whole; long end takes the spare room\n";
    return true;
}

static bool utf8_never_split() {
    // Multibyte characters everywhere: a cut inside one would leave invalid
    // UTF-8 and make the provider's .dump() throw.
    const std::string cjk = "\xe4\xb8\xad\xe6\x96\x87";  // 2 x 3-byte CJK
    std::string line = cjk;
    while (line.size() < 60) line += cjk;
    std::string text;
    for (int i = 0; i < 400; ++i) text += line + "\n";
    ToolOutputLimits lim{100, 4096};
    auto r = truncate_tool_output(text, lim, "saved");
    CHECK(r.truncated, "truncated");
    CHECK(r.shown.size() <= lim.max_bytes, "within the byte limit");
    CHECK(util::sanitize_utf8(r.shown) == r.shown, "shown text is valid UTF-8");
    // And a single huge multibyte line.
    std::string huge(32 * 1024, ' ');
    for (size_t i = 0; i < huge.size(); i += 3) huge.replace(i, 3, cjk.substr(0, 3));
    r = truncate_tool_output(huge, lim, "saved");
    CHECK(r.truncated, "huge multibyte line truncated");
    CHECK(util::sanitize_utf8(r.shown) == r.shown, "huge multibyte cut is valid UTF-8");
    CHECK(r.shown.size() <= lim.max_bytes, "huge multibyte within the byte limit");
    // A single line whose ASCII head needs no back-off cannot lend room to
    // a suffix starting inside a four-byte character.
    std::string mixed = std::string(8192, 'a');
    for (int i = 0; i < 2048; ++i) mixed += "\xf0\x9f\x8c\x9f";
    for (size_t bytes = 4096; bytes < 4112; ++bytes) {
        r = truncate_tool_output(mixed, {100, bytes}, "saved");
        CHECK(r.shown.size() <= bytes, "UTF-8 tail must fit at every alignment");
        CHECK(util::sanitize_utf8(r.shown) == r.shown && r.shown.ends_with("\xf0\x9f\x8c\x9f"),
              "tail starts at a boundary and keeps the end");
    }
    std::cout << "[OK] cuts never split a UTF-8 character\n";
    return true;
}

static bool note_reports_save_failure() {
    std::string text = make_lines(3000);
    auto r = truncate_tool_output(text, {500, 50 * 1024},
                                  "full output not saved: disk full");
    CHECK(r.truncated, "truncated");
    CHECK(r.shown.find("full output not saved: disk full]") != std::string::npos,
          "the failure reason reaches the model");
    std::cout << "[OK] save-failure wording in the note\n";
    return true;
}

// ---- storage ----

static bool paths_resolve_under_user_data() {
    // With the test override in place the root IS the override.
    std::string dir = tool_output_dir();
    CHECK(!dir.empty(), "tool_output_dir resolves");
    CHECK(tool_output_session_dir("") == "", "no session → empty");
    CHECK(tool_output_session_dir("ses_123") == dir + "/ses_123", "session folder under the root");
    CHECK(tool_output_session_dir("../escape") == "", "traversal refused");
    CHECK(tool_output_session_dir("a/b") == "", "slash refused");
    CHECK(tool_output_session_dir(".") == "", "'.' refused");
    // Without the override, the real root sits under the user data directory
    // (~/config/data on Haiku), which may be read-only here — only the path
    // is checked, nothing is written.
    set_tool_output_dir_for_testing("");
    std::string real = tool_output_dir();
    CHECK(real.find("/haicode/tool-output") != std::string::npos,
          "real root is <data>/haicode/tool-output: " + real);
    std::cout << "[OK] paths (real root: " << real << ")\n";
    return true;
}

static bool save_is_owner_only_and_complete() {
    const std::string sid = "ses_totest_" + std::to_string(util::now_ms());
    std::string text = make_lines(3000);
    std::string path, error;
    CHECK(save_tool_output(sid, "tool_call1", text, path, error), "save succeeds: " + error);
    CHECK(path == tool_output_session_dir(sid) + "/tool_call1.txt", "path is <session>/<stem>.txt");
    CHECK(read_file(path) == text, "saved file holds the complete output");
    struct stat st{};
    CHECK(lstat(path.c_str(), &st) == 0, "stat saved file");
    CHECK((st.st_mode & 0777) == 0600, "saved file is owner-only 0600");
    // Refusals.
    std::string p2, e2;
    CHECK(!save_tool_output("", "x", text, p2, e2) && !e2.empty(), "no session → refused");
    CHECK(!save_tool_output(sid, "a/b", text, p2, e2) && !e2.empty(), "slash in stem → refused");
    CHECK(!save_tool_output(sid, "..", text, p2, e2) && !e2.empty(), "'..' stem → refused");
    // Remove the folder; a second removal is a clean no-op.
    CHECK(remove_tool_output_dir(sid).empty(), "folder removed");
    CHECK(lstat(tool_output_session_dir(sid).c_str(), &st) != 0, "folder is gone");
    CHECK(remove_tool_output_dir(sid).empty(), "removing a missing folder is not an error");
    std::cout << "[OK] save: complete, 0600, refusals; remove\n";
    return true;
}

static bool orphan_sweep_removes_only_unknown() {
    const std::string root = tool_output_dir();
    CHECK(!root.empty(), "root resolves");
    const std::string live = "ses_sweep_live_" + std::to_string(util::now_ms());
    const std::string dead = "ses_sweep_dead_" + std::to_string(util::now_ms());
    const std::string keep_file = root + "/stray_file.txt";
    std::string p, e;
    CHECK(save_tool_output(live, "t", "x\n", p, e), "seed live: " + e);
    CHECK(save_tool_output(dead, "t", "x\n", p, e), "seed dead: " + e);
    // A symlink whose name is an unknown "session" must be unlinked, not
    // followed into its target.
    const std::string outside = "/tmp/hc_tool_output_outside_" + std::to_string(util::now_ms());
    CHECK(mkdir(outside.c_str(), 0700) == 0, "mkdir outside");
    write_file(outside + "/victim.txt", "keep me");
    const std::string link = root + "/ses_sweep_link_" + std::to_string(util::now_ms());
    CHECK(symlink(outside.c_str(), link.c_str()) == 0, "symlink");
    write_file(keep_file, "not a session folder");

    std::string error;
    int removed = sweep_orphan_dirs(root, {live}, error);
    CHECK(error.empty(), "no sweep error: " + error);
    CHECK(removed == 2, "exactly the dead folder and the link removed, got "
          + std::to_string(removed));
    struct stat st{};
    CHECK(lstat(tool_output_session_dir(live).c_str(), &st) == 0, "live folder kept");
    CHECK(lstat(tool_output_session_dir(dead).c_str(), &st) != 0, "dead folder removed");
    CHECK(lstat(link.c_str(), &st) != 0, "link unlinked");
    CHECK(lstat((outside + "/victim.txt").c_str(), &st) == 0, "symlink target untouched");
    CHECK(lstat(keep_file.c_str(), &st) == 0, "stray plain file untouched");
    // A missing root is not an error.
    std::string e2;
    CHECK(sweep_orphan_dirs("/boot/home/config/data/haicode/no-such-dir-" + live, {}, e2) == 0
              && e2.empty(), "missing root → 0, no error");

    std::string cmd = "rm -rf '" + outside + "' '" + keep_file + "'";
    (void)std::system(cmd.c_str());
    CHECK(remove_tool_output_dir(live).empty(), "cleanup live");
    std::cout << "[OK] orphan sweep: unknown folders + links removed, live/strays kept\n";
    return true;
}

static bool format_bytes_rounds() {
    CHECK(format_bytes(512) == "512 B", "bytes");
    CHECK(format_bytes(1024) == "1 KB", "exactly 1 KB");
    CHECK(format_bytes(50 * 1024) == "50 KB", "50 KiB");
    CHECK(format_bytes(3 * 1024 * 1024) == "3.0 MB", "MB with one decimal");
    std::cout << "[OK] format_bytes\n";
    return true;
}

int main() {
    std::cout << "=== tool output limits ===\n\n";
    // The real data directory may be read-only (packagefs); keep every
    // saved file under a scratch root that is removed at the end.
    char root_buf[256];
    std::snprintf(root_buf, sizeof(root_buf), "/tmp/hc_tool_output_root_XXXXXX");
    TEST_REQUIRE(mkdtemp(root_buf) != nullptr, "mkdtemp root");
    set_tool_output_dir_for_testing(root_buf);

    bool ok = true;
    ok &= count_lines_edges();
    ok &= limits_defaults_and_clamp();
    ok &= under_limits_unchanged();
    ok &= over_lines_only();
    ok &= over_bytes_only();
    ok &= single_huge_line();
    ok &= huge_lines_keep_both_ends();
    ok &= both_ends_balanced_and_short_end_gets_room();
    ok &= utf8_never_split();
    ok &= note_reports_save_failure();
    ok &= format_bytes_rounds();
    ok &= paths_resolve_under_user_data();
    // paths_resolve_under_user_data clears the override to inspect the real
    // root; the storage tests below need the scratch root back.
    set_tool_output_dir_for_testing(root_buf);
    ok &= save_is_owner_only_and_complete();
    ok &= orphan_sweep_removes_only_unknown();
    set_tool_output_dir_for_testing("");
    std::string cleanup = "rm -rf '" + std::string(root_buf) + "'";
    (void)std::system(cleanup.c_str());
    std::cout << (ok ? "\nAll tool-output tests passed!\n"
                     : "\nSome tool-output tests FAILED.\n");
    return ok ? 0 : 1;
}
