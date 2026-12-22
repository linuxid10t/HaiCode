// ChatGPT (Codex backend) request building — prompt-cache layout and
// reasoning replay. Regressions for the usage blow-up where per-step dynamic
// content (todos, step budget) rode in `instructions` ahead of the whole
// history, re-billing it uncached on every todo change; for the missing
// prompt_cache_key; and for reasoning being discarded between steps
// (store:false without encrypted_content), which made the model re-derive it
// every step of a tool loop.
#include <haicode/codex_params.h>
#include <haicode/engine.h>
#include <haicode/db.h>
#include <iostream>
#include <string>
#include <vector>

#define CHECK(cond, msg) \
    do { if (!(cond)) { std::cerr << "[FAIL] " << msg << "\n"; return false; } } while(0)

using json = nlohmann::json;
using namespace haicode;

static LLMRequest base_request(const std::vector<json>& messages,
                               const std::string& dynamic) {
    LLMRequest req;
    req.model_id = "gpt-5.5-codex";
    req.system = "STABLE SYSTEM PROMPT";
    req.system_dynamic = dynamic;
    req.messages = messages;
    req.tools.push_back({"read", "Read a file", json{{"type", "object"}}});
    req.cache_key = "sess_123";
    return req;
}

static bool test_dynamic_tail_keeps_prefix_stable() {
    std::vector<json> step1 = {
        {{"role", "user"}, {"content", "fix the build"}},
    };
    json b1 = build_codex_body(base_request(step1,
        "\n\n# Active todos\n\n- [ ] Fix build\n"));
    CHECK(b1["instructions"] == "STABLE SYSTEM PROMPT",
          "instructions carry only the stable system prompt");
    CHECK(b1["input"].size() == 2, "history item + dynamic tail");
    CHECK(b1["input"].back()["role"] == "user"
          && b1["input"].back()["content"].get<std::string>().find("Active todos")
             != std::string::npos,
          "dynamic content is the last input item");

    // Next step: a tool exchange was appended and the todo list changed.
    std::vector<json> step2 = step1;
    step2.push_back({{"role", "assistant"}, {"content", json::array({
        {{"type", "tool_use"}, {"id", "call_1"}, {"name", "read"},
         {"input", {{"path", "Makefile"}}}}})}});
    step2.push_back({{"role", "user"}, {"content", json::array({
        {{"type", "tool_result"}, {"tool_use_id", "call_1"},
         {"content", "all: build"}}})}});
    json b2 = build_codex_body(base_request(step2,
        "\n\n# Active todos\n\n- [x] Fix build\n"));
    CHECK(b2["instructions"] == b1["instructions"],
          "a todo change does not touch instructions");
    // Cacheable prefix: everything in step 1 except its dynamic tail must
    // reappear byte-identically at the head of step 2.
    for (size_t i = 0; i + 1 < b1["input"].size(); ++i)
        CHECK(b2["input"][i].dump() == b1["input"][i].dump(),
              "step-1 history is a byte-identical prefix of step 2");
    CHECK(b2["input"].back()["content"].get<std::string>().find("[x]")
              != std::string::npos,
          "updated dynamic content rides at the new tail");

    json b3 = build_codex_body(base_request(step1, ""));
    CHECK(b3["input"].size() == 1, "empty dynamic content adds no item");
    std::cout << "[OK] dynamic content trails input; instructions stable\n";
    return true;
}

static const char* const kCodex62Family[] = {
    "gpt-6.3-astra", "gpt-6.2-astra", "gpt-6.2-sol", "gpt-6.1-sol",
    "gpt-6.1-terra", "gpt-6.3", "gpt-6.2", "GPT-6.3-ASTRA", "gpt-7",
    "gpt-7.0-codex", "gpt-6.10",
    // The live catalog also names the generation without a minor.
    "gpt-6", "gpt-6-astra", "gpt-6-sol", "gpt-6-luna", "gpt-6.4-terra",
};
static const char* const kCodexLegacyLayout[] = {
    "gpt-5.5-codex", "gpt-5.4", "o3", "gpt-6.1", "gpt-6.0-astra", "gpt-6.01",
    "gpt-5", "codex-mini-latest", "gpt-5.6-luna", "codex-auto-review",
    "gpt-reserve", "gpt-",
};

