// HttpClient::post_sse failure reporting + provider-level empty-success fix
// (review #8). A one-shot local TCP server serves canned responses; a closed
// port stands in for an unreachable endpoint.
#include <haicode/util.h>
#include <haicode/haicode.h>
#include <haicode/provider.h>
#include <haicode/robo_buddy.h>
#include <haicode/codex_auth.h>
#include <haicode/codex_params.h>
#include <algorithm>
#include <condition_variable>
#include <memory>
#include <cstdlib>
#include <nlohmann/json.hpp>
#include <iostream>
#include <mutex>
#include <string>
#include <vector>
#include <cstring>
#include <atomic>
#include <chrono>
#include <csignal>
#include <thread>
#include <sys/socket.h>
#include <poll.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>

#define CHECK(cond, msg) \
    do { if (!(cond)) { std::cerr << "[FAIL] " << (msg) << "\n"; return false; } } while(0)

// Bind 127.0.0.1:0, return the chosen port (fd stays open in `listen_fd`).
static int bind_ephemeral(int& listen_fd) {
    listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) return -1;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = inet_addr("127.0.0.1");
    addr.sin_port = 0;
    if (bind(listen_fd, (sockaddr*)&addr, sizeof(addr)) != 0) return -1;
    if (listen(listen_fd, 1) != 0) return -1;
    socklen_t len = sizeof(addr);
    if (getsockname(listen_fd, (sockaddr*)&addr, &len) != 0) return -1;
    return ntohs(addr.sin_port);
}

// accept() is guarded by poll(): the loopback stack occasionally fails or
// silently drops a client's connect (seen at a high rate when two connects
// race), and an unbounded accept() would then wedge the server thread and the
// test's join() forever. Every inline server lambda must go through this.
static int accept_bounded(int listen_fd, int timeout_ms = 10000) {
    pollfd p{listen_fd, POLLIN, 0};
    if (poll(&p, 1, timeout_ms) <= 0) return -1;
    return accept(listen_fd, nullptr, nullptr);
}

// Accept one connection, drain the request, write `response`, close.
static void serve_once(int listen_fd, const std::string& response) {
    int c = accept_bounded(listen_fd);
    if (c < 0) return;
    // Don't hang forever on a misbehaving client.
    timeval tv{2, 0};
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    timeval stv{15, 0};
    setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &stv, sizeof(stv));
    char buf[4097];
    while (true) {
        ssize_t n = recv(c, buf, sizeof(buf) - 1, 0);
        if (n <= 0) break;
        buf[n] = '\0';
        // drain until EOF or timeout — curl sends one small request
        if (strstr(buf, "Content-Length") != nullptr
                && strstr(buf, "\r\n\r\n") != nullptr)
            break;
    }
    (void)!write(c, response.data(), response.size());
    close(c);
}

// Drain request headers (works for GET and small POST bodies alike — one
// packet carries headers, and usually the whole request).
static void drain_request(int c) {
    timeval tv{2, 0};
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    char buf[4097];
    while (true) {
        ssize_t n = recv(c, buf, sizeof(buf) - 1, 0);
        if (n <= 0) break;
        buf[n] = '\0';
        if (strstr(buf, "\r\n\r\n") != nullptr) break;
    }
}

static bool test_transport_failure_reports_minus_one() {
    int fd = -1;
    int port = bind_ephemeral(fd);
    CHECK(port > 0, "ephemeral bind failed");
    close(fd);  // nothing listens now

    haicode::HttpClient http;
    long code = 42;
    std::string terr = "unset";
    int events = 0;
    http.post_sse("http://127.0.0.1:" + std::to_string(port),
                  {}, "{}",
                  [&](const haicode::SSEEvent&) { events++; return true; },
                  &code, &terr);
    CHECK(code == -1, "closed port must report response_code -1");
    CHECK(!terr.empty(), "transport error text should be set");
    CHECK(events == 0, "no SSE events should be delivered on transport failure");
    std::cout << "[OK] post_sse transport failure -> -1, no events\n";
    return true;
}

static bool test_http_500_reports_code_and_no_events() {
    int fd = -1;
    int port = bind_ephemeral(fd);
    CHECK(port > 0, "ephemeral bind failed");
    std::thread t([&]() {
        serve_once(fd, "HTTP/1.1 500 Internal Server Error\r\n"
                       "Content-Type: application/json\r\n"
                       "Connection: close\r\n"
                       "\r\n"
                       "{\"error\":{\"message\":\"boom\"}}");
    });

    haicode::HttpClient http;
    long code = 0;
    std::string terr;
    int events = 0;
    http.post_sse("http://127.0.0.1:" + std::to_string(port),
                  {}, "{}",
                  [&](const haicode::SSEEvent&) { events++; return true; },
                  &code, &terr);
    t.join();
    close(fd);
    CHECK(code == 500, "HTTP 500 must be reported as the response code");
    CHECK(events == 0, "error document must not fire the SSE callback");
    CHECK(terr.find("boom") != std::string::npos,
          "body excerpt should surface the server's message: " + terr);
    std::cout << "[OK] post_sse HTTP 500 -> code 500 + body excerpt\n";
    return true;
}

static bool test_clean_sse_stream_delivers_events() {
    int fd = -1;
    int port = bind_ephemeral(fd);
    CHECK(port > 0, "ephemeral bind failed");
    std::thread t([&]() {
        serve_once(fd, "HTTP/1.1 200 OK\r\n"
                       "Content-Type: text/event-stream\r\n"
                       "Connection: close\r\n"
                       "\r\n"
                       "event: one\n"
                       "data: first\n"
                       "\n"
                       "event: two\n"
                       "data: second\n"
                       "\n");
    });

    haicode::HttpClient http;
    long code = 0;
    std::string terr;
    std::vector<std::string> datas;
    http.post_sse("http://127.0.0.1:" + std::to_string(port),
                  {}, "{}",
                  [&](const haicode::SSEEvent& ev) {
                      datas.push_back(ev.data);
                      return true;
                  },
                  &code, &terr);
    t.join();
    close(fd);
    CHECK(code == 200, "successful stream should report 200");
    CHECK(terr.empty(), "no transport error on success");
    CHECK(datas.size() == 2 && datas[0] == "first" && datas[1] == "second",
          "events must arrive complete and in order");
    std::cout << "[OK] post_sse clean stream -> events in order, code 200\n";
    return true;
}

// End-to-end proof of the empty-success fix: an Anthropic provider pointed
// at a dead endpoint must call on_error and NEVER on_finish.
static bool test_anthropic_provider_dead_endpoint() {
    int fd = -1;
    int port = bind_ephemeral(fd);
    CHECK(port > 0, "ephemeral bind failed");
    close(fd);

    auto provider = haicode::make_anthropic_provider(
        "k", "http://127.0.0.1:" + std::to_string(port));

    haicode::LLMRequest req;
    req.model_id = "claude-x";
    req.messages = {nlohmann::json{{"role", "user"}, {"content", "hi"}}};

    bool got_error = false, got_finish = false;
    haicode::StreamCallbacks cbs;
    cbs.on_error = [&](const std::string& e) {
        got_error = true;
        std::cout << "  (on_error: " << e << ")\n";
    };
    cbs.on_finish = [&](haicode::FinishReason, haicode::TokenUsage,
                        std::vector<haicode::ToolCall>) {
        got_finish = true;
    };
    provider->stream(req, cbs);
    CHECK(got_error, "dead endpoint must produce on_error");
    CHECK(!got_finish, "dead endpoint must NOT produce an empty on_finish");
    std::cout << "[OK] anthropic provider reports failure, no empty finish\n";
    return true;
}

// Z.ai's Anthropic-compatible endpoint reports input_tokens: 0 in
// message_start and only populates the input buckets in message_delta.usage.
// The parser must take those cumulative buckets from message_delta too, or
// usage.total_input() stays 0, the engine publishes context_tokens = 0, and
// the context meter is blank on every step (tok_last_input is never seeded).
static bool test_anthropic_message_delta_carries_input_tokens() {
    int fd = -1;
    int port = bind_ephemeral(fd);
    CHECK(port > 0, "ephemeral bind failed");
    auto ev = [](const char* event, const nlohmann::json& data) {
        return std::string("event: ") + event + "\ndata: " + data.dump() + "\n\n";
    };
    std::thread t([&]() {
        serve_once(fd, "HTTP/1.1 200 OK\r\n"
                       "Content-Type: text/event-stream\r\n"
                       "Connection: close\r\n"
                       "\r\n"
                       + ev("message_start", {{"type", "message_start"},
                            {"message", {{"usage", {{"input_tokens", 0},
                                                    {"output_tokens", 0}}}}}})
                       + ev("content_block_start", {{"type", "content_block_start"},
                            {"index", 0},
                            {"content_block", {{"type", "text"}, {"text", ""}}}})
                       + ev("content_block_delta", {{"type", "content_block_delta"},
                            {"index", 0},
                            {"delta", {{"type", "text_delta"}, {"text", "Hi"}}}})
                       + ev("content_block_stop", {{"type", "content_block_stop"},
                            {"index", 0}})
                       + ev("message_delta", {{"type", "message_delta"},
                            {"delta", {{"stop_reason", "end_turn"}}},
                            {"usage", {{"input_tokens", 14},
                                       {"output_tokens", 14},
                                       {"cache_read_input_tokens", 0}}}})
                       + ev("message_stop", {{"type", "message_stop"}}));
    });

    auto provider = haicode::make_anthropic_provider(
        "k", "http://127.0.0.1:" + std::to_string(port));

    haicode::LLMRequest req;
    req.model_id = "glm-x";
    req.messages = {nlohmann::json{{"role", "user"}, {"content", "hi"}}};

    bool got_finish = false;
    haicode::TokenUsage final_usage;
    haicode::StreamCallbacks cbs;
    cbs.on_finish = [&](haicode::FinishReason, haicode::TokenUsage u,
                        std::vector<haicode::ToolCall>) {
        got_finish = true;
        final_usage = u;
    };
    provider->stream(req, cbs);
    t.join();
    close(fd);
    CHECK(got_finish, "stream should finish normally");
    CHECK(final_usage.input == 14,
          "message_delta.usage.input_tokens must reach on_finish, got "
          + std::to_string(final_usage.input));
    CHECK(final_usage.total_input() == 14,
          "total_input must be non-zero so the context meter has a size");
    CHECK(final_usage.output == 14,
          "output_tokens still parsed from message_delta");
    std::cout << "[OK] anthropic: message_delta usage buckets populate input\n";
    return true;
}

