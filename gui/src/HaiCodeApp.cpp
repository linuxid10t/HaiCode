#include "HaiCodeApp.h"
#include "MainWindow.h"
#include "GuiEventRelay.h"
#include "Messages.h"
#include "SettingsWindow.h"
#include "ModelDatabaseWindow.h"

#include <haicode/models_dev.h>
#include <haicode/model_info.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <ctime>
#include <iterator>
#include <set>

#include "HaiCodeVersion.h"
#include "SavedFrame.h"
#include "ErrorPresenter.h"
#include "ProviderSetup.h"
#include "SetupWindow.h"
#include <Roster.h>
#include <Application.h>
#include <Alert.h>
#include <FindDirectory.h>
#include <Path.h>
#include <StorageDefs.h>
#include <Directory.h>
#include <Entry.h>

#include <haicode/haicode.h>
#include <haicode/codex_auth.h>
#include <haicode/db.h>
#include <haicode/engine.h>
#include <haicode/events.h>
#include <haicode/provider.h>
#include <haicode/tool.h>
#include <haicode/tool_output.h>
#include <haicode/config.h>
#include <haicode/default_prompt.h>
#include <haicode/model_db.h>
#include <haicode/model_info.h>
#include <haicode/util.h>
#include <haicode/export.h>

#include <nlohmann/json.hpp>

#include <cstdlib>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <memory>
#include <thread>
#include <cstdio>
#include <sys/stat.h>
#include <system_error>

#include <unistd.h>

#include <Catalog.h>

#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "HaiCodeApp"

void
HaiCodeApp::AboutRequested()
{
    std::string text = std::string("HaiCode ") + kHaiCodeVersion + "\n\n"
        + kHaiCodeCopyright + "\nMIT License";
    (new BAlert( B_TRANSLATE("About HaiCode") , text.c_str(), "OK"))->Go(nullptr);
}



// Every config save funnels through here: read the existing document, apply
// the mutation, write back atomically. An unparseable file is refused, not
// overwritten — the old truncating ofstream silently replaced a hand-edited
// file (typo included) with the few keys being saved, losing the rest.
// Failures are surfaced to the user instead of swallowed.
static void
save_config_at(const std::string& path, const char* what,
               const std::function<void(nlohmann::json&)>& mutate)
{
    std::string err;
    if (haicode::update_config_file(path, mutate, err))
        return;  // saved
    // The library's message carries the file path; the user gets the
    // categorized summary instead (what went wrong, what to do).
    (void)what;
    show_error_alert("Config save failed", present_config_error(err));
}

HaiCodeApp::HaiCodeApp(int argc, char* argv[])
    : BApplication("application/x-vnd.haicode")
    , window_holder_(std::make_shared<MainWindow*>(nullptr))
{
    // Determine project directory: command-line arg wins, then saved setting, then CWD
    if (argc > 1) {
        BEntry arg_entry(argv[1]);
        if (arg_entry.Exists() && arg_entry.IsDirectory()) {
            // Store an absolute path: a session keeps this string as its
            // directory, and "." or "../x" would mean something else later.
            std::string dir = argv[1];
            if (dir.empty() || dir[0] != '/') {
                char cwd[B_PATH_NAME_LENGTH] = {};
                if (getcwd(cwd, sizeof(cwd))) {
                    std::string base = cwd;
                    if (dir == ".") dir = base;
                    else dir = (base == "/" ? "" : base) + "/" + dir;
                }
            }
            while (dir.size() > 1 && dir.back() == '/') dir.pop_back();
            project_dir_ = dir;
            project_from_command_line_ = true;
        } else {
            // Reject the argument but keep launching; the alert is deferred
            // to ReadyToRun — the app looper is not ready in the constructor.
            startup_arg_warning_ = std::string("Project directory \"") + argv[1]
                + "\" does not exist or is not a directory.";
        }
    }
    BPath settings_path;
    if (find_directory(B_USER_SETTINGS_DIRECTORY, &settings_path) == B_OK) {
        settings_path.Append("haicode/config.json");
        std::ifstream f(settings_path.Path());
        if (f.is_open()) {
            try {
                auto j = nlohmann::json::parse(f);
                if (project_dir_.empty() && j.contains("last_directory")
                        && j["last_directory"].is_string()) {
                    std::string saved = j["last_directory"].get<std::string>();
                    BEntry entry(saved.c_str());
                    if (entry.Exists() && entry.IsDirectory())
                        project_dir_ = saved;
                }
                if (j.contains("window_frame")) saved_frame_ = SavedFrame(j["window_frame"]);
                if (j.contains("session_grouping") && j["session_grouping"] == "project")
                    session_grouping_ = "project";
                if (j.contains("last_session_id") && j["last_session_id"].is_string())
                    last_session_id_ = j["last_session_id"].get<std::string>();
            } catch (...) {}
        }
    }
    if (project_dir_.empty()) {
        char buf[B_PATH_NAME_LENGTH] = {};
        project_dir_ = getcwd(buf, sizeof(buf)) ? buf : "/boot/home";
    }
}

