#include <haicode/util.h>
#include <atomic>
#include <chrono>
#include <sstream>
#include <iomanip>
#include <random>
#include <curl/curl.h>
#include <openssl/sha.h>
#include <cstring>
#include <cstdlib>
#include <cctype>
#include <vector>
#include <set>
#include <mutex>
#include <unistd.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <dirent.h>
#include <limits.h>
#include <fs_attr.h>

namespace haicode {
namespace util {

int64_t now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

std::string make_id(const std::string& prefix) {
    // Descending sort: use (MAX_INT64 - now_ms) as base, plus random suffix
    int64_t desc = INT64_MAX - now_ms();
    std::mt19937_64 rng(std::random_device{}());
    uint64_t rnd = rng();

    std::ostringstream ss;
    ss << prefix << "_"
       << std::hex << std::setw(16) << std::setfill('0') << (uint64_t)desc
       << std::hex << std::setw(8)  << std::setfill('0') << (uint32_t)(rnd & 0xFFFFFFFF);
    return ss.str();
}

std::string base64_encode(const std::string& raw) {
    static const char table[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((raw.size() + 2) / 3 * 4);
    size_t i = 0;
    while (i + 2 < raw.size()) {
        uint32_t n = (uint8_t)raw[i] << 16 | (uint8_t)raw[i + 1] << 8
                   | (uint8_t)raw[i + 2];
        out += table[(n >> 18) & 63];
        out += table[(n >> 12) & 63];
        out += table[(n >> 6) & 63];
        out += table[n & 63];
        i += 3;
    }
    size_t rem = raw.size() - i;
    if (rem == 1) {
        uint32_t n = (uint8_t)raw[i] << 16;
        out += table[(n >> 18) & 63];
        out += table[(n >> 12) & 63];
        out += "==";
    } else if (rem == 2) {
        uint32_t n = (uint8_t)raw[i] << 16 | (uint8_t)raw[i + 1] << 8;
        out += table[(n >> 18) & 63];
        out += table[(n >> 12) & 63];
        out += table[(n >> 6) & 63];
        out += '=';
    }
    return out;
}

std::string base64_decode(const std::string& in) {
    // Reverse of base64_encode: standard alphabet, '=' padding terminates the
    // final group, any other character stops decoding (best-effort prefix).
    auto val = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    std::string out;
    out.reserve(in.size() / 4 * 3 + 3);
    uint32_t n = 0;
    int bits = 0;
    for (char c : in) {
        if (c == '=' || c == '\n' || c == '\r') break;
        int v = val(c);
        if (v < 0) break;
        n = (n << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out += (char)((n >> bits) & 0xFF);
        }
    }
    return out;
}

std::string sanitize_utf8(const std::string& s) {
    static const char kReplacement[] = "\xEF\xBF\xBD"; // U+FFFD
    std::string out;
    out.reserve(s.size());
    size_t i = 0, n = s.size();
    while (i < n) {
        uint8_t b = (uint8_t)s[i];
        if (b < 0x80) { // ASCII
            out += (char)b;
            ++i;
            continue;
        }
        // Determine expected sequence length from the leading byte.
        int len = 0;
        uint32_t cp = 0;
        if ((b & 0xE0) == 0xC0)      { len = 2; cp = b & 0x1F; }
        else if ((b & 0xF0) == 0xE0) { len = 3; cp = b & 0x0F; }
        else if ((b & 0xF8) == 0xF0) { len = 4; cp = b & 0x07; }
        // Stray continuation byte or invalid leading byte (C0/C1 overlong,
        // F5-FF): replace this one byte and rescan.
        if (len == 0 || i + len > n) {
            out += kReplacement;
            ++i;
            continue;
        }
        bool ok = true;
        for (int k = 1; k < len; ++k) {
            uint8_t c = (uint8_t)s[i + k];
            if ((c & 0xC0) != 0x80) { ok = false; break; }
            cp = (cp << 6) | (c & 0x3F);
        }
        // Reject overlong encodings, UTF-16 surrogates, and out-of-range.
        if (ok && len == 2 && cp < 0x80) ok = false;
        if (ok && len == 3 && cp < 0x800) ok = false;
        if (ok && len == 4 && (cp < 0x10000 || cp > 0x10FFFF)) ok = false;
        if (ok && cp >= 0xD800 && cp <= 0xDFFF) ok = false; // UTF-16 surrogates
        if (!ok) {
            out += kReplacement;
            ++i; // rescan from the next byte — may start a valid sequence
            continue;
        }
        out.append(s, i, len);
        i += len;
    }
    return out;
}

std::string truncate_utf8(const std::string& s, size_t max_bytes) {
    if (s.size() <= max_bytes) return s;
    // Walk back over continuation bytes to the lead byte of the sequence
    // straddling the cut (at most 3: a 4-byte sequence has 3 continuations).
    size_t end = max_bytes;
    size_t back = 0;
    while (back < 3 && end >= back + 1
            && ((uint8_t)s[end - 1 - back] & 0xC0) == 0x80) {
        ++back;
    }
    if (end >= back + 1) {
        uint8_t lead = (uint8_t)s[end - 1 - back];
        size_t seq_len = (lead & 0xE0) == 0xC0 ? 2
                       : (lead & 0xF0) == 0xE0 ? 3
                       : (lead & 0xF8) == 0xF0 ? 4 : 1;
        // The sequence is complete within the prefix only if every byte of
        // it precedes the cut (seq_len <= back + 1); otherwise trim down to
        // the lead position so no orphaned byte of it is kept.
        if (seq_len > back + 1)
            end -= back + 1;
    }
    return s.substr(0, end);
}

// Copy every BFS attribute (MIME type, Tracker metadata, ...) from the file
// at src_path onto the open temp-file fd. Best-effort: a source that cannot
// be opened or has no attribute directory (non-BFS volume) is fine, and an
// individual attribute that fails to copy is skipped — losing metadata must
// never fail a write that already succeeded on data.
static void copy_file_attributes(const std::string& src_path, int dst_fd) {
    int src_fd = open(src_path.c_str(), O_RDONLY);
    if (src_fd < 0)
        return;
    DIR* dir = fs_fopen_attr_dir(src_fd);
    if (!dir) {
        close(src_fd);
        return;
    }
    // Sanity cap: attributes are metadata (types, keywords, small icons);
    // anything claiming megabytes is corrupt, not worth copying.
    const off_t kMaxAttrSize = 1024 * 1024;
    struct dirent* ent;
    while ((ent = fs_read_attr_dir(dir)) != nullptr) {
        attr_info info{};
        if (fs_stat_attr(src_fd, ent->d_name, &info) != 0)
            continue;
        if (info.size < 0 || info.size > kMaxAttrSize)
            continue;
        std::vector<char> buf(info.size > 0 ? static_cast<size_t>(info.size) : 1);
        ssize_t n = fs_read_attr(src_fd, ent->d_name, info.type, 0,
                                 buf.data(), static_cast<size_t>(info.size));
        if (n < 0)
            continue;
        (void)fs_write_attr(dst_fd, ent->d_name, info.type, 0, buf.data(),
                            static_cast<size_t>(n));
    }
    fs_close_attr_dir(dir);
    close(src_fd);
}

std::string atomic_write_file(const std::string& path, const std::string& content,
                              mode_t mode) {
    // A symlink target must be written through, not replaced: renaming the
    // temp file over the link would destroy it and leave a regular file.
    // Resolve first; a dangling link or loop is an error we refuse to touch
    // (the historical behavior silently destroyed the link).
    std::string write_path = path;
    struct stat lst{};
    if (lstat(path.c_str(), &lst) == 0 && S_ISLNK(lst.st_mode)) {
        std::vector<char> resolved(PATH_MAX);
        if (!realpath(path.c_str(), resolved.data()))
            return "Cannot resolve symlink " + path + ": " + strerror(errno)
                   + " (nothing was written)";
        write_path = resolved.data();
    }

    // Remember the target's permission bits so replacement preserves them
    // (an 0755 script keeps its execute bits). 0 = target doesn't exist yet.
    // An explicit `mode` argument (secrets pass 0600) wins over BOTH the
    // preserved bits and the 0644 new-file default — a secret replacement
    // must tighten, never re-inherit world-readable bits.
    mode_t preserve_mode = 0;
    struct stat st{};
    if (stat(write_path.c_str(), &st) == 0)
        preserve_mode = st.st_mode & 07777;
    mode_t effective = (mode != 0) ? mode
                     : (preserve_mode != 0) ? preserve_mode
                                            : (mode_t)0644;

    // mkstemp demands trailing X's and creates with O_EXCL semantics — a
    // pre-existing file of a similar name can never be clobbered. The temp
    // sits beside the (resolved) target so the rename stays same-directory.
    std::string tmpl = write_path + ".tmp_write_XXXXXX";
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    int fd = mkstemp(buf.data());
    if (fd < 0)
        return "Cannot create temp file for " + write_path + ": " + strerror(errno);
    std::string tmp_path(buf.data());

    if (fchmod(fd, effective) != 0) {
        std::string err = "Cannot set mode on temp file: " + std::string(strerror(errno));
        close(fd);
        unlink(tmp_path.c_str());
        return err;
    }

    // Write loop: ::write may transfer less than requested.
    const char* data = content.data();
    size_t remaining = content.size();
    while (remaining > 0) {
        ssize_t n = ::write(fd, data, remaining);
        if (n < 0) {
            if (errno == EINTR) continue;
            std::string err = "Write error on " + tmp_path + ": " + strerror(errno);
            close(fd);
            unlink(tmp_path.c_str());
            return err;
        }
        data += n;
        remaining -= static_cast<size_t>(n);
    }

    // BFS attributes live outside the data stream; a bare rename would drop
    // them. Copy them onto the temp fd before the single fsync below flushes
    // data + attributes together.
    copy_file_attributes(write_path, fd);

    if (fsync(fd) != 0) {
        std::string err = "Flush error on " + tmp_path + ": " + strerror(errno);
        close(fd);
        unlink(tmp_path.c_str());
        return err;
    }
    if (close(fd) != 0) {
        std::string err = "Close error on " + tmp_path + ": " + strerror(errno);
        unlink(tmp_path.c_str());
        return err;
    }

    if (rename(tmp_path.c_str(), write_path.c_str()) != 0) {
        std::string err = "Cannot rename to target: " + write_path + ": " + strerror(errno);
        unlink(tmp_path.c_str());
        return err;
    }
    return "";
}

std::string ensure_owner_only(const std::string& path) {
    struct stat st{};
    if (stat(path.c_str(), &st) != 0)
        return "";  // missing file — nothing to tighten
    mode_t bits = st.st_mode & 07777;
    if ((bits & 077) == 0)
        return "";  // already owner-only (or stricter)
    if (chmod(path.c_str(), bits & ~077) != 0)
        return "Cannot tighten permissions on " + path + ": " + strerror(errno);
    return "";
}

std::string sha256_hex(const std::string& data) {
    unsigned char digest[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char*>(data.data()), data.size(),
           digest);
    std::ostringstream ss;
    for (unsigned char b : digest)
        ss << std::hex << std::setw(2) << std::setfill('0') << (int)b;
    return ss.str();
}

int make_secure_temp(const std::string& tmpl_prefix, std::string& out_path) {
    std::string tmpl = tmpl_prefix + "XXXXXX";
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    int fd = mkstemp(buf.data());
    if (fd >= 0)
        out_path.assign(buf.data());
    return fd;
}

int sweep_scratch_files(const std::string& dir,
                       const std::vector<std::string>& prefixes,
                       int64_t max_age_ms, std::string& error) {
    error.clear();
    if (prefixes.empty()) return 0;

    DIR* d = opendir(dir.c_str());
    if (!d) {
        error = "Cannot open " + dir + ": " + strerror(errno);
        return 0;
    }

    const int64_t now = now_ms();
    int removed = 0;
    while (struct dirent* ent = readdir(d)) {
        std::string name = ent->d_name;
        if (name == "." || name == "..") continue;
        bool matched = false;
        for (const std::string& p : prefixes) {
            if (!p.empty() && name.compare(0, p.size(), p) == 0) { matched = true; break; }
        }
        if (!matched) continue;

        std::string path = dir;
        if (!path.empty() && path.back() != '/') path += '/';
        path += name;

        struct stat st{};
        if (stat(path.c_str(), &st) != 0) continue;
        // Directories are never swept, whatever they are named.
        if (!S_ISREG(st.st_mode)) continue;
        int64_t mtime_ms = (int64_t)st.st_mtim.tv_sec * 1000
                         + (int64_t)st.st_mtim.tv_nsec / 1000000;
        if (now - mtime_ms < max_age_ms) continue;
        if (unlink(path.c_str()) != 0) continue;
        ++removed;
    }
    closedir(d);
    return removed;
}

} // namespace util

// ---- HttpClient ----

// Caps shared by the HTTP paths: get()/post_json() bodies and the SSE
// unparsed-line buffer. Generous multiples of the 100 KB tool-output cap —
// these bound memory, not usefulness.
static constexpr size_t kBodyCap = 10 * 1024 * 1024;      // 10 MB
static constexpr size_t kSSEStreamCap = 2 * 1024 * 1024;  // 2 MB single stream/line
// Same-host redirect loop bound for get().
static constexpr int kMaxRedirectHops = 5;

// libcurl global init is process-wide and not thread-safe; a HttpClient can
// now be constructed from any thread (web tools, providers, tests), so the
// init rides std::call_once instead of running per-constructor.
static void ensure_curl_init() {
    static std::once_flag once;
    std::call_once(once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

// Per-request SSE state. These fields previously lived on the per-client
// State below: each provider owns exactly one HttpClient and
// ProviderRegistry::get() hands that provider to every session thread, so two
// concurrent sessions on one provider shared a single parse buffer —
// callbacks crossed streams (A's tokens landed in B's transcript), a new
// post_sse cleared a just-issued cancel flag, and buffer.append from two
// libcurl threads was a data race. Parse state now lives on each post_sse()
// stack frame, like the per-request CURL handles from fresh_handle().
// The parse logic itself is unchanged and load-bearing: buffer, event_type
// and event_data MUST persist across write_cb invocations within one request
// — libcurl invokes the callback once per network chunk and a single SSE
// event (event:/data:/blank line) can straddle those chunks for large data
// lines (e.g. propose_plan markdown). Function locals silently dropped
// in-progress events, truncating tool input JSON.
struct RequestState {
    // Set from cancel() (caller's thread), read from write_cb (request
    // thread) — atomic to avoid a torn flag.
    std::atomic<bool> cancelled{false};
    // Caller-owned per-stream flag, polled alongside `cancelled` so a stream
    // interrupted before this request registered still aborts promptly.
    const std::atomic<bool>* external_cancel = nullptr;
    std::string buffer;
    std::string event_type;
    std::string event_data;
    HttpClient::SSECallback callback;
    // Set when write_cb returned 0 because the callback returned false —
    // a deliberate early stop (OpenAI [DONE], Anthropic error event, consumer
    // cancel), which curl reports as CURLE_ABORTED_BY_CALLBACK. post_sse must
    // not classify that as a transport failure.
    bool aborted_by_callback = false;
    // Set when the unparsed buffer blew past the stream cap — an SSE line
    // (or a headerless byte flood) that never terminated. Aborts the
    // transfer with a distinct transport error.
    bool over_cap = false;
    // Retry-After header value (seconds-form only), captured for the caller
    // so the engine's backoff can honor the server's requested delay.
    std::string retry_after;

    // Case-insensitive single-header capture: "Retry-After: N". HTTP-date
    // values are ignored (digits-only check happens at parse time).
    static size_t header_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
        auto* s = static_cast<RequestState*>(userdata);
        std::string line(ptr, size * nmemb);
        if (!line.empty() && line.back() == '\n') line.pop_back();
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t colon = line.find(':');
        if (colon == std::string::npos) return size * nmemb;
        std::string name = line.substr(0, colon);
        for (auto& c : name)
            c = (c >= 'A' && c <= 'Z') ? char(c - 'A' + 'a') : c;
        if (name != "retry-after") return size * nmemb;
        std::string value = line.substr(colon + 1);
        size_t b = value.find_first_not_of(" \t");
        if (b != std::string::npos) value = value.substr(b);
        bool digits = !value.empty();
        for (char c : value)
            if (!std::isdigit(static_cast<unsigned char>(c))) digits = false;
        if (digits) s->retry_after = value;
        return size * nmemb;
    }

    static size_t write_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
        auto* s = static_cast<RequestState*>(userdata);
        if (s->cancelled) return 0;

        s->buffer.append(ptr, size * nmemb);
        // A single SSE event larger than the cap would grow the buffer
        // without bound (the parse loop below only frees memory at complete
        // lines). Abort instead of letting a hostile or broken server eat RAM.
        if (s->buffer.size() > kSSEStreamCap) {
            s->over_cap = true;
            return 0;
        }

        // Parse SSE lines
        size_t pos = 0;

        while (true) {
            size_t nl = s->buffer.find('\n', pos);
            if (nl == std::string::npos) break;

            std::string line = s->buffer.substr(pos, nl - pos);
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            pos = nl + 1;

            if (line.empty()) {
                // End of SSE event
                if (!s->event_data.empty()) {
                    SSEEvent ev;
                    ev.event = s->event_type;
                    ev.data  = s->event_data;
                    if (!s->callback(ev)) {
                        s->cancelled = true;
                        s->aborted_by_callback = true;
                        s->buffer.erase(0, pos);
                        return 0;
                    }
                }
                s->event_type.clear();
                s->event_data.clear();
            } else if (line.rfind("event:", 0) == 0) {
                s->event_type = line.substr(6);
                if (!s->event_type.empty() && s->event_type[0] == ' ')
                    s->event_type = s->event_type.substr(1);
            } else if (line.rfind("data:", 0) == 0) {
                // SSE spec: consecutive data: lines join with \n into one
                // event payload (they are NOT separate events, and the last
                // line must not discard the earlier ones).
                std::string d = line.substr(5);
                if (!d.empty() && d[0] == ' ') d = d.substr(1);
                if (!s->event_data.empty()) s->event_data += "\n";
                s->event_data += d;
            }
        }

        s->buffer.erase(0, pos);
        return size * nmemb;
    }
};

// Per-client bookkeeping only: which requests are currently running, so
// cancel() can reach every in-flight stream on this client. One client can
// legitimately serve concurrent requests (one thread per session; the
// settings-save flow fires list_models on a detached thread while the UI
// thread streams).
struct HttpClient::State {
    std::mutex mu;
    std::set<RequestState*> inflight;
    std::atomic<long> stall_timeout_s{HttpClient::kDefaultStallTimeoutSec};
    // Sticky once cancel() has run: a request that registers AFTER the cancel
    // (the worker created the client, the app quit before get() registered
    // it) must still abort immediately, or quit stalls for the timeout.
    std::atomic<bool> cancelled{false};
};

namespace {

// Registers a RequestState for the request's whole lifetime; a
// throwing/early-returning request must not leave a dangling pointer in the
// set. Takes the mutex/set by reference (not the client or State) so it can
// live at namespace scope — HttpClient::State is private.
struct InflightGuard {
    std::mutex& mu;
    std::set<RequestState*>& set_;
    RequestState* req;
    // `sticky` is the client's sticky-cancel flag. Snapshotting it under the
    // same lock as the insert closes the window where abort_inflight() /
    // cancel() ran between an unlocked load and the insert: the request would
    // join the set after the abort loop and never see the flag.
    InflightGuard(std::mutex& mu_, std::set<RequestState*>& set_, RequestState* req_,
                  const std::atomic<bool>& sticky)
        : mu(mu_), set_(set_), req(req_) {
        std::lock_guard<std::mutex> lock(mu);
        req->cancelled = sticky.load();
        set_.insert(req);
    }
    ~InflightGuard() {
        std::lock_guard<std::mutex> lock(mu);
        set_.erase(req);
    }
};

} // namespace

HttpClient::HttpClient() : state_(std::make_unique<State>()) {
    ensure_curl_init();
}

HttpClient::~HttpClient() = default;

void HttpClient::set_stall_timeout(long seconds) {
    state_->stall_timeout_s = seconds;
}

long HttpClient::stall_timeout() const {
    return state_->stall_timeout_s;
}

void HttpClient::cancel() {
    // Fans the cancel out to every in-flight request on this client. Per-stream
    // granularity lives one layer up: Provider::stream/cancel take a stream
    // token, and implementations only route a token-scoped cancel here when no
    // other stream is in flight on the client — a blanket call would abort a
    // concurrent session's transfer too.
    //
    // The sticky flag is set UNDER THE SAME LOCK as the sweep. Setting it
    // after unlocking left a window where a request acquired the mutex,
    // snapshotted false, and inserted after the sweep had passed — never
    // flagged, and the later sticky store did not reach it. InflightGuard
    // snapshots under this lock, so with both under one lock a request is
    // either in the set (swept) or snapshots true (refused): never neither.
    std::lock_guard<std::mutex> lock(state_->mu);
    for (RequestState* req : state_->inflight)
        req->cancelled = true;
    // Requests registered after this point see this flag instead.
    state_->cancelled = true;
}

void HttpClient::abort_inflight() {
    std::lock_guard<std::mutex> lock(state_->mu);
    for (RequestState* req : state_->inflight)
        req->cancelled = true;
    // Not sticky: nothing here sets state_->cancelled, so the next request
    // on this client proceeds normally.
}

// Easy handles are not thread-safe, and a single provider client can serve
// concurrent requests (e.g. the settings-save flow fires list_models on a
// detached thread while the UI thread fetches the model context). A shared
// handle raced inside Curl_checkheaders and crashed the app — so each request
// gets its own handle, initialized and cleaned up around perform.
static CURL* fresh_handle() {
    return curl_easy_init();
}

// Progress callback: runs frequently during every phase (connect, headers,
// body). Returning non-zero aborts the transfer with
// CURLE_ABORTED_BY_CALLBACK — this is what makes cancel() work during
// connect and silent streams, where no write_cb ever fires.
static int xfer_cb(void* userdata, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    auto* s = static_cast<RequestState*>(userdata);
    if (s->cancelled.load()) return 1;
    return s->external_cancel && s->external_cancel->load() ? 1 : 0;
}

void HttpClient::post_sse(const std::string& url,
                           const std::map<std::string, std::string>& headers,
                           const std::string& body,
                           SSECallback callback,
                           long* response_code,
                           std::string* transport_error,
                           std::string* retry_after,
                           const std::atomic<bool>* external_cancel) {
    if (response_code) *response_code = 0;
    if (transport_error) transport_error->clear();
    if (retry_after) retry_after->clear();

    // Sticky cancel: refuse before any socket is opened.
    if (state_->cancelled.load()) {
        if (response_code) *response_code = -1;
        return;
    }

    // Request-local state: declared before the guard so the guard's dtor
    // (set erase) runs while `req` is still alive.
    RequestState req;
    req.callback = std::move(callback);
    // Set before registration: once InflightGuard inserts, xfer_cb may poll
    // this on the transfer thread.
    req.external_cancel = external_cancel;
    // cancelled snapshot happens under the lock, inside InflightGuard.
    InflightGuard guard(state_->mu, state_->inflight, &req, state_->cancelled);

    CURL* curl = fresh_handle();
    if (!curl) {
        if (response_code) *response_code = -1;
        if (transport_error) *transport_error = "curl handle init failed";
        return;
    }
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)body.size());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, RequestState::write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &req);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, RequestState::header_cb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &req);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, xfer_cb);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &req);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    // The request body carries credentials (x-api-key / Authorization).
    // Following a redirect would re-send them wherever the server points —
    // never follow.
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    // No total timeout: long generations legitimately stream for minutes.
    // Instead: bound the connect phase, and abort a transfer sustained below
    // 1 byte/s for the stall timeout (a live-but-silent server, not a slow
    // one). Local-server providers raise it: their prompt prefill is silent.
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 30L);
    const long stall_s = state_->stall_timeout_s;
    if (stall_s > 0) {
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, stall_s);
    }
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
#if LIBCURL_VERSION_NUM >= 0x075500
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
#else
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS, CURLPROTO_HTTP | CURLPROTO_HTTPS);
#endif

    struct curl_slist* hlist = nullptr;
    for (auto& [k, v] : headers)
        hlist = curl_slist_append(hlist, (k + ": " + v).c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hlist);

    CURLcode res = curl_easy_perform(curl);
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);

    // Size-cap abort is a transport failure with a distinct message; a
    // cancel is deliberately silent (providers check their own flags).
    if (req.over_cap && !req.aborted_by_callback) {
        if (response_code) *response_code = -1;
        if (transport_error)
            *transport_error = "response line/stream exceeded size cap";
    } else {
        if (response_code) *response_code = (res == CURLE_OK || req.aborted_by_callback) ? code : -1;
        if (res != CURLE_OK && !req.aborted_by_callback && transport_error
                && !req.cancelled)
            *transport_error = curl_easy_strerror(res);
        // Non-2xx: the body is a plain error document, not SSE — the callback
        // never fired. Surface a short excerpt so callers can show the cause.
        if (res == CURLE_OK && code >= 400 && transport_error && transport_error->empty()) {
            std::string excerpt = req.buffer.substr(0, 500);
            *transport_error = util::sanitize_utf8(excerpt);
        }
    }

    // Hand the captured header to the caller in both forms: the out-param
    // (direct callers) and a suffix on the HTTP-level error text (the
    // provider→engine error-string path, where the engine parses it back
    // out for max(backoff, retry_after)).
    if (!req.retry_after.empty()) {
        if (retry_after) *retry_after = req.retry_after;
        if (transport_error && !transport_error->empty() && code >= 400)
            *transport_error += " [retry-after: " + req.retry_after + "]";
    }

    curl_slist_free_all(hlist);
    curl_easy_cleanup(curl);
}