// Two concurrent post_sse calls on ONE HttpClient (each provider owns one
// client, and ProviderRegistry hands that provider to every session thread):
// each callback must receive exactly its own server's events, in order. The
// per-client SSE parse state this guards against made session A's tokens land
// in session B's callback and raced on the shared buffer. Looped — a single
// pass can pass by luck.
//
// The connections are established one after the other and both bodies are
// released together: the streams still overlap on one client, but the two
// connect() calls never race — racing loopback connects are the net stack
// failure trigger described at accept_bounded().
static bool test_concurrent_post_sse_streams_isolated() {
    auto wait_flag = [](const std::atomic<bool>& flag) {
        for (int i = 0; i < 150 && !flag.load(); i++)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
    };
    for (int iter = 0; iter < 10; iter++) {
        int fd_a = -1, fd_b = -1;
        int port_a = bind_ephemeral(fd_a);
        int port_b = bind_ephemeral(fd_b);
        CHECK(port_a > 0 && port_b > 0, "ephemeral binds failed");

        const std::string hdr =
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n";
        const std::string body_a = hdr +
            "event: a\ndata: a1\n\nevent: a\ndata: a2\n\nevent: a\ndata: a3\n\n";
        const std::string body_b = hdr +
            "event: b\ndata: b1\n\nevent: b\ndata: b2\n\nevent: b\ndata: b3\n\n";

        std::atomic<bool> a_accepted{false}, b_accepted{false}, go{false};
        auto serve = [&](int lfd, const std::string& body, std::atomic<bool>& accepted) {
            int c = accept_bounded(lfd);
            if (c < 0) return;
            drain_request(c);
            accepted = true;
            wait_flag(go);
            (void)!write(c, body.data(), body.size());
            close(c);
        };
        std::thread srv_a([&] { serve(fd_a, body_a, a_accepted); });
        std::thread srv_b([&] { serve(fd_b, body_b, b_accepted); });

        haicode::HttpClient http;  // deliberately ONE client, two requests
        std::vector<std::string> got_a, got_b;
        long code_a = 0, code_b = 0;

        std::thread req_a([&]() {
            std::string terr;
            http.post_sse("http://127.0.0.1:" + std::to_string(port_a), {}, "{}",
                          [&](const haicode::SSEEvent& ev) {
                              got_a.push_back(ev.event + ":" + ev.data);
                              return true;
                          }, &code_a, &terr);
        });
        std::thread req_b([&]() {
            wait_flag(a_accepted);  // A is connected before B's connect starts
            std::string terr;
            http.post_sse("http://127.0.0.1:" + std::to_string(port_b), {}, "{}",
                          [&](const haicode::SSEEvent& ev) {
                              got_b.push_back(ev.event + ":" + ev.data);
                              return true;
                          }, &code_b, &terr);
        });
        wait_flag(a_accepted);
        wait_flag(b_accepted);
        go = true;  // both connections up: release both bodies together
        req_a.join();
        req_b.join();
        srv_a.join();
        srv_b.join();
        close(fd_a);
        close(fd_b);

        const std::string it = " (iter " + std::to_string(iter) + ")";
        CHECK(code_a == 200 && code_b == 200,
              "both concurrent requests should report 200" + it);
        CHECK(got_a.size() == 3, "A should see exactly 3 events" + it + ", got " +
              std::to_string(got_a.size()));
        CHECK(got_b.size() == 3, "B should see exactly 3 events" + it + ", got " +
              std::to_string(got_b.size()));
        CHECK(got_a == std::vector<std::string>({"a:a1", "a:a2", "a:a3"}),
              "A's stream must contain only A's events in order" + it);
        CHECK(got_b == std::vector<std::string>({"b:b1", "b:b2", "b:b3"}),
              "B's stream must contain only B's events in order" + it);
    }
    std::cout << "[OK] concurrent post_sse on one client: streams isolated (10 iters)\n";
    return true;
}

// A callback returning false is a deliberate early stop (consumer cancel,
// OpenAI [DONE]): not a transport failure — exactly the events before the
// stop are delivered and the HTTP status is still reported.
static bool test_callback_false_stops_stream_cleanly() {
    int fd = -1;
    int port = bind_ephemeral(fd);
    CHECK(port > 0, "ephemeral bind failed");
    std::thread t([&]() {
        serve_once(fd,
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: text/event-stream\r\n"
            "Connection: close\r\n"
            "\r\n"
            "event: one\ndata: first\n\n"
            "event: two\ndata: second\n\n"
            "event: three\ndata: third\n\n");
    });

    haicode::HttpClient http;
    long code = 0;
    std::string terr = "unset";
    std::vector<std::string> datas;
    http.post_sse("http://127.0.0.1:" + std::to_string(port),
                  {}, "{}",
                  [&](const haicode::SSEEvent& ev) {
                      datas.push_back(ev.data);
                      return false;  // stop after the first event
                  },
                  &code, &terr);
    t.join();
    close(fd);
    CHECK(datas.size() == 1 && datas[0] == "first",
          "exactly the first event before the stop, got " +
          std::to_string(datas.size()));
    CHECK(code == 200,
          "deliberate stop is not a transport failure — code stays 200, got " +
          std::to_string(code));
    CHECK(terr.empty(), "no transport error on deliberate stop, got: " + terr);
    std::cout << "[OK] callback-false stop: 1 event, code 200, no error\n";
    return true;
}

// Serve each accepted connection with responses[i] in order (redirect hops
// need multiple requests on one listener). accept() is deadline-bounded so
// a client that never sends the next hop can never hang the join.
static void serve_responses(int listen_fd, const std::vector<std::string>& responses) {
    for (const auto& r : responses) {
        timeval tv{10, 0};
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(listen_fd, &fds);
        int ready = select(listen_fd + 1, &fds, nullptr, nullptr, &tv);
        if (ready <= 0) return;
        int c = accept(listen_fd, nullptr, nullptr);
        if (c < 0) return;
        drain_request(c);
        (void)!write(c, r.data(), r.size());
        close(c);
    }
}

// State shared with the client thread, which may outlive this function on
// a regression (cancel fails, thread detached) — shared_ptr ownership keeps
// a detached thread from dangling against this stack frame.
struct CancelWaitState {
    haicode::HttpClient http;
    std::atomic<bool> done{false};
    long code = 42;
    std::string terr = "unset";
};

// Cancel while the transfer is silent: the server accepts, drains the
// request, optionally writes headers, then goes quiet. write_cb never fires
// in this phase — regression for cancels that used to ride data arrival and
// therefore did nothing until the 60 s low-speed / 300 s timeout.
static bool test_cancel_aborts_silent_wait(bool send_headers) {
    int fd = -1;
    int port = bind_ephemeral(fd);
    CHECK(port > 0, "ephemeral bind failed");

    auto st = std::make_shared<CancelWaitState>();
    std::atomic<bool> request_seen{false};

    std::thread srv([&] {
        int c = accept_bounded(fd);
        if (c < 0) return;
        drain_request(c);
        if (send_headers)
            (void)!write(c, "HTTP/1.1 200 OK\r\n"
                            "Content-Type: text/event-stream\r\n\r\n", 56);
        request_seen = true;
        for (int i = 0; i < 100 && !st->done; i++)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        close(c);
    });

    std::thread client([st, port] {
        st->http.post_sse("http://127.0.0.1:" + std::to_string(port), {}, "{}",
                          [](const haicode::SSEEvent&) { return true; },
                          &st->code, &st->terr);
        st->done = true;
    });

    // Wait until the request is registered (server drained it), then cancel.
    for (int i = 0; i < 50 && !request_seen; i++)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    auto begin = std::chrono::steady_clock::now();
    st->http.cancel();
    for (int i = 0; i < 50 && !st->done; i++)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    bool fast = std::chrono::steady_clock::now() - begin < std::chrono::seconds(5);
    if (st->done) client.join();
    else          client.detach();  // safe: state owned via shared_ptr
    srv.join();
    close(fd);

    CHECK(st->done, "post_sse must return after cancel() during a silent wait");
    CHECK(fast, "cancel must abort within ~1 s, not ride the low-speed timeout");
    CHECK(st->code == -1, "cancelled silent wait reports transport code -1");
    CHECK(st->terr.empty(), "cancel is silent — no transport error text, got: "
          + st->terr);
    std::cout << "[OK] cancel aborts silent wait (headers="
              << (send_headers ? "sent" : "none") << ") in <5s, silent\n";
    return true;
}

