#pragma once

#include <Window.h>
#include <ListView.h>
#include <MenuBar.h>
#include <MenuItem.h>
#include <ScrollView.h>
#include <Button.h>
#include <MenuField.h>
#include <PopUpMenu.h>
#include <TextView.h>
#include <StringView.h>
#include <GroupView.h>
#include <Messenger.h>
#include <FilePanel.h>
#include <CheckBox.h>
#include <TabView.h>
#include <TextControl.h>

#include "ModelDiscovery.h"

#include "ChatView.h"
#include "Glyphs.h"
#include "SnapshotMenu.h"

#include <haicode/engine.h>
#include <haicode/db.h>
#include <haicode/types.h>
#include <haicode/permission_requests.h>

#include <string>
#include <array>
#include <vector>
#include <map>
#include <set>
#include <memory>
#include <optional>

// Forward declaration
class InputTextView;
class GuiEventRelay;

class MainWindow : public BWindow {
public:
    MainWindow(haicode::SessionEngine& engine,
               haicode::SessionStore& store,
               const std::string& project_dir,
               const std::string& default_model,
               const std::string& default_provider,
               const std::string& last_session_id = {},
               bool start_new_session = false,
               bool project_from_command_line = false,
               ModelDiscovery* discovery = nullptr);

    void MessageReceived(BMessage* msg) override;
    bool QuitRequested() override;

    // Invoked for every B_MOUSE_DOWN on a BTextView in this window. Edit →
    // Copy / Select All act on that view rather than only on CurrentFocus():
    // the transcript never takes keyboard focus before it has a selection
    // (so the prompt stays typing-ready), which made it unreachable.
    // Select All in a view with no text (a fresh prompt) targets the
    // transcript instead: selecting nothing is never what "select all" is for.
    void TrackTextClick(BTextView* view);

    // Called by HaiCodeApp after construction, so GuiEventRelay knows it
    BMessenger Messenger() const { return BMessenger(this); }

    // The active session id (used by GuiEventRelay)
    std::string active_session_id() const { return active_session_id_; }

    // Called by HaiCodeApp's broker delivery callback (from any thread via
    // PostMessage). Packs the structured request into MSG_PERMISSION_REQ and
    // posts to self; the approval window replies by request id via be_app.
    void PostPermissionRequest(const haicode::PermissionRequest& req);

    // Called by HaiCodeApp once, before Show(). The window switches the
    // relay's active session itself, synchronously, right before loading a
    // transcript — a relay switch that lagged behind the load (it used to
    // ride MSG_ACTIVE_SESSION through be_app) dropped the deltas in between.
    void SetEventRelay(GuiEventRelay* relay) { relay_ = relay; }

    // Mark the provider dropdown to match the given provider id.
    void SelectProvider(const std::string& provider_id);

    // Refresh the active session's menus without substituting the global defaults.
    void RebuildProviderMenu(const std::map<std::string, haicode::ProviderConfig>& providers);

    // Use the pair chosen in the setup window, for this session and new ones.
    // The provider must already be in the menu (RebuildProviderMenu).
    void ApplySetup(const std::string& provider, const std::string& model);

private:
    void _NewSession();
    void _SelectSession(int idx);   // loads session content (no list widget interaction)
    void _SwitchToSession(int idx); // loads content + updates list selection (suppressed)
    void _SubmitPrompt();
    void _HandleRetryCommand();
    // Window-side half of an accepted directory change (label, skills, DB row).
    void _ApplyDirectory(const BMessage& message);
    void _LoadHistory(const std::string& session_id);
    void _RestoreSessionTotals(const std::string& session_id);
    void _RefreshSessionList();
    // Rebuild session_ids_/session_labels_ parallel to the view's items.
    // Section headers occupy their slot with an EMPTY id; resolve a view
    // index through _SessionIdAt (nullptr for headers / stale indices).
    void _SyncSessionIdVectors();
    const std::string* _SessionIdAt(int32 idx) const;
    // Rows were re-sorted in place by SessionListView; resync the
    // index-parallel session id/label vectors to the view's new order.
    void _OnSessionListReordered();
    // Search box changed: apply the filter to the kept row set and rebuild
    // the view (no store round trip — the full set is already in hand).
    void _HandleSessionSearch();
    // Apply a grouping ("day" | "project") to the view and rebuild.
    void _ApplySessionGrouping(const std::string& grouping);