// Body sink with a hard cap for get()/post_json(): past kBodyCap the write
// callback aborts the transfer and the truncated prefix is returned to the
// caller with *truncated set — a runaway response must never grow without
// bound, but the useful prefix survives.
struct BodySink {
    std::string data;
    bool truncated = false;
    static size_t write_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
        auto* s = static_cast<BodySink*>(userdata);
        size_t bytes = size * nmemb;
        if (s->data.size() + bytes > kBodyCap) {
            s->data.append(ptr, kBodyCap - s->data.size());
            s->truncated = true;
            return 0;  // abort (CURLE_WRITE_ERROR)
        }
        s->data.append(ptr, bytes);
        return bytes;
    }
};

// Hostname of a URL via the CURLU API (lowercased, port-free — an
// http->https upgrade or port change stays same-host). Empty on parse
// failure, which callers treat as "do not follow".
static std::string url_hostname(const std::string& url) {
    CURLU* u = curl_url();
    if (!u) return {};
    std::string host;
    if (curl_url_set(u, CURLUPART_URL, url.c_str(), 0) == CURLUE_OK) {
        char* h = nullptr;
        if (curl_url_get(u, CURLUPART_HOST, &h, 0) == CURLUE_OK && h) {
            host = h;
            curl_free(h);
        }
    }
    curl_url_cleanup(u);
    return host;
}

