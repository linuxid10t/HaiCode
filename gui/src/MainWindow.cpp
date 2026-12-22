#include "MainWindow.h"
#include "Messages.h"
#include "ModelMenuField.h"
#include "ChatView.h"
#include "PermissionWindow.h"
#include "PlanReviewWindow.h"
#include "AskUserWindow.h"
#include "SessionListItem.h"
#include "GuiEventRelay.h"
#include "ErrorPresenter.h"
#include "EffortMenu.h"
#include "FontScale.h"
#include <haicode/export.h>

#include <Application.h>
#include <Clipboard.h>
#include <Roster.h>
#include <cmath>
#include <Window.h>
#include <View.h>
#include <TextView.h>
#include <ScrollView.h>
#include <ScrollBar.h>
#include <ctime>
#include <Button.h>
#include <MenuBar.h>
#include <Menu.h>
#include <MenuField.h>
#include <MenuItem.h>
#include <PopUpMenu.h>
#include <Screen.h>
#include <ListView.h>
#include <StringItem.h>
#include <GroupView.h>
#include <LayoutBuilder.h>
#include <SplitView.h>
#include <TabView.h>
#include <TextControl.h>
#include <Message.h>
#include <MessageFilter.h>
#include <Messenger.h>
#include <String.h>
#include <SupportDefs.h>
#include <GraphicsDefs.h>
#include <MessageRunner.h>
#include <FilePanel.h>
#include <Entry.h>
#include <Path.h>
#include <Node.h>
#include <MimeType.h>
#include <sys/stat.h>
#include <cstring>
#include <StringView.h>
#include <Alert.h>

#include <haicode/engine.h>
#include <haicode/db.h>
#include <haicode/default_prompt.h>
#include <haicode/model_info.h>
#include <haicode/pricing.h>
#include <haicode/session_groups.h>
#include <haicode/skills.h>
#include <haicode/tool.h>
#include <haicode/util.h>
#include <haicode/codex_auth.h>

#include <nlohmann/json.hpp>

#include <string>
#include <vector>
#include <map>
#include <set>
#include <memory>
#include <thread>
#include <ctime>
#include <cstdint>
#include <climits>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <functional>
#include <fstream>
#include <sstream>
#include <Catalog.h>

using json = nlohmann::json;

#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "MainWindow"

namespace {

// Common window filter: records the BTextView under each mouse-down so the
// Edit commands can target it. Only BTextView clicks are recorded; a click on
// the menu bar or a scrollbar must not clear the target.
class TextClickFilter : public BMessageFilter {
public:
    explicit TextClickFilter(MainWindow* window)
        : BMessageFilter(B_MOUSE_DOWN), window_(window) {}

    filter_result Filter(BMessage*, BHandler** target) override
    {
        if (auto* view = dynamic_cast<BTextView*>(*target))
            window_->TrackTextClick(view);
        return B_DISPATCH_MESSAGE;
    }

private:
    MainWindow* window_;
};

}  // namespace

// 120ms activity-glyph tick, posted to SessionListView by BMessageRunner.
constexpr uint32 kMsgSpinnerTick = 'spnt';

static bool session_is_chat_only(const haicode::SessionInfo& si);

// Two spellings of one folder: equal strings, or the same real path (/tmp is
// a link to /boot/system/cache/tmp on Haiku).
static bool same_directory(const std::string& a, const std::string& b)
{
    if (a.empty() || b.empty()) return false;
    if (a == b) return true;
    char ra[PATH_MAX], rb[PATH_MAX];
    return realpath(a.c_str(), ra) && realpath(b.c_str(), rb)
        && std::strcmp(ra, rb) == 0;
}
static std::string session_display_title(const haicode::SessionInfo& si);

// ---------------------------------------------------------------------------
// PermissionMenu — prompt-row permission popup anchored to the field border
// ---------------------------------------------------------------------------

class PermissionMenu : public BPopUpMenu {
public:
    PermissionMenu() : BPopUpMenu("Perms", false, false) {}

protected:
    // BMenu anchors to the superitem, which sits inset inside the field, so
    // the popup overlaps the closed control's border — and near the screen
    // bottom BMenu::_CalcFrame slides a menu-field popup up onto the field.
    // Anchor to the field's outer bottom border instead (x keeps the closed
    // label's text alignment), and open above the field only when the
    // already-laid-out menu does not fit below it.
    BPoint ScreenLocation() override
    {
        BMenu* super_menu = Supermenu();
        BMenuItem* super_item = Superitem();
        BView* field = super_menu ? super_menu->Parent() : nullptr;
        if (!super_item || !field)
            return BMenu::ScreenLocation();

        BPoint point = super_item->Frame().LeftBottom() + BPoint(1.0f, 1.0f);
        super_menu->ConvertToScreen(&point);

        BRect field_frame = field->ConvertToScreen(field->Bounds());
        point.y = field_frame.bottom + 1.0f;

        float height = Bounds().Height();
        BRect screen = BScreen(field->Window()).Frame();
        if (point.y + height > screen.bottom
                && field_frame.top - 1.0f - height >= screen.top)
            point.y = field_frame.top - 1.0f - height;

        return point;
    }
};

// ---------------------------------------------------------------------------
// SessionListView — BListView with right-click context menu
// ---------------------------------------------------------------------------

class SessionListView : public BListView {
public:
    // How session rows are split into sections.
    enum class Grouping { ByDay, ByProject };

    explicit SessionListView(haicode::SessionStore& store)
        : BListView("session_list", B_SINGLE_SELECTION_LIST), store_(store)
    {
        SetSelectionMessage(new BMessage(MSG_SELECT_SESSION));
        SetFlags(Flags() | B_PULSE_NEEDED | B_FRAME_EVENTS);
    }

    // Rows truncate their title/directory/time to the row width, so every
    // row's pixels depend on the width — but a resize invalidates only the
    // newly exposed strip. Widening then left the old "…"-truncated text in
    // place with the rest of the row drawn after it. Repaint everything on a
    // width change (height changes don't affect how a row is drawn).
    void FrameResized(float width, float height) override
    {
        BListView::FrameResized(width, height);
        if (width != last_width_) {
            last_width_ = width;
            Invalidate();
        }
    }

    // Engine pointer rather than reference: HaiCodeApp swaps engines on
    // settings changes via MainWindow::SetEngine.
    void SetEngine(haicode::SessionEngine* engine) { engine_ = engine; }

    // Resync MainWindow's index-parallel vectors before returning to the
    // looper after a background rebuild. A posted message would leave
    // queued input using indices from the old layout.
    void SetReorderNotify(std::function<void()> cb) { reorder_notify_ = std::move(cb); }

    void AttachedToWindow() override
    {
        BListView::AttachedToWindow();
        // The spinner runner targets this view, so it can only start once
        // attached; rows built before that get their state here.
        SyncRunning();
    }

    void DetachedFromWindow() override
    {
        spinner_runner_.reset();
        BListView::DetachedFromWindow();
    }

    void MessageReceived(BMessage* msg) override
    {
        if (msg->what == kMsgSpinnerTick) { _Spin(); return; }
        BListView::MessageReceived(msg);
    }

    status_t Invoke(BMessage* message = nullptr) override
    {
        return restoring_selection_ ? B_OK : BListView::Invoke(message);
    }

    // ---- Grouping + search ----

    void SetGrouping(Grouping g) { grouping_ = g; }
    Grouping GetGrouping() const { return grouping_; }

    // Substring filter over title / directory / id, case-insensitive. Empty
    // shows everything. Returns true when the filter changed.
    bool SetQuery(const std::string& text)
    {
        if (query_ == text) return false;
        query_ = text;
        return true;
    }
    const std::string& Query() const { return query_; }

    // The newest full row set handed to the view (before filtering). Kept so
    // a query/grouping change can rebuild without another store round trip.
    const std::vector<haicode::SessionInfo>& Sessions() const { return sessions_; }

    // Swap in a rebuilt row set (MainWindow::_RefreshSessionList). Running
    // flags carry over by session id so a rebuild — a rename lands right as
    // a session's first turn starts — never blanks a spinner; a fresh poll
    // then corrects them. The old rows are deleted (MakeEmpty alone leaks
    // them). Sections are emitted per the current grouping.
    void ReplaceItems(const std::vector<haicode::SessionInfo>& sessions)
    {
        sessions_ = sessions;
        _RebuildRows();
    }

    // Re-emit rows from the kept set (after a query or grouping change).
    void RebuildRows() { _RebuildRows(); }

    // Session id of the row at `idx`, or null for a section header / out of
    // range, independent of MainWindow's index-parallel vectors.
    const std::string* SessionAt(int32 idx) const
    {
        auto* item = idx >= 0 ? dynamic_cast<SessionListItem*>(ItemAt(idx)) : nullptr;
        return item ? &item->SessionId() : nullptr;
    }

    bool IsSection(int32 idx) const
    {
        return idx >= 0 && dynamic_cast<SessionSectionItem*>(ItemAt(idx)) != nullptr;
    }

    // Index of the row for `session_id`, or -1.
    int32 IndexOfSession(const std::string& session_id) const
    {
        for (int32 i = 0; i < CountItems(); ++i) {
            auto* item = dynamic_cast<SessionListItem*>(ItemAt(i));
            if (item && item->SessionId() == session_id) return i;
        }
        return -1;
    }

    // Handle pointer selection here: BListView's single-selection drag
    // path can temporarily select even a disabled item.
    void MouseDown(BPoint where) override
    {
        tracking_selection_ = false;
        int32 idx = IndexOf(where);
        const auto* id = SessionAt(idx);
        if (!id) return;

        int32 buttons = 0;
        Window()->CurrentMessage()->FindInt32("buttons", &buttons);
        if (buttons & B_SECONDARY_MOUSE_BUTTON) {
            BMessage* del_msg = new BMessage(MSG_DELETE_SESSION);
            del_msg->AddString("session_id", id->c_str());
            Select(idx);

            BPopUpMenu menu("session_ctx", false, false);
            menu.AddItem(new BMenuItem( B_TRANSLATE("Delete Session") , del_msg));
            menu.SetTargetForItems(BMessenger(Window()));
            ConvertToScreen(&where);
            menu.Go(where, true, true, false);
        } else if (buttons & B_PRIMARY_MOUSE_BUTTON) {
            MakeFocus();
            tracking_selection_ = SetMouseEventMask(B_POINTER_EVENTS,
                B_NO_POINTER_HISTORY) == B_OK;
            Select(idx);
        }
    }

    void MouseUp(BPoint where) override
    {
        if (!tracking_selection_) return;
        tracking_selection_ = false;
        if (!Bounds().Contains(where)) return;
        int32 idx = IndexOf(where);
        if (SessionAt(idx)) Select(idx);
    }

    // Keyboard navigation must step over headers too: arrow keys would
    // otherwise land on an unselectable row and silently lose the selection.
    void KeyDown(const char* bytes, int32 numBytes) override
    {
        if (numBytes == 1 && (bytes[0] == B_UP_ARROW || bytes[0] == B_DOWN_ARROW)) {
            int32 cur = CurrentSelection();
            int dir = bytes[0] == B_UP_ARROW ? -1 : 1;
            int32 next = cur < 0 ? (dir > 0 ? 0 : CountItems() - 1) : cur + dir;
            while (next >= 0 && next < CountItems() && IsSection(next))
                next += dir;
            if (next >= 0 && next < CountItems()) {
                Select(next, false);
                ScrollToSelection();
                return;
            }
            return;
        }
        BListView::KeyDown(bytes, numBytes);
    }

    // Re-read which sessions are running: every window pulse (500 ms) and
    // after each rebuild. Non-blocking — housekeeping holds the engine lock
    // across a VACUUM, and waiting on it would freeze the window — so a busy
    // engine just keeps the current state until the next pulse.
    void SyncRunning()
    {
        std::vector<std::string> ids;
        if (!engine_ || !engine_->try_running_sessions(ids)) return;
        std::set<std::string> running(ids.begin(), ids.end());
        bool any = false;
        for (int32 i = 0; i < CountItems(); ++i) {
            auto* item = dynamic_cast<SessionListItem*>(ItemAt(i));
            if (!item) continue;
            bool now_running = running.count(item->SessionId()) > 0;
            if (now_running && !item->IsRunning())
                item->SetSpinnerFrame(spinner_frame_);
            if (item->SetRunning(now_running)) {
                _InvalidateGutter(i);
                // Both transitions bump time_updated (the prompt row persists
                // at start, the last results at end); re-sort on the next
                // pulse so the row takes its place at the top right away.
                times_due_ = true;
            }
            any = any || now_running;
        }
        _SetSpinning(any);
    }

    void Pulse() override
    {
        SyncRunning();
        bigtime_t now = system_time();
        if (times_due_ || now - last_times_refresh_ >= 5000000)
            _SyncModifiedTimes(now);
    }

    void MouseMoved(BPoint where, uint32 transit, const BMessage*) override
    {
        auto* item = transit == B_EXITED_VIEW ? nullptr
            : dynamic_cast<SessionListItem*>(ItemAt(IndexOf(where)));
        SetToolTip(item ? item->DetailLabel().c_str() : nullptr);
    }

    // Mirror a session's mode onto its row in place (no rebuild: a mode
    // change bumps time_updated, and a re-sorted list would move the
    // selection under the user).
    void SetChatOnly(const std::string& session_id, bool chat_only)
    {
        int32 idx = IndexOfSession(session_id);
        if (idx >= 0) {
            auto* item = static_cast<SessionListItem*>(ItemAt(idx));
            if (item->SetChatOnly(chat_only))
                InvalidateItem(idx);
        }
    }


private:
    void _Spin()
    {
        bool any = false;
        for (int32 i = 0; i < CountItems(); ++i) {
            auto* item = dynamic_cast<SessionListItem*>(ItemAt(i));
            if (!item || !item->IsRunning()) continue;
            any = true;
            item->SetSpinnerFrame(spinner_frame_);
            _InvalidateGutter(i);
        }
        if (any)
            spinner_frame_ = (spinner_frame_ + 1) % kSpinnerFrameCount;
        else
            _SetSpinning(false);
    }

    // 120 ms per frame, the Claude Code animation rate. Ticks only while a
    // row is running — an idle window shouldn't wake 8 times a second.
    void _SetSpinning(bool on)
    {
        if (!on) {
            spinner_runner_.reset();
        } else if (!spinner_runner_ && Window()) {
            spinner_runner_ = std::make_unique<BMessageRunner>(
                BMessenger(this), BMessage(kMsgSpinnerTick), 120000);
            if (spinner_runner_->InitCheck() != B_OK)
                spinner_runner_.reset();
        }
    }

    // Repaint only the glyph gutter: a whole-row invalidate is erased to the
    // list background before DrawItem refills it, which flickers the
    // selected (usually the running) row on every frame.
    void _InvalidateGutter(int32 index)
    {
        BRect frame = ItemFrame(index);
        BFont font;
        GetFont(&font);
        frame.right = std::min(frame.right, frame.left + SpinnerGutter(font));
        Invalidate(frame);
    }

    // Poll timestamps without waiting on the store. Keep the working set in
    // store order; a membership change belongs to _RefreshSessionList.
    bool _ReadModifiedTimes(bool& changed)
    {
        std::vector<std::pair<std::string, int64_t>> times;
        if (!store_.try_update_times(times,
                std::max<int32>(50, int32(sessions_.size()) + 1)))
            return false;
        if (times.size() != sessions_.size()) return true;

        std::map<std::string, int64_t> by_id(times.begin(), times.end());
        for (const auto& si : sessions_) {
            if (!by_id.count(si.id)) return true;
        }
        for (auto& si : sessions_) {
            int64_t time = by_id.at(si.id);
            if (si.time_updated != time) {
                si.time_updated = time;
                changed = true;
            }
        }
        if (changed) {
            std::sort(sessions_.begin(), sessions_.end(),
                [](const haicode::SessionInfo& a, const haicode::SessionInfo& b) {
                    if (a.time_updated != b.time_updated)
                        return a.time_updated > b.time_updated;
                    return a.id > b.id;
                });
        }
        return true;
    }

    static int64_t _LocalDay(int64_t now_ms)
    {
        time_t seconds = now_ms / 1000;
        tm local{};
        return localtime_r(&seconds, &local)
            ? int64_t(local.tm_year) * 366 + local.tm_yday
            : now_ms / 86400000;
    }

    void _SyncModifiedTimes(bigtime_t now)
    {
        bool changed = false;
        bool read_finished = true;
        try {
            read_finished = _ReadModifiedTimes(changed);
        } catch (const std::exception& e) {
            fprintf(stderr, "haicode: sidebar refresh: %s\n", e.what());
        }
        if (read_finished) {
            last_times_refresh_ = now;
            times_due_ = false;
        }

        const int64_t now_ms = haicode::util::now_ms();
        const bool by_day = grouping_ == Grouping::ByDay;
        const int64_t day = by_day ? _LocalDay(now_ms) : projected_day_;
        if (!changed && day == projected_day_) return;

        // Compare the visible rows, not the full set: a timestamp change
        // outside the filter should not redraw or move anything on screen.
        auto sections = _ProjectSections(now_ms);
        projected_day_ = day;
        if (_ProjectedOrderDiffers(sections)) {
            _RebuildRows(sections, true);
            if (reorder_notify_) reorder_notify_();
        } else if (changed) {
            int32 row = 0;
            for (const auto& section : sections) {
                ++row; // header
                for (const auto* si : section.members) {
                    auto* item = static_cast<SessionListItem*>(ItemAt(row));
                    if (item->SetModifiedTime(si->time_updated)) InvalidateItem(row);
                    ++row;
                }
            }
        }
    }

    struct Section {
        std::string key;
        std::string label;
        std::vector<const haicode::SessionInfo*> members;
    };

    std::vector<Section> _ProjectSections(int64_t now_ms) const
    {
        std::string lowered = query_;
        std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                       [](unsigned char c) { return (char)std::tolower(c); });
        std::vector<Section> sections;
        std::map<std::string, size_t> section_index;
        // The store is newest-first: first encounter orders the sections,
        // and append order keeps each section's members newest-first.
        for (const auto& si : sessions_) {
            if (!_matches_query(si, lowered)) continue;
            auto [key, label] = _section_for(si, now_ms);
            auto [it, inserted] = section_index.try_emplace(key, sections.size());
            if (inserted)
                sections.push_back({std::move(key), std::move(label), {}});
            sections[it->second].members.push_back(&si);
        }
        return sections;
    }

    bool _ProjectedOrderDiffers(const std::vector<Section>& sections) const
    {
        int32 row = 0;
        for (const auto& section : sections) {
            auto* header = dynamic_cast<SessionSectionItem*>(ItemAt(row++));
            if (!header || header->Key() != section.key) return true;
            for (const auto* si : section.members) {
                const auto* id = SessionAt(row++);
                if (!id || *id != si->id) return true;
            }
        }
        return row != CountItems();
    }

    // ---- Row construction ----

    static bool _matches_query(const haicode::SessionInfo& si,
                               const std::string& lowered)
    {
        if (lowered.empty()) return true;
        auto has = [&](std::string s) {
            std::transform(s.begin(), s.end(), s.begin(),
                           [](unsigned char c) { return (char)std::tolower(c); });
            return s.find(lowered) != std::string::npos;
        };
        return has(si.title) || has(si.directory) || has(si.id);
    }

    // Section key + display label for a session under the current grouping.
    std::pair<std::string, std::string> _section_for(
        const haicode::SessionInfo& si, int64_t now_ms) const
    {
        if (grouping_ == Grouping::ByProject) {
            if (si.directory.empty() || session_is_chat_only(si))
                return {"", "No project directory"};
            return {si.directory, si.directory};
        }
        haicode::DayBucket b = haicode::session_day_bucket(si.time_updated, now_ms);
        std::string key(1, char('0' + int(b)));
        return {key, haicode::day_bucket_label(b)};
    }

    void _RebuildRows()
    {
        const int64_t now_ms = haicode::util::now_ms();
        if (grouping_ == Grouping::ByDay) projected_day_ = _LocalDay(now_ms);
        _RebuildRows(_ProjectSections(now_ms), false);
    }

    void _RebuildRows(const std::vector<Section>& sections, bool preserve_scroll)
    {
        const float scroll_y = Bounds().top;
        std::set<std::string> was_running;
        std::string selected_id;
        int32 sel = CurrentSelection();
        if (auto* item = sel >= 0 ? dynamic_cast<SessionListItem*>(ItemAt(sel)) : nullptr)
            selected_id = item->SessionId();
        for (int32 i = 0; i < CountItems(); ++i) {
            auto* item = dynamic_cast<SessionListItem*>(ItemAt(i));
            if (item && item->IsRunning()) was_running.insert(item->SessionId());
        }

        std::vector<BListItem*> items;
        for (const auto& section : sections) {
            auto* header = new SessionSectionItem(section.label);
            header->SetKey(section.key);
            items.push_back(header);
            for (const auto* si : section.members) {
                auto* item = new SessionListItem(session_display_title(*si), si->directory,
                    si->id, si->time_updated, session_is_chat_only(*si));
                if (was_running.count(si->id)) {
                    item->SetRunning(true);
                    item->SetSpinnerFrame(spinner_frame_);
                }
                items.push_back(item);
            }
        }

        // Re-emit every row: mutating mixed-height rows individually left
        // BListView's cached geometry stale and clipped session rows.
        tracking_selection_ = false;
        std::vector<BListItem*> old;
        for (int32 i = 0; i < CountItems(); ++i) old.push_back(ItemAt(i));
        MakeEmpty();
        for (BListItem* item : old) delete item;
        for (BListItem* item : items) AddItem(item);

        if (!selected_id.empty()) {
            int32 idx = IndexOfSession(selected_id);
            if (idx >= 0) {
                restoring_selection_ = true;
                Select(idx);
                restoring_selection_ = false;
            }
        }
        if (preserve_scroll) {
            if (auto* scrollbar = ScrollBar(B_VERTICAL)) scrollbar->SetValue(scroll_y);
        }
        SyncRunning();
    }

    haicode::SessionStore& store_;
    haicode::SessionEngine* engine_ = nullptr;
    std::function<void()> reorder_notify_;
    bigtime_t last_times_refresh_ = 0;
    int64_t projected_day_ = 0;
    bool times_due_ = false;
    bool tracking_selection_ = false;
    bool restoring_selection_ = false;
    int spinner_frame_ = 0;
    float last_width_ = -1;
    std::unique_ptr<BMessageRunner> spinner_runner_;
    Grouping grouping_ = Grouping::ByDay;
    std::string query_;
    std::vector<haicode::SessionInfo> sessions_;
};

