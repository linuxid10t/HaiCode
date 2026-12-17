// Session export: the Markdown and JSON documents carry only the visible
// conversation — ordered by seq, compaction summaries at their boundary,
// attachments as placeholders. Payloads (image base64, thinking
// signatures, encrypted reasoning items, usage bookkeeping) never appear,
// and the options gate reasoning and tool output.

#include <haicode/export.h>

#include "test_check.h"

#include <nlohmann/json.hpp>

#include <cstdio>
#include <string>
#include <vector>

using haicode::CompactionCheckpoint;
using haicode::ExportFormat;
using haicode::ExportOptions;
using haicode::SessionInfo;
using haicode::SessionMessage;
using haicode::export_file_name;
using haicode::export_session;

static const char* kSecretB64 = "SECRETB64PAYLOAD";
static const char* kSecretSig = "SECRETSIGNATURE";
static const char* kSecretEnc = "SECRETENCRYPTED";

static SessionMessage row(int seq, const char* type, const std::string& data) {
    SessionMessage m;
    m.seq = seq;
    m.session_id = "ses_test";
    m.id = "m" + std::to_string(seq);
    m.type = type;
    m.data_json = data;
    return m;
}

static void check_no_secrets(const std::string& doc, const char* what) {
    TEST_REQUIRE(doc.find(kSecretB64) == std::string::npos, std::string(what) + ": base64 payload leaked");
    TEST_REQUIRE(doc.find(kSecretSig) == std::string::npos, std::string(what) + ": thinking signature leaked");
    TEST_REQUIRE(doc.find(kSecretEnc) == std::string::npos, std::string(what) + ": encrypted reasoning leaked");
    TEST_REQUIRE(doc.find("data_b64") == std::string::npos, std::string(what) + ": data_b64 field leaked");
}

