// Model discovery in MainWindow (gui/src/ModelDiscovery.cpp): a slow probe
// never blocks the window looper, a reply only lands on the selection and
// generation it was requested for, and the latest reply updates the context
// meter and the effort menu together.
#include "MainWindow.h"
#include "Messages.h"
#include "ModelDiscovery.h"
#include "Glyphs.h"
#include "SnapshotMenu.h"

#include <haicode/engine.h>
#include <haicode/events.h>

#include <Application.h>
#include <Handler.h>
#include <Menu.h>
#include <MenuField.h>
#include <MenuItem.h>
#include <MessageQueue.h>
#include <StringView.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>

namespace {

#define REQUIRE(condition) do { \
    if (!(condition)) { \
        std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
        std::exit(1); \
    } \
} while (0)

// A provider whose discovery reply is held until the test releases it.
class ScriptedProvider : public haicode::Provider {
public:
    std::string id() const override { return id_; }
    void stream(const haicode::LLMRequest&, haicode::StreamCallbacks cbs,
                const std::string& = "") override {
        if (cbs.on_error) cbs.on_error("not used in this test");
    }
    void cancel(const std::string& = "") override {}
    std::vector<std::string> list_models(std::string& error) override {
        error.clear();
        return {"m-fast", "m-slow", "m-switch"};
    }
    int peek_model_context(const std::string& model) const override {
        std::lock_guard lock(mu_);
        // m-fast carries its context on the model list (vLLM-style), so it
        // is known before any native probe and that value is authoritative.
        return model == "m-fast" ? 8192 : 0;
    }
    haicode::ModelCapabilities peek_model_capabilities(const std::string& model) const override {
        std::lock_guard lock(mu_);
        return published_.count(model) ? published_[model].capabilities
                                       : haicode::ModelCapabilities{};
    }
    haicode::ModelDiscoveryResult discover_model(const std::string& model, bool want_context,
            const std::atomic<bool>* cancel) const override {
        {
            std::unique_lock lock(mu_);
            probes_++;
            cv_.notify_all();
            // Held until the test releases it, or the caller goes away.
            cv_.wait(lock, [&] { return released_ || (cancel && cancel->load()); });
            if (cancel && cancel->load()) return {};
        }
        haicode::ModelDiscoveryResult r;
        if (model == "m-fast") {
            r.context = 8192;
            r.capabilities.effort_levels_reported = true;
            r.capabilities.effort_levels = {"low", "medium", "high"};
        } else if (model == "m-slow") {
            r.context = want_context ? 32768 : 0;
            r.capabilities.vision = 1;
            r.capabilities.effort_levels_reported = true;
            r.capabilities.effort_levels = {"low", "high"};
        } else {
            r.capabilities.effort_levels_reported = true;
            r.capabilities.supports_thinking = 1;  // On/Off-only template
        }
        std::lock_guard lock(mu_);
        published_[model] = r;
        return r;
    }
    // Test hooks.
    int wait_for_probe(int count) {
        std::unique_lock lock(mu_);
        return cv_.wait_for(lock, std::chrono::seconds(3),
                            [&] { return probes_ >= count; }) ? probes_ : -1;
    }
    void release() {
        std::lock_guard lock(mu_);
        released_ = true;
        cv_.notify_all();
    }
    void hold() {
        std::lock_guard lock(mu_);
        released_ = false;
    }
    int probes() {
        std::lock_guard lock(mu_);
        return probes_;
    }
private:
    std::string id_ = "anthropic";
    mutable std::mutex mu_;
    mutable std::condition_variable cv_;
    mutable int probes_ = 0;
    mutable bool released_ = false;
    mutable std::map<std::string, haicode::ModelDiscoveryResult> published_;
};

class Fence : public BHandler {
public:
    void MessageReceived(BMessage* m) override { m->SendReply(B_REPLY); }
};

// Enter and return with the window locked; everything queued before the
// fence has been dispatched on the window thread when the reply arrives.
void Drain(MainWindow& window, const BMessenger& fence)
{
    window.Unlock();
    BMessage request(1), reply;
    REQUIRE(fence.SendMessage(&request, &reply, 3000000, 3000000) == B_OK);
    REQUIRE(window.Lock());
}