// ---------------------------------------------------------------------------
// SkillsListView — BListView that reports a click on every MouseDown.
// A plain selection message only fires when the selection CHANGES, so
// clicking the same row twice (toggle off) would be swallowed. This posts
// MSG_SKILL_TOGGLED with the clicked index every time.
// ---------------------------------------------------------------------------

class SkillsListView : public BListView {
public:
    SkillsListView()
        : BListView("skills_list", B_SINGLE_SELECTION_LIST)
    {
    }

    void MouseDown(BPoint where) override
    {
        BListView::MouseDown(where);
        int32 idx = IndexOf(where);
        if (idx >= 0) {
            BMessage toggle(MSG_SKILL_TOGGLED);
            toggle.AddInt32("index", idx);
            Window()->PostMessage(&toggle);
        }
    }
};

// ---------------------------------------------------------------------------
// InputTextView — BTextView subclass that sends MSG_SUBMIT_PROMPT on Enter
// ---------------------------------------------------------------------------

class InputTextView : public BTextView {
public:
    InputTextView(const char* name)
        : BTextView(name, B_WILL_DRAW | B_PULSE_NEEDED | B_FRAME_EVENTS
                        | B_NAVIGABLE | B_SUPPORTS_LAYOUT)
    {
        SetWordWrap(true);
        SetExplicitMinSize(BSize(B_SIZE_UNSET, 60));
    }

    void AttachedToWindow() override
    {
        BTextView::AttachedToWindow();
        SetViewColor(255, 255, 255);
        SetLowColor(255, 255, 255);
        MakeFocus(true);
    }

    void KeyDown(const char* bytes, int32 numBytes) override
    {
        if (numBytes == 1 && bytes[0] == B_ENTER && !(modifiers() & B_SHIFT_KEY)) {
            Window()->PostMessage(MSG_SUBMIT_PROMPT);
        } else {
            BTextView::KeyDown(bytes, numBytes);
        }
    }
};

// ---------------------------------------------------------------------------
// Attachment support (images + text/code files)
// ---------------------------------------------------------------------------

// Extension allowlist for text/code files Haiku's MIME sniffing may miss
// (they report neither "image/*" nor "text/*").
static bool has_text_extension(const char* name)
{
    static const char* exts[] = {
        ".txt", ".md", ".markdown", ".c", ".h", ".cpp", ".hpp", ".cc",
        ".cxx", ".hh", ".py", ".js", ".ts", ".tsx", ".jsx", ".json",
        ".xml", ".yaml", ".yml", ".sh", ".bash", ".html", ".htm", ".css",
        ".go", ".rs", ".java", ".rb", ".php", ".csv", ".tsv", ".ini",
        ".toml", ".cfg", ".conf", ".log", ".mk", ".cmake", ".diff",
        ".patch", ".sql", ".lua", ".pl", ".swift", ".kt", ".tex",
        ".rst", ".proto", ".graphql", ".gql", ".tf", ".hcl",
        ".groovy", ".gradle", ".bat", ".cmd", ".ps1", ".psm1", ".nim",
        ".cr", ".d", ".erl", ".hrl", ".ex", ".exs", ".clj", ".cljs",
        ".edn", ".fs", ".fsi", ".fsx", ".ml", ".mli", ".r", ".m", ".mm",
        ".asm", ".s", ".vbs", ".ahk", ".properties", ".rdef",
        ".scala", ".hs", ".zig", ".vue", ".svelte",
        // Deliberately excluded: ".env"/".tfvars" (secrets), ".rdefz"
        // (gzip-compressed binary, not decodable text).
    };
    if (!name) return false;
    std::string lower = name;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return (char)std::tolower(c); });
    for (const char* ext : exts)
        if (lower.size() >= strlen(ext) &&
            lower.compare(lower.size() - strlen(ext), strlen(ext), ext) == 0)
            return true;
    return false;
}

static bool is_text_attachment(const std::string& mimeType, const char* name)
{
    if (mimeType.rfind("image/", 0) == 0) return false;
    if (mimeType.rfind("text/", 0) == 0) return true;
    return has_text_extension(name);
}

// File-panel filter: directories (for navigation), image files, and
// text/code files. Each kind is re-classified on receipt in
// _HandleAttachRefs, which routes images through the vision gate.
class AttachmentRefFilter : public BRefFilter {
public:
    bool Filter(const entry_ref* ref, BNode* node,
                struct stat_beos* st, const char* mimeType) override
    {
        (void)st;
        if (node && node->IsDirectory()) return true;
        if (mimeType && strncmp(mimeType, "image/", 6) == 0) return true;
        return ref && is_text_attachment(mimeType ? mimeType : "", ref->name);
    }
};

// Dedicated target for the attachment panel's B_REFS_RECEIVED, so it can't
// collide with the directory panel's handler. Re-wraps the refs into
// MSG_ATTACH_REFS and forwards them to the window.
class AttachmentPanelTarget : public BHandler {
public:
    explicit AttachmentPanelTarget(BMessenger owner) : owner_(owner) {}

    void MessageReceived(BMessage* msg) override
    {
        if (msg->what == B_REFS_RECEIVED) {
            BMessage fwd(MSG_ATTACH_REFS);
            entry_ref ref;
            for (int32 i = 0; msg->FindRef("refs", i, &ref) == B_OK; i++)
                fwd.AddRef("refs", &ref);
            owner_.SendMessage(&fwd);
        }
    }

private:
    BMessenger owner_;
};

// ---------------------------------------------------------------------------
// MainWindow
// ---------------------------------------------------------------------------

static std::string dir_basename(const std::string& path) {
    if (path.empty()) return "/";
    std::string p = path;
    if (p.back() == '/' && p.size() > 1) p.pop_back();
    auto pos = p.rfind('/');
    return (pos == std::string::npos) ? p : p.substr(pos + 1);
}

// Whether a stored session is chat-only: in Chat mode now and no turn ever
// ran in Build/Plan (project_used), so it has never touched its directory and
// the sidebar shouldn't claim one. create_session always writes "mode"; a
// missing or unparseable value is treated as not-chat.
static bool session_is_chat_only(const haicode::SessionInfo& si) {
    if (si.project_used) return false;
    auto mj = nlohmann::json::parse(si.model_json, nullptr, false);
    if (!mj.is_object()) return false;
    auto it = mj.find("mode");
    return it != mj.end() && it->is_string() && *it == "chat";
}

// Sidebar title for a session: its title, or the creation time recovered from
// the descending id when untitled. Shared by _RefreshSessionList and the
// cleanup confirmations so both name sessions the same way.
static std::string session_display_title(const haicode::SessionInfo& si) {
    if (!si.title.empty()) return si.title;
    if (si.id.size() < 20) return si.id;
    // ID format: prefix_XXXXXXXXXXXXXXXX (16 hex descending timestamp) + 8 hex random
    // Recover creation time: creation_ms = INT64_MAX - desc
    try {
        uint64_t desc = std::stoull(si.id.substr(4, 16), nullptr, 16);
        int64_t  ms   = (int64_t)(INT64_MAX - (int64_t)desc);
        time_t   sec  = (time_t)(ms / 1000);
        struct tm t;
        localtime_r(&sec, &t);
        char buf[32];
        strftime(buf, sizeof(buf), "%m/%d %H:%M", &t);
        return buf;
    } catch (...) {
        return si.id.substr(si.id.size() - 8);
    }
}

MainWindow::MainWindow(haicode::SessionEngine& engine,
                       haicode::SessionStore& store,
                       const std::string& project_dir,
                       const std::string& default_model,
                       const std::string& default_provider,
                       const std::string& last_session_id,
                       bool start_new_session,
                       bool project_from_command_line)
    : BWindow(BRect(100, 100, 1100, 750),
              B_TRANSLATE("HaiCode"),
              B_TITLED_WINDOW,
              B_QUIT_ON_WINDOW_CLOSE | B_AUTO_UPDATE_SIZE_LIMITS)
    , engine_(&engine)
    , store_(store)
    , project_dir_(project_dir)
    , default_model_(default_model)
    , default_provider_(default_provider.empty() ? "anthropic" : default_provider)
{
    // ---- Menu bar ----
    menu_bar_ = new BMenuBar("menu_bar");
    BMenu* file_menu = new BMenu( B_TRANSLATE("File") );
    file_menu->AddItem(new BMenuItem( B_TRANSLATE("New Session") , new BMessage(MSG_NEW_SESSION)));
    BMenu* cleanup_menu = new BMenu( B_TRANSLATE("Cleanup") );
    {
        auto add_item = [&](const char* label, const char* criteria) {
            BMessage* m = new BMessage(MSG_CLEANUP_REQUEST);
            m->AddString("criteria", criteria);
            cleanup_menu->AddItem(new BMenuItem(label, m));
        };
        add_item("Delete Empty Sessions" B_UTF8_ELLIPSIS, "empty");
        BMenu* older_menu = new BMenu( B_TRANSLATE("Delete Inactive Sessions") );
        for (int days : {7, 30, 90}) {
            BMessage* m = new BMessage(MSG_CLEANUP_REQUEST);
            std::string criteria = "older:" + std::to_string(days);
            m->AddString("criteria", criteria.c_str());
            older_menu->AddItem(new BMenuItem(
                (std::to_string(days) + " days" B_UTF8_ELLIPSIS).c_str(), m));
        }
        cleanup_menu->AddItem(older_menu);
        add_item("Delete All Sessions in This Project" B_UTF8_ELLIPSIS, "project");
        // The parent menu's SetTargetForItems does not reach into submenus, so
        // the age submenu needs its own target.
        older_menu->SetTargetForItems(this);
        cleanup_menu->SetTargetForItems(this);
    }
    file_menu->AddItem(cleanup_menu);
    file_menu->AddItem(new BMenuItem( B_TRANSLATE("Export Session…") ,
        new BMessage(MSG_EXPORT_SESSION)));
    offline_item_ = new BMenuItem( B_TRANSLATE("Offline Mode") , new BMessage(MSG_OFFLINE_MODE));
    file_menu->AddItem(offline_item_);
    file_menu->AddSeparatorItem();
    file_menu->AddItem(new BMenuItem( B_TRANSLATE("Quit") , new BMessage(B_QUIT_REQUESTED), 'Q'));
    file_menu->SetTargetForItems(this);
    menu_bar_->AddItem(file_menu);
    BMenu* edit_menu = new BMenu( B_TRANSLATE("Edit") );
    edit_menu->AddItem(new BMenuItem( B_TRANSLATE("Copy") , new BMessage(MSG_COPY_FOCUS), 'C'));
    edit_menu->AddItem(new BMenuItem( B_TRANSLATE("Select All") , new BMessage(MSG_SELECT_FOCUS), 'A'));
    edit_menu->SetTargetForItems(this);
    menu_bar_->AddItem(edit_menu);
    AddCommonFilter(new TextClickFilter(this));
    BMenu* settings_menu = new BMenu( B_TRANSLATE("Settings") );
    settings_menu->AddItem(new BMenuItem("Preferences" B_UTF8_ELLIPSIS,
                                         new BMessage(MSG_SHOW_SETTINGS), ','));
    settings_menu->AddItem(new BMenuItem("Permissions" B_UTF8_ELLIPSIS,
                                         new BMessage(MSG_SHOW_PERMISSIONS)));
    settings_menu->AddItem(new BMenuItem("Model Database" B_UTF8_ELLIPSIS,
                                         new BMessage(MSG_SHOW_MODEL_DB)));
    menu_bar_->AddItem(settings_menu);
    BMenu* help_menu = new BMenu( B_TRANSLATE("Help") );
    help_menu->AddItem(new BMenuItem( B_TRANSLATE("Documentation") , new BMessage(MSG_SHOW_HELP)));
    help_menu->AddItem(new BMenuItem( B_TRANSLATE("About HaiCode") , new BMessage(B_ABOUT_REQUESTED)));
    help_menu->SetTargetForItems(be_app);
    menu_bar_->AddItem(help_menu);

    // ---- Toolbar: New Session, Dir picker, Model selector, Interrupt ----
    new_session_btn_ = new BButton("new_session", B_TRANSLATE("New Session") , new BMessage(MSG_NEW_SESSION));
    interrupt_btn_   = new BButton("interrupt", B_TRANSLATE("Interrupt") ,   new BMessage(MSG_INTERRUPT));
    interrupt_btn_->SetEnabled(false);

    std::string dir_label = dir_basename(project_dir_);
    dir_btn_ = new BButton("dir_btn", dir_label.c_str(), new BMessage(MSG_CHOOSE_DIR));

    // Slot container that always stays in the toolbar flow. When Chat mode
    // hides the button, _SetDirBtnVisible() pins this slot's width so the
    // Provider:/Model: fields don't shift left.
    dir_slot_ = new BGroupView(B_HORIZONTAL, 0);
    BLayoutBuilder::Group<>(dir_slot_)
        .Add(dir_btn_)
    .End();

    // Provider selector — populated from config in RebuildProviderMenu().
    provider_menu_ = new SnapshotMenu("Provider");
    provider_field_ = new BMenuField("provider_field", B_TRANSLATE("Provider:") , provider_menu_);

    // Model list — starts empty; populated after MSG_MODELS_LOADED.
    // Radio mode keeps at most one item marked, so the dropdown's marked item
    // always mirrors default_model_ (the single source of truth for the next
    // session's model).
    model_menu_ = new SnapshotMenu("(loading…)");
    model_menu_->Publish({SnapshotMenu::Placeholder("(loading…)")}, 0,
                         default_provider_, BMessenger(this));
    model_field_ = new ModelMenuField("model_field", "Model:", model_menu_,
                                      MSG_MODEL_REFRESH);

    inf_effort_menu_ = new BPopUpMenu("effort");
    inf_effort_menu_->SetRadioMode(true);
    inf_effort_menu_->SetLabelFromMarked(true);
    // The full set every backend can express: "Default" (send nothing),
    // "Off", "On" (for templates whose only control is a thinking switch),
    // and the six levels. _RefreshEffortMenu() narrows this to what the
    // active server says it honors.
    for (const auto& lbl : haicode_gui::effort_all_labels()) {
        auto* it = new BMenuItem(lbl.c_str(), new BMessage(MSG_REASONING_SELECTED));
        inf_effort_menu_->AddItem(it);
        if (lbl[0] == 'D') it->SetMarked(true);
    }
    inf_effort_field_ = new BMenuField("effort_field", B_TRANSLATE("") , inf_effort_menu_);

    // Mode selector — Build (full access), Plan (read-only + propose_plan),
    // Chat (conversation + web research only, zero local computer access).
    // Radio mode keeps exactly one item marked; _RefreshModeButton() re-marks
    // it whenever the engine-side mode changes.
    mode_menu_ = new BPopUpMenu("Mode");
    mode_menu_->SetRadioMode(true);
    mode_menu_->SetLabelFromMarked(true);
    const struct { const char* label; const char* value; } kModeItems[] = {
        { "Build", "build" },
        { "Plan",  "plan"  },
        { "Chat",  "chat"  },
    };
    for (auto& item : kModeItems) {
        BMessage* mode_msg = new BMessage(MSG_MODE_SELECTED);
        mode_msg->AddString("mode", item.value);
        mode_menu_->AddItem(new BMenuItem(item.label, mode_msg));
    }
    if (BMenuItem* it = mode_menu_->ItemAt(0)) it->SetMarked(true);
    mode_field_ = new BMenuField("mode_field", B_TRANSLATE("") , mode_menu_);

    // Compact permission selector. A dropdown, not a button: quick access to
    // the common permission controls without opening the Permissions center
    // (which lives under Settings). Items map onto the same session flags
    // the center edits (be_app owns the state), so the two can never
    // disagree. The item set is rebuilt per mode (_RebuildPermMenu), so the
    // open menu always matches the session's mode — no grayed-out cross-mode
    // items. Not radio mode: the read toggle marks independently of the
    // presets, so marks are managed by hand.
    perm_menu_ = new PermissionMenu();
    perm_field_ = new BMenuField("perm_field", B_TRANSLATE("Permissions:") , perm_menu_, true);
    _RebuildPermMenu();
    if (BMenuItem* bar = perm_field_->MenuItem())
        bar->SetLabel(B_TRANSLATE("Standard"));
    // Pin only the closed bar: the open menu keeps its natural item width.
    float perm_width = _PermFieldWidth();
    perm_field_->SetExplicitMinSize(BSize(perm_width, B_SIZE_UNSET));
    perm_field_->SetExplicitMaxSize(BSize(perm_width, B_SIZE_UNSET));

    // ---- Session list (left sidebar) ----
    session_list_ = new SessionListView(store_);
    static_cast<SessionListView*>(session_list_)->SetEngine(engine_);
    static_cast<SessionListView*>(session_list_)->SetReorderNotify(
        [this]() { _OnSessionListReordered(); });
    session_scroll_ = new BScrollView("session_scroll", session_list_,
                                      0, false, true, B_FANCY_BORDER);
    session_scroll_->SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, B_SIZE_UNLIMITED));

    // ---- Sidebar search + grouping (above the list) ----
    // Live substring filter over title / directory / id. The modification
    // message fires per keystroke; the handler only rebuilds rows from the
    // set already in hand, so typing never hits the store.
    session_search_ = new BTextControl("session_search", B_TRANSLATE("Search:") , "", nullptr);
    session_search_->SetModificationMessage(new BMessage(MSG_SESSION_SEARCH));
    session_search_->SetToolTip(B_TRANSLATE("Filter sessions by title, directory, or id"));
    // Group: Day (Today / Yesterday / This week / …) | Project (directory).
    session_group_menu_ = new BPopUpMenu("session_group");
    BMessage* day_msg = new BMessage(MSG_SESSION_GROUP);
    day_msg->AddString("grouping", "day");
    session_group_menu_->AddItem(new BMenuItem( B_TRANSLATE("Day") , day_msg));
    BMessage* proj_msg = new BMessage(MSG_SESSION_GROUP);
    proj_msg->AddString("grouping", "project");
    session_group_menu_->AddItem(new BMenuItem( B_TRANSLATE("Project") , proj_msg));
    session_group_menu_->SetRadioMode(true);
    session_group_menu_->ItemAt(1)->SetMarked(true);
    session_group_menu_->SetTargetForItems(be_app);
    session_group_field_ = new BMenuField("session_group_field", B_TRANSLATE("Group:") ,
        session_group_menu_, true);
    session_group_field_->ShowPopUpMarker();
    // Use the bar's content width; any narrower ellipsizes the selected label.
    auto* group_bar = session_group_field_->MenuBar();
    group_bar->SetExplicitMinSize(BSize(group_bar->MaxSize().width, B_SIZE_UNSET));
    session_group_field_->SetExplicitMaxSize(BSize(
        session_group_field_->PreferredSize().width, B_SIZE_UNSET));
    session_group_menu_->ItemAt(0)->SetMarked(true);

    // ---- ChatView ----
    chat_view_ = new ChatView("chat_view");
    chat_view_->SetBaseDirectory(project_dir_);
    // Engine already exists (created before MainWindow) — apply the persisted
    // thinking-display preference so the initial view matches the config.
    _ApplyThinkingDisplay();

    // ---- Input area ----
    input_view_ = new InputTextView("input_view");
    BScrollView* input_scroll = new BScrollView("input_scroll", input_view_,
                                                0, false, true, B_FANCY_BORDER);

    send_btn_ = new BButton("send", B_TRANSLATE("Send \xe2\x96\xb6") , new BMessage(MSG_SUBMIT_PROMPT));
    send_btn_->MakeDefault(false);

    attach_btn_ = new BButton("attach", B_TRANSLATE("+") , new BMessage(MSG_ATTACH));

    // Chip container for staged attachments; embedded in the prompt label
    // row so chips never add or remove a row from the vertical layout.
    attach_row_ = new BGroupView(B_HORIZONTAL, B_USE_SMALL_SPACING);

    // ---- Status strip (engine state, token counts, context size) ----
    BFont status_font = haicode_gui::ScaledFont(11.0f / 12.0f);
    // Custom view: the state glyph may be astral-plane emoji, which
    // Haiku's render fallback chain draws as boxes even with noto_emoji
    // installed — those are drawn with a directly-loaded NotoEmoji font.
    status_strip_ = nullptr;
    strip_view_ = new haicode_gui::StatusStripView("status_strip",
                                                   status_font);
    status_glyphs_ = haicode_gui::ResolveStatusGlyphs(status_font);
    strip_view_->SetText((std::string("[BUILD] ") + status_glyphs_.idle
                          + " idle").c_str());
    strip_view_->SetGlyphRange(0, 0);

    // Compact button — sits immediately right of the status text on the left.
    compact_btn_ = new BButton("compact", B_TRANSLATE("Compact") ,
                               new BMessage(MSG_COMPACT_NOW));

    BGroupView* status_row = new BGroupView(B_HORIZONTAL, B_USE_SMALL_SPACING);
    BLayoutBuilder::Group<>(status_row)
        .Add(strip_view_)
        .Add(compact_btn_)
        .AddGlue()
    .End();

    // ---- Layout ----
    // Toolbar group
    BGroupView* toolbar_group = new BGroupView(B_HORIZONTAL, B_USE_SMALL_SPACING);
    BLayoutBuilder::Group<>(toolbar_group)
        .Add(new_session_btn_)
        // Weight 0: a BGroupView has an unlimited max width, so with default
        // weight it would absorb the toolbar's surplus space and push the
        // Provider:/Model: fields right. Keep it at its natural (or pinned)
        // width like the buttons.
        .Add(dir_slot_, 0.f)
        .Add(provider_field_)
        .Add(model_field_)
        .Add(interrupt_btn_)
        .AddGlue()
    .End();

    // Input group (selectors above attach "+" and Send, beside the text box)
    BGroupView* left_controls = new BGroupView(B_VERTICAL, B_USE_SMALL_SPACING);
    BLayoutBuilder::Group<>(left_controls)
        .Add(mode_field_)
        .Add(attach_btn_)
    .End();
    BGroupView* right_controls = new BGroupView(B_VERTICAL, B_USE_SMALL_SPACING);
    BLayoutBuilder::Group<>(right_controls)
        .Add(inf_effort_field_)
        .Add(send_btn_)
    .End();
    float input_height = std::max(left_controls->PreferredSize().height,
                                  right_controls->PreferredSize().height);
    input_scroll->SetExplicitMinSize(BSize(B_SIZE_UNSET, input_height));
    input_scroll->SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, input_height));

    BGroupView* input_group = new BGroupView(B_HORIZONTAL, B_USE_SMALL_SPACING);
    BLayoutBuilder::Group<>(input_group)
        .Add(left_controls, 0.f)
        .Add(input_scroll)
        .Add(right_controls, 0.f)
    .End();

    auto* transcript_label = new BStringView("transcript_label", B_TRANSLATE("Conversation") );
    auto* prompt_label     = new BStringView("prompt_label", B_TRANSLATE("Prompt") );
    transcript_label->SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, B_SIZE_UNSET));
    prompt_label->SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, B_SIZE_UNSET));

    // Todos list widgets (populated into the Todos tab below).
    todos_header_ = new BStringView("todos_header", B_TRANSLATE("Todos") );
    todos_header_->SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, B_SIZE_UNSET));
    todos_list_   = new BListView("todos_list", B_SINGLE_SELECTION_LIST);
    todos_scroll_ = new BScrollView("todos_scroll", todos_list_,
                                    0, false, true, B_FANCY_BORDER);

    // ---- Left-hand tabbed panel: Sessions / Inference / Todos ----
    side_tabs_ = new BTabView("side_tabs", B_WIDTH_FROM_WIDEST);

    // Sessions tab
    auto* sessions_tab_view = new BView("sessions_tab", B_SUPPORTS_LAYOUT);
    {
        BLayoutBuilder::Group<>(sessions_tab_view, B_VERTICAL, B_USE_SMALL_SPACING)
            .SetInsets(B_USE_SMALL_INSETS)
            .AddGroup(B_HORIZONTAL, B_USE_SMALL_SPACING)
                .Add(session_search_)
                .Add(session_group_field_)
            .End()
            .Add(session_scroll_)
        .End();
        session_search_->SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, B_SIZE_UNSET));
    }

    // Inference tab — per-session model/agentic controls.
    inf_max_tokens_  = new BTextControl("max_tokens", B_TRANSLATE("Max tokens:") , "", nullptr);
    inf_temperature_ = new BTextControl("temperature", B_TRANSLATE("Temperature:") , "", nullptr);
    inf_top_p_       = new BTextControl("top_p", B_TRANSLATE("Top p:") , "", nullptr);
    inf_max_steps_   = new BTextControl("max_steps", B_TRANSLATE("Max steps:") , "", nullptr);
    for (auto* field : {inf_max_tokens_, inf_temperature_, inf_top_p_, inf_max_steps_})
        field->SetModificationMessage(new BMessage(MSG_INFERENCE_CHANGED));

    inf_apply_btn_ = new BButton("inf_apply", B_TRANSLATE("Apply") ,
                                 new BMessage(MSG_APPLY_INFERENCE));
    inf_apply_btn_->SetEnabled(false);

    auto* inf_tab_view = new BView("inference_tab", B_SUPPORTS_LAYOUT);
    BLayoutBuilder::Group<>(inf_tab_view, B_VERTICAL, B_USE_SMALL_SPACING)
        .SetInsets(B_USE_SMALL_INSETS)
        .Add(inf_max_tokens_)
        .Add(inf_temperature_)
        .Add(inf_top_p_)
        .Add(inf_max_steps_)
        .Add(inf_apply_btn_)
        .AddGlue()
    .End();

    // Todos tab
    auto* todos_tab_view = new BView("todos_tab", B_SUPPORTS_LAYOUT);
    BLayoutBuilder::Group<>(todos_tab_view, B_VERTICAL, B_USE_SMALL_SPACING)
        .SetInsets(B_USE_SMALL_INSETS)
        .Add(todos_header_)
        .Add(todos_scroll_)
    .End();

    // Skills tab — BListView rows "[ ] name"/"[x] name" (Todos pattern).
    // Row selection toggles the skill for the active session.
    skills_header_ = new BStringView("skills_header", B_TRANSLATE("Skills") );
    skills_header_->SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, B_SIZE_UNSET));
    skills_list_   = new SkillsListView();
    skills_scroll_ = new BScrollView("skills_scroll", skills_list_,
                                     0, false, true, B_FANCY_BORDER);
    auto* skills_tab_view = new BView("skills_tab", B_SUPPORTS_LAYOUT);
    BLayoutBuilder::Group<>(skills_tab_view, B_VERTICAL, B_USE_SMALL_SPACING)
        .SetInsets(B_USE_SMALL_INSETS)
        .Add(skills_header_)
        .Add(skills_scroll_)
    .End();

    side_tabs_->AddTab(sessions_tab_view, new BTab());
    side_tabs_->AddTab(inf_tab_view, new BTab());
    side_tabs_->AddTab(todos_tab_view, new BTab());
    side_tabs_->AddTab(skills_tab_view, new BTab());
    side_tabs_->TabAt(0)->SetLabel(B_TRANSLATE("Sessions"));
    side_tabs_->TabAt(1)->SetLabel(B_TRANSLATE("Inference"));
    side_tabs_->TabAt(2)->SetLabel(B_TRANSLATE("Todos"));
    side_tabs_->TabAt(3)->SetLabel(B_TRANSLATE("Skills"));

    // Group wrapping the tab view so we can enforce a minimum width on the
    // left column (replacing the old sessions_group split child).
    auto* side_panel = new BGroupView(B_VERTICAL, 0);
    BLayoutBuilder::Group<>(side_panel)
        .Add(side_tabs_)
    .End();
    // Wide enough for all four B_WIDTH_FROM_WIDEST tab labels (Sessions /
    // Inference / Todos / Skills) and no wider: measured strip 296px + 11px
    // left inset + ~6px right inset = 313. BTabView cannot scroll its tabs.
    side_panel->SetExplicitMinSize(BSize(315, B_SIZE_UNSET));
    side_panel->SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, B_SIZE_UNSET));

    // Menu bar sits at the top; content area below with window insets.
    BLayoutBuilder::Group<>(this, B_VERTICAL, 0)
        .Add(menu_bar_)
        .AddGroup(B_HORIZONTAL, 0)
            .SetInsets(B_USE_WINDOW_INSETS)
            .AddSplit(B_HORIZONTAL, B_USE_HALF_ITEM_SPACING)
                .Add(side_panel, 0.20f)
                .AddGroup(B_VERTICAL, B_USE_SMALL_SPACING, 0.60f)
                    .Add(toolbar_group)
                    .Add(status_row)
                    .Add(transcript_label)
                    .Add(chat_view_->ScrollContainer())
                    .AddGroup(B_HORIZONTAL, B_USE_SMALL_SPACING)
                        .Add(prompt_label)
                        .Add(attach_row_)
                        .AddGlue()
                        .Add(perm_field_)
                    .End()
                    .Add(input_group)
                .End()
            .End()
        .End()
    .End();

    // Todos tab hidden (no badge) until todos arrive; selected on demand.


    // Populate session list and open/create initial session.
    if (start_new_session) {
        _NewSession();
    } else {
        _RefreshSessionList();
        auto* list = static_cast<SessionListView*>(session_list_);
        int32 row = -1;
        if (project_from_command_line) {
            // A folder named on the command line wins over Resume: reopen
            // the last session if it is in that folder, else that folder's
            // newest session, else start a new one there. Resuming a session
            // from another project would silently replace the folder.
            std::string wanted;
            for (const auto& si : list->Sessions()) {
                if (!same_directory(si.directory, project_dir_)) continue;
                if (si.id == last_session_id) { wanted = si.id; break; }
                if (wanted.empty()) wanted = si.id;  // newest first
            }
            if (!wanted.empty())
                row = list->IndexOfSession(wanted);
        } else {
            row = last_session_id.empty() ? -1 : list->IndexOfSession(last_session_id);
            if (row < 0 && !list->Sessions().empty())
                row = list->IndexOfSession(list->Sessions().front().id);
        }
        if (row >= 0)
            _SwitchToSession(row);
        else
            _NewSession();
    }

}