// cancel() is STICKY: a request registered AFTER the cancel (the app quit
// between the worker creating its client and calling get()) must return -1
// at once without touching the network. The listener exists only so a
// regression — an actual connection — is observable.
static bool test_cancel_before_request_is_sticky() {
    int fd = -1;
    int port = bind_ephemeral(fd);
    CHECK(port > 0, "ephemeral bind failed");
    std::atomic<bool> connected{false};
    std::thread srv([&] {
        int c = accept_bounded(fd, /*timeout_ms=*/3000);
        if (c >= 0) { connected = true; close(c); }
    });

    haicode::HttpClient http;
    http.cancel();  // before any request is registered
    auto begin = std::chrono::steady_clock::now();
    long code = 0;
    bool truncated = false;
    std::string body = http.get("http://127.0.0.1:" + std::to_string(port) + "/",
                                {}, 30, &code, &truncated);
    auto elapsed = std::chrono::steady_clock::now() - begin;
    srv.join();
    close(fd);

    CHECK(code == -1, "get() after cancel() reports -1 without a transfer");
    CHECK(body.empty(), "no body after a sticky cancel");
    CHECK(!truncated, "not flagged truncated");
    CHECK(elapsed < std::chrono::seconds(2), "sticky cancel returns immediately");
    CHECK(!connected, "sticky cancel must not open a connection");
    std::cout << "[OK] cancel() before get() is sticky (no connection, -1)\n";
    return true;
}

// abort_inflight() is the INTERRUPT counterpart to cancel(): it must leave
// the client usable. Regression: providers used to call the sticky cancel()
// from their scoped interrupt path, so interrupting the only stream on a
// provider poisoned its long-lived HttpClient — every later turn on that
// one provider returned -1 ("network unavailable") until HaiCode restarted,
// while other providers, each with their own client, kept working.
static bool test_abort_inflight_is_not_sticky() {
    int fd = -1;
    int port = bind_ephemeral(fd);
    CHECK(port > 0, "ephemeral bind failed");
    std::atomic<bool> connected{false};
    std::thread srv([&] {
        int c = accept_bounded(fd, /*timeout_ms=*/3000);
        if (c < 0) return;
        connected = true;
        drain_request(c);
        std::string resp = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n"
                           "Connection: close\r\n\r\nok";
        (void)!write(c, resp.data(), resp.size());
        close(c);
    });

    haicode::HttpClient http;
    http.abort_inflight();  // nothing in flight; must NOT poison the client
    long code = 0;
    bool truncated = false;
    std::string body = http.get("http://127.0.0.1:" + std::to_string(port) + "/",
                                {}, 30, &code, &truncated);
    srv.join();
    close(fd);

    CHECK(connected, "get() after abort_inflight() must open a connection");
    CHECK(code == 200, "and succeed — abort_inflight is not sticky");
    CHECK(body == "ok", "body received");
    std::cout << "[OK] abort_inflight() leaves the client usable\n";
    return true;
}