    void _HandleTextDelta(BMessage* msg);
    void _HandleReasoningDelta(BMessage* msg);
    void _HandleToolCalled(BMessage* msg);
    void _HandleToolResult(BMessage* msg);
    void _HandleStepStarted(BMessage* msg);
    // True when a streamed delta should be appended: it belongs to the
    // active session's current step and lies past what the transcript load
    // already showed (see _LoadHistory).
    bool _AcceptStreamDelta(BMessage* msg, int64 floor);
    // Event queued before a session switch, for the session we left.
    bool _FromOtherSession(BMessage* msg) const;
    // Row-backed event (prompt, tool call, tool result) whose row the last
    // transcript load already rendered: handle it, but don't append it again.
    bool _RowAlreadyLoaded(BMessage* msg) const;
    void _HandlePromptStarted(BMessage* msg);
    void _HandlePromptQueued(BMessage* msg);
    void _HandleTurnEnded();
    void _HandleStepEnded(BMessage* msg);
    void _HandleCostUpdated(BMessage* msg);
    void _HandleCostProgress(BMessage* msg);
    void _HandleStepFailed(BMessage* msg);
    BTextView* _EditTarget(bool select_all) const;
    void _HandleInterrupted(BMessage* msg);
    void _HandlePermissionReq(BMessage* msg);
    // Engine confirmed deletion completed (or failed): finish the UI half —
    // clear drafts and queued approval state, refresh the list, select or
    // create a replacement when the deleted session was the active one.
    void _HandleSessionDeleted(BMessage* msg);
    // File → Cleanup… menu item clicked: resolve the criteria into a session
    // filter, confirm the count, then post MSG_CLEANUP_CONFIRMED with stable ids.
    void _HandleCleanupRequest(BMessage* msg);
    // File → Export Session…: capture the active session, open the save
    // panel; the snapshot + write run on an app-owned worker.
    void _HandleExportRequest();
    void _HandleExportSave(BMessage* msg);
    void _HandleExportDone(BMessage* msg);
    // Bulk cleanup finished: tear down each deleted session's window state and
    // re-select when the active session was among them.
    void _HandleSessionsDeleted(BMessage* msg);
    // Drop every piece of window-side state held for a session that no longer
    // exists (drafts, queued and open approvals, badge counts).
    void _ForgetSession(const std::string& sid);
    void _ShowNextPermissionRequest(const std::string& session_id);
    void _HandlePermissionWindowClosed(BMessage* msg);
    void _HandlePermStatus(BMessage* msg);
    void _UpdatePermissionStatus();
    // Width of the closed field with its widest normal status label.
    float _PermFieldWidth();
    // Rebuilds the permission dropdown's item set for perm_mode_ (Build:
    // presets + read toggle; Plan: read toggle; Chat: empty — field hidden).
    void _RebuildPermMenu();
    void _RefreshSessionBadges();
    // Entering a restricted mode must turn session toggles off (writes and
    // bypass are meaningless there); be_app persists the result.
    void _ResetModeInapplicableToggles();
    // Posts a session flag change (MSG_AUTO_ALLOW_EDITS / MSG_YOLO /
    // MSG_READ_EVERYWHERE) for the active session to be_app, which owns the
    // flag state, gate rules, and persistence.
    void _PostPermFlag(uint32 what, bool on);
    void _ApplyModeUi();
    void _HandlePlanProposed(BMessage* msg);
    void _HandlePlanDecision(BMessage* msg);
    void _HandlePlanWithdrawn(BMessage* msg);
    void _HandleAskUserReq(BMessage* msg);
    void _HandleAskUserReply(BMessage* msg);
    void _HandleTodosUpdated(BMessage* msg);
    void _HandleBuildHookStart(BMessage* msg);
    void _HandleBuildHookResult(BMessage* msg);
    void _HandleCompaction(BMessage* msg);
    void _HandleCompactNow();
    void _RefreshTodosFromEngine();

