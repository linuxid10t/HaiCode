// util::run_subprocess — the shared cancellable subprocess runner behind
// bash/grep/diff/git/find/process/screenshot and the engine build hook.
// Covers: interrupt (pre-set and mid-run), timeout, orphaned background
// children returning promptly, output-cap truncation without exit-code
// corruption, extra_env propagation, exit codes, and fd hygiene.
#include <haicode/subprocess.h>
#include <haicode/haicode.h>
#include <haicode/tool.h>
#include <haicode/tool_output.h>
#include <haicode/util.h>
#include "test_check.h"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <functional>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(cond, msg) \
    do { if (!(cond)) { std::cerr << "[FAIL] " << (msg) << "\n"; return false; } } while(0)
// CHECK for use inside void lambdas: fail fast instead of unwinding.
#define CHECK_EXIT(cond, msg) \
    do { if (!(cond)) { std::cerr << "[FAIL] " << (msg) << "\n"; std::exit(1); } } while(0)

using haicode::util::run_subprocess;
using haicode::util::SubprocessResult;

static bool returns_fast(const std::function<void()>& fn, int seconds) {
    auto begin = std::chrono::steady_clock::now();
    fn();
    return std::chrono::steady_clock::now() - begin < std::chrono::seconds(seconds);
}

// Interrupt already set when the call begins: the child is killed almost
// immediately and the result reports `interrupted`.
static bool test_interrupt_preset() {
    std::atomic<bool> flag{true};
    bool fast = returns_fast([&] {
        SubprocessResult r = run_subprocess("sleep 60", "/tmp", 30, &flag);
        CHECK_EXIT(r.interrupted, "preset interrupt must set interrupted");
        CHECK_EXIT(!r.timed_out, "preset interrupt is not a timeout");
    }, 3);
    CHECK(fast, "preset interrupt must return within 3 s");
    std::cout << "[OK] preset interrupt kills sleep 60 promptly\n";
    return true;
}

// Interrupt lands while the child is running: same contract.
static bool test_interrupt_midrun() {
    std::atomic<bool> flag{false};
    std::thread setter([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        flag.store(true);
    });
    bool fast = returns_fast([&] {
        SubprocessResult r = run_subprocess("sleep 60", "/tmp", 30, &flag);
        CHECK_EXIT(r.interrupted, "mid-run interrupt must set interrupted");
    }, 3);
    setter.join();
    CHECK(fast, "mid-run interrupt must return within 3 s");
    std::cout << "[OK] mid-run interrupt kills sleep 60 promptly\n";
    return true;
}

// A backgrounded child keeps the pipe open but the direct child exits:
// the call must return promptly with the shell's real exit code.
static bool test_orphan_returns_promptly() {
    bool fast = returns_fast([&] {
        SubprocessResult r = run_subprocess(
            "sh -c 'echo STARTED; sleep 60' & exit 0", "/tmp", 30, nullptr);
        CHECK_EXIT(r.exit_code == 0, "backgrounded child: direct child exits 0, got " +
              std::to_string(r.exit_code));
        CHECK_EXIT(!r.timed_out && !r.interrupted, "no timeout/interrupt expected");
        CHECK_EXIT(r.output.find("STARTED") != std::string::npos,
              "orphan's early output must be captured");
    }, 5);
    CHECK(fast, "orphan case must return within 5 s, not wait the 30 s timeout");
    std::cout << "[OK] backgrounded child returns promptly with exit 0\n";
    return true;
}

// 200 KB of output against a 100 KB default cap: exit status must stay 0
// (the old popen path SIGPIPEd the child into -1) and truncation reported.
static bool test_output_cap_truncation() {
    SubprocessResult r = run_subprocess(
        "dd if=/dev/zero bs=1024 count=200 2>/dev/null", "/tmp", 30, nullptr);
    CHECK(r.exit_code == 0, "truncated success must keep exit 0, got " +
          std::to_string(r.exit_code));
    CHECK(r.truncated, "200 KB output must set truncated");
    CHECK(r.output.size() == 100 * 1024, "output must be exactly the cap, got " +
          std::to_string(r.output.size()));
    std::cout << "[OK] over-cap output: exit 0 + truncated + capped bytes\n";
    return true;
}

