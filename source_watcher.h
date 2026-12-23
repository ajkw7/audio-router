#pragma once

#include "audio_engine.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace audio {

    // Everything that is slow to look up and can appear or go away while AudioRouter runs.
    struct SourceScan {
        std::vector<DeviceInfo> capture_devices;
        std::vector<AppInfo> apps;
        bool virtual_cable_installed = false;
    };
    bool SameSources(const SourceScan& a, const SourceScan& b);
    bool SameSenders(const std::vector<NetworkSenderInfo>& a, const std::vector<NetworkSenderInfo>& b);

    // Repeats a slow scan on its own thread, so that the UI only ever reads the last result.
    class SourceWatcher {
    public:
        using ScanFn = std::function<SourceScan()>;

        explicit SourceWatcher(ScanFn scan) : scan_(std::move(scan)) {}
        ~SourceWatcher() { Stop(); }

        SourceWatcher(const SourceWatcher&) = delete;
        SourceWatcher& operator=(const SourceWatcher&) = delete;

        void Start(std::chrono::milliseconds interval);
        void Stop();

        // Scans on the calling thread, for when the user asked for it.
        void Refresh();
        SourceScan Latest() const;

    private:
        void ThreadMain(std::chrono::milliseconds interval);

        const ScanFn scan_;
        mutable std::mutex mutex_;
        std::condition_variable cv_;
        std::thread thread_;
        bool stop_ = false;
        uint32_t refreshes_ = 0;
        SourceScan latest_;
    };

    // Gives each thing in the UI a number that stays the same while lists around it change.
    class StableIds {
    public:
        uint32_t For(const std::string& key) {
            auto [it, added] = ids_.try_emplace(key, next_);
            if (added) ++next_;
            return it->second;
        }

    private:
        std::unordered_map<std::string, uint32_t> ids_;
        uint32_t next_ = 1;
    };

}