void
HaiCodeApp::ReadyToRun()
{
    // Report an invalid command-line project directory (checked in the
    // constructor) before any setup; the saved-directory/CWD fallback is
    // already in place.
    if (!startup_arg_warning_.empty()) {
        BAlert* alert = new BAlert( B_TRANSLATE("Project directory") ,
                                   startup_arg_warning_.c_str(), "OK");
        alert->Go();
        startup_arg_warning_.clear();
    }

    // --- 1. Locate settings directory for DB ---
    // Fatal startup alerts show the categorized summary only; the raw
    // cause (path, OS/SQLite message) goes to the terminal log.
    BPath settings_path;
    if (find_directory(B_USER_SETTINGS_DIRECTORY, &settings_path, true) != B_OK) {
        fprintf(stderr, "[haiicode] cannot locate the settings directory\n");
        BAlert* alert = new BAlert( B_TRANSLATE("Error") ,
            present_failure("config", "config.no_settings_dir", "").text().c_str(), "Quit");
        alert->Go();
        Quit();
        return;
    }
    settings_path.Append("haicode");

    std::error_code dir_error;
    std::filesystem::create_directories(settings_path.Path(), dir_error);
    if (dir_error) {
        fprintf(stderr, "[haiicode] cannot create %s: %s\n", settings_path.Path(),
                dir_error.message().c_str());
        BAlert* alert = new BAlert( B_TRANSLATE("Error") ,
            present_failure("config", "config.settings_dir", "").text().c_str(), "Quit");
        alert->Go();
        Quit();
        return;
    }

    // Tighten secret files that earlier releases or other editors may have
    // left group/world-readable: config.json carries provider API keys,
    // openai-auth.json the OAuth tokens. Best-effort — every later save
    // rewrites them 0600 anyway.
    {
        BPath cfg(settings_path);
        cfg.Append("config.json");
        (void)haicode::util::ensure_owner_only(cfg.Path());
        BPath auth(settings_path);
        auth.Append("openai-auth.json");
        (void)haicode::util::ensure_owner_only(auth.Path());
    }

    BPath db_path(settings_path);
    db_path.Append("sessions.db");

    // --- 2. Open database & run migrations ---
    try {
        db_ = std::make_unique<haicode::Database>(db_path.Path());
        db_->migrate();
    } catch (const std::exception& e) {
        fprintf(stderr, "[haiicode] cannot open %s: %s\n", db_path.Path(), e.what());
        BAlert* alert = new BAlert( B_TRANSLATE("Error") ,
            present_failure("database", "db.open_failed", "").text().c_str(), "Quit");
        alert->Go();
        Quit();
        return;
    }

    // --- 3. Load config ---
    global_layer_ = haicode::load_layer(haicode::global_config_path());
    _SyncMergedConfig();  // fills config_ and last_trust_ (gate not yet up)

    // models.dev: install the cached catalog (if any) before any model
    // lookup runs. No network here — a stale cache is refreshed from Pulse.
    _LoadModelsDevCache();

    // --- 4. Create core objects ---
    store_     = std::make_unique<haicode::SessionStore>(*db_);

    // Housekeeping precedes all engine work; retry failures at a later idle pass.
    housekeeping_pending_ = !_RunHousekeeping();
    SetPulseRate(30LL * 1000 * 1000);
    registered_configs_ = config_.providers;
    chatgpt_was_signed_in_ = haicode::codex_auth_signed_in();
    auto initial_providers = make_provider_registry(registered_configs_, nullptr, nullptr,
                                                    chatgpt_was_signed_in_);
    tools_     = std::make_unique<haicode::ToolRegistry>();
    perm_gate_ = std::make_unique<haicode::PermissionGate>();
    bus_       = std::make_unique<haicode::SessionEventBus>();

    // No hardcoded default model: the startup MSG_FETCH_MODELS path marks
    // the first listed model and propagates it; a failed fetch leaves the
    // placeholder for the user to pick manually (Task 26).

    // --- 6. Register built-in tools ---
    haicode::register_builtin_tools(*tools_);

    // --- 8. Apply permission rules from config ---
    // GLOBAL rules only. Project rules are pulled per session by the gate
    // (set_project_rules_lookup, installed by the engine's constructor) from
    // the directory each session works in — installing the merged set here
    // would hand every session the launch project's rules.
    perm_gate_->set_rules(global_layer_.values.permissions);

    // --- 9. Permission approval broker ---
    // The broker owns approval wait state; GUI messages carry request ids,
    // never promise pointers. Delivery posts to MainWindow (thread-safe via
    // BMessenger); a missing window fails delivery and denies.
    perm_broker_ = std::make_unique<haicode::PermissionRequestBroker>(
        perm_gate_.get());
    {
        std::shared_ptr<MainWindow*> holder = window_holder_;
        perm_broker_->set_delivery_callback(
            [holder](const haicode::PermissionRequest& req) {
                MainWindow* win = *holder;
                if (!win) return false;
                win->PostPermissionRequest(req);
                return true;
            });
    }
    // Every resolved/cancelled approval lands in the activity log (bounded,
    // in-memory) and nudges an open Permissions center to refresh. The
    // callbacks run on engine threads; be_app->PostMessage is thread-safe.
    {
        using clock = std::chrono::system_clock;
        perm_broker_->set_notify_callback(
            [this](const haicode::PermissionRequest& req,
                   const haicode::PermissionOutcome& out) {
                PermissionActivityEntry e;
                e.timestamp_ms = std::chrono::duration_cast<
                    std::chrono::milliseconds>(
                        clock::now().time_since_epoch()).count();
                e.session_id = req.session_id;
                e.tool_name  = req.tool_name;
                e.target     = req.resource;
                e.result = out.user_decided
                    ? (out.effect == haicode::PermissionEffect::Allow
                           ? "allowed" : "denied")
                    : "cancelled";
                e.reason = out.reason;
                perm_activity_.add(e);
                be_app->PostMessage(MSG_PERM_REFRESH);
            });
    }

    // --- 10. Create SessionEngine ---
    engine_ = std::make_unique<haicode::SessionEngine>(
        *store_, *initial_providers, *tools_, *perm_gate_, *bus_, config_);
    providers_ = std::move(initial_providers);
    engine_->set_providers(providers_);
    engine_->set_global_layer(global_layer_);
    engine_->set_permission_broker(perm_broker_.get());

    // --- 11. Create MainWindow ---
    main_window_ = new MainWindow(*engine_, *store_, project_dir_, config_.model,
        config_.provider, last_session_id_, global_layer_.values.start_new_session,
        project_from_command_line_, &discovery_);
    *window_holder_ = main_window_;
    // Populate the provider dropdown from config now that MainWindow exists.
    main_window_->RebuildProviderMenu(config_.providers);
    // Restore the persisted sidebar grouping before the first paint.
    if (session_grouping_ != "day") {
        BMessage grouping(MSG_SESSION_GROUP_CHANGED);
        grouping.AddString("grouping", session_grouping_.c_str());
        main_window_->PostMessage(&grouping);
    }

    // --- 12. Create GuiEventRelay and attach to bus ---
    relay_ = std::make_unique<GuiEventRelay>(
        main_window_->Messenger(),
        *bus_,
        main_window_->active_session_id());
    relay_->attach();
    main_window_->SetEventRelay(relay_.get());

    // --- 13. Show the window ---
    // Restore the persisted frame before the first paint. MoveOnScreen pulls a
    // frame that no longer fits (a changed screen or arrangement) back into
    // view; an absent or rejected frame keeps the constructor default.
    if (saved_frame_.IsValid()) {
        main_window_->ResizeTo(saved_frame_.Width(), saved_frame_.Height());
        main_window_->MoveTo(saved_frame_.left, saved_frame_.top);
        main_window_->MoveOnScreen();
    }
    main_window_->Show();

    // --- 13b. Project trust: if the project's config carries gated keys
    // (permission rules, a build command, agent overrides, search API keys)
    // without a matching trust record, ask now. Declining leaves the merged
    // config as loaded — stripped — so the fail-closed state is already set.
    _MaybePromptProjectTrust();

    // --- 13c. First run with nothing usable configured: offer the skippable
    // setup window. Environment credentials, keyless local endpoints, and a
    // signed-in ChatGPT provider all count as configured (needs_setup).
    if (needs_setup(*providers_)) {
        SetupWindow* setup = new SetupWindow(BMessenger(this));
        setup->Show();
    }

    // --- 14. Kick off initial model fetch for the provider that the session
    // (loaded in the constructor via _SwitchToSession) already set. Posting
    // MSG_FETCH_MODELS to MainWindow lets it read its own marked provider item
    // rather than overriding it from config (which may differ from the session).
    main_window_->PostMessage(new BMessage(MSG_FETCH_MODELS));
}

void
HaiCodeApp::ArgvReceived(int32 argc, char** argv)
{
    // First launch: argv arrives while still launching and was already
    // consumed by the constructor. Only a second launch of the
    // B_SINGLE_LAUNCH app reaches here with the window up.
    if (IsLaunching())
        return;
    for (int32 i = 1; i < argc; ++i) {
        if (!argv[i])
            continue;
        BEntry entry(argv[i]);
        if (entry.InitCheck() == B_OK && entry.Exists() && entry.IsDirectory()) {
            entry_ref ref;
            if (entry.GetRef(&ref) == B_OK && main_window_) {
                BMessage fwd(B_REFS_RECEIVED);
                fwd.AddRef("refs", &ref);
                main_window_->PostMessage(&fwd);
            }
            return;
        }
    }
}

void
HaiCodeApp::RefsReceived(BMessage* msg)
{
    // A second launch invoked via Tracker ("Open With", drag-onto-icon).
    // MainWindow's own B_REFS_RECEIVED handler switches the project dir and
    // posts MSG_DIR_CHANGED; on the first launch the window does not exist
    // yet, and the constructor's argv handling covers that path.
    if (main_window_)
        main_window_->PostMessage(msg);
}

bool
HaiCodeApp::QuitRequested()
{
    // Any still-running confirmation already happened in MainWindow's
    // QuitRequested (the window is queried before B_QUIT_REQUESTED reaches
    // the app; vetoing there vetoed the quit).
    if (relay_) bus_->unsubscribe_all();
    discovery_.Stop();

    // Deletion workers reference engine_ and store_; join them before the
    // engine shuts down so no worker outlives what it touches.
    _JoinLifecycleWorkers();

    // Orderly shutdown with a hard bound: the engine's workers are now
    // cancellable (subprocess runner + HTTP abort-on-cancel), so shutdown()
    // normally joins within ~1 s. On the normal path returning true lets
    // Run() unwind — members destruct in safe order and ~Database closes
    // SQLite cleanly. A shutdown wedged past 10 s falls back to _exit(0)
    // (no static destructors) rather than hanging the quit.
    std::atomic<bool> done{false};
    std::thread shut([&] {
        discovery_.Join();
        if (engine_) engine_->shutdown();
        done = true;
    });
    for (int i = 0; i < 100 && !done; i++)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    if (done) {
        shut.join();
        return true;
    }
    _exit(0);
}

static void reply_config_apply(const BMessage& msg, bool accepted)
{
    BMessenger editor;
    if (msg.FindMessenger("editor", &editor) != B_OK) return;
    BMessage reply(MSG_CONFIG_APPLY_RESULT);
    reply.AddBool("accepted", accepted);
    editor.SendMessage(&reply);
}