    void _SetMode(haicode::SessionMode next);
    void _UpdateStatusStrip();
    void _UpdateMaxContext();
    void _RefreshEffortMenu();
    // Push config_.thinking_display (via the engine) into ChatView.
    void _ApplyThinkingDisplay();
    void _RefreshModeButton();
    void _RefreshSessionPicker();
    void _FetchModels(const std::string& provider);
    void _ApplyProviderModelToActiveSession();
    void _PersistProviderModel();
    void _ApplyInference();       // Inference tab Apply button
    haicode::InferenceParams _LoadInference() const;
    std::string requested_reasoning_effort_;
    void _RestoreInference();     // read model_json → fill inference fields
    void _RestoreInferenceFrom(const haicode::InferenceParams& p);
    std::array<std::string, 4> _InferenceFields() const;
    void _UpdateInferenceDirty();

    // Skills tab: rebuild the checkbox list from disk (list_skills) and
    // mirror the active session's enabled set onto it.
    void _RefreshSkills();

    // Attachments
    void _OpenAttachPanel();
    bool _VisionAvailable();
    void _HandleAttachRefs(BMessage* msg);
    void _NotifyAttachmentLimit(const std::string& note);
    void _RemoveAttachment(int32 index);
    void _RebuildAttachRow();

    // Per-session drafts: input text + staged attachments travel with their
    // session across switches.
    void _SaveActiveDraft();
    void _RestoreDraft(const std::string& session_id);
    struct SessionDraft {
        std::string input_text;
        std::vector<std::pair<std::string, std::string>> attachments;
    };
    std::map<std::string, SessionDraft> session_drafts_;

    // Permission approvals: one review window per session; extra requests
    // queue here. open_perm_sessions_ tracks which sessions have a window
    // showing right now.
    std::map<std::string, std::vector<haicode::PermissionRequest>> pending_perm_queue_;
    std::set<std::string> open_perm_sessions_;

    // Engine & store (not owned — owned by HaiCodeApp)
    haicode::SessionEngine* engine_;  // set at startup and stable for the window lifetime
    haicode::SessionStore&  store_;
    std::string             project_dir_;
    std::string             default_model_;
    std::string             default_provider_ = "anthropic";
    std::string             active_session_id_;
    std::vector<SnapshotMenu::Entry> provider_entries_;
    int64                   model_request_ = 0;
    std::string             model_list_provider_;
    // The user picked model_list_provider_ in the menu, so the model it
    // commits also becomes the global default.
    bool                    provider_picked_ = false;
    std::optional<bool>      last_session_chat_;
    struct Dialog {
        BMessenger window;
        std::string call, path;
        int64 request = 0;
    };
    std::map<std::string, Dialog> reviews_, questions_;
    void _DismissDialogs(const std::string& sid);

    GuiEventRelay*          relay_ = nullptr;
    // The step currently streaming into the transcript, and how many bytes of
    // its text/reasoning the last transcript load already rendered from the
    // engine's in-flight snapshot (live deltas below these offsets are
    // duplicates). Reset by MSG_STEP_STARTED for each new step.
    std::string             stream_step_id_;
    int64                   stream_text_floor_ = 0;
    int64                   stream_reasoning_floor_ = 0;
    // Engine row generation the last transcript load covered (see
    // haicode::InFlightStream::row_gen); 0 = nothing loaded from this engine.
    int64                   loaded_row_gen_ = 0;

