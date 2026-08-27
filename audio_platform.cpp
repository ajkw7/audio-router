#include "audio_internal.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#ifdef _WIN32
#include <wrl/client.h>
#include <mmdeviceapi.h>
#include <audiopolicy.h>
#include <windows.h>
#include <tlhelp32.h>
#include <shellapi.h>
#include <avrt.h>
using Microsoft::WRL::ComPtr;

MIDL_INTERFACE("f8679f50-850a-41cf-9c72-430f290290c8")
IPolicyConfig : public IUnknown {
public:
    virtual HRESULT STDMETHODCALLTYPE GetMixFormat(PCWSTR, void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat(PCWSTR, INT, void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE ResetDeviceFormat(PCWSTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat(PCWSTR, void*, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod(PCWSTR, INT, void*, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDefaultEndpoint(PCWSTR wszDeviceId, ERole eRole) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetEndpointVisibility(PCWSTR, INT) = 0;
};

class __declspec(uuid("870af99c-171d-4f9e-af0d-e63df40c2bc9")) CPolicyConfigClient;
#elif defined(__APPLE__)
#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
#elif defined(__linux__)
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace audio {

    // -------------------------------------------------------------------------
    // MMCSS Thread Priority
    // -------------------------------------------------------------------------

    ScopedMmcssThread::ScopedMmcssThread(const wchar_t* task_name) {
#ifdef _WIN32
        DWORD task_index = 0;
        handle_ = AvSetMmThreadCharacteristicsW(task_name, &task_index);
#else
        (void)task_name;
#endif
    }

    ScopedMmcssThread::~ScopedMmcssThread() {
#ifdef _WIN32
        if (handle_) {
            AvRevertMmThreadCharacteristics(static_cast<HANDLE>(handle_));
            handle_ = nullptr;
        }
#endif
    }

    // -------------------------------------------------------------------------
    // Windows Platform Helpers & Hotplug Watcher
    // -------------------------------------------------------------------------

#ifdef _WIN32
    static std::string WStringToUtf8(const std::wstring& w) {
        if (w.empty()) return "";
        int len = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
        if (len <= 0) return "";
        std::string s((size_t)len - 1, '\0');
        WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, s.data(), len, nullptr, nullptr);
        return s;
    }

    static std::wstring Utf8ToWString(const std::string& s) {
        if (s.empty()) return L"";
        int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
        if (len <= 0) return L"";
        std::wstring w((size_t)len - 1, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), len);
        return w;
    }

    static std::string ProcessNameForPid(DWORD pid) {
        HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!h) return {};
        wchar_t path[MAX_PATH]{};
        DWORD size = MAX_PATH;
        std::string name;
        if (QueryFullProcessImageNameW(h, 0, path, &size)) {
            std::wstring wpath(path);
            size_t slash = wpath.find_last_of(L"\\/");
            std::wstring wname = (slash == std::wstring::npos) ? wpath : wpath.substr(slash + 1);
            name = WStringToUtf8(wname);
        }
        CloseHandle(h);
        return name;
    }

    bool IsProcessAlive(uint32_t pid) {
        if (pid == 0) return false;
        HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
        if (!h) return false;
        DWORD code = 0;
        bool alive = GetExitCodeProcess(h, &code) && code == STILL_ACTIVE;
        CloseHandle(h);
        return alive;
    }

    uint32_t FindRunningPidByName(const std::string& exe_name) {
        if (exe_name.empty()) return 0;
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap == INVALID_HANDLE_VALUE) return 0;

        std::string target_lower = exe_name;
        std::transform(target_lower.begin(), target_lower.end(), target_lower.begin(),
            [](unsigned char c) { return (char)std::tolower(c); });

        PROCESSENTRY32W entry{};
        entry.dwSize = sizeof(entry);
        uint32_t found_pid = 0;
        if (Process32FirstW(snap, &entry)) {
            do {
                std::string pname = WStringToUtf8(entry.szExeFile);
                std::transform(pname.begin(), pname.end(), pname.begin(),
                    [](unsigned char c) { return (char)std::tolower(c); });
                if (pname == target_lower) {
                    found_pid = (uint32_t)entry.th32ProcessID;
                    break;
                }
            } while (Process32NextW(snap, &entry));
        }
        CloseHandle(snap);
        return found_pid;
    }

    void ResetOutputSessionVolume(const ma_device_id& dev_id) {
        ComPtr<IMMDeviceEnumerator> enumerator;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
            __uuidof(IMMDeviceEnumerator), (void**)enumerator.GetAddressOf()))) return;

        ComPtr<IMMDevice> device;
        if (FAILED(enumerator->GetDevice(dev_id.wasapi, device.GetAddressOf()))) return;

        ComPtr<IAudioSessionManager2> session_mgr;
        if (FAILED(device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
            (void**)session_mgr.GetAddressOf()))) return;

        ComPtr<IAudioSessionEnumerator> session_enum;
        if (FAILED(session_mgr->GetSessionEnumerator(session_enum.GetAddressOf()))) return;

        int count = 0;
        session_enum->GetCount(&count);
        DWORD our_pid = GetCurrentProcessId();
        for (int i = 0; i < count; ++i) {
            ComPtr<IAudioSessionControl> ctrl;
            if (FAILED(session_enum->GetSession(i, ctrl.GetAddressOf()))) continue;
            ComPtr<IAudioSessionControl2> ctrl2;
            if (FAILED(ctrl.As(&ctrl2))) continue;
            DWORD session_pid = 0;
            if (FAILED(ctrl2->GetProcessId(&session_pid)) || session_pid != our_pid) continue;

            ComPtr<ISimpleAudioVolume> vol;
            if (SUCCEEDED(ctrl.As(&vol))) {
                vol->SetMute(FALSE, nullptr);
                vol->SetMasterVolume(1.0f, nullptr);
            }
            break;
        }
    }

    class EndpointNotificationClient : public IMMNotificationClient {
    public:
        explicit EndpointNotificationClient(std::atomic<bool>* flag) : flag_(flag) {}

        STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
            if (!ppv) return E_POINTER;
            if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMNotificationClient)) {
                *ppv = static_cast<IMMNotificationClient*>(this);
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

        STDMETHODIMP OnDeviceStateChanged(LPCWSTR, DWORD) override {
            if (flag_) flag_->store(true, std::memory_order_release);
            return S_OK;
        }
        STDMETHODIMP OnDeviceAdded(LPCWSTR) override {
            if (flag_) flag_->store(true, std::memory_order_release);
            return S_OK;
        }
        STDMETHODIMP OnDeviceRemoved(LPCWSTR) override {
            if (flag_) flag_->store(true, std::memory_order_release);
            return S_OK;
        }
        STDMETHODIMP OnDefaultDeviceChanged(EDataFlow, ERole, LPCWSTR) override {
            if (flag_) flag_->store(true, std::memory_order_release);
            return S_OK;
        }
        STDMETHODIMP OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override {
            return S_OK;
        }

    private:
        volatile LONG ref_ = 1;
        std::atomic<bool>* flag_;
    };

    struct AudioEngine::PlatformWatcherImpl {
        ComPtr<IMMDeviceEnumerator> enumerator;
        ComPtr<EndpointNotificationClient> client;
    };
