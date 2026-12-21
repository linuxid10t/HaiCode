// ChatView markdown rendering: whatever path an assistant reply takes into
// the view — streamed in arbitrary chunks, interleaved with reasoning/tool
// entries, joined mid-stream from a batch replay, re-laid out for a new
// width — the view must show exactly (text AND per-byte font/color) what a
// fresh batch render of the same transcript shows.

#include "ChatView.h"
#include "MarkdownView.h"

#include <Application.h>
#include <Font.h>
#include <ScrollBar.h>
#include <ScrollView.h>
#include <TextView.h>
#include <Window.h>

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <tuple>
#include <string>
#include <vector>

static int failures = 0;

#define CHECK(cond, what) do { \
    if (!(cond)) { \
        std::printf("FAIL %s:%d: %s (%s)\n", __FILE__, __LINE__, #cond, \
                    std::string(what).c_str()); \
        ++failures; \
    } \
} while (0)

namespace {

struct ByteStyle {
    BFont     font;
    rgb_color color;
};

struct Snapshot {
    std::string            text;
    std::vector<ByteStyle> styles;
    // (start, end, target), sorted — registration order differs between
    // the streaming and batch paths.
    std::vector<std::tuple<int32, int32, std::string>> links;
};

Snapshot
Snap(ChatView& view)
{
    // Streaming re-renders are coalesced; a snapshot is the canonical
    // rendering of everything streamed so far, so flush first.
    view.FlushPendingStream();
    BTextView* tv = view.TextView();
    Snapshot s;
    s.text.assign(tv->Text(), tv->TextLength());
    int32 len = tv->TextLength();
    if (len == 0) return s;
    int32 count = 0;
    text_run_array* runs = tv->RunArray(0, len, &count);
    s.styles.resize(len);
    for (int32 r = 0; runs && r < runs->count; ++r) {
        int32 end = r + 1 < runs->count ? runs->runs[r + 1].offset : len;
        for (int32 b = runs->runs[r].offset; b < end && b < len; ++b)
            s.styles[b] = {runs->runs[r].font, runs->runs[r].color};
    }
    BTextView::FreeRunArray(runs);
    for (const auto& l : view.Links())
        s.links.emplace_back(l.start, l.end, l.target);
    std::sort(s.links.begin(), s.links.end());
    return s;
}

bool
SameStyle(const ByteStyle& a, const ByteStyle& b)
{
    return a.font == b.font && a.color.red == b.color.red
        && a.color.green == b.color.green && a.color.blue == b.color.blue;
}

bool
Same(const Snapshot& a, const Snapshot& b, std::string* why)
{
    if (a.text != b.text) {
        *why = "text differs:\n--- live ---\n" + a.text + "\n--- fresh ---\n" + b.text;
        return false;
    }
    for (size_t i = 0; i < a.styles.size(); ++i) {
        if (!SameStyle(a.styles[i], b.styles[i])) {
            *why = "style differs at byte " + std::to_string(i) + " in:\n" + a.text;
            return false;
        }
    }
    if (a.links != b.links) {
        *why = "links differ (" + std::to_string(a.links.size()) + " live vs "
            + std::to_string(b.links.size()) + " fresh) in:\n" + a.text;
        return false;
    }
    for (const auto& [start, end, target] : a.links) {
        if (start < 0 || end > (int32)a.text.size() || start >= end) {
            *why = "link out of range: " + target;
            return false;
        }
    }
    return true;
}

// One transcript step, replayable live or in a batch.
struct Step {
    enum Kind { User, Delta, Reasoning, Tool, Result, End } kind;
    std::string text;
};

void
Apply(ChatView& view, const Step& s)
{
    switch (s.kind) {
    case Step::User:      view.AppendUserText(s.text); break;
    case Step::Delta:     view.AppendTextDelta(s.text); break;
    case Step::Reasoning: view.AppendReasoningDelta(s.text); break;
    case Step::Tool:      view.AppendToolCalled("read", s.text); break;
    case Step::Result:    view.AppendToolResult(s.text, true); break;
    case Step::End:       view.EndStreaming(); break;
    }
    // Deltas are coalesced inside the view (rendered on a pulse or when the
    // pending bytes outgrow the shown tail); every check below reads the
    // canonical state, so render what is pending after each step.
    view.FlushPendingStream();
}

Snapshot
Fresh(ChatView& view, const std::vector<Step>& steps, int cols)
{
    view.Clear();
    view.SetMarkdownLayout(cols, false);
    view.BeginBatch();
    for (const auto& s : steps) Apply(view, s);
    view.EndBatch();
    return Snap(view);
}

const char* kDocs[] = {
    "# Plan\n\nSome **bold** text and `code`.\n\n- item one\n  - nested *it*\n1. first\n\n"
    "| a | b |\n|---|:-:|\n| 1 | 2 |\n| longer cell text here | x |\n\nAfter the table.\n\n"
    "```cpp\nint f(int x) { return x * 2; }\n```\n\n---\n> quote\nEnd **done**",
    "Text with a | pipe\n| h1 | h2 |\n| -- | -- |\n| c | d |\nnext para\n\n\n",
    "Short answer with [a link](https://example.org) and ~~strike~~.",
    "Wrote `lib/a.cpp:12` and [the plan](.haicode/plans/p.md); docs at https://x.org/a(b).\n"
    "| file | url |\n|---|---|\n| `src/x.cpp` | [w](https://w.org) long cell text to wrap |\n"
    "![shot](/tmp/s.png) <https://end.org>",
};

}  // namespace