// A stream interrupted BEFORE its HTTP request registers must still abort
// promptly. The provider's per-stream flag is handed to post_sse as
// external_cancel and polled by the progress callback, so this must not
// ride the stall timeout (which, on a local server, is 30 minutes). The
// server accepts and then sends nothing — the exact silent-prefill shape.
static bool test_external_cancel_aborts_silent_stream() {
    int fd = -1;
    int port = bind_ephemeral(fd);
    CHECK(port > 0, "ephemeral bind failed");
    std::atomic<bool> connected{false};
    std::thread srv([&] {
        int c = accept_bounded(fd);
        if (c < 0) return;
        drain_request(c);
        connected = true;
        // Send headers, then silence: body-phase callbacks never fire, so
        // only the progress callback can observe the flag.
        (void)!write(c, "HTTP/1.1 200 OK\r\n"
                        "Content-Type: text/event-stream\r\n\r\n", 56);
        for (int i = 0; i < 100; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        close(c);
    });

    auto code = std::make_shared<long>(0);
    auto done = std::make_shared<std::atomic<bool>>(false);
    // Interrupted before the request even starts: the flag is set first.
    std::atomic<bool> external{true};
    std::thread client([port, code, done, &external] {
        haicode::HttpClient http;
        http.set_stall_timeout(600);  // would be the bound WITHOUT the flag
        http.post_sse("http://127.0.0.1:" + std::to_string(port), {}, "{}",
                      [](const haicode::SSEEvent&) { return true; },
                      code.get(), nullptr, nullptr, &external);
        *done = true;
    });
    auto begin = std::chrono::steady_clock::now();
    for (int i = 0; i < 100 && !*done; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    bool fast = std::chrono::steady_clock::now() - begin < std::chrono::seconds(5);
    if (*done) client.join(); else client.detach();
    srv.join();
    close(fd);

    CHECK(*done, "post_sse returns when external_cancel is already set");
    CHECK(fast, "and promptly, not on the stall timeout");
    CHECK(*code == -1, "reports transport code -1");
    CHECK(connected, "the request did reach the server (so this tested the body phase)");
    std::cout << "[OK] external_cancel aborts a silent stream before registration\n";
    return true;
}

// cancel()'s sticky flag must be set under the same lock as the sweep.
// Hammer register-vs-cancel: after cancel() returns, every request that
// started before or during it must see -1 (swept, or refused by the sticky
// flag) — none may sneak in unflagged. A regression here is probabilistic,
// so the loop is wide.
static bool test_sticky_cancel_races_registration() {
    int fd = -1;
    int port = bind_ephemeral(fd);
    CHECK(port > 0, "ephemeral bind failed");
    std::atomic<bool> stop{false};
    std::atomic<bool> cancelled{false};
    std::atomic<int> served_after_cancel{0};
    std::thread srv([&] {
        while (!stop) {
            int c = accept_bounded(fd, /*timeout_ms=*/200);
            if (c < 0) continue;
            if (cancelled.load()) ++served_after_cancel;
            drain_request(c);
            std::string resp = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n"
                               "Connection: close\r\n\r\nok";
            (void)!write(c, resp.data(), resp.size());
            close(c);
        }
    });

    haicode::HttpClient http;
    std::atomic<int> refused{0};              // requests that correctly returned -1
    std::vector<std::thread> racers;
    for (int t = 0; t < 4; ++t) {
        racers.emplace_back([&] {
            while (!stop) {
                long code = 0;
                http.get("http://127.0.0.1:" + std::to_string(port) + "/",
                         {}, 10, &code);
                if (code == -1) ++refused;
            }
        });
    }
    // Let requests flow, then cancel mid-stream and give the racers a moment
    // to fire more requests against the now-sticky client.
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    http.cancel();
    cancelled = true;
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    stop = true;
    for (auto& r : racers) r.join();
    stop = true;
    srv.join();
    close(fd);

    // Generous allowance: a connection that was already in the accept queue
    // when cancel() fired may still be drained. Four racers each keep one
    // request in flight, and under a loaded machine several can be queued at
    // the instant cancel() lands, so the bound scales with the racer count
    // rather than assuming a single straggler. Anything beyond that is a
    // request that slipped past the sweep AND the sticky flag.
    CHECK(served_after_cancel <= 2 * 4,
          "connections after cancel() must be refused, got "
              + std::to_string(served_after_cancel));
    CHECK(refused > 0, "post-cancel requests were refused with -1");
    std::cout << "[OK] sticky cancel vs registration: refused=" << refused
              << " accepted-after-cancel=" << served_after_cancel << "\n";
    return true;
}

// Bodies over the 10 MB cap: the transfer aborts, the truncated prefix is
// returned with the real HTTP code, and *truncated is set.
static bool test_get_body_cap() {
    int fd = -1;
    int port = bind_ephemeral(fd);
    CHECK(port > 0, "ephemeral bind failed");
    const size_t total = 10 * 1024 * 1024 + 4096;  // just over the cap

    std::thread srv([&] {
        int c = accept_bounded(fd);
        if (c < 0) return;
        drain_request(c);
        std::string hdr = "HTTP/1.1 200 OK\r\nContent-Length: "
                        + std::to_string(total)
                        + "\r\nConnection: close\r\n\r\n";
        (void)!write(c, hdr.data(), hdr.size());
        std::string chunk(64 * 1024, 'x');
        size_t sent = 0;
        while (sent < total) {
            ssize_t w = send(c, chunk.data(), std::min(chunk.size(), total - sent), 0);
            if (w <= 0) break;  // client aborted at the cap — expected
            sent += static_cast<size_t>(w);
        }
        close(c);
    });

    haicode::HttpClient http;
    long code = 0;
    bool truncated = false;
    std::string body = http.get("http://127.0.0.1:" + std::to_string(port) + "/",
                                {}, 30, &code, &truncated);
    srv.join();
    close(fd);
    CHECK(code == 200, "over-cap body still reports the real HTTP code");
    CHECK(truncated, "over-cap body must set truncated");
    CHECK(body.size() == 10 * 1024 * 1024,
          "exactly the 10 MB cap returned, got " + std::to_string(body.size()));
    std::cout << "[OK] get() over-cap body: code 200 + truncated + capped prefix\n";
    return true;
}

// SSE spec: consecutive data: lines join with \n into ONE event payload —
// they are not separate events and the last must not drop the earlier ones.
static bool test_multiline_data_joins() {
    int fd = -1;
    int port = bind_ephemeral(fd);
    CHECK(port > 0, "ephemeral bind failed");
    std::thread t([&] {
        serve_once(fd,
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: text/event-stream\r\n"
            "Connection: close\r\n"
            "\r\n"
            "data: first\n"
            "data: second\n"
            "data: third\n"
            "\n");
    });

    haicode::HttpClient http;
    long code = 0;
    std::string terr;
    std::vector<std::string> datas;
    http.post_sse("http://127.0.0.1:" + std::to_string(port), {}, "{}",
                  [&](const haicode::SSEEvent& ev) {
                      datas.push_back(ev.data);
                      return true;
                  }, &code, &terr);
    t.join();
    close(fd);
    CHECK(code == 200, "stream should report 200");
    CHECK(datas.size() == 1, "three data: lines are ONE event, got " +
          std::to_string(datas.size()));
    CHECK(!datas.empty() && datas[0] == "first\nsecond\nthird",
          "data lines join with \\n, got: '" + (datas.empty() ? "" : datas[0]) + "'");
    std::cout << "[OK] multi-line data: joins into one \\n-joined event\n";
    return true;
}

// get() follows same-host redirects (path change) manually...
static bool test_get_same_host_redirect_followed() {
    int fd = -1;
    int port = bind_ephemeral(fd);
    CHECK(port > 0, "ephemeral bind failed");
    std::thread t([&] {
        serve_responses(fd, {
            "HTTP/1.1 302 Found\r\nLocation: /final\r\nContent-Length: 0\r\n"
            "Connection: close\r\n\r\n",
            "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nConnection: close\r\n\r\nFINAL",
        });
    });

    haicode::HttpClient http;
    long code = 0;
    std::string body = http.get("http://127.0.0.1:" + std::to_string(port) + "/start",
                                {}, 20, &code);
    t.join();
    close(fd);
    CHECK(code == 200, "same-host 302 must be followed to 200, got " +
          std::to_string(code));
    CHECK(body == "FINAL", "final hop body must be returned, got: " + body);
    std::cout << "[OK] get() follows same-host 302 (manual hop loop)\n";
    return true;
}

// ...but never a cross-host redirect: the 3xx is returned as-is instead of
// re-sending headers (credentials) to a host the server names.
static bool test_get_cross_host_redirect_not_followed() {
    int fd = -1;
    int port = bind_ephemeral(fd);
    CHECK(port > 0, "ephemeral bind failed");
    std::thread t([&] {
        serve_responses(fd, {
            "HTTP/1.1 302 Found\r\nLocation: http://localhost:1/steal\r\n"
            "Content-Length: 4\r\nConnection: close\r\n\r\nBAIT",
        });
    });

    haicode::HttpClient http;
    long code = 0;
    std::string body = http.get("http://127.0.0.1:" + std::to_string(port) + "/",
                                {}, 20, &code);
    t.join();
    close(fd);
    CHECK(code == 302, "cross-host 302 must be returned as-is, got " +
          std::to_string(code));
    CHECK(body == "BAIT", "redirect body itself is the response");
    std::cout << "[OK] get() returns cross-host 302 as-is (no header re-send)\n";
    return true;
}

// post_sse carries credentials: never follows redirects, same host or not.
static bool test_post_sse_never_follows_redirect() {
    int fd = -1;
    int port = bind_ephemeral(fd);
    CHECK(port > 0, "ephemeral bind failed");
    std::thread t([&] {
        serve_responses(fd, {
            "HTTP/1.1 302 Found\r\nLocation: /elsewhere\r\nContent-Length: 0\r\n"
            "Connection: close\r\n\r\n",
        });
    });

    haicode::HttpClient http;
    long code = 0;
    std::string terr;
    int events = 0;
    http.post_sse("http://127.0.0.1:" + std::to_string(port), {}, "{}",
                  [&](const haicode::SSEEvent&) { events++; return true; },
                  &code, &terr);
    t.join();
    close(fd);
    CHECK(code == 302, "post_sse must report the 302 itself, got " +
          std::to_string(code));
    CHECK(events == 0, "no events from a redirect response");
    std::cout << "[OK] post_sse never follows redirects\n";
    return true;
}

// Retry-After capture (Task 25): seconds-form header lands in the out-param
// and is appended to the HTTP-level error text; HTTP-dates are ignored.
static bool test_retry_after_captured() {
    int fd = -1;
    int port = bind_ephemeral(fd);
    CHECK(port > 0, "ephemeral bind failed");
    std::thread t([&]() {
        serve_once(fd, "HTTP/1.1 429 Too Many Requests\r\n"
                       "Retry-After: 7\r\n"
                       "Content-Type: application/json\r\n"
                       "Connection: close\r\n"
                       "\r\n"
                       "{\"error\":{\"message\":\"rate limited\"}}");
    });

    haicode::HttpClient http;
    long code = 0;
    std::string terr, ra;
    http.post_sse("http://127.0.0.1:" + std::to_string(port),
                  {}, "{}", [](const haicode::SSEEvent&) { return true; },
                  &code, &terr, &ra);
    t.join();
    CHECK(code == 429, "429 reported");
    CHECK(ra == "7", "seconds-form Retry-After captured");
    CHECK(terr.find("[retry-after: 7]") != std::string::npos,
          "marker appended to the error text");

    // HTTP-date form: ignored, out-param stays empty.
    int fd2 = -1;
    int port2 = bind_ephemeral(fd2);
    CHECK(port2 > 0, "second ephemeral bind failed");
    std::thread t2([&]() {
        serve_once(fd2, "HTTP/1.1 503 Service Unavailable\r\n"
                        "Retry-After: Wed, 21 Oct 2026 07:28:00 GMT\r\n"
                        "Connection: close\r\n"
                        "\r\n"
                        "{\"error\":{\"message\":\"down\"}}");
    });
    long code2 = 0;
    std::string terr2, ra2;
    http.post_sse("http://127.0.0.1:" + std::to_string(port2),
                  {}, "{}", [](const haicode::SSEEvent&) { return true; },
                  &code2, &terr2, &ra2);
    t2.join();
    CHECK(code2 == 503, "503 reported");
    CHECK(ra2.empty(), "HTTP-date Retry-After ignored");
    std::cout << "[OK] post_sse Retry-After: seconds captured, dates ignored\n";
    return true;
}

// Read one full HTTP request (headers + Content-Length body) into `out`.
// The provider's POST body can span several packets, unlike drain_request's
// single-recv assumption.
static void read_full_request(int c, std::string& out) {
    timeval tv{5, 0};
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    char buf[4096];
    while (true) {
        size_t hdr_end = out.find("\r\n\r\n");
        if (hdr_end != std::string::npos) {
            size_t cl = 0;
            size_t p = out.find("Content-Length:");
            if (p == std::string::npos) p = out.find("content-length:");
            if (p != std::string::npos && p < hdr_end)
                cl = std::strtoul(out.c_str() + p + 15, nullptr, 10);
            if (out.size() >= hdr_end + 4 + cl) return;
        }
        ssize_t n = recv(c, buf, sizeof(buf), 0);
        if (n <= 0) return;
        out.append(buf, n);
    }
}

struct StallState {
    haicode::HttpClient http;
    std::atomic<bool> done{false};
    long code = 42;
    std::string terr;
    std::vector<std::string> datas;
};

// The stall limit is per-client and honored both ways: a short limit aborts
// a silent server (transport error, code -1), and a disabled limit (<= 0, as
// a stand-in for the 30-minute local-server limit) rides out a silence
// longer than the short limit's abort time, then delivers the events — the
// llama.cpp prefill case that the fixed 60 s limit killed.
static bool test_stall_timeout_configurable() {
    auto run = [](long stall_s, int silent_ms, std::shared_ptr<StallState> st,
                  double& elapsed_s) -> bool {
        int fd = -1;
        int port = bind_ephemeral(fd);
        if (port <= 0) return false;
        st->http.set_stall_timeout(stall_s);
        std::thread srv([fd, silent_ms, st] {
            int c = accept_bounded(fd);
            if (c < 0) return;
            drain_request(c);
            for (int waited = 0; waited < silent_ms && !st->done; waited += 50)
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            std::string r = "HTTP/1.1 200 OK\r\n"
                            "Content-Type: text/event-stream\r\n"
                            "Connection: close\r\n\r\n"
                            "data: late\n\n";
            if (!st->done) (void)!write(c, r.data(), r.size());
            close(c);
        });
        auto begin = std::chrono::steady_clock::now();
        st->http.post_sse("http://127.0.0.1:" + std::to_string(port), {}, "{}",
                          [st](const haicode::SSEEvent& ev) {
                              st->datas.push_back(ev.data);
                              return true;
                          },
                          &st->code, &st->terr);
        st->done = true;
        elapsed_s = std::chrono::duration<double>(
            std::chrono::steady_clock::now() - begin).count();
        srv.join();
        close(fd);
        return true;
    };

    CHECK(haicode::HttpClient().stall_timeout()
              == haicode::HttpClient::kDefaultStallTimeoutSec,
          "a fresh client starts at the 60 s default");

    // Short limit vs a 25 s silence: aborts well before the server speaks.
    auto shortst = std::make_shared<StallState>();
    double short_s = 0;
    CHECK(run(1, 25000, shortst, short_s), "short-limit server setup failed");
    std::cout << "  (1 s stall limit aborted after " << short_s << " s: "
              << shortst->terr << ")\n";
    CHECK(shortst->code == -1, "stalled stream reports transport code -1");
    CHECK(!shortst->terr.empty(), "stall abort carries a transport error");
    CHECK(shortst->datas.empty(), "no events from a stalled stream");
    CHECK(short_s < 20, "short stall limit must fire long before 25 s");

    // Disabled limit vs a silence longer than the short limit took to abort.
    auto longst = std::make_shared<StallState>();
    double long_s = 0;
    int silence_ms = static_cast<int>(short_s * 1000) + 2000;
    CHECK(run(0, silence_ms, longst, long_s), "no-limit server setup failed");
    CHECK(longst->code == 200, "silent-then-streaming server reports 200, got "
          + std::to_string(longst->code) + " / " + longst->terr);
    CHECK(longst->terr.empty(), "no transport error when the limit is off");
    CHECK(longst->datas.size() == 1 && longst->datas[0] == "late",
          "events after a long silence are delivered");
    std::cout << "[OK] stall limit: 1 s aborts a silent server; disabled rides out "
              << silence_ms / 1000.0 << " s of silence\n";
    return true;
}

// llama.cpp flavor end to end: the request asks for return_progress, and the
// prompt_progress chunks streamed during prefill (role-only delta, null
// content) produce no text — only the real content arrives, then a clean
// finish with usage.
static bool test_llamacpp_progress_chunks_ignored() {
    int fd = -1;
    int port = bind_ephemeral(fd);
    CHECK(port > 0, "ephemeral bind failed");

    auto chunk = [](const std::string& extra_delta, const std::string& tail) {
        return "data: {\"choices\":[{\"finish_reason\":null,\"index\":0,"
               "\"delta\":{" + extra_delta + "}}],"
               "\"object\":\"chat.completion.chunk\"" + tail + "}\n\n";
    };
    std::string progress_delta = "\"role\":\"assistant\",\"content\":null";
    std::string response =
        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
        "Connection: close\r\n\r\n"
        + chunk(progress_delta, ",\"prompt_progress\":{\"total\":4096,"
                "\"cache\":0,\"processed\":0,\"time_ms\":0}")
        + chunk(progress_delta, ",\"prompt_progress\":{\"total\":4096,"
                "\"cache\":0,\"processed\":2048,\"time_ms\":6800}")
        + chunk(progress_delta, ",\"prompt_progress\":{\"total\":4096,"
                "\"cache\":0,\"processed\":4096,\"time_ms\":13600}")
        + chunk("\"content\":\"Hello\"", "")
        + "data: {\"choices\":[{\"finish_reason\":\"stop\",\"index\":0,"
          "\"delta\":{}}]}\n\n"
        + "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":4096,"
          "\"completion_tokens\":1}}\n\n"
        + "data: [DONE]\n\n";

    std::string request;
    std::thread srv([&] {
        int c = accept_bounded(fd);
        if (c < 0) return;
        read_full_request(c, request);
        (void)!write(c, response.data(), response.size());
        close(c);
    });

    auto provider = haicode::make_openai_compat_provider(
        "", "http://127.0.0.1:" + std::to_string(port) + "/v1", "llama",
        "llamacpp");
    haicode::LLMRequest req;
    req.model_id = "qwen3-32b";
    req.messages = {nlohmann::json{{"role", "user"}, {"content", "hi"}}};

    std::string text, err;
    bool finished = false;
    haicode::TokenUsage usage;
    haicode::FinishReason reason = haicode::FinishReason::ToolUse;
    haicode::StreamCallbacks cbs;
    cbs.on_text_delta = [&](const std::string&, const std::string& d) { text += d; };
    cbs.on_error = [&](const std::string& e) { err = e; };
    cbs.on_finish = [&](haicode::FinishReason fr, haicode::TokenUsage u,
                        std::vector<haicode::ToolCall>) {
        finished = true; reason = fr; usage = u;
    };
    provider->stream(req, cbs);
    srv.join();
    close(fd);

    size_t body_at = request.find("\r\n\r\n");
    auto body = nlohmann::json::parse(
        body_at == std::string::npos ? "" : request.substr(body_at + 4),
        nullptr, false);
    CHECK(!body.is_discarded(), "server should receive a JSON request body");
    CHECK(body.value("return_progress", false),
          "llama.cpp request carries return_progress:true");
    CHECK(err.empty(), "progress chunks must not raise an error, got: " + err);
    CHECK(finished, "stream finishes normally after progress chunks");
    CHECK(text == "Hello", "only real content becomes text, got: '" + text + "'");
    CHECK(reason == haicode::FinishReason::EndTurn, "finish_reason stop -> EndTurn");
    CHECK(usage.output == 1, "usage chunk still parsed after progress chunks");
    std::cout << "[OK] llama.cpp: return_progress sent, prompt_progress chunks skipped\n";
    return true;
}

// Local scripted replies; the last entry repeats.
class PropsServer {
public:
    // `concurrent`: serve every connection on its own thread, so a held
    // first response does not block later ones — a real server handles the
    // /props probe and a chat POST in parallel, and the single-threaded
    // loop below would otherwise park the POST in the accept backlog.
    PropsServer(std::vector<std::pair<long, std::string>> script, bool hold_first = false,
                bool concurrent = false)
        : script_(std::move(script)), held_(hold_first), concurrent_(concurrent) {
        port_ = bind_ephemeral(fd_);
        if (port_ > 0) th_ = std::thread([this] { run(); });
    }
    ~PropsServer() {
        stopped_.store(true);
        release();
        if (fd_ >= 0) shutdown(fd_, SHUT_RDWR);
        if (th_.joinable()) th_.join();
        for (auto& w : workers_) if (w.joinable()) w.join();
        if (fd_ >= 0) close(fd_);
    }
    int port() const { return port_; }
    std::vector<std::string> hits() {
        std::lock_guard lock(mu_);
        std::vector<std::string> lines;
        for (const auto& req : requests_) lines.push_back(req.substr(0, req.find("\r\n")));
        return lines;
    }
    std::string request(size_t index) {
        std::lock_guard lock(mu_);
        return index < requests_.size() ? requests_[index] : "";
    }
    bool wait_for_hit() {
        std::unique_lock lock(mu_);
        return cv_.wait_for(lock, std::chrono::seconds(3), [this] { return !requests_.empty(); });
    }
    void release() {
        {
            std::lock_guard lock(mu_);
            held_ = false;
        }
        cv_.notify_all();
    }
private:
    void run() {
        while (!stopped_.load()) {
            int c = accept_bounded(fd_, 1500);
            if (c < 0) continue;
            if (concurrent_) {
                std::thread w([this, c] { serve(c); });
                std::lock_guard lock(workers_mu_);
                workers_.push_back(std::move(w));
            } else {
                serve(c);
            }
        }
    }
    void serve(int c) {
        timeval tv{5, 0};
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        std::string req;
        read_full_request(c, req);
        std::unique_lock lock(mu_);
        const size_t hit = requests_.size();
        requests_.push_back(std::move(req));
        cv_.notify_all();
        if (hit == 0) cv_.wait(lock, [this] { return !held_; });
        lock.unlock();
        const auto& [code, body] = script_[std::min(hit, script_.size() - 1)];
        const std::string hdr = "HTTP/1.1 " + std::to_string(code)
            + (code == 200 ? " OK" : " Err")
            + "\r\nContent-Type: application/json\r\nContent-Length: "
            + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n";
        (void)!write(c, hdr.data(), hdr.size());
        (void)!write(c, body.data(), body.size());
        close(c);
    }
    int fd_ = -1;
    int port_ = -1;
    std::vector<std::pair<long, std::string>> script_;
    std::mutex mu_;
    std::condition_variable cv_;
    bool held_;
    bool concurrent_ = false;
    std::mutex workers_mu_;
    std::vector<std::thread> workers_;
    std::atomic<bool> stopped_{false};
    std::vector<std::string> requests_;
    std::thread th_;
};

static const char* kPropsVisionModel = R"({
  "default_generation_settings": {"n_ctx": 65536},
  "total_slots": 4,
  "model_alias": "unsloth/Qwen3.6-35B-A3B-GGUF",
  "modalities": {"vision": true, "video": false, "audio": false},
  "chat_template_caps": {
    "supports_tools": true, "supports_tool_calls": true,
    "supports_parallel_tool_calls": false,
    "reasoning_effort_levels": ["low", "high"]
  },
  "build_info": "b8681-Debian"
})";

