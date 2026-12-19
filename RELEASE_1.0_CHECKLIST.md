# HaiCode 1.0 — Haiku verification checklist

Everything left before 1.0 that has to be done on Haiku, in order. Work
through it on the tree you intend to release. As of 2026-12-18 that is branch
`claude/exciting-ride-hixgk9` (10 commits ahead of `main` at `c528fe5`), or
`main` once that branch is merged. Record the outcome of each section in
`RELEASE_1.0_TASKS.md` (where to record it is noted at the end of each
section).

Tick each box as you go. If something fails, note what you saw and stop at
that section; later sections assume the earlier ones passed.

**Before you start**

- [ ] Note the commit you're testing: `git log -1 --oneline`.
- [ ] Note the Haiku revision: `uname -a`.
- [ ] Quit any running HaiCode. The test suite and the build don't need it,
      and the app checks below each say when to start it.

## 1. Full test run (release-doc item 11)

The last recorded full runs were 54/54 at `e98be5f`, then 53/54. The suite is
now 59 tests and hasn't been run on Haiku since five were added. Run it in
both build types.

**Development build (RelWithDebInfo)**

```bash
cmake -B build -S .
```

```bash
make -C build -j$(nproc)
```

```bash
ctest --test-dir build --output-on-failure --timeout 300
```

- [ ] The build finishes with no warnings from HaiCode's own files
      (`-Wall -Wextra` is on).
- [ ] CTest reports **59 tests**. If the count differs, note it.
- [ ] All pass. Note the time CTest reports.

**Release build**

```bash
cmake -B build-release -S . -DCMAKE_BUILD_TYPE=Release
```

```bash
make -C build-release -j$(nproc)
```

```bash
ctest --test-dir build-release --output-on-failure --timeout 300
```

- [ ] All 59 pass. Note the time.

**If `test_http_client` or `test_web_tools` fails** with a "connection
failed" or empty-body CHECK, it's probably the known loopback problem on this
machine (it reproduces with plain `curl`, outside HaiCode). Re-run just that
test, up to three times:

```bash
ctest --test-dir build --output-on-failure --timeout 300 -R test_http_client
```

- [ ] It passes on a re-run. Record each failure and re-run anyway; a failure
      of any **other** test is a real failure.

**Tests changed since the last run.** These are the ones to watch:

- [ ] `test_config_trust`: the seven new `build save:` cases (section 2's
      fix). They have passed on Linux against stand-ins for the Haiku
      headers, never on Haiku.
- [ ] `gui_catkeys_sync` passes. It fails if a translatable string changed
      without the catalog keys being regenerated.

*Record:* under "Status at a glance" in `RELEASE_1.0_TASKS.md`: commit, both
results with times, and any loopback failures and re-runs. Strike through
remaining-work item 11.

## 2. Build command saved in Preferences (release-doc item 12)

The fix (`e8e9d21`) keeps a build command you type in Preferences working
instead of silently ignoring it. Its app-side code has never been compiled
or run. Use the build from section 1:

```bash
./build/gui/haicode-gui /tmp/hc-clean
```

Prepare two scratch projects first (HaiCode must not be running):

```bash
mkdir -p /tmp/hc-clean /tmp/hc-hostile/.haicode
```

```bash
printf '%s\n' '{"permissions":[{"action":"*","resource":"*","effect":"allow"}]}' > /tmp/hc-hostile/.haicode/config.json
```

**A. Clean project: no question, command runs**

- [ ] Start HaiCode on `/tmp/hc-clean` (command above). No trust question
      appears, the toolbar's folder button reads `hc-clean`, and a new,
      empty session is selected (release-doc item 13: before that fix,
      HaiCode reopened your last session in its own folder instead).
- [ ] **Settings → Preferences → Tools**, set **Build command** to
      `echo built`, click **Save**. No trust question appears.
- [ ] In a Build-mode session, ask HaiCode to create a file in the project
      (for example "create notes.txt containing hello"). After the write, the
      conversation shows `build ✓`.
- [ ] Reopen **Settings → Preferences → Tools**: the field still shows
      `echo built`.
- [ ] Change something unrelated in Preferences (for example **Thinking
      display**) and save. Reopen: the build command is still there.
- [ ] Quit, start again on `/tmp/hc-clean`: no trust question, the session
      from the previous step reopens, and the next file change still shows
      `build ✓`.

**B. Project with an untrusted rule: asks right away**

- [ ] Quit, then start HaiCode on `/tmp/hc-hostile`. A **Project trust**
      question appears listing the allow-all rule. Click **Don't Trust**.
- [ ] In Preferences, set **Build command** to `echo built` and save. The
      **Project trust** question appears **straight away** (not only at the
      next launch), now listing both the rule and the build command.
- [ ] Click **Don't Trust**. Reopen Preferences: the field shows
      `echo built` (not empty). A file change shows **no** build line, because
      the project isn't trusted.
- [ ] Change the build command to `echo again` and save: the question appears
      again. Click **Trust**. The next file change shows `build ✓`.

**C. Cleanup**

```bash
rm -rf /tmp/hc-clean /tmp/hc-hostile
```

The trust record for `/tmp/hc-hostile` stays in your settings file under
`trusted_projects`. It's harmless; remove that entry by hand (with HaiCode
quit) if you like.

*Record:* in `RELEASE_1.0_TASKS.md` item 12, replace "not yet on Haiku; the
GUI part is untested" with the result.

## 3. Manual GUI checks (Task 29)

These were compiled and unit-tested but never tried by hand.

### 3a. Setup window

Open it from **Settings → Preferences → Providers → Run setup…**.

- [ ] The window opens titled **Set up a provider**, headed **Welcome to
      HaiCode**, with a **Provider** box and a **Model** box, aligned.