// Deadline expiry while the child lives.
static bool test_timeout() {
    bool fast = returns_fast([&] {
        SubprocessResult r = run_subprocess("sleep 30", "/tmp", 1, nullptr);
        CHECK_EXIT(r.timed_out, "deadline must set timed_out");
        CHECK_EXIT(!r.interrupted, "timeout is not an interrupt");
    }, 4);
    CHECK(fast, "timeout must return promptly after the 1 s deadline");
    std::cout << "[OK] timeout kills sleep 30 after 1 s\n";
    return true;
}

// extra_env entries must be visible to the command.
static bool test_extra_env() {
    SubprocessResult r = run_subprocess("echo $HAICODE_TEST_VAR", "/tmp", 10,
                                        nullptr,
                                        {{"HAICODE_TEST_VAR", "hello-481516"}});
    CHECK(r.exit_code == 0, "echo must exit 0");
    CHECK(r.output.find("hello-481516") != std::string::npos,
          "extra_env must reach the child environment: '" + r.output + "'");
    std::cout << "[OK] extra_env visible in child\n";
    return true;
}

// Plain exit-code passthrough.
static bool test_exit_codes() {
    CHECK(run_subprocess("exit 7", "/tmp", 10, nullptr).exit_code == 7,
          "exit 7 must pass through");
    CHECK(run_subprocess("exit 0", "/tmp", 10, nullptr).exit_code == 0,
          "exit 0 must pass through");
    CHECK(run_subprocess("exit 42", "/tmp", 10, nullptr).exit_code == 42,
          "exit 42 must pass through");
    std::cout << "[OK] exit codes pass through\n";
    return true;
}

// The child must not inherit the parent's file descriptors: open a real fd
// in the parent, then have the child attempt a write to that fd number. A
// closed fd makes the shell redirection fail (prints CLOSED); an inherited
// one would succeed (prints OPEN). (Haiku has no /dev/fd to list.)
static bool test_no_fd_leak() {
    int probe = open("/dev/null", O_WRONLY);
    CHECK(probe >= 3, "probe open failed or landed on a std fd");
    SubprocessResult r = run_subprocess(
        "echo x >&" + std::to_string(probe) + " 2>/dev/null && echo OPEN || echo CLOSED",
        "/tmp", 10, nullptr);
    close(probe);
    CHECK(r.exit_code == 0, "probe command must succeed: " + r.output);
    CHECK(r.output.find("CLOSED") != std::string::npos,
          "fd " + std::to_string(probe) + " must be closed in the child, got: "
          + r.output);
    std::cout << "[OK] child inherits no fds >= 3\n";
    return true;
}

// The whole stack through the tool registry: BashTool must report success
// with the shared middle cut (regression: read_pipe's pclose SIGPIPE turned
// this into exit -1 / failure). 200 KB is under the 1 MiB collection cap,
// so the cut comes from the per-result limit and names the saved file.
static bool test_bash_tool_truncation_via_registry() {
    haicode::ToolRegistry registry;
    haicode::register_builtin_tools(registry);
    haicode::PermissionGate gate;
    gate.set_rules({{"*", "*", haicode::PermissionEffect::Allow}});
    haicode::ToolContext ctx;
    ctx.working_dir = "/tmp";
    ctx.tool_name = "bash";
    ctx.interrupt = nullptr;

    haicode::ToolResult result = registry.execute(
        "bash", nlohmann::json{{"command",
            "dd if=/dev/zero bs=1024 count=200 2>/dev/null"}},
        ctx, gate);
    CHECK(result.success, "over-output bash must still succeed: " + result.error);
    // One huge line (the NUL bytes sanitize to U+FFFD, no newlines): the
    // single-line note, with both a prefix and a suffix kept.
    CHECK(result.output.find("one line of") != std::string::npos
              && result.output.find("cut in the middle") != std::string::npos,
          "output must carry the cut note");
    CHECK(result.output.find("full output") != std::string::npos,
          "note says where the full output went");
    CHECK(result.output.size() <= 50 * 1024, "shown output is under the byte limit");
    CHECK(result.output.size() > 40 * 1024, "a huge single line keeps both ends, got "
          + std::to_string(result.output.size()));
    std::cout << "[OK] BashTool via registry: success + middle cut\n";
    return true;
}

