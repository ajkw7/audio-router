#define MINIAUDIO_IMPLEMENTATION
#define MA_COINIT_VALUE 0x2
#ifdef _MSC_VER
#pragma warning(disable : 4005)
#endif
#include "audio_internal.h"
#include "config_store.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <iostream>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <objbase.h>
#endif

namespace audio {

    const char* ChannelTypeName(ChannelType t) {
        switch (t) {
        case ChannelType::BuiltinSpeaker: return "Built-in Speaker";
        case ChannelType::Wired:          return "Wired";
        case ChannelType::Bluetooth:      return "Bluetooth";
        default:                          return "Unknown";
        }
    }

    const char* ChannelTypeIcon(ChannelType t) {
        switch (t) {
        case ChannelType::BuiltinSpeaker: return "\xF0\x9F\x94\x8A";
        case ChannelType::Wired:          return "\xF0\x9F\x94\x8C";
        case ChannelType::Bluetooth:      return "BT";
        default:                          return "\xE2\x99\xAA";
        }
    }

    static std::string ToLower(const char* s) {
        std::string out(s ? s : "");
        std::transform(out.begin(), out.end(), out.begin(),
            [](unsigned char c) { return (char)std::tolower(c); });
        return out;
    }

    static bool Contains(const std::string& hay, const char* needle) {
        return hay.find(needle) != std::string::npos;
    }

    ChannelType AudioEngine::ClassifyDevice(const char* name) {
        std::string n = ToLower(name);

        if (Contains(n, "bluetooth") || Contains(n, "bt ") || Contains(n, "a2dp") ||
            Contains(n, "airpods") || Contains(n, "hands-free") || Contains(n, "hfp")) {
            return ChannelType::Bluetooth;
        }
        if (Contains(n, "built-in") || Contains(n, "internal") || Contains(n, "laptop") ||
            Contains(n, "macbook") || (Contains(n, "speaker") && !Contains(n, "usb") &&
                !Contains(n, "external"))) {
            return ChannelType::BuiltinSpeaker;
        }
        if (Contains(n, "usb") || Contains(n, "headphone") || Contains(n, "jack") ||
            Contains(n, "line out") || Contains(n, "hdmi") || Contains(n, "external") ||
            Contains(n, "digital")) {
            return ChannelType::Wired;
        }
        return ChannelType::Unknown;
    }

    AudioEngine::AudioEngine()
        : router_journal_(std::make_shared<config::RouterStateJournal>()) {
    }
    AudioEngine::~AudioEngine() { Shutdown(); }

    bool AudioEngine::Init() {
        if (ma_context_init(nullptr, 0, nullptr, &context_) != MA_SUCCESS) {
            std::cerr << "[audio] failed to init miniaudio context\n";
            return false;
        }
        context_initialized_ = true;

#ifdef _WIN32
        HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        com_initialized_ = SUCCEEDED(hr);
#endif
        platform_watcher_ = CreatePlatformWatcher(&endpoints_changed_);
        return true;
    }

    void AudioEngine::Shutdown() {
        StopMixerThread();
        SetBlockDirectAudio(false);
        DisableVirtualCable();
        StopNetworkServer();

        DestroyPlatformWatcher(platform_watcher_);

        std::vector<std::shared_ptr<IInputSource>> old_inputs;
        std::vector<std::shared_ptr<Output>> old_outputs;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            active_snapshot_.store(nullptr, std::memory_order_release);
            old_inputs = std::move(inputs_);
            old_outputs = std::move(outputs_);
            inputs_.clear();
            outputs_.clear();
            channels_.clear();
            input_controls_.clear();
        }
        for (auto& in : old_inputs) {
            if (in) in->Stop();
        }
        for (auto& out : old_outputs) {
            if (out) out->Stop();
        }
        old_inputs.clear();
        old_outputs.clear();