void
HaiCodeApp::MessageReceived(BMessage* msg)
{
    // The housekeeping worker can hold the engine and store locks across VACUUM.
    if (housekeeping_running_ && (msg->what == MSG_SETTINGS_SAVED
        || msg->what == MSG_PROVIDERS_UPDATED || msg->what == MSG_SETUP_APPLY)) {
        deferred_saves_.push_back(*msg);
        return;
    }
    switch (msg->what) {
        case MSG_PERMISSION_DECISION: {
            // Approval-window reply routed by request id. Unknown/stale ids
            // are refused by the broker (exactly-once), so a closed window's
            // late duplicate can never approve anything.
            const char* request_id = nullptr;
            int32 decision = 0;   // default Deny (Escape/close path)
            msg->FindString("request_id", &request_id);
            msg->FindInt32("decision", &decision);
            if (request_id && perm_broker_) {
                using PD = haicode::PermissionDecision;
                PD d = (decision == 2) ? PD::AllowForSession
                     : (decision == 1) ? PD::AllowOnce
                                       : PD::Deny;
                perm_broker_->resolve(request_id, d);
            }
            break;
        }
        case MSG_NEW_SESSION:
            // Per-session allows are scoped by session id in the gate; there
            // is no global layer left to clear here.
            break;
        case MSG_AUTO_ALLOW_EDITS: {
            int32 value = B_CONTROL_OFF;
            msg->FindInt32("be:value", &value);
            std::string sid = _TargetSession(msg);
            // A session never activated this run (e.g. picked in the
            // Permissions center) has no entry yet: load its persisted flags
            // first, or the other two would default to off and the persist
            // below would overwrite them.
            if (!session_flags_.count(sid)) _SyncSessionFlags(sid);
            session_flags_[sid].auto_edits = (value == B_CONTROL_ON);
            _ApplySessionRules(sid);
            _PersistSessionFlags(sid);
            _NotifyPermissionUiChanged();
            break;
        }
        case MSG_YOLO: {
            int32 value = B_CONTROL_OFF;
            msg->FindInt32("be:value", &value);
            std::string sid = _TargetSession(msg);
            if (!session_flags_.count(sid)) _SyncSessionFlags(sid);
            session_flags_[sid].yolo = (value == B_CONTROL_ON);
            _ApplySessionRules(sid);
            _PersistSessionFlags(sid);
            _NotifyPermissionUiChanged();
            break;
        }
        case MSG_READ_EVERYWHERE: {
            int32 value = B_CONTROL_OFF;
            msg->FindInt32("be:value", &value);
            std::string sid = _TargetSession(msg);
            if (!session_flags_.count(sid)) _SyncSessionFlags(sid);
            session_flags_[sid].read_everywhere = (value == B_CONTROL_ON);
            _ApplySessionRules(sid);
            _PersistSessionFlags(sid);
            _NotifyPermissionUiChanged();
            break;
        }
        case MSG_PERSIST_PM: {
            const char* provider = nullptr;
            const char* model    = nullptr;
            msg->FindString("provider", &provider);
            msg->FindString("model",    &model);
            if (provider) config_.provider = provider;
            if (model)    config_.model    = model;
            // Keep the global layer in sync: a later Settings save writes
            // provider/model from it and must not resurrect a stale pick.
            if (provider) global_layer_.values.provider = provider;
            if (model)    global_layer_.values.model    = model;

            std::string p = config_.provider, m = config_.model;
            save_config_at(haicode::global_config_path(), "the provider selection",
                [p, m](nlohmann::json& j) {
                    if (!p.empty()) j["provider"] = p;
                    if (!m.empty()) j["model"]    = m;
                });
            break;
        }
        case MSG_DIR_PROPOSED: {
            const char* path = nullptr;
            const char* sid = nullptr;
            if (!main_window_ || msg->FindString("path", &path) != B_OK
                    || msg->FindString("session_id", &sid) != B_OK) break;
            if (*sid) {
                auto session = store_->get(sid);
                if (!session || session->directory == path) break;
            }
            bool running = *sid && engine_ && engine_->is_running(sid);
            if (running && !_ConfirmSessionInterrupt({sid}, B_TRANSLATE("Changing the project directory")))
                break;
            BMessage apply(MSG_DIR_APPLY);
            apply.AddString("path", path);
            apply.AddString("session_id", sid);
            apply.AddBool("interrupt_confirmed", running);
            main_window_->PostMessage(&apply);
            break;
        }
        case MSG_SHOW_HELP: {
            app_info info;
            BPath path;
            entry_ref ref;
            if (GetAppInfo(&info) == B_OK && path.SetTo(&info.ref) == B_OK
                    && path.GetParent(&path) == B_OK && path.Append("README.md") == B_OK
                    && get_ref_for_path(path.Path(), &ref) == B_OK) {
                status_t result = be_roster->Launch(&ref);
                if (result == B_OK || result == B_ALREADY_RUNNING) break;
            }
            (new BAlert( B_TRANSLATE("Documentation") , B_TRANSLATE("Could not open README.md beside HaiCode.") , "OK"))->Go(nullptr);
            break;
        }
        case MSG_SAVE_FRAME: {
            BRect frame;
            if (msg->FindRect("frame", &frame) == B_OK)
                save_config_at(haicode::global_config_path(), "the window position",
                    [frame](nlohmann::json& j) {
                        j["window_frame"] = {frame.left, frame.top, frame.right, frame.bottom};
                    });
            break;
        }
        case MSG_SESSION_GROUP: {
            // Sidebar Group menu → persist + apply. A GUI-owned key like
            // last_directory; only "project" is stored (absent = day).
            const char* grouping = nullptr;
            if (msg->FindString("grouping", &grouping) != B_OK || !grouping) break;
            session_grouping_ = std::string(grouping) == "project" ? "project" : "day";
            std::string value = session_grouping_;
            save_config_at(haicode::global_config_path(), "the session grouping",
                [value](nlohmann::json& j) {
                    if (value == "day") j.erase("session_grouping");
                    else j["session_grouping"] = value;
                });
            BMessage apply(MSG_SESSION_GROUP_CHANGED);
            apply.AddString("grouping", session_grouping_.c_str());
            if (main_window_) main_window_->PostMessage(&apply);
            break;
        }
        case MSG_DIR_CHANGED: {
            const char* path = nullptr;
            if (msg->FindString("path", &path) != B_OK || !path) break;

            std::string dir = path;
            save_config_at(haicode::global_config_path(), "the project directory",
                [dir](nlohmann::json& j) { j["last_directory"] = dir; });
            const char* sid = nullptr;
            msg->FindString("session_id", &sid);
            if (!sid || !*sid || last_session_id_ == sid) {
                project_dir_ = dir;
                _RefreshUiConfig();
                _MaybePromptProjectTrust();
            }
            _NotifyPermissionUiChanged();
            break;
        }
        case MSG_ACTIVE_SESSION: {
            // The window already switched the event relay synchronously
            // (MainWindow::SetEventRelay); re-setting it here, from a queue
            // that lags the window, could flip it back to a session the
            // user has since left.
            const char* sid = nullptr;
            msg->FindString("session_id", &sid);
            // Session switch: pull that session's persisted flags into the
            // gate (the old toolbar-checkbox restore path, minus the widgets).
            if (sid && *sid) {
                if (last_session_id_ != sid) {
                    last_session_id_ = sid;
                    save_config_at(haicode::global_config_path(), "the last active session",
                        [id = last_session_id_](nlohmann::json& j) { j["last_session_id"] = id; });
                }
                _SyncSessionFlags(sid);
                // The app's project directory follows the selected session so
                // Settings' build-command field and the Permissions center's
                // project tab target the right tree. ONLY the UI's view is
                // recomputed: the engine resolves every session's config from
                // its own directory, and a project config CAN set models /
                // vision / pricing / max_output — routing a mere selection
                // through _SyncMergedConfig would reprice background sessions
                // in other projects. No trust prompt either: an untrusted
                // layer is already stripped, so the stripped view is safe.
                if (store_) {
                    if (auto si = store_->get(sid); si && !si->directory.empty()
                            && si->directory != project_dir_) {
                        project_dir_ = si->directory;
                        _RefreshUiConfig();
                    }
                }
                _NotifyPermissionUiChanged();
            }
            break;
        }
        case MSG_PERM_SYNC:
            _NotifyPermissionUiChanged();
            break;
        case MSG_FETCH_MODELS: {
            const char* pid = nullptr;
            msg->FindString("provider_id", &pid);
            std::string provider_id = pid ? pid : "anthropic";

            // Reply to whoever sent the request: a caller may attach a
            // "reply" BMessenger (e.g. SettingsWindow's model dropdown) so the
            // results don't get routed to MainWindow. Fall back to MainWindow
            // when no reply target is present or it's invalid.
            BMessenger reply_to(main_window_);
            BMessenger explicit_reply;
            if (msg->FindMessenger("reply", &explicit_reply) == B_OK
                    && explicit_reply.IsValid())
                reply_to = explicit_reply;

            // Capture shared_ptr so the provider stays alive through the thread
            auto provider = providers_->get(provider_id);
            // Callers may request a distinct reply constant (e.g. the Settings
            // vision-fallback dropdown) so the results land in their own
            // handler instead of clobbering the primary model menu.
            int32 reply_what = MSG_MODELS_LOADED;
            int32 requested_what = 0;
            if (msg->FindInt32("reply_what", &requested_what) == B_OK
                    && requested_what != 0)
                reply_what = requested_what;
            bool restore_selection = false;
            msg->FindBool("restore_selection", &restore_selection);
            if (!provider) {
                // No key configured — send empty list so dropdown shows "(none available)"
                BMessage reply(reply_what);
                reply.AddString("provider_id", provider_id.c_str());
                reply.AddBool("restore_selection", restore_selection);
                reply_to.SendMessage(&reply);
                break;
            }

            BMessenger win_msgr(reply_to);
            std::thread([provider, provider_id, win_msgr, reply_what, restore_selection]() {
                std::string err;
                auto models = provider->list_models(err);
                BMessage reply(reply_what);
                reply.AddString("provider_id", provider_id.c_str());
                reply.AddBool("restore_selection", restore_selection);
                reply.AddString("error", err.c_str());
                for (auto& m : models)
                    reply.AddString("model", m.c_str());
                win_msgr.SendMessage(&reply);
            }).detach();
            break;
        }
        case MSG_SHOW_SETTINGS: {
            // The build command field shows what the project file holds, not
            // the trust-stripped merge: an untrusted command must not reopen
            // as an empty field that the next save then erases.
            haicode::AppConfig shown = config_;
            shown.build_command = haicode::project_build_command(project_dir_);
            SettingsWindow* win = new SettingsWindow(shown, BMessenger(this),
                project_dir_, global_layer_.values.start_new_session);
            win->Show();
            break;
        }
        case MSG_SHOW_SETUP:
            (new SetupWindow(BMessenger(this)))->Show();
            break;
        case MSG_SETUP_APPLY: {
            // SetupWindow only describes the provider it configured; the
            // merge with the existing entries and every persistence step
            // happen here, through the same paths Settings uses.
            const char* pid = nullptr;
            const char* type = nullptr;
            const char* key = nullptr;
            const char* url = nullptr;
            const char* model = nullptr;
            if (msg->FindString("provider_id", &pid) != B_OK || !pid || !*pid) {
                reply_config_apply(*msg, false);
                break;
            }
            msg->FindString("type", &type);
            msg->FindString("api_key", &key);
            msg->FindString("base_url", &url);
            msg->FindString("model", &model);

            haicode::ProviderConfig pcfg;
            pcfg.type = type ? type : "";
            pcfg.api_key = pcfg.type == "chatgpt" ? "" : (key ? key : "");
            pcfg.base_url = pcfg.type == "chatgpt" ? "" : (url ? url : "");
            auto proposed = global_layer_.values.providers;
            proposed[pid] = std::move(pcfg);
            const bool signed_in = haicode::codex_auth_signed_in();
            if (!_ConfirmProviderChanges(proposed, signed_in, B_TRANSLATE("Applying the provider setup"))) {
                reply_config_apply(*msg, false);
                break;
            }
            haicode::AppConfig& g = global_layer_.values;
            g.providers = std::move(proposed);
            g.provider = pid;
            if (model && *model) g.model = model;

            auto providers = haicode::providers_to_json(g.providers);
            save_config_at(haicode::global_config_path(), "providers",
                [providers](nlohmann::json& j) { j["providers"] = providers; });
            {
                std::string err;
                if (!haicode::sync_global_scope(g, haicode::global_config_path(), err))
                    show_error_alert("Config save failed", present_config_error(err));
            }
            _RefreshProviders(signed_in);
            reply_config_apply(*msg, true);
            if (main_window_) {
                main_window_->PostMessage(new BMessage(MSG_SETTINGS_SAVED));
                BMessage fetch(MSG_FETCH_MODELS);
                fetch.AddString("provider_id", pid);
                PostMessage(&fetch);
            }
            break;
        }
        case MSG_PROVIDERS_UPDATED: {
            ProviderMap proposed;
            const bool signed_in = haicode::codex_auth_signed_in();
            if (!_ReadProviders(msg, proposed)
                || !_ConfirmProviderChanges(proposed, signed_in, B_TRANSLATE("Updating providers"))) {
                reply_config_apply(*msg, false);
                break;
            }
            global_layer_.values.providers = std::move(proposed);
            auto providers = haicode::providers_to_json(
                global_layer_.values.providers);
            save_config_at(haicode::global_config_path(), "providers",
                [providers](nlohmann::json& j) { j["providers"] = providers; });
            _RefreshProviders(signed_in);
            reply_config_apply(*msg, true);
            break;
        }
        case MSG_DELETE_SESSION_CONFIRMED: {
            const char* sid_c = nullptr;
            if (msg->FindString("session_id", &sid_c) != B_OK || !sid_c) break;
            std::string sid = sid_c;
            // Retiring, joining, and the DB delete happen off the looper so
            // the GUI stays responsive while a running session winds down.
            // The worker only touches engine_/store_ (thread-safe) and posts
            // the completion message; all UI work happens in the handler.
            std::lock_guard<std::mutex> lock(lifecycle_mu_);
            lifecycle_workers_.emplace_back([this, sid]() {
                std::string err;
                bool ok = engine_ ? engine_->delete_session(sid, err) : false;
                BMessage done(MSG_SESSION_DELETED);
                done.AddString("session_id", sid.c_str());
                done.AddBool("ok", ok);
                if (!err.empty())
                    done.AddString("error", err.c_str());
                PostMessage(&done);
            });
            break;
        }
        case MSG_CLEANUP_CONFIRMED: {
            std::vector<std::string> ids;
            const char* sid = nullptr;
            for (int32 i = 0; msg->FindString("session_id", i, &sid) == B_OK; ++i)
                if (sid) ids.emplace_back(sid);
            if (ids.empty()) break;
            std::lock_guard<std::mutex> lock(lifecycle_mu_);
            lifecycle_workers_.emplace_back([this, ids]() {
                _RunCleanup(ids);
            });
            break;
        }
        case MSG_EXPORT_RUN: {
            // The persisted snapshot, serialization, and write run off the
            // looper on a tracked worker (joined before any engine shutdown).
            const char* sid = nullptr;
            const char* path = nullptr;
            int32 format = 0;
            if (msg->FindString("session_id", &sid) != B_OK || !sid
                    || msg->FindString("path", &path) != B_OK || !path)
                break;
            msg->FindInt32("format", &format);
            const std::string sid_s = sid, path_s = path;
            std::lock_guard<std::mutex> lock(lifecycle_mu_);
            lifecycle_workers_.emplace_back([this, sid_s, path_s, format]() {
                BMessage done(MSG_EXPORT_DONE);
                done.AddString("session_id", sid_s.c_str());
                done.AddString("path", path_s.c_str());
                auto si = store_->get(sid_s);
                std::string err;
                if (!si) {
                    err = "deleted";
                } else {
                    haicode::ExportOptions o;
                    o.format = format == 1 ? haicode::ExportFormat::Json
                                           : haicode::ExportFormat::Markdown;
                    try {
                        const std::string content = haicode::export_session(
                            *si, store_->load_messages(sid_s),
                            store_->list_complete_checkpoints(sid_s), o);
                        err = haicode::util::atomic_write_file(path_s, content, 0600);
                    } catch (const std::exception& e) {
                        err = e.what();
                    }
                }
                done.AddBool("ok", err.empty());
                if (!err.empty()) {
                    fprintf(stderr, "[haiicode] export of %s to %s failed: %s\n",
                            sid_s.c_str(), path_s.c_str(), err.c_str());
                    done.AddString("reason", err == "deleted" ? "deleted" : "write_failed");
                }
                PostMessage(&done);
            });
            break;
        }
        case MSG_SESSION_DELETED: {
            // A failed delete leaves the session in place, so its flags stay.
            bool ok = false;
            const char* sid = nullptr;
            if (msg->FindBool("ok", &ok) == B_OK && ok
                    && msg->FindString("session_id", &sid) == B_OK && sid) {
                session_flags_.erase(sid);
                housekeeping_pending_ = true;
            }
            if (main_window_)
                main_window_->PostMessage(msg);
            break;
        }
        case MSG_HOUSEKEEPING_DONE: {
            bool ok = false;
            msg->FindBool("ok", &ok);
            housekeeping_running_ = false;
            if (!ok) housekeeping_pending_ = true;
            std::vector<BMessage> saves;
            saves.swap(deferred_saves_);
            for (auto& save : saves) MessageReceived(&save);
            break;
        }
        case MSG_MODELS_DEV_REFRESHED:
            _OnModelsDevRefreshed(msg);
            break;
        case MSG_SESSIONS_DELETED: {
            const char* sid = nullptr;
            for (int32 i = 0; msg->FindString("deleted_id", i, &sid) == B_OK; ++i) {
                if (sid) {
                    session_flags_.erase(sid);
                    housekeeping_pending_ = true;
                }
            }
            if (main_window_)
                main_window_->PostMessage(msg);
            break;
        }
        case MSG_SHOW_PERMISSIONS:
            _ShowPermissionsCenter();
            break;
        case MSG_PERMISSION_CENTER_CLOSED:
            perm_center_ = nullptr;
            break;
        case MSG_SHOW_MODEL_DB:
            _ShowModelDatabase();
            break;
        case MSG_MODEL_DB_CLOSED:
            model_db_window_ = nullptr;
            break;
        case MSG_MODEL_DB_CHANGED:
            // The Model Database window wrote an entry to the global config
            // file. Reload the global layer and re-merge; _SyncMergedConfig
            // pushes the new overrides into the running engine (no restart,
            // no interruption — the next step resolves with them).
            global_layer_ = haicode::load_layer(haicode::global_config_path());
            _SyncMergedConfig();
            if (main_window_)
                main_window_->PostMessage(MSG_MODEL_DB_CHANGED);
            break;
        case MSG_PERM_REFRESH:
            _RefreshPermissionsCenter();
            break;
        case MSG_PERM_POLICY_SAVED: {
            // A policy file was written from the Permissions center: reload
            // the effective configuration and refresh the gate's configured
            // rules. Session layers (toggles, grants) are untouched.
            global_layer_ = haicode::load_layer(haicode::global_config_path());
            _SyncMergedConfig();
            _RefreshPermissionsCenter();
            break;
        }
        case MSG_SETTINGS_SAVED: {
            ProviderMap proposed;
            const bool signed_in = haicode::codex_auth_signed_in();
            if (!_ReadProviders(msg, proposed)
                || !_ConfirmProviderChanges(proposed, signed_in, B_TRANSLATE("Applying new settings"))) {
                reply_config_apply(*msg, false);
                break;
            }
            global_layer_.values.providers = std::move(proposed);

            // Settings edits the GLOBAL layer; the merged config_ is
            // re-derived from it below. Applying here (not to config_) is
            // what stops project-owned values from leaking into the global
            // file on save.
            haicode::AppConfig& g = global_layer_.values;

            // Apply scalar settings from the settings window.
            const char* model = nullptr;
            const char* provider = nullptr;
            const char* default_mode = nullptr;
            const char* thinking_display = nullptr;
            const char* build_command = nullptr;
            const char* ws_engine = nullptr;
            int32 ws_max = 0;
            if (msg->FindString("model", &model) == B_OK && model)
                g.model = model;
            if (msg->FindString("provider", &provider) == B_OK && provider)
                g.provider = provider;
            if (msg->FindString("default_mode", &default_mode) == B_OK
                && default_mode && (*default_mode == '\0'
                    || *default_mode == 'p' || *default_mode == 'b')) {
                // Accept "plan"/"build"; treat empty as "leave as-is".
                if (*default_mode)
                    g.default_mode = default_mode;
            }
            if (msg->FindString("thinking_display", &thinking_display) == B_OK
                && thinking_display
                && (std::string(thinking_display) == "off"
                    || std::string(thinking_display) == "on"
                    || std::string(thinking_display) == "on_while_thinking")) {
                g.thinking_display = thinking_display;
            }
            // build_command is project-scoped: captured here, written to
            // <project>/.haicode/config.json below — never the global file.
            std::string project_build_command;
            if (msg->FindString("build_command", &build_command) == B_OK)
                project_build_command = build_command ? build_command : "";
            if (msg->FindString("web_search_engine", &ws_engine) == B_OK && ws_engine
                && (std::string(ws_engine) == "ddg_lite"
                    || std::string(ws_engine) == "ddg_html"
                    || std::string(ws_engine) == "exa"
                    || std::string(ws_engine) == "zai")) {
                g.web_search_engine = ws_engine;
            }
            if (msg->FindInt32("web_search_max_results", &ws_max) == B_OK && ws_max > 0)
                g.web_search_max_results = ws_max;
            // Per-result tool output limits (Settings General tab). Global-
            // only key; sync_global_scope writes it when it differs from
            // the defaults. The library clamps on parse, so clamp here too
            // so the in-memory layer matches what the file will re-read.
            int32 tool_lines = 0, tool_bytes = 0;
            if (msg->FindInt32("tool_output_max_lines", &tool_lines) == B_OK
                    && tool_lines > 0)
                g.tool_output_max_lines = std::clamp<int>(tool_lines,
                    haicode::kToolOutputMinLines, haicode::kToolOutputMaxLines);
            if (msg->FindInt32("tool_output_max_bytes", &tool_bytes) == B_OK
                    && tool_bytes > 0)
                g.tool_output_max_bytes = std::clamp<int>(tool_bytes,
                    static_cast<int>(haicode::kToolOutputMinBytes),
                    static_cast<int>(haicode::kToolOutputMaxBytes));
            // Search API key: paired with its engine id. Non-empty key sets/
            // replaces it; empty key means "keep the stored key" (provider-
            // editor semantics). No message pair = nothing to change.
            const char* ws_key = nullptr;
            const char* ws_key_engine = nullptr;
            if (msg->FindString("web_search_key", &ws_key) == B_OK && ws_key
                && msg->FindString("web_search_key_engine", &ws_key_engine) == B_OK
                && ws_key_engine
                && (std::string(ws_key_engine) == "exa"
                    || std::string(ws_key_engine) == "zai")
                && *ws_key) {
                g.web_search_api_keys[ws_key_engine] = ws_key;
            }

            // Context-window override for a model (from the Settings General tab).
            int32 context_window = 0;
            const char* context_model = nullptr;
            if (msg->FindInt32("context_window", &context_window) == B_OK
                && context_window > 0
                && msg->FindString("context_model", &context_model) == B_OK
                && context_model && *context_model) {
                g.model_contexts[context_model] = context_window;
            }

            // Vision override for a model (from the Settings General tab).
            // Tri-state: yes/no sets the override, auto erases it so the
            // built-in table + fail-closed detection applies again.
            const char* vision_override = nullptr;
            const char* vision_model = nullptr;
            if (msg->FindString("vision_override", &vision_override) == B_OK
                && vision_override
                && msg->FindString("vision_model", &vision_model) == B_OK
                && vision_model && *vision_model) {
                std::string v(vision_override);
                if (v == "yes")
                    g.model_vision[vision_model] = true;
                else if (v == "no")
                    g.model_vision[vision_model] = false;
                else
                    g.model_vision.erase(vision_model);
            }

            // Vision fallback pair (from the Settings General tab). Empty
            // provider or model turns the feature off.
            const char* fb_provider = nullptr;
            const char* fb_model = nullptr;
            if (msg->FindString("vision_fallback_provider", &fb_provider) == B_OK
                && msg->FindString("vision_fallback_model", &fb_model) == B_OK) {
                g.vision_fallback_provider = fb_provider ? fb_provider : "";
                g.vision_fallback_model    = fb_model    ? fb_model    : "";
            }

            // Robo-Buddy reviewer pair. The window sends enabled=false unless
            // a provider and a fetched model are both chosen; limits keep
            // their stored or default values (not edited in this tab).
            bool rb_enabled = false;
            const char* rb_provider = nullptr;
            const char* rb_model = nullptr;
            if (msg->FindString("robo_buddy_provider", &rb_provider) == B_OK
                && msg->FindString("robo_buddy_model", &rb_model) == B_OK) {
                msg->FindBool("robo_buddy_enabled", &rb_enabled);
                g.robo_buddy.enabled  = rb_enabled && rb_provider && *rb_provider
                                        && rb_model && *rb_model;
                g.robo_buddy.provider = rb_provider ? rb_provider : "";
                g.robo_buddy.model    = rb_model    ? rb_model    : "";
            }
            // Effort is a standing preference: apply it regardless of whether
            // the feature is on, so turning the reviewer off and on again
            // does not lose the choice. An unknown mode falls back to Default
            // (the same rule as the config parser).
            if (const char* mode = nullptr;
                    msg->FindString("robo_buddy_effort_mode", &mode) == B_OK) {
                using EM = haicode::RoboBuddyConfig::EffortMode;
                g.robo_buddy.effort_mode = std::string(mode) == "user" ? EM::User
                                        : std::string(mode) == "agent" ? EM::Agent
                                                                       : EM::Default;
            }
            if (const char* level = nullptr;
                    msg->FindString("robo_buddy_effort", &level) == B_OK)
                g.robo_buddy.effort = level;

            // Default skills for new sessions (Settings Skills tab).
            // Repeated field: replace the whole list on every save.
            g.default_skills.clear();
            {
                const char* def_skill = nullptr;
                for (int32 i = 0;
                        msg->FindString("default_skill", i, &def_skill) == B_OK;
                        ++i) {
                    if (def_skill && *def_skill)
                        g.default_skills.push_back(def_skill);
                }
            }

            // Persist the global-scope keys (and only those) atomically;
            // permissions/last_directory/... in the file are preserved, and a
            // legacy global build_command is dropped (project-only now).
            {
                const bool previous_start_new = g.start_new_session;
                bool start_new;
                if (msg->FindBool("start_new_session", &start_new) == B_OK)
                    g.start_new_session = start_new;

                std::string err;
                if (!haicode::sync_global_scope(g, haicode::global_config_path(),
                                                err)) {
                    g.start_new_session = previous_start_new;
                    show_error_alert("Config save failed", present_config_error(err));
                }
            }
            // The build hook is project-scoped: it lives in the project's own
            // .haicode/config.json (erase-when-empty), never the global file.
            // It is also trust-gated, so writing it changes the project's
            // trust fingerprint: the library re-records trust when the
            // command the user typed is the only gated change, and otherwise
            // leaves the decision to the prompt below. An unchanged value
            // writes nothing.
            std::string build_err;
            haicode::BuildCommandSave build_save =
                haicode::save_project_build_command(project_dir_,
                    project_build_command, "", build_err);
            if (!build_err.empty())
                show_error_alert("Config save failed",
                                 present_config_error(build_err));

            // Re-derive the merged config the engine/UI read (also refreshes
            // last_trust_ and every session's cached project config).
            _RefreshProviders(signed_in);
            reply_config_apply(*msg, true);
            main_window_->PostMessage(new BMessage(MSG_SETTINGS_SAVED));

            // Re-fetch models for the currently selected provider.
            std::string refresh_id = config_.provider;
            if (refresh_id.empty() && !config_.providers.empty())
                refresh_id = config_.providers.begin()->first;
            if (!refresh_id.empty()) {
                BMessage fetch(MSG_FETCH_MODELS);
                fetch.AddString("provider_id", refresh_id.c_str());
                PostMessage(&fetch);
            }
            // A changed command in a project with other untrusted gated
            // settings: ask now, not at the next launch (without this the
            // command was silently ignored). Last, after the Settings window
            // has its reply, because the alert runs modally on this looper.
            if (build_save.changed)
                _MaybePromptProjectTrust();
            break;
        }
        default:
            BApplication::MessageReceived(msg);
    }
}