#else
    struct AudioEngine::PlatformWatcherImpl {};
#endif

    void AudioEngine::MarkTopologyDirty() {
        topology_dirty_.store(true, std::memory_order_release);
    }

    std::shared_ptr<AudioEngine::PlatformWatcherImpl> CreatePlatformWatcher(std::atomic<bool>* endpoints_changed) {
        auto w = std::make_shared<AudioEngine::PlatformWatcherImpl>();
#ifdef _WIN32
        if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
            __uuidof(IMMDeviceEnumerator), (void**)w->enumerator.GetAddressOf()))) {
            w->client = new EndpointNotificationClient(endpoints_changed);
            if (FAILED(w->enumerator->RegisterEndpointNotificationCallback(w->client.Get()))) {
                w->client.Reset();
            }
        }
#else
        (void)endpoints_changed;
#endif
        return w;
    }

    void DestroyPlatformWatcher(std::shared_ptr<AudioEngine::PlatformWatcherImpl>& watcher) {
#ifdef _WIN32
        if (watcher && watcher->enumerator && watcher->client) {
            watcher->enumerator->UnregisterEndpointNotificationCallback(watcher->client.Get());
        }
#endif
        watcher.reset();
    }

    std::vector<AppInfo> AudioEngine::EnumerateRunningApps() {
        std::vector<AppInfo> result;
#ifdef _WIN32
        ComPtr<IMMDeviceEnumerator> enumerator;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
            __uuidof(IMMDeviceEnumerator), (void**)enumerator.GetAddressOf()))) {
            return result;
        }

        ComPtr<IMMDevice> device;
        if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, device.GetAddressOf()))) {
            return result;
        }

        ComPtr<IAudioSessionManager2> session_mgr;
        if (FAILED(device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
            (void**)session_mgr.GetAddressOf()))) {
            return result;
        }

        ComPtr<IAudioSessionEnumerator> session_enum;
        if (FAILED(session_mgr->GetSessionEnumerator(session_enum.GetAddressOf()))) {
            return result;
        }

        int count = 0;
        session_enum->GetCount(&count);

        std::vector<uint32_t> seen_pids;
        for (int i = 0; i < count; ++i) {
            ComPtr<IAudioSessionControl> ctrl;
            if (FAILED(session_enum->GetSession(i, ctrl.GetAddressOf()))) continue;

            ComPtr<IAudioSessionControl2> ctrl2;
            if (FAILED(ctrl.As(&ctrl2))) continue;

            DWORD pid = 0;
            if (FAILED(ctrl2->GetProcessId(&pid)) || pid == 0) continue;
            if (std::find(seen_pids.begin(), seen_pids.end(), pid) != seen_pids.end()) continue;

            AudioSessionState state;
            if (FAILED(ctrl2->GetState(&state)) || state == AudioSessionStateExpired) continue;

            std::string name = ProcessNameForPid(pid);
            if (name.empty()) continue;

            seen_pids.push_back(pid);
            result.push_back({ pid, name });
        }