        if (context_initialized_) {
            ma_context_uninit(&context_);
            context_initialized_ = false;
        }
#ifdef _WIN32
        if (com_initialized_) {
            CoUninitialize();
            com_initialized_ = false;
        }
#endif
    }

    // ma_context_get_devices returns memory that the next call reuses. The callback form is safe on
    // several threads at once.
    std::vector<DeviceInfo> AudioEngine::EnumerateDevices(ma_device_type type) {
        std::vector<DeviceInfo> result;
        if (!context_initialized_) return result;

        struct Request {
            ma_device_type type;
            std::vector<DeviceInfo>* devices;
        } request{ type, &result };
        const ma_result status = ma_context_enumerate_devices(&context_,
            [](ma_context*, ma_device_type device_type, const ma_device_info* device, void* user) -> ma_bool32 {
                auto* req = static_cast<Request*>(user);
                if (device_type == req->type) {
                    DeviceInfo info;
                    info.id = device->id;
                    info.name = device->name;
                    info.is_default = device->isDefault;
                    info.type = ClassifyDevice(device->name);
                    req->devices->push_back(std::move(info));
                }
                return MA_TRUE;
            }, &request);
        if (status != MA_SUCCESS) result.clear();
        return result;
    }

    std::vector<DeviceInfo> AudioEngine::EnumerateCaptureDevices() {
        return EnumerateDevices(ma_device_type_capture);
    }

    std::vector<DeviceInfo> AudioEngine::EnumeratePlaybackDevices() {
        return EnumerateDevices(ma_device_type_playback);
    }

    void AudioEngine::SetNetworkLatencyMs(uint32_t ms) {
        network_latency_ms_.store(std::clamp(ms, 10u, 100u), std::memory_order_relaxed);
    }

    uint32_t AudioEngine::NetworkLatencyMs() const {
        return network_latency_ms_.load(std::memory_order_relaxed);
    }

    uint32_t AudioEngine::AddInput(const DeviceInfo& device) {
        // Reject stale or fabricated IDs before entering the platform's open
        // path, which may wait indefinitely for a disconnected endpoint.
        const auto available = EnumerateCaptureDevices();
        if (std::none_of(available.begin(), available.end(), [&](const DeviceInfo& candidate) {
            return std::memcmp(&candidate.id, &device.id, sizeof(device.id)) == 0;
        })) return 0;
        uint32_t id = 0;
        std::shared_ptr<InputSource> input;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            id = next_input_id_++;
            input = std::make_shared<InputSource>(id, device, &context_, format_,
                channel_count_, sample_rate_, this);
        }
        if (!input->Start()) return 0;

        std::lock_guard<std::mutex> lock(state_mutex_);
        inputs_.push_back(std::move(input));
        PublishRoutingSnapshotLocked();
        StartMixerThreadIfNeeded();
        return id;
    }

    uint32_t AudioEngine::AddAppInput(const AppInfo& app) {
        uint32_t id = 0;
        std::shared_ptr<AppInputSource> input;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            id = next_input_id_++;
            input = std::make_shared<AppInputSource>(id, app, channel_count_, sample_rate_, this);
        }
        if (!input->Start()) return 0;

        std::lock_guard<std::mutex> lock(state_mutex_);
        inputs_.push_back(std::move(input));
        PublishRoutingSnapshotLocked();
        StartMixerThreadIfNeeded();
        return id;
    }

    uint32_t AudioEngine::AddSyntheticInput(const std::string& name) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        uint32_t id = next_input_id_++;
        auto input = std::make_shared<SyntheticInputSource>(id, name, channel_count_, sample_rate_);
        input->Start();
        inputs_.push_back(std::move(input));
        PublishRoutingSnapshotLocked();
        StartMixerThreadIfNeeded();
        return id;
    }

    void AudioEngine::PushSyntheticAudio(uint32_t input_id, const float* samples, uint32_t frame_count) {
        std::shared_ptr<IInputSource> target;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            for (auto& in : inputs_) {
                if (in->Id() == input_id) { target = in; break; }
            }
        }
        if (target && target->IsRunning() && target->StreamBuffer()) {
            target->StreamBuffer()->PushFrames(samples, frame_count);
        }
    }

    bool AudioEngine::RemoveInput(uint32_t input_id) {
        std::shared_ptr<IInputSource> removed;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            for (auto& c : channels_) c->RemoveInput(input_id);
            input_controls_.erase(input_id);

            auto it = std::find_if(inputs_.begin(), inputs_.end(),
                [&](const std::shared_ptr<IInputSource>& in) { return in->Id() == input_id; });
            if (it == inputs_.end()) return false;
            removed = std::move(*it);
            inputs_.erase(it);
            PublishRoutingSnapshotLocked();
        }
        if (removed) removed->Stop();
        return true;
    }

    static float ClampGain(float volume) {
        return std::isfinite(volume) ? std::clamp(volume, 0.0f, kMaxGain) : 1.0f;
    }

    void AudioEngine::SetInputVolume(uint32_t input_id, float volume) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        auto& ctrl = input_controls_[input_id];
        if (!ctrl) ctrl = std::make_shared<ControlGain>();
        ctrl->volume.store(ClampGain(volume), std::memory_order_relaxed);
    }

    void AudioEngine::SetInputMuted(uint32_t input_id, bool muted) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        auto& ctrl = input_controls_[input_id];
        if (!ctrl) ctrl = std::make_shared<ControlGain>();
        ctrl->muted.store(muted, std::memory_order_relaxed);
    }

    bool AudioEngine::InputMuted(uint32_t input_id) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        auto it = input_controls_.find(input_id);
        return it != input_controls_.end() && it->second &&
               it->second->muted.load(std::memory_order_relaxed);
    }

    float AudioEngine::InputVolume(uint32_t input_id) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        auto it = input_controls_.find(input_id);
        return (it != input_controls_.end() && it->second)
            ? it->second->volume.load(std::memory_order_relaxed) : 1.0f;
    }

    std::vector<AudioEngine::InputSnapshot> AudioEngine::Inputs() {
        std::vector<InputSnapshot> result;
        std::lock_guard<std::mutex> lock(state_mutex_);
        result.reserve(inputs_.size());
        for (auto& in : inputs_) {
            ChannelType dtype = ChannelType::Unknown;
            if (auto* phys = dynamic_cast<InputSource*>(in.get())) dtype = phys->Device().type;
            auto ctrl_it = input_controls_.find(in->Id());
            float volume = (ctrl_it != input_controls_.end() && ctrl_it->second)
                ? ctrl_it->second->volume.load(std::memory_order_relaxed) : 1.0f;
            bool muted = ctrl_it != input_controls_.end() && ctrl_it->second &&
                ctrl_it->second->muted.load(std::memory_order_relaxed);
            uint32_t network_device_id = 0;
            bool persistent_id = false;
            if (auto* net_in = dynamic_cast<NetworkInputSource*>(in.get())) {
                network_device_id = net_in->DeviceId();
                persistent_id = net_in->PersistentId();
            }
            result.push_back({ in->Id(), in->Kind(), in->Name(), dtype, in->IsRunning(),
                               in->PeakLevel(), volume, muted, network_device_id, persistent_id });
        }
        return result;
    }

    uint32_t AudioEngine::CreateChannel(const std::string& name) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        uint32_t id = next_channel_id_++;
        channels_.push_back(std::make_shared<Channel>(id, name, channel_count_, sample_rate_));
        PublishRoutingSnapshotLocked();
        StartMixerThreadIfNeeded();
        return id;
    }

    bool AudioEngine::RemoveChannel(uint32_t channel_id) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        auto it = std::find_if(channels_.begin(), channels_.end(),
            [&](const std::shared_ptr<Channel>& c) { return c->Id() == channel_id; });
        if (it == channels_.end()) return false;

        for (auto& out : outputs_) out->DetachChannel(channel_id);
        for (auto& c : channels_) {
            if (c->Id() == channel_id) continue;
            c->RemoveChannelSource(channel_id);
        }
        channels_.erase(it);
        PublishRoutingSnapshotLocked();
        return true;
    }

    bool AudioEngine::RenameChannel(uint32_t channel_id, const std::string& name) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        auto target = std::find_if(channels_.begin(), channels_.end(),
            [&](const std::shared_ptr<Channel>& c) { return c->Id() == channel_id; });
        if (target == channels_.end()) return false;
        for (const auto& c : channels_) {
            if (c->Id() != channel_id && c->Name() == name) return false;
        }
        (*target)->SetName(name);
        return true;
    }

    bool AudioEngine::AddInputToChannel(uint32_t channel_id, uint32_t input_id) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        bool input_exists = std::any_of(inputs_.begin(), inputs_.end(),
            [&](const std::shared_ptr<IInputSource>& in) { return in->Id() == input_id; });
        if (!input_exists) return false;

        for (auto& c : channels_) {
            if (c->Id() == channel_id) {
                c->AddInput(input_id);
                PublishRoutingSnapshotLocked();
                return true;
            }
        }
        return false;
    }

    bool AudioEngine::RemoveInputFromChannel(uint32_t channel_id, uint32_t input_id) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        for (auto& c : channels_) {
            if (c->Id() == channel_id) {
                c->RemoveInput(input_id);
                PublishRoutingSnapshotLocked();
                return true;
            }
        }
        return false;
    }

    bool AudioEngine::WouldCreateChannelCycleLocked(uint32_t source_channel_id, uint32_t target_channel_id) const {
        if (source_channel_id == target_channel_id) return true;
        // Adding edge source -> target creates a cycle iff target can already reach source
        // (i.e., walking upstream from source via ChannelSourceIds reaches target).
        std::vector<uint32_t> stack{ source_channel_id };
        std::unordered_set<uint32_t> visited;
        while (!stack.empty()) {
            uint32_t current = stack.back();
            stack.pop_back();
            if (current == target_channel_id) return true;
            if (!visited.insert(current).second) continue;
            for (const auto& c : channels_) {
                if (c->Id() != current) continue;
                for (uint32_t upstream_id : c->ChannelSourceIds()) {
                    stack.push_back(upstream_id);
                }
            }
        }
        return false;
    }

    bool AudioEngine::WouldCreateChannelCycle(uint32_t source_channel_id, uint32_t target_channel_id) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        return WouldCreateChannelCycleLocked(source_channel_id, target_channel_id);
    }

    bool AudioEngine::AddChannelToChannel(uint32_t target_channel_id, uint32_t source_channel_id) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (target_channel_id == source_channel_id) return false;

        Channel* target = nullptr;
        Channel* source = nullptr;
        for (auto& c : channels_) {
            if (c->Id() == target_channel_id) target = c.get();
            if (c->Id() == source_channel_id) source = c.get();
        }
        if (!target || !source) return false;
        if (target->HasChannelSource(source_channel_id)) return true;
        if (WouldCreateChannelCycleLocked(source_channel_id, target_channel_id)) return false;

        target->AddChannelSource(source_channel_id);
        PublishRoutingSnapshotLocked();
        return true;
    }

    bool AudioEngine::RemoveChannelFromChannel(uint32_t target_channel_id, uint32_t source_channel_id) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        Channel* target = nullptr;
        for (auto& c : channels_) {
            if (c->Id() == target_channel_id) { target = c.get(); break; }
        }
        if (!target) return false;
        target->RemoveChannelSource(source_channel_id);
        PublishRoutingSnapshotLocked();
        return true;
    }

    void AudioEngine::SetChannelVolume(uint32_t channel_id, float volume) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        for (auto& c : channels_) {
            if (c->Id() == channel_id) { c->SetVolume(ClampGain(volume)); break; }
        }
    }

    void AudioEngine::SetChannelMuted(uint32_t channel_id, bool muted) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        for (auto& c : channels_) {
            if (c->Id() == channel_id) { c->SetMuted(muted); break; }
        }
    }

    void AudioEngine::SetChannelSolo(uint32_t channel_id, bool solo) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        for (auto& c : channels_) {
            if (c->Id() == channel_id) {
                c->SetSolo(solo);
                PublishRoutingSnapshotLocked();
                break;
            }
        }
    }

    void AudioEngine::SetChannelInputVolume(uint32_t channel_id, uint32_t input_id, float volume) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        for (auto& c : channels_) {
            if (c->Id() == channel_id) { c->SetInputVolume(input_id, ClampGain(volume)); break; }
        }
    }

    float AudioEngine::ChannelInputVolume(uint32_t channel_id, uint32_t input_id) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        for (auto& c : channels_) {
            if (c->Id() == channel_id) return c->InputVolume(input_id);
        }
        return 1.0f;
    }

    void AudioEngine::SetChannelInputMuted(uint32_t channel_id, uint32_t input_id, bool muted) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        for (auto& c : channels_) {
            if (c->Id() == channel_id) { c->SetInputMuted(input_id, muted); break; }
        }
    }

    bool AudioEngine::ChannelInputMuted(uint32_t channel_id, uint32_t input_id) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        for (auto& c : channels_) {
            if (c->Id() == channel_id) return c->InputMuted(input_id);
        }
        return false;
    }

    bool AudioEngine::SetChannelTap(uint32_t channel_id, ChannelTapFn tap) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        for (auto& c : channels_) {
            if (c->Id() == channel_id) { c->SetTap(std::move(tap)); return true; }
        }
        return false;
    }

    void AudioEngine::ClearChannelTap(uint32_t channel_id) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        for (auto& c : channels_) {
            if (c->Id() == channel_id) { c->ClearTap(); break; }
        }
    }

    std::vector<AudioEngine::ChannelSnapshot> AudioEngine::Channels() {
        std::vector<ChannelSnapshot> result;
        std::lock_guard<std::mutex> lock(state_mutex_);
        result.reserve(channels_.size());
        for (auto& c : channels_) {
            result.push_back({ c->Id(), c->Name(), c->InputIds(), c->ChannelSourceIds(),
                               c->PeakLevel(), c->Volume(), c->Muted(), c->Solo() });
        }
        return result;
    }

    uint32_t AudioEngine::CreateOutput(const DeviceInfo& device, uint32_t channel_id) {
        const auto available = EnumeratePlaybackDevices();
        if (std::none_of(available.begin(), available.end(), [&](const DeviceInfo& candidate) {
            return std::memcmp(&candidate.id, &device.id, sizeof(device.id)) == 0;
        })) return 0;
        uint32_t id = 0;
        std::shared_ptr<Output> output;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            id = next_output_id_++;
            output = std::make_shared<Output>(id, device, &context_, format_,
                channel_count_, sample_rate_, this);
        }
        if (!output->Start()) return 0;

        std::lock_guard<std::mutex> lock(state_mutex_);
        if (channel_id != 0) {
            for (auto& c : channels_) {
                if (c->Id() == channel_id) {
                    output->AttachChannel(channel_id);
                    break;
                }
            }
        }
        outputs_.push_back(std::move(output));
        PublishRoutingSnapshotLocked();
        StartMixerThreadIfNeeded();
        return id;
    }

    bool AudioEngine::RemoveOutput(uint32_t output_id) {
        std::shared_ptr<Output> removed;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            auto it = std::find_if(outputs_.begin(), outputs_.end(),
                [&](const std::shared_ptr<Output>& o) { return o->Id() == output_id; });
            if (it == outputs_.end()) return false;
            removed = std::move(*it);
            outputs_.erase(it);
            PublishRoutingSnapshotLocked();
        }
        if (removed) removed->Stop();
        return true;
    }

    bool AudioEngine::AddOutputChannel(uint32_t output_id, uint32_t channel_id) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        Output* target = nullptr;
        for (auto& o : outputs_) {
            if (o->Id() == output_id) { target = o.get(); break; }
        }
        if (!target) return false;

        for (auto& c : channels_) {
            if (c->Id() == channel_id) {
                target->AttachChannel(channel_id);
                PublishRoutingSnapshotLocked();
                return true;
            }
        }
        return false;
    }

    bool AudioEngine::RemoveOutputChannel(uint32_t output_id, uint32_t channel_id) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        Output* target = nullptr;
        for (auto& o : outputs_) {
            if (o->Id() == output_id) { target = o.get(); break; }
        }
        if (!target) return false;

        target->DetachChannel(channel_id);
        PublishRoutingSnapshotLocked();
        return true;
    }

    void AudioEngine::SetOutputVolume(uint32_t output_id, float volume) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        for (auto& o : outputs_) {
            if (o->Id() == output_id) { o->SetVolume(ClampGain(volume)); break; }
        }
    }

    void AudioEngine::SetOutputMuted(uint32_t output_id, bool muted) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        for (auto& o : outputs_) {
            if (o->Id() == output_id) { o->SetMuted(muted); break; }
        }
    }

    std::vector<AudioEngine::OutputSnapshot> AudioEngine::Outputs() {
        std::vector<OutputSnapshot> result;
        std::lock_guard<std::mutex> lock(state_mutex_);
        result.reserve(outputs_.size());
        for (auto& o : outputs_) {
            std::vector<std::string> channel_names;
            auto cids = o->ChannelIds();
            for (uint32_t cid : cids) {
                for (auto& c : channels_) {
                    if (c->Id() == cid) { channel_names.push_back(c->Name()); break; }
                }
            }
            result.push_back({ o->Id(), o->Device().name, o->Device().type, o->IsRunning(),
                               o->Volume(), o->Muted(), o->PeakLevel(), std::move(cids),
                               std::move(channel_names) });
        }
        return result;
    }

    namespace {
        // The order says nothing: some systems list the default device first.
        bool SameDevices(const std::vector<DeviceInfo>& a, const std::vector<DeviceInfo>& b) {
            return std::is_permutation(a.begin(), a.end(), b.begin(), b.end(),
                [](const DeviceInfo& x, const DeviceInfo& y) {
                    return x.name == y.name && std::memcmp(&x.id, &y.id, sizeof(x.id)) == 0;
                });
        }
    }

    void DeviceListMonitor::Seen(const std::vector<DeviceInfo>& playback, const std::vector<DeviceInfo>& capture) {
        std::lock_guard<std::mutex> lock(mutex_);
        seen_ = true;
        playback_ = playback;
        capture_ = capture;
    }

    bool DeviceListMonitor::Differs(const std::vector<DeviceInfo>& playback,
        const std::vector<DeviceInfo>& capture) const {
        std::lock_guard<std::mutex> lock(mutex_);
        return !seen_ || !SameDevices(playback_, playback) || !SameDevices(capture_, capture);
    }

    void AudioEngine::CompareDevices(const std::vector<DeviceInfo>& playback, const std::vector<DeviceInfo>& capture) {
        if (device_monitor_.Differs(playback, capture)) endpoints_changed_.store(true, std::memory_order_release);
    }

    AudioEngine::DeviceChangeReport AudioEngine::PollDeviceChanges() {
        DeviceChangeReport report;
        bool need_device_scan = endpoints_changed_.exchange(false, std::memory_order_acq_rel) ||
                                topology_dirty_.exchange(false, std::memory_order_acq_rel);

#ifdef _WIN32
        RetryPendingUnmutes();

        // Check app input PID liveness even if audio endpoints didn't change
        std::vector<std::shared_ptr<AppInputSource>> app_inputs;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            for (auto& in : inputs_) {
                if (auto app = std::dynamic_pointer_cast<AppInputSource>(in)) {
                    app_inputs.push_back(std::move(app));
                }
            }
        }
        for (auto& app : app_inputs) {
            if (app->IsDeviceLost() || !app->IsRunning() || !IsProcessAlive(app->Pid())) {
                uint32_t new_pid = FindRunningPidByName(app->Name());
                if (new_pid != 0 && (new_pid != app->Pid() || !app->IsRunning()) && app->RestartForPid(new_pid)) {
                    report.changed = true;
                    report.status_message = "Reattached app capture for \"" + app->Name() + "\".";
                } else if (app->IsRunning() || app->IsDeviceLost()) {
                    app->Stop();
                    report.changed = true;
                    report.status_message = "App \"" + app->Name() + "\" closed.";
                }
            }
        }
