#include "audio_internal.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>

#ifdef _WIN32
#include <wrl/client.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <windows.h>
using Microsoft::WRL::ComPtr;
#endif

namespace audio {

    // -------------------------------------------------------------------------
    // InputSource (physical capture device via miniaudio)
    // -------------------------------------------------------------------------

    InputSource::InputSource(uint32_t id, DeviceInfo device, ma_context* context, ma_format fmt,
        uint32_t channels, uint32_t sample_rate, AudioEngine* engine)
        : id_(id), device_(std::move(device)), context_(context), format_(fmt),
        channel_count_(channels), sample_rate_(sample_rate), engine_(engine),
        stream_buf_(channels, sample_rate) {
    }

    InputSource::~InputSource() {
        Stop();
    }

    void InputSource::CaptureCallback(ma_device* device, void*, const void* input,
        ma_uint32 frame_count) {
        auto* self = static_cast<InputSource*>(device->pUserData);
        if (!self || !input || frame_count == 0) return;

        if (self->format_ == ma_format_f32) {
            self->stream_buf_.PushFrames(static_cast<const float*>(input), frame_count);
        }
    }

    void InputSource::NotificationCallback(const ma_device_notification* notification) {
        if (!notification || !notification->pDevice) return;
        auto* self = static_cast<InputSource*>(notification->pDevice->pUserData);
        if (!self) return;

        if (notification->type == ma_device_notification_type_stopped ||
            notification->type == ma_device_notification_type_interruption_began) {
            if (self->want_running_.load(std::memory_order_acquire)) {
                self->device_lost_.store(true, std::memory_order_release);
                self->running_.store(false, std::memory_order_release);
                if (self->engine_) self->engine_->MarkTopologyDirty();
            }
        }
    }

    bool InputSource::Start() {
        if (running_.load(std::memory_order_acquire)) return true;

        if (device_initialized_) {
            ma_device_uninit(&capture_device_);
            device_initialized_ = false;
        }

        device_lost_.store(false, std::memory_order_release);
        stream_buf_.Reset();

        ma_device_config cfg = ma_device_config_init(ma_device_type_capture);
        cfg.capture.pDeviceID = &device_.id;
        cfg.capture.format = format_;
        cfg.capture.channels = channel_count_;
        cfg.sampleRate = sample_rate_;
        cfg.dataCallback = &InputSource::CaptureCallback;
        cfg.notificationCallback = &InputSource::NotificationCallback;
        cfg.pUserData = this;
        cfg.performanceProfile = ma_performance_profile_low_latency;
        cfg.periodSizeInMilliseconds = 10;

        // Device initialization can block inside an OS audio backend. Do not
        // retry a busy/stale endpoint synchronously on the UI/bridge thread.
        ma_result result = ma_device_init(context_, &cfg, &capture_device_);

        if (result != MA_SUCCESS) {
            std::cerr << "[audio] failed to init capture device: " << device_.name
                << " (" << ma_result_description(result) << ")\n";
            return false;
        }
        device_initialized_ = true;

        want_running_.store(true, std::memory_order_release);
        if (ma_device_start(&capture_device_) != MA_SUCCESS) {
            std::cerr << "[audio] failed to start capture device: " << device_.name << "\n";
            want_running_.store(false, std::memory_order_release);
            ma_device_uninit(&capture_device_);
            device_initialized_ = false;
            return false;
        }

        running_.store(true, std::memory_order_release);
        return true;
    }

    void InputSource::Stop() {
        want_running_.store(false, std::memory_order_release);
        if (device_initialized_) {
            ma_device_uninit(&capture_device_);
            device_initialized_ = false;
        }
        device_lost_.store(false, std::memory_order_release);
        running_.store(false, std::memory_order_release);
    }