#endif
        return result;
    }

    // -------------------------------------------------------------------------
    // Virtual Cable Support
    // -------------------------------------------------------------------------

#ifdef _WIN32
    static std::wstring GetDefaultPlaybackDeviceIdW() {
        ComPtr<IMMDeviceEnumerator> enumerator;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
            __uuidof(IMMDeviceEnumerator), (void**)enumerator.GetAddressOf()))) {
            return L"";
        }
        ComPtr<IMMDevice> device;
        if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, device.GetAddressOf()))) {
            return L"";
        }
        LPWSTR id = nullptr;
        if (FAILED(device->GetId(&id)) || !id) return L"";
        std::wstring result(id);
        CoTaskMemFree(id);
        return result;
    }

    static bool SetDefaultPlaybackDeviceW(const std::wstring& device_id) {
        if (device_id.empty()) return false;
        ComPtr<IPolicyConfig> policy_config;
        if (FAILED(CoCreateInstance(__uuidof(CPolicyConfigClient), nullptr, CLSCTX_ALL,
            __uuidof(IPolicyConfig), (void**)policy_config.GetAddressOf()))) {
            std::cerr << "[audio] SetDefaultPlaybackDeviceW: failed to create PolicyConfigClient\n";
            return false;
        }
        bool all_ok = true;
        for (ERole role : { eConsole, eMultimedia, eCommunications }) {
            HRESULT hr = policy_config->SetDefaultEndpoint(device_id.c_str(), role);
            if (FAILED(hr)) {
                std::cerr << "[audio] SetDefaultEndpoint failed for role " << (int)role
                    << " hr=0x" << std::hex << hr << std::dec << "\n";
                all_ok = false;
            }
        }
        return all_ok;
    }

    static bool IsVirtualCableDeviceName(const std::string& name) {
        return name.find("VB-Audio Virtual Cable") != std::string::npos ||
               name.find("CABLE Input") != std::string::npos;
    }
#elif defined(__APPLE__)
    static bool IsVirtualCableDeviceName(const std::string& name) {
        return name.find("BlackHole") != std::string::npos;
    }