bool
MainWindow::QuitRequested()
{
    // Warn before quitting with live sessions: quitting interrupts their
    // in-flight runs. Cancel (default, Escape) aborts the quit.
    if (engine_) {
        auto running = engine_->running_sessions();
        if (!running.empty()) {
            BString text;
            text << running.size() << " session(s) are still running — "
                    "interrupt and quit?";
            BAlert* alert = new BAlert( B_TRANSLATE("Quit while sessions run") ,
                                       text.String(), B_TRANSLATE("Cancel") , B_TRANSLATE("Interrupt and quit") , nullptr,
                                       B_WIDTH_AS_USUAL, B_WARNING_ALERT);
            if (alert->Go() == 0)
                return false;
        }
    }
    // Stop the caps worker before the window goes: it posts through a
    // messenger that would otherwise target a deleted looper.
    {
        std::lock_guard<std::mutex> lock(caps_worker_mu_);
        if (caps_worker_.joinable()) caps_worker_.join();
    }
    BMessage save_frame(MSG_SAVE_FRAME);
    save_frame.AddRect("frame", Frame());
    be_app->PostMessage(&save_frame);
    delete dir_panel_;
    dir_panel_ = nullptr;
    delete attach_panel_;
    attach_panel_ = nullptr;
    delete chat_view_;
    chat_view_ = nullptr;
    be_app->PostMessage(B_QUIT_REQUESTED);
    return true;
}

void
MainWindow::RebuildProviderMenu(const std::map<std::string, haicode::ProviderConfig>& providers)
{
    std::vector<SnapshotMenu::Entry> entries;
    int32 selected = -1;
    for (const auto& [id, p] : providers) {
        std::string type = p.type.empty()
            ? (id == "anthropic" ? "anthropic"
              : id == "chatgpt" ? "chatgpt" : "openai") : p.type;
        bool enabled = type != "chatgpt" || haicode::codex_auth_signed_in();
        BMessage message(MSG_FETCH_MODELS);
        message.AddString("provider_id", id.c_str());
        entries.push_back({id + (enabled ? "" : " (sign in via Settings)"),
                           message, enabled, true});
        if (enabled && id == default_provider_)
            selected = entries.size() - 1;
    }
    if (selected < 0) {
        for (size_t i = 0; i < entries.size(); ++i) {
            if (entries[i].enabled) {
                selected = i;
                const char* id = nullptr;
                entries[i].message.FindString("provider_id", &id);
                default_provider_ = id;
                break;
            }
        }
    }
    if (entries.empty()) {
        entries.push_back(SnapshotMenu::Placeholder("(none configured)"));
        selected = 0;
    }
    provider_menu_->Publish(std::move(entries), selected, "", BMessenger(this));
    provider_menu_->UpdateLabel(provider_field_);
}

void
MainWindow::SelectProvider(const std::string& provider_id)
{
    if (provider_menu_->Select("provider_id", provider_id)) {
        default_provider_ = provider_id;
        provider_menu_->UpdateLabel(provider_field_);
    }
}

void
MainWindow::TrackTextClick(BTextView* view)
{
    edit_target_ = view;
}

BTextView*
MainWindow::_EditTarget(bool select_all) const
{
    auto* view = edit_target_ ? edit_target_
                              : dynamic_cast<BTextView*>(CurrentFocus());
    if (select_all && (!view || view->TextLength() == 0) && chat_view_)
        return chat_view_->TextView();
    return view;
}