static bool test_llamacpp_props_discovery() {
    PropsServer srv({{200, kPropsVisionModel}});
    CHECK(srv.port() > 0, "ephemeral bind failed");
    const std::string base = "http://127.0.0.1:" + std::to_string(srv.port()) + "/v1";

    auto prov = haicode::make_openai_compat_provider("", base, "llamacpp", "llamacpp");
    CHECK(prov != nullptr, "llamacpp provider constructed");

    // Before any fetch: unknown, and peek never touches the network.
    haicode::ModelCapabilities p0 = prov->peek_model_capabilities("my-vlm");
    CHECK(p0.vision == -1 && p0.supports_tools == -1 && !p0.effort_levels_reported,
          "peek before discovery is unknown");
    CHECK(prov->peek_model_context("my-vlm") == 0, "no context before discovery");
    CHECK(srv.hits().empty(), "peek made no request");

    haicode::ModelCapabilities c = prov->get_model_capabilities("my-vlm");
    CHECK(c.vision == 1, "vision discovered");
    CHECK(c.supports_tools == 1, "tools discovered");
    CHECK(c.effort_levels_reported, "effort levels reported");
    CHECK(c.effort_levels == std::vector<std::string>({"low", "high"}), "effort levels");
    CHECK(srv.hits().size() == 1, "one GET for the first discovery");
    CHECK(srv.hits()[0].rfind("GET /props ", 0) == 0,
          "/v1 stripped: request hit the server root /props, got: " + srv.hits()[0]);

    // A second get, a peek, and the context path all read the cache.
    (void)prov->get_model_capabilities("my-vlm");
    CHECK(srv.hits().size() == 1, "success is cached for the provider's lifetime");
    haicode::ModelCapabilities pk = prov->peek_model_capabilities("my-vlm");
    CHECK(pk.vision == 1 && pk.effort_levels_reported, "peek returns the cached report");
    CHECK(prov->get_model_context("my-vlm") == 65536,
          "context path reads n_ctx from the shared /props fetch");
    CHECK(srv.hits().size() == 1, "context path made no extra request");
    CHECK(prov->peek_model_context("my-vlm") == 65536, "context cache kept in step");
    std::cout << "[OK] llama.cpp /props: discovery, /v1 stripping, one GET\n";

    // Other flavors never report capabilities and never fetch /props.
    PropsServer untouched({{200, kPropsVisionModel}});
    const std::string obase = "http://127.0.0.1:" + std::to_string(untouched.port()) + "/v1";
    auto ollama = haicode::make_openai_compat_provider("", obase, "ollama", "ollama");
    haicode::ModelCapabilities o = ollama->get_model_capabilities("x");
    CHECK(o.vision == -1 && !o.effort_levels_reported, "non-llamacpp stays unknown");
    CHECK(untouched.hits().empty(), "non-llamacpp never GETs /props");
    std::cout << "[OK] llama.cpp /props: other flavors untouched\n";
    return true;
}

