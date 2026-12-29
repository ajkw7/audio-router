#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#if defined(_MSC_VER)
#pragma warning(push, 0)
#elif defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#endif
#include "miniaudio.h"
#if defined(_MSC_VER)
#pragma warning(pop)
#elif defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

namespace config { class RouterStateJournal; }
namespace net { class PacketKey; }

namespace audio {

    constexpr float kMaxGain = 2.0f; // every volume control goes up to 200%

    enum class ChannelType {
        BuiltinSpeaker,
        Wired,
        Bluetooth,
        Unknown,
    };

    const char* ChannelTypeName(ChannelType t);
    const char* ChannelTypeIcon(ChannelType t);

    enum class InputKind {
        Physical,
        Application,
        Network,
        Synthetic,
    };

    struct DeviceInfo {
        ma_device_id id{};
        std::string name;
        bool is_default = false;
        ChannelType type = ChannelType::Unknown;
    };

    // Tells whether the devices differ from those that the engine last looked at. For systems that
    // do not report it when a device comes or goes.
    class DeviceListMonitor {
    public:
        void Seen(const std::vector<DeviceInfo>& playback, const std::vector<DeviceInfo>& capture);
        bool Differs(const std::vector<DeviceInfo>& playback, const std::vector<DeviceInfo>& capture) const;

    private:
        mutable std::mutex mutex_;
        bool seen_ = false;
        std::vector<DeviceInfo> playback_;
        std::vector<DeviceInfo> capture_;
    };

    struct AppInfo {
        uint32_t pid = 0;
        std::string name;
    };

    struct NetworkSenderInfo {
        uint32_t device_id = 0;
        std::string name;
        std::string address;
        uint32_t sample_rate = 0;
        uint32_t channels = 0;
        bool persistent_id = false; // device_id survives a restart of the sender
    };

    class AudioEngine;
    class IInputSource;
    class InputSource;
    class AppInputSource;
    class NetworkInputSource;
    class SyntheticInputSource;
    class Output;
    class Channel;
    struct InputStreamBuffer;
    struct RoutingSnapshot;

    class IInputSource {
    public:
        virtual ~IInputSource() = default;
        virtual uint32_t Id() const = 0;
        virtual InputKind Kind() const = 0;
        virtual const std::string& Name() const = 0;
        virtual bool Start() = 0;
        virtual void Stop() = 0;
        virtual bool IsRunning() const = 0;
        virtual bool IsDeviceLost() const { return false; }
        virtual float PeakLevel() const = 0;
        virtual uint32_t TargetLatencyMs() const { return 20; }
        virtual InputStreamBuffer* StreamBuffer() = 0;
    };

    struct ControlGain {
        std::atomic<float> volume{ 1.0f };
        std::atomic<bool> muted{ false };
        float smoothed_gain = 1.0f; // Mixer-thread-only
    };

    class AudioEngine {
    public:
        AudioEngine();
        ~AudioEngine();

        AudioEngine(const AudioEngine&) = delete;
        AudioEngine& operator=(const AudioEngine&) = delete;

        bool Init();
        void Shutdown();

        // These three may be called from any thread between Init and Shutdown.
        std::vector<DeviceInfo> EnumerateCaptureDevices();
        std::vector<DeviceInfo> EnumeratePlaybackDevices();
        std::vector<AppInfo> EnumerateRunningApps();

        uint32_t AddInput(const DeviceInfo& device);
        uint32_t AddAppInput(const AppInfo& app);
        uint32_t AddNetworkInput(uint32_t device_id);
        uint32_t AddSyntheticInput(const std::string& name);
        void PushSyntheticAudio(uint32_t input_id, const float* samples, uint32_t frame_count);
        bool RemoveInput(uint32_t input_id);

        void SetInputVolume(uint32_t input_id, float volume);
        void SetInputMuted(uint32_t input_id, bool muted);
        bool InputMuted(uint32_t input_id);
        float InputVolume(uint32_t input_id);

        struct InputSnapshot {
            uint32_t id;
            InputKind kind;
            std::string name;
            ChannelType device_type;
            bool running;
            float peak_level;
            float volume;
            bool muted;
            uint32_t network_device_id = 0; // network inputs only
            bool persistent_id = false;
        };
        std::vector<InputSnapshot> Inputs();