int main() {
    SessionInfo info;
    info.id = "ses_test";
    info.title = "  Fix: the login/flow?  ";
    info.directory = "/boot/home/proj";
    info.cost = 0.0125;
    info.tokens.input = 1200;
    info.tokens.output = 340;
    info.model_json = R"({"id":"claude-sonnet-4-5","provider_id":"anthropic","mode":"build","auto_edits":true})";

    // Deliberately out of order to prove the seq sort.
    std::vector<SessionMessage> rows;
    rows.push_back(row(1, "user_prompted", std::string(R"({"role":"user","text":"Please look at this screenshot and my notes.","attachments":[{"kind":"image","media_type":"image/png","path":"/tmp/shot.png","data_b64":")") + kSecretB64 + R"("},{"kind":"text","media_type":"text/plain","path":"/tmp/notes.txt","data_b64":"SECRETB64PAYLOAD"},{"kind":"image","media_type":"image/png","path":"/tmp/missing.png","absent":true,"unavailable_reason":"file not found"}]})"));
    rows.push_back(row(4, "tool_result", R"({"role":"user","call_id":"c1","output":"int main() { return 0; }","success":true,"content":[{"type":"tool_result"}]})"));
    rows.push_back(row(2, "assistant_text", std::string(R"({"role":"assistant","reasoning":"I should read the file first.","text":"Reading the file now.","thinking":[{"thinking":"...","signature":")") + kSecretSig + R"("}],"openai_reasoning":[{"type":"reasoning","encrypted_content":")" + kSecretEnc + R"("}],"tool_calls":[{"id":"c1","name":"read","input":{"path":"main.cpp"}}]})"));
    rows.push_back(row(3, "tool_called", R"({"tool_name":"read","input":{"path":"main.cpp"}})"));
    rows.push_back(row(6, "assistant_text", R"({"role":"assistant","text":"All set.","tool_calls":[]})"));
    rows.push_back(row(7, "tool_result", R"({"call_id":"c9","output":"rm: permission denied","success":false})"));
    rows.push_back(row(8, "internal_bookkeeping", R"({"secret":"SECRETB64PAYLOAD","usage":{"input":1}})"));
    rows.push_back(row(5, "user_prompted", R"({"role":"user","text":"Thanks, continue."})"));

    std::vector<CompactionCheckpoint> cps;
    CompactionCheckpoint cp;
    cp.through_seq = 3;
    cp.summary = "## Objective\nFix the login flow.\n## Completed Work\nRead main.cpp";
    cps.push_back(cp);

    // --- Markdown ---
    {
        std::string md = export_session(info, rows, cps);
        check_no_secrets(md, "markdown");
        TEST_REQUIRE(md.find("# Fix: the login/flow?") != std::string::npos, "title is trimmed");
        TEST_REQUIRE(md.find("may be sensitive") != std::string::npos, "sensitivity notice");
        TEST_REQUIRE(md.find("Project: /boot/home/proj") != std::string::npos, "project line");
        TEST_REQUIRE(md.find("Model: claude-sonnet-4-5 via anthropic") != std::string::npos, "model line");
        TEST_REQUIRE(md.find("auto_edits") == std::string::npos, "internal model flags omitted");
        // Order: user(1) assistant(2) call(3) compaction result(4) ...
        size_t u = md.find("## You");
        size_t a = md.find("## HaiCode");
        size_t t = md.find("**Tool call:** `read`");
        size_t c = md.find("[Context compacted");
        size_t r = md.find("int main() { return 0; }");
        size_t u2 = md.find("Thanks, continue.");
        TEST_REQUIRE(u < a && a < t && t < c && c < r && r < u2, "seq order with compaction at its boundary");
        TEST_REQUIRE(md.find("Fix the login flow.") != std::string::npos, "compaction summary present");
        TEST_REQUIRE(md.find("_[image: shot.png (image/png)]_") != std::string::npos, "image placeholder");
        TEST_REQUIRE(md.find("_[text attachment: notes.txt (text/plain)]_") != std::string::npos, "text attachment placeholder");
        TEST_REQUIRE(md.find("_[image: missing.png (image/png)] [unavailable: file not found]_") != std::string::npos, "absent placeholder");
        TEST_REQUIRE(md.find("**Thinking**") != std::string::npos && md.find("> I should read the file first.") != std::string::npos, "reasoning quoted");
        TEST_REQUIRE(md.find("**Tool result** (ok)") != std::string::npos, "ok result");
        TEST_REQUIRE(md.find("**Tool result** (failed)") != std::string::npos && md.find("permission denied") != std::string::npos, "failed result");
        TEST_REQUIRE(md.find("internal_bookkeeping") == std::string::npos, "unknown row type skipped");
        // The pre-checkpoint transcript (seq <= 3) still appears: export is
        // the full persisted history, not the compacted model context.
        TEST_REQUIRE(md.find("Please look at this screenshot") != std::string::npos, "full history exported");
    }
    // Options.
    {
        ExportOptions o;
        o.include_reasoning = false;
        o.include_tool_output = false;
        std::string md = export_session(info, rows, cps, o);
        TEST_REQUIRE(md.find("**Thinking**") == std::string::npos, "reasoning omitted on request");
        TEST_REQUIRE(md.find("int main()") == std::string::npos, "tool output omitted on request");
        TEST_REQUIRE(md.find("_[output omitted]_") != std::string::npos, "omission marker");
        // The compaction summary is conversation content, not tool output.
        TEST_REQUIRE(md.find("Fix the login flow.") != std::string::npos, "summary unaffected by tool option");
    }
    {
        ExportOptions o;
        o.max_tool_text_bytes = 8;
        std::string md = export_session(info, rows, cps, o);
        TEST_REQUIRE(md.find("int main") != std::string::npos && md.find("[truncated in export]") != std::string::npos, "tool output truncated at the limit");
    }

    // --- JSON ---
    {
        ExportOptions o;
        o.format = ExportFormat::Json;
        std::string doc = export_session(info, rows, cps, o);
        check_no_secrets(doc, "json");
        nlohmann::json j = nlohmann::json::parse(doc);
        TEST_REQUIRE(j["format"] == "haicode-session-export" && j["version"] == 1, "document header");
        TEST_REQUIRE(j["session"]["title"] == "Fix: the login/flow?", "session title trimmed");
        TEST_REQUIRE(j["session"]["directory"] == "/boot/home/proj", "session directory");
        TEST_REQUIRE(j["session"]["model"]["provider_id"] == "anthropic", "session model");
        TEST_REQUIRE(j["session"]["tokens"]["input"] == 1200, "session tokens");
        auto& entries = j["entries"];
        // user, assistant, tool_call(assistant tool_calls), tool_call(tool_called),
        // compaction, tool_result, user, assistant, tool_result
        TEST_REQUIRE(entries.size() == 9, std::string("entry count was ") + std::to_string(entries.size()));
        TEST_REQUIRE(entries[0]["type"] == "user" && entries[0]["seq"] == 1, "entry 0");
        TEST_REQUIRE(entries[1]["type"] == "assistant" && entries[1]["reasoning"].is_string(), "entry 1 assistant with reasoning");
        TEST_REQUIRE(entries[2]["type"] == "tool_call" && entries[2]["call_id"] == "c1" && entries[2]["tool"] == "read", "entry 2 call from assistant row");
        TEST_REQUIRE(entries[3]["type"] == "tool_call" && entries[3]["tool"] == "read" && !entries[3].contains("call_id"), "entry 3 bare tool_called row");
        TEST_REQUIRE(entries[4]["type"] == "compaction" && entries[4]["seq"] == 3 && entries[4]["summary"] == cp.summary, "entry 4 compaction at through_seq");
        TEST_REQUIRE(entries[5]["type"] == "tool_result" && entries[5]["success"] == true, "entry 5 result");
        TEST_REQUIRE(entries[8]["type"] == "tool_result" && entries[8]["success"] == false, "entry 8 failed result");
        auto& atts = entries[0]["attachments"];
        TEST_REQUIRE(atts.size() == 3, "three attachments");
        TEST_REQUIRE(atts[0]["path"] == "/tmp/shot.png" && atts[0]["media_type"] == "image/png", "image attachment fields");
        TEST_REQUIRE(!atts[0].contains("data_b64"), "attachment has no payload field");
        TEST_REQUIRE(atts[2]["absent"] == true && atts[2]["unavailable_reason"] == "file not found", "absent attachment");
        std::string serialized = entries.dump();
        check_no_secrets(serialized, "json entries");
    }
    {
        ExportOptions o;
        o.format = ExportFormat::Json;
        o.include_reasoning = false;
        o.include_tool_output = false;
        nlohmann::json j = nlohmann::json::parse(export_session(info, rows, cps, o));
        TEST_REQUIRE(!j["entries"][1].contains("reasoning"), "json reasoning omitted");
        TEST_REQUIRE(!j["entries"][5].contains("output"), "json tool output omitted");
    }

    // --- File names ---
    // ':' and '/' and '?' become '_', and a trailing one is trimmed.
    TEST_REQUIRE(export_file_name(info, ExportFormat::Markdown) == "Fix_ the login_flow.md", export_file_name(info, ExportFormat::Markdown));
    TEST_REQUIRE(export_file_name(info, ExportFormat::Json) == "Fix_ the login_flow.json", "json extension");
    SessionInfo untitled;
    TEST_REQUIRE(export_file_name(untitled, ExportFormat::Markdown) == "Untitled session.md", "untitled fallback");
    SessionInfo host;
    host.title = "a/b:c*d";
    TEST_REQUIRE(export_file_name(host, ExportFormat::Markdown) == "a_b_c_d.md", "hostile characters replaced");

    std::printf("test_session_export: OK\n");
    return 0;
}