void
HaiCodeApp::_RefreshUiConfig()
{
    // The app's own merged view: what the UI shows for the directory the
    // user is currently on (Settings fields, the Permissions center's project
    // tab, the trust prompt). The ENGINE does not read this — each session
    // resolves its project config from its own directory. Deliberately no
    // process-wide pushes (output-cap table, model overrides, gate rules):
    // a session SWITCH must never re-key what running sessions see.
    config_ = haicode::load_with_layers(global_layer_, project_dir_,
                                        &last_trust_);
}

void
HaiCodeApp::_SyncMergedConfig()
{
    _RefreshUiConfig();
    // Model-database entries: output caps are clamped inside the providers
    // (process-wide table); the rest is a live engine snapshot.
    haicode::set_max_output_overrides(config_.model_max_output);
    if (engine_) {
        engine_->set_model_overrides(haicode::model_overrides_from(config_));
        // Push the GLOBAL layer live: every session's per-directory config is
        // re-resolved from it (the cache is cleared), so a Settings save, a
        // trust accept, or a Model Database / policy save reaches running
        // sessions on their next turn or permission check — no engine restart.
        engine_->set_global_layer(global_layer_);
    }
    // Configured rules are the GLOBAL ones only; a session's project rules
    // are appended by the gate's per-session lookup.
    if (perm_gate_)
        perm_gate_->set_rules(global_layer_.values.permissions);
}