void
MainWindow::MessageReceived(BMessage* msg)
{
    switch (msg->what) {
        case MSG_SUBMIT_PROMPT:
            _SubmitPrompt();
            break;
        case MSG_INTERRUPT:
            if (engine_ && !active_session_id_.empty() && interrupt_btn_->IsEnabled()) {
                interrupt_btn_->SetEnabled(false);
                engine_->interrupt(active_session_id_);
            }
            break;
        case MSG_COMPACT_NOW:
            _HandleCompactNow();
            break;
        case MSG_NEW_SESSION:
            _NewSession();
            break;
        case MSG_OFFLINE_MODE:
            haicode::set_offline_mode(!haicode::offline_mode());
            offline_item_->SetMarked(haicode::offline_mode());
            break;
        case MSG_CHOOSE_DIR: {
            if (!dir_panel_) {
                dir_panel_ = new BFilePanel(B_OPEN_PANEL, new BMessenger(this),
                                            nullptr, B_DIRECTORY_NODE, false);
                dir_panel_->SetButtonLabel(B_DEFAULT_BUTTON, B_TRANSLATE("Select"));
                dir_panel_->Window()->SetTitle(B_TRANSLATE("Select Working Directory"));
            }
            if (!dir_panel_->IsShowing()) {
                BEntry entry(project_dir_.c_str());
                entry_ref ref;
                if (entry.GetRef(&ref) == B_OK)
                    dir_panel_->SetPanelDirectory(&ref);
                BMessage picked(B_REFS_RECEIVED);
                picked.AddString("session_id", active_session_id_.c_str());
                dir_panel_->SetMessage(&picked);
            }
            dir_panel_->Show();
            break;
        }
        case MSG_ATTACH:
            _OpenAttachPanel();
            break;
        case MSG_ATTACH_REFS:
            _HandleAttachRefs(msg);
            break;
        case MSG_REMOVE_ATTACHMENT: {
            int32 idx = -1;
            if (msg->FindInt32("index", &idx) == B_OK && idx >= 0
                    && idx < (int32)pending_attachments_.size()) {
                pending_attachments_.erase(pending_attachments_.begin() + idx);
                _RebuildAttachRow();
            }
            break;
        }
        case B_REFS_RECEIVED: {
            entry_ref ref;
            if (msg->FindRef("refs", &ref) == B_OK) {
                BEntry entry(&ref, true);
                BPath path;
                if (entry.GetPath(&path) == B_OK && entry.IsDirectory()) {
                    const char* sid = active_session_id_.c_str();
                    msg->FindString("session_id", &sid);
                    BMessage propose(MSG_DIR_PROPOSED);
                    propose.AddString("path", path.Path());
                    propose.AddString("session_id", sid);
                    be_app->PostMessage(&propose);
                }
            }
            break;
        }
        case MSG_DIR_APPLY:
            _ApplyDirectory(*msg);
            break;
        case MSG_SELECT_SESSION: {
            // Prefer the live selection: BListView's selection message may not
            // carry an index, and programmatic Select() echoes land here too.
            // An echo targets the already-active session — clicking the
            // selected item produces no notification — so skip it instead of
            // counting suppressions (a stale count swallowed real clicks).
            int32 idx = session_list_->CurrentSelection();
            if (idx < 0)
                msg->FindInt32("index", &idx);
            const std::string* sid = _SessionIdAt(idx);
            if (!sid || *sid == active_session_id_)
                break;
            _SelectSession(static_cast<int>(idx));
            break;
        }
        case MSG_DELETE_SESSION: {
            const char* id = nullptr;
            if (msg->FindString("session_id", &id) != B_OK || !id || !*id)
                break;
            std::string sid(id);
            auto si = store_.get(sid);
            if (!si) break;
            std::string title = !si->title.empty() ? si->title
                : (sid.size() > 8 ? sid.substr(sid.size() - 8) : sid);
            bool running = engine_ && engine_->is_running(sid);
            BString text;
            text << "Delete session \"" << title.c_str() << "\"?\n\n";
            if (running)
                text << "It is still running and will be interrupted.\n\n";
            text << "The conversation, todos, and history are removed "
                    "permanently.";
            // Cancel is the safe choice (default + Escape).
            BAlert* alert = new BAlert( B_TRANSLATE("Delete session") , text.String(), B_TRANSLATE("Cancel") , B_TRANSLATE("Delete") , nullptr,
                                       B_WIDTH_AS_USUAL, B_WARNING_ALERT);
            alert->SetDefaultButton(alert->ButtonAt(0));
            alert->SetShortcut(0, B_ESCAPE);
            if (alert->Go() != 1)
                break;
            BMessage go(MSG_DELETE_SESSION_CONFIRMED);
            go.AddString("session_id", sid.c_str());
            be_app->PostMessage(&go);
            break;
        }
        case MSG_SESSION_DELETED:
            _HandleSessionDeleted(msg);
            break;
        case MSG_CLEANUP_REQUEST:
            _HandleCleanupRequest(msg);
            break;
        case MSG_EXPORT_SESSION:
            _HandleExportRequest();
            break;
        case MSG_EXPORT_SAVE:
            _HandleExportSave(msg);
            break;
        case MSG_EXPORT_DONE:
            _HandleExportDone(msg);
            break;
        case MSG_SESSIONS_DELETED:
            _HandleSessionsDeleted(msg);
            break;
        case MSG_TEXT_DELTA:
            _HandleTextDelta(msg);
            break;
        case MSG_REASONING_DELTA:
            _HandleReasoningDelta(msg);
            break;
        case MSG_TOOL_CALLED:
            _HandleToolCalled(msg);
            break;
        case MSG_TOOL_RESULT:
            _HandleToolResult(msg);
            break;
        case MSG_STEP_STARTED:
            _HandleStepStarted(msg);
            break;
        case MSG_PROMPT_STARTED:
            _HandlePromptStarted(msg);
            break;
        case MSG_PROMPT_QUEUED:
            _HandlePromptQueued(msg);
            break;
        case MSG_TURN_ENDED:
            _HandleTurnEnded();
            break;
        case MSG_STEP_ENDED:
            _HandleStepEnded(msg);
            break;
        case MSG_COST_UPDATED:
            _HandleCostUpdated(msg);
            break;
        case MSG_COST_PROGRESS:
            _HandleCostProgress(msg);
            break;
        case MSG_STEP_FAILED:
            _HandleStepFailed(msg);
            break;
        case MSG_INTERRUPTED:
            _HandleInterrupted(msg);
            break;
        case MSG_PERMISSION_REQ:
            _HandlePermissionReq(msg);
            break;
        case MSG_PLAN_PROPOSED:
            _HandlePlanProposed(msg);
            break;
        case MSG_TODOS_UPDATED:
            _HandleTodosUpdated(msg);
            break;
        case MSG_BUILD_HOOK_START:
            _HandleBuildHookStart(msg);
            break;
        case MSG_BUILD_HOOK:
            _HandleBuildHookResult(msg);
            break;
        case MSG_COMPACTION:
            _HandleCompaction(msg);
            break;
        case MSG_SESSION_RENAMED: {
            _RefreshSessionList();
            // MakeEmpty() cleared the highlight; restore it for the active
            // session. The resulting Select() echo is skipped by the equality
            // check in MSG_SELECT_SESSION.
            for (int i = 0; i < (int)session_ids_.size(); ++i) {
                if (session_ids_[i] == active_session_id_) {
                    session_list_->Select(i);
                    break;
                }
            }
            break;
        }
        case MSG_SESSION_SEARCH:
            _HandleSessionSearch();
            break;
        case MSG_SESSION_GROUP_CHANGED: {
            const char* grouping = nullptr;
            if (msg->FindString("grouping", &grouping) == B_OK && grouping)
                _ApplySessionGrouping(grouping);
            break;
        }
        case MSG_PLAN_DECISION:
            _HandlePlanDecision(msg);
            break;
        case MSG_ASK_USER_REQ:
            _HandleAskUserReq(msg);
            break;
        case MSG_ASK_USER_REPLY:
            _HandleAskUserReply(msg);
            break;
        case MSG_SKILL_TOGGLED: {
            // A skills-list row was clicked: toggle that skill for the
            // active session, persist, and redraw the row marks. Selection
            // is read live (the message may not carry an index — same
            // pattern as MSG_SELECT_SESSION).
            if (!skills_list_ || active_session_id_.empty()) break;
            int32 idx = skills_list_->CurrentSelection();
            if (msg->FindInt32("index", &idx) != B_OK)
                idx = skills_list_->CurrentSelection();
            if (idx < 0 || idx >= (int32)skill_ids_.size()) break;
            skill_enabled_[idx] = !skill_enabled_[idx];
            std::vector<std::string> enabled;
            int on = 0;
            for (size_t i = 0; i < skill_ids_.size(); ++i) {
                if (skill_enabled_[i]) {
                    enabled.push_back(skill_ids_[i]);
                    ++on;
                }
            }
            store_.update_skills(active_session_id_, enabled);
            // Redraw marks without rebuilding (keeps selection).
            for (size_t i = 0; i < skill_ids_.size(); ++i) {
                if (auto* item = dynamic_cast<BStringItem*>(
                        skills_list_->ItemAt(i))) {
                    const char* mark = skill_enabled_[i] ? "[x]" : "[ ]";
                    item->SetText((std::string(mark) + " "
                                   + skill_names_[i]).c_str());
                }
            }
            skills_list_->Invalidate();
            char hdr[48];
            snprintf(hdr, sizeof(hdr), "Skills (%d/%zu on)", on,
                     skill_ids_.size());
            if (skills_header_) skills_header_->SetText(hdr);
            break;
        }
        case MSG_MODE_SELECTED: {
            // Mode menu item; radio mode has already marked the item, so a
            // cancelled confirmation must re-mark the engine's actual mode.
            BString mode;
            if (msg->FindString("mode", &mode) == B_OK) {
                haicode::SessionMode next =
                    (mode == "plan") ? haicode::SessionMode::Plan
                  : (mode == "chat") ? haicode::SessionMode::Chat
                                     : haicode::SessionMode::Build;
                _SetMode(next);
            }
            break;
        }
        case MSG_APPLY_INFERENCE:
            _ApplyInference();
            break;
        case MSG_INFERENCE_CHANGED:
            _UpdateInferenceDirty();
            break;
        case MSG_REASONING_SELECTED:
            if (!active_session_id_.empty() && engine_) {
                auto p = _LoadInference();
                p.reasoning_effort = _SelectedReasoningEffort();
                engine_->update_inference(active_session_id_, p);
            }
            break;
        case MSG_SETTINGS_SAVED:
            // Config was pushed live — refresh the context meter
            // and the skills list (default skills may have changed).
            _UpdateMaxContext();
            _RefreshSkills();
            _ApplyThinkingDisplay();
            break;
        case MSG_COPY_FOCUS:
        case MSG_SELECT_FOCUS:
            if (auto* view = _EditTarget(msg->what == MSG_SELECT_FOCUS)) {
                if (msg->what == MSG_COPY_FOCUS) view->Copy(be_clipboard);
                else view->SelectAll();
            }
            break;
        case MSG_SHOW_SETTINGS:
            be_app->PostMessage(msg);
            break;
        case MSG_SHOW_PERMISSIONS:
        case MSG_SHOW_MODEL_DB:
            be_app->PostMessage(msg);
            break;
        case MSG_MODEL_DB_CHANGED:
            // Model Database edit applied live to the engine: re-resolve the
            // context meter (window entries) for the selected model.
            _UpdateMaxContext();
            break;
        case MSG_PERM_PRESET: {
            // Quick preset picked in the prompt-row dropdown. Translate to
            // the same flag transitions be_app already handles; be_app's
            // MSG_PERM_STATUS echo re-marks the menu. Cancelling the
            // confirmation posts nothing, so the mark stays put.
            const char* preset = nullptr;
            if (msg->FindString("preset", &preset) != B_OK || !preset) break;
            std::string p = preset;
            // Mode guard: write presets are Build-only. Items are rebuilt
            // per mode, but perm_mode_ updates asynchronously — a stale menu
            // selection must not arm a dormant flag.
            if (p != "standard" && perm_mode_ != haicode::SessionMode::Build) {
                be_app->PostMessage(MSG_PERM_SYNC);
                break;
            }
            bool auto_w = (p == "auto-write"), yolo = (p == "unrestricted");
            if (yolo) {
                BAlert* confirm = new BAlert( B_TRANSLATE("YOLO") ,
                    "Allow every tool call in this session without asking?\n"
                    "This is not a sandbox: mode and offline restrictions "
                    "still apply, and file writes, shell commands, and "
                    "network access will all run unprompted.", B_TRANSLATE("Cancel") , B_TRANSLATE("Enable") , nullptr, B_WIDTH_AS_USUAL,
                    B_WARNING_ALERT);
                confirm->SetShortcut(0, B_ESCAPE);
                if (confirm->Go() == 0) break;
            }
            _PostPermFlag(MSG_AUTO_ALLOW_EDITS, auto_w);
            _PostPermFlag(MSG_YOLO, yolo);
            break;
        }
        case MSG_PERM_TOGGLE_READ: {
            // Non-radio menus don't toggle marks on selection: flip it here,
            // send the new value; be_app's echo confirms the final state.
            // Live in Build and Plan (outside-project reads gate and prompt
            // in both); Chat has no read tool, and YOLO subsumes the grant.
            if (perm_mode_ == haicode::SessionMode::Chat
                    || perm_preset_ == "unrestricted") {
                be_app->PostMessage(MSG_PERM_SYNC);
                break;
            }
            perm_read_on_ = !perm_read_on_;
            if (perm_read_item_) perm_read_item_->SetMarked(perm_read_on_);
            _PostPermFlag(MSG_READ_EVERYWHERE, perm_read_on_);
            break;
        }
        case MSG_FETCH_MODELS: {
            // Provider changed (or initial fetch from be_app/HaiCodeApp).
            // The provider id is carried on the clicked item's message, not
            // inferred from its label. For messages from outside the menu
            // (settings save, startup), provider_id may be attached directly.
            std::string pid = default_provider_;
            if (provider_menu_->HasRevision(*msg)) {
                if (!provider_menu_->Accept(*msg, "provider_id", pid))
                    break;
            } else {
                const char* value = nullptr;
                if (msg->FindString("provider_id", &value) == B_OK)
                    pid = value;
            }
            // Re-mark the provider dropdown too: external fetches (settings
            // save, startup) don't go through the menu's radio selection, so
            // without this the label would keep showing the old provider.
            SelectProvider(pid);
            // Refresh the context meter now rather than waiting for
            // MSG_MODELS_LOADED — the provider changed, so the old model's
            // window is already wrong for the next prompt.
            _UpdateMaxContext();
            _ApplyProviderModelToActiveSession();
            _PersistProviderModel();
            _FetchModels();
            break;
        }
        case MSG_MODEL_SELECTED: {
            // User clicked a model menu item. default_model_ is the single
            // source of truth — _NewSession/_UpdateMaxContext read it instead
            // of querying the menu, so we just sync it here.
            std::string model;
            if (model_menu_->Accept(*msg, "model_id", model)) {
                default_model_ = model;
                model_menu_->Select("model_id", model);
                model_menu_->UpdateLabel(model_field_);
                _ApplyProviderModelToActiveSession();
                _UpdateMaxContext();
                _PersistProviderModel();
            }
            break;
        }
        case MSG_MODEL_CONTEXT: {
            // Async context-discovery reply (from _UpdateMaxContext's
            // detached thread). Drop stale replies — the user may have
            // switched model or provider while the fetch was in flight.
            const char* pid = nullptr;
            const char* mid = nullptr;
            int32 ctx = 0;
            if (msg->FindString("provider_id", &pid) != B_OK
                    || msg->FindString("model_id", &mid) != B_OK
                    || msg->FindInt32("context", &ctx) != B_OK)
                break;
            if (!pid || !mid || std::string(pid) != default_provider_
                         || std::string(mid) != default_model_
                         || !engine_)
                break;
            // A winning user entry outranks discovery (get_context_window
            // tier 1).
            if (haicode::user_context_window(
                    default_model_, engine_->model_overrides()->contexts) > 0)
                break;
            if (ctx > 0) {
                max_context_ = ctx;
                _UpdateStatusStrip();
            }
            break;
        }
        case MSG_MODEL_CAPS: {
            // Capability-discovery reply (from _DiscoverModelCaps's
            // worker). A reply from before the latest switch, or for a
            // selection that has since changed, is dropped.
            int32 gen = 0;
            const char* pid = nullptr;
            const char* mid = nullptr;
            if (msg->FindInt32("generation", &gen) != B_OK
                    || msg->FindString("provider_id", &pid) != B_OK
                    || msg->FindString("model_id", &mid) != B_OK
                    || !pid || !mid)
                break;
            if (static_cast<uint32>(gen) != caps_generation_.load()
                    || std::string(pid) != default_provider_
                    || std::string(mid) != default_model_
                    || !engine_)
                break;

            haicode::ModelCapabilities caps;
            int32 v = -1, t = -1, th = -1;
            bool reported = false;
            if (msg->FindInt32("vision", &v) == B_OK) caps.vision = v;
            if (msg->FindInt32("supports_tools", &t) == B_OK) caps.supports_tools = t;
            if (msg->FindInt32("supports_thinking", &th) == B_OK) caps.supports_thinking = th;
            msg->FindBool("effort_reported", &reported);
            caps.effort_levels_reported = reported;
            const char* lvl = nullptr;
            for (int32 i = 0; msg->FindString("effort_level", i, &lvl) == B_OK; ++i)
                if (lvl) caps.effort_levels.push_back(lvl);
            model_caps_ = caps;
            _RefreshEffortMenu();
            // Vision has no persistent affordance to refresh: the attach
            // path re-checks _VisionAvailable() per file, and the engine's
            // screenshot gate peeks the provider cache at every step.
            break;
        }
        case MSG_MODEL_REFRESH: {
            // Model dropdown clicked while the last load failed — re-fetch.
            // The flag gate lives here so ModelMenuField stays stateless.
            if (models_load_failed_)
                _FetchModels();
            break;
        }
        case MSG_MODELS_LOADED: {
            // Discard results from a provider that is no longer selected.
            // Without this check, a stale fetch (e.g. Anthropic completing
            // after the user switched to OpenAI) overwrites default_model_
            // and patches the active session with the wrong provider's model.
            {
                const char* loaded_pid = nullptr;
                if (msg->FindString("provider_id", &loaded_pid) == B_OK
                        && loaded_pid && loaded_pid != default_provider_) {
                    break;
                }
            }

            // Repopulate model dropdown with server-provided list.
            // default_model_ is preserved across the repopulation: if the
            // freshly fetched list still contains it, we re-mark it; otherwise
            // we fall back to the first available model and update
            // default_model_ to match.
            // A completed load (even an empty one) is not a failure — only the
            // explicit error branch below re-arms the click-to-retry flag.
            bool restore_selection = false;
            msg->FindBool("restore_selection", &restore_selection);
            models_load_failed_ = false;
            std::vector<SnapshotMenu::Entry> entries;
            int32 selected = 0;
            bool model_found = false;
            const char* model = nullptr;
            for (int32 i = 0; msg->FindString("model", i, &model) == B_OK; ++i) {
                BMessage selection(MSG_MODEL_SELECTED);
                selection.AddString("model_id", model);
                entries.push_back({short_model_label(model), selection});
                if (default_model_ == model) {
                    selected = entries.size() - 1;
                    model_found = true;
                }
            }
            if (restore_selection && !model_found && !default_model_.empty()) {
                selected = entries.size();
                entries.push_back(SnapshotMenu::Placeholder(short_model_label(default_model_)));
            }
            if (entries.empty()) {
                std::string label = "(none available)";
                const char* error = nullptr;
                if (msg->FindString("error", &error) == B_OK && error && *error) {
                    label = std::string("(fetch failed: ") + error + ")";
                    models_load_failed_ = true;
                }
                entries.push_back(SnapshotMenu::Placeholder(label));
            } else if (!restore_selection) {
                entries[selected].message.FindString("model_id", &model);
                default_model_ = model;
            }
            model_menu_->Publish(std::move(entries), selected,
                                 default_provider_, BMessenger(this));
            model_menu_->UpdateLabel(model_field_);
            _UpdateMaxContext();
            // Restoration is read-only, even if the stored model is no longer listed.
            if (!restore_selection) {
                _ApplyProviderModelToActiveSession();
                _PersistProviderModel();
            }
            break;
        }
        case MSG_PERMISSION_WINDOW_CLOSED:
            _HandlePermissionWindowClosed(msg);
            // A resolution changed pending counts; refresh status + badges.
            be_app->PostMessage(MSG_PERM_SYNC);
            break;
        case MSG_PERM_STATUS:
            _HandlePermStatus(msg);
            break;
        default:
            BWindow::MessageReceived(msg);
            break;
    }
}

void
MainWindow::_RefreshSessionList()
{
    // Uncapped: the sidebar groups and scrolls instead of truncating, so
    // every stored session is reachable. Section headers are emitted by
    // the view from the current grouping.
    haicode::SessionStore::SessionQuery all;
    static_cast<SessionListView*>(session_list_)->ReplaceItems(
        store_.list_matching(all));
    _SyncSessionIdVectors();
    _RefreshSessionBadges();
}

// Rebuild session_ids_/session_labels_ parallel to the VIEW's items, so a
// view index (CurrentSelection, a message's "index") indexes them directly.
// Section headers occupy their slot with an EMPTY id, so handlers can tell
// "header" from "session" with one _SessionIdAt(idx) call that returns
// nullptr for headers and out-of-range.
void
MainWindow::_SyncSessionIdVectors()
{
    session_ids_.clear();
    session_labels_.clear();
    auto* list = static_cast<SessionListView*>(session_list_);
    for (int32 i = 0; i < list->CountItems(); ++i) {
        auto* item = dynamic_cast<SessionListItem*>(list->ItemAt(i));
        session_ids_.push_back(item ? item->SessionId() : std::string());
        session_labels_.push_back(item ? item->Text() : std::string());
    }
}

// Session id for a view index, or nullptr for a section header / no
// selection / stale index. The one sanctioned view-index -> id mapping.
const std::string*
MainWindow::_SessionIdAt(int32 idx) const
{
    if (idx < 0 || idx >= (int32)session_ids_.size()) return nullptr;
    const std::string& sid = session_ids_[size_t(idx)];
    return sid.empty() ? nullptr : &sid;
}

// Refresh view-index mappings in the same looper turn as a background rebuild.
void
MainWindow::_OnSessionListReordered()
{
    if (session_ids_.empty()) return;
    _SyncSessionIdVectors();
    _RefreshSessionBadges();
}

void
MainWindow::_HandleSessionSearch()
{
    const char* text = session_search_->Text();
    auto* list = static_cast<SessionListView*>(session_list_);
    // Rebuild from the kept full set: filtering never re-queries the store,
    // so a keystroke is cheap even with hundreds of sessions.
    if (list->SetQuery(text ? text : ""))
        list->RebuildRows();
    _SyncSessionIdVectors();
    _RefreshSessionBadges();
}

void
MainWindow::_ApplySessionGrouping(const std::string& grouping)
{
    using G = SessionListView::Grouping;
    G next = grouping == "project" ? G::ByProject : G::ByDay;
    auto* list = static_cast<SessionListView*>(session_list_);
    if (list->GetGrouping() == next) return;
    list->SetGrouping(next);
    list->RebuildRows();
    _SyncSessionIdVectors();
    _RefreshSessionBadges();
    // Mirror the menu's mark to whatever be_app persisted (the menu posts to
    // be_app, so the window never toggles the mark itself).
    for (int32 i = 0; i < session_group_menu_->CountItems(); ++i) {
        BMenuItem* item = session_group_menu_->ItemAt(i);
        const char* v = nullptr;
        if (item && item->Message()
                && item->Message()->FindString("grouping", &v) == B_OK && v)
            item->SetMarked((next == G::ByProject) == (std::string(v) == "project"));
    }
}

void
MainWindow::_NewSession()
{
    // default_model_ / default_provider_ are the single sources of truth — kept
    // in sync with the dropdowns via MSG_MODEL_SELECTED / MSG_FETCH_MODELS /
    // MSG_MODELS_LOADED / _SelectSession. Reading FindMarked() here would race
    // with repopulation and menu-mark timing.
    std::string model = default_model_;
    std::string provider = default_provider_;
    auto chat = last_session_chat_;
    if (!active_session_id_.empty() && store_.get(active_session_id_))
        chat = engine_->get_mode(active_session_id_) == haicode::SessionMode::Chat;
    std::optional<haicode::SessionMode> initial_mode;
    if (chat.has_value()) {
        // The new session's default mode comes from the directory it is
        // created in, not from whichever project the app loaded last.
        std::string dm = engine_->config_for(project_dir_)->merged.default_mode;
        initial_mode = *chat ? haicode::SessionMode::Chat
            : dm == "build" ? haicode::SessionMode::Build
                           : haicode::SessionMode::Plan;
    }
    std::string sid = engine_->create_session(project_dir_, "", model, provider, initial_mode);
    if (sid.empty()) return;
    _SaveActiveDraft();
    active_session_id_ = sid;
    if (relay_) relay_->set_active_session(sid);
    stream_step_id_.clear();
    loaded_row_gen_ = 0;
    stream_text_floor_ = 0;
    stream_reasoning_floor_ = 0;

    // Sync be_app's per-session permission flags to the new session
    BMessage notify(MSG_ACTIVE_SESSION);
    notify.AddString("session_id", sid.c_str());
    be_app->PostMessage(&notify);

    // Refresh list and select the new item. The Select() echo is skipped by
    // the active-session equality check in the MSG_SELECT_SESSION handler.
    _RefreshSessionList();
    for (int i = 0; i < (int)session_ids_.size(); ++i) {
        if (session_ids_[i] == sid) {
            session_list_->Select(i);
            break;
        }
    }

    chat_view_->Clear();
    rendered_checkpoint_ids_.clear();
    chat_view_->AppendSystem(B_TRANSLATE("New session started."));
    _RestoreDraft(sid);
    interrupt_btn_->SetEnabled(false);
    _RestoreSessionTotals(active_session_id_);
    engine_running_ = false;
    queued_prompts_ = 0;
    streaming_state_ = "idle";
    current_tool_name_.clear();
    build_call_id_.clear();
    _UpdateMaxContext();
    _RefreshModeButton();
    _RefreshTodosFromEngine();
    _RefreshSkills();
    _RestoreInference();
    _UpdateStatusStrip();
    if (input_view_->Window()) input_view_->MakeFocus(true);

    // Flag state lives in be_app (synced via MSG_ACTIVE_SESSION); the echo
    // re-marks the permission dropdown for the new session.
    be_app->PostMessage(MSG_PERM_SYNC);
}

void
MainWindow::_SelectSession(int idx)
{
    const std::string* sid = _SessionIdAt(idx);
    if (!sid) return;
    // Already active: nothing to reload, and any residual programmatic
    // Select() echo becomes a cheap no-op.
    if (*sid == active_session_id_) return;

    _SaveActiveDraft();
    active_session_id_ = *sid;

    // Sync be_app's per-session permission flags (the event relay itself is
    // switched by _LoadHistory, right before the transcript load)
    BMessage notify(MSG_ACTIVE_SESSION);
    notify.AddString("session_id", active_session_id_.c_str());
    be_app->PostMessage(&notify);

    // Sync toolbar to session's stored provider/model/directory
    auto si = store_.get(active_session_id_);
    if (si) {
        // Restore working directory
        if (!si->directory.empty()) {
            project_dir_ = si->directory;
            dir_btn_->SetLabel(dir_basename(project_dir_).c_str());
            chat_view_->SetBaseDirectory(project_dir_);
        }

        // Restore provider + model dropdowns
        std::string prev_provider = default_provider_;
        std::string provider_id, model_id;
        try {
            auto mj = nlohmann::json::parse(si->model_json);
            provider_id = mj.value("provider_id", "");
            model_id    = mj.value("id", "");
        } catch (...) {}

        if (!provider_id.empty())
            SelectProvider(provider_id);

        if (!model_id.empty()) {
            default_model_ = model_id;
            if (model_menu_->Select("model_id", model_id))
                model_menu_->UpdateLabel(model_field_);
            else {
                model_menu_->Publish({SnapshotMenu::Placeholder(short_model_label(model_id))},
                                     0, default_provider_, BMessenger(this));
                model_menu_->UpdateLabel(model_field_);
            }
        }

        if (!provider_id.empty() && provider_id != prev_provider) {
            // Cross-provider switch: the model dropdown still holds the
            // previous provider's list. Refetch so it matches the restored
            // provider; MSG_MODELS_LOADED re-marks this session's model if
            // present in the new list (default_model_ is preserved).
            BMessage fetch(MSG_FETCH_MODELS);
            fetch.AddString("provider_id", provider_id.c_str());
            fetch.AddBool("restore_selection", true);
            be_app->PostMessage(&fetch);
        }
    }

    chat_view_->Clear();
    _LoadHistory(active_session_id_);
    _RestoreDraft(active_session_id_);
    _RestoreSessionTotals(active_session_id_);
    // A background session may still be running its agentic loop. Restore the
    // running state so it can be watched and interrupted immediately instead
    // of waiting for the next step boundary.
    engine_running_ = engine_ && engine_->is_running(active_session_id_);
    queued_prompts_ = engine_
        ? static_cast<int>(engine_->queued_prompt_count(active_session_id_)) : 0;
    streaming_state_ = engine_running_ ? "thinking" : "idle";
    current_tool_name_.clear();
    build_call_id_.clear();
    _UpdateMaxContext();
    _RefreshModeButton();
    _RefreshTodosFromEngine();
    _RefreshSkills();
    _RestoreInference();
    _UpdateStatusStrip();
    if (input_view_->Window()) input_view_->MakeFocus(true);

    // Flag state lives in be_app (synced on MSG_ACTIVE_SESSION); the
    // permission dropdown just needs a refresh for the newly selected session.
    be_app->PostMessage(MSG_PERM_SYNC);
    _RefreshModeButton();
}

