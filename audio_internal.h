#pragma once

#include "audio_dsp.h"
#include "audio_engine.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace audio {

    constexpr uint32_t kEngineSampleRate = 48000;
    constexpr uint32_t kEngineChannels = 2;
    constexpr uint32_t kMixerTickMs = 5;
    constexpr uint32_t kMixerTickFrames = kEngineSampleRate * kMixerTickMs / 1000; // 240 frames
    constexpr uint32_t kInputRingCapacityFrames = kEngineSampleRate * 400 / 1000; // 400 ms

    struct InputStreamBuffer {
        explicit InputStreamBuffer(uint32_t channels = kEngineChannels, uint32_t sample_rate = kEngineSampleRate);
        ~InputStreamBuffer();

        InputStreamBuffer(const InputStreamBuffer&) = delete;
        InputStreamBuffer& operator=(const InputStreamBuffer&) = delete;

        // Producer thread (lock-free SPSC)
        void PushFrames(const float* samples, uint32_t frames);
        float PeakLevel() const { return peak_level.load(std::memory_order_relaxed); }
        uint32_t AvailableReadFrames() const;
        void Reset();

        // Mixer thread only
        const float* PullFrames(uint32_t out_frames, uint32_t target_latency_ms);
        // Audio waiting to be played, averaged over some 100 ms. 0 while there is none.
        float BufferedMs() const {
            return buffered_frames.load(std::memory_order_relaxed) * 1000.0f / static_cast<float>(sample_rate);
        }
        float CurrentRatio() const { return current_ratio.load(std::memory_order_relaxed); }

        uint32_t channel_count;
        uint32_t sample_rate;
        ma_pcm_rb rb{};
        bool rb_initialized = false;
        std::atomic<float> peak_level{ 0.0f };
        std::atomic<bool> reset_requested{ false };

        // Mixer-thread-only resampler & drift state
        ma_linear_resampler resampler{};
        bool resampler_initialized = false;
        bool primed = false;
        bool first_fill = true;
        bool needs_fade_in = false;
        float smoothed_err = 0.0f;
        float integral_err = 0.0f;
        uint32_t last_rate_n = 10000;
        std::atomic<float> current_ratio{ 1.0f };
        std::atomic<float> buffered_frames{ 0.0f };
        float last_frame[2] = { 0.0f, 0.0f };
        std::vector<float> pull_scratch;
        uint32_t pending_frames = 0;
        std::vector<float> tick_buffer;
    };

    class InputSource : public IInputSource {
    public:
        InputSource(uint32_t id, DeviceInfo device, ma_context* context, ma_format fmt,
            uint32_t channels, uint32_t sample_rate, AudioEngine* engine);
        ~InputSource() override;

        InputSource(const InputSource&) = delete;
        InputSource& operator=(const InputSource&) = delete;

        uint32_t Id() const override { return id_; }
        InputKind Kind() const override { return InputKind::Physical; }
        const std::string& Name() const override { return device_.name; }
        bool Start() override;
        void Stop() override;
        bool IsRunning() const override { return running_.load(std::memory_order_acquire); }
        bool IsDeviceLost() const override { return device_lost_.load(std::memory_order_acquire); }
        float PeakLevel() const override { return stream_buf_.PeakLevel(); }
        InputStreamBuffer* StreamBuffer() override { return &stream_buf_; }

        const DeviceInfo& Device() const { return device_; }
        void UpdateDevice(const DeviceInfo& dev) { device_ = dev; }

    private:
        static void CaptureCallback(ma_device* device, void* output, const void* input, ma_uint32 frame_count);
        static void NotificationCallback(const ma_device_notification* notification);

        uint32_t id_;
        DeviceInfo device_;
        ma_context* context_;
        ma_device capture_device_{};
        bool device_initialized_ = false;
        std::atomic<bool> running_{ false };
        std::atomic<bool> want_running_{ false };
        std::atomic<bool> device_lost_{ false };

        ma_format format_;
        uint32_t channel_count_;
        uint32_t sample_rate_;

        AudioEngine* engine_;
        InputStreamBuffer stream_buf_;
    };

    class AppInputSource : public IInputSource {
    public:
        AppInputSource(uint32_t id, AppInfo app, uint32_t channels, uint32_t sample_rate, AudioEngine* engine);
        ~AppInputSource() override;

        AppInputSource(const AppInputSource&) = delete;
        AppInputSource& operator=(const AppInputSource&) = delete;

        uint32_t Id() const override { return id_; }
        InputKind Kind() const override { return InputKind::Application; }
        const std::string& Name() const override { return app_.name; }
        bool Start() override;
        void Stop() override;
        bool IsRunning() const override { return running_.load(std::memory_order_acquire); }
        bool IsDeviceLost() const override { return device_lost_.load(std::memory_order_acquire); }
        float PeakLevel() const override { return stream_buf_.PeakLevel(); }
        InputStreamBuffer* StreamBuffer() override { return &stream_buf_; }

        uint32_t Pid() const { return app_.pid; }
        bool RestartForPid(uint32_t new_pid);

    private:
#ifdef _WIN32
        bool ActivateLoopbackClient();
        bool ConfigureAndStartClient();
        void CaptureThreadMain();
#endif

        uint32_t id_;
        AppInfo app_;
        uint32_t channel_count_;
        uint32_t sample_rate_;
        AudioEngine* engine_;
        std::atomic<bool> running_{ false };
        std::atomic<bool> device_lost_{ false };
        InputStreamBuffer stream_buf_;

        struct Impl;
        std::unique_ptr<Impl> impl_;
    };

    class NetworkInputSource : public IInputSource {
    public:
        NetworkInputSource(uint32_t id, uint32_t device_id, bool persistent_id, std::string name,
            uint32_t channels, AudioEngine* engine);
        ~NetworkInputSource() override;

        NetworkInputSource(const NetworkInputSource&) = delete;
        NetworkInputSource& operator=(const NetworkInputSource&) = delete;

        uint32_t Id() const override { return id_; }
        InputKind Kind() const override { return InputKind::Network; }
        const std::string& Name() const override { return name_; }
        bool Start() override;
        void Stop() override;
        bool IsRunning() const override { return running_.load(std::memory_order_acquire); }
        float PeakLevel() const override { return stream_buf_.PeakLevel(); }
        uint32_t TargetLatencyMs() const override;
        InputStreamBuffer* StreamBuffer() override { return &stream_buf_; }

        uint32_t DeviceId() const { return device_id_; }
        bool PersistentId() const { return persistent_id_; }
        void PushPacketSamples(const float* samples, uint32_t frames);

    private:
        uint32_t id_;
        uint32_t device_id_;
        bool persistent_id_;
        std::string name_;
        uint32_t channel_count_;
        AudioEngine* engine_;
        std::atomic<bool> running_{ false };
        InputStreamBuffer stream_buf_;
    };

    class SyntheticInputSource : public IInputSource {
    public:
        SyntheticInputSource(uint32_t id, std::string name, uint32_t channels, uint32_t sample_rate);
        ~SyntheticInputSource() override = default;

        uint32_t Id() const override { return id_; }
        InputKind Kind() const override { return InputKind::Synthetic; }
        const std::string& Name() const override { return name_; }
        bool Start() override { running_.store(true, std::memory_order_release); return true; }
        void Stop() override { running_.store(false, std::memory_order_release); }
        bool IsRunning() const override { return running_.load(std::memory_order_acquire); }
        float PeakLevel() const override { return stream_buf_.PeakLevel(); }
        InputStreamBuffer* StreamBuffer() override { return &stream_buf_; }

    private:
        uint32_t id_;
        std::string name_;
        std::atomic<bool> running_{ false };
        InputStreamBuffer stream_buf_;
    };

    class Output {
    public:
        Output(uint32_t id, DeviceInfo device, ma_context* context, ma_format fmt,
            uint32_t channels, uint32_t sample_rate, AudioEngine* engine);
        ~Output();

        Output(const Output&) = delete;
        Output& operator=(const Output&) = delete;

        bool Start();
        void Stop();

        uint32_t Id() const { return id_; }
        const DeviceInfo& Device() const { return device_; }
        void UpdateDevice(const DeviceInfo& dev) { device_ = dev; }
        bool IsRunning() const { return running_.load(std::memory_order_acquire); }
        bool IsDeviceLost() const { return device_lost_.load(std::memory_order_acquire); }

        void SetVolume(float v) { volume_.store(v, std::memory_order_relaxed); }
        float Volume() const { return volume_.load(std::memory_order_relaxed); }
        void SetMuted(bool m) { muted_.store(m, std::memory_order_relaxed); }
        bool Muted() const { return muted_.load(std::memory_order_relaxed); }
        float PeakLevel() const { return peak_level_.load(std::memory_order_relaxed); }

        void AttachChannel(uint32_t channel_id);
        void DetachChannel(uint32_t channel_id);
        std::vector<uint32_t> ChannelIds() const;

        // Mixer thread only
        void WriteMixBlock(const float* samples, ma_uint32 frame_count);

    private:
        static void PlaybackCallback(ma_device* device, void* output, const void* input, ma_uint32 frame_count);
        static void NotificationCallback(const ma_device_notification* notification);

        uint32_t id_;
        DeviceInfo device_;
        ma_context* context_;
        ma_device playback_device_{};
        bool device_initialized_ = false;
        std::atomic<bool> running_{ false };
        std::atomic<bool> want_running_{ false };
        std::atomic<bool> device_lost_{ false };

        ma_format format_;
        uint32_t channel_count_;
        uint32_t sample_rate_;
        AudioEngine* engine_;

        ma_pcm_rb ring_buffer_{};
        bool ring_initialized_ = false;

        // Playback-callback-only resampler & smoothing
        ma_linear_resampler resampler_{};
        bool resampler_initialized_ = false;
        bool primed_ = false;
        bool first_fill_ = true;
        bool needs_fade_in_ = false;
        float smoothed_err_ = 0.0f;
        float integral_err_ = 0.0f;
        uint32_t last_rate_n_ = 10000;
        float smoothed_gain_ = 1.0f;
        PeakLimiter limiter_;
        float last_frame_[2] = { 0.0f, 0.0f };
        std::vector<float> cb_scratch_;
        uint32_t cb_pending_frames_ = 0;

        std::atomic<float> volume_{ 1.0f };
        std::atomic<bool> muted_{ false };
        std::atomic<float> peak_level_{ 0.0f };

        std::vector<uint32_t> channel_ids_;
    };

    class Channel {
    public:
        Channel(uint32_t id, std::string name, uint32_t channel_count, uint32_t sample_rate);

        uint32_t Id() const { return id_; }
        const std::string& Name() const { return name_; }
        void SetName(std::string name) { name_ = std::move(name); }

        void AddInput(uint32_t input_id);
        void RemoveInput(uint32_t input_id);
        bool HasInput(uint32_t input_id) const;
        const std::vector<uint32_t>& InputIds() const { return input_ids_; }

        void AddChannelSource(uint32_t channel_id);
        void RemoveChannelSource(uint32_t channel_id);
        bool HasChannelSource(uint32_t channel_id) const;
        const std::vector<uint32_t>& ChannelSourceIds() const { return channel_source_ids_; }

        float PeakLevel() const { return peak_level_.load(std::memory_order_relaxed); }
        void SetPeakLevel(float p) { peak_level_.store(p, std::memory_order_relaxed); }

        void SetVolume(float v) { volume_.store(v, std::memory_order_relaxed); }
        float Volume() const { return volume_.load(std::memory_order_relaxed); }
        void SetMuted(bool m) { muted_.store(m, std::memory_order_relaxed); }
        bool Muted() const { return muted_.load(std::memory_order_relaxed); }

        void SetSolo(bool s) { solo_ = s; }
        bool Solo() const { return solo_; }

        std::shared_ptr<ControlGain> GetOrCreateInputControl(uint32_t input_id);
        // Only smoothed_gain is used, to fade the connection when solo opens or closes it.
        std::shared_ptr<ControlGain> GetOrCreateSourceGate(uint32_t channel_id);
        void SetInputVolume(uint32_t input_id, float volume);
        float InputVolume(uint32_t input_id) const;
        void SetInputMuted(uint32_t input_id, bool muted);
        bool InputMuted(uint32_t input_id) const;

        using TapFn = std::function<void(const float*, uint32_t)>;
        void SetTap(TapFn tap);
        void ClearTap();
        void InvokeTap(const float* samples, uint32_t frames) const;

        float SmoothedGain() const { return smoothed_gain_; }
        void SetSmoothedGain(float g) { smoothed_gain_ = g; }

        PeakLimiter limiter;       // Mixer-thread-only
        float output_gate = 1.0f;  // Mixer-thread-only

    private:
        uint32_t id_;
        std::string name_;
        uint32_t channel_count_;
        uint32_t sample_rate_;

        std::vector<uint32_t> input_ids_;
        std::vector<uint32_t> channel_source_ids_;
        std::unordered_map<uint32_t, std::shared_ptr<ControlGain>> input_controls_;
        std::unordered_map<uint32_t, std::shared_ptr<ControlGain>> source_gates_;
        bool solo_ = false;

        mutable std::mutex tap_mutex_;
        std::shared_ptr<const TapFn> tap_;

        std::atomic<float> peak_level_{ 0.0f };
        std::atomic<float> volume_{ 1.0f };
        std::atomic<bool> muted_{ false };
        float smoothed_gain_ = 1.0f;
    };

    struct RoutingSnapshot {
        struct InputEntry {
            uint32_t id = 0;
            std::shared_ptr<IInputSource> source;
            std::shared_ptr<ControlGain> global_gain;
        };
        struct ChannelInputRef {
            size_t input_index = 0;
            std::shared_ptr<ControlGain> channel_gain;
        };
        struct ChannelSourceRef {
            size_t channel_index = 0;
            std::shared_ptr<ControlGain> gate;
            bool open = true;
        };
        struct ChannelEntry {
            uint32_t id = 0;
            std::shared_ptr<Channel> channel;
            std::vector<ChannelInputRef> inputs;
            std::vector<ChannelSourceRef> sources;
            std::vector<size_t> output_indices;
            // What solo lets through
            bool inputs_open = true;
            bool outputs_open = true;
        };
        struct OutputEntry {
            uint32_t id = 0;
            std::shared_ptr<Output> output;
        };

        std::vector<InputEntry> inputs;
        std::vector<ChannelEntry> channels; // Topologically sorted (upstream before downstream)
        std::vector<OutputEntry> outputs;
    };

    class ScopedMmcssThread {
    public:
        explicit ScopedMmcssThread(const wchar_t* task_name);
        ~ScopedMmcssThread();

        ScopedMmcssThread(const ScopedMmcssThread&) = delete;
        ScopedMmcssThread& operator=(const ScopedMmcssThread&) = delete;

    private:
        void* handle_ = nullptr;
    };

    // Packet loss of one stream over the last seconds.
    class LossWindow {
    public:
        void AddReceived(std::chrono::steady_clock::time_point now, uint32_t lost_before);
        float Percent(std::chrono::steady_clock::time_point now) const;

    private:
        static constexpr int64_t kSeconds = 10;
        struct Bucket {
            int64_t second = -kSeconds;
            uint32_t received = 0;
            uint32_t lost = 0;
        };
        std::array<Bucket, kSeconds> buckets_{};
    };

    struct NetworkStreamTracker {
        // A stream belongs to the address it started from. Another address can only take over once
        // the owner has been silent this long, for example because its DHCP lease changed.
        static constexpr std::chrono::seconds kSourceTimeout{ 3 };
        // So many late packets in a row, 100 ms of audio, are a restarted sender.
        static constexpr uint32_t kRestartPackets = 20;

        bool has_source = false;
        uint32_t source_ip = 0;
        bool has_seq = false;
        uint32_t last_seq = 0;
        uint64_t last_timestamp_us = 0;
        uint32_t late_run = 0;      // late packets in a row, in rising order
        uint32_t last_late_seq = 0;
        uint32_t lost_before = 0; // packets missing before the one just accepted
        float last_frame[2] = { 0.0f, 0.0f };
        std::chrono::steady_clock::time_point last_seen{};

        // Call for every packet, before ProcessPacket. Returns false if the packet must be ignored.
        bool AcceptSource(uint32_t ip, std::chrono::steady_clock::time_point now);
        // Returns false for a late or doubled packet. If the server has a key, the timestamp must
        // have passed its ReplayGuard.
        bool ProcessPacket(uint32_t seq, const float* samples, uint32_t frame_count,
            std::vector<float>& gap_frames_out, uint64_t timestamp_us = 0);
    };

#ifdef _WIN32
    void ResetOutputSessionVolume(const ma_device_id& dev_id);
    bool IsProcessAlive(uint32_t pid);
    uint32_t FindRunningPidByName(const std::string& exe_name);
#endif

    std::shared_ptr<AudioEngine::PlatformWatcherImpl> CreatePlatformWatcher(std::atomic<bool>* endpoints_changed);
    void DestroyPlatformWatcher(std::shared_ptr<AudioEngine::PlatformWatcherImpl>& watcher);
    void NotifySessionBlockerEndpointsChanged(const std::shared_ptr<AudioEngine::SessionBlockerImpl>& blocker);

}