static bool test_developer_instructions_62_family() {
    std::vector<json> history = {
        {{"role", "user"}, {"content", "fix the build"}},
        {{"role", "assistant"}, {"content", json::array({
            {{"type", "tool_use"}, {"id", "call_1"}, {"name", "read"},
             {"input", {{"path", "Makefile"}}}}})}},
        {{"role", "user"}, {"content", json::array({
            {{"type", "tool_result"}, {"tool_use_id", "call_1"},
             {"content", "all: build"}}})}},
    };
    const size_t history_items = 3;  // user, function_call, function_call_output

    for (const char* id : kCodex62Family) {
        CHECK(codex_developer_instructions(id), id);
        LLMRequest req = base_request(history, "");
        req.model_id = id;
        json b = build_codex_body(req);
        CHECK(!b.contains("instructions"), id);
        CHECK(b["input"].size() == history_items + 1, id);
        CHECK(b["input"][0]["role"] == "developer"
              && b["input"][0]["content"] == "STABLE SYSTEM PROMPT",
              "system prompt leads input as a developer message");
        CHECK(b["input"][1]["role"] == "user"
              && b["input"][1]["content"] == "fix the build",
              "history follows the developer item unchanged");
        CHECK(b["input"][2]["type"] == "function_call"
              && b["input"][3]["type"] == "function_call_output", id);
        CHECK(b.contains("include"), "6.2+ models replay encrypted reasoning");
    }
    for (const char* id : kCodexLegacyLayout) {
        CHECK(!codex_developer_instructions(id), id);
        LLMRequest req = base_request(history, "");
        req.model_id = id;
        json b = build_codex_body(req);
        CHECK(b["instructions"] == "STABLE SYSTEM PROMPT", id);
        CHECK(b["input"].size() == history_items, id);
        for (auto& item : b["input"])
            CHECK(item.value("role", "") != "developer", id);
    }
    for (const char* id : {"gpt-6.2foo", "gpt-6.2.1", "gpt-7.", "gpt-7.foo", "gpt-7.1foo"}) {
        CHECK(!codex_developer_instructions(id), id);
        LLMRequest req = base_request(history, "");
        req.model_id = id;
        json b = build_codex_body(req);
        CHECK(b["instructions"] == "STABLE SYSTEM PROMPT", id);
        CHECK(b["input"].size() == history_items, id);
        CHECK(!b.contains("include"), id);
    }

    // Empty system prompt on 6.2+: no developer item, no instructions.
    LLMRequest blank = base_request(history, "");
    blank.model_id = "gpt-6.3-astra";
    blank.system.clear();
    json b = build_codex_body(blank);
    CHECK(!b.contains("instructions"), "empty system → no instructions");
    CHECK(b["input"].size() == history_items, "empty system → no developer item");

    // Long numeric runs must classify by saturating, not overflowing.
    CHECK(codex_developer_instructions("gpt-" + std::string(40, '9')),
          "huge major saturates above 6");
    CHECK(codex_developer_instructions("gpt-6." + std::string(40, '9')),
          "huge minor saturates above 2");
    CHECK(codex_developer_instructions("gpt-6.1" + std::string(40, '9')),
          "a long minor run is still the minor, and saturates above 2");
    CHECK(!codex_developer_instructions("gpt-"), "no digits after gpt-");
    CHECK(!codex_developer_instructions("gpt-6."), "no digits after the dot");
    CHECK(!codex_developer_instructions("gpt-6.x"), "non-digit minor");
    CHECK(codex_developer_instructions("gpt-6-"), "trailing dash is still 6.x");
    std::cout << "[OK] 6.2+ developer-message layout; legacy instructions kept\n";
    return true;
}