void
MainWindow::_SwitchToSession(int idx)
{
    _SelectSession(idx);
    // The Select() echo is skipped by the equality checks in the
    // MSG_SELECT_SESSION handler and _SelectSession.
    session_list_->Select(idx);
}

bool
MainWindow::_VisionAvailable()
{
    if (!engine_) return true;
    // Hold the pointer, never a reference into the temporary. Resolved from
    // the active session's directory so one project's fallback pair is never
    // borrowed for another project's session.
    auto cfg = engine_->config_for(project_dir_);
    const haicode::AppConfig& conf = cfg->merged;
    // Let the server's own report (llama.cpp /props) vouch for a local model
    // the static tables don't know. Peek only — this runs on the looper.
    const haicode::Provider* provider = nullptr;
    if (engine_->providers()) {
        auto p = engine_->providers()->get(default_provider_);
        if (p) provider = p.get();
    }
    if (haicode::model_supports_vision(default_model_,
                                       engine_->model_overrides()->vision,
                                       provider))
        return true;
    // Relaxed fallback gate mirroring the engine: an explicitly configured
    // fallback is trusted as long as its provider is registered (no
    // prefix-table check — local vision models aren't in the table).
    if (!conf.vision_fallback_model.empty()) {
        std::string fpid = conf.vision_fallback_provider.empty()
                         ? default_provider_ : conf.vision_fallback_provider;
        const auto registry = engine_->providers();
        return registry->get(fpid) != nullptr;
    }
    return false;
}

void
MainWindow::_OpenAttachPanel()
{
    if (!attach_panel_) {
        auto* target = new AttachmentPanelTarget(BMessenger(this));
        AddHandler(target);
        attach_panel_ = new BFilePanel(B_OPEN_PANEL, new BMessenger(target),
                                       nullptr, B_FILE_NODE, true,
                                       nullptr, new AttachmentRefFilter());
        attach_panel_->SetButtonLabel(B_DEFAULT_BUTTON, B_TRANSLATE("Attach"));
        attach_panel_->Window()->SetTitle(B_TRANSLATE("Attach Files"));
    }
    BEntry entry(project_dir_.c_str());
    entry_ref ref;
    if (entry.GetRef(&ref) == B_OK)
        attach_panel_->SetPanelDirectory(&ref);
    attach_panel_->Show();
}

void
MainWindow::_HandleAttachRefs(BMessage* msg)
{
    static const size_t MAX_ATTACHMENTS = 4;
    static const off_t MAX_BYTES = 4 * 1024 * 1024;  // under Anthropic's 5 MB cap
    // GUI pre-check with a friendly alert; the engine enforces the same cap
    // at submit time (MAX_TEXT_ATTACHMENT_BYTES) for programmatic callers.
    static const off_t MAX_TEXT_BYTES = 256 * 1024;

    entry_ref ref;
    bool vision_alerted = false;
    for (int32 i = 0; msg->FindRef("refs", i, &ref) == B_OK; i++) {
        if (pending_attachments_.size() >= MAX_ATTACHMENTS) {
            _NotifyAttachmentLimit("at most 4 attachments per prompt");
            break;
        }
        BEntry entry(&ref, true);
        BPath path;
        if (entry.GetPath(&path) != B_OK) continue;

        struct stat st;
        bool have_stat = entry.GetStat(&st) == B_OK;

        BMimeType type;
        std::string mime;
        if (BMimeType::GuessMimeType(&ref, &type) == B_OK)
            mime = type.Type();

        if (!is_text_attachment(mime, ref.name)) {
            // Image path — unchanged semantics: size cap, supported-type list,
            // vision gate.
            if (have_stat && st.st_size > MAX_BYTES) {
                _NotifyAttachmentLimit(path.Leaf() + std::string(" is over 4 MB"));
                continue;
            }
            const char* ok[] = {"image/png", "image/jpeg", "image/gif", "image/webp"};
            bool supported = false;
            for (const char* m : ok) supported = supported || mime == m;
            if (!supported) {
                _NotifyAttachmentLimit(path.Leaf()
                    + std::string(" is not a supported image or text file"));
                continue;
            }

            // Multimedia gate: the file is an image the model must be able to
            // see. When neither the primary nor a usable fallback can, warn
            // once per batch and skip the file.
            if (!_VisionAvailable()) {
                if (!vision_alerted) {
                    vision_alerted = true;
                    BAlert* alert = new BAlert( B_TRANSLATE("no_vision_model") ,
                        "The current model can't see images, and no vision fallback "
                        "is configured, so image attachments would be ignored.\n\n"
                        "Pick a vision-capable model or set a vision fallback first.", B_TRANSLATE("Open Settings") , B_TRANSLATE("Cancel") , nullptr,
                        B_WIDTH_AS_USUAL, B_WARNING_ALERT);
                    if (alert->Go() == 0)
                        be_app->PostMessage(MSG_SHOW_SETTINGS);
                }
                continue;
            }
        } else {
            // Text path: no vision gate, smaller cap. An empty MIME still
            // round-trips — the engine treats anything not "image/*" as text.
            if (have_stat && st.st_size > MAX_TEXT_BYTES) {
                _NotifyAttachmentLimit(path.Leaf()
                    + std::string(" is over the 256 KB text limit"));
                continue;
            }
            if (mime.empty()) mime = "text/plain";
        }

        pending_attachments_.push_back({path.Path(), mime});
    }
    _RebuildAttachRow();
}

void
MainWindow::_NotifyAttachmentLimit(const std::string& note)
{
    BString text(strip_view_->Text());
    text << "   |   " << note.c_str();
    strip_view_->SetText(text);
}

void
MainWindow::_RemoveAttachment(int32 index)
{
    if (index < 0 || index >= (int32)pending_attachments_.size()) return;
    pending_attachments_.erase(pending_attachments_.begin() + index);
    _RebuildAttachRow();
}

void
MainWindow::_RebuildAttachRow()
{
    while (attach_row_->CountChildren() > 0) {
        BView* child = attach_row_->ChildAt(0);
        attach_row_->RemoveChild(child);
        delete child;
    }

    for (int32 i = 0; i < (int32)pending_attachments_.size(); i++) {
        BPath path(pending_attachments_[i].first.c_str());
        std::string label = std::string("\xc3\x97 ") + path.Leaf();
        BMessage* m = new BMessage(MSG_REMOVE_ATTACHMENT);
        m->AddInt32("index", i);
        attach_row_->AddChild(new BButton("chip", label.c_str(), m));
    }
}

void
MainWindow::_SaveActiveDraft()
{
    if (active_session_id_.empty()) return;
    SessionDraft& d = session_drafts_[active_session_id_];
    d.input_text   = input_view_->Text();
    d.attachments  = pending_attachments_;
}

void
MainWindow::_RestoreDraft(const std::string& session_id)
{
    pending_attachments_.clear();
    auto it = session_drafts_.find(session_id);
    if (it != session_drafts_.end()) {
        pending_attachments_ = it->second.attachments;
        input_view_->SetText(it->second.input_text.c_str());
    } else {
        input_view_->SetText("");
    }
    _RebuildAttachRow();
}

void
MainWindow::_SubmitPrompt()
{
    if (active_session_id_.empty()) {
        _NewSession();
    }

    // Get text from input
    BString input_text = input_view_->Text();
    input_text.Trim();
    if (input_text.Length() == 0 && pending_attachments_.empty()) return;

    std::string text(input_text.String());

    // Control command: re-run the last turn. Intercepted before submission so
    // the raw text is never stored and never reaches skill matching.
    if (text == "/retry") {
        _HandleRetryCommand();
        return;
    }

    input_view_->SetText("");
    input_view_->MakeFocus(true);

    std::vector<haicode::Attachment> attachments;
    for (const auto& [path, mime] : pending_attachments_) {
        haicode::Attachment a;
        a.kind       = (mime.rfind("image/", 0) == 0) ? "image" : "text";
        a.path       = path;
        a.media_type = mime;
        attachments.push_back(a);
    }
    pending_attachments_.clear();
    _RebuildAttachRow();
    _SaveActiveDraft();

    engine_->submit_prompt(active_session_id_, text, attachments);
}

void
MainWindow::_ApplyDirectory(const BMessage& message)
{
    const char* path = nullptr;
    const char* sid = nullptr;
    if (!engine_ || message.FindString("path", &path) != B_OK
            || message.FindString("session_id", &sid) != B_OK) return;

    if (*sid) {
        try {
            auto session = store_.get(sid);
            if (!session || session->directory == path) return;
            if (engine_->is_running(sid)) {
                bool confirmed = false;
                message.FindBool("interrupt_confirmed", &confirmed);
                if (!confirmed) {
                    BMessage propose(MSG_DIR_PROPOSED);
                    propose.AddString("path", path);
                    propose.AddString("session_id", sid);
                    be_app->PostMessage(&propose);
                    return;
                }
                engine_->interrupt(sid);
            }
            // A turn still unwinding keeps the directory and config it started with.
            if (!engine_->update_session_directory(sid, path)) return;
        } catch (const haicode::DbError& e) {
            fprintf(stderr, "haicode: directory change failed: %s\n", e.what());
            show_error_alert("Directory change failed", present_failure("database", "db.error", ""));
            return;
        }
    } else {
        if (!active_session_id_.empty() || project_dir_ == path) return;
        engine_->invalidate_project_config(path);
    }

    if (active_session_id_ == sid) {
        project_dir_ = path;
        dir_btn_->SetLabel(dir_basename(project_dir_).c_str());
        chat_view_->SetBaseDirectory(project_dir_);
        _ApplyThinkingDisplay();
        _RefreshSkills();
    }
    if (*sid) {
        _RefreshSessionList();
        for (int32 i = 0; i < (int32)session_ids_.size(); ++i) {
            if (session_ids_[i] == active_session_id_) {
                session_list_->Select(i);
                break;
            }
        }
    }
    BMessage notify(MSG_DIR_CHANGED);
    notify.AddString("path", path);
    notify.AddString("session_id", sid);
    be_app->PostMessage(&notify);
}

void
MainWindow::_HandleRetryCommand()
{
    // A control command, not a submit: clear the input but leave any staged
    // attachments staged (retry re-sends the stored prompt, not the composer).
    input_view_->SetText("");
    input_view_->MakeFocus(true);
    _SaveActiveDraft();

    if (active_session_id_.empty()) {
        chat_view_->AppendSystem(B_TRANSLATE("Nothing to retry yet."));
        return;
    }

    bool has_prompt = false;
    for (const auto& m : store_.load_messages(active_session_id_)) {
        if (m.type == "user_prompted") { has_prompt = true; break; }
    }
    if (!has_prompt) {
        chat_view_->AppendSystem(B_TRANSLATE("Nothing to retry yet."));
        return;
    }

    if (engine_ && engine_->is_running(active_session_id_)) {
        chat_view_->AppendSystem(B_TRANSLATE("Cannot retry while the session is running."));
        return;
    }

    engine_->retry_last_turn(active_session_id_);

    // Reload the scrollback without the deleted tail. Streaming BMessages the
    // old run already queued are dropped by the looper turn ordering — they
    // arrive before the retried run's StepStarted flips streaming back on.
    chat_view_->Clear();
    _LoadHistory(active_session_id_);

    last_prompt_input_ = 0;
    last_prompt_output_ = 0;
    last_prompt_cache_read_ = 0;
    last_prompt_cache_write_ = 0;
    engine_running_ = true;
    streaming_state_ = "thinking";
    current_tool_name_.clear();
    _UpdateStatusStrip();
}

void
MainWindow::_LoadHistory(const std::string& session_id)
{
    // Route this session's live events to the window BEFORE loading, so
    // nothing published from here on is dropped; whatever overlaps the load
    // is filtered by _AcceptStreamDelta.
    if (relay_) relay_->set_active_session(session_id);

    // The step streaming right now (if any) isn't persisted until it ends.
    // load_with_in_flight reads the rows and the engine's in-flight copy of
    // that step atomically, so the reply shows from its first byte — opening
    // a session mid-reply used to start it mid-sentence.
    decltype(store_.load_messages(session_id)) messages;
    // Replay [context compacted] entries at the point each compaction
    // occurred — derived from the checkpoint table, never stored as rows
    // (a stored row would ride every future request and double-count).
    decltype(store_.list_complete_checkpoints(session_id)) checkpoints;
    auto load = [&] {
        messages = store_.load_messages(session_id);
        checkpoints = store_.list_complete_checkpoints(session_id);
    };
    haicode::InFlightStream in_flight;
    if (engine_)
        in_flight = engine_->load_with_in_flight(session_id, load);
    else
        load();
    rendered_checkpoint_ids_.clear();
    size_t cp_idx = 0;
    // Tool name by call id, remembered from tool_calls rows so a screenshot
    // tool_result can be surfaced as a visible transcript line on replay.
    std::map<std::string, std::string> tool_name_by_call;
    // Batch the replay: per-message rebuilds are quadratic in session length;
    // EndBatch re-renders once.
    chat_view_->BeginBatch();
    for (auto& sm : messages) {
        try {
            json data = json::parse(sm.data_json);
            if (sm.type == "user_prompted") {
                std::string text = data.value("text", "");
                std::vector<std::string> names;
                if (data.contains("attachments") && data["attachments"].is_array()) {
                    for (auto& a : data["attachments"]) {
                        std::string p = a.value("path", "");
                        auto slash = p.find_last_of('/');
                        names.push_back(slash == std::string::npos
                                        ? p : p.substr(slash + 1));
                    }
                }
                if (!text.empty() || !names.empty())
                    chat_view_->AppendUserText(text, names);
            } else if (sm.type == "assistant_text") {
                if (data.contains("reasoning") && data["reasoning"].is_string()) {
                    std::string reasoning = data.value("reasoning", "");
                    if (!reasoning.empty()) {
                        chat_view_->AppendReasoningDelta(reasoning);
                        chat_view_->EndReasoningStreaming();
                    }
                }
                std::string text = data.value("text", "");
                if (!text.empty()) {
                    chat_view_->AppendTextDelta(text);
                    chat_view_->EndStreaming();
                }
                if (data.contains("tool_calls") && data["tool_calls"].is_array()) {
                    for (auto& tc : data["tool_calls"]) {
                        std::string name = tc.value("name", "");
                        std::string cid = tc.value("id", "");
                        if (!cid.empty()) tool_name_by_call[cid] = name;
                        std::string input_json;
                        if (tc.contains("input")) {
                            try { input_json = tc["input"].dump(2); } catch (...) {}
                        }
                        chat_view_->AppendToolCalled(name, input_json);
                    }
                }
            } else if (sm.type == "tool_called") {
                std::string tool_name  = data.value("tool_name", "");
                std::string input_json;
                if (data.contains("input")) {
                    try { input_json = data["input"].dump(2); } catch (...) {}
                }
                chat_view_->AppendToolCalled(tool_name, input_json);
            } else if (sm.type == "tool_result") {
                std::string output  = data.value("output", "");
                bool success = data.value("success", true);
                chat_view_->AppendToolResult(output, success,
                                             data.value("call_id", ""));
                // Same visibility line as the live path (_HandleToolResult):
                // collapsed tool bubbles would otherwise hide a capture.
                std::string cid = data.value("call_id", "");
                if (success && !cid.empty()
                        && tool_name_by_call.count(cid)
                        && tool_name_by_call[cid] == "screenshot")
                    chat_view_->AppendSystem(
                        B_TRANSLATE("Screenshot captured \xe2\x80\x94 image sent to the provider."));
            }
        } catch (const std::exception&) {
            // Skip malformed messages
        }
        while (cp_idx < checkpoints.size()
               && sm.seq >= checkpoints[cp_idx].through_seq) {
            chat_view_->AppendCompactionSummary(
                "[context compacted \xe2\x80\x94 earlier messages summarized]",
                checkpoints[cp_idx].summary);
            rendered_checkpoint_ids_.insert(checkpoints[cp_idx].id);
            ++cp_idx;
        }
    }
    // Render the in-flight step as if it had streamed live; the live deltas
    // that follow continue it, skipping the bytes shown here.
    if (!in_flight.reasoning.empty())
        chat_view_->AppendReasoningDelta(in_flight.reasoning);
    if (!in_flight.text.empty())
        chat_view_->AppendTextDelta(in_flight.text);
    stream_step_id_ = in_flight.step_id;
    loaded_row_gen_ = static_cast<int64>(in_flight.row_gen);
    stream_text_floor_ = static_cast<int64>(in_flight.text.size());
    stream_reasoning_floor_ = static_cast<int64>(in_flight.reasoning.size());
    chat_view_->EndBatch();
}

void
MainWindow::_RestoreSessionTotals(const std::string& session_id)
{
    // Repopulate token/cost fields from the persisted SessionInfo so the status
    // strip reflects reality immediately on session create/switch, before the
    // next live StepEnded arrives.
    last_prompt_input_  = 0;
    last_prompt_output_ = 0;
    last_prompt_cache_read_  = 0;
    last_prompt_cache_write_ = 0;
    provisional_cost_   = 0.0;
    auto si = store_.get(session_id);
    if (si) {
        session_input_total_      = si->tokens.input;
        // Generated tokens include reasoning (stored as a separate bucket).
        session_output_total_     = si->tokens.output + si->tokens.reasoning;
        session_cache_read_       = si->tokens.cache_read;
        session_cache_write_      = si->tokens.cache_write;
        session_cost_             = si->cost;
    } else {
        session_input_total_      = 0;
        session_output_total_     = 0;
        session_cache_read_       = 0;
        session_cache_write_      = 0;
        session_cost_             = 0.0;
    }
    // Seed the context meter with the last provider-reported per-request size
    // so a freshly reopened session shows a real number instead of "—". The
    // next live StepEnded replaces the seed with the exact current value.
    current_context_tokens_ = si ? si->last_input_tokens : 0;
}

void
MainWindow::_HandleTextDelta(BMessage* msg)
{
    const char* delta = nullptr;
    if (!_AcceptStreamDelta(msg, stream_text_floor_)) return;
    if (msg->FindString("delta", &delta) == B_OK && delta) {
        chat_view_->AppendTextDelta(delta);
        if (streaming_state_ != "streaming") {
            streaming_state_ = "streaming";
            _UpdateStatusStrip();
        }
    }
}

void
MainWindow::_HandleReasoningDelta(BMessage* msg)
{
    const char* delta = nullptr;
    if (!_AcceptStreamDelta(msg, stream_reasoning_floor_)) return;
    if (msg->FindString("delta", &delta) == B_OK && delta) {
        chat_view_->AppendReasoningDelta(delta);
    }
}

bool
MainWindow::_FromOtherSession(BMessage* msg) const
{
    const char* sid = nullptr;
    return msg->FindString("session_id", &sid) == B_OK && sid
        && active_session_id_ != sid;
}

bool
MainWindow::_RowAlreadyLoaded(BMessage* msg) const
{
    int64 gen = 0;
    return msg->FindInt64("row_gen", &gen) == B_OK && gen > 0
        && gen <= loaded_row_gen_;
}

bool
MainWindow::_AcceptStreamDelta(BMessage* msg, int64 floor)
{
    if (_FromOtherSession(msg))
        return false;
    const char* step = nullptr;
    if (msg->FindString("step_id", &step) != B_OK || !step || !*step)
        return true;
    // A different step is one the transcript load already found persisted
    // (its deltas were forwarded after the relay switched, before the load).
    if (stream_step_id_ != step)
        return false;
    // Below the floor: already rendered from the in-flight snapshot.
    int64 offset = -1;
    return !(msg->FindInt64("offset", &offset) == B_OK && offset >= 0
             && offset < floor);
}

void
MainWindow::_HandleToolCalled(BMessage* msg)
{
    if (_FromOtherSession(msg)) return;
    const char* tool_name  = nullptr;
    const char* input_json = nullptr;
    msg->FindString("tool_name",  &tool_name);
    msg->FindString("input_json", &input_json);
    if (!_RowAlreadyLoaded(msg))
        chat_view_->AppendToolCalled(tool_name  ? tool_name  : "",
                                      input_json ? input_json : "");
    current_tool_name_ = tool_name ? tool_name : "";
    streaming_state_ = "tool";
    _UpdateStatusStrip();
}

void
MainWindow::_HandleToolResult(BMessage* msg)
{
    if (_FromOtherSession(msg)) return;
    const char* output = nullptr;
    bool success = true;
    msg->FindString("output",  &output);
    msg->FindBool("success",   &success);
    const char* call_id = nullptr;
    msg->FindString("call_id", &call_id);
    bool replaces = false;
    msg->FindBool("replaces_result", &replaces);
    bool loaded = _RowAlreadyLoaded(msg);
    if (!loaded) {
        // ask_user's answer replaces its placeholder line (as the stored row
        // does); anything else is a new result.
        if (!(replaces && call_id
              && chat_view_->UpdateToolResult(call_id, output ? output : "", success)))
            chat_view_->AppendToolResult(output ? output : "", success,
                                         call_id ? call_id : "");
    }
    // Tool bubbles collapse; a captured screenshot is easy to miss entirely,
    // so surface it as a permanent transcript line too.
    if (!loaded && success && current_tool_name_ == "screenshot")
        chat_view_->AppendSystem(B_TRANSLATE("Screenshot captured \xe2\x80\x94 image sent to the provider."));
    build_call_id_.clear();
    // After a tool finishes, the engine may keep going (another tool or more
    // text). If it does, MSG_STEP_STARTED will reset state to "thinking".
    current_tool_name_.clear();
    if (engine_running_ && streaming_state_ == "tool") {
        streaming_state_ = "thinking";
        _UpdateStatusStrip();
    }
}