    // Session list (parallel to UI list — section headers occupy their slot
    // with an empty id; resolve view indices through _SessionIdAt)
    std::vector<std::string> session_ids_;  // indexed to match BListView items
    std::vector<std::string> session_labels_;  // base titles, pre-badge

    // UI widgets (owned by BLooper)
    BListView*     session_list_    = nullptr;
    BScrollView*   session_scroll_  = nullptr;
    // Sidebar search box (live filter over title / directory / id) and the
    // Group: Day | Project selector above the session list.
    BTextControl*  session_search_  = nullptr;
    BMenuField*    session_group_field_ = nullptr;
    BPopUpMenu*    session_group_menu_  = nullptr;
    ChatView*      chat_view_       = nullptr;
    InputTextView* input_view_      = nullptr;
    BTextView*     edit_target_     = nullptr;  // last clicked; see TrackTextClick
    BButton*       send_btn_        = nullptr;
    BButton*       attach_btn_      = nullptr;
    BButton*       interrupt_btn_   = nullptr;
    BButton*       new_session_btn_ = nullptr;
    BButton*       dir_btn_         = nullptr;
    BGroupView*    dir_slot_        = nullptr;   // keeps toolbar flow stable when the button hides
    BPopUpMenu*    mode_menu_       = nullptr;
    BMenuField*    mode_field_      = nullptr;
    BButton*       compact_btn_     = nullptr;
    // Quick permission selector (prompt row): presets + read toggle. Marked
    // state mirrors be_app's session flags via MSG_PERM_STATUS; edits post
    // the same toggle/preset messages the center uses. Hidden in Chat mode
    // (nothing there can ever prompt). The center lives under Settings.
    BPopUpMenu*    perm_menu_       = nullptr;
    BMenuField*    perm_field_      = nullptr;
    BMenuItem*     perm_read_item_  = nullptr;
    // Read-toggle state mirror (from MSG_PERM_STATUS); the item is rebuilt
    // per mode, so the mark lives here and is applied on rebuild.
    bool           perm_read_on_    = false;
    std::string    perm_status_     = "Standard";
    // Mode + preset of the active session, from MSG_PERM_STATUS. The preset
    // string is authoritative ("" outside Build) — the status word can be
    // overridden by pending counts.
    haicode::SessionMode perm_mode_ = haicode::SessionMode::Build;
    std::string    perm_preset_     = "standard";
    // Sessions with approval requests waiting (drives list badges);
    // value = number of unresolved requests for that session.
    std::map<std::string, int> perm_pending_sessions_;
    // Desired-visibility mirror for mode-dependent widgets. BView::IsHidden()
    // is true for every view while the window is not yet shown, so it cannot
    // gate Hide()/Show() during the pre-Show() startup mode restore; these
    // tracked bools can. Must match the constructor's initial Hide() calls.
    bool dir_btn_visible_             = true;
    bool perm_field_visible_          = true;
    // Hides/shows dir_btn_ while pinning its slot's width so the rest of the
    // toolbar (Provider:/Model:/Mode:) never shifts when it disappears.
    void _SetDirBtnVisible(bool visible);
    // Hides/shows the prompt-row permission selector (Chat mode). No width
    // pinning: AddGlue() absorbs the space.
    void _SetPermFieldVisible(bool visible);
    BFilePanel*    dir_panel_       = nullptr;
    BFilePanel*    attach_panel_    = nullptr;
    // Export destination panel; the session is captured before it opens so
    // a switch while the panel is up cannot export the wrong one.
    BFilePanel*    export_panel_    = nullptr;
    std::string    export_session_id_;
    BGroupView*    attach_row_      = nullptr;   // removable attachment chips
    // path + media_type of images and text files staged for the next prompt
    // (engine reads and base64-encodes the files at submit time; kind is
    // derived from the media type)
    std::vector<std::pair<std::string, std::string>> pending_attachments_;
    BMenuField*    model_field_     = nullptr;
    SnapshotMenu* model_menu_      = nullptr;
    BMenuField*    inf_effort_field_ = nullptr;
    BPopUpMenu*    inf_effort_menu_  = nullptr;
    BMenuField*    provider_field_  = nullptr;
    SnapshotMenu* provider_menu_   = nullptr;
    BMenuBar*      menu_bar_        = nullptr;
    BMenuItem*     offline_item_    = nullptr;
    BStringView*   status_strip_    = nullptr;
    // Custom strip: plain-font text with the state glyph drawn in the
    // directly-loaded emoji font when astral (gui/src/Glyphs.cpp).
    haicode_gui::StatusStripView* strip_view_ = nullptr;
    // State glyphs resolved once at construction (see gui/src/Glyphs.cpp).
    haicode_gui::StatusGlyphs status_glyphs_;