// True when the window processed the fence within `ms`: proves the looper
// is not blocked inside a discovery join.
bool Responsive(MainWindow& window, const BMessenger& fence, int ms)
{
    window.Unlock();
    BMessage request(1), reply;
    const status_t r = fence.SendMessage(&request, &reply, ms * 1000, ms * 1000);
    REQUIRE(window.Lock());
    return r == B_OK;
}

std::string MarkedLabel(MainWindow& window, const char* name)
{
    auto* field = dynamic_cast<BMenuField*>(window.FindView(name));
    REQUIRE(field && field->Menu());
    auto* marked = field->Menu()->FindMarked();
    return marked ? marked->Label() : "";
}

std::string Status(MainWindow& window)
{
    auto* strip = dynamic_cast<haicode_gui::StatusStripView*>(window.FindView("status_strip"));
    REQUIRE(strip);
    return strip->Text();
}

// Publish the scripted model list into the window the way HaiCodeApp does
// after a fetch (MSG_MODELS_LOADED), so the snapshot menu can accept clicks.
void PublishModels(MainWindow& window)
{
    window.RebuildProviderMenu({{"anthropic", {"anthropic", "anthropic", "", ""}}});
    auto* request = be_app->MessageQueue()->FindMessage(MSG_FETCH_MODELS, 0);
    REQUIRE(request && request->GetInt64("model_request", 0) > 0);
    BMessage loaded(*request);
    loaded.what = MSG_MODELS_LOADED;
    for (const char* m : {"m-fast", "m-slow", "m-switch"})
        loaded.AddString("model", m);
    window.MessageReceived(&loaded);
}

// Click a model in the published snapshot menu, exactly as the real popup
// delivers it: the item's own message, with the snapshot revision attached.
void SelectModel(MainWindow& window, const std::string& model)
{
    auto* field = dynamic_cast<BMenuField*>(window.FindView("model_field"));
    REQUIRE(field);
    auto* menu = dynamic_cast<SnapshotMenu*>(field->Menu());
    REQUIRE(menu);
    REQUIRE(menu->Select("model_id", model));
    menu->UpdateLabel(field);
    BMessage click(MSG_MODEL_SELECTED);
    // Reuse the entry's message so Accept() sees the revision and provider.
    menu->AddDynamicItem(BMenu::B_INITIAL_ADD);
    for (int32 i = 0; i < menu->CountItems(); ++i) {
        auto* item = menu->ItemAt(i);
        if (!item || !item->Message()) continue;
        const char* id = nullptr;
        if (item->Message()->FindString("model_id", &id) == B_OK && id == model) {
            click = *item->Message();
            break;
        }
    }
    window.MessageReceived(&click);
}

}  // namespace

