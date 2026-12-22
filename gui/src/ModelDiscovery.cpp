#include "ModelDiscovery.h"
#include "Messages.h"

#include <Message.h>

ModelDiscovery::ModelDiscovery()
    : worker_([this] { _Run(); })
{
}

ModelDiscovery::~ModelDiscovery()
{
    Stop();
    Join();
}

void ModelDiscovery::Submit(Request request)
{
    {
        std::lock_guard lock(mutex_);
        if (stopped_) return;
        if (active_provider_ && (active_provider_ != request.provider.get()
                || active_model_ != request.model))
            cancel_.store(true);
        if (request.provider) pending_ = std::move(request);
        else pending_.reset();
    }
    cv_.notify_one();
}

void ModelDiscovery::Stop()
{
    {
        std::lock_guard lock(mutex_);
        stopped_ = true;
        pending_.reset();
        cancel_.store(true);
    }
    cv_.notify_one();
}

void ModelDiscovery::Join()
{
    if (worker_.joinable()) worker_.join();
}

void ModelDiscovery::_Run()
{
    for (;;) {
        std::unique_lock lock(mutex_);
        cv_.wait(lock, [this] { return stopped_ || pending_.has_value(); });
        if (stopped_) return;
        Request request = std::move(*pending_);
        pending_.reset();
        active_provider_ = request.provider.get();
        active_model_ = request.model;
        cancel_.store(false);
        lock.unlock();

        haicode::ModelDiscoveryResult result;
        try {
            result = request.provider->discover_model(request.model, request.want_context, &cancel_);
        } catch (...) {
            // Leave the provisional selection in place if a provider threw.
        }

        lock.lock();
        // A same-key refresh may reuse this result only when the probe was
        // started no earlier than the pending request: a result obtained for
        // an abandoned selection must never be delivered under a newer
        // generation. Anything else pending stays queued for a fresh probe.
        bool deliver = !stopped_ && !cancel_.load();
        if (deliver && pending_ && pending_->provider == request.provider
                && pending_->model == request.model
                && request.generation <= pending_->generation
                && (request.want_context || !pending_->want_context || result.context > 0)) {
            request = std::move(*pending_);
            pending_.reset();
        } else if (deliver && pending_) {
            deliver = false;
        }
        active_provider_ = nullptr;
        lock.unlock();
        if (!deliver) continue;

        const auto& caps = result.capabilities;
        BMessage reply(MSG_MODEL_DISCOVERED);
        reply.AddInt64("generation", request.generation);
        reply.AddString("model_id", request.model.c_str());
        reply.AddInt32("context", result.context);
        reply.AddInt32("vision", caps.vision);
        reply.AddInt32("supports_tools", caps.supports_tools);
        reply.AddInt32("supports_thinking", caps.supports_thinking);
        reply.AddBool("effort_reported", caps.effort_levels_reported);
        for (const auto& level : caps.effort_levels)
            reply.AddString("effort_level", level.c_str());
        request.target.SendMessage(&reply, static_cast<BHandler*>(nullptr), 100000);
    }
}