// Is this HTTP code a redirect curl would have followed?
static bool is_redirect_code(long code) {
    return code == 301 || code == 302 || code == 303 || code == 307 || code == 308;
}

std::string HttpClient::get(const std::string& url,
                             const std::map<std::string, std::string>& headers,
                             long timeout_seconds,
                             long* response_code,
                             bool* truncated) {
    if (truncated) *truncated = false;
    if (response_code) *response_code = 0;
    std::string result;

    // Sticky cancel: refuse before any socket is opened. (Seeding the
    // RequestState alone is not enough — curl only consults the progress
    // callback after the connect phase has begun.)
    if (state_->cancelled.load()) {
        if (response_code) *response_code = -1;
        return result;
    }

    // Manual same-host-only redirect following (curl's own FOLLOWLOCATION
    // re-sends headers — including any credentials — to whatever host the
    // server names). Each hop is a plain request with following disabled;
    // CURLINFO_REDIRECT_URL then names the next hop, which we take only when
    // its hostname matches the ORIGIN (the first URL the caller gave us —
    // same host all the way, never a chain across hosts).
    const std::string origin_host = url_hostname(url);
    std::string current = url;

    for (int hop = 0;; hop++) {
        BodySink sink;
        // Registered like a stream so cancel() aborts this transfer from
        // any phase (a provider's list_models() runs through get()).
        RequestState req;
        // cancelled snapshot happens under the lock, inside InflightGuard.
        InflightGuard guard(state_->mu, state_->inflight, &req, state_->cancelled);
        CURL* curl = fresh_handle();
        if (!curl) {
            if (response_code) *response_code = -1;
            return result;
        }
        curl_easy_setopt(curl, CURLOPT_URL, current.c_str());
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, BodySink::write_cb);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &sink);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, xfer_cb);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &req);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeout_seconds);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
#if LIBCURL_VERSION_NUM >= 0x075500
        curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
        curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
