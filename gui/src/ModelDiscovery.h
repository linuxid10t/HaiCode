#pragma once

#include <Messenger.h>
#include <haicode/provider.h>

#include <condition_variable>
#include <mutex>
#include <optional>
#include <thread>

class ModelDiscovery {
public:
    struct Request {
        std::shared_ptr<haicode::Provider> provider;
        std::string model;
        bool want_context;
        int64 generation;
        BMessenger target;
    };

    ModelDiscovery();
    ~ModelDiscovery();
    void Submit(Request request);
    void Stop();
    void Join();

private:
    void _Run();

    std::mutex mutex_;
    std::condition_variable cv_;
    std::optional<Request> pending_;
    haicode::Provider* active_provider_ = nullptr;
    std::string active_model_;
    std::atomic<bool> cancel_{false};
    bool stopped_ = false;
    std::thread worker_;
};