// BashTool timeout path: timed_out maps to a failed result with a clear
// error, not exit code 124.
static bool test_bash_tool_timeout() {
    haicode::ToolRegistry registry;
    haicode::register_builtin_tools(registry);
    haicode::PermissionGate gate;
    gate.set_rules({{"*", "*", haicode::PermissionEffect::Allow}});
    haicode::ToolContext ctx;
    ctx.working_dir = "/tmp";
    ctx.tool_name = "bash";

    haicode::ToolResult result = registry.execute(
        "bash", nlohmann::json{{"command", "sleep 30"}, {"timeout", 1}},
        ctx, gate);
    CHECK(!result.success, "timed-out bash must fail");
    CHECK(result.error.find("timed out") != std::string::npos,
          "error must say timed out: " + result.error);
    std::cout << "[OK] BashTool timeout: failed result with timeout error\n";
    return true;
}

// 5,000 lines through the registry: over the default 2,000-line limit, so
// the model gets the start, the cut note, and the end — and the saved file
// holds every line. The session folder lives under the real user data
// directory, so the session id is unique per run and removed afterwards.
static bool test_bash_output_cut_and_saved() {
    haicode::ToolRegistry registry;
    haicode::register_builtin_tools(registry);
    haicode::PermissionGate gate;
    gate.set_rules({{"*", "*", haicode::PermissionEffect::Allow}});
    const std::string sid = "sescut_" + std::to_string(haicode::util::now_ms());
    haicode::ToolContext ctx;
    ctx.working_dir = "/tmp";
    ctx.tool_name = "bash";
    ctx.session_id = sid;
    ctx.call_id = "call_1";

    std::string cmd = "i=1; while [ $i -le 5000 ]; do echo line $i; i=$((i+1)); done";
    haicode::ToolResult result = registry.execute(
        "bash", nlohmann::json{{"command", cmd}, {"timeout", 60}}, ctx, gate);
    CHECK(result.success, "5,000-line bash must succeed: " + result.error);
    const std::string& out = result.output;
    const std::string last = "line 5000\n";
    CHECK(out.find("line 1\n") == 0, "starts with the first line");
    CHECK(out.size() >= last.size()
              && out.compare(out.size() - last.size(), last.size(), last) == 0,
          "ends with the last line");
    CHECK(out.find("[lines ") != std::string::npos && out.find(" of 5000 cut (") != std::string::npos,
          "cut note names the removed range and total");
    CHECK(out.size() <= 50 * 1024, "shown output is under the default byte limit");
    // Kept lines plus the one-line note stay within the limit.
    CHECK(haicode::count_lines(out) <= 2000, "shown output is under the default line limit");

    // The note carries the saved path; the file holds the complete output.
    size_t p = out.find("full output saved to ");
    CHECK(p != std::string::npos, "note names the saved file");
    std::string path = out.substr(p + strlen("full output saved to "));
    path = path.substr(0, path.find(' '));
    std::ifstream f(path, std::ios::binary);
    CHECK(f.is_open(), "saved file exists: " + path);
    std::stringstream ss;
    ss << f.rdbuf();
    CHECK(haicode::count_lines(ss.str()) == 5000, "saved file holds all 5,000 lines");
    CHECK(ss.str().find("line 2500\n") != std::string::npos, "saved file holds the cut middle");
    CHECK(path == haicode::tool_output_session_dir(sid) + "/tool_call_1.txt",
          "saved under the session's own folder: " + path);
    std::string rm = haicode::remove_tool_output_dir(sid);
    CHECK(rm.empty(), "cleanup: " + rm);
    std::cout << "[OK] bash 5,000 lines: start + note + end shown, complete file saved\n";
    return true;
}