#else
        curl_easy_setopt(curl, CURLOPT_PROTOCOLS, CURLPROTO_HTTP | CURLPROTO_HTTPS);
        curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS,
                         CURLPROTO_HTTP | CURLPROTO_HTTPS);
#endif

        struct curl_slist* hlist = nullptr;
        for (auto& [k, v] : headers)
            hlist = curl_slist_append(hlist, (k + ": " + v).c_str());
        if (hlist) curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hlist);

        CURLcode res = curl_easy_perform(curl);
        long code = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
        char* redir_raw = nullptr;
        curl_easy_getinfo(curl, CURLINFO_REDIRECT_URL, &redir_raw);
        // REDIRECT_URL points into handle-owned memory (not a duplicate) —
        // copying is fine, curl_free on it would corrupt the heap.
        std::string next = redir_raw ? redir_raw : "";
        curl_slist_free_all(hlist);
        curl_easy_cleanup(curl);

        result = std::move(sink.data);
        if (truncated) *truncated = sink.truncated;
        // Transport failure — except the deliberate over-cap abort, which
        // still reports the real HTTP code with the truncated prefix.
        if (res != CURLE_OK && !sink.truncated) {
            if (response_code) *response_code = -1;
            if (truncated) *truncated = false;
            return result;
        }
        if (response_code) *response_code = code;

        // Follow only same-host 3xx, within the hop budget.
        if (is_redirect_code(code) && !next.empty()
                && hop < kMaxRedirectHops) {
            std::string next_host = url_hostname(next);
            if (!origin_host.empty() && next_host == origin_host) {
                current = next;
                continue;
            }
        }
        return result;
    }
}

