#include "source_watcher.h"

#include <algorithm>
#include <cstring>

#ifdef _WIN32
#include <windows.h>
#include <objbase.h>
#endif

namespace audio {

    bool SameSources(const SourceScan& a, const SourceScan& b) {
        return a.virtual_cable_installed == b.virtual_cable_installed &&
            std::equal(a.capture_devices.begin(), a.capture_devices.end(),
                b.capture_devices.begin(), b.capture_devices.end(),
                [](const DeviceInfo& x, const DeviceInfo& y) {
                    return x.name == y.name && std::memcmp(&x.id, &y.id, sizeof(x.id)) == 0;
                }) &&
            std::equal(a.apps.begin(), a.apps.end(), b.apps.begin(), b.apps.end(),
                [](const AppInfo& x, const AppInfo& y) { return x.pid == y.pid && x.name == y.name; });
    }

    bool SameSenders(const std::vector<NetworkSenderInfo>& a, const std::vector<NetworkSenderInfo>& b) {
        return std::equal(a.begin(), a.end(), b.begin(), b.end(),
            [](const NetworkSenderInfo& x, const NetworkSenderInfo& y) {
                return x.device_id == y.device_id && x.name == y.name;
            });
    }

    void SourceWatcher::Start(std::chrono::milliseconds interval) {
        if (thread_.joinable()) return;
        stop_ = false;
        thread_ = std::thread([this, interval] { ThreadMain(interval); });
    }

    void SourceWatcher::Stop() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        cv_.notify_all();
        if (thread_.joinable()) thread_.join();
    }

    void SourceWatcher::Refresh() {
        SourceScan scan = scan_();
        std::lock_guard<std::mutex> lock(mutex_);
        latest_ = std::move(scan);
        ++refreshes_;
    }

    SourceScan SourceWatcher::Latest() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return latest_;
    }

    void SourceWatcher::ThreadMain(std::chrono::milliseconds interval) {
#ifdef _WIN32
        const bool com_initialized = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
#endif
        std::unique_lock<std::mutex> lock(mutex_);
        while (!cv_.wait_for(lock, interval, [&] { return stop_; })) {
            const uint32_t refreshes = refreshes_;
            lock.unlock();
            SourceScan scan = scan_();
            lock.lock();
            // A refresh that finished meanwhile is newer than this scan.
            if (refreshes == refreshes_) latest_ = std::move(scan);
        }
        lock.unlock();
#ifdef _WIN32
        if (com_initialized) CoUninitialize();
#endif
    }

}