void
MainWindow::_HandleStepStarted(BMessage* msg)
{
    if (_FromOtherSession(msg))
        return;
    // A new step streams from offset 0; a retried attempt reuses its id and
    // keeps whatever floor the last transcript load set.
    const char* step = nullptr;
    if (msg->FindString("step_id", &step) == B_OK && step && *step
            && stream_step_id_ != step) {
        stream_step_id_ = step;
        stream_text_floor_ = 0;
        stream_reasoning_floor_ = 0;
    }
    engine_running_ = true;
    streaming_state_ = "thinking";
    current_tool_name_.clear();
    provisional_cost_ = 0.0;  // new request (or retry): estimate restarts
    _UpdateStatusStrip();
}

void
MainWindow::_HandlePromptStarted(BMessage* msg)
{
    const char* sid = nullptr;
    if (msg->FindString("session_id", &sid) != B_OK || active_session_id_ != sid) return;
    const char* text = "";
    msg->FindString("text", &text);
    std::vector<std::string> names;
    const char* name = nullptr;
    for (int32 i = 0; msg->FindString("attachment", i, &name) == B_OK; ++i)
        names.emplace_back(name);
    if (!_RowAlreadyLoaded(msg))
        chat_view_->AppendUserText(text, names);
    last_prompt_input_ = 0;
    last_prompt_output_ = 0;
    last_prompt_cache_read_ = 0;
    last_prompt_cache_write_ = 0;
    queued_prompts_ = static_cast<int>(engine_->queued_prompt_count(active_session_id_));
    engine_running_ = true;
    streaming_state_ = "thinking";
    current_tool_name_.clear();
    _UpdateStatusStrip();
}

void
MainWindow::_HandlePromptQueued(BMessage* /*msg*/)
{
    // A prompt arrived while the active turn was still running. The engine
    // queued it; keep the active turn's counters, todos, and streaming state
    // untouched — only the queued count changes.
    queued_prompts_ = engine_
        ? static_cast<int>(engine_->queued_prompt_count(active_session_id_)) : 0;
    _UpdateStatusStrip();
}

void
MainWindow::_HandleTurnEnded()
{
    provisional_cost_ = 0.0;
    // Authoritative idle signal from the engine's foreground runner: the
    // final step's results are persisted. Re-query the live queue: a prompt
    // that raced in takes over immediately (its StepStarted follows), so the
    // strip must not flash idle between turns.
    queued_prompts_ = (engine_ && !active_session_id_.empty())
        ? static_cast<int>(engine_->queued_prompt_count(active_session_id_)) : 0;
    if (queued_prompts_ > 0) {
        engine_running_ = true;
        streaming_state_ = "thinking";
    } else {
        engine_running_ = false;
        streaming_state_ = "idle";
        interrupt_btn_->SetEnabled(false);
        current_tool_name_.clear();
        build_call_id_.clear();
        chat_view_->EndStreaming();
    }
    _UpdateStatusStrip();
}

void
MainWindow::_HandleStepEnded(BMessage* msg)
{
    chat_view_->EndStreaming();

    int32 in_tok = 0, out_tok = 0;
    msg->FindInt32("usage_input",  &in_tok);
    msg->FindInt32("usage_output", &out_tok);
    last_prompt_input_   += in_tok;
    last_prompt_output_  += out_tok;
    int32 cache_read = 0, cache_write = 0;
    msg->FindInt32("usage_cache_read",  &cache_read);
    msg->FindInt32("usage_cache_write", &cache_write);
    last_prompt_cache_read_  += cache_read;
    last_prompt_cache_write_ += cache_write;
    // Session totals and cost are NOT accumulated here: the engine
    // publishes the persisted totals (MSG_COST_UPDATED) just before this
    // message, which also covers maintenance calls StepEnded never sees.
    provisional_cost_ = 0.0;
    int32 context_tokens = 0;
    if (msg->FindInt32("context_tokens", &context_tokens) == B_OK)
        current_context_tokens_ = context_tokens;

    engine_running_ = true;
    streaming_state_ = "thinking";

    // A max_tokens stop is no longer silent: the model's output was cut off
    // mid-stream, and the user needs to know why (no auto-continuation in
    // 1.0 — raising the limit or prompting again is a manual act).
    const char* finish = nullptr;
    if (msg->FindString("finish_reason", &finish) == B_OK
            && finish && std::string(finish) == "max_tokens") {
        chat_view_->AppendSystem(
            "Output truncated at the model's max_tokens limit — raise it in "
            "Inference or continue.");
    }
    _UpdateStatusStrip();
}

void
MainWindow::_HandleCostUpdated(BMessage* msg)
{
    double cost = 0.0;
    int32 in_tok = 0, out_tok = 0;
    if (msg->FindDouble("cost_usd", &cost) == B_OK)
        session_cost_ = cost;
    if (msg->FindInt32("input", &in_tok) == B_OK)
        session_input_total_ = in_tok;
    if (msg->FindInt32("output", &out_tok) == B_OK)
        session_output_total_ = out_tok;
    int32 cache_read = 0, cache_write = 0;
    if (msg->FindInt32("cache_read", &cache_read) == B_OK)
        session_cache_read_ = cache_read;
    if (msg->FindInt32("cache_write", &cache_write) == B_OK)
        session_cache_write_ = cache_write;
    provisional_cost_ = 0.0;
    _UpdateStatusStrip();
}

void
MainWindow::_HandleCostProgress(BMessage* msg)
{
    double provisional = 0.0;
    if (msg->FindDouble("provisional_cost_usd", &provisional) != B_OK)
        return;
    // The strip shows 4 decimals; skip redraws that wouldn't change it.
    if (std::fabs(provisional - provisional_cost_) < 0.00005) return;
    provisional_cost_ = provisional;
    _UpdateStatusStrip();
}

void
MainWindow::_HandleStepFailed(BMessage* msg)
{
    chat_view_->EndStreaming();
    // Any billable partial usage already arrived as MSG_COST_UPDATED.
    provisional_cost_ = 0.0;
    engine_running_ = engine_ && engine_->is_running(active_session_id_);
    streaming_state_ = engine_running_ ? "thinking" : "idle";
    current_tool_name_.clear();
    build_call_id_.clear();

    // Only the classified report is shown: the raw "error" text can carry a
    // response body or an echoed credential, so it never reaches the view.
    const char* category = nullptr;
    const char* reason = nullptr;
    const char* detail = nullptr;
    msg->FindString("category", &category);
    msg->FindString("reason", &reason);
    msg->FindString("detail", &detail);
    chat_view_->AppendSystem(present_failure(category ? category : "",
                                              reason ? reason : "",
                                              detail ? detail : "").text());
    _UpdateStatusStrip();
}

void
MainWindow::_HandleInterrupted(BMessage* msg)
{
    if (_FromOtherSession(msg)) return;
    int32 discarded = 0;
    msg->FindInt32("discarded", &discarded);

    queued_prompts_ = engine_
        ? static_cast<int>(engine_->queued_prompt_count(active_session_id_)) : 0;
    // The acknowledgement may arrive after TurnEnded or a fresh turn has
    // started. Don't restore a stale running state or end the new stream.
    if (engine_running_ && engine_ && !engine_->can_interrupt(active_session_id_)) {
        chat_view_->EndStreaming();
        provisional_cost_ = 0.0;
        streaming_state_ = "stopping";
        current_tool_name_.clear();
        build_call_id_.clear();
    }
    std::string line = "Interrupted.";
    if (discarded > 0) {
        line += " Discarded " + std::to_string(discarded) + " queued prompt"
              + (discarded == 1 ? "" : "s") + ".";
    }
    chat_view_->AppendSystem(line);
    _UpdateStatusStrip();
}

void
MainWindow::_HandlePermissionReq(BMessage* msg)
{
    // Deserialize the structured request posted by the broker's delivery
    // callback (any thread). Replies go back via be_app by request id.
    haicode::PermissionRequest req;
    const char* s = nullptr;
    int64 created = 0;
    if (msg->FindString("request_id", &s) == B_OK) req.id = s;
    if (msg->FindString("session_id", &s) == B_OK) req.session_id = s;
    if (msg->FindString("call_id", &s) == B_OK) req.call_id = s;
    if (msg->FindString("tool_name", &s) == B_OK) req.tool_name = s;
    if (msg->FindString("action", &s) == B_OK) req.action = s;
    if (msg->FindString("resource", &s) == B_OK) req.resource = s;
    if (msg->FindString("working_dir", &s) == B_OK) req.working_dir = s;
    if (msg->FindInt64("created_ms", &created) == B_OK) req.created_ms = created;
    if (msg->FindString("input_json", &s) == B_OK) {
        try {
            req.input = nlohmann::json::parse(std::string(s), nullptr, false);
        } catch (...) {}
    }
    if (req.id.empty() || req.session_id.empty()) return;

    // One review window per session; extra requests queue behind it.
    pending_perm_queue_[req.session_id].push_back(req);
    if (!open_perm_sessions_.count(req.session_id)) {
        _ShowNextPermissionRequest(req.session_id);
    }
    // Status control + session badges must reflect the new pending request.
    be_app->PostMessage(MSG_PERM_SYNC);
}

void
MainWindow::_ShowNextPermissionRequest(const std::string& session_id)
{
    auto it = pending_perm_queue_.find(session_id);
    if (it == pending_perm_queue_.end() || it->second.empty()) return;
    haicode::PermissionRequest req = it->second.front();
    it->second.erase(it->second.begin());

    // Display label: the session title when known, else the id's tail —
    // same fallback formatting _RefreshSessionList uses.
    std::string label = session_id;
    auto si = store_.get(session_id);
    if (si && !si->title.empty())
        label = si->title;
    else if (session_id.size() > 8)
        label = session_id.substr(session_id.size() - 8);

    // The warning names the build hook that will run for THIS session, which
    // is the one configured in the session's own project directory.
    std::string build_command;
    if (engine_) {
        if (auto si = store_.get(session_id); si && !si->directory.empty())
            build_command = engine_->config_for(si->directory)->merged.build_command;
        else
            build_command = engine_->config_for(project_dir_)->merged.build_command;
    }

    PermissionWindow* perm_win = new PermissionWindow(
        req, label, build_command, BMessenger(this));
    open_perm_sessions_.insert(session_id);
    perm_win->Show();
}

void
MainWindow::_HandlePermissionWindowClosed(BMessage* msg)
{
    const char* sid = nullptr;
    if (msg->FindString("session_id", &sid) != B_OK || !sid) return;
    open_perm_sessions_.erase(sid);
    // Surface the next queued request for that session, if any. The entry
    // may be gone entirely (session deleted) — erasing end() is UB.
    auto it = pending_perm_queue_.find(sid);
    if (it != pending_perm_queue_.end() && !it->second.empty()) {
        _ShowNextPermissionRequest(sid);
    } else if (it != pending_perm_queue_.end()) {
        pending_perm_queue_.erase(it);
    }
}

void
MainWindow::PostPermissionRequest(const haicode::PermissionRequest& req)
{
    // Called from engine threads via the broker's delivery callback — only
    // PostMessage below is thread-safe; everything else happens on the
    // window loop in _HandlePermissionReq.
    std::string input_json;
    try { input_json = req.input.dump(); } catch (...) {}
    BMessage msg(MSG_PERMISSION_REQ);
    msg.AddString("request_id", req.id.c_str());
    msg.AddString("session_id", req.session_id.c_str());
    msg.AddString("call_id",    req.call_id.c_str());
    msg.AddString("tool_name",  req.tool_name.c_str());
    msg.AddString("action",     req.action.c_str());
    msg.AddString("resource",   req.resource.c_str());
    msg.AddString("working_dir", req.working_dir.c_str());
    msg.AddInt64("created_ms",  req.created_ms);
    msg.AddString("input_json", input_json.c_str());
    PostMessage(&msg);
}

void
MainWindow::_ForgetSession(const std::string& sid)
{
    session_drafts_.erase(sid);
    compaction_progress_.erase(sid);
    pending_perm_queue_.erase(sid);
    open_perm_sessions_.erase(sid);
    perm_pending_sessions_.erase(sid);
}

void
MainWindow::_HandleSessionDeleted(BMessage* msg)
{
    const char* sid_c = nullptr;
    bool ok = false;
    if (msg->FindString("session_id", &sid_c) != B_OK || !sid_c) return;
    std::string sid = sid_c;
    msg->FindBool("ok", &ok);

    if (!ok) {
        // The DB delete failed and the engine rolled the retirement back —
        // the session stays selected and usable. Surface, don't dismantle.
        const char* error = nullptr;
        msg->FindString("error", &error);
        // The raw database message (SQL, constraint names) stays in the
        // log; the user sees the categorized summary.
        if (error) fprintf(stderr, "[haiicode] session delete failed: %s\n", error);
        BAlert* alert = new BAlert( B_TRANSLATE("Delete failed") ,
            present_failure("database", "db.error", "").text().c_str(), "OK");
        alert->Go();
        return;
    }

    bool was_active = (active_session_id_ == sid);
    // Where the session sat in the list, so the replacement selection
    // matches the pre-deletion neighborhood (old delete-handler behavior).
    int replaced_idx = 0;
    for (size_t i = 0; i < session_ids_.size(); ++i)
        if (session_ids_[i] == sid) { replaced_idx = (int)i; break; }
    _ForgetSession(sid);
    if (was_active) {
        active_session_id_.clear();
        queued_prompts_ = 0;
        engine_running_ = false;
        streaming_state_ = "idle";
        current_tool_name_.clear();
        build_call_id_.clear();
        chat_view_->EndStreaming();
        interrupt_btn_->SetEnabled(false);
    }
    _RefreshSessionList();
    if (was_active) {
        if (!session_ids_.empty())
            _SwitchToSession(std::min(replaced_idx,
                                      (int)session_ids_.size() - 1));
        else
            _NewSession();
    }
}

void
MainWindow::_HandleExportRequest()
{
    if (active_session_id_.empty()) {
        (new BAlert( B_TRANSLATE("Export Session") , B_TRANSLATE("Open a session to export it."), "OK"))->Go();
        return;
    }
    // Captured before the panel opens: switching sessions while it is up
    // must not change what gets exported.
    export_session_id_ = active_session_id_;
    if (!export_panel_) {
        export_panel_ = new BFilePanel(B_SAVE_PANEL, new BMessenger(this),
                                       nullptr, B_FILE_NODE, false,
                                       new BMessage(MSG_EXPORT_SAVE));
        export_panel_->SetButtonLabel(B_DEFAULT_BUTTON, B_TRANSLATE("Export"));
        export_panel_->Window()->SetTitle(B_TRANSLATE("Export Session"));
    }
    std::string name = "session.md";
    if (auto si = store_.get(export_session_id_))
        name = haicode::export_file_name(*si, haicode::ExportFormat::Markdown);
    export_panel_->SetSaveText(name.c_str());
    export_panel_->Show();
}

void
MainWindow::_HandleExportSave(BMessage* msg)
{
    entry_ref ref;
    if (msg->FindRef("refs", &ref) != B_OK) return;
    BPath path(&ref);
    if (path.InitCheck() != B_OK) return;
    std::string p = path.Path();
    const bool json = p.size() >= 5 && p.compare(p.size() - 5, 5, ".json") == 0;
    BMessage run(MSG_EXPORT_RUN);
    run.AddString("session_id", export_session_id_.c_str());
    run.AddString("path", p.c_str());
    run.AddInt32("format", json ? 1 : 0);
    be_app->PostMessage(&run);
}

void
MainWindow::_HandleExportDone(BMessage* msg)
{
    bool ok = false;
    const char* sid = nullptr;
    const char* path = nullptr;
    const char* reason = nullptr;
    msg->FindBool("ok", &ok);
    msg->FindString("session_id", &sid);
    msg->FindString("path", &path);
    msg->FindString("reason", &reason);
    if (ok) {
        // Only the exported session's transcript records it; a switch in
        // between means the user is looking at something else.
        if (sid && sid == active_session_id_) {
            BString line(B_TRANSLATE("Session exported to "));
            line << (path ? path : "") << ".";
            chat_view_->AppendSystem(line.String());
        }
        return;
    }
    const std::string r = reason ? reason : "write_failed";
    (new BAlert( B_TRANSLATE("Export Session") ,
        present_failure("export", r, "").text().c_str(), "OK"))->Go();
}

void
MainWindow::_HandleCleanupRequest(BMessage* msg)
{
    const char* criteria_c = nullptr;
    if (msg->FindString("criteria", &criteria_c) != B_OK || !criteria_c) return;
    std::string criteria = criteria_c;

    haicode::SessionFilter filter;
    std::string what;
    if (criteria == "empty") {
        filter.empty_only = true;
        what = "empty (no submitted prompts)";
    } else if (criteria == "project") {
        filter.directory = project_dir_;
        what = "in this project (" + project_dir_ + ")";
    } else if (criteria.compare(0, 6, "older:") == 0) {
        int days = 0;
        try { days = std::stoi(criteria.substr(6)); } catch (...) { return; }
        if (days <= 0) return;
        const int64_t kDayMs = 24LL * 60 * 60 * 1000;
        filter.updated_before_ms = haicode::util::now_ms() - days * kDayMs;
        what = "inactive for more than " + std::to_string(days) + " days";
    } else {
        return;
    }

    std::vector<std::string> ids = store_.sessions_matching(filter);
    if (ids.empty()) {
        BAlert* alert = new BAlert( B_TRANSLATE("Cleanup") , B_TRANSLATE("Nothing to clean up.") , "OK");
        alert->Go();
        return;
    }

    // Name up to six of them the way the sidebar names them, and say how many
    // are running — bulk deletion interrupts those, exactly as a single delete
    // does.
    BString text;
    text << "Delete " << ids.size() << " " << what.c_str() << " session(s)?\n\n";
    int shown = 0;
    for (const std::string& sid : ids) {
        if (shown == 6) {
            text << "… and " << (ids.size() - shown) << " more\n";
            break;
        }
        auto si = store_.get(sid);
        std::string title = si ? session_display_title(*si)
            : (sid.size() > 8 ? sid.substr(sid.size() - 8) : sid);
        text << "• " << title.c_str();
        if (si) text << "\n  " << (session_is_chat_only(*si) ? "Chat only"
            : si->directory.empty() ? "No project directory"
            : si->directory.c_str());
        text << "\n";
        ++shown;
    }
    int running = 0;
    if (engine_) {
        for (const std::string& sid : ids)
            if (engine_->is_running(sid)) ++running;
    }
    if (running > 0)
        text << "\n" << running << " of them are running and will be interrupted.";
    text << "\n\nThe conversations, todos, and history are removed permanently.";

    // Cancel is the safe choice (default + Escape) — same shape as the
    // single-session delete confirmation.
    BAlert* alert = new BAlert( B_TRANSLATE("Cleanup") , text.String(), B_TRANSLATE("Cancel") , B_TRANSLATE("Delete") , nullptr,
                               B_WIDTH_AS_USUAL, B_WARNING_ALERT);
    alert->SetDefaultButton(alert->ButtonAt(0));
    alert->SetShortcut(0, B_ESCAPE);
    if (alert->Go() != 1) return;

    // Stable ids, never indices: session_ids_ shifts under asynchronous work.
    BMessage go(MSG_CLEANUP_CONFIRMED);
    for (const std::string& sid : ids)
        go.AddString("session_id", sid.c_str());
    be_app->PostMessage(&go);
}

void
MainWindow::_HandleSessionsDeleted(BMessage* msg)
{
    int32 deleted = 0, failed = 0;
    msg->FindInt32("deleted", &deleted);
    msg->FindInt32("failed", &failed);
    const char* error = nullptr;
    msg->FindString("error", &error);

    // Window-side teardown for every id the worker reports. A session whose
    // delete failed stays in the list and keeps its drafts.
    std::set<std::string> deleted_ids;
    const char* sid = nullptr;
    for (int32 i = 0; msg->FindString("deleted_id", i, &sid) == B_OK; ++i) {
        if (!sid) continue;
        deleted_ids.insert(sid);
        _ForgetSession(sid);
    }

    if (failed > 0) {
        BString text;
        text << "Could not delete " << failed << " session(s):\n\n"
             << (error ? error : "unknown error")
             << "\n\n" << deleted << " session(s) were deleted.";
        BAlert* alert = new BAlert( B_TRANSLATE("Cleanup") , text.String(), "OK");
        alert->Go();
    }

    bool active_gone = deleted_ids.count(active_session_id_) != 0;
    int replaced_idx = 0;
    if (active_gone) {
        for (size_t i = 0; i < session_ids_.size(); ++i)
            if (session_ids_[i] == active_session_id_) { replaced_idx = (int)i; break; }
        active_session_id_.clear();
        queued_prompts_ = 0;
        engine_running_ = false;
        streaming_state_ = "idle";
        current_tool_name_.clear();
        build_call_id_.clear();
        chat_view_->EndStreaming();
        interrupt_btn_->SetEnabled(false);
    }
    _RefreshSessionList();
    if (active_gone) {
        if (!session_ids_.empty())
            _SwitchToSession(std::min(replaced_idx,
                                      (int)session_ids_.size() - 1));
        else
            _NewSession();
    }
    // Deleted sessions no longer have flags or grants to report.
    be_app->PostMessage(MSG_PERM_SYNC);
}