// Without a session there is nowhere durable to save, so the result is still
// cut (the model is not handed 5,000 lines) and the note says why.
static bool test_bash_output_cut_without_session() {
    haicode::ToolRegistry registry;
    haicode::register_builtin_tools(registry);
    haicode::PermissionGate gate;
    gate.set_rules({{"*", "*", haicode::PermissionEffect::Allow}});
    haicode::ToolContext ctx;
    ctx.working_dir = "/tmp";
    ctx.tool_name = "bash";

    std::string cmd = "i=1; while [ $i -le 5000 ]; do echo line $i; i=$((i+1)); done";
    haicode::ToolResult result = registry.execute(
        "bash", nlohmann::json{{"command", cmd}, {"timeout", 60}}, ctx, gate);
    CHECK(result.success, "success: " + result.error);
    CHECK(haicode::count_lines(result.output) <= 2000, "cut without a session too");
    CHECK(result.output.find("full output not saved:") != std::string::npos,
          "note explains the save failure");
    CHECK(result.output.find("line 5000\n") != std::string::npos, "end kept");
    std::cout << "[OK] bash cut without a session names the save failure\n";
    return true;
}

// JSON tools are never cut: web_extract's output is a JSON document the
// model parses, and a middle cut would corrupt it.
static bool test_json_tool_never_cut() {
    haicode::ToolRegistry registry;
    haicode::register_builtin_tools(registry);
    haicode::PermissionGate gate;
    gate.set_rules({{"*", "*", haicode::PermissionEffect::Allow}});
    haicode::ToolContext ctx;
    ctx.working_dir = "/tmp";
    ctx.tool_name = "todo_write";
    ctx.session_id = "sesjson_" + std::to_string(haicode::util::now_ms());
    // 3,000 todos: a large JSON result far over the 2,000-line limit.
    nlohmann::json todos = nlohmann::json::array();
    for (int i = 0; i < 3000; ++i)
        todos.push_back({{"content", "item " + std::to_string(i)},
                         {"activeForm", "doing " + std::to_string(i)},
                         {"status", "pending"}});
    haicode::ToolResult result = registry.execute(
        "todo_write", {{"todos", todos}}, ctx, gate);
    CHECK(result.success, "todo_write succeeds: " + result.error);
    nlohmann::json parsed = nlohmann::json::parse(result.output, nullptr, false);
    CHECK(!parsed.is_discarded() && parsed.value("count", 0) == 3000,
          "JSON output intact (never cut)");
    CHECK(result.output.find("[lines ") == std::string::npos, "no cut note on JSON output");
    CHECK(!registry.get("todo_write")->truncates_output(), "todo_write is not opted in");
    CHECK(!registry.get("read")->truncates_output(), "read is not opted in");
    CHECK(!registry.get("write")->truncates_output(), "write is not opted in");
    CHECK(!registry.get("web_extract")->truncates_output(), "web_extract is not opted in");
    CHECK(!registry.get("screenshot")->truncates_output(), "screenshot is not opted in");
    for (const char* n : {"bash", "grep", "glob", "ls", "find", "git", "diff", "symbols", "process"})
        CHECK(registry.get(n)->truncates_output(), std::string(n) + " is opted in");
    std::cout << "[OK] JSON tools are never cut; opt-ins as specified\n";
    return true;
}