    // -------------------------------------------------------------------------
    // AppInputSource (event-driven WASAPI process loopback capture)
    // -------------------------------------------------------------------------

#ifdef _WIN32
    class LoopbackActivateHandler : public IActivateAudioInterfaceCompletionHandler,
        public IAgileObject {
    public:
        STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
            if (!ppv) return E_POINTER;
            if (riid == __uuidof(IUnknown) || riid == __uuidof(IActivateAudioInterfaceCompletionHandler)) {
                *ppv = static_cast<IActivateAudioInterfaceCompletionHandler*>(this);
                AddRef();
                return S_OK;
            }
            if (riid == __uuidof(IAgileObject)) {
                *ppv = static_cast<IAgileObject*>(this);
                AddRef();
                return S_OK;
            }
            *ppv = nullptr;
            return E_NOINTERFACE;
        }
        STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref_); }
        STDMETHODIMP_(ULONG) Release() override {
            ULONG r = InterlockedDecrement(&ref_);
            if (r == 0) delete this;
            return r;
        }
        STDMETHODIMP ActivateCompleted(IActivateAudioInterfaceAsyncOperation* op) override {
            HRESULT hr_activate = E_FAIL;
            IUnknown* punk = nullptr;
            op->GetActivateResult(&hr_activate, &punk);
            if (SUCCEEDED(hr_activate) && punk) {
                punk->QueryInterface(__uuidof(IAudioClient), (void**)client.GetAddressOf());
            }
            if (punk) punk->Release();
            result_hr = hr_activate;
            SetEvent(done_event);
            return S_OK;
        }

        ComPtr<IAudioClient> client;
        HRESULT result_hr = E_FAIL;
        HANDLE done_event = nullptr;

    private:
        volatile LONG ref_ = 1;
    };

    struct AppInputSource::Impl {
        ComPtr<LoopbackActivateHandler> handler;
        ComPtr<IAudioClient> audio_client;
        ComPtr<IAudioCaptureClient> capture_client;
        HANDLE stop_event = nullptr;
        HANDLE sample_ready_event = nullptr;
        bool event_driven = false;
        std::thread capture_thread;
        ~Impl() {
            if (stop_event) CloseHandle(stop_event);
            if (sample_ready_event) CloseHandle(sample_ready_event);
        }
    };
#else
    struct AppInputSource::Impl {};
#endif

    AppInputSource::AppInputSource(uint32_t id, AppInfo app, uint32_t channels,
        uint32_t sample_rate, AudioEngine* engine)
        : id_(id), app_(std::move(app)), channel_count_(channels), sample_rate_(sample_rate),
        engine_(engine), stream_buf_(channels, sample_rate) {
    }

    AppInputSource::~AppInputSource() {
        Stop();
    }