        uint32_t CreateChannel(const std::string& name);
        bool RemoveChannel(uint32_t channel_id);
        bool RenameChannel(uint32_t channel_id, const std::string& name);
        bool AddInputToChannel(uint32_t channel_id, uint32_t input_id);
        bool RemoveInputFromChannel(uint32_t channel_id, uint32_t input_id);
        void SetChannelVolume(uint32_t channel_id, float volume);
        void SetChannelMuted(uint32_t channel_id, bool muted);
        // While any channel is soloed, outputs and LAN streams get only soloed channels and what is
        // mixed from them. Channels that feed a soloed one are still heard through it. Mute wins:
        // a channel that is both is silent, and still silences the others.
        void SetChannelSolo(uint32_t channel_id, bool solo);

        void SetChannelInputVolume(uint32_t channel_id, uint32_t input_id, float volume);
        float ChannelInputVolume(uint32_t channel_id, uint32_t input_id);
        void SetChannelInputMuted(uint32_t channel_id, uint32_t input_id, bool muted);
        bool ChannelInputMuted(uint32_t channel_id, uint32_t input_id);

        using ChannelTapFn = std::function<void(const float*, uint32_t)>;
        bool SetChannelTap(uint32_t channel_id, ChannelTapFn tap);
        void ClearChannelTap(uint32_t channel_id);

        bool AddChannelToChannel(uint32_t target_channel_id, uint32_t source_channel_id);
        bool RemoveChannelFromChannel(uint32_t target_channel_id, uint32_t source_channel_id);
        bool WouldCreateChannelCycle(uint32_t source_channel_id, uint32_t target_channel_id);

        struct ChannelSnapshot {
            uint32_t id;
            std::string name;
            std::vector<uint32_t> input_ids;
            std::vector<uint32_t> channel_source_ids;
            float peak_level;
            float volume;
            bool muted;
            bool solo;
        };
        std::vector<ChannelSnapshot> Channels();

        uint32_t CreateOutput(const DeviceInfo& device, uint32_t channel_id = 0);
        bool RemoveOutput(uint32_t output_id);
        bool AddOutputChannel(uint32_t output_id, uint32_t channel_id);
        bool RemoveOutputChannel(uint32_t output_id, uint32_t channel_id);
        void SetOutputVolume(uint32_t output_id, float volume);
        void SetOutputMuted(uint32_t output_id, bool muted);

        struct OutputSnapshot {
            uint32_t id;
            std::string device_name;
            ChannelType type;
            bool running;
            float volume;
            bool muted;
            float peak_level;
            std::vector<uint32_t> channel_ids;
            std::vector<std::string> channel_names;
        };
        std::vector<OutputSnapshot> Outputs();

        bool VirtualCableInstalled();
        bool VirtualCableActive() const { return virtual_cable_active_; }
        bool EnableVirtualCable();
        void DisableVirtualCable();
        static const char* VirtualCableDownloadUrl();
        static const char* VirtualCableDriverName();
        static void OpenVirtualCableDownloadPage();
        static bool IsVirtualCableDevice(const std::string& name);

        struct NetworkServerImpl;
        struct PlatformWatcherImpl;
        struct SessionBlockerImpl;

        bool SetBlockDirectAudio(bool enable);
        bool BlockDirectAudio() const;
        uint32_t BlockedSessionCount() const;

        // Keeps Router-Only Mode changes in the file at `path`, and first undoes those left behind
        // by a run that did not exit cleanly. Returns true if anything was undone.
        bool RecoverRouterState(const std::string& path);
        // True while another running AudioRouter owns the Router-Only Mode state.
        bool RouterStateLocked() const;

        static constexpr uint16_t kDefaultNetworkAudioPort = 47991;
        static constexpr uint16_t kDefaultNetworkDiscoveryPort = 47990;

        bool StartNetworkServer(const std::string& receiver_name,
            uint16_t audio_port = kDefaultNetworkAudioPort,
            uint16_t discovery_port = kDefaultNetworkDiscoveryPort,
            bool loopback_only = false);
        void StopNetworkServer();
        // With a key, only audio signed with it is accepted.
        void SetNetworkKey(std::shared_ptr<const net::PacketKey> key);
        // Whose audio was refused in the last seconds and why, or empty.
        std::string RefusedNetworkSender() const;
        bool NetworkServerRunning() const;
        uint32_t NetworkServerInstanceId() const;
        std::vector<NetworkSenderInfo> EnumerateNetworkSenders();