void
HaiCodeApp::_MaybePromptProjectTrust()
{
    if (!last_trust_.needed || last_trust_.granted)
        return;
    // Fail-closed prompt: "Don't Trust" is the default button and Escape —
    // the merged config already reflects the stripped layer, so declining
    // is a no-op.
    BString text;
    text << "The configuration in this project:\n\n"
         << project_dir_.c_str()
         << "\n\nwants to enable:\n\n"
         << last_trust_.summary.c_str()
         << "\nUntil the project is trusted, these settings are ignored.";
    BAlert* alert = new BAlert( B_TRANSLATE("Project trust") , text.String(), B_TRANSLATE("Don't Trust") , B_TRANSLATE("Trust") , nullptr,
                               B_WIDTH_AS_USUAL, B_WARNING_ALERT);
    alert->SetShortcut(0, B_ESCAPE);
    if (alert->Go() != 1)
        return;
    std::string err;
    if (!haicode::store_trust_record("", project_dir_,
                                     last_trust_.fingerprint, err)) {
        show_error_alert("Trust failed", present_config_error(err));
        return;
    }
    _RefreshUiConfig();
    if (engine_) engine_->invalidate_project_config(project_dir_);
}

bool
HaiCodeApp::_ConfirmProviderChanges(const ProviderMap& proposed, bool signed_in,
                                    const char* what)
{
    auto changed = changed_provider_ids(registered_configs_, proposed,
                                       chatgpt_was_signed_in_, signed_in);
    if (!engine_ || changed.empty()) return true;

    std::vector<std::string> affected;
    for (const auto& sid : engine_->running_sessions()) {
        auto session = store_->get(sid);
        if (!session) continue;
        auto model = nlohmann::json::parse(session->model_json, nullptr, false);
        if (!model.is_object()) continue;
        auto id = model.find("provider_id");
        if (id == model.end() ? changed.contains("anthropic")
                              : id->is_string() && changed.contains(id->get<std::string>()))
            affected.push_back(sid);
    }
    if (affected.empty()) return true;
    if (!_ConfirmSessionInterrupt(affected, what)) return false;
    for (const auto& sid : affected) engine_->interrupt(sid);
    return true;
}