#elif defined(__linux__)
    static bool IsValidPulseSinkName(const std::string& s) {
        if (s.empty() || s.size() > 256) return false;
        for (unsigned char c : s) {
            if (c <= 0x20 || c >= 0x7F) return false;
        }
        return true;
    }

    static int RunPactl(const std::vector<const char*>& args, std::string* stdout_out = nullptr) {
        int pipefd[2] = { -1, -1 };
        if (stdout_out && pipe(pipefd) != 0) return -1;

        pid_t pid = fork();
        if (pid < 0) {
            if (stdout_out) { close(pipefd[0]); close(pipefd[1]); }
            return -1;
        }
        if (pid == 0) {
            if (stdout_out) {
                close(pipefd[0]);
                dup2(pipefd[1], STDOUT_FILENO);
                close(pipefd[1]);
            }
            std::vector<char*> argv;
            argv.reserve(args.size() + 1);
            for (const char* a : args) argv.push_back(const_cast<char*>(a));
            argv.push_back(nullptr);
            execvp("pactl", argv.data());
            _exit(127);
        }

        if (stdout_out) {
            close(pipefd[1]);
            stdout_out->clear();
            char buf[256];
            ssize_t n = 0;
            while ((n = read(pipefd[0], buf, sizeof(buf))) > 0) {
                stdout_out->append(buf, (size_t)n);
            }
            close(pipefd[0]);
            while (!stdout_out->empty() &&
                   (stdout_out->back() == '\n' || stdout_out->back() == '\r')) {
                stdout_out->pop_back();
            }
        }

        int status = 0;
        if (waitpid(pid, &status, 0) < 0) return -1;
        return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    }
#endif

    bool AudioEngine::VirtualCableInstalled() {
#if defined(_WIN32) || defined(__APPLE__)
        for (auto& d : EnumeratePlaybackDevices()) {
            if (IsVirtualCableDeviceName(d.name)) return true;
        }
        return false;
#elif defined(__linux__)
        return true;
#else
        return false;
#endif
    }

#ifdef _WIN32
    bool AudioEngine::EnableVirtualCableWindows() {
        auto devices = EnumeratePlaybackDevices();
        const DeviceInfo* found = nullptr;
        for (auto& d : devices) {
            if (IsVirtualCableDeviceName(d.name)) { found = &d; break; }
        }
        if (!found) {
            std::cerr << "[audio] EnableVirtualCable: no VB-Cable device found\n";
            return false;
        }

        std::wstring previous = GetDefaultPlaybackDeviceIdW();
        if (!SetDefaultPlaybackDeviceW(found->id.wasapi)) return false;

        virtual_cable_previous_default_ = WStringToUtf8(previous);
        virtual_cable_active_ = true;
        return true;
    }