void
MainWindow::_HandlePermStatus(BMessage* msg)
{
    const char* status = nullptr;
    if (msg->FindString("status", &status) == B_OK && status)
        perm_status_ = status;

    // Rebuild pending counts from the broker snapshot.
    perm_pending_sessions_.clear();
    const char* sid = nullptr;
    for (int32 i = 0; msg->FindString("pend_session", i, &sid) == B_OK; ++i) {
        if (sid && *sid)
            perm_pending_sessions_[sid] += 1;
    }

    // Mirror the active session's flags into the dropdown marks. HaiCodeApp
    // derives read_everywhere/preset/mode from the same session flags the
    // Permissions center edits, so the two can never disagree.
    bool read_on = false;
    if (msg->FindBool("read_everywhere", &read_on) == B_OK)
        perm_read_on_ = read_on;
    const char* preset_s = nullptr;
    if (msg->FindString("preset", &preset_s) == B_OK && preset_s)
        perm_preset_ = preset_s;

    // Same "mode" string encoding as MSG_MODE_SELECTED.
    BString mode;
    if (msg->FindString("mode", &mode) == B_OK) {
        haicode::SessionMode next =
            (mode == "plan") ? haicode::SessionMode::Plan
          : (mode == "chat") ? haicode::SessionMode::Chat
                             : haicode::SessionMode::Build;
        if (next != perm_mode_) {
            // The item set is mode-specific; a mode change must rebuild it,
            // not just re-mark it.
            perm_mode_ = next;
            _RebuildPermMenu();
        }
    }

    _UpdatePermissionStatus();
    _RefreshSessionBadges();
}

void
MainWindow::_RebuildPermMenu()
{
    if (!perm_menu_) return;
    // The menu offers only what the current mode can act on — no grayed-out
    // cross-mode items. Build: write presets + the read toggle. Plan: the
    // read toggle only. Chat: the field is hidden (_ApplyModeUi); build the
    // empty menu anyway so a stale show can't offer anything.
    perm_menu_->RemoveItems(0, perm_menu_->CountItems(), true);
    perm_read_item_ = nullptr;

    bool build = (perm_mode_ == haicode::SessionMode::Build);
    bool plan  = (perm_mode_ == haicode::SessionMode::Plan);

    if (build) {
        static const struct {
            const char* label; const char* value;
        } kPresets[] = {
            { "Standard",     "standard"     },
            { "Auto-write",   "auto-write"   },
            { "YOLO",         "unrestricted" },
        };
        std::string p = perm_preset_.empty() ? "standard" : perm_preset_;
        for (auto& item : kPresets) {
            BMessage* pm = new BMessage(MSG_PERM_PRESET);
            pm->AddString("preset", item.value);
            BMenuItem* mi = new BMenuItem(item.label, pm);
            mi->SetMarked(p == item.value);
            perm_menu_->AddItem(mi);
        }
        perm_menu_->AddSeparatorItem();
    }

    // Read toggle: live in Build and Plan — reads outside the project gate
    // and prompt in both. Chat has no read tool at all.
    if (build || plan) {
        perm_read_item_ = new BMenuItem( B_TRANSLATE("Allow reads everywhere") ,
                                        new BMessage(MSG_PERM_TOGGLE_READ));
        perm_read_item_->SetMarked(perm_read_on_);
        perm_menu_->AddItem(perm_read_item_);
    }

    // Both the popup's item layout (BMenu's fUseCachedMenuLayout) and the
    // field's bar-size cache (BMenuField's fLayoutData->valid) survive an
    // item rebuild; stale caches can produce a zero-sized popup that never
    // opens (seen in Plan mode after the Build→Plan rebuild). Invalidate
    // both so the next open recomputes from the new item set. The field is
    // enabled only when it has something to offer — Chat's empty menu can't
    // be interacted with even if a stale Show() leaves it visible.
    perm_menu_->InvalidateLayout();
    if (perm_field_) {
        perm_field_->InvalidateLayout();
        perm_field_->SetEnabled(perm_menu_->CountItems() > 0);
    }
}

float
MainWindow::_PermFieldWidth()
{
    BMenuItem* bar = perm_field_->MenuItem();
    bar->SetLabel(B_TRANSLATE("Auto-write"));
    BMenuBar* menu_bar = perm_field_->MenuBar();
    // Haiku's menu-bar MinSize adds the popup indicator a second time.
    menu_bar->SetExplicitMinSize(BSize(menu_bar->PreferredSize().width,
                                       B_SIZE_UNSET));
    perm_field_->InvalidateLayout();
    float width = perm_field_->MinSize().width;
    bar->SetLabel(B_TRANSLATE("Standard"));
    perm_field_->InvalidateLayout();
    return width;
}

void
MainWindow::_UpdatePermissionStatus()
{
    if (!perm_field_) return;
    // Marks by carried preset value (menu may have been rebuilt); the read
    // mark mirrors the session flag. A pending count ("N waiting") only
    // changes the bar label, not the marks.
    if (perm_menu_) {
        std::string p = perm_preset_.empty() ? "standard" : perm_preset_;
        for (int32 i = 0; i < perm_menu_->CountItems(); ++i) {
            BMenuItem* it = perm_menu_->ItemAt(i);
            const char* v = nullptr;
            if (it && it->Message()
                    && it->Message()->FindString("preset", &v) == B_OK && v)
                it->SetMarked(p == v);
        }
    }
    if (perm_read_item_) perm_read_item_->SetMarked(perm_read_on_);
    // YOLO ({*,*} allow-all) subsumes the read toggle — gray it out so the
    // menu doesn't imply a second, narrower grant on top of allow-all.
    // BMenuItem has no tooltips; the disabled state alone carries it.
    if (perm_read_item_)
        perm_read_item_->SetEnabled(perm_preset_ != "unrestricted");
    if (BMenuItem* bar = perm_field_->MenuItem()) {
        BFont font;
        perm_field_->MenuBar()->GetFont(&font);
        BString label(perm_status_.c_str());
        font.TruncateString(&label, B_TRUNCATE_END, font.StringWidth("Auto-write"));
        bar->SetLabel(label.String());
    }
}

void
MainWindow::_RefreshSessionBadges()
{
    // Compose "[n] title" for sessions with unresolved approvals so
    // background requests are visible without switching sessions. Section
    // headers are BStringItems too, so cast to the session row type — a
    // header must never have its text rewritten to a badge label.
    for (int32 i = 0; i < session_list_->CountItems(); ++i) {
        auto* item = dynamic_cast<SessionListItem*>(session_list_->ItemAt(i));
        if (!item || i >= (int32)session_labels_.size()) continue;
        // Base title from the pristine vector: Text() may already carry a
        // badge from a previous pass.
        std::string label = session_labels_[size_t(i)];
        auto it = perm_pending_sessions_.find(item->SessionId());
        if (it != perm_pending_sessions_.end() && it->second > 0)
            label = "[" + std::to_string(it->second) + "] " + label;
        item->SetText(label.c_str());
    }
    session_list_->Invalidate();
}

void
MainWindow::_HandlePlanProposed(BMessage* msg)
{
    const char* plan = nullptr;
    const char* path = nullptr;
    msg->FindString("plan", &plan);
    msg->FindString("path", &path);

    pending_plan_path_ = path ? path : "";

    PlanReviewWindow* w = new PlanReviewWindow(
        plan ? plan : "",
        path ? path : "",
        active_session_id_,
        BMessenger(this)
    );
    w->Show();
}

void
MainWindow::_HandlePlanDecision(BMessage* msg)
{
    bool approved = false;
    msg->FindBool("approved", &approved);
    const char* sid_c = nullptr;
    msg->FindString("session_id", &sid_c);
    std::string sid = sid_c ? sid_c : active_session_id_;

    if (!sid.empty() && engine_) {
        if (approved) {
            // Seed todos from the plan's ## Tasks section before resuming.
            if (!pending_plan_path_.empty()) {
                std::ifstream pf(pending_plan_path_);
                if (pf) {
                    std::ostringstream buf;
                    buf << pf.rdbuf();
                    auto todos = haicode::parse_plan_tasks(buf.str());
                    if (!todos.empty())
                        engine_->seed_todos(sid, todos);
                }
                pending_plan_path_.clear();
            }

            engine_->set_mode(sid, haicode::SessionMode::Build);
            engine_->inject_message(sid, haicode::kPlanApprovedMessage);
            if (sid == active_session_id_) {
                _RefreshModeButton();
                _UpdateStatusStrip();
                chat_view_->AppendSystem(B_TRANSLATE("Plan approved \xe2\x80\x94 switching to Build mode."));
                engine_running_ = true;
                streaming_state_ = "thinking";
                current_tool_name_.clear();
                _UpdateStatusStrip();
            }
            engine_->continue_session(sid);
        } else {
            if (sid == active_session_id_) {
                chat_view_->AppendSystem(B_TRANSLATE("Plan discarded \xe2\x80\x94 staying in Plan mode."));
            }
        }
    }
}

void
MainWindow::_HandleTodosUpdated(BMessage* msg)
{
    if (!todos_list_) return;

    while (todos_list_->CountItems() > 0)
        delete todos_list_->RemoveItem((int32)0);

    int done = 0, total = 0;
    const char* content = nullptr;
    const char* active  = nullptr;
    const char* status  = nullptr;
    int32 idx = 0;
    while (true) {
        if (msg->FindString("todo_content", idx, &content) != B_OK) break;
        msg->FindString("todo_active", idx, &active);
        msg->FindString("todo_status", idx, &status);
        std::string st = status ? status : "pending";
        const char* mark = "[ ]";
        if (st == "completed")             mark = "[x]";
        else if (st == "in_progress")      mark = "[>]";

        std::string label = std::string(mark) + " " + (content ? content : "");
        if (st == "in_progress" && active && *active)
            label += std::string("  — ") + active;
        todos_list_->AddItem(new BStringItem(label.c_str()));
        if (st == "completed") ++done;
        ++total;
        ++idx;
    }

    char hdr[64];
    snprintf(hdr, sizeof(hdr), "Todos (%d/%d done)", done, total);
    if (todos_header_) todos_header_->SetText(hdr);

    // Auto-switch to the Todos tab when todos first arrive so the user sees them.
    if (side_tabs_ && total > 0 && side_tabs_->Selection() != 2)
        side_tabs_->Select(2);
}

void
MainWindow::_HandleBuildHookStart(BMessage* msg)
{
    const char* sid = nullptr;
    const char* call_id = nullptr;
    msg->FindString("session_id", &sid);
    msg->FindString("call_id", &call_id);
    if (!sid || sid != active_session_id_ || !call_id) return;
    build_call_id_ = call_id;
    chat_view_->AppendSystem(B_TRANSLATE("build started…"));
    _UpdateStatusStrip();
}

void
MainWindow::_HandleBuildHookResult(BMessage* msg)
{
    const char* sid = nullptr;
    const char* call_id = nullptr;
    msg->FindString("session_id", &sid);
    msg->FindString("call_id", &call_id);
    if (!sid || sid != active_session_id_ || !call_id || build_call_id_ != call_id)
        return;
    build_call_id_.clear();
    _UpdateStatusStrip();
    bool success = false;
    int32 exit_code = -1;
    msg->FindBool("success", &success);
    msg->FindInt32("exit_code", &exit_code);

    if (success) {
        chat_view_->AppendSystem(B_TRANSLATE("build \xe2\x9c\x93"));
    } else {
        char buf[48];
        snprintf(buf, sizeof(buf), "build \xe2\x9c\x97 (exit %d)", (int)exit_code);
        chat_view_->AppendSystem(buf);
    }
}

void
MainWindow::_HandleCompaction(BMessage* msg)
{
    const char* session_id = nullptr;
    const char* phase = nullptr;
    if (msg->FindString("session_id", &session_id) != B_OK || !session_id[0]
        || msg->FindString("phase", &phase) != B_OK)
        return;
    std::string sid = session_id;
    std::string ph = phase;

    if (ph == "start" || ph == "progress") {
        auto it = compaction_progress_.find(sid);
        if (it == compaction_progress_.end()) {
            // A start/progress already in the queue can outlive session deletion.
            if (!store_.get(sid)) return;
            it = compaction_progress_.emplace(sid, -1).first;
        }
        if (ph == "start") {
            it->second = -1;
        } else {
            int32 pct;
            if (msg->FindInt32("percent", &pct) == B_OK)
                it->second = pct;
        }
    } else if (ph == "end") {
        compaction_progress_.erase(sid);
        if (sid != active_session_id_ || !store_.get(sid)) return;

        const char* status = nullptr;
        msg->FindString("status", &status);
        std::string st = status ? status : "";
        if (st == "complete") {
            const char* checkpoint = nullptr;
            msg->FindString("checkpoint_id", &checkpoint);
            // History may have replayed this checkpoint before delivery.
            if (!checkpoint || !checkpoint[0]
                || rendered_checkpoint_ids_.insert(checkpoint).second) {
                const char* summary = nullptr;
                msg->FindString("summary", &summary);
                chat_view_->AppendCompactionSummary(
                    "[context compacted \xe2\x80\x94 earlier messages summarized]",
                    summary ? summary : "");
            }
            // Refresh the context meter with the engine's post-compaction
            // estimate; the next StepEnded replaces it with exact usage.
            int32 ctx = 0;
            if (msg->FindInt32("context_tokens", &ctx) == B_OK && ctx > 0)
                current_context_tokens_ = (int)ctx;
        } else {
            chat_view_->AppendSystem(
                B_TRANSLATE("Compaction failed \xe2\x80\x94 full context retained."));
        }
    }
    if (sid == active_session_id_) _UpdateStatusStrip();
}

void
MainWindow::_HandleCompactNow()
{
    if (!engine_ || active_session_id_.empty()) return;
    engine_->compact_now(active_session_id_);
}

void
MainWindow::_RefreshTodosFromEngine()
{
    if (!engine_ || active_session_id_.empty() || !todos_list_) return;
    auto todos = engine_->get_todos(active_session_id_);

    while (todos_list_->CountItems() > 0)
        delete todos_list_->RemoveItem((int32)0);

    int done = 0;
    for (auto& t : todos) {
        const char* mark = "[ ]";
        if (t.status == "completed")        mark = "[x]";
        else if (t.status == "in_progress") mark = "[>]";

        std::string label = std::string(mark) + " " + t.content;
        if (t.status == "in_progress" && !t.active_form.empty())
            label += "  — " + t.active_form;
        todos_list_->AddItem(new BStringItem(label.c_str()));
        if (t.status == "completed") ++done;
    }

    char hdr[64];
    snprintf(hdr, sizeof(hdr), "Todos (%d/%zu done)", done, todos.size());
    if (todos_header_) todos_header_->SetText(hdr);
}

void
MainWindow::_RefreshSkills()
{
    if (!skills_list_) return;
    skills_list_->MakeEmpty();
    skill_ids_.clear();
    skill_names_.clear();
    skill_enabled_.clear();

    auto skills = haicode::list_skills(project_dir_);

    // Enabled set for the active session (absent key = all unchecked).
    std::vector<std::string> enabled;
    if (!active_session_id_.empty()) {
        if (auto si = store_.get(active_session_id_)) {
            try {
                auto mj = nlohmann::json::parse(si->model_json, nullptr, false);
                if (mj.is_object() && mj.contains("skills")
                        && mj["skills"].is_array()) {
                    for (auto& s : mj["skills"])
                        if (s.is_string())
                            enabled.push_back(s.get<std::string>());
                }
            } catch (...) {}
        }
    }

    int on = 0;
    for (auto& sk : skills) {
        bool is_on = std::find(enabled.begin(), enabled.end(), sk.id)
                         != enabled.end();
        const char* mark = is_on ? "[x]" : "[ ]";
        skills_list_->AddItem(new BStringItem((std::string(mark) + " "
                                               + sk.name).c_str()));
        skill_ids_.push_back(sk.id);
        skill_names_.push_back(sk.name);
        skill_enabled_.push_back(is_on);
        if (is_on) ++on;
    }

    char hdr[48];
    snprintf(hdr, sizeof(hdr), "Skills (%d/%zu on)", on, skills.size());
    if (skills_header_) skills_header_->SetText(hdr);
}

void
MainWindow::_SetMode(haicode::SessionMode next)
{
    if (active_session_id_.empty() || !engine_) return;
    auto current = engine_->get_mode(active_session_id_);

    if (next == haicode::SessionMode::Build
        && current != haicode::SessionMode::Build) {
        BAlert* alert = new BAlert( B_TRANSLATE("Switch to Build Mode") ,
            "Switch to Build mode?\n\n"
            "Build mode allows file edits and shell commands.", B_TRANSLATE("Cancel") , B_TRANSLATE("Switch to Build") , nullptr,
            B_WIDTH_AS_USUAL, B_WARNING_ALERT);
        alert->SetShortcut(0, B_ESCAPE);
        int32 choice = alert->Go();
        if (choice != 1) {
            // Radio mode already marked the clicked item; restore the mark
            // to the mode the engine still has.
            _RefreshModeButton();
            return;
        }
    }

    if (next == current) {
        _RefreshModeButton();
        return;
    }

    engine_->set_mode(active_session_id_, next);
    _ResetModeInapplicableToggles();
    // Mode change re-scopes permissions (write presets Build-only): force
    // the be_app echo so the rebuilt item set and marks follow the new mode
    // even when no flag actually changed.
    be_app->PostMessage(MSG_PERM_SYNC);
    // No injected message here: set_mode queues a notice that rides out with
    // the next submitted prompt (only the last flip survives).
    _RefreshModeButton();
    _UpdateStatusStrip();
}

void
MainWindow::_RefreshModeButton()
{
    if (!mode_menu_) return;
    int index = 0;
    haicode::SessionMode m = haicode::SessionMode::Build;
    if (!active_session_id_.empty() && engine_) {
        m = engine_->get_mode(active_session_id_);
        if (store_.get(active_session_id_))
            last_session_chat_ = m == haicode::SessionMode::Chat;
    }
    index = (m == haicode::SessionMode::Plan) ? 1
          : (m == haicode::SessionMode::Chat) ? 2 : 0;
    if (BMenuItem* it = mode_menu_->ItemAt(index)) it->SetMarked(true);
    // Convergence guard: the engine mode can change without _SetMode (plan
    // approval flips Plan→Build directly), which would leave perm_mode_ —
    // and with it the dropdown's item set and marks — stale. This runs on
    // every mode-change path; a mismatch triggers the be_app echo that
    // re-derives mode, preset, and armed rules.
    if (m != perm_mode_)
        be_app->PostMessage(MSG_PERM_SYNC);
    _ApplyModeUi();
}

void
MainWindow::_SetDirBtnVisible(bool visible)
{
    if (!dir_btn_ || !dir_slot_) return;
    if (dir_btn_visible_ == visible) return;
    dir_btn_visible_ = visible;
    if (!visible) {
        // Pin the slot to the button's last laid-out width so hiding it
        // leaves an empty gap instead of collapsing the toolbar.
        float w = dir_btn_->Bounds().Width();
        if (w <= 0.f) w = dir_btn_->PreferredSize().width;
        dir_slot_->SetExplicitMinSize(BSize(w, B_SIZE_UNSET));
        dir_btn_->Hide();
    } else {
        // Clear the pin so the slot reflows with label changes.
        dir_slot_->SetExplicitMinSize(BSize(B_SIZE_UNSET, B_SIZE_UNSET));
        dir_btn_->Show();
    }
}

void
MainWindow::_SetPermFieldVisible(bool visible)
{
    if (!perm_field_) return;
    if (perm_field_visible_ == visible) return;
    perm_field_visible_ = visible;
    // No width pinning needed: AddGlue() in the prompt row absorbs the
    // freed space, so hiding just tightens the row.
    if (visible)
        perm_field_->Show();
    else
        perm_field_->Hide();
}

void
MainWindow::_ResetModeInapplicableToggles()
{
    // Entering Plan/Chat turns write/bypass toggles off (they are meaningless
    // without write tools) and Chat additionally resets the read toggle (no
    // read tool there). Entering Build resets nothing — write presets are
    // Build-native and the read toggle is live in Build too.
    // be_app owns the state and persists the result.
    if (active_session_id_.empty() || !engine_) return;
    auto mode = engine_->get_mode(active_session_id_);
    if (mode == haicode::SessionMode::Build) return;
    _PostPermFlag(MSG_AUTO_ALLOW_EDITS, false);
    _PostPermFlag(MSG_YOLO, false);
    if (mode == haicode::SessionMode::Chat)
        _PostPermFlag(MSG_READ_EVERYWHERE, false);
}

void
MainWindow::_PostPermFlag(uint32 what, bool on)
{
    // Tagged with the session so be_app scopes the rule change to it — a
    // background session's rules must not follow the selection.
    BMessage m(what);
    m.AddInt32("be:value", on ? B_CONTROL_ON : B_CONTROL_OFF);
    m.AddString("session_id", active_session_id_.c_str());
    be_app->PostMessage(&m);
}

