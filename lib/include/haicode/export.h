#pragma once
#include "db.h"
#include <cstddef>
#include <string>
#include <vector>

namespace haicode {

enum class ExportFormat { Markdown, Json };

struct ExportOptions {
    ExportFormat format = ExportFormat::Markdown;
    bool include_reasoning = true;
    bool include_tool_output = true;
    // Tool input/output text longer than this is cut with a marker
    // (0 = no limit).
    size_t max_tool_text_bytes = 20000;
};

// Renders a session's persisted conversation — the ordered rows from
// SessionStore::load_messages plus its complete compaction checkpoints
// (replayed at their through_seq boundary, as the transcript does) — as a
// readable Markdown document or a versioned JSON document.
//
// Only visible conversation content is emitted. Attachment payloads
// (data_b64), thinking signatures, provider reasoning items, usage
// bookkeeping and every other internal field are never read; attachments
// become explicit placeholders. Unknown row types are skipped.
std::string export_session(const SessionInfo& info,
                           const std::vector<SessionMessage>& rows,
                           const std::vector<CompactionCheckpoint>& checkpoints,
                           const ExportOptions& options = {});

// File name for an export: the session title with filesystem-hostile
// characters replaced ("Untitled session" when empty), plus the extension
// for the format.
std::string export_file_name(const SessionInfo& info, ExportFormat format);

} // namespace haicode