#endif

        if (!need_device_scan) {
            return report;
        }
        report.devices_scanned = true;

        NotifySessionBlockerEndpointsChanged(session_blocker_);

        auto playback_devs = EnumeratePlaybackDevices();
        auto capture_devs = EnumerateCaptureDevices();
        device_monitor_.Seen(playback_devs, capture_devs);

        std::vector<std::shared_ptr<Output>> cur_outputs;
        std::vector<std::shared_ptr<InputSource>> cur_inputs;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            cur_outputs = outputs_;
            for (auto& in : inputs_) {
                if (auto phys = std::dynamic_pointer_cast<InputSource>(in)) {
                    cur_inputs.push_back(std::move(phys));
                }
            }
        }

        std::unordered_set<std::string> known_output_names;
        for (auto& out : cur_outputs) {
            known_output_names.insert(out->Device().name);
            if (out->IsDeviceLost() || !out->IsRunning()) {
                const DeviceInfo* match = nullptr;
                for (auto& d : playback_devs) {
                    if (d.name == out->Device().name) { match = &d; break; }
                }
                if (match) {
                    {
                        std::lock_guard<std::mutex> lock(state_mutex_);
                        out->UpdateDevice(*match);
                    }
                    if (out->Start()) {
                        report.changed = true;
                        report.status_message = "Reconnected output \"" + out->Device().name + "\".";
                    }
                } else if (out->IsDeviceLost()) {
                    out->Stop();
                    report.changed = true;
                    report.status_message = "Output disconnected: \"" + out->Device().name + "\".";
                }
            }
        }

        for (auto& d : playback_devs) {
            if (IsVirtualCableDevice(d.name)) continue;
            if (!known_output_names.count(d.name)) {
                if (CreateOutput(d, 0) != 0) {
                    report.changed = true;
                    if (report.status_message.empty()) {
                        report.status_message = "Detected new output \"" + d.name + "\".";
                    }
                }
            }
        }

        for (auto& in : cur_inputs) {
            if (in->IsDeviceLost() || !in->IsRunning()) {
                const DeviceInfo* match = nullptr;
                for (auto& d : capture_devs) {
                    if (d.name == in->Name()) { match = &d; break; }
                }
                if (match) {
                    {
                        std::lock_guard<std::mutex> lock(state_mutex_);
                        in->UpdateDevice(*match);
                    }
                    if (in->Start()) {
                        report.changed = true;
                        if (report.status_message.empty()) {
                            report.status_message = "Reconnected input \"" + in->Name() + "\".";
                        }
                    }
                } else if (in->IsDeviceLost()) {
                    in->Stop();
                    report.changed = true;
                    if (report.status_message.empty()) {
                        report.status_message = "Input disconnected: \"" + in->Name() + "\".";
                    }
                }
            }
        }

        return report;
    }

    uint32_t AudioEngine::InputBufferAvailableFrames(uint32_t input_id) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        for (auto& in : inputs_) {
            if (in->Id() == input_id && in->StreamBuffer()) {
                return in->StreamBuffer()->AvailableReadFrames();
            }
        }
        return 0;
    }

    float AudioEngine::InputResamplerRatio(uint32_t input_id) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        for (auto& in : inputs_) {
            if (in->Id() == input_id && in->StreamBuffer()) {
                return in->StreamBuffer()->CurrentRatio();
            }
        }
        return 1.0f;
    }

}