static bool test_developer_layout_prefix_stable() {
    std::vector<json> step1 = {
        {{"role", "user"}, {"content", "fix the build"}},
    };
    auto req = [&](const std::vector<json>& msgs, const std::string& dyn) {
        LLMRequest r = base_request(msgs, dyn);
        r.model_id = "gpt-6.3-astra";
        return r;
    };
    json b1 = build_codex_body(req(step1, "\n\n# Active todos\n\n- [ ] Fix build\n"));
    CHECK(b1["input"].size() == 3, "developer + history + dynamic tail");
    CHECK(b1["input"][0]["role"] == "developer", "developer item is first");
    CHECK(b1["input"].back()["role"] == "user"
          && b1["input"].back()["content"].get<std::string>().find("Active todos")
             != std::string::npos,
          "dynamic content is still the last input item");

    std::vector<json> step2 = step1;
    step2.push_back({{"role", "assistant"}, {"content", json::array({
        {{"type", "tool_use"}, {"id", "call_1"}, {"name", "read"},
         {"input", {{"path", "Makefile"}}}}})}});
    step2.push_back({{"role", "user"}, {"content", json::array({
        {{"type", "tool_result"}, {"tool_use_id", "call_1"},
         {"content", "all: build"}}})}});
    json b2 = build_codex_body(req(step2, "\n\n# Active todos\n\n- [x] Fix build\n"));
    // Slice [0, size-1) of step 1 (developer + history, minus the dynamic
    // tail) must be byte-identical to the head of step 2.
    json p1 = json::array(), p2 = json::array();
    for (size_t i = 0; i + 1 < b1["input"].size(); ++i) p1.push_back(b1["input"][i]);
    for (size_t i = 0; i < p1.size(); ++i) p2.push_back(b2["input"][i]);
    CHECK(p1.dump() == p2.dump(),
          "developer item + history are a byte-identical cached prefix");
    CHECK(b2["input"].size() == 5, "step 2: developer + 3 history + tail");
    CHECK(b2["input"].back()["content"].get<std::string>().find("[x]")
              != std::string::npos,
          "updated dynamic content rides at the new tail");
    CHECK(!b1.contains("instructions") && !b2.contains("instructions"),
          "no top-level instructions on 6.2+");
    std::cout << "[OK] 6.2+ developer layout keeps the prefix byte-stable\n";
    return true;
}

static bool test_cache_key_and_include() {
    json b = build_codex_body(base_request({}, ""));
    CHECK(b["prompt_cache_key"] == "sess_123", "cache key forwarded");
    CHECK(b["store"] == false, "store stays false");
    CHECK(b.contains("include") && b["include"].size() == 1
          && b["include"][0] == "reasoning.encrypted_content",
          "reasoning models request encrypted reasoning");

    LLMRequest no_key = base_request({}, "");
    no_key.cache_key.clear();
    CHECK(!build_codex_body(no_key).contains("prompt_cache_key"),
          "no key, no prompt_cache_key");

    LLMRequest plain = base_request({}, "");
    plain.model_id = "gpt-4.1";
    CHECK(!build_codex_body(plain).contains("include"),
          "non-reasoning models never get include (rejected there)");
    CHECK(codex_model_reasons("codex-mini-latest")
          && codex_model_reasons("GPT-5-Codex")
          && codex_model_reasons("o4-mini")
          && !codex_model_reasons("gpt-4o"),
          "reasoning-model detection");
    std::cout << "[OK] prompt_cache_key + encrypted reasoning include\n";
    return true;
}

static bool test_reasoning_item_sanitize() {
    json streamed = {
        {"id", "rs_abc"}, {"type", "reasoning"}, {"status", "completed"},
        {"summary", json::array({{{"type", "summary_text"}, {"text", "S"}}})},
        {"encrypted_content", "ENC"},
    };
    json r = codex_reasoning_item_for_replay(streamed);
    CHECK(!r.is_null(), "reasoning item accepted");
    CHECK(!r.contains("id") && !r.contains("status"),
          "server id dropped (store:false cannot reference it)");
    CHECK(r["type"] == "reasoning" && r["encrypted_content"] == "ENC"
          && r["summary"].size() == 1, "replayable fields kept");

    json no_summary = {{"type", "reasoning"}, {"encrypted_content", "E"}};
    CHECK(codex_reasoning_item_for_replay(no_summary)["summary"].is_array(),
          "missing summary becomes []");
    CHECK(codex_reasoning_item_for_replay(
              json{{"type", "reasoning"}, {"summary", json::array()}}).is_null(),
          "no encrypted_content → not replayable");
    CHECK(codex_reasoning_item_for_replay(
              json{{"type", "message"}, {"encrypted_content", "E"}}).is_null(),
          "non-reasoning item rejected");
    std::cout << "[OK] reasoning item reduced to replayable shape\n";
    return true;
}

