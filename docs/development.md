# Development

Building HaiCode from source, running its tests, and finding your way around
the repository. For using HaiCode, see the [README](../README.md).

## Build dependencies

| Package | What it provides | Used by |
|---------|------------------|---------|
| `haiku_devel` | BeAPI headers (`os/`, incl. `Tracker`), `libbe`, `libroot`, `libtracker` | `lib`, `gui` |
| `nlohmann_json` | `nlohmann/json.hpp` (header-only) | `lib`, `gui` (config, provider payloads, events) |
| `sqlite_devel` | `sqlite3.h` + `libsqlite3` | `lib` (session persistence) |
| `curl_devel` | `curl/curl.h` + `libcurl` | `lib` (LLM HTTP) |
| `openssl3_devel` | `openssl/sha.h` + `libcrypto` | `lib` (ChatGPT OAuth PKCE flow) |
| `cmake` | build configuration | all |
| `make` | build runner | all |

```bash
pkgman install haiku_devel nlohmann_json sqlite_devel curl_devel openssl3_devel cmake make
```

The compiler (GCC 13) ships with the base Haiku install. `haiku_devel` is the
single source of the BeAPI headers and the `be`, `root`, and `tracker`
libraries; there is no separate `tracker_devel`. A missing `sqlite3`, `curl`,
or `libcrypto` library stops configure with the matching `pkgman install` hint.

At runtime HaiCode needs Haiku, SQLite, libcurl, libcrypto 3, `bash`, `diff`,
`find`, and `grep`. `git` and `noto_emoji` are optional (see the README).

## Build

```bash
cmake -B build -S .                # configure (only needed once)
make -C build -j$(nproc)           # build everything, one job per CPU
./build/gui/haicode-gui --version  # prints the version without opening a window
./build/gui/haicode-gui [/path/to/project]
```

The build type defaults to `RelWithDebInfo`. Every target compiles with
`-Wall -Wextra`; keep new code warning-free.

`-j$(nproc)` sizes the job count to the CPUs available. `nproc` ships with the
base-image `coreutils`; without it, `sysinfo -cpu | grep -c 'CPU #'` gives the
same number (`make -C build -j$(sysinfo -cpu | grep -c 'CPU #')`). Never use a
bare `-j`: with no value GNU Make starts an unbounded number of jobs.

Individual targets build with `make -C build <target>`, for example
`make -C build haicode-gui` or `make -C build test_db`.

HaiCode is single-launch (`B_SINGLE_LAUNCH`): starting a second copy activates
the running one and forwards any project directory argument to it. To test a
new build, quit the running instance first.

### Hybrid (x86_gcc2) systems

On a hybrid image (gcc2 primary, newer secondary architecture), build with the
secondary-arch toolchain. HaiCode needs C++20, which gcc2 cannot provide, and
configure stops with `This compiler does not support C++20` if you use the
wrong compiler.

```bash
setarch x86         # 32-bit (libraries in /boot/system/lib/x86)
# or, for x86_64: ensure /boot/system/bin/x86_64 is on PATH
cmake -B build -S .
make -C build -j$(nproc)
```

CMake reads the compiler's target macros and searches the matching
`/lib/<arch>` directory first, so the correct-ABI `libsqlite3.so`,
`libcurl.so`, and so on are linked. On a single-arch system those directories
don't exist and the flat paths are used.

## Tests

```bash
ctest --test-dir build --output-on-failure
```

Every test binary is registered with CTest. The full list, and what each one
covers, is in [`CLAUDE.md`](../CLAUDE.md#test). Library tests live in
`lib/tests/`, GUI tests in `gui/tests/`. A new behavior fix gets a regression
test, using `TEST_REQUIRE` from `lib/tests/test_check.h` rather than `assert`.

**Known Haiku loopback issue:** `test_http_client` and `test_web_tools` can
intermittently report connection failures or empty responses. Similar failures
have been reproduced outside HaiCode with stock `curl` and Python sockets (a
client `connect()` succeeds while the listener never sees the connection). The
cause is unresolved. Re-run once with
`ctest --test-dir build --rerun-failed --output-on-failure`, and investigate a
failure that persists rather than assuming it is the platform.

## Packaging

`make -C build-release hpkg` (from a Release configure) stages the app and its
documentation and builds a local `.hpkg`. The HaikuPorts recipe, release
checksum, and lint steps are in
[`packaging/haiku/README.md`](../packaging/haiku/README.md).

## Repository map

| Where | What |
|---|---|
| `lib/` | `libhaicode`: the engine, providers, tools, permissions, persistence. No GUI dependency. |
| `gui/` | `haicode-gui`: the BeAPI frontend. Engine threads post events to the window through `BMessenger`. |
| `lib/include/haicode/` | Public headers for the library. |
| `docs/` | The user manual (permissions, configuration, sessions) and these developer notes. |
| `packaging/haiku/` | `PackageInfo`, the HaikuPorts recipe template, and packaging notes. |

Further reading:

- [Architecture](architecture.md): the `lib/` and `gui/` layout, key headers,
  and the SQLite schema.
- [`CLAUDE.md`](../CLAUDE.md): the detailed engineering guide: build and test
  commands, every test, per-tool behavior, and implementation constraints.
  Written for AI coding assistants but accurate for people too.
- [`MODEL_NUMBERS.md`](../MODEL_NUMBERS.md): sourced context windows, output
  caps, and prices behind the built-in model tables.
- [`RELEASE_1.0_TASKS.md`](../RELEASE_1.0_TASKS.md): the 1.0 release task list
  and its current status.
