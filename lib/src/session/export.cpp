#include <haicode/export.h>

#include <algorithm>
#include <cctype>
#include <nlohmann/json.hpp>

namespace haicode {

namespace {

using nlohmann::json;

// The visible conversation, distilled from the row types the transcript
// replays (MainWindow::_LoadHistory): everything else a row carries stays
// behind because it is never read here.
struct AttachmentView {
    std::string kind;
    std::string media_type;
    std::string path;
    std::string description;
    std::string unavailable_reason;
    bool absent = false;
    bool has_description = false;
};

struct Entry {
    enum Kind { User, Assistant, ToolCall, ToolResult, Compaction };
    Kind kind = User;
    int seq = 0;
    std::string text;                       // User / Assistant / Compaction summary
    std::string reasoning;                  // Assistant
    std::vector<AttachmentView> attachments;// User
    std::string call_id, name, input_json;  // ToolCall
    std::string output;                     // ToolResult
    bool success = true;                    // ToolResult
};

std::string basename_of(const std::string& path) {
    size_t slash = path.find_last_of('/');
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

std::vector<AttachmentView> attachments_of(const json& data) {
    std::vector<AttachmentView> out;
    auto it = data.find("attachments");
    if (it == data.end() || !it->is_array()) return out;
    for (const auto& a : *it) {
        if (!a.is_object()) continue;
        AttachmentView v;
        v.kind = a.value("kind", "image");
        v.media_type = a.value("media_type", "");
        v.path = a.value("path", "");
        v.absent = a.value("absent", false);
        v.unavailable_reason = a.value("unavailable_reason", "");
        if (a.contains("description") && a["description"].is_string()) {
            v.description = a["description"].get<std::string>();
            v.has_description = !v.description.empty();
        }
        out.push_back(std::move(v));
    }
    return out;
}

std::string dump_input(const json& input) {
    if (input.is_null()) return "";
    try {
        return input.is_string() ? input.get<std::string>() : input.dump(2);
    } catch (...) {
        return "";
    }
}

// Ordered entries: rows by seq with each complete checkpoint replayed right
// after the last row it covers — the same placement as the transcript.
std::vector<Entry> collect(const std::vector<SessionMessage>& rows,
                           const std::vector<CompactionCheckpoint>& checkpoints) {
    std::vector<const CompactionCheckpoint*> cps;
    for (const auto& c : checkpoints) cps.push_back(&c);
    std::sort(cps.begin(), cps.end(), [](auto* a, auto* b) {
        return a->through_seq < b->through_seq;
    });
    std::vector<SessionMessage> sorted = rows;
    std::stable_sort(sorted.begin(), sorted.end(), [](const SessionMessage& a,
                                                      const SessionMessage& b) {
        return a.seq < b.seq;
    });

    std::vector<Entry> out;
    size_t cp = 0;
    for (const auto& sm : sorted) {
        json data = json::parse(sm.data_json, nullptr, false);
        if (!data.is_discarded() && data.is_object()) {
            if (sm.type == "user_prompted") {
                Entry e;
                e.kind = Entry::User;
                e.seq = sm.seq;
                e.text = data.value("text", "");
                e.attachments = attachments_of(data);
                out.push_back(std::move(e));
            } else if (sm.type == "assistant_text") {
                Entry e;
                e.kind = Entry::Assistant;
                e.seq = sm.seq;
                e.reasoning = data.value("reasoning", "");
                e.text = data.value("text", "");
                out.push_back(std::move(e));
                if (data.contains("tool_calls") && data["tool_calls"].is_array()) {
                    for (const auto& tc : data["tool_calls"]) {
                        if (!tc.is_object()) continue;
                        Entry c;
                        c.kind = Entry::ToolCall;
                        c.seq = sm.seq;
                        c.call_id = tc.value("id", "");
                        c.name = tc.value("name", "");
                        c.input_json = dump_input(tc.contains("input") ? tc["input"]
                                                                      : json{});
                        out.push_back(std::move(c));
                    }
                }
            } else if (sm.type == "tool_called") {
                Entry e;
                e.kind = Entry::ToolCall;
                e.seq = sm.seq;
                e.name = data.value("tool_name", "");
                e.input_json = dump_input(data.contains("input") ? data["input"] : json{});
                out.push_back(std::move(e));
            } else if (sm.type == "tool_result") {
                Entry e;
                e.kind = Entry::ToolResult;
                e.seq = sm.seq;
                e.call_id = data.value("call_id", "");
                e.success = data.value("success", true);
                e.output = data.value("output", "");
                out.push_back(std::move(e));
            }
            // Any other row type is internal bookkeeping and never exported.
        }
        while (cp < cps.size() && sm.seq >= cps[cp]->through_seq) {
            Entry e;
            e.kind = Entry::Compaction;
            e.seq = cps[cp]->through_seq;
            e.text = cps[cp]->summary;
            out.push_back(std::move(e));
            ++cp;
        }
    }
    // Checkpoints past the last row (a compaction with nothing after it yet).
    while (cp < cps.size()) {
        Entry e;
        e.kind = Entry::Compaction;
        e.seq = cps[cp]->through_seq;
        e.text = cps[cp]->summary;
        out.push_back(std::move(e));
        ++cp;
    }
    return out;
}

std::string clamp_text(std::string s, size_t max) {
    if (max && s.size() > max) {
        s.resize(max);
        s += "\n[truncated in export]";
    }
    return s;
}

std::string quote_block(const std::string& text) {
    std::string out;
    size_t i = 0;
    while (i < text.size()) {
        size_t nl = text.find('\n', i);
        out += "> " + text.substr(i, nl == std::string::npos ? std::string::npos
                                                                : nl - i) + "\n";
        if (nl == std::string::npos) break;
        i = nl + 1;
    }
    return out;
}

std::string placeholder(const AttachmentView& a) {
    const std::string name = a.path.empty() ? std::string("unnamed") : basename_of(a.path);
    std::string s = std::string("[") + (a.kind == "text" ? "text attachment: " : "image: ")
                 + name;
    if (!a.media_type.empty()) s += " (" + a.media_type + ")";
    s += "]";
    if (a.absent) {
        s += " [unavailable" + (a.unavailable_reason.empty()
            ? std::string() : ": " + a.unavailable_reason) + "]";
    } else if (a.has_description) {
        s += " — described: " + a.description;
    }
    return s;
}

json attachment_json(const AttachmentView& a) {
    json j = {{"kind", a.kind}, {"path", a.path}};
    if (!a.media_type.empty()) j["media_type"] = a.media_type;
    if (a.absent) {
        j["absent"] = true;
        if (!a.unavailable_reason.empty()) j["unavailable_reason"] = a.unavailable_reason;
    } else if (a.has_description) {
        j["description"] = a.description;
    }
    return j;
}

std::string title_of(const SessionInfo& info) {
    std::string t = info.title;
    // Titles arrive from the model; trim surrounding whitespace.
    size_t a = t.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = t.find_last_not_of(" \t\r\n");
    return t.substr(a, b - a + 1);
}

json model_json(const SessionInfo& info) {
    json m = json::parse(info.model_json, nullptr, false);
    if (m.is_discarded() || !m.is_object()) return json::object();
    return json{{"id", m.value("id", "")},
                {"provider_id", m.value("provider_id", "")},
                {"mode", m.value("mode", "")}};
}

const char* kKindName[] = {"user", "assistant", "tool_call", "tool_result", "compaction"};

std::string render_markdown(const SessionInfo& info, const std::vector<Entry>& entries,
                            const ExportOptions& o) {
    std::string md;
    md += "# " + (title_of(info).empty() ? std::string("Untitled session") : title_of(info)) + "\n\n";
    md += "> Exported from HaiCode. Conversation text may be sensitive — review before sharing.\n";
    if (!info.directory.empty()) md += "> Project: " + info.directory + "\n";
    json m = model_json(info);
    if (m.value("id", "") != std::string())
        md += "> Model: " + m.value("id", "") + (m.value("provider_id", "") != std::string()
              ? " via " + m.value("provider_id", "") : std::string()) + "\n";
    md += "\n";

    for (const auto& e : entries) {
        switch (e.kind) {
            case Entry::User:
                md += "## You\n\n" + e.text + "\n";
                for (const auto& a : e.attachments) md += "\n_" + placeholder(a) + "_\n";
                md += "\n";
                break;
            case Entry::Assistant:
                md += "## HaiCode\n\n";
                if (o.include_reasoning && !e.reasoning.empty())
                    md += "**Thinking**\n\n" + quote_block(e.reasoning) + "\n";
                md += e.text + "\n\n";
                break;
            case Entry::ToolCall:
                md += "**Tool call:** `" + e.name + "`\n\n";
                if (!e.input_json.empty())
                    md += "```json\n" + clamp_text(e.input_json, o.max_tool_text_bytes) + "\n```\n";
                md += "\n";
                break;
            case Entry::ToolResult:
                md += std::string("**Tool result** (") + (e.success ? "ok" : "failed") + ")\n\n";
                if (o.include_tool_output && !e.output.empty())
                    md += "```\n" + clamp_text(e.output, o.max_tool_text_bytes) + "\n```\n\n";
                else if (!o.include_tool_output)
                    md += "_[output omitted]_\n\n";
                break;
            case Entry::Compaction:
                md += "---\n\n_[Context compacted — earlier messages summarized]_\n\n"
                    + quote_block(e.text) + "\n";
                break;
        }
    }
    return md;
}

std::string render_json(const SessionInfo& info, const std::vector<Entry>& entries,
                        const ExportOptions& o) {
    json doc;
    doc["format"] = "haicode-session-export";
    doc["version"] = 1;
    json session = {{"id", info.id},
                    {"title", title_of(info)},
                    {"directory", info.directory},
                    {"created_at_ms", info.time_created},
                    {"updated_at_ms", info.time_updated},
                    {"model", model_json(info)},
                    {"cost_usd", info.cost},
                    {"tokens", {{"input", info.tokens.input},
                                {"output", info.tokens.output},
                                {"reasoning", info.tokens.reasoning},
                                {"cache_read", info.tokens.cache_read},
                                {"cache_write", info.tokens.cache_write}}}};
    doc["session"] = std::move(session);
    json list = json::array();
    for (const auto& e : entries) {
        json item = {{"seq", e.seq}, {"type", kKindName[e.kind]}};
        switch (e.kind) {
            case Entry::User:
                item["text"] = e.text;
                if (!e.attachments.empty()) {
                    json atts = json::array();
                    for (const auto& a : e.attachments) atts.push_back(attachment_json(a));
                    item["attachments"] = std::move(atts);
                }
                break;
            case Entry::Assistant:
                item["text"] = e.text;
                if (o.include_reasoning && !e.reasoning.empty())
                    item["reasoning"] = e.reasoning;
                break;
            case Entry::ToolCall:
                if (!e.call_id.empty()) item["call_id"] = e.call_id;
                item["tool"] = e.name;
                if (!e.input_json.empty())
                    item["input"] = clamp_text(e.input_json, o.max_tool_text_bytes);
                break;
            case Entry::ToolResult:
                if (!e.call_id.empty()) item["call_id"] = e.call_id;
                item["success"] = e.success;
                if (o.include_tool_output)
                    item["output"] = clamp_text(e.output, o.max_tool_text_bytes);
                break;
            case Entry::Compaction:
                item["summary"] = e.text;
                break;
        }
        list.push_back(std::move(item));
    }
    doc["entries"] = std::move(list);
    return doc.dump(2) + "\n";
}

} // namespace

std::string export_session(const SessionInfo& info,
                           const std::vector<SessionMessage>& rows,
                           const std::vector<CompactionCheckpoint>& checkpoints,
                           const ExportOptions& options) {
    const std::vector<Entry> entries = collect(rows, checkpoints);
    return options.format == ExportFormat::Json
        ? render_json(info, entries, options)
        : render_markdown(info, entries, options);
}

std::string export_file_name(const SessionInfo& info, ExportFormat format) {
    std::string name = title_of(info);
    std::string clean;
    for (unsigned char c : name) {
        if (c >= 0x80 || std::isalnum(c) || c == ' ' || c == '.' || c == ',' || c == '_'
            || c == '-' || c == '(' || c == ')')
            clean += (char)c;
        else
            clean += '_';
    }
    // Collapse runs of separators and trim.
    std::string out;
    for (char c : clean) {
        if (c == '_' && (out.empty() || out.back() == '_')) continue;
        out += c;
    }
    while (!out.empty() && (out.back() == '_' || out.back() == ' ' || out.back() == '.'))
        out.pop_back();
    if (out.empty()) out = "Untitled session";
    return out + (format == ExportFormat::Json ? ".json" : ".md");
}

} // namespace haicode