static bool test_translate_reasoning_order() {
    std::vector<json> msgs = {
        {{"role", "user"}, {"content", "go"}},
        {{"role", "assistant"}, {"content", json::array({
            {{"type", "thinking"}, {"thinking", "anthropic"}, {"signature", "S"}},
            {{"type", kOpenAIReasoningBlock}, {"item", {
                {"type", "reasoning"}, {"summary", json::array()},
                {"encrypted_content", "ENC1"}}}},
            {{"type", "text"}, {"text", "Reading."}},
            {{"type", "tool_use"}, {"id", "c1"}, {"name", "read"},
             {"input", json::object()}},
        })}},
    };
    auto items = translate_to_responses_items(msgs);
    CHECK(items.size() == 4, "user, reasoning, assistant text, function_call");
    CHECK(items[1]["type"] == "reasoning"
          && items[1]["encrypted_content"] == "ENC1",
          "reasoning replays first in the assistant turn");
    CHECK(items[2]["role"] == "assistant" && items[2]["content"] == "Reading.",
          "text follows reasoning");
    CHECK(items[3]["type"] == "function_call" && items[3]["call_id"] == "c1",
          "function_call follows text");
    for (auto& it : items)
        CHECK(it.dump().find("anthropic") == std::string::npos,
              "Anthropic thinking never reaches this backend");
    std::cout << "[OK] translate: reasoning → text → function_call\n";
    return true;
}

static bool test_usage_reasoning_not_double_billed() {
    // Responses usage: input_tokens includes cached_tokens and output_tokens
    // INCLUDES reasoning_tokens. compute_cost bills every bucket, so the
    // reasoning share must be split out of output, not added on top.
    json u = {
        {"input_tokens", 10000},
        {"input_tokens_details", {{"cached_tokens", 8000}}},
        {"output_tokens", 1500},
        {"output_tokens_details", {{"reasoning_tokens", 1200}}},
    };
    TokenUsage t = parse_codex_usage(u);
    CHECK(t.input == 2000 && t.cache_read == 8000, "cached split from input");
    CHECK(t.output == 300 && t.reasoning == 1200,
          "reasoning split out of output");
    CHECK(t.output + t.reasoning == 1500,
          "billed output tokens = the API's output_tokens, exactly once");

    TokenUsage bad = parse_codex_usage(json{
        {"input_tokens", 10}, {"output_tokens", 5},
        {"input_tokens_details", {{"cached_tokens", 99}}},
        {"output_tokens_details", {{"reasoning_tokens", 99}}}});
    CHECK(bad.input == 0 && bad.cache_read == 10
          && bad.output == 0 && bad.reasoning == 5,
          "inconsistent details are clamped, never negative");
    CHECK(parse_codex_usage(json{{"output_tokens", 7}}).output == 7,
          "missing details: plain output");
    std::cout << "[OK] usage: reasoning billed once\n";
    return true;
}

static SessionMessage row(const std::string& type, const std::string& data) {
    SessionMessage m;
    m.type = type;
    m.data_json = data;
    return m;
}

static bool test_assemble_replay_gating() {
    std::vector<SessionMessage> msgs = {
        row("user_prompted", R"({"text":"go"})"),
        row("assistant_text", R"({
            "role": "assistant", "text": "Reading.",
            "reasoning_items": [
                {"model": "gpt-5.5-codex", "item": {"type":"reasoning","summary":[],"encrypted_content":"MINE"}},
                {"model": "gpt-5.4",       "item": {"type":"reasoning","summary":[],"encrypted_content":"OTHER"}}
            ],
            "tool_calls": [{"id":"c1","name":"read","input":{}}]
        })"),
        row("tool_result", R"({"call_id":"c1","success":true,"output":"x"})"),
        row("assistant_text", R"({
            "role": "assistant", "text": "Done.",
            "reasoning_items": [
                {"model": "gpt-5.5-codex", "item": {"type":"reasoning","summary":[],"encrypted_content":"FINAL"}}
            ]
        })"),
    };

    ContextBuilder off;
    auto plain = off.assemble_messages(msgs, true);
    CHECK(json(plain).dump().find("openai_reasoning") == std::string::npos,
          "no replay model → reasoning never on the wire (Anthropic/OpenAI)");
    CHECK(plain[3]["content"] == "Done.", "text-only row stays a string");

    ContextBuilder on;
    on.replay_reasoning_model = "gpt-5.5-codex";
    auto out = on.assemble_messages(msgs, true);
    auto dumped = json(out).dump();
    CHECK(dumped.find("MINE") != std::string::npos
          && dumped.find("FINAL") != std::string::npos,
          "same-model reasoning replays (tool and text-only rows)");
    CHECK(dumped.find("OTHER") == std::string::npos,
          "other-model encrypted reasoning is not replayed");
    CHECK(out[1]["content"][0]["type"] == kOpenAIReasoningBlock,
          "reasoning block leads the assistant content");
    CHECK(out[3]["content"].is_array() && out[3]["content"].size() == 2
          && out[3]["content"][1]["text"] == "Done.",
          "text-only row becomes [reasoning, text]");

    // End to end through the Codex translator.
    auto items = translate_to_responses_items(out);
    int reasoning = 0;
    for (auto& it : items)
        if (it.value("type", "") == "reasoning") ++reasoning;
    CHECK(reasoning == 2, "both same-model reasoning items reach the wire");
    std::cout << "[OK] assemble_messages replays reasoning only when asked\n";
    return true;
}