static bool test_llamacpp_props_failure_backoff_and_recovery() {
    // 503 (still loading) → 503 → 200. A server that comes up after HaiCode
    // must be picked up; one that stays down must not be hammered.
    PropsServer srv({{503, R"({"error":"Loading model"})"},
                     {503, R"({"error":"Loading model"})"},
                     {200, kPropsVisionModel}});
    CHECK(srv.port() > 0, "ephemeral bind failed");
    const std::string base = "http://127.0.0.1:" + std::to_string(srv.port());

    auto prov = haicode::make_openai_compat_provider("", base, "llamacpp", "llamacpp");
    haicode::ModelCapabilities c = prov->get_model_capabilities("m");
    CHECK(c.vision == -1 && !c.effort_levels_reported, "failure reads as unknown");
    CHECK(prov->get_model_context("m") == 0, "failure leaves context unknown");
    CHECK(srv.hits().size() == 1, "first probe made");

    // Within the backoff window (2 s initially): no further request.
    for (int i = 0; i < 5; ++i) (void)prov->get_model_capabilities("m");
    CHECK(srv.hits().size() == 1, "backoff window: repeated calls make no request");
    // The context path shares the same gate.
    CHECK(prov->get_model_context("m") == 0, "context path still unknown in window");
    CHECK(srv.hits().size() == 1, "context path respects the backoff window too");

    // Past the window the probe runs again. Wait > initial 2 s backoff.
    std::this_thread::sleep_for(std::chrono::milliseconds(2600));
    (void)prov->get_model_capabilities("m");
    CHECK(srv.hits().size() == 2, "past the window a retry happens");
    // Still 503 → unknown, and the next wait doubled (4 s).
    c = prov->peek_model_capabilities("m");
    CHECK(c.vision == -1, "second failure still unknown");

    std::this_thread::sleep_for(std::chrono::milliseconds(4200));
    c = prov->get_model_capabilities("m");
    CHECK(srv.hits().size() == 3, "third probe after the doubled window");
    CHECK(c.vision == 1 && c.effort_levels_reported, "recovered server discovered");
    CHECK(prov->peek_model_context("m") == 65536, "context discovered on recovery");
    // Now cached: no more requests ever.
    (void)prov->get_model_capabilities("m");
    (void)prov->get_model_context("m");
    CHECK(srv.hits().size() == 3, "success is then cached for good");

    // Single-flight with a shared result: while a probe is in flight,
    // cancellable concurrent callers on the same model make no second
    // request, and every one of them receives the probe's result (not an
    // artificial "unknown"). These are the real callers — the GUI discovery
    // worker and the stream path both pass a cancel flag.
    PropsServer slow({{200, kPropsVisionModel}}, /*hold_first=*/true);
    const std::string sbase = "http://127.0.0.1:" + std::to_string(slow.port());
    auto sp = haicode::make_openai_compat_provider("", sbase, "llamacpp", "llamacpp");
    std::atomic<int> good{0};
    std::vector<std::thread> callers;
    for (int i = 0; i < 6; ++i) {
        callers.emplace_back([&, i] {
            std::atomic<bool> none{false};
            haicode::ModelDiscoveryResult r = sp->discover_model("m", true, &none);
            if (r.context == 65536 && r.capabilities.vision == 1
                    && r.capabilities.effort_levels_reported)
                good++;
            (void)i;
        });
    }
    CHECK(slow.wait_for_hit(), "the probe reached the server");
    // Let the other callers pile up behind the in-flight probe.
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    slow.release();
    for (auto& t : callers) t.join();
    CHECK(slow.hits().size() == 1,
          "single-flight: 6 concurrent callers → exactly one GET, got "
              + std::to_string(slow.hits().size()));
    CHECK(good == 6, "every concurrent caller received the shared result, got "
                         + std::to_string(good));
    CHECK(sp->peek_model_capabilities("m").vision == 1, "result is cached afterwards");

    // A caller with no cancel flag must NEVER wait on a foreign probe: it has
    // no way to be released, so an unbounded wait here would hang it for the
    // probe's whole HTTP timeout. It takes the immediate cache miss instead,
    // and the finished probe still lands in the cache for the next caller.
    PropsServer foreign({{200, kPropsVisionModel}}, /*hold_first=*/true);
    const std::string fbase = "http://127.0.0.1:" + std::to_string(foreign.port());
    auto fp = haicode::make_openai_compat_provider("", fbase, "llamacpp", "llamacpp");
    std::thread owner_nofix([&] { (void)fp->get_model_capabilities("m"); });
    CHECK(foreign.wait_for_hit(), "owner's probe reached the server");
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    auto miss_started = std::chrono::steady_clock::now();
    haicode::ModelCapabilities miss = fp->get_model_capabilities("m");
    auto miss_took = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now() - miss_started).count();
    CHECK(miss.vision == -1, "a no-cancel caller behind a live probe reads unknown");
    CHECK(miss_took < 150, "a no-cancel caller does not wait on a foreign probe, took "
                               + std::to_string(miss_took) + " ms");
    foreign.release();
    owner_nofix.join();
    CHECK(fp->peek_model_capabilities("m").vision == 1,
          "the owner's result is still cached after the no-cancel miss");

    std::cout << "[OK] llama.cpp /props: failure backoff, recovery, single-flight\n";
    return true;
}

static bool test_llamacpp_cancelled_waiter_and_probe() {
    // A caller that is cancelled while waiting behind a live probe returns
    // promptly without a result, and does not disturb the probe or its
    // backoff state.
    PropsServer held({{200, kPropsVisionModel}}, /*hold_first=*/true);
    const std::string hbase = "http://127.0.0.1:" + std::to_string(held.port());
    auto hp = haicode::make_openai_compat_provider("", hbase, "llamacpp", "llamacpp");
    std::thread owner([&] { (void)hp->get_model_capabilities("m"); });
    CHECK(held.wait_for_hit(), "owner's probe reached the server");
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    std::atomic<bool> cancel{false};
    std::thread waiter([&] {
        (void)hp->discover_model("m", true, &cancel);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    auto started_at = std::chrono::steady_clock::now();
    cancel.store(true);
    waiter.join();
    auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - started_at).count();
    CHECK(waited < 700, "a cancelled waiter returns promptly, took "
                           + std::to_string(waited) + " ms");
    held.release();
    owner.join();
    CHECK(hp->peek_model_capabilities("m").vision == 1,
          "the cancelled waiter did not disturb the probe owner");

    // A bounded join that times out (the probe is still held) returns no
    // result, does not take the slot, and does not record a failure: the
    // owner's eventual success is cached untouched.
    PropsServer slowjoin({{200, kPropsVisionModel}}, /*hold_first=*/true);
    const std::string jbase = "http://127.0.0.1:" + std::to_string(slowjoin.port());
    auto jp = haicode::make_openai_compat_provider("", jbase, "llamacpp", "llamacpp");
    std::thread jowner([&] { (void)jp->get_model_capabilities("m"); });
    CHECK(slowjoin.wait_for_hit(), "join owner's probe reached the server");
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    std::atomic<bool> none{false};
    auto join_started = std::chrono::steady_clock::now();
    haicode::ModelDiscoveryResult timed_out = jp->discover_model("m", true, &none);
    auto join_took = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now() - join_started).count();
    CHECK(timed_out.context == 0 && timed_out.capabilities.vision == -1,
          "a timed-out join returns no result");
    CHECK(join_took >= 700 && join_took < 2000,
          "a join behind a held probe waits the bounded time then gives up, took "
              + std::to_string(join_took) + " ms");
    slowjoin.release();
    jowner.join();
    CHECK(jp->peek_model_capabilities("m").vision == 1,
          "a timed-out join leaves the owner's result intact");

    // A probe that is cancelled mid-flight is not recorded as a failure: the
    // next caller retries immediately instead of waiting out a backoff.
    PropsServer stuck({{200, kPropsVisionModel}}, /*hold_first=*/true);
    const std::string kbase = "http://127.0.0.1:" + std::to_string(stuck.port());
    auto kp = haicode::make_openai_compat_provider("", kbase, "llamacpp", "llamacpp");
    std::atomic<bool> abort{false};
    std::thread probe([&] { (void)kp->discover_model("m", true, &abort); });
    CHECK(stuck.wait_for_hit(), "probe reached the server");
    abort.store(true);
    probe.join();
    CHECK(kp->peek_model_capabilities("m").vision == -1, "cancelled probe stays unknown");
    stuck.release();
    haicode::ModelDiscoveryResult retry = kp->discover_model("m", true, nullptr);
    CHECK(retry.context == 65536 && retry.capabilities.vision == 1,
          "no backoff after a cancelled probe: the next caller discovers");

    // Capabilities-only discovery must not contend for the slot: while a
    // probe is in flight it serves the cache immediately (an empty result
    // before the first success) instead of spending its join budget.
    PropsServer capsonly({{200, kPropsVisionModel}}, /*hold_first=*/true);
    const std::string cbase = "http://127.0.0.1:" + std::to_string(capsonly.port());
    auto cp = haicode::make_openai_compat_provider("", cbase, "llamacpp", "llamacpp");
    std::thread cowner([&] { (void)cp->get_model_capabilities("m"); });
    CHECK(capsonly.wait_for_hit(), "caps owner's probe reached the server");
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    std::atomic<bool> cnone{false};
    auto caps_started = std::chrono::steady_clock::now();
    haicode::ModelDiscoveryResult fast = cp->discover_model("m", false, &cnone);
    auto caps_took = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now() - caps_started).count();
    CHECK(caps_took < 150, "capabilities-only discovery does not wait on a foreign probe, took "
                               + std::to_string(caps_took) + " ms");
    CHECK(fast.capabilities.vision == -1, "no cached report yet reads as unknown");
    capsonly.release();
    cowner.join();
    // After the probe lands, the same fast path serves the cached report.
    std::atomic<bool> cnone2{false};
    haicode::ModelDiscoveryResult cached = cp->discover_model("m", false, &cnone2);
    CHECK(cached.capabilities.vision == 1 && cached.capabilities.effort_levels_reported,
          "capabilities-only discovery serves the cached report once available");
    std::cout << "[OK] llama.cpp /props: cancelled waiter, timed-out join, "
                 "cancelled probe, caps-only fast path\n";
    return true;
}