// Failed results must not carry a second, uncut copy of the output: the
// engine stores error + "\n" + output, so a tool that put its output in
// `error` stored up to 1 MiB uncut next to the cut copy (git and find did).
// The stored text stays within the limits and the full text is saved once.
static bool test_failed_result_error_is_short_and_cut() {
    haicode::ToolRegistry registry;
    haicode::register_builtin_tools(registry);
    haicode::PermissionGate gate;
    gate.set_rules({{"*", "*", haicode::PermissionEffect::Allow}});
    const std::string sid = "sesfail_" + std::to_string(haicode::util::now_ms());

    // git: a committed 5,000-line file, then every line changed, so
    // `git diff --exit-code` exits 1 WITH the full 10,000-line diff.
    const std::string repo = "/tmp/hc_subproc_git_fail_" + std::to_string(haicode::util::now_ms());
    CHECK(::mkdir(repo.c_str(), 0755) == 0, "mkdir repo");
    std::string setup = "cd '" + repo + "' && git init -q -b main && "
        "i=1; while [ $i -le 5000 ]; do echo 'original line '$i; i=$((i+1)); done > big.txt && "
        "git -c user.name=t -c user.email=t@t add . && "
        "git -c user.name=t -c user.email=t@t commit -q -m init && "
        "i=1; while [ $i -le 5000 ]; do echo 'changed line '$i; i=$((i+1)); done > big.txt";
    CHECK(std::system(setup.c_str()) == 0, "git fixture");

    haicode::ToolContext ctx;
    ctx.working_dir = repo;
    ctx.session_id = sid;
    ctx.call_id = "call_git";
    auto g = registry.execute("git",
        {{"subcommand", "diff"}, {"args", nlohmann::json::array({"--exit-code"})}},
        ctx, gate);
    CHECK(!g.success, "git diff --exit-code fails on a changed tree");
    CHECK(g.error == "git exited with code 1", "git error is a short message, got: " + g.error);
    const auto limits = haicode::tool_output_limits(nullptr);
    std::string stored = g.error + "\n" + g.output;
    CHECK(!haicode::tool_output_exceeds(stored, limits),
          "stored failed git result within the limits, got " + std::to_string(stored.size()));
    CHECK(g.output.find("full output saved to ") != std::string::npos, "cut note names the saved file");
    CHECK(g.output.find("diff --git") == 0, "diff starts with its header");
    CHECK(g.output.find("-original line 1\n") != std::string::npos, "the first removed line is in the head");
    {
        const std::string last_added = "+changed line 5000\n";
        CHECK(g.output.size() >= last_added.size()
                  && g.output.compare(g.output.size() - last_added.size(),
                                      last_added.size(), last_added) == 0,
              "diff ends at the last added line (the errors are at the end)");
    }
    {
        size_t p = g.output.find("full output saved to ");
        std::string saved = g.output.substr(p + strlen("full output saved to "));
        saved = saved.substr(0, saved.find(' '));
        std::ifstream sf(saved, std::ios::binary);
        CHECK(sf.is_open(), "saved file exists: " + saved);
        std::stringstream ss;
        ss << sf.rdbuf();
        CHECK(haicode::count_lines(ss.str()) >= 10000, "saved file holds the complete diff");
    }

    // find: a missing start path makes find exit nonzero with a short
    // error and no listing, which does not exercise "big output + failure"
    // (the tool takes a single start path). The mechanism — output that a
    // tool puts in `error` — is covered directly by the registry safety net
    // below with a stub tool, which is deterministic for any user.
    {
        const std::string tree = "/tmp/hc_subproc_find_fail_" + std::to_string(haicode::util::now_ms());
        CHECK(::mkdir(tree.c_str(), 0755) == 0, "mkdir tree");
        std::string mk = "i=1; while [ $i -le 5000 ]; do touch '" + tree + "/f'$i'.txt'; i=$((i+1)); done";
        CHECK(std::system(mk.c_str()) == 0, "find fixture");
        ctx.call_id = "call_find";
        auto ok_find = registry.execute("find", {{"path", tree}, {"name", "*.txt"}}, ctx, gate);
        CHECK(ok_find.success, "a clean find succeeds");
        CHECK(ok_find.error.empty(), "a successful find has no error text");
        CHECK(!haicode::tool_output_exceeds(ok_find.error + "\n" + ok_find.output,
                                            haicode::tool_output_limits(nullptr)),
              "successful 5,000-file find is within the limits");
        auto bad_find = registry.execute("find",
            {{"path", tree + "/does-not-exist"}, {"name", "*.txt"}}, ctx, gate);
        CHECK(!bad_find.success, "find on a missing path fails");
        CHECK(bad_find.error.find("find error") != std::string::npos
                  && bad_find.error.find("f1.txt") == std::string::npos,
              "find failure is a short message, not the output: " + bad_find.error);
        std::string cleanup_tree = "rm -rf '" + tree + "'";
        (void)std::system(cleanup_tree.c_str());
    }

    // The registry safety net: a tool that puts a huge text in `error` (the
    // old git/find pattern) gets it cut too, so the stored error + output
    // can never exceed the limits, and the note points at the saved file.
    {
        class ErrorFloodTool : public haicode::Tool {
        public:
            std::string name() const override { return "errorflood"; }
            bool truncates_output() const override { return true; }
            std::string description() const override { return "floods error"; }
            nlohmann::json input_schema() const override { return nlohmann::json::object(); }
            std::string required_permission() const override { return "errorflood"; }
            haicode::ToolResult execute(const nlohmann::json&,
                                        const haicode::ToolContext&) override {
                std::string big;
                for (int i = 1; i <= 5000; ++i) big += "diag line " + std::to_string(i) + "\n";
                return {false, "short output", big};
            }        };
        haicode::ToolRegistry reg2;
        reg2.register_tool(std::make_shared<ErrorFloodTool>());
        haicode::PermissionGate gate2;
        gate2.set_rules({{"*", "*", haicode::PermissionEffect::Allow}});
        haicode::ToolContext c2;
        c2.working_dir = "/tmp";
        c2.session_id = sid;
        c2.call_id = "call_err";
        auto e = reg2.execute("errorflood", nlohmann::json::object(), c2, gate2);
        CHECK(!e.success, "the failing stub fails");
        CHECK(e.output == "short output", "output untouched");
        CHECK(e.error.find("diag line 1\n") == 0, "error keeps its start");
        CHECK(e.error.rfind("diag line 5000\n") == e.error.size() - 15, "error keeps its end");
        CHECK(!haicode::tool_output_exceeds(e.error, haicode::tool_output_limits(nullptr)),
              "error text within the limits, got " + std::to_string(e.error.size()));
        CHECK(e.error.find("error text cut") != std::string::npos, "error carries its own cut note");
    }

    std::string rm = haicode::remove_tool_output_dir(sid);
    CHECK(rm.empty(), "cleanup: " + rm);
    std::string cleanup = "rm -rf '" + repo + "'";
    (void)std::system(cleanup.c_str());
    std::cout << "[OK] failed results: short error, cut output, saved once; error safety net\n";
    return true;
}