std::string HttpClient::post_json(const std::string& url,
                                  const std::map<std::string, std::string>& headers,
                                  const std::string& body,
                                  long timeout_seconds,
                                  long* response_code,
                                  bool* truncated) {
    if (truncated) *truncated = false;
    BodySink sink;
    // Sticky cancel: refuse before any socket is opened.
    if (state_->cancelled.load()) {
        if (response_code) *response_code = -1;
        return sink.data;
    }
    RequestState req;
    // cancelled snapshot happens under the lock, inside InflightGuard.
    InflightGuard guard(state_->mu, state_->inflight, &req, state_->cancelled);

    CURL* curl = fresh_handle();
    if (!curl) {
        if (response_code) *response_code = -1;
        return sink.data;
    }
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)body.size());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, BodySink::write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &sink);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, xfer_cb);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &req);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    // Credential-bearing (API keys, OAuth tokens): never follow redirects.
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeout_seconds);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
#if LIBCURL_VERSION_NUM >= 0x075500
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
#else
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS, CURLPROTO_HTTP | CURLPROTO_HTTPS);
#endif

    struct curl_slist* hlist = nullptr;
    for (auto& [k, v] : headers)
        hlist = curl_slist_append(hlist, (k + ": " + v).c_str());
    if (hlist) curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hlist);

    CURLcode res = curl_easy_perform(curl);
    if (response_code) {
        if (res != CURLE_OK && !sink.truncated) {
            *response_code = -1;
        } else {
            long code = 0;
            curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
            *response_code = code;
        }
    }
    if (truncated) *truncated = sink.truncated;
    if (hlist) curl_slist_free_all(hlist);
    curl_easy_cleanup(curl);
    return sink.data;
}

} // namespace haicode