int main()
{
    BApplication app("application/x-vnd.haicode-test-model-discovery");
    haicode::Database db(":memory:");
    db.migrate();
    haicode::SessionStore store(db);
    auto registry = std::make_shared<haicode::ProviderRegistry>();
    auto scripted = std::make_shared<ScriptedProvider>();
    registry->register_provider(scripted);
    haicode::ToolRegistry tools;
    haicode::PermissionGate permissions;
    haicode::SessionEventBus bus;
    haicode::AppConfig config;
    haicode::SessionEngine engine(store, *registry, tools, permissions, bus, config);
    engine.set_providers(registry);

    ModelDiscovery discovery;
    const auto sid = engine.create_session("/tmp", "", "m-slow", "anthropic");
    REQUIRE(!sid.empty());
    auto* window = new MainWindow(engine, store, "/tmp", "m-slow", "anthropic", sid, false, false,
                                  &discovery);
    Fence handler;
    window->AddHandler(&handler);
    const BMessenger fence(&handler, window);
    window->Hide();
    window->Show();
    REQUIRE(window->Lock());

    // Publish the model list so selections are accepted.
    PublishModels(*window);
    Drain(*window, fence);

    // --- 1. A slow probe must not block the looper -------------------------
    REQUIRE(scripted->wait_for_probe(1) >= 1);
    REQUIRE(Responsive(*window, fence, 2000));
    // The provisional state is "unknown capabilities", never the previous
    // selection's report.
    REQUIRE(MarkedLabel(*window, "effort_field") == "Default");
    std::printf("[OK] slow discovery does not block the window looper\n");

    // --- 2. Stale replies are dropped; the latest lands both values --------
    // Switch to m-fast while m-slow's probe is held. The switch itself must
    // return promptly, and the held m-slow reply must never be applied.
    const auto t0 = std::chrono::steady_clock::now();
    SelectModel(*window, "m-fast");
    const auto switch_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    REQUIRE(switch_ms < 1500);
    // The pending m-fast request reuses nothing: release the held probe so
    // the worker can move on to it. m-fast's context came from the model
    // list, so only its capabilities needed discovering.
    scripted->release();
    // The worker must RUN m-fast's probe AND post its reply before the menu
    // can reflect it. A looper drain only proves the window is idle, not that
    // the worker thread got there, and the reply is posted from the worker —
    // so poll the menu under a deadline rather than assume a fixed drain count.
    // The provisional menu is the FULL label set (it also contains Medium),
    // so the signal that m-fast's report landed is Max going away.
    REQUIRE(scripted->wait_for_probe(2) >= 2);
    {
        auto* field = dynamic_cast<BMenuField*>(window->FindView("effort_field"));
        REQUIRE(field);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (field->Menu()->FindItem("Max") && std::chrono::steady_clock::now() < deadline)
            Drain(*window, fence);
    }
    Drain(*window, fence);
    REQUIRE(Status(*window).find("8192") != std::string::npos);
    // Capabilities for m-fast DID arrive with the reply: it offers levels.
    {
        auto* field = dynamic_cast<BMenuField*>(window->FindView("effort_field"));
        REQUIRE(field);
        REQUIRE(field->Menu()->FindItem("Medium") != nullptr);
        REQUIRE(field->Menu()->FindItem("Max") == nullptr);
    }
    std::printf("[OK] switching models during a slow probe is prompt and live\n");

    // --- 3. A → B → A: an old reply for the SAME model is still dropped ---
    scripted->hold();
    SelectModel(*window, "m-slow");
    REQUIRE(scripted->wait_for_probe(2) >= 2);
    SelectModel(*window, "m-fast");
    // Re-select m-slow. Its earlier in-flight probe belongs to an older
    // generation; the worker must NOT deliver it under the newer one, and
    // instead runs a fresh probe for the new request.
    SelectModel(*window, "m-slow");
    // Release the old probe; the fresh one must then start on its own.
    scripted->release();
    REQUIRE(scripted->wait_for_probe(3) >= 3);
    Drain(*window, fence);
    Drain(*window, fence);
    Drain(*window, fence);
    // Whatever lands must be self-consistent: m-slow's values together.
    const auto status = Status(*window);
    const auto marked = MarkedLabel(*window, "effort_field");
    // 32768 is rendered abbreviated by the meter's format helper.
    REQUIRE(status.find("32.8k") != std::string::npos);
    REQUIRE(marked == "Default" || marked == "Off" || marked == "Low" || marked == "High");
    std::printf("[OK] re-selecting a model mid-probe lands one consistent reply\n");

    // --- 4. Requested effort survives a rebuild (finding 3) ----------------
    {
        // The user explicitly picks High on m-slow (which offers it).
        auto* field = dynamic_cast<BMenuField*>(window->FindView("effort_field"));
        REQUIRE(field);
        auto* high = field->Menu()->FindItem("High");
        REQUIRE(high && high->Message());
        BMessage chosen(*high->Message());
        window->MessageReceived(&chosen);
        REQUIRE(MarkedLabel(*window, "effort_field") == "High");

        // Switch to a model that reports no levels. The discovery reply
        // rebuilds the menu; the requested High must survive the rebuild
        // (this provider is not llama.cpp, so the request is shown as-is
        // rather than mapped down).
        SelectModel(*window, "m-switch");
        Drain(*window, fence);
        Drain(*window, fence);
        REQUIRE(MarkedLabel(*window, "effort_field") == "High");

        // An unrelated inference save must not lose or alter the request.
        BMessage apply(MSG_APPLY_INFERENCE);
        window->MessageReceived(&apply);
        REQUIRE(MarkedLabel(*window, "effort_field") == "High");

        // Back on m-slow the requested High is still what is sent.
        SelectModel(*window, "m-slow");
        Drain(*window, fence);
        Drain(*window, fence);
        REQUIRE(MarkedLabel(*window, "effort_field") == "High");
    }
    std::printf("[OK] the requested effort survives menu rebuilds and saves\n");

    window->RemoveHandler(&handler);
    REQUIRE(window->QuitRequested());
    window->Quit();
    discovery.Stop();
    discovery.Join();
    std::printf("All model discovery tests passed\n");
    return 0;
}