static bool test_effort_mapping() {
    // Catalog parse: objects with `effort`, bare strings, junk skipped.
    json entry = {{"slug", "gpt-5.5-codex"}, {"supported_reasoning_levels",
        json::array({{{"effort", "low"}, {"description", "fast"}},
                     "medium", {{"effort", "high"}}, {{"effort", "xhigh"}},
                     42, json::object()})}};
    auto levels = parse_codex_reasoning_levels(entry);
    CHECK((levels == std::vector<std::string>{"low", "medium", "high", "xhigh"}),
          "catalog levels parsed");
    CHECK(parse_codex_reasoning_levels(json{{"slug", "x"}}).empty(),
          "no list → empty");

    const std::string m = "gpt-5.5-codex";
    // With a catalog list.
    CHECK(codex_map_effort(m, "high", levels) == "high", "supported passes");
    CHECK(codex_map_effort(m, "max", levels) == "xhigh",
          "max → xhigh (regression: sent verbatim, not an OpenAI level)");
    CHECK(codex_map_effort(m, "off", levels) == "low",
          "off without none → the lowest supported level");
    std::vector<std::string> with_none = {"none", "low", "medium", "high"};
    CHECK(codex_map_effort(m, "off", with_none) == "none",
          "off → none when the model has it (regression: omitted = default)");
    CHECK(codex_map_effort(m, "xhigh", with_none) == "high"
          && codex_map_effort(m, "max", with_none) == "high",
          "unsupported top levels step down");
    CHECK(codex_map_effort(m, "minimal", with_none) == "low",
          "a reasoning level never falls to none");
    CHECK(codex_map_effort(m, "", levels) == ""
          && codex_map_effort(m, "bogus", levels) == "",
          "default/unknown omitted");
    // Without a catalog list.
    CHECK(codex_map_effort(m, "off") == "low", "off → low fallback");
    CHECK(codex_map_effort(m, "max") == "xhigh", "max → xhigh fallback");
    CHECK(codex_map_effort(m, "medium") == "medium", "levels pass through");
    CHECK(codex_map_effort("gpt-4.1", "high") == "",
          "non-reasoning models get no effort");

    // Body: reasoning.effort follows the mapping.
    LLMRequest req = base_request({}, "");
    req.reasoning_effort = "max";
    CHECK(build_codex_body(req, levels)["reasoning"]["effort"] == "xhigh",
          "body carries the mapped effort");
    req.reasoning_effort = "off";
    CHECK(build_codex_body(req, with_none)["reasoning"]["effort"] == "none",
          "body: off → none");
    req.reasoning_effort = "";
    CHECK(!build_codex_body(req, levels).contains("reasoning"),
          "default effort omits reasoning");
    std::cout << "[OK] effort mapped to the model's catalog levels\n";
    return true;
}

int main() {
    bool ok = true;
    ok = test_dynamic_tail_keeps_prefix_stable() && ok;
    ok = test_developer_instructions_62_family() && ok;
    ok = test_developer_layout_prefix_stable() && ok;
    ok = test_cache_key_and_include() && ok;
    ok = test_reasoning_item_sanitize() && ok;
    ok = test_translate_reasoning_order() && ok;
    ok = test_assemble_replay_gating() && ok;
    ok = test_usage_reasoning_not_double_billed() && ok;
    ok = test_effort_mapping() && ok;
    if (!ok) return 1;
    std::cout << "All codex param tests passed\n";
    return 0;
}