#ifdef _WIN32
    bool AppInputSource::ActivateLoopbackClient() {
        AUDIOCLIENT_ACTIVATION_PARAMS activation_params = {};
        activation_params.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
        activation_params.ProcessLoopbackParams.TargetProcessId = (DWORD)app_.pid;
        activation_params.ProcessLoopbackParams.ProcessLoopbackMode =
            PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;

        PROPVARIANT prop{};
        PropVariantInit(&prop);
        prop.vt = VT_BLOB;
        prop.blob.cbSize = sizeof(activation_params);
        prop.blob.pBlobData = reinterpret_cast<BYTE*>(&activation_params);

        impl_->handler = new LoopbackActivateHandler();
        impl_->handler->done_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);

        ComPtr<IActivateAudioInterfaceAsyncOperation> async_op;
        HRESULT hr = ActivateAudioInterfaceAsync(
            VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, __uuidof(IAudioClient),
            &prop, impl_->handler.Get(), async_op.GetAddressOf());
        if (FAILED(hr)) {
            std::cerr << "[audio] ActivateAudioInterfaceAsync failed for pid " << app_.pid
                << " hr=0x" << std::hex << hr << std::dec << "\n";
            if (impl_->handler->done_event) {
                CloseHandle(impl_->handler->done_event);
                impl_->handler->done_event = nullptr;
            }
            return false;
        }

        constexpr DWORD kActivationTimeoutMs = 5000;
        DWORD wait_res = WaitForSingleObject(impl_->handler->done_event, kActivationTimeoutMs);
        CloseHandle(impl_->handler->done_event);
        impl_->handler->done_event = nullptr;

        if (wait_res != WAIT_OBJECT_0) {
            std::cerr << "[audio] process-loopback activation timed out for pid " << app_.pid
                << " (\"" << app_.name << "\")\n";
            return false;
        }

        if (FAILED(impl_->handler->result_hr) || !impl_->handler->client) {
            std::cerr << "[audio] process-loopback activation failed for pid " << app_.pid
                << " hr=0x" << std::hex << impl_->handler->result_hr << std::dec << "\n";
            return false;
        }
        impl_->audio_client = impl_->handler->client;
        return true;
    }

    bool AppInputSource::ConfigureAndStartClient() {
        ComPtr<IAudioClient2> client2;
        if (SUCCEEDED(impl_->audio_client.As(&client2))) {
            AudioClientProperties props = {};
            props.cbSize = sizeof(props);
            props.eCategory = AudioCategory_Media;
            client2->SetClientProperties(&props);
        }

        WAVEFORMATEX wf{};
        wf.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
        wf.nChannels = (WORD)channel_count_;
        wf.nSamplesPerSec = sample_rate_;
        wf.wBitsPerSample = 32;
        wf.nBlockAlign = (WORD)(wf.nChannels * wf.wBitsPerSample / 8);
        wf.nAvgBytesPerSec = wf.nSamplesPerSec * wf.nBlockAlign;
        wf.cbSize = 0;

        const REFERENCE_TIME buffer_duration = 20 * 10000; // 20 ms
        impl_->sample_ready_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);

        DWORD flags = AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
        HRESULT hr = impl_->audio_client->Initialize(
            AUDCLNT_SHAREMODE_SHARED, flags, buffer_duration, 0, &wf, nullptr);

        if (SUCCEEDED(hr) && impl_->sample_ready_event) {
            hr = impl_->audio_client->SetEventHandle(impl_->sample_ready_event);
            if (SUCCEEDED(hr)) {
                impl_->event_driven = true;
            }
        }

        if (!impl_->event_driven) {
            // Fallback if driver/OS rejects EVENTCALLBACK on process loopback
            impl_->audio_client.Reset();
            if (!ActivateLoopbackClient()) return false;
            hr = impl_->audio_client->Initialize(
                AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK,
                buffer_duration, 0, &wf, nullptr);
            if (FAILED(hr)) {
                std::cerr << "[audio] IAudioClient::Initialize failed for pid " << app_.pid
                    << " hr=0x" << std::hex << hr << std::dec << "\n";
                return false;
            }
        }

        hr = impl_->audio_client->GetService(__uuidof(IAudioCaptureClient),
            (void**)impl_->capture_client.GetAddressOf());
        if (FAILED(hr)) {
            std::cerr << "[audio] GetService(IAudioCaptureClient) failed for pid " << app_.pid << "\n";
            return false;
        }

        hr = impl_->audio_client->Start();
        if (FAILED(hr)) {
            std::cerr << "[audio] IAudioClient::Start failed for pid " << app_.pid << "\n";
            return false;
        }
        return true;
    }

    void AppInputSource::CaptureThreadMain() {
        HRESULT hr_co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        bool co_inited = SUCCEEDED(hr_co);
        ScopedMmcssThread mmcss(L"Audio");

        std::vector<float> silence(kMixerTickFrames * channel_count_, 0.0f);
        HANDLE handles[2] = { impl_->stop_event, impl_->sample_ready_event };

        while (true) {
            DWORD wait_res = impl_->event_driven
                ? WaitForMultipleObjects(2, handles, FALSE, 25)
                : WaitForSingleObject(impl_->stop_event, 5);

            if (wait_res == WAIT_OBJECT_0) {
                break; // stop_event signaled
            }

            UINT32 packet_frames = 0;
            HRESULT hr_size = impl_->capture_client->GetNextPacketSize(&packet_frames);
            if (FAILED(hr_size)) {
                std::cerr << "[audio] GetNextPacketSize failed for pid " << app_.pid
                    << " hr=0x" << std::hex << hr_size << std::dec << "\n";
                device_lost_.store(true, std::memory_order_release);
                running_.store(false, std::memory_order_release);
                if (engine_) engine_->MarkTopologyDirty();
                break;
            }

            if (packet_frames == 0 && wait_res == WAIT_TIMEOUT) {
                // App is quiet/idle; feed silence so VU meter decays cleanly
                stream_buf_.PushFrames(silence.data(), kMixerTickFrames);
                continue;
            }

            while (packet_frames != 0) {
                BYTE* data = nullptr;
                UINT32 frames = 0;
                DWORD flags = 0;
                HRESULT hr2 = impl_->capture_client->GetBuffer(&data, &frames, &flags, nullptr, nullptr);
                if (FAILED(hr2)) {
                    std::cerr << "[audio] GetBuffer failed for pid " << app_.pid
                        << " hr=0x" << std::hex << hr2 << std::dec << "\n";
                    packet_frames = 0;
                    break;
                }

                if (frames > 0) {
                    if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
                        if (silence.size() < (size_t)frames * channel_count_) {
                            silence.assign((size_t)frames * channel_count_, 0.0f);
                        }
                        stream_buf_.PushFrames(silence.data(), frames);
                    } else {
                        stream_buf_.PushFrames(reinterpret_cast<const float*>(data), frames);
                    }
                }

                impl_->capture_client->ReleaseBuffer(frames);
                if (FAILED(impl_->capture_client->GetNextPacketSize(&packet_frames))) {
                    packet_frames = 0;
                }
            }
        }

        if (co_inited) {
            CoUninitialize();
        }
    }

    bool AppInputSource::Start() {
        if (running_.load(std::memory_order_acquire)) return true;
        device_lost_.store(false, std::memory_order_release);
        stream_buf_.Reset();

        impl_ = std::make_unique<Impl>();
        if (!ActivateLoopbackClient()) {
            impl_.reset();
            return false;
        }
        if (!ConfigureAndStartClient()) {
            impl_.reset();
            return false;
        }

        impl_->stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        running_.store(true, std::memory_order_release);
        impl_->capture_thread = std::thread([this]() { CaptureThreadMain(); });
        return true;
    }

    void AppInputSource::Stop() {
        if (impl_) {
            if (impl_->stop_event) SetEvent(impl_->stop_event);
            if (impl_->capture_thread.joinable()) impl_->capture_thread.join();
            if (impl_->audio_client) impl_->audio_client->Stop();
            impl_.reset();
        }
        device_lost_.store(false, std::memory_order_release);
        running_.store(false, std::memory_order_release);
    }

    bool AppInputSource::RestartForPid(uint32_t new_pid) {
        Stop();
        app_.pid = new_pid;
        return Start();
    }