static bool test_llamacpp_stream_during_foreign_probe() {
    // The engine's stream path joins an in-flight /props probe for a bounded
    // time when the request names an effort level. While the GUI worker's
    // probe is held, the chat POST must still go out promptly — carrying the
    // legacy model-id mapping, not the server's report — instead of parking
    // the stream thread for the probe's 30 s HTTP timeout. This is the
    // "turn accepted, then idle with no reply" regression.
    const std::string ok = "data: {\"choices\":[{\"finish_reason\":\"stop\",\"index\":0,"
                           "\"delta\":{\"content\":\"hi\"}}]}\n\ndata: [DONE]\n\n";
    PropsServer srv({{200, kPropsVisionModel}, {200, ok}}, /*hold_first=*/true,
                    /*concurrent=*/true);
    CHECK(srv.port() > 0, "ephemeral bind failed");
    const std::string base = "http://127.0.0.1:" + std::to_string(srv.port());
    auto prov = haicode::make_openai_compat_provider("", base, "llamacpp", "llamacpp");

    // The GUI worker's probe: holds the slot and the first response.
    std::thread gui([&] {
        std::atomic<bool> none{false};
        (void)prov->discover_model("m", true, &none);
    });
    CHECK(srv.wait_for_hit(), "the GUI probe reached the server");
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    // The chat request arrives while the slot is held.
    haicode::LLMRequest req;
    req.model_id = "m";
    req.reasoning_effort = "max";
    req.messages = {nlohmann::json{{"role", "user"}, {"content", "hello"}}};
    bool finished = false;
    std::string text;
    haicode::StreamCallbacks cbs;
    cbs.on_text_delta = [&](const std::string&, const std::string& d) { text += d; };
    cbs.on_finish = [&](haicode::FinishReason, haicode::TokenUsage,
                        std::vector<haicode::ToolCall>) { finished = true; };
    auto started = std::chrono::steady_clock::now();
    prov->stream(req, cbs, "chat");
    auto took = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - started).count();

    CHECK(finished && text == "hi", "the chat request completed while a probe was held");
    CHECK(took < 2500, "the chat request was not parked behind the probe, took "
                          + std::to_string(took) + " ms");
    const size_t posts = srv.hits().size();
    CHECK(posts == 2, "exactly the probe and the chat POST, got " + std::to_string(posts));
    CHECK(srv.hits()[1].rfind("POST /chat/completions ", 0) == 0,
          "the chat POST went out, got: " + srv.hits()[1]);
    const std::string raw = srv.request(1);
    const size_t at = raw.find("\r\n\r\n");
    const auto body = nlohmann::json::parse(at == std::string::npos ? "" : raw.substr(at + 4),
                                            nullptr, false);
    // "m" is not an id the heuristics special-case, so the legacy mapper
    // sends the requested level verbatim; the server report would have
    // snapped "max" down to "high" on a {low, high} template.
    CHECK(body.value("reasoning_effort", "") == "max",
          "a timed-out join falls back to the legacy mapper (verbatim level), got '"
              + body.value("reasoning_effort", "") + "'");

    srv.release();
    gui.join();
    CHECK(prov->peek_model_capabilities("m").vision == 1,
          "the GUI probe still landed in the cache");

    // Once the report is cached, the same request carries the server's level.
    prov->stream(req, cbs, "chat2");
    const std::string raw2 = srv.request(2);
    const size_t at2 = raw2.find("\r\n\r\n");
    const auto body2 = nlohmann::json::parse(at2 == std::string::npos ? "" : raw2.substr(at2 + 4),
                                             nullptr, false);
    CHECK(body2.value("reasoning_effort", "") == "high",
          "with the report cached, max is sent as high, got '"
              + body2.value("reasoning_effort", "") + "'");
    CHECK(srv.hits().size() == 3, "no extra /props probe for the cached path");
    std::cout << "[OK] llama.cpp: a stream during a foreign probe falls back "
                 "to the legacy mapper promptly\n";
    return true;
}

static bool test_llamacpp_props_malformed_then_valid() {
    // HTTP 200 with a body that carries no usable property must NOT be
    // cached as a successful discovery: a proxy or a loading server can
    // answer 200 with an error object. It backs off, then recovers.
    PropsServer srv({{200, R"({"error":"model is loading"})"},
                     {200, "null"},
                     {200, "{}"},
                     {200, kPropsVisionModel}});
    CHECK(srv.port() > 0, "ephemeral bind failed");
    const std::string base = "http://127.0.0.1:" + std::to_string(srv.port());
    auto prov = haicode::make_openai_compat_provider("", base, "llamacpp", "llamacpp");

    haicode::ModelDiscoveryResult r = prov->discover_model("m", true, nullptr);
    CHECK(r.context == 0 && r.capabilities.vision == -1
              && !r.capabilities.effort_levels_reported,
          "an error object is not a successful discovery");
    CHECK(prov->peek_model_context("m") == 0, "nothing cached from the error object");
    CHECK(srv.hits().size() == 1, "one probe so far");
    // Inside the backoff window nothing is re-sent.
    (void)prov->discover_model("m", true, nullptr);
    CHECK(srv.hits().size() == 1, "malformed replies obey the backoff window");

    std::this_thread::sleep_for(std::chrono::milliseconds(2600));
    r = prov->discover_model("m", true, nullptr);
    CHECK(srv.hits().size() == 2, "retried past the window");
    CHECK(r.context == 0 && !r.capabilities.effort_levels_reported, "null is not usable");

    std::this_thread::sleep_for(std::chrono::milliseconds(4400));
    r = prov->discover_model("m", true, nullptr);
    CHECK(srv.hits().size() == 3, "third probe past the doubled window");
    CHECK(r.context == 0, "an empty object is not usable");

    std::this_thread::sleep_for(std::chrono::milliseconds(8400));
    r = prov->discover_model("m", true, nullptr);
    CHECK(srv.hits().size() == 4, "fourth probe past the doubled window");
    CHECK(r.context == 65536 && r.capabilities.vision == 1
              && r.capabilities.effort_levels_reported,
          "the valid body is discovered after the backoff");
    (void)prov->discover_model("m", true, nullptr);
    CHECK(srv.hits().size() == 4, "then cached for good");
    std::cout << "[OK] llama.cpp /props: malformed 200 bodies back off, then recover\n";
    return true;
}

static bool test_reviewer_request_uses_discovered_effort() {
    // A reviewer-only llama.cpp provider has no cached discovery when its
    // first review runs. The request must still honour the server's
    // reported levels — the same rule the primary model gets.
    // Script: GET /props, then the chat POST for "max", then the chat POST
    // for "minimal", then the chat POST for a cancelled review.
    const std::string ok = "data: {\"choices\":[{\"finish_reason\":\"stop\",\"index\":0,"
                           "\"delta\":{\"content\":\"{}\"}}]}\n\ndata: [DONE]\n\n";
    PropsServer srv({{200, kPropsVisionModel}, {200, ok}, {200, ok}, {200, ok}});
    CHECK(srv.port() > 0, "ephemeral bind failed");
    const std::string base = "http://127.0.0.1:" + std::to_string(srv.port());
    auto prov = haicode::make_openai_compat_provider("", base, "llamacpp", "llamacpp");

    auto body_of = [&](size_t index) {
        const std::string req = srv.request(index);
        const size_t at = req.find("\r\n\r\n");
        return nlohmann::json::parse(at == std::string::npos ? "" : req.substr(at + 4),
                                     nullptr, false);
    };
    auto run = [&](const std::shared_ptr<haicode::Provider>& p, const std::string& effort,
                   const std::string& token) {
        haicode::ReviewRequest rr;
        rr.criterion = "c";
        rr.question = "q";
        haicode::RoboBuddyConfig cfg;
        cfg.model = "reviewer";
        cfg.effort_mode = haicode::RoboBuddyConfig::EffortMode::User;
        cfg.effort = effort;
        haicode::LLMRequest req = haicode::make_review_llm_request(rr, cfg);
        bool finished = false;
        haicode::StreamCallbacks cbs;
        cbs.on_finish = [&](haicode::FinishReason, haicode::TokenUsage,
                            std::vector<haicode::ToolCall>) { finished = true; };
        p->stream(req, cbs, token);
        return finished;
    };

    CHECK(run(prov, "max", ""), "max review completed");
    CHECK(srv.hits().size() == 2, "one /props probe, then one chat POST, got "
                                       + std::to_string(srv.hits().size()));
    CHECK(srv.hits()[0].rfind("GET /props ", 0) == 0, "capabilities discovered first");
    nlohmann::json b = body_of(1);
    CHECK(b.value("reasoning_effort", "") == "high",
          "reviewer: max is sent as high on a {low, high} template, got '"
              + b.value("reasoning_effort", "") + "'");

    CHECK(run(prov, "minimal", ""), "minimal review completed");
    CHECK(srv.hits().size() == 3, "no second /props probe");
    CHECK(srv.hits()[2].rfind("POST /chat/completions ", 0) == 0,
          "second review went straight to chat, got: " + srv.hits()[2]);
    b = body_of(2);
    CHECK(!b.contains("reasoning_effort") && !b.contains("chat_template_kwargs"),
          "reviewer: minimal is omitted rather than raised to low");

    // Interrupting a review while its discovery probe is still running must
    // not send the chat POST afterwards.
    PropsServer held({{200, kPropsVisionModel}, {200, ok}}, /*hold_first=*/true);
    const std::string hbase = "http://127.0.0.1:" + std::to_string(held.port());
    auto hp = haicode::make_openai_compat_provider("", hbase, "llamacpp", "llamacpp");
    bool interrupted_finished = true;
    std::thread review([&] { interrupted_finished = run(hp, "high", "review"); });
    CHECK(held.wait_for_hit(), "the review's probe reached the server");
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    hp->cancel("review");
    review.join();
    held.release();
    CHECK(!interrupted_finished, "an interrupted review does not finish");
    CHECK(held.hits().size() == 1,
          "an interrupted review sends no chat POST while discovery is held, got "
              + std::to_string(held.hits().size()));
    std::cout << "[OK] reviewer: discovered effort levels apply to reviewer requests\n";
    return true;
}

