#pragma once
#include <cstddef>
#include <set>
#include <string>

namespace haicode {

struct AppConfig;
struct ToolResult;

// Per-result tool output limits (opencode-style). A result over either limit
// is cut from the MIDDLE: the model receives the start, a cut note naming the
// removed range and the saved file, and the end — so the tail, where compiler
// errors and summaries usually live, stays visible. Defaults: 2,000 lines or
// 50 KiB. Configurable through the global-only "tool_output" key.
struct ToolOutputLimits {
    int max_lines = 2000;
    size_t max_bytes = 50 * 1024;
};

// Hard clamps applied to the config values (and to ToolOutputLimits itself
// when a caller constructs one by hand): lines 100–20,000, bytes 4 KiB–1 MiB.
constexpr int kToolOutputMinLines = 100;
constexpr int kToolOutputMaxLines = 20000;
constexpr size_t kToolOutputMinBytes = 4 * 1024;
constexpr size_t kToolOutputMaxBytes = 1024 * 1024;

// How much a tool collects before it stops reading: enough that the saved
// file is complete for any realistically bounded command, bounded so a
// runaway process can't exhaust memory. Past this the saved file carries a
// note that it was cut.
constexpr size_t kToolCollectCap = 1024 * 1024;

// Clamp an arbitrary pair into the allowed range.
ToolOutputLimits clamp_tool_output_limits(ToolOutputLimits limits);

// The configured limits, or the defaults when `config` is null (tests,
// legacy callers). Always clamped.
ToolOutputLimits tool_output_limits(const AppConfig* config);

// True when `text` exceeds either limit.
bool tool_output_exceeds(const std::string& text, const ToolOutputLimits& limits);

// Number of lines: newline-terminated plus a final unterminated one. "" → 0,
// "a" → 1, "a\n" → 1, "a\nb" → 2, "a\nb\n" → 2.
size_t count_lines(const std::string& text);

struct TruncatedOutput {
    std::string shown;      // text with the cut note in place of the middle
    bool truncated = false; // false: `shown` is the input unchanged
    size_t cut_from_line = 0; // first removed line (1-based), 0 when not truncated
    size_t cut_to_line = 0;   // last removed line (inclusive), 0 when not truncated
    size_t cut_bytes = 0;     // bytes removed
    size_t total_lines = 0;   // lines in the input
};

// Cut `text` from the middle when it exceeds `limits`: the start and the end
// are kept at line boundaries (never splitting a UTF-8 character), splitting
// the room left after the note roughly in half — a much shorter end gives
// its spare room to the other — and a note is inserted between them:
//
//   [lines A–B of N cut (SIZE); <saved_note>]
//
// `saved_note` describes what became of the removed text ("full output saved
// to <path> — use read with offset/limit or grep", or why it was not saved).
// Returns the input unchanged (truncated=false) when it fits.
TruncatedOutput truncate_tool_output(const std::string& text,
                                     const ToolOutputLimits& limits,
                                     const std::string& saved_note);

// Limit a text result using the budget of its final stored representation.
// The fields must already be valid UTF-8. Saves oversized diagnostics once.
void limit_text_tool_result(ToolResult& result, ToolOutputLimits limits,
                            const std::string& session_id, std::string stem);

// Human-readable byte size for the cut note ("180 KB", "2.1 MB").
std::string format_bytes(size_t bytes);

// <B_USER_DATA_DIRECTORY>/haicode/tool-output and the per-session folder
// under it. Empty when the data directory cannot be resolved. Tests redirect
// the root (set_tool_output_dir_for_testing) because the real one may sit on
// a read-only volume.
std::string tool_output_dir();
std::string tool_output_session_dir(const std::string& session_id);
void set_tool_output_dir_for_testing(const std::string& dir);

// Remove one session's saved-output folder (recursively, never following a
// symlink out of the tree). Returns "" on success or when the folder is
// already gone; an error message otherwise. Never throws.
std::string remove_tool_output_dir(const std::string& session_id);

// Save `text` as <session_dir>/<stem>.txt, owner-only (0600), atomically.
// The folder is created on demand. Returns true with the path in `path_out`;
// false with the reason in `error` (nothing is written then). `session_id`
// must be non-empty: results without a session have nowhere durable to go.
bool save_tool_output(const std::string& session_id,
                      const std::string& stem,
                      const std::string& text,
                      std::string& path_out,
                      std::string& error);

// Remove every direct subdirectory of `dir` whose name is not in `live_ids`.
// Symlinks are unlinked, never followed; failures on one entry are skipped
// and reported through `error`. Returns the number of directories removed.
int sweep_orphan_dirs(const std::string& dir,
                      const std::set<std::string>& live_ids,
                      std::string& error);

} // namespace haicode