int main() {
    std::cout << "=== run_subprocess: cancellable subprocess runner ===\n\n";
    // Saved tool output goes under a scratch root: the real user data
    // directory may be read-only on this image.
    char root_buf[256];
    std::snprintf(root_buf, sizeof(root_buf), "/tmp/hc_subproc_tool_output_XXXXXX");
    CHECK_EXIT(mkdtemp(root_buf) != nullptr, "mkdtemp");
    haicode::set_tool_output_dir_for_testing(root_buf);

    bool ok = true;
    ok &= test_failed_result_error_is_short_and_cut();
    ok &= test_interrupt_preset();
    ok &= test_interrupt_midrun();
    ok &= test_orphan_returns_promptly();
    ok &= test_output_cap_truncation();
    ok &= test_timeout();
    ok &= test_extra_env();
    ok &= test_exit_codes();
    ok &= test_no_fd_leak();
    ok &= test_bash_tool_truncation_via_registry();
    ok &= test_bash_tool_timeout();
    ok &= test_bash_output_cut_and_saved();
    ok &= test_bash_output_cut_without_session();
    ok &= test_json_tool_never_cut();
    haicode::set_tool_output_dir_for_testing("");
    {
        std::string cleanup = "rm -rf '" + std::string(root_buf) + "'";
        (void)std::system(cleanup.c_str());
    }
    std::cout << (ok ? "\nAll subprocess tests passed!\n"
                     : "\nSome tests FAILED.\n");
    return ok ? 0 : 1;
}