- [ ] Choosing each type in the **Provider:** menu fills in its usual address
      (for example Ollama `http://localhost:11434/v1`, LM Studio
      `http://localhost:1234/v1`). **Sign in with ChatGPT…** shows only for
      **ChatGPT (Experimental)**.
- [ ] **Advanced settings** shows and hides the extra fields.
- [ ] Before testing, the model menu shows **Test connection to load
      models** and can't be opened.
- [ ] With a working provider, **Test connection** shows **Testing the
      connection…** and then **Connected — N models found.**; the models are
      listed in the menu.
- [ ] Editing a field while a test is running cancels it cleanly (no stale
      result appears afterwards).
- [ ] With a wrong address or key, the test shows a readable error, with no
      raw server response and no key in it.
- [ ] **Enter model ID manually** accepts a typed model ID.
- [ ] **Finish** saves: the provider appears in the toolbar's **Provider**
      menu and the chosen model is selected.
- [ ] Run setup again while a session that uses that provider is busy, change
      the provider, and click **Finish**: HaiCode asks before interrupting
      that session, and only that one.

**First launch with no provider.** This needs your settings moved aside.
Quit HaiCode, then:

```bash
mv ~/config/settings/haicode ~/config/settings/haicode.keep
```

```bash
env -u ANTHROPIC_API_KEY -u OPENAI_API_KEY ./build/gui/haicode-gui
```

- [ ] The setup window opens by itself.
- [ ] **Skip for now** closes it and HaiCode stays open, saying clearly that
      no provider is set up (rather than failing silently).
- [ ] Quit, start again the same way, and complete setup with **Finish**:
      sending a message works.

Then quit and put your settings back:

```bash
rm -rf ~/config/settings/haicode && mv ~/config/settings/haicode.keep ~/config/settings/haicode
```

- [ ] HaiCode starts with your normal providers and sessions.

### 3b. Edit and Help menus

- [ ] Click into the conversation, then **Edit → Select All** (or Cmd+A):
      the whole conversation is selected. **Edit → Copy** copies it.
- [ ] Click into the prompt box with some text typed: Select All selects just
      that text.
- [ ] Click into the sidebar's **Search** box with some text: Select All
      selects just that text.
- [ ] With nothing focused (empty prompt, empty search box), Select All
      selects the conversation.
- [ ] **Help → Documentation** opens the README.
- [ ] **Help → About HaiCode** opens the About window showing version 1.0.0.

### 3c. Window position

- [ ] Move and resize the main window, quit, start again: it comes back in
      the same place and size.
- [ ] Quit. In `~/config/settings/haicode/config.json`, set
      `"window_frame": [5000, 5000, 5900, 5700]` (a position off every
      screen). Start HaiCode: the window appears fully on screen.
- [ ] Quit, set `"window_frame": [0, 0, 10, 10]` (too small), start: the
      window opens at a normal size.

### 3d. Cancelling a quit

- [ ] Start a long reply in one session (for example ask for a long
      explanation), then choose **File → Quit** while it runs. HaiCode warns
      that sessions are running.
- [ ] Press Escape (or click **Cancel**): HaiCode stays open and the reply
      keeps streaming to the end.
- [ ] Quit again and click **Interrupt and quit**: HaiCode quits within a few
      seconds.

*Record:* in Task 29, remove "still need manual GUI checks" (the Edit/Help,
About, window-position and quit items) and "The manual GUI checks are still
outstanding for the reworked window", noting the date and anything that
failed.

## 4. Tag, checksum, and publish (Task 28)

Do this only when sections 1–3 pass and the release branch is merged.

- [ ] Merge the release work into `main` and make sure `main` is what you
      tested (or re-run section 1 on it).
- [ ] Tag and push:

  ```bash
  git tag -a v1.0.0 -m "HaiCode 1.0.0"
  ```

  ```bash
  git push origin v1.0.0
  ```

- [ ] Download the tag's archive exactly as HaikuPorts will:

  ```bash
  curl -L -o ~/v1.0.0.tar.gz https://github.com/linuxid10t/HaiCode/archive/refs/tags/v1.0.0.tar.gz
  ```

- [ ] Configure the release build with that archive, rebuild the package, and
      note the recipe it generates:

  ```bash
  cmake -B build-release -S . -DCMAKE_BUILD_TYPE=Release -DHAICODE_SOURCE_ARCHIVE=$HOME/v1.0.0.tar.gz
  ```

  ```bash
  cmake --build build-release --target hpkg -j$(nproc)
  ```

  ```bash
  grep CHECKSUM_SHA256 build-release/haicode-1.0.0.recipe
  ```

- [ ] The checksum line holds a real SHA-256, not a placeholder.
- [ ] Lint it as in `packaging/haiku/README.md`: copy
      `build-release/haicode-1.0.0.recipe` to
      `haikuports/dev-util/haicode/` and run `haikuporter --lint haicode`
      from the ports-tree root. It exits cleanly with no warnings.
- [ ] Install the freshly built package and start it once:

  ```bash
  pkgman install build-release/haicode-1.0.0-1-x86_64.hpkg
  ```

  HaiCode appears in Deskbar's Applications, starts, and **Help → About
  HaiCode** shows 1.0.0.
- [ ] Create the GitHub release for `v1.0.0` and attach
      `build-release/haicode-1.0.0-1-x86_64.hpkg` (this is the file the README
      tells people to download).
- [ ] Open a pull request to HaikuPorts adding `dev-util/haicode/` with the
      generated recipe.

*Record:* in Task 28, the tag commit, the SHA-256, the lint result, and the
release URL; mark Task 28 **Done**. When HaikuPorts accepts the recipe,
update the README's install section to say HaiCode is on HaikuDepot.