    // Todos side panel
    BStringView*   todos_header_    = nullptr;
    BListView*     todos_list_      = nullptr;
    BScrollView*   todos_scroll_    = nullptr;

    // Skills side panel (4th tab): BListView rows "[ ] name"/"[x] name"
    // (Todos style). Clicking a row toggles that skill for the active
    // session (persisted via store_.update_skills).
    BStringView*   skills_header_   = nullptr;
    BListView*     skills_list_     = nullptr;
    BScrollView*   skills_scroll_   = nullptr;
    std::vector<std::string> skill_ids_;      // parallel to list rows
    std::vector<std::string> skill_names_;    // display names
    std::vector<bool>        skill_enabled_;  // checkbox marks

    // Left-hand tabbed panel (Sessions / Inference / Todos)
    BTabView*      side_tabs_       = nullptr;

    // Inference tab controls
    BTextControl*  inf_max_tokens_   = nullptr;
    BTextControl*  inf_temperature_  = nullptr;
    BTextControl*  inf_top_p_        = nullptr;
    BTextControl*  inf_max_steps_    = nullptr;
    BButton*       inf_apply_btn_    = nullptr;
    std::array<std::string, 4> inf_saved_fields_;

    // Engine state mirror for UI
    bool           engine_running_        = false;
    // Prompts queued behind the active session's running turn (from
    // MSG_PROMPT_QUEUED / engine_->queued_prompt_count on switch). They run
    // as their own turns when the current one ends; 0 once idle.
    int            queued_prompts_        = 0;
    bool           models_load_failed_    = false;  // last model fetch errored; dropdown click re-fetches
    std::map<std::string, int> compaction_progress_;  // in-flight by session; -1 = unknown
    std::set<std::string> rendered_checkpoint_ids_;
    std::string    streaming_state_ = "idle";  // idle|thinking|streaming|tool|stopping
    std::string    current_tool_name_;
    std::string    build_call_id_;

    // Per-prompt / per-session token accounting. *_input_ is the UNCACHED
    // bucket only; the strip's ↑ shows input + cache reads + cache writes and
    // the cache split drives its "N% cached" readout.
    int            last_prompt_input_     = 0;
    int            last_prompt_output_    = 0;
    int            last_prompt_cache_read_  = 0;
    int            last_prompt_cache_write_ = 0;
    int            session_input_total_   = 0;
    int            session_output_total_  = 0;
    int            session_cache_read_    = 0;
    int            session_cache_write_   = 0;
    int            current_context_tokens_ = 0;
    int            max_context_           = 0;
    haicode::ModelCapabilities model_caps_;
    ModelDiscovery* discovery_ = nullptr;  // Owned by the app.
    int64 discovery_generation_ = 0;
    std::weak_ptr<haicode::Provider> discovery_provider_;
    double         session_cost_          = 0.0;  // persisted total (MSG_COST_UPDATED)
    // Estimated cost of the request currently streaming; shown on top of
    // session_cost_ with a "~" until the next MSG_COST_UPDATED replaces it.
    double         provisional_cost_      = 0.0;
};