bool
HaiCodeApp::_ConfirmSessionInterrupt(const std::vector<std::string>& sessions,
                                     const char* what)
{
    const bool single = sessions.size() == 1;
    BString text;
    text.SetToFormat(single ? B_TRANSLATE("%s stops this running session:")
                            : B_TRANSLATE("%s stops these running sessions:"), what);
    text << "\n\n";
    constexpr size_t kMaxShown = 6;
    for (size_t i = 0; i < sessions.size() && i < kMaxShown; ++i) {
        const auto& sid = sessions[i];
        auto si = store_->get(sid);
        const auto& title = (si && !si->title.empty()) ? si->title : sid;
        text << "• " << title.c_str() << "\n";
    }
    if (sessions.size() > kMaxShown) {
        BString more;
        more.SetToFormat(B_TRANSLATE("…and %zu more"), sessions.size() - kMaxShown);
        text << more << "\n";
    }
    text << "\n" << (single ? B_TRANSLATE("Any queued prompts for this session will be discarded.")
                            : B_TRANSLATE("Any queued prompts for these sessions will be discarded."))
         << "\n\n" << (single ? B_TRANSLATE("Interrupt it and apply anyway?")
                              : B_TRANSLATE("Interrupt them and apply anyway?"));
    BAlert* alert = new BAlert(single ? B_TRANSLATE("Running session")
                                     : B_TRANSLATE("Running sessions"), text.String(),
        B_TRANSLATE("Cancel"), B_TRANSLATE("Interrupt and Apply"), nullptr,
        B_WIDTH_AS_USUAL, B_WARNING_ALERT);
    alert->SetDefaultButton(alert->ButtonAt(0));
    alert->SetShortcut(0, B_ESCAPE);
    return alert->Go() == 1;
}

bool
HaiCodeApp::_ReadProviders(const BMessage* msg, ProviderMap& updated)
{
    const char* text = nullptr;
    if (msg->FindString("providers", &text) != B_OK || !text) return false;
    try {
        auto j = nlohmann::json::parse(text);
        if (!j.is_object()) return false;
        for (auto& [id, v] : j.items()) {
            haicode::ProviderConfig p;
            p.id = id;
            p.type = v.value("type", "");
            if (p.type.empty())
                p.type = id == "anthropic" ? "anthropic"
                    : id == "chatgpt" ? "chatgpt" : "openai";
            p.api_key = v.value("api_key", "");
            p.base_url = v.value("base_url", "");
            updated[id] = std::move(p);
        }
        return true;
    } catch (...) {
        return false;
    }
}