// Accept one request, record everything the client sent, reply with a
// minimal Codex `response.completed` SSE stream, close.
static bool codex_serve_capture(int listen_fd, std::string& captured) {
    int c = accept_bounded(listen_fd);
    if (c < 0) return false;
    timeval tv{5, 0};
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    captured.clear();
    char buf[4097];
    size_t body_start = std::string::npos, content_length = 0;
    while (true) {
        ssize_t n = recv(c, buf, sizeof(buf) - 1, 0);
        if (n <= 0) break;
        buf[n] = '\0';
        captured += buf;
        if (body_start == std::string::npos) {
            body_start = captured.find("\r\n\r\n");
            if (body_start != std::string::npos) {
                body_start += 4;
                size_t h = captured.find("Content-Length:");
                if (h == std::string::npos) h = captured.find("content-length:");
                if (h != std::string::npos)
                    content_length = std::strtoull(captured.c_str() + h + 15,
                                                   nullptr, 10);
            }
        }
        if (body_start != std::string::npos
                && captured.size() - body_start >= content_length)
            break;
    }
    const std::string ev =
        "event: response.completed\n"
        "data: {\"type\":\"response.completed\",\"response\":{\"usage\":"
        "{\"input_tokens\":10,\"output_tokens\":2,\"input_tokens_details\":"
        "{\"cached_tokens\":0},\"output_tokens_details\":{\"reasoning_tokens\":0}}}}\n\n";
    const std::string resp = "HTTP/1.1 200 OK\r\n"
                             "Content-Type: text/event-stream\r\n"
                             "Connection: close\r\n\r\n" + ev;
    (void)!write(c, resp.data(), resp.size());
    close(c);
    return true;
}

static std::string header_value(const std::string& req, const std::string& name) {
    // Case-insensitive lookup over the request head only.
    std::string head = req.substr(0, req.find("\r\n\r\n"));
    std::string lower = head, needle = "\n" + name + ":";
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    std::transform(needle.begin(), needle.end(), needle.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    size_t p = lower.find(needle);
    if (p == std::string::npos) return "";
    p += needle.size();
    size_t e = lower.find("\r\n", p);
    std::string v = head.substr(p, e == std::string::npos ? std::string::npos : e - p);
    while (!v.empty() && (v.front() == ' ' || v.front() == '\t')) v.erase(v.begin());
    while (!v.empty() && (v.back() == ' ' || v.back() == '\t')) v.pop_back();
    return v;
}

// The ChatGPT backend routes prompt-cache affinity from the session-id
// header, not the body's prompt_cache_key. CodexProvider must send the
// cache key on session-id / thread-id / x-client-request-id (as the Codex
// CLI does) and omit them when there is no key.
static bool test_codex_cache_routing_headers() {
    const std::string tmpl = "/tmp/haicode-test-codex-routing-XXXXXX";
    std::string store;
    int tfd = haicode::util::make_secure_temp(tmpl, store);
    CHECK(tfd >= 0, "auth store temp file created");
    ::close(tfd);
    ::remove(store.c_str());
    haicode::codex_auth_set_store_path_for_testing(store);
    haicode::CodexAuth auth;
    auth.access = "test-access-token";
    auth.account_id = "acc-routing";
    auth.expires_at_ms = haicode::util::now_ms() + 3600 * 1000;
    std::string err;
    CHECK(haicode::codex_auth_save(auth, err), ("auth save failed: " + err).c_str());

    auto run = [&](const std::string& cache_key, std::string& captured) {
        int fd = -1;
        int port = bind_ephemeral(fd);
        CHECK(port > 0, "ephemeral bind failed");
        std::string cap;
        std::thread t([&]() { codex_serve_capture(fd, cap); });
        auto provider = haicode::make_codex_provider(
            "chatgpt", "http://127.0.0.1:" + std::to_string(port));
        haicode::LLMRequest req;
        req.model_id = "gpt-6.3-astra";
        req.system = "SYS";
        req.cache_key = cache_key;
        req.messages = {nlohmann::json{{"role", "user"}, {"content", "hi"}}};
        bool finished = false;
        haicode::StreamCallbacks cbs;
        cbs.on_error = [&](const std::string& e) {
            std::cout << "  (on_error: " << e << ")\n";
        };
        cbs.on_finish = [&](haicode::FinishReason, haicode::TokenUsage,
                            std::vector<haicode::ToolCall>) { finished = true; };
        provider->stream(req, cbs);
        t.join();
        close(fd);
        captured = cap;
        return finished;
    };

    std::string captured;
    CHECK(run("sess_abc", captured), "stream finished against the loopback server");
    CHECK(captured.rfind("POST /codex/responses ", 0) == 0,
          "request hit the codex responses path");
    CHECK(header_value(captured, "session-id") == "sess_abc",
          "session-id carries the cache key");
    CHECK(header_value(captured, "thread-id") == "sess_abc",
          "thread-id carries the cache key");
    CHECK(header_value(captured, "x-client-request-id") == "sess_abc",
          "x-client-request-id carries the cache key");
    CHECK(header_value(captured, "chatgpt-account-id") == "acc-routing",
          "account header still sent");
    CHECK(captured.find("\"prompt_cache_key\":\"sess_abc\"") != std::string::npos,
          "prompt_cache_key stays in the body");
    CHECK(captured.find("\"instructions\"") == std::string::npos
          && captured.find("\"role\":\"developer\"") != std::string::npos,
          "6.2+ system prompt rides as a developer item on the wire");

    CHECK(run("", captured), "no-key stream finished");
    CHECK(header_value(captured, "session-id").empty()
          && header_value(captured, "thread-id").empty()
          && header_value(captured, "x-client-request-id").empty(),
          "no cache key → no routing headers");
    CHECK(captured.find("prompt_cache_key") == std::string::npos,
          "no cache key → no prompt_cache_key");

    // A key that cannot ride a header line must not be injected into the
    // request head; the body field is still sent (JSON-escaped there).
    CHECK(run("ses_1\r\nX-Injected: 1", captured), "unsafe-key stream finished");
    CHECK(header_value(captured, "session-id").empty()
          && header_value(captured, "x-client-request-id").empty(),
          "CR/LF in the cache key → routing headers withheld");
    CHECK(captured.find("X-Injected") == std::string::npos
          || captured.find("X-Injected") > captured.find("\r\n\r\n"),
          "the injected header never reaches the request head");
    CHECK(captured.find("prompt_cache_key") != std::string::npos,
          "prompt_cache_key still rides the body for an unsafe key");
    CHECK(!haicode::codex_cache_key_is_header_safe("a:b")
          && !haicode::codex_cache_key_is_header_safe("a\x7f")
          && haicode::codex_cache_key_is_header_safe("ses_0123abcdef"),
          "header-safety check: colon/DEL rejected, generated ids accepted");

    ::remove(store.c_str());
    haicode::codex_auth_set_store_path_for_testing("");
    std::cout << "[OK] codex: cache-affinity routing headers follow the cache key\n";
    return true;
}

int main() {
    std::cout.setf(std::ios::unitbuf);
    // Servers here write after the client deliberately aborts (body cap,
    // cancel); the peer's RST would otherwise raise SIGPIPE and kill the run.
    std::signal(SIGPIPE, SIG_IGN);
    std::cout << "=== HttpClient post_sse failure reporting ===\n\n";
    bool ok = true;
    ok &= test_transport_failure_reports_minus_one();
    ok &= test_http_500_reports_code_and_no_events();
    ok &= test_clean_sse_stream_delivers_events();
    ok &= test_anthropic_provider_dead_endpoint();
    ok &= test_anthropic_message_delta_carries_input_tokens();
    ok &= test_concurrent_post_sse_streams_isolated();
    ok &= test_callback_false_stops_stream_cleanly();
    ok &= test_cancel_aborts_silent_wait(false);
    ok &= test_cancel_aborts_silent_wait(true);
    ok &= test_cancel_before_request_is_sticky();
    ok &= test_abort_inflight_is_not_sticky();
    ok &= test_external_cancel_aborts_silent_stream();
    ok &= test_sticky_cancel_races_registration();
    ok &= test_get_body_cap();
    ok &= test_multiline_data_joins();
    ok &= test_get_same_host_redirect_followed();
    ok &= test_get_cross_host_redirect_not_followed();
    ok &= test_post_sse_never_follows_redirect();
    ok &= test_retry_after_captured();
    ok &= test_stall_timeout_configurable();
    ok &= test_llamacpp_progress_chunks_ignored();
    ok &= test_llamacpp_props_discovery();
    ok &= test_llamacpp_props_failure_backoff_and_recovery();
    ok &= test_llamacpp_cancelled_waiter_and_probe();
    ok &= test_llamacpp_stream_during_foreign_probe();
    ok &= test_llamacpp_props_malformed_then_valid();
    ok &= test_reviewer_request_uses_discovered_effort();
    ok &= test_codex_cache_routing_headers();
    std::cout << (ok ? "\nAll http client tests passed!\n"
                     : "\nSome tests FAILED.\n");
    return ok ? 0 : 1;
}