void
MainWindow::_ApplyModeUi()
{
    // Chat has no local access at all, so the working-directory picker is
    // meaningless there. The dir slot keeps its width so the toolbar doesn't
    // shift. The permission selector is equally meaningless in Chat — its
    // only tools (web/todo/ask) all bypass the gate, so nothing can ever
    // prompt — and hides outright (AddGlue absorbs the space).
    haicode::SessionMode cur_mode = haicode::SessionMode::Build;
    if (!active_session_id_.empty() && engine_)
        cur_mode = engine_->get_mode(active_session_id_);
    _SetDirBtnVisible(cur_mode != haicode::SessionMode::Chat);
    _SetPermFieldVisible(cur_mode != haicode::SessionMode::Chat);
    // The sidebar row hides the directory the same way, but only for a
    // session that never ran a Build/Plan turn (project_used is set by the
    // loop thread, so re-read it rather than trusting the row).
    if (session_list_ && !active_session_id_.empty()) {
        bool chat_only = false;
        if (cur_mode == haicode::SessionMode::Chat) {
            auto si = store_.get(active_session_id_);
            chat_only = si && !si->project_used;
        }
        static_cast<SessionListView*>(session_list_)->SetChatOnly(
            active_session_id_, chat_only);
    }
}

std::string
MainWindow::_SelectedReasoningEffort() const
{
    auto* marked = inf_effort_menu_ ? inf_effort_menu_->FindMarked() : nullptr;
    if (!marked) return "";
    return haicode_gui::effort_label_to_value(marked->Label());
}

std::array<std::string, 4>
MainWindow::_InferenceFields() const
{
    return {inf_max_tokens_->Text(), inf_temperature_->Text(),
            inf_top_p_->Text(), inf_max_steps_->Text()};
}

void
MainWindow::_UpdateInferenceDirty()
{
    inf_apply_btn_->SetEnabled(!active_session_id_.empty()
                               && _InferenceFields() != inf_saved_fields_);
}

void
MainWindow::_ApplyInference()
{
    if (active_session_id_.empty() || !engine_) return;

    haicode::InferenceParams p;

    // max_tokens (blank/invalid = unset → provider default).
    if (inf_max_tokens_) {
        std::string s = inf_max_tokens_->Text();
        try { p.max_tokens = std::stoi(s); }
        catch (...) { p.max_tokens = -1; }
        if (p.max_tokens < 1) p.max_tokens = -1;
    }

    // Helper: parse an optional double field. Blank → unset.
    auto parse_opt = [](BTextControl* fld, bool& has, double& val) {
        has = false; val = 0.0;
        if (!fld) return;
        std::string s = fld->Text();
        while (!s.empty() && std::isspace((unsigned char)s.front())) s.erase(s.begin());
        while (!s.empty() && std::isspace((unsigned char)s.back())) s.pop_back();
        if (s.empty()) return;
        try { double v = std::stod(s); if (v >= 0.0) { has = true; val = v; } }
        catch (...) {}
    };
    parse_opt(inf_temperature_, p.has_temperature, p.temperature);
    parse_opt(inf_top_p_,       p.has_top_p,       p.top_p);

    // max_steps (0/blank = unset → agent/config default).
    if (inf_max_steps_) {
        std::string s = inf_max_steps_->Text();
        auto trim = [](std::string& str) {
            while (!str.empty() && std::isspace((unsigned char)str.front())) str.erase(str.begin());
            while (!str.empty() && std::isspace((unsigned char)str.back())) str.pop_back();
        };
        trim(s);
        if (!s.empty()) {
            try { p.max_steps = std::stoi(s); }
            catch (...) { p.max_steps = -1; }
            if (p.max_steps < 1) p.max_steps = -1;
        }
    }

    p.reasoning_effort = _SelectedReasoningEffort();

    engine_->update_inference(active_session_id_, p);

    // Reflect normalized values back into the fields.
    _RestoreInferenceFrom(p);
}

// Fill the Inference tab fields from an InferenceParams (post-Apply normalization).
void
MainWindow::_RestoreInferenceFrom(const haicode::InferenceParams& p)
{
    char buf[32];
    if (inf_max_tokens_) {
        if (p.max_tokens > 0) {
            snprintf(buf, sizeof(buf), "%d", p.max_tokens);
            inf_max_tokens_->SetText(buf);
        } else {
            inf_max_tokens_->SetText("");
        }
    }
    if (inf_temperature_) {
        if (p.has_temperature) {
            snprintf(buf, sizeof(buf), "%.2f", p.temperature);
            inf_temperature_->SetText(buf);
        } else {
            inf_temperature_->SetText("");
        }
    }
    if (inf_top_p_) {
        if (p.has_top_p) {
            snprintf(buf, sizeof(buf), "%.2f", p.top_p);
            inf_top_p_->SetText(buf);
        } else {
            inf_top_p_->SetText("");
        }
    }
    if (inf_max_steps_) {
        if (p.max_steps > 0) {
            snprintf(buf, sizeof(buf), "%d", p.max_steps);
            inf_max_steps_->SetText(buf);
        } else {
            inf_max_steps_->SetText("");
        }
    }
    if (inf_effort_menu_) {
        // A saved value the active server doesn't offer (the session last
        // ran against another model) must not silently become Default:
        // mark the nearest offered setting instead.
        const std::string want = p.reasoning_effort;
        std::vector<std::string> labels;
        for (int32 i = 0; i < inf_effort_menu_->CountItems(); ++i)
            if (auto* it = inf_effort_menu_->ItemAt(i)) labels.push_back(it->Label());
        std::string pick = haicode_gui::effort_value_to_label(want);
        if (std::find(labels.begin(), labels.end(), pick) == labels.end())
            pick = haicode_gui::nearest_effort_label(labels, want);
        if (pick.empty()) pick = "Default";
        for (int32 i = 0; i < inf_effort_menu_->CountItems(); ++i) {
            if (auto* it = inf_effort_menu_->ItemAt(i))
                it->SetMarked(strcmp(it->Label(), pick.c_str()) == 0);
        }
        inf_effort_menu_->SetLabelFromMarked(true);
    }
    inf_saved_fields_ = _InferenceFields();
    _UpdateInferenceDirty();
}

haicode::InferenceParams
MainWindow::_LoadInference() const
{
    haicode::InferenceParams p;

    if (!active_session_id_.empty()) {
        if (auto si = store_.get(active_session_id_)) {
            try {
                auto mj = nlohmann::json::parse(si->model_json, nullptr, false);
                if (mj.is_object()) {
                    if (mj.contains("max_tokens"))
                        p.max_tokens = mj.value("max_tokens", -1);
                    if (mj.contains("temperature")) {
                        p.has_temperature = true;
                        p.temperature = mj.value("temperature", 0.0);
                    }
                    if (mj.contains("top_p")) {
                        p.has_top_p = true;
                        p.top_p = mj.value("top_p", 0.0);
                    }
                    if (mj.contains("max_steps"))
                        p.max_steps = mj.value("max_steps", -1);
                    if (mj.contains("reasoning_effort"))
                        p.reasoning_effort = mj.value("reasoning_effort", "");
                }
            } catch (...) {}
        }
    }
    return p;
}

void
MainWindow::_RestoreInference()
{
    _RestoreInferenceFrom(_LoadInference());
}

static std::string format_tokens(int n)
{
    char buf[32];
    if (n >= 10000) snprintf(buf, sizeof(buf), "%.1fk", n / 1000.0);
    else            snprintf(buf, sizeof(buf), "%d", n);
    return buf;
}

static std::string format_cost(double usd)
{
    char buf[32];
    snprintf(buf, sizeof(buf), "$%.4f", usd);
    return buf;
}

void
MainWindow::_UpdateStatusStrip()
{
    if (!strip_view_) return;

    interrupt_btn_->SetEnabled(engine_running_ && engine_
        && engine_->can_interrupt(active_session_id_));

    // Mode badge
    std::string badge = "[BUILD]";
    if (engine_ && !active_session_id_.empty()) {
        auto m = engine_->get_mode(active_session_id_);
        if (m == haicode::SessionMode::Plan)       badge = "[PLAN]";
        else if (m == haicode::SessionMode::Chat)  badge = "[CHAT]";
    }

    // State glyph + label (glyphs resolved from the strip font at
    // construction — see ResolveStatusGlyphs)
    const auto progress = compaction_progress_.find(active_session_id_);
    const bool compacting = progress != compaction_progress_.end();
    std::string glyph, label;
    if (compacting) {
        glyph = status_glyphs_.compacting;
        label = "compacting context\xe2\x80\xa6";
        if (progress->second >= 0) {
            char pct[16];
            snprintf(pct, sizeof(pct), " %d%%", progress->second);
            label += pct;
        }
    } else if (!engine_running_) {
        glyph = status_glyphs_.idle;
        label = "idle";
    } else if (streaming_state_ == "stopping") {
        glyph = status_glyphs_.thinking;
        label = "stopping\xe2\x80\xa6";
    } else if (!build_call_id_.empty()) {
        glyph = status_glyphs_.building;
        label = "building\xe2\x80\xa6";
    } else if (streaming_state_ == "streaming") {
        glyph = status_glyphs_.streaming;
        label = "streaming\xe2\x80\xa6";
    } else if (streaming_state_ == "tool") {
        glyph = status_glyphs_.tool;
        label = "running tool";
        if (!current_tool_name_.empty()) label += ": " + current_tool_name_;
    } else {
        // thinking / before first token
        glyph = status_glyphs_.thinking;
        label = "thinking\xe2\x80\xa6";
    }
    if (queued_prompts_ > 0)
        label += " (+" + std::to_string(queued_prompts_) + " queued)";

    std::string s = badge + " " + glyph + " " + label;

    // Token + context strip (only if we have data). ↑ is the whole prompt
    // (uncached input + cache reads + cache writes) — cached tokens still
    // fill the request — and "N% cached" is the share served as cache reads.
    haicode::TokenUsage turn_usage;
    turn_usage.input       = last_prompt_input_;
    turn_usage.cache_read  = last_prompt_cache_read_;
    turn_usage.cache_write = last_prompt_cache_write_;
    haicode::TokenUsage session_usage;
    session_usage.input       = session_input_total_;
    session_usage.cache_read  = session_cache_read_;
    session_usage.cache_write = session_cache_write_;
    // Only providers that report cache activity get the readout: local
    // servers report neither bucket and would otherwise show a constant 0%.
    // Keyed on the session so a full-miss turn still shows its 0%.
    const bool show_cache = session_cache_read_ > 0 || session_cache_write_ > 0;
    auto cached = [&](const haicode::TokenUsage& u) -> std::string {
        int pct = haicode::cache_hit_percent(u);
        if (!show_cache || pct < 0) return "";
        return " (" + std::to_string(pct) + "% cached)";
    };
    if (turn_usage.total_input() > 0 || last_prompt_output_ > 0
            || session_usage.total_input() > 0 || provisional_cost_ > 0.0) {
        s += "   last turn: \xe2\x86\x91" + format_tokens(turn_usage.total_input())
           + " \xe2\x86\x93" + format_tokens(last_prompt_output_)
           + cached(turn_usage)
           + "   session: \xe2\x86\x91" + format_tokens(session_usage.total_input())
           + " \xe2\x86\x93" + format_tokens(session_output_total_)
           + cached(session_usage);
        // While a request streams its estimated cost rides on top of the
        // persisted total, marked "~" until the real usage replaces it.
        const double shown_cost = session_cost_ + provisional_cost_;
        if (shown_cost > 0.0)
            s += "  " + std::string(provisional_cost_ > 0.0 ? "~" : "")
               + format_cost(shown_cost);
    }
    if (current_context_tokens_ > 0) {
        s += "   context: " + format_tokens(current_context_tokens_);
        if (max_context_ > 0) {
            int pct = (max_context_ > 0)
                      ? std::min(100, (int)(current_context_tokens_ * 100LL / max_context_))
                      : 0;
            char pctbuf[16];
            snprintf(pctbuf, sizeof(pctbuf), "%d%%", pct);
            s += " / " + format_tokens(max_context_) + " (" + pctbuf + ")";
        }
    } else if (max_context_ > 0) {
        // No live usage yet — still show the window size so the indicator
        // isn't blank before the first turn / on providers that omit usage.
        s += "   context: \xe2\x80\x94 / " + format_tokens(max_context_);
    }

    // The glyph follows the "[BUILD] " badge; tell the strip which bytes
    // to draw in the emoji font.
    strip_view_->SetText(s.c_str());
    strip_view_->SetGlyphRange(badge.size() + 1, (int32)glyph.size());

    if (compact_btn_)
        compact_btn_->SetEnabled(!compacting && !engine_running_
                                 && !active_session_id_.empty());
}

void
MainWindow::_UpdateMaxContext()
{
    if (!engine_) { max_context_ = 0; return; }
    // default_model_ / default_provider_ are the sources of truth — see _NewSession.
    std::string pid = default_provider_;
    std::string mid = default_model_;

    // Capability discovery runs on every selection change, before any of
    // the context early-outs below: a user with a context override still
    // needs the server's vision/tool/effort report.
    _DiscoverModelCaps();

    // Sync fast path: config override → provider cache (no I/O) → prefix
    // table. Shown immediately so the meter always tracks the selection.
    const auto registry = engine_->providers();
    auto provider = registry->get(pid);
    const auto overrides = engine_->model_overrides();
    int override_ctx = haicode::user_context_window(mid, overrides->contexts);
    int peeked = provider ? provider->peek_model_context(mid) : 0;
    // Cache hits outrank the prefix table, mirroring get_context_window's
    // tier order (user entry → discovered → table).
    max_context_ = (override_ctx > 0) ? override_ctx
                 : (peeked     > 0) ? peeked
                 : haicode::get_context_window(pid, mid, overrides->contexts);
    _UpdateStatusStrip();

    // Async discovery: without an override or cache hit, ask the provider on a
    // detached thread (Ollama /api/show, llama.cpp /props, LM Studio native
    // models — each a blocking HTTP fetch that must never run on the looper).
    // The reply corrects a provisional prefix-table value because live
    // discovery outranks the table (see get_context_window tier 2).
    if (override_ctx > 0 || !provider || peeked > 0)
        return;

    // Keep the provider alive even if a save swaps the registry during the fetch.
    std::shared_ptr<haicode::Provider> prov = provider;
    BMessenger msgr(this);
    std::thread([prov, pid, mid, msgr]() {
        int ctx = prov->get_model_context(mid);
        BMessage reply(MSG_MODEL_CONTEXT);
        reply.AddString("provider_id", pid.c_str());
        reply.AddString("model_id",     mid.c_str());
        reply.AddInt32("context",       ctx);
        msgr.SendMessage(&reply);
    }).detach();
}

void
MainWindow::_DiscoverModelCaps()
{
    if (!engine_) return;
    const std::string pid = default_provider_;
    const std::string mid = default_model_;
    auto prov = engine_->providers()->get(pid);
    if (!prov) return;

    // One worker at a time, tracked in caps_worker_ so QuitRequested can
    // join it. The worker holds a provider reference (never a reference
    // into this window) and talks back only through the messenger. The
    // generation stamp lets the handler drop a reply already in flight
    // across a provider/model switch.
    std::lock_guard<std::mutex> lock(caps_worker_mu_);
    if (caps_worker_.joinable()) caps_worker_.join();
    const uint32 gen = ++caps_generation_;
    BMessenger msgr(this);
    caps_worker_ = std::thread([prov, pid, mid, gen, msgr]() {
        haicode::ModelCapabilities c = prov->get_model_capabilities(mid);
        BMessage reply(MSG_MODEL_CAPS);
        reply.AddInt32("generation", static_cast<int32>(gen));
        reply.AddString("provider_id", pid.c_str());
        reply.AddString("model_id",     mid.c_str());
        reply.AddInt32("vision",         c.vision);
        reply.AddInt32("supports_tools", c.supports_tools);
        reply.AddInt32("supports_thinking", c.supports_thinking);
        reply.AddBool("effort_reported", c.effort_levels_reported);
        for (const auto& lvl : c.effort_levels)
            reply.AddString("effort_level", lvl.c_str());
        msgr.SendMessage(&reply);
    });
}

void
MainWindow::_RefreshEffortMenu()
{
    if (!inf_effort_menu_) return;

    // Remember what was chosen BEFORE clearing the menu — the marked item is
    // about to be deleted. This is the value the engine currently sends.
    const std::string chosen = _SelectedReasoningEffort();

    // What to show is decided by the server's report (see effort_menu_labels).
    const std::vector<std::string> labels =
        haicode_gui::effort_menu_labels(model_caps_);

    // Rebuild. Removing the marked item drops the radio mark, so re-apply it
    // after; SetLabelFromMarked keeps the field's text in sync.
    for (int32 i = inf_effort_menu_->CountItems() - 1; i >= 0; --i) {
        auto* it = inf_effort_menu_->RemoveItem(i);
        if (it) delete it;
    }
    for (const auto& lbl : labels) {
        auto* it = new BMenuItem(lbl.c_str(), new BMessage(MSG_REASONING_SELECTED));
        inf_effort_menu_->AddItem(it);
    }

    // Re-mark. A chosen Default/Off always survives. A chosen level that is
    // still offered survives. One that vanished lands on the nearest offered
    // level — never on Default.
    std::string marked = chosen;
    if (std::find(labels.begin(), labels.end(),
                  haicode_gui::effort_value_to_label(chosen)) == labels.end())
        marked = haicode_gui::effort_label_to_value(
            haicode_gui::nearest_effort_label(labels, chosen));
    for (int32 i = 0; i < inf_effort_menu_->CountItems(); ++i) {
        auto* it = inf_effort_menu_->ItemAt(i);
        if (!it) continue;
        std::string lv = haicode_gui::effort_label_to_value(it->Label());
        if (lv == marked && (marked != "" || it->Label()[0] == 'D')) {
            it->SetMarked(true);
            break;
        }
    }
    inf_effort_menu_->SetLabelFromMarked(true);
}

void
MainWindow::_ApplyThinkingDisplay()
{
    if (!chat_view_ || !engine_) return;
    // Map the config string onto the ChatView display mode; empty or
    // unrecognized values fall back to "off" (the default). Copy the value
    // out of the shared config — binding a reference here would dangle once
    // the temporary shared_ptr released its copy.
    const std::string td = engine_->config_for(project_dir_)->merged.thinking_display;
    ThinkingDisplay d = ThinkingDisplay::AlwaysCollapsed;
    if (td == "on")
        d = ThinkingDisplay::AlwaysExpanded;
    else if (td == "on_while_thinking")
        d = ThinkingDisplay::ExpandedWhileStreaming;
    chat_view_->SetThinkingDisplay(d);
}

void
MainWindow::_FetchModels()
{
    // A load is now in flight; a dropdown click won't re-trigger it.
    models_load_failed_ = false;

    // Immediately reset the model dropdown so the user isn't shown the
    // previous provider's models with a stale mark while the fetch is
    // in flight. default_model_ is preserved so that if the fetch fails
    // or returns no matches, the next session still uses a sensible
    // value.
    model_menu_->Publish({SnapshotMenu::Placeholder("(loading…)")}, 0,
                         default_provider_, BMessenger(this));
    model_menu_->UpdateLabel(model_field_);

    BMessage fwd(MSG_FETCH_MODELS);
    fwd.AddString("provider_id", default_provider_.c_str());
    be_app->PostMessage(&fwd);
}

void
MainWindow::_ApplyProviderModelToActiveSession()
{
    // Provider/model dropdowns changed — patch the active session so the next
    // prompt uses the new values. Without this, the dropdown only affects
    // sessions created afterwards; users expect the switch to take effect
    // immediately on the session they're looking at.
    if (!engine_ || active_session_id_.empty()) return;
    engine_->update_provider_model(active_session_id_, default_provider_, default_model_);
}

void
MainWindow::_PersistProviderModel()
{
    // Mirror the current dropdowns into the global config so they survive
    // restart. Posted to be_app, which owns the ConfigLoader and JSON file.
    BMessage pm(MSG_PERSIST_PM);
    pm.AddString("provider", default_provider_.c_str());
    pm.AddString("model",    default_model_.c_str());
    be_app->PostMessage(&pm);
}

void
MainWindow::_HandleAskUserReq(BMessage* msg)
{
    const char* question = nullptr;
    const char* call_id = nullptr;
    msg->FindString("question", &question);
    msg->FindString("call_id", &call_id);
    if (!question || !call_id) return;

    // Collect repeated "option" strings into a vector.
    std::vector<BString> options;
    int32 i = 0;
    const char* opt = nullptr;
    while (msg->FindString("option", i, &opt) == B_OK) {
        options.push_back(BString(opt));
        ++i;
    }

    AskUserWindow* w = new AskUserWindow(
        BString(question),
        options,
        BString(active_session_id_.c_str()),
        BString(call_id),
        BMessenger(this)
    );
    w->Show();
}

void
MainWindow::_HandleAskUserReply(BMessage* msg)
{
    const char* call_id = nullptr;
    const char* session_id = nullptr;
    const char* answer = nullptr;
    bool cancelled = false;

    msg->FindString("call_id", &call_id);
    msg->FindString("session_id", &session_id);
    msg->FindBool("cancelled", &cancelled);
    if (!cancelled)
        msg->FindString("answer", &answer);

    if (!call_id || !engine_) return;
    std::string sid = session_id ? session_id : active_session_id_;

    // Empty answer on cancel so the model sees a clear signal.
    std::string reply = cancelled ? "(user cancelled the question)"
                                  : (answer ? answer : "");
    engine_->reply_to_ask(sid, call_id, reply);
}