bool
HaiCodeApp::_RunHousekeeping()
{
    bool ok = true;
    auto attempt = [&](const char* what, const std::function<void()>& work) {
        try {
            work();
        } catch (const std::exception& e) {
            fprintf(stderr, "haicode: %s: %s\n", what, e.what());
            ok = false;
        } catch (...) {
            fprintf(stderr, "haicode: %s: unknown failure\n", what);
            ok = false;
        }
    };
    attempt("orphan sweep", [&] {
        std::string error;
        db_->prune_orphans(error);
        if (!error.empty()) throw haicode::DbError(error);
    });
    attempt("stale checkpoint sweep", [&] {
        store_->prune_stale_checkpoints(haicode::util::now_ms() - 60LL * 60 * 1000);
    });
    attempt("checkpoint payload sweep", [&] {
        store_->clear_stale_checkpoint_contexts();
    });
    attempt("scratch sweep", [&] {
        BPath tmp;
        if (find_directory(B_SYSTEM_TEMP_DIRECTORY, &tmp) != B_OK)
            throw std::runtime_error("Cannot locate system temporary directory");
        std::string error;
        haicode::util::sweep_scratch_files(tmp.Path(),
            {"haicode_shot_", "haicode_diff_"}, 24LL * 60 * 60 * 1000, error);
        if (!error.empty()) throw std::runtime_error(error);
    });
    // Saved tool output lives as long as its session: drop folders whose
    // session id is no longer in the store (a delete whose folder removal
    // failed, a crash between the two, a restored database). Every stored
    // session counts as live, so an uncapped id list is required.
    attempt("tool-output orphan sweep", [&] {
        std::set<std::string> live;
        for (const auto& id : store_->sessions_matching({}))
            live.insert(id);
        std::string error;
        haicode::sweep_orphan_dirs(haicode::tool_output_dir(), live, error);
        if (!error.empty()) throw std::runtime_error(error);
    });
    attempt("database compaction", [&] {
        std::string error;
        if (!db_->reclaim_space(error, nullptr, nullptr, 1024LL * 1024))
            throw haicode::DbError(error);
    });
    return ok;
}

void
HaiCodeApp::Pulse()
{
    // Two independent gates: an app left open for days still refreshes the
    // catalog even when housekeeping has nothing pending, and vice versa.
    if (housekeeping_pending_ && !housekeeping_running_ && engine_) {
        if (housekeeping_worker_.joinable()) housekeeping_worker_.join();
        housekeeping_pending_ = false;
        housekeeping_running_ = true;
        housekeeping_worker_ = std::thread([this] {
            bool ok = false;
            try {
                bool success = false;
                bool idle = engine_->run_when_idle([&] { success = _RunHousekeeping(); });
                ok = idle && success;
            } catch (const std::exception& e) {
                fprintf(stderr, "haicode: housekeeping: %s\n", e.what());
            } catch (...) {
                fprintf(stderr, "haicode: housekeeping: unknown failure\n");
            }
            BMessage done(MSG_HOUSEKEEPING_DONE);
            done.AddBool("ok", ok);
            PostMessage(&done);
        });
    }
    _StartModelsDevRefresh();
}

void
HaiCodeApp::_LoadModelsDevCache()
{
    haicode::ModelsDevCatalog cat;
    std::string err;
    if (!haicode::load_models_dev_cache(haicode::models_dev_cache_path(), cat, err))
        return;  // first run or unreadable cache: built-ins apply, Pulse refreshes
    haicode::set_models_dev_catalog(std::move(cat));
}

void
HaiCodeApp::_StartModelsDevRefresh()
{
    // Never on the opt-out, after a quit began, while one runs, or during
    // the failure backoff window.
    if (!config_.models_dev_refresh || models_dev_quitting_ || models_dev_running_) return;
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    if (models_dev_backoff_until_.load() > now) return;
    if (!haicode::models_dev_refresh_due(*haicode::models_dev_catalog(), now)) return;

    // A joined previous worker must be reaped before the slot is reused.
    if (models_dev_worker_.joinable()) models_dev_worker_.join();
    models_dev_running_ = true;
    auto http = std::make_shared<haicode::HttpClient>();
    models_dev_http_ = http;
    models_dev_worker_ = std::thread([this, http] {
        bool ok = false;
        std::string error;
        int32_t count = 0;
        // Quit may have been requested between the app spawning us and this
        // line; HttpClient::cancel() only reaches registered requests, so
        // check the flag before registering one at all.
        if (!models_dev_quitting_.load()) {
            long code = 0;
            bool truncated = false;
            // 60 s: get() applies CURLOPT_TIMEOUT to the whole transfer and
            // does not negotiate gzip, so the ~3.6 MB document arrives
            // uncompressed.
            std::string body = http->get("https://models.dev/api.json",
                                          {{"accept", "application/json"}},
                                          60, &code, &truncated);
            if (code != 200) {
                error = code == -1 ? "network unreachable or cancelled"
                                   : "HTTP " + std::to_string(code);
            } else if (truncated) {
                error = "response exceeded the 10 MB body cap";
            } else {
                nlohmann::json j = nlohmann::json::parse(body, nullptr, false);
                haicode::ModelsDevCatalog cat;
                if (j.is_discarded()) {
                    error = "invalid JSON";
                } else if (!haicode::parse_models_dev(j, cat, error)) {
                    // error set by the parser
                } else {
                    cat.fetched_at = static_cast<int64_t>(std::time(nullptr));
                    std::string save_err;
                    if (!haicode::save_models_dev_cache(
                            haicode::models_dev_cache_path(), cat, save_err)) {
                        error = save_err;
                    } else {
                        haicode::set_models_dev_catalog(std::move(cat));
                        count = static_cast<int32_t>(haicode::models_dev_catalog()->models.size());
                        ok = true;
                    }
                }
            }
        } else {
            error = "cancelled";
        }
        BMessage done(MSG_MODELS_DEV_REFRESHED);
        done.AddBool("ok", ok);
        done.AddString("error", error.c_str());
        done.AddInt32("count", count);
        PostMessage(&done);
    });
}

void
HaiCodeApp::_OnModelsDevRefreshed(BMessage* msg)
{
    models_dev_running_ = false;
    bool ok = false;
    msg->FindBool("ok", &ok);
    if (ok) {
        models_dev_failures_ = 0;
        models_dev_backoff_until_ = 0;
        // The installed catalog already changed under the lookups; what the
        // UI needs is a re-resolution: MainWindow's context meter, and the
        // Model Database window's rows (reload only — never Activate()).
        if (main_window_)
            main_window_->PostMessage(MSG_MODEL_DB_CHANGED);
        if (model_db_window_)
            model_db_window_->PostMessage(MSG_MODEL_DB_RELOAD);
        return;
    }
    const char* err = nullptr;
    if (msg->FindString("error", &err) == B_OK && err && *err)
        fprintf(stderr, "haicode: models.dev refresh failed: %s\n", err);
    // Back off 1 → 5 → 30 → 60 min so an offline machine does not hammer
    // the endpoint every pulse; any success clears it.
    static const int64_t kBackoff[] = {60, 5 * 60, 30 * 60, 60 * 60};
    const int64_t secs = kBackoff[std::min(models_dev_failures_,
                                           static_cast<int>(std::size(kBackoff)) - 1)];
    ++models_dev_failures_;
    models_dev_backoff_until_ = static_cast<int64_t>(std::time(nullptr)) + secs;
}

void
HaiCodeApp::_RunCleanup(const std::vector<std::string>& session_ids)
{
    // Runs on a lifecycle worker: engine_ and store_ are live here, and
    // _JoinLifecycleWorkers() guarantees this thread ends before either dies.
    int deleted = 0, failed = 0;
    std::string first_error;
    std::vector<std::string> deleted_ids;

    for (const std::string& sid : session_ids) {
        std::string err;
        bool ok = engine_ ? engine_->delete_session(sid, err) : false;
        if (ok) {
            ++deleted;
            deleted_ids.push_back(sid);
        } else {
            ++failed;
            if (first_error.empty()) first_error = err.empty() ? "unknown error" : err;
        }
    }

    BMessage done(MSG_SESSIONS_DELETED);
    done.AddInt32("deleted", deleted);
    done.AddInt32("failed", failed);
    for (const std::string& sid : deleted_ids)
        done.AddString("deleted_id", sid.c_str());
    if (!first_error.empty())
        done.AddString("error", first_error.c_str());
    PostMessage(&done);
}