int
main()
{
    BApplication app("application/x-vnd.haicode-test-chatview");
    BWindow* window = new BWindow(BRect(0, 0, 640, 480), "test",
                                  B_TITLED_WINDOW, 0);
    window->Lock();
    ChatView live("live");
    ChatView fresh("fresh");
    window->AddChild(live.ScrollContainer());
    window->AddChild(fresh.ScrollContainer());

    std::mt19937 rng(42);
    for (const char* doc : kDocs) {
        std::string md = doc;
        for (int trial = 0; trial < 6; ++trial) {
            const int cols = trial % 2 ? 30 : 70;
            std::vector<Step> steps = {{Step::User, "question"}};
            live.Clear();
            live.SetMarkdownLayout(cols, false);
            Apply(live, steps[0]);
            // Stream in random chunks; compare after every chunk.
            for (size_t pos = 0; pos < md.size();) {
                size_t n = std::min<size_t>(1 + rng() % (trial < 2 ? 2 : 17),
                                            md.size() - pos);
                Step s{Step::Delta, md.substr(pos, n)};
                pos += n;
                Apply(live, s);
                steps.push_back(s);
                Snapshot a = Snap(live);
                Snapshot b = Fresh(fresh, steps, cols);
                std::string why;
                CHECK(Same(a, b, &why), why);
                if (failures) break;
            }
            // A width change mid-stream re-renders the table in place, and
            // streaming continues correctly afterwards.
            int cols2 = cols == 30 ? 55 : 24;
            live.SetMarkdownLayout(cols2, false);
            Step more{Step::Delta, "\n| p | q |\n|---|---|\n| 1 | 2 |"};
            Apply(live, more);
            steps.push_back(more);
            std::string why;
            CHECK(Same(Snap(live), Fresh(fresh, steps, cols2), &why), why);

            // Reasoning, tool call and result after the reply, then a second
            // reply; ending the stream changes nothing visible.
            std::vector<Step> tail = {
                {Step::End, ""}, {Step::Reasoning, "thinking **hard**"},
                {Step::Tool, "{\"path\":\"x\"}"},
                // A reply with links lands before the tool result, whose
                // collapse re-renders the (earlier) tool entry in place:
                // the later entry's links must shift with it.
                {Step::Delta, "Mid [l](https://l.org) and `a/b.md`"}, {Step::End, ""},
                {Step::Result, "ok"},
                {Step::Delta, "Second | reply\n"}, {Step::Delta, "|-|-|\n|1|2|"},
                {Step::End, ""}};
            for (const auto& s : tail) {
                Apply(live, s);
                steps.push_back(s);
                CHECK(Same(Snap(live), Fresh(fresh, steps, cols2), &why), why);
            }
            if (failures) break;
        }
    }

    // Link ranges point at the right bytes of the view, and FindLinkAt
    // hits them (and only them).
    {
        live.Clear();
        live.SetMarkdownLayout(70, false);
        live.AppendUserText("q");
        std::string md = "Intro line.\nSee [a link](https://example.org) and `lib/a.cpp`.";
        for (size_t pos = 0; pos < md.size(); pos += 4)
            live.AppendTextDelta(md.substr(pos, 4));
        live.EndStreaming();
        std::string text(live.TextView()->Text(), live.TextView()->TextLength());
        CHECK(live.Links().size() == 2, "two links");
        for (const auto& l : live.Links()) {
            std::string covered = text.substr(l.start, l.end - l.start);
            if (l.target == "https://example.org")
                CHECK(covered == "a link (https://example.org)", covered);
            else
                CHECK(l.target == "lib/a.cpp" && covered == "lib/a.cpp", covered);
            CHECK(live.FindLinkAt(l.start) >= 0 && live.FindLinkAt(l.end - 1) >= 0
                  && live.FindLinkAt(l.end) < 0, "FindLinkAt bounds");
        }
        CHECK(live.FindLinkAt(0) < 0, "no link on the header");
    }

    // Width change while a table is still streaming (it is the open tail):
    // the in-place re-render must resync the streaming state.
    {
        std::string md = "Intro\n| a | b |\n|---|---|\n| 1 | some long cell text here |\n"
                         "| 2 | more |\nafter";
        std::vector<Step> steps = {{Step::User, "q"}};
        live.Clear();
        live.SetMarkdownLayout(70, false);
        Apply(live, steps[0]);
        int cols = 70;
        for (size_t pos = 0; pos < md.size(); pos += 3) {
            Step s{Step::Delta, md.substr(pos, 3)};
            Apply(live, s);
            steps.push_back(s);
            if (pos % 12 == 0) {
                cols = cols == 70 ? 26 : 70;
                live.SetMarkdownLayout(cols, false);
            }
            std::string why;
            CHECK(Same(Snap(live), Fresh(fresh, steps, cols), &why), why);
            if (failures) break;
        }
    }

    // Joining mid-stream: a batch replay ends inside a reply, live deltas
    // continue after EndBatch (MainWindow's in-flight load path).
    {
        std::string md = kDocs[0];
        size_t split = md.find("| longer");
        std::vector<Step> steps = {{Step::User, "q"}, {Step::Delta, md.substr(0, split)}};
        live.Clear();
        live.SetMarkdownLayout(60, false);
        live.BeginBatch();
        for (const auto& s : steps) Apply(live, s);
        live.EndBatch();
        for (size_t pos = split; pos < md.size(); pos += 5) {
            Step s{Step::Delta, md.substr(pos, 5)};
            Apply(live, s);
            steps.push_back(s);
            std::string why;
            CHECK(Same(Snap(live), Fresh(fresh, steps, 60), &why), why);
            if (failures) break;
        }
    }

    // [Copy] feedback: the click must not move the view, the "✓" swaps in
    // place, and clearing it (copying another entry) restores exactly the
    // bytes and styles a fresh render shows.
    {
        std::vector<Step> steps;
        for (int i = 0; i < 40; ++i) {
            steps.push_back({Step::User, "question " + std::to_string(i)});
            steps.push_back({Step::Delta, "Answer **" + std::to_string(i)
                                          + "** with a few words of text."});
            steps.push_back({Step::End, ""});
        }
        Snapshot want = Fresh(fresh, steps, 60);
        live.Clear();
        live.SetMarkdownLayout(60, false);
        live.BeginBatch();
        for (const auto& s : steps) Apply(live, s);
        live.EndBatch();

        // Feedback slots: the 3 bytes after "[Copy] ".
        std::vector<int32> slots;
        for (size_t p = want.text.find("[Copy] "); p != std::string::npos;
             p = want.text.find("[Copy] ", p + 1))
            slots.push_back((int32)p + 7);
        CHECK(slots.size() >= 4, "copy controls rendered");

        BScrollBar* vsb = live.ScrollContainer()->ScrollBar(B_VERTICAL);
        float lo = 0, hi = 0;
        if (vsb) vsb->GetRange(&lo, &hi);
        CHECK(vsb && hi > 0, "transcript must be taller than the view");

        // `live` with `slot` patched to fresh's bytes must equal fresh.
        auto same_except = [&](int32 slot, std::string* why) {
            Snapshot s = Snap(live);
            if (s.text.size() != want.text.size()) {
                *why = "length changed";
                return false;
            }
            for (int32 b = slot; b < slot + 3; ++b) {
                s.text[b] = want.text[b];
                s.styles[b] = want.styles[b];
            }
            return Same(s, want, why);
        };

        for (float at : {0.0f, hi / 2}) {
            if (!vsb || slots.size() < 4) break;
            vsb->SetValue(at);
            float before = vsb->Value();
            int a = live.FindCopyAt(slots[0] - 2);  // inside "[Copy]"
            int b = live.FindCopyAt(slots[1] - 2);
            CHECK(a >= 0 && b >= 0 && a != b, "copy controls hit");
            if (a < 0 || b < 0) break;

            live.CopyEntry(a);
            CHECK(vsb->Value() == before, "copy must not scroll the view");
            Snapshot s = Snap(live);
            CHECK(s.text.compare(slots[0], 3, "\xe2\x9c\x93") == 0,
                  "feedback shown in the slot");
            std::string why;
            CHECK(same_except(slots[0], &why), why);

            live.CopyEntry(b);  // clears a's feedback, shows b's
            CHECK(vsb->Value() == before, "second copy must not scroll");
            CHECK(same_except(slots[1], &why), why);
            CHECK(Snap(live).text.compare(slots[1], 3, "\xe2\x9c\x93") == 0,
                  "feedback moved to the second entry");
        }
    }

    // Follow-the-bottom: live appends keep the view at the bottom only when
    // it was there; scrolled up, streaming text/reasoning/tool/system lines
    // leave the reading position alone; back at the bottom, following
    // resumes; a new prompt always jumps to the bottom.
    {
        live.Clear();
        live.SetMarkdownLayout(60, false);
        BScrollBar* vsb = live.ScrollContainer()->ScrollBar(B_VERTICAL);
        auto range_hi = [&]() {
            float lo = 0, hi = 0;
            vsb->GetRange(&lo, &hi);
            return hi;
        };
        Apply(live, {Step::User, "q"});
        for (int i = 0; i < 60; ++i)
            Apply(live, {Step::Delta, "streamed line " + std::to_string(i) + "\n"});
        CHECK(vsb && range_hi() > 0, "transcript must be taller than the view");
        if (vsb) {
            CHECK(vsb->Value() == range_hi(), "at the bottom: streaming follows");

            vsb->SetValue(range_hi() / 3);
            float reading = vsb->Value();
            for (int i = 0; i < 20; ++i)
                Apply(live, {Step::Delta, "more line " + std::to_string(i) + "\n"});
            CHECK(vsb->Value() == reading, "scrolled up: streamed text must not scroll");
            Apply(live, {Step::End, ""});
            Apply(live, {Step::Reasoning, "thinking about it"});
            Apply(live, {Step::Tool, "{\"path\":\"a.cpp\"}"});
            Apply(live, {Step::Result, "contents"});
            live.AppendSystem("build \xe2\x9c\x93");
            CHECK(vsb->Value() == reading,
                  "scrolled up: reasoning/tool/system appends must not scroll");

            vsb->SetValue(range_hi());  // the user scrolls back down
            for (int i = 0; i < 10; ++i)
                Apply(live, {Step::Delta, "resumed " + std::to_string(i) + "\n"});
            CHECK(vsb->Value() == range_hi(), "back at the bottom: following resumes");

            vsb->SetValue(0);
            Apply(live, {Step::User, "next question"});
            CHECK(vsb->Value() == range_hi(), "a new prompt jumps to the bottom");
        }
    }

    // Expanding a collapsed block follows the same rule: at the bottom, an
    // expansion that grows past the bottom edge scrolls to show it (and a
    // collapse stays at the bottom); scrolled up, neither moves the view.
    {
        live.Clear();
        live.SetMarkdownLayout(60, false);
        BScrollBar* vsb = live.ScrollContainer()->ScrollBar(B_VERTICAL);
        auto range_hi = [&]() {
            float lo = 0, hi = 0;
            vsb->GetRange(&lo, &hi);
            return hi;
        };
        std::string body;
        for (int i = 0; i < 40; ++i)
            body += "body line " + std::to_string(i) + "\n";
        Apply(live, {Step::User, "q"});                 // entry 0
        for (int i = 0; i < 60; ++i)                    // entry 1
            Apply(live, {Step::Delta, "streamed line " + std::to_string(i) + "\n"});
        Apply(live, {Step::End, ""});
        Apply(live, {Step::Tool, body});                // entry 2
        Apply(live, {Step::Result, "contents"});        // entry 3, collapses 2
        const int tool = 2;
        CHECK(vsb && range_hi() > 0, "transcript must be taller than the view");
        if (vsb) {
            CHECK(vsb->Value() == range_hi(), "starts at the bottom");
            float collapsed_hi = range_hi();
            live.ToggleBlock(tool);  // expand
            CHECK(range_hi() > collapsed_hi, "expansion grew the transcript");
            CHECK(vsb->Value() == range_hi(),
                  "at the bottom: expanding scrolls to the new bottom");
            live.ToggleBlock(tool);  // collapse
            CHECK(vsb->Value() == range_hi(), "at the bottom: collapsing stays there");

            vsb->SetValue(range_hi() / 3);
            float reading = vsb->Value();
            live.ToggleBlock(tool);  // expand while scrolled up
            CHECK(range_hi() > collapsed_hi, "expansion grew the transcript");
            CHECK(vsb->Value() == reading, "scrolled up: expanding must not scroll");
            live.ToggleBlock(tool);  // collapse while scrolled up
            CHECK(vsb->Value() == reading, "scrolled up: collapsing must not scroll");
        }
    }

    {
        const std::string output = R"({"local":"2026-10-14T18:30:00+00:00","utc":"2026-10-14T18:30:00Z","timezone":"UTC","unix_timestamp":1792002600})";
        for (bool batch : {false, true}) {
            live.Clear();
            if (batch) live.BeginBatch();
            live.AppendToolCalled("date_time", "{}");
            live.AppendToolResult(output, true, "clock");
            live.AppendTextDelta("After the tool: [docs](https://example.org)");
            live.EndStreaming();
            if (batch) live.EndBatch();
            const auto collapsed = Snap(live);
            CHECK(collapsed.text.find(output) == std::string::npos,
                  "collapsed date_time result does not display the full JSON");
            CHECK(collapsed.text.find("[OK] 14 Oct 2026, 18:30:00 UTC") != std::string::npos,
                  "collapsed date_time shows a readable date and timezone");
            CHECK(collapsed.text.find("unix_timestamp") == std::string::npos,
                  "collapsed date_time hides JSON field names");
            const int tool = live.FindBlockAt(collapsed.text.find("[Tool: date_time]"));
            CHECK(tool == 0, "tool header remains clickable");
            live.ToggleBlock(tool);
            const auto expanded = Snap(live);
            CHECK(expanded.text.find("[OK] Local: 14 Oct 2026, 18:30:00 UTC (UTC+00:00)\n"
                  "UTC:   14 Oct 2026, 18:30:00\nUnix timestamp: 1792002600") != std::string::npos,
                  "expanded date_time displays readable local, UTC, and Unix details");
            CHECK(expanded.text.find(output) == std::string::npos,
                  "expanded date_time does not display raw JSON");
            CHECK(expanded.links.size() == 1, "expansion preserves later links");
            live.ToggleBlock(tool);
            std::string why;
            CHECK(Same(Snap(live), collapsed, &why), "collapse restores preview: " + why);

            const std::string updated = output + "\nupdated result details";
            CHECK(live.UpdateToolResult("clock", updated, false), "update finds paired result");
            CHECK(Snap(live).text.find("updated result details") == std::string::npos,
                  "updated result stays collapsed");
            live.ToggleBlock(tool);
            CHECK(Snap(live).text.find("[ERR] " + updated) != std::string::npos,
                  "expanded updated result shows full output and status");
            const auto updated_live = Snap(live);
            fresh.Clear();
            fresh.BeginBatch();
            fresh.AppendToolCalled("date_time", "{}");
            fresh.AppendToolResult(updated, false, "clock");
            fresh.AppendTextDelta("After the tool: [docs](https://example.org)");
            fresh.EndStreaming();
            fresh.EndBatch();
            fresh.ToggleBlock(0);
            CHECK(Same(updated_live, Snap(fresh), &why), "expanded replay matches live: " + why);
        }

        live.Clear();
        live.AppendToolCalled("date_time", "{}");
        live.AppendToolCalled("read", "{}");
        const std::string unicode = std::string(99, "x"[0]) + "\xe2\x82\xac tail";
        live.AppendToolResult(unicode, true);
        live.AppendToolResult("first line\nsecond line", true);
        CHECK(Snap(live).text.find(std::string(99, "x"[0]) + " \xe2\x80\xa6")
                  != std::string::npos, "preview truncation preserves UTF-8 boundaries");
        live.ToggleBlock(0);
        CHECK(Snap(live).text.find(unicode) != std::string::npos, "first paired result expands");
        CHECK(Snap(live).text.find("second line") == std::string::npos,
              "expanding one tool leaves another result collapsed");
        live.ToggleBlock(1);
        CHECK(Snap(live).text.find("first line\nsecond line") != std::string::npos,
              "multiline results also expand fully");
    }

    {
        // A long result has its own ▶/▼ (the Robo-Buddy case): the call row
        // can stay collapsed while the full reply is one click away, and the
        // expanded body is rendered as markdown rather than raw text.
        const std::string review = "Robo-Buddy review (strong, 9000 ms). Found 2 issues.\n\n"
                                   "1. [high] a.cpp:12\n   **Bold** consequence.\n   ---\n"
                                   "2. [low] a.cpp:40\n   Minor.";
        live.Clear();
        live.AppendToolCalled("request_review", "{}");
        live.AppendToolResult(review, true);
        const std::string collapsed = Snap(live).text;
        CHECK(collapsed.find("[OK] \xe2\x96\xb6") != std::string::npos,
              "long result gets its own collapsed indicator");
        CHECK(collapsed.find("Found 2 issues") != std::string::npos
                  && collapsed.find("a.cpp:12") == std::string::npos,
              "collapsed result shows the first line only");
        CHECK(collapsed.find("\xe2\x80\xa6") != std::string::npos, "truncated with an ellipsis");
        // Find the result row's index (call is 0, result is 1) and toggle it.
        live.ToggleBlock(1);
        const std::string expanded = Snap(live).text;
        CHECK(expanded.find("[OK] \xe2\x96\xbc") != std::string::npos, "indicator flips to expanded");
        CHECK(expanded.find("a.cpp:12") != std::string::npos
                  && expanded.find("a.cpp:40") != std::string::npos,
              "expanding the result reveals the whole reply");
        // Tool output is plain text, not markdown: a "---" a reviewer or shell
        // command emits must never render as a full-width rule.
        CHECK(expanded.find("\xe2\x94\x80") == std::string::npos, "no box-drawing rule");
        CHECK(expanded.find("**Bold**") != std::string::npos, "markdown markers shown verbatim");
        // Collapsing again returns to the one-line preview.
        live.ToggleBlock(1);
        CHECK(Snap(live).text.find("a.cpp:40") == std::string::npos, "re-collapse hides the body");
    }

    {
        const std::string output = R"({"local":"2026-01-01T00:15:00+05:45","utc":"2025-12-31T18:30:00Z","timezone":"","unix_timestamp":1767205800})";
        live.Clear();
        live.AppendToolCalled("date_time", "{}");
        live.AppendToolResult(output, true, "clock");
        CHECK(Snap(live).text.find("[OK] 1 Jan 2026, 00:15:00 UTC+05:45") != std::string::npos,
              "missing timezone name falls back to numeric offset");
        live.ToggleBlock(0);
        CHECK(Snap(live).text.find("Local: 1 Jan 2026, 00:15:00 (UTC+05:45)\n"
              "UTC:   31 Dec 2025, 18:30:00") != std::string::npos,
              "formatting preserves fractional offsets and different local/UTC dates");
        const std::string negative = R"({"local":"2025-12-31T13:30:00-05:00","utc":"2025-12-31T18:30:00Z","timezone":"EST","unix_timestamp":1767205800})";
        CHECK(live.UpdateToolResult("clock", negative, true), "update formatted result");
        CHECK(Snap(live).text.find("Local: 31 Dec 2025, 13:30:00 EST (UTC-05:00)")
              != std::string::npos, "updated results retain readable negative offsets");
        live.ToggleBlock(0);
        CHECK(Snap(live).text.find("[OK] 31 Dec 2025, 13:30:00 EST") != std::string::npos,
              "updated result has a readable collapsed summary");

        for (const std::string raw : {
                std::string("not JSON"), std::string("{}"),
                std::string(R"({"local":false,"utc":null,"timezone":12,"unix_timestamp":0})"),
                std::string(R"({"local":"2026-99-14T18:30:00+00:00","utc":"2026-10-14T18:30:00Z","timezone":"UTC","unix_timestamp":0})")}) {
            live.Clear();
            live.AppendToolCalled("date_time", "{}");
            live.AppendToolResult(raw, true);
            live.ToggleBlock(0);
            CHECK(Snap(live).text.find("[OK] " + raw) != std::string::npos,
                  "malformed date_time data falls back to ordinary result rendering");
        }
        live.Clear();
        live.AppendToolCalled("read", "{}");
        live.AppendToolResult(output, true);
        live.ToggleBlock(0);
        CHECK(Snap(live).text.find(output) != std::string::npos,
              "date_time presentation does not change other tools returning JSON");
    }

    // What a click would do (planned only — nothing is launched here).
    {
        char tmpl[] = "/tmp/haicode_linktest_XXXXXX";
        std::string dir = mkdtemp(tmpl);
        auto touch = [&](const std::string& name, mode_t mode) {
            std::string path = dir + "/" + name;
            if (FILE* f = std::fopen(path.c_str(), "w")) std::fclose(f);
            chmod(path.c_str(), mode);
            return path;
        };
        std::string doc = touch("notes.md", 0644);
        std::string script = touch("run.sh", 0755);
        std::string pkg = touch("thing.hpkg", 0644);
        mkdir((dir + "/sub").c_str(), 0755);

        auto plan = [&](const std::string& t) { return PlanMarkdownLink(t, dir); };
        MarkdownLinkAction a = plan("notes.md:7");
        CHECK(a.kind == MarkdownLinkAction::OpenFile && a.target == doc && a.line == 7, "doc at line");
        a = plan("file://" + doc);
        CHECK(a.kind == MarkdownLinkAction::OpenFile && a.target == doc, "file url");
        a = plan("run.sh");
        CHECK(a.kind == MarkdownLinkAction::OpenFolder && a.target == dir && a.select == script,
              "executable only reveals, selected");
        a = plan("thing.hpkg");
        CHECK(a.kind == MarkdownLinkAction::OpenFolder && a.target == dir && a.select == pkg,
              "package only reveals, selected");
        a = plan("sub");
        CHECK(a.kind == MarkdownLinkAction::OpenFolder && a.target == dir + "/sub" && a.select.empty(),
              "directory opens, nothing selected");
        CHECK(plan("missing.md").kind == MarkdownLinkAction::None, "missing file unusable");
        CHECK(!MarkdownLinkUsable("missing.md", dir) && MarkdownLinkUsable("notes.md", dir), "usable");
        a = plan("https://x.org/a");
        CHECK(a.kind == MarkdownLinkAction::OpenUrl && a.url_mime == "application/x-vnd.Be.URL.https",
              a.url_mime);
        CHECK(plan("mailto:a@b.c").url_mime == "application/x-vnd.Be.URL.mailto", "mailto mime");
        CHECK(plan("javascript:alert(1)").kind == MarkdownLinkAction::None, "script url refused");
        // be:line: 1-based for Pe/Koder/others, 0-based for StyledEdit.
        CHECK(EditorLineFor("application/x-vnd.Haiku-StyledEdit", 12) == 11, "StyledEdit line");
        CHECK(EditorLineFor("application/x-vnd.haiku-stylededit", 1) == 0, "StyledEdit first line");
        CHECK(EditorLineFor("application/x-vnd.KapiX-Koder", 12) == 12, "Koder line");
        CHECK(EditorLineFor("application/x-vnd.beunited.pe", 12) == 12, "Pe line");
        CHECK(EditorLineFor("", 12) == 12, "unknown editor line");
        CHECK(plan("x-vnd.app:open").kind == MarkdownLinkAction::None, "app scheme refused");

        for (const char* name : {"notes.md", "run.sh", "thing.hpkg"})
            std::remove((dir + "/" + name).c_str());
        rmdir((dir + "/sub").c_str());
        rmdir(dir.c_str());
    }

    window->Quit();
    if (failures == 0)
        std::printf("test_chat_view: all tests passed\n");
    return failures == 0 ? 0 : 1;
}