#else
    bool AppInputSource::Start() {
        std::cerr << "[audio] per-application capture for \"" << app_.name
            << "\" is not implemented on this platform yet\n";
        return false;
    }
    void AppInputSource::Stop() {}
    bool AppInputSource::RestartForPid(uint32_t) { return false; }
#endif

    // -------------------------------------------------------------------------
    // NetworkInputSource
    // -------------------------------------------------------------------------

    NetworkInputSource::NetworkInputSource(uint32_t id, uint32_t device_id, bool persistent_id,
        std::string name, uint32_t channels, AudioEngine* engine)
        : id_(id), device_id_(device_id), persistent_id_(persistent_id), name_(std::move(name)),
        channel_count_(channels), engine_(engine), stream_buf_(channels, kEngineSampleRate) {
    }

    NetworkInputSource::~NetworkInputSource() {
        Stop();
    }

    bool NetworkInputSource::Start() {
        if (running_.load(std::memory_order_acquire)) return true;
        stream_buf_.Reset();
        if (engine_) engine_->RegisterNetworkInput(device_id_, this);
        running_.store(true, std::memory_order_release);
        return true;
    }

    void NetworkInputSource::Stop() {
        if (!running_.load(std::memory_order_acquire)) return;
        if (engine_) engine_->UnregisterNetworkInput(device_id_, this);
        running_.store(false, std::memory_order_release);
    }

    uint32_t NetworkInputSource::TargetLatencyMs() const {
        return engine_ ? engine_->NetworkLatencyMs() : 30;
    }

    void NetworkInputSource::PushPacketSamples(const float* samples, uint32_t frames) {
        if (!running_.load(std::memory_order_acquire) || !samples || frames == 0) return;
        stream_buf_.PushFrames(samples, frames);
    }

    // -------------------------------------------------------------------------
    // SyntheticInputSource
    // -------------------------------------------------------------------------

    SyntheticInputSource::SyntheticInputSource(uint32_t id, std::string name, uint32_t channels, uint32_t sample_rate)
        : id_(id), name_(std::move(name)), stream_buf_(channels, sample_rate) {
    }

}