#elif defined(__APPLE__)
    bool AudioEngine::EnableVirtualCableMac() {
        AudioObjectPropertyAddress addr{ kAudioHardwarePropertyDevices,
            kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
        UInt32 data_size = 0;
        if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &addr, 0, nullptr, &data_size) != noErr) {
            return false;
        }
        std::vector<AudioObjectID> device_ids(data_size / sizeof(AudioObjectID));
        if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, nullptr, &data_size,
            device_ids.data()) != noErr) {
            return false;
        }

        AudioObjectID cable_id = kAudioObjectUnknown;
        for (AudioObjectID id : device_ids) {
            AudioObjectPropertyAddress name_addr{ kAudioObjectPropertyName,
                kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
            CFStringRef name_ref = nullptr;
            UInt32 name_size = sizeof(name_ref);
            if (AudioObjectGetPropertyData(id, &name_addr, 0, nullptr, &name_size, &name_ref) != noErr
                || !name_ref) {
                continue;
            }
            char buf[256] = {};
            CFStringGetCString(name_ref, buf, sizeof(buf), kCFStringEncodingUTF8);
            CFRelease(name_ref);
            if (IsVirtualCableDeviceName(std::string(buf))) { cable_id = id; break; }
        }
        if (cable_id == kAudioObjectUnknown) {
            std::cerr << "[audio] EnableVirtualCable: no BlackHole device found\n";
            return false;
        }

        AudioObjectPropertyAddress default_addr{ kAudioHardwarePropertyDefaultOutputDevice,
            kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
        AudioObjectID previous_id = kAudioObjectUnknown;
        UInt32 previous_size = sizeof(previous_id);
        AudioObjectGetPropertyData(kAudioObjectSystemObject, &default_addr, 0, nullptr,
            &previous_size, &previous_id);

        if (AudioObjectSetPropertyData(kAudioObjectSystemObject, &default_addr, 0, nullptr,
            sizeof(cable_id), &cable_id) != noErr) {
            return false;
        }

        virtual_cable_previous_default_ = std::to_string(previous_id);
        virtual_cable_active_ = true;
        return true;
    }
#elif defined(__linux__)
    bool AudioEngine::EnableVirtualCableLinux() {
        std::string previous_sink;
        RunPactl({ "pactl", "get-default-sink" }, &previous_sink);
        if (!IsValidPulseSinkName(previous_sink)) previous_sink.clear();

        std::string mod_out;
        int rc = RunPactl({
            "pactl", "load-module", "module-null-sink",
            "sink_name=audiorouter_cable",
            "sink_properties=device.description=AudioRouter-Cable"
        }, &mod_out);

        int module_index = (rc == 0 && !mod_out.empty()) ? std::atoi(mod_out.c_str()) : -1;
        if (module_index < 0) {
            std::cerr << "[audio] EnableVirtualCable: pactl load-module failed "
                "(is PulseAudio/PipeWire running?)\n";
            return false;
        }

        if (RunPactl({ "pactl", "set-default-sink", "audiorouter_cable" }) != 0) {
            std::cerr << "[audio] EnableVirtualCable: pactl set-default-sink failed\n";
            std::string mod_str = std::to_string(module_index);
            RunPactl({ "pactl", "unload-module", mod_str.c_str() });
            return false;
        }

        virtual_cable_previous_default_ = previous_sink;
        virtual_cable_module_index_ = module_index;
        virtual_cable_active_ = true;
        return true;
    }
#endif

    bool AudioEngine::EnableVirtualCable() {
        if (virtual_cable_active_) return true;
#ifdef _WIN32
        return EnableVirtualCableWindows();
#elif defined(__APPLE__)
        return EnableVirtualCableMac();
#elif defined(__linux__)
        return EnableVirtualCableLinux();
#else
        return false;
#endif
    }

    void AudioEngine::DisableVirtualCable() {
        if (!virtual_cable_active_) return;

#ifdef _WIN32
        if (!virtual_cable_previous_default_.empty()) {
            SetDefaultPlaybackDeviceW(Utf8ToWString(virtual_cable_previous_default_));
        }
#elif defined(__APPLE__)
        if (!virtual_cable_previous_default_.empty()) {
            AudioObjectID previous_id = (AudioObjectID)std::stoul(virtual_cable_previous_default_);
            AudioObjectPropertyAddress default_addr{ kAudioHardwarePropertyDefaultOutputDevice,
                kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
            AudioObjectSetPropertyData(kAudioObjectSystemObject, &default_addr, 0, nullptr,
                sizeof(previous_id), &previous_id);
        }
#elif defined(__linux__)
        if (IsValidPulseSinkName(virtual_cable_previous_default_)) {
            RunPactl({ "pactl", "set-default-sink", virtual_cable_previous_default_.c_str() });
        }
        if (virtual_cable_module_index_ >= 0) {
            std::string mod_str = std::to_string(virtual_cable_module_index_);
            RunPactl({ "pactl", "unload-module", mod_str.c_str() });
            virtual_cable_module_index_ = -1;
        }
#endif

        virtual_cable_previous_default_.clear();
        virtual_cable_active_ = false;
    }

    const char* AudioEngine::VirtualCableDownloadUrl() {
#ifdef _WIN32
        return "https://vb-audio.com/Cable/";
#elif defined(__APPLE__)
        return "https://github.com/ExistentialAudio/BlackHole";
#else
        return "";
#endif
    }

    const char* AudioEngine::VirtualCableDriverName() {
#ifdef _WIN32
        return "VB-Cable";
#elif defined(__APPLE__)
        return "BlackHole";
#else
        return "";
#endif
    }

    void AudioEngine::OpenVirtualCableDownloadPage() {
        const char* url = VirtualCableDownloadUrl();
        if (!url || !*url) return;
#ifdef _WIN32
        HINSTANCE result = ShellExecuteA(nullptr, "open", url, nullptr, nullptr, SW_SHOWNORMAL);
        auto code = reinterpret_cast<INT_PTR>(result);
        std::cerr << "[audio] ShellExecuteA(\"open\", \"" << url << "\") returned code=" << code
            << (code <= 32 ? " (FAILURE)" : " (success per Win32 docs)") << "\n";
#elif defined(__APPLE__)
        std::string cmd = std::string("open \"") + url + "\"";
        system(cmd.c_str());
#endif
    }

}
