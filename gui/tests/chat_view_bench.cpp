// Streaming performance measurement for ChatView. Loads a 500+ entry
// transcript through the batch path, then streams five reply shapes in
// 4-byte deltas at size n and 2n, recording wall time and the view's work
// counters. Pass/fail is decided ONLY by deterministic work-count doubling
// ratios for the shapes that must be linear; timings are printed for the
// record. Run with --record to print a markdown table for the tracker.

#include "ChatView.h"
#include "MarkdownView.h"

#include <Application.h>
#include <Window.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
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

struct Result {
    double ms = 0;
    ChatView::StreamStats stats;
};

std::string prose(int lines) {
    std::string s;
    for (int i = 0; i < lines; ++i) {
        s += "Line " + std::to_string(i) + ": the quick brown fox jumps over the lazy dog "
             "with **bold** and `code` and a [link](https://example.test/" + std::to_string(i) + ").\n";
    }
    return s;
}

std::string paragraph(int bytes) {
    std::string s = "One unbroken paragraph: ";
    while (s.size() < (size_t)bytes) s += "word ";
    return s;
}

std::string fence(int lines) {
    std::string s = "```cpp\n";
    for (int i = 0; i < lines; ++i) s += "int f" + std::to_string(i) + "() { return " + std::to_string(i) + "; }\n";
    return s + "```\n";
}

std::string table(int rows) {
    std::string s = "| a | b |\n|---|---|\n";
    for (int i = 0; i < rows; ++i) s += "|" + std::to_string(i) + "| x" + std::to_string(i) + " |\n";
    return s;
}

struct Shape { const char* name; bool must_be_linear; std::string (*make)(int); int n; };

// Streams `text` in 4-byte deltas after a user line; returns timing + work.
Result stream(ChatView& view, const std::string& text) {
    view.AppendUserText("go");
    view.reset_stream_stats();
    auto t0 = std::chrono::steady_clock::now();
    for (size_t pos = 0; pos < text.size(); pos += 4)
        view.AppendTextDelta(text.substr(pos, std::min<size_t>(4, text.size() - pos)));
    view.EndStreaming();
    Result r;
    r.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    r.stats = view.stream_stats();
    return r;
}

double ratio(double a, double b) { return a > 0 ? b / a : 0; }

} // namespace

int main(int argc, char** argv) {
    bool record = argc > 1 && std::string(argv[1]) == "--record";
    BApplication app("application/x-vnd.haicode-test-chatviewbench");
    BWindow* window = new BWindow(BRect(0, 0, 900, 700), "bench",
                                  B_TITLED_WINDOW, 0);
    window->Lock();
    ChatView view("bench");
    window->AddChild(view.ScrollContainer());

    // --- Initial load: 500+ entries through the batch path -------------
    double load_ms = 0;
    {
        auto t0 = std::chrono::steady_clock::now();
        view.BeginBatch();
        for (int i = 0; i < 130; ++i) {
            view.AppendUserText("Question " + std::to_string(i) + ": please review this function.");
            view.AppendReasoningDelta("Considering the request.");
            view.EndReasoningStreaming();
            view.AppendTextDelta(prose(3));
            view.EndStreaming();
            view.AppendToolCalled("read", "{\n  \"path\": \"src/file" + std::to_string(i) + ".cpp\"\n}");
            view.AppendToolResult("int main() { return 0; }", true, "c" + std::to_string(i));
        }
        view.EndBatch();
        load_ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - t0).count();
    }
    const int entries = 130 * 5;
    std::printf("load: %d entries in %.1f ms (%.3f ms/entry), view text %d bytes\n",
                entries, load_ms, load_ms / entries, view.TextView()->TextLength());

    // --- Streaming shapes at n and 2n -----------------------------------
    const Shape shapes[] = {
        {"prose 100-char lines", true,  prose,      400},
        {"unbroken paragraph",  false, paragraph,  4096},
        {"fenced code lines",   true,  fence,      200},
        {"GFM table rows",      false, table,      60},
    };
    if (record) {
        std::printf("\n| shape | n | ms | ms/delta | render MB | prefix MB | insert MB | "
                    "render x2 | prefix x2 | insert x2 |\n|---|---|---|---|---|---|---|---|---|---|\n");
    }
    for (const auto& s : shapes) {
        Result a = stream(view, s.make(s.n));
        Result b = stream(view, s.make(s.n * 2));
        double rr = ratio(a.stats.render_bytes, b.stats.render_bytes);
        double pr = ratio(a.stats.prefix_bytes, b.stats.prefix_bytes);
        double ir = ratio(a.stats.insert_bytes, b.stats.insert_bytes);
        if (record) {
            std::printf("| %s | %d | %.1f | %.4f | %.2f | %.2f | %.2f | %.2f | %.2f | %.2f |\n",
                s.name, s.n, a.ms, a.ms / (double)a.stats.renders,
                a.stats.render_bytes / 1e6, a.stats.prefix_bytes / 1e6,
                a.stats.insert_bytes / 1e6, rr, pr, ir);
        } else {
            std::printf("%-22s n=%5d: %7.1f ms  %6.0f us/delta  render %6.2f MB  prefix %6.2f MB  insert %5.2f MB"
                        "   | 2n: %7.1f ms  ratios render %.2f prefix %.2f insert %.2f\n",
                s.name, s.n, a.ms, a.ms / (double)a.stats.renders * 1000,
                a.stats.render_bytes / 1e6, a.stats.prefix_bytes / 1e6,
                a.stats.insert_bytes / 1e6, b.ms, rr, pr, ir);
        }
        if (s.must_be_linear) {
            // Frozen lines make the open tail O(line); doubling the reply
            // must roughly double the work, never quadruple it.
            CHECK(rr < 3.0, std::string(s.name) + ": render work grows faster than linear");
            CHECK(pr < 3.0, std::string(s.name) + ": prefix work grows faster than linear");
        }
        CHECK(a.stats.renders > 0 && b.stats.renders > a.stats.renders, "renders counted");
    }

    // The final text of the last stream must match a fresh batch render of
    // the same reply (the equality contract test_chat_view proves on small
    // inputs holds for a long one too).
    {
        std::string md = fence(200);
        ChatView fresh("fresh");
        window->AddChild(fresh.ScrollContainer());
        fresh.AppendUserText("go");
        fresh.AppendTextDelta(md);
        fresh.EndStreaming();
        stream(view, md);
        BTextView* a = view.TextView();
        BTextView* b = fresh.TextView();
        std::string ta(a->Text() + a->TextLength() - b->TextLength(), b->TextLength());
        CHECK(ta == std::string(b->Text(), b->TextLength()), "long streamed reply equals a fresh render");
    }

    std::printf(failures ? "chat_view_bench: FAILED\n" : "chat_view_bench: OK\n");
    return failures ? 1 : 0;
}