void
HaiCodeApp::_JoinLifecycleWorkers()
{
    if (housekeeping_worker_.joinable()) housekeeping_worker_.join();
    // models.dev: flag FIRST so a worker that has not yet registered its
    // request skips it, THEN cancel (sticky on the client: a request that
    // registers after this returns -1 at once), THEN join. Order matters —
    // HttpClient::cancel() only reaches requests already in flight.
    models_dev_quitting_ = true;
    if (models_dev_http_) models_dev_http_->cancel();
    if (models_dev_worker_.joinable()) models_dev_worker_.join();
    models_dev_running_ = false;
    // Swap under the mutex, join outside it: a finishing worker's last act
    // is PostMessage (no app lock needed), so this cannot deadlock.
    std::vector<std::thread> workers;
    {
        std::lock_guard<std::mutex> lock(lifecycle_mu_);
        workers.swap(lifecycle_workers_);
    }
    for (auto& t : workers)
        if (t.joinable()) t.join();
}

void
HaiCodeApp::_RefreshProviders(bool signed_in)
{
    const auto& proposed = global_layer_.values.providers;
    if (registered_configs_.size() != proposed.size()
        || !changed_provider_ids(registered_configs_, proposed,
                                 chatgpt_was_signed_in_, signed_in).empty()) {
        providers_ = make_provider_registry(proposed, providers_.get(),
                                            &registered_configs_, signed_in);
        registered_configs_ = proposed;
        engine_->set_providers(providers_);
    }
    chatgpt_was_signed_in_ = signed_in;
    _SyncMergedConfig();
    if (main_window_ && main_window_->Lock()) {
        main_window_->RebuildProviderMenu(config_.providers);
        main_window_->Unlock();
    }
}

std::string
HaiCodeApp::_TargetSession(const BMessage* msg) const
{
    const char* sid = nullptr;
    if (msg->FindString("session_id", &sid) == B_OK && sid && *sid)
        return sid;
    if (main_window_)
        return main_window_->active_session_id();
    return "";
}

void
HaiCodeApp::_ShowPermissionsCenter()
{
    if (perm_center_) {
        // Activate() must run on the center's own loop.
        perm_center_->PostMessage(MSG_PERM_ACTIVATE);
        return;
    }
    std::string initial_session;
    if (main_window_) {
        main_window_->Lock();
        initial_session = main_window_->active_session_id();
        main_window_->Unlock();
    }
    perm_center_ = new PermissionsCenterWindow(
        *perm_gate_, *perm_broker_, *tools_, *store_, perm_activity_,
        [this]() -> haicode::SessionEngine* { return engine_.get(); },
        initial_session,
        haicode::global_config_path(),
        haicode::project_config_path(project_dir_),
        project_dir_,
        BMessenger(this));
    perm_center_->Show();
}

void
HaiCodeApp::_ShowModelDatabase()
{
    if (model_db_window_) {
        // Activate() must run on the window's own loop.
        model_db_window_->PostMessage(MSG_MODEL_DB_ACTIVATE);
        return;
    }
    model_db_window_ = new ModelDatabaseWindow(haicode::global_config_path(),
                                               BMessenger(this));
    model_db_window_->Show();
}

void
HaiCodeApp::_RefreshPermissionsCenter()
{
    // PostMessage is thread-safe and runs Refresh() on the center's loop;
    // Lock() from here could deadlock against the center posting back.
    if (perm_center_) perm_center_->PostMessage(MSG_PERM_REFRESH);
}

void
HaiCodeApp::_SyncSessionFlags(const std::string& session_id)
{
    if (session_id.empty() || !store_) return;
    auto si = store_->get(session_id);
    if (!si) return;
    bool auto_edits = false, yolo = false, read_everywhere = false;
    try {
        auto mj = nlohmann::json::parse(si->model_json, nullptr, false);
        if (!mj.is_discarded() && mj.is_object()) {
            auto_edits = mj.value("auto_edits", false);
            yolo = mj.value("yolo", false);
            read_everywhere = mj.value("allow_read_everywhere", false);
        }
    } catch (...) {}
    session_flags_[session_id] = {auto_edits, yolo, read_everywhere};
    _ApplySessionRules(session_id);
}

void
HaiCodeApp::_PersistSessionFlags(const std::string& session_id)
{
    if (session_id.empty() || !store_) return;
    auto it = session_flags_.find(session_id);
    if (it == session_flags_.end()) return;
    store_->update_permission_flags(session_id, it->second.auto_edits,
                                    it->second.yolo,
                                    it->second.read_everywhere);
}

void
HaiCodeApp::_NotifyPermissionUiChanged()
{
    // Status summary for the active session + per-session pending counts.
    // Mode-scoped: write presets surface only in Build (Plan is
    // non-destructive, Chat has no local access); Plan reports its read
    // scope instead. The hard boundary is the engine's tool allowlist —
    // this only keeps the summary honest about it.
    std::string status = "Standard";
    std::string active;
    if (main_window_) {
        main_window_->Lock();
        active = main_window_->active_session_id();
        main_window_->Unlock();
    }
    haicode::SessionMode mode = haicode::SessionMode::Build;
    if (engine_ && !active.empty()) mode = engine_->get_mode(active);
    // Convergence point: every flag/mode/session change funnels through
    // here, so re-derive the active session's armed rules from flags + the
    // CURRENT mode. _ApplySessionRules is mode-gated and idempotent — this
    // is what disarms dormant write rules when a session leaves Build and
    // re-arms them when it returns.
    if (!active.empty()) _ApplySessionRules(active);
    bool read_on = false;
    // Write presets exist only in Build; "" outside Build converges the
    // dropdown's mark to Standard regardless of the flag entry.
    std::string preset = (mode == haicode::SessionMode::Build) ? "standard" : "";
    if (!active.empty()) {
        auto it = session_flags_.find(active);
        if (it != session_flags_.end()) {
            read_on = it->second.read_everywhere;
            if (mode == haicode::SessionMode::Build) {
                if (it->second.yolo) {
                    status = "YOLO";
                    preset = "unrestricted";
                } else if (it->second.auto_edits) {
                    status = "Auto-write";
                    preset = "auto-write";
                }
            }
        }
    }
    if (mode == haicode::SessionMode::Plan)
        status = read_on ? "All reads" : "Standard";
    else if (mode == haicode::SessionMode::Chat)
        status = "No local access";

    size_t pending = perm_broker_ ? perm_broker_->pending_count() : 0;
    if (pending > 0)
        status = std::to_string(pending) + " waiting";

    BMessage m(MSG_PERM_STATUS);
    m.AddString("status", status.c_str());
    m.AddBool("read_everywhere", read_on);
    m.AddString("preset", preset.c_str());
    m.AddString("mode", mode == haicode::SessionMode::Plan ? "plan"
              : mode == haicode::SessionMode::Chat ? "chat" : "build");
    if (perm_broker_) {
        for (const auto& req : perm_broker_->pending_requests())
            m.AddString("pend_session", req.session_id.c_str());
    }
    if (main_window_) main_window_->PostMessage(&m);
    _RefreshPermissionsCenter();
}

void
HaiCodeApp::_ApplySessionRules(const std::string& session_id)
{
    // Permissions are mode-scoped, mirroring the engine's tool allowlist
    // (ToolRegistry::evaluate checks tool_allowed_in_mode before any gate
    // rule, so this is consistency, not the security boundary): write/bypass
    // rules arm only in Build — Plan is non-destructive and Chat has no
    // local access — and the reads-everywhere rule arms in Build and Plan
    // (outside-project reads gate and prompt in both; Chat has no read
    // tool).
    haicode::SessionMode mode = haicode::SessionMode::Build;
    if (engine_) mode = engine_->get_mode(session_id);
    bool build = (mode == haicode::SessionMode::Build);
    bool plan  = (mode == haicode::SessionMode::Plan);

    std::vector<haicode::PermissionRule> rules;
    auto it = session_flags_.find(session_id);
    if (it != session_flags_.end()) {
        if (build && it->second.auto_edits)
            rules.push_back({"write", "*", haicode::PermissionEffect::Allow});
        if (build && it->second.yolo)
            rules.push_back({"*", "*", haicode::PermissionEffect::Allow});
        if ((build || plan) && it->second.read_everywhere)
            rules.push_back({"read", "*", haicode::PermissionEffect::Allow});
    }
    perm_gate_->set_session_rules(session_id, rules);
}