        struct StreamStats {
            uint32_t input_id = 0;
            bool receiving = false;     // a packet came in the last 2 seconds
            float loss_percent = 0.0f;  // packets that did not come, or too late, in the last 10 seconds
            float buffer_ms = 0.0f;     // audio waiting in the receive buffer; excludes the network
        };
        // One entry for each network input.
        std::vector<StreamStats> NetworkStreamStats();

        static std::string DefaultNetworkDeviceName();

        void RegisterNetworkInput(uint32_t device_id, NetworkInputSource* source);
        void UnregisterNetworkInput(uint32_t device_id, NetworkInputSource* source);

        void SetNetworkLatencyMs(uint32_t ms);
        uint32_t NetworkLatencyMs() const;

        struct DeviceChangeReport {
            bool changed = false;
            std::string status_message;
            bool devices_scanned = false; // an audio endpoint was added, removed or changed
        };
        DeviceChangeReport PollDeviceChanges();
        // Makes the next PollDeviceChanges look at the devices if these differ from the ones it knows.
        // Any thread.
        void CompareDevices(const std::vector<DeviceInfo>& playback, const std::vector<DeviceInfo>& capture);
        void MarkTopologyDirty();

        // Test & diagnostics helpers
        void SetAutoStartMixerThread(bool enable) { auto_start_mixer_thread_ = enable; }
        void ProcessMixerTickForTest(uint32_t frame_count = 240);
        uint32_t InputBufferAvailableFrames(uint32_t input_id);
        float InputResamplerRatio(uint32_t input_id);

    private:
        friend class InputSource;
        friend class AppInputSource;
        friend class NetworkInputSource;
        friend class Output;
        friend class Channel;

        std::vector<DeviceInfo> EnumerateDevices(ma_device_type type);
        static ChannelType ClassifyDevice(const char* name);
        bool WouldCreateChannelCycleLocked(uint32_t source_channel_id, uint32_t target_channel_id) const;
        void StartMixerThreadIfNeeded();
        void StopMixerThread();
        void MixerThreadMain();
        void ProcessMixerTick(uint32_t frame_count);
        void PublishRoutingSnapshotLocked();

#ifdef _WIN32
        bool EnableVirtualCableWindows();
        void RetryPendingUnmutes();
#elif defined(__APPLE__)
        bool EnableVirtualCableMac();
#elif defined(__linux__)
        bool EnableVirtualCableLinux();
#endif

        ma_context context_{};
        bool context_initialized_ = false;

        ma_format format_ = ma_format_f32;
        uint32_t channel_count_ = 2;
        uint32_t sample_rate_ = 48000;

        std::mutex state_mutex_;
        std::vector<std::shared_ptr<IInputSource>> inputs_;
        std::vector<std::shared_ptr<Channel>> channels_;
        std::vector<std::shared_ptr<Output>> outputs_;

        std::unordered_map<uint32_t, std::shared_ptr<ControlGain>> input_controls_;
        std::atomic<std::shared_ptr<const RoutingSnapshot>> active_snapshot_;

        uint32_t next_input_id_ = 1;
        uint32_t next_channel_id_ = 1;
        uint32_t next_output_id_ = 1;

        bool com_initialized_ = false;

        std::atomic<uint32_t> network_latency_ms_{ 30 };
        std::atomic<bool> topology_dirty_{ false };
        std::atomic<bool> endpoints_changed_{ false };
        DeviceListMonitor device_monitor_;

        std::shared_ptr<NetworkServerImpl> network_server_;
        std::shared_ptr<const net::PacketKey> network_key_;
        std::shared_ptr<PlatformWatcherImpl> platform_watcher_;
        std::shared_ptr<SessionBlockerImpl> session_blocker_;
        std::shared_ptr<config::RouterStateJournal> router_journal_;
        std::chrono::steady_clock::time_point next_unmute_retry_{};
        bool vcable_auto_enabled_ = false;

        bool auto_start_mixer_thread_ = true;
        std::atomic<bool> mixer_running_{ false };
        std::thread mixer_thread_;
        std::vector<float> mixer_channel_scratch_;

        bool virtual_cable_active_ = false;
        int virtual_cable_module_index_ = -1;
    };

}
