#include "audio_internal.h"
#include "config_store.h"
#include "default_devices.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <condition_variable>
#include <functional>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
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
#include <libproc.h>
#include <unistd.h>
#elif defined(__linux__)
#include <cerrno>
#include <fcntl.h>
#include <fstream>
#include <spawn.h>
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
        (void)endpoints_changed; // set by CompareDevices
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

        ComPtr<IMMDeviceCollection> collection;
        if (FAILED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, collection.GetAddressOf()))) {
            return result;
        }

        UINT dev_count = 0;
        if (FAILED(collection->GetCount(&dev_count))) {
            return result;
        }

        const DWORD self_pid = GetCurrentProcessId();
        std::vector<uint32_t> seen_pids;

        for (UINT d = 0; d < dev_count; ++d) {
            ComPtr<IMMDevice> device;
            if (FAILED(collection->Item(d, device.GetAddressOf()))) continue;

            ComPtr<IAudioSessionManager2> session_mgr;
            if (FAILED(device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
                (void**)session_mgr.GetAddressOf()))) continue;

            ComPtr<IAudioSessionEnumerator> session_enum;
            if (FAILED(session_mgr->GetSessionEnumerator(session_enum.GetAddressOf()))) continue;

            int count = 0;
            session_enum->GetCount(&count);
            for (int i = 0; i < count; ++i) {
                ComPtr<IAudioSessionControl> ctrl;
                if (FAILED(session_enum->GetSession(i, ctrl.GetAddressOf()))) continue;

                ComPtr<IAudioSessionControl2> ctrl2;
                if (FAILED(ctrl.As(&ctrl2))) continue;

                DWORD pid = 0;
                if (FAILED(ctrl2->GetProcessId(&pid)) || pid == 0 || pid == self_pid) continue;
                if (std::find(seen_pids.begin(), seen_pids.end(), pid) != seen_pids.end()) continue;

                AudioSessionState state;
                if (FAILED(ctrl2->GetState(&state)) || state == AudioSessionStateExpired) continue;

                std::string name = ProcessNameForPid(pid);
                if (name.empty()) continue;

                seen_pids.push_back(pid);
                result.push_back({ pid, name });
            }
        }

        std::sort(result.begin(), result.end(), [](const AppInfo& a, const AppInfo& b) {
            size_t len = std::min(a.name.size(), b.name.size());
            for (size_t i = 0; i < len; ++i) {
                unsigned char ca = static_cast<unsigned char>(std::tolower(static_cast<unsigned char>(a.name[i])));
                unsigned char cb = static_cast<unsigned char>(std::tolower(static_cast<unsigned char>(b.name[i])));
                if (ca != cb) return ca < cb;
            }
            if (a.name.size() != b.name.size()) return a.name.size() < b.name.size();
            return a.pid < b.pid;
        });
#endif
        return result;
    }

    // -------------------------------------------------------------------------
    // Virtual Cable Support
    // -------------------------------------------------------------------------

#ifdef _WIN32
    static std::wstring GetDefaultPlaybackDeviceIdW(ERole role) {
        ComPtr<IMMDeviceEnumerator> enumerator;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
            __uuidof(IMMDeviceEnumerator), (void**)enumerator.GetAddressOf()))) {
            return L"";
        }
        ComPtr<IMMDevice> device;
        if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, role, device.GetAddressOf()))) {
            return L"";
        }
        LPWSTR id = nullptr;
        if (FAILED(device->GetId(&id)) || !id) return L"";
        std::wstring result(id);
        CoTaskMemFree(id);
        return result;
    }

    static bool SetDefaultPlaybackDeviceW(const std::wstring& device_id,
        std::initializer_list<ERole> roles) {
        if (device_id.empty()) return false;
        ComPtr<IPolicyConfig> policy_config;
        if (FAILED(CoCreateInstance(__uuidof(CPolicyConfigClient), nullptr, CLSCTX_ALL,
            __uuidof(IPolicyConfig), (void**)policy_config.GetAddressOf()))) {
            std::cerr << "[audio] SetDefaultPlaybackDeviceW: failed to create PolicyConfigClient\n";
            return false;
        }
        bool all_ok = true;
        for (ERole role : roles) {
            HRESULT hr = policy_config->SetDefaultEndpoint(device_id.c_str(), role);
            if (FAILED(hr)) {
                std::cerr << "[audio] SetDefaultEndpoint failed for role " << (int)role
                    << " hr=0x" << std::hex << hr << std::dec << "\n";
                all_ok = false;
            }
        }
        return all_ok;
    }

    static DefaultDevices WindowsDefaultDevices() {
        using Role = DefaultDevices::Role;
        DefaultDevices devices;
        devices.get = [](Role role) {
            return WStringToUtf8(GetDefaultPlaybackDeviceIdW(
                role == Role::Communications ? eCommunications : eConsole));
        };
        devices.set = [](Role role, const std::string& device_id) {
            const std::wstring id = Utf8ToWString(device_id);
            return role == Role::Communications
                ? SetDefaultPlaybackDeviceW(id, { eCommunications })
                : SetDefaultPlaybackDeviceW(id, { eConsole, eMultimedia });
        };
        return devices;
    }

    static bool IsVirtualCableDeviceName(const std::string& name) {
        return name.find("VB-Audio Virtual Cable") != std::string::npos ||
               name.find("CABLE Input") != std::string::npos ||
               name.find("CABLE Output") != std::string::npos;
    }
#elif defined(__APPLE__)
    // Empty if there is no such process. A crashed owner's pid may belong to another program now.
    static std::string ProcessNameForPid(uint32_t pid) {
        char name[256] = {};
        return proc_name(static_cast<int>(pid), name, sizeof(name)) > 0 ? name : "";
    }

    static bool IsVirtualCableDeviceName(const std::string& name) {
        return name.find("BlackHole") != std::string::npos;
    }
#elif defined(__linux__)
    // Empty if there is no such process. A crashed owner's pid may belong to another program now.
    static std::string ProcessNameForPid(uint32_t pid) {
        std::string name;
        std::ifstream comm("/proc/" + std::to_string(pid) + "/comm");
        std::getline(comm, name);
        return name;
    }

    static bool IsValidPulseSinkName(const std::string& s) {
        if (s.empty() || s.size() > 256) return false;
        for (unsigned char c : s) {
            if (c <= 0x20 || c >= 0x7F) return false;
        }
        return true;
    }

    static int RunPactl(const std::vector<const char*>& args, std::string* stdout_out = nullptr) {
        int pipefd[2] = { -1, -1 };
        if (stdout_out && pipe2(pipefd, O_CLOEXEC) != 0) return -1;

        std::vector<char*> argv;
        argv.reserve(args.size() + 1);
        for (const char* a : args) argv.push_back(const_cast<char*>(a));
        argv.push_back(nullptr);

        // Not fork: other threads may hold locks, such as the allocator's, that the child would wait for.
        posix_spawn_file_actions_t actions;
        int err = posix_spawn_file_actions_init(&actions);
        pid_t pid = -1;
        if (err == 0) {
            if (stdout_out) err = posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDOUT_FILENO);
            if (err == 0) err = posix_spawnp(&pid, "pactl", &actions, nullptr, argv.data(), environ);
            posix_spawn_file_actions_destroy(&actions);
        }
        if (err != 0) {
            if (stdout_out) { close(pipefd[0]); close(pipefd[1]); }
            return -1;
        }

        if (stdout_out) {
            close(pipefd[1]);
            stdout_out->clear();
            char buf[256];
            ssize_t n = 0;
            while ((n = read(pipefd[0], buf, sizeof(buf))) > 0 || (n < 0 && errno == EINTR)) {
                if (n > 0) stdout_out->append(buf, (size_t)n);
            }
            close(pipefd[0]);
            while (!stdout_out->empty() &&
                   (stdout_out->back() == '\n' || stdout_out->back() == '\r')) {
                stdout_out->pop_back();
            }
        }

        int status = 0;
        while (waitpid(pid, &status, 0) < 0) {
            if (errno != EINTR) return -1;
        }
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

    bool AudioEngine::IsVirtualCableDevice(const std::string& name) {
#if defined(_WIN32) || defined(__APPLE__)
        return IsVirtualCableDeviceName(name);
#else
        (void)name;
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

        if (!WindowsDefaultDevices().SwitchTo(WStringToUtf8(found->id.wasapi), *router_journal_)) {
            return false;
        }
        virtual_cable_active_ = true;
        return true;
    }
#elif defined(__APPLE__)
    // Devices are identified by UID: an AudioObjectID changes when coreaudiod restarts.
    static DefaultDevices MacDefaultDevices() {
        static constexpr AudioObjectPropertyAddress kDefaultOutput{ kAudioHardwarePropertyDefaultOutputDevice,
            kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
        DefaultDevices devices;
        devices.get = [](DefaultDevices::Role role) -> std::string {
            if (role == DefaultDevices::Role::Communications) return {}; // macOS has one default
            AudioObjectID id = kAudioObjectUnknown;
            UInt32 size = sizeof(id);
            if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &kDefaultOutput, 0, nullptr,
                    &size, &id) != noErr || id == kAudioObjectUnknown) {
                return {};
            }
            AudioObjectPropertyAddress uid_addr{ kAudioDevicePropertyDeviceUID,
                kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
            CFStringRef uid = nullptr;
            size = sizeof(uid);
            if (AudioObjectGetPropertyData(id, &uid_addr, 0, nullptr, &size, &uid) != noErr || !uid) {
                return {};
            }
            char buf[256] = {};
            const bool ok = CFStringGetCString(uid, buf, sizeof(buf), kCFStringEncodingUTF8);
            CFRelease(uid);
            return ok ? buf : "";
        };
        devices.set = [](DefaultDevices::Role role, const std::string& device_uid) {
            if (role == DefaultDevices::Role::Communications) return true;
            CFStringRef uid = CFStringCreateWithCString(nullptr, device_uid.c_str(), kCFStringEncodingUTF8);
            if (!uid) return false;
            AudioObjectPropertyAddress translate_addr{ kAudioHardwarePropertyTranslateUIDToDevice,
                kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
            AudioObjectID id = kAudioObjectUnknown;
            UInt32 size = sizeof(id);
            const OSStatus found = AudioObjectGetPropertyData(kAudioObjectSystemObject, &translate_addr,
                sizeof(uid), &uid, &size, &id);
            CFRelease(uid);
            // An unplugged device gives kAudioObjectUnknown rather than an error.
            if (found != noErr || id == kAudioObjectUnknown) return false;
            return AudioObjectSetPropertyData(kAudioObjectSystemObject, &kDefaultOutput, 0, nullptr,
                sizeof(id), &id) == noErr;
        };
        return devices;
    }

    bool AudioEngine::EnableVirtualCableMac() {
        const auto devices = EnumeratePlaybackDevices();
        const auto cable = std::find_if(devices.begin(), devices.end(),
            [](const DeviceInfo& d) { return IsVirtualCableDeviceName(d.name); });
        if (cable == devices.end()) {
            std::cerr << "[audio] EnableVirtualCable: no BlackHole device found\n";
            return false;
        }
        if (!MacDefaultDevices().SwitchTo(cable->id.coreaudio, *router_journal_)) return false;
        virtual_cable_active_ = true;
        return true;
    }
#elif defined(__linux__)
    static constexpr const char* kLinuxCableSink = "audiorouter_cable";

    static DefaultDevices LinuxDefaultDevices() {
        return {
            [](DefaultDevices::Role role) -> std::string {
                if (role == DefaultDevices::Role::Communications) return {}; // there is one default
                std::string sink;
                RunPactl({ "pactl", "get-default-sink" }, &sink);
                return IsValidPulseSinkName(sink) ? sink : std::string{};
            },
            [](DefaultDevices::Role role, const std::string& device_id) -> bool {
                if (role == DefaultDevices::Role::Communications) return true;
                if (!IsValidPulseSinkName(device_id)) return false;
                return RunPactl({ "pactl", "set-default-sink", device_id.c_str() }) == 0;
            }
        };
    }

    // A crash leaves the null sink loaded, and its module index is lost.
    static void UnloadLeftoverCableModules() {
        std::string modules;
        if (RunPactl({ "pactl", "list", "short", "modules" }, &modules) != 0) return;
        for (const std::string& index : CableModuleIndexes(modules, kLinuxCableSink)) {
            RunPactl({ "pactl", "unload-module", index.c_str() });
        }
    }

    bool AudioEngine::EnableVirtualCableLinux() {
        if (router_journal_->ReadOnly()) return false;
        // Read before the sink is added, because the sound server may switch to a new sink by itself.
        DefaultDevices devices = LinuxDefaultDevices();
        devices.get = [before = devices.get(DefaultDevices::Role::Main)](DefaultDevices::Role role) {
            return role == DefaultDevices::Role::Main ? before : std::string{};
        };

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

        if (!devices.SwitchTo(kLinuxCableSink, *router_journal_)) {
            std::cerr << "[audio] EnableVirtualCable: could not switch the default sink\n";
            std::string mod_str = std::to_string(module_index);
            RunPactl({ "pactl", "unload-module", mod_str.c_str() });
            return false;
        }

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
        WindowsDefaultDevices().Restore(*router_journal_);
#elif defined(__APPLE__)
        MacDefaultDevices().Restore(*router_journal_);
#elif defined(__linux__)
        LinuxDefaultDevices().Restore(*router_journal_);
        if (virtual_cable_module_index_ >= 0) {
            std::string mod_str = std::to_string(virtual_cable_module_index_);
            RunPactl({ "pactl", "unload-module", mod_str.c_str() });
            virtual_cable_module_index_ = -1;
        }
#endif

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

    // -------------------------------------------------------------------------
    // Router-Only Mode: Windows WASAPI Session Blocker
    // -------------------------------------------------------------------------

#ifdef _WIN32
    namespace {
        constexpr PROPERTYKEY kPkeyDeviceFriendlyName = {
            { 0xa45c254e, 0xdf1c, 0x4efd, { 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0 } },
            14
        };
        constexpr GUID kBlockEventContext = {
            0x7c4b3a91, 0x5d2e, 0x4f18, { 0x9a, 0x3b, 0x1c, 0x6e, 0x8f, 0x2a, 0x4d, 0x01 }
        };

        std::string GetDeviceFriendlyName(IMMDevice* device) {
            if (!device) return {};
            ComPtr<IPropertyStore> store;
            if (FAILED(device->OpenPropertyStore(STGM_READ, store.GetAddressOf()))) {
                return {};
            }
            PROPVARIANT pv;
            PropVariantInit(&pv);
            std::string name;
            if (SUCCEEDED(store->GetValue(kPkeyDeviceFriendlyName, &pv))) {
                if (pv.vt == VT_LPWSTR && pv.pwszVal) {
                    name = WStringToUtf8(pv.pwszVal);
                }
                PropVariantClear(&pv);
            }
            return name;
        }

        bool DescribeSession(IAudioSessionControl* ctrl, const std::string& endpoint,
            config::MutedSession* out) {
            ComPtr<IAudioSessionControl2> ctrl2;
            AudioSessionState state;
            DWORD pid = 0;
            if (FAILED(ctrl->QueryInterface(IID_PPV_ARGS(ctrl2.GetAddressOf()))) ||
                FAILED(ctrl2->GetState(&state)) || state == AudioSessionStateExpired ||
                FAILED(ctrl2->GetProcessId(&pid))) return false;

            auto take = [](LPWSTR s) {
                std::string str = s ? WStringToUtf8(s) : std::string();
                CoTaskMemFree(s);
                return str;
            };
            LPWSTR id = nullptr;
            out->endpoint = endpoint;
            out->instance = SUCCEEDED(ctrl2->GetSessionInstanceIdentifier(&id)) ? take(id) : "";
            if (out->instance.empty()) out->instance = "pid:" + std::to_string(pid);
            id = nullptr;
            out->session = SUCCEEDED(ctrl2->GetSessionIdentifier(&id)) ? take(id) : "";
            return true;
        }

        class SessionNotificationClient : public IAudioSessionNotification {
        public:
            SessionNotificationClient(std::atomic<bool>* dirty_flag, std::mutex* cv_mutex,
                std::condition_variable* cv)
                : dirty_flag_(dirty_flag), cv_mutex_(cv_mutex), cv_(cv) {}

            STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
                if (!ppv) return E_POINTER;
                if (riid == __uuidof(IUnknown) || riid == __uuidof(IAudioSessionNotification)) {
                    *ppv = static_cast<IAudioSessionNotification*>(this);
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

            STDMETHODIMP OnSessionCreated(IAudioSessionControl*) override {
                if (dirty_flag_) {
                    dirty_flag_->store(true, std::memory_order_release);
                }
                if (cv_mutex_ && cv_) {
                    std::lock_guard<std::mutex> lock(*cv_mutex_);
                    cv_->notify_one();
                }
                return S_OK;
            }

        private:
            volatile LONG ref_ = 1;
            std::atomic<bool>* dirty_flag_;
            std::mutex* cv_mutex_;
            std::condition_variable* cv_;
        };

        // Calls fn for every audio session of every active playback device.
        void ForEachPlaybackSession(
            const std::function<void(const config::MutedSession&, IAudioSessionControl*)>& fn) {
            ComPtr<IMMDeviceEnumerator> enumerator;
            if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                __uuidof(IMMDeviceEnumerator), (void**)enumerator.GetAddressOf()))) return;
            ComPtr<IMMDeviceCollection> collection;
            if (FAILED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE,
                collection.GetAddressOf()))) return;

            UINT dev_count = 0;
            collection->GetCount(&dev_count);
            for (UINT d = 0; d < dev_count; ++d) {
                ComPtr<IMMDevice> device;
                if (FAILED(collection->Item(d, device.GetAddressOf()))) continue;
                LPWSTR ep_id = nullptr;
                if (FAILED(device->GetId(&ep_id)) || !ep_id) continue;
                const std::string endpoint = WStringToUtf8(ep_id);
                CoTaskMemFree(ep_id);

                ComPtr<IAudioSessionManager2> mgr;
                if (FAILED(device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL,
                    nullptr, (void**)mgr.GetAddressOf()))) continue;
                ComPtr<IAudioSessionEnumerator> session_enum;
                if (FAILED(mgr->GetSessionEnumerator(session_enum.GetAddressOf()))) continue;

                int count = 0;
                session_enum->GetCount(&count);
                for (int i = 0; i < count; ++i) {
                    ComPtr<IAudioSessionControl> ctrl;
                    if (FAILED(session_enum->GetSession(i, ctrl.GetAddressOf()))) continue;
                    config::MutedSession session;
                    if (!DescribeSession(ctrl.Get(), endpoint, &session)) continue;
                    fn(session, ctrl.Get());
                }
            }
        }

        // Unmutes the sessions listed in the journal. Those whose app is not running stay listed.
        // Returns the number unmuted.
        size_t UnmuteJournaledSessions(config::RouterStateJournal& journal) {
            auto saved = journal.Get().muted_sessions;
            if (saved.empty()) return 0;

            std::vector<config::MutedSession> live;
            std::vector<ComPtr<IAudioSessionControl>> controls;
            ForEachPlaybackSession([&](const config::MutedSession& session, IAudioSessionControl* ctrl) {
                live.push_back(session);
                controls.emplace_back(ctrl);
            });

            const size_t before = saved.size();
            size_t unmuted = 0;
            for (size_t i : config::TakeSessionsToUnmute(saved, live)) {
                ComPtr<ISimpleAudioVolume> vol;
                if (SUCCEEDED(controls[i].As(&vol)) && SUCCEEDED(vol->SetMute(FALSE, &kBlockEventContext))) {
                    ++unmuted;
                } else {
                    saved.push_back(live[i]);
                }
            }
            if (unmuted > 0 || saved.size() != before) {
                journal.Update([&](config::RouterState& st) { st.muted_sessions = saved; });
            }
            return unmuted;
        }
    }

    struct AudioEngine::SessionBlockerImpl {
        std::atomic<bool> running{ false };
        std::atomic<bool> stop_requested{ false };
        std::atomic<bool> resweep_sessions{ false };
        std::atomic<bool> rebind_endpoints{ true };
        std::atomic<uint32_t> blocked_count{ 0 };
        std::mutex cv_mutex;
        std::condition_variable cv;
        std::thread worker_thread;
        std::shared_ptr<config::RouterStateJournal> journal;
    };

    namespace {
        void SessionBlockerThreadMain(AudioEngine::SessionBlockerImpl* impl) {
            HRESULT hr_co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            bool co_inited = SUCCEEDED(hr_co);

            std::vector<std::pair<ComPtr<IAudioSessionManager2>, ComPtr<SessionNotificationClient>>> registered_managers;
            const DWORD self_pid = GetCurrentProcessId();

            auto unregister_all = [&]() {
                for (auto& [mgr, client] : registered_managers) {
                    if (mgr && client) {
                        mgr->UnregisterSessionNotification(client.Get());
                    }
                }
                registered_managers.clear();
            };

            auto sweep_and_block = [&](bool reregister_notifications) {
                if (reregister_notifications) {
                    unregister_all();
                }

                ComPtr<IMMDeviceEnumerator> enumerator;
                if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                    __uuidof(IMMDeviceEnumerator), (void**)enumerator.GetAddressOf()))) {
                    return;
                }

                ComPtr<IMMDeviceCollection> collection;
                if (FAILED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE,
                    collection.GetAddressOf()))) {
                    return;
                }

                UINT dev_count = 0;
                if (FAILED(collection->GetCount(&dev_count))) {
                    return;
                }

                auto muted_sessions = impl->journal->Get().muted_sessions;
                uint32_t current_blocked = 0;
                for (UINT d = 0; d < dev_count; ++d) {
                    ComPtr<IMMDevice> device;
                    if (FAILED(collection->Item(d, device.GetAddressOf()))) continue;

                    std::string friendly = GetDeviceFriendlyName(device.Get());
                    if (IsVirtualCableDeviceName(friendly)) continue;

                    LPWSTR ep_id = nullptr;
                    if (FAILED(device->GetId(&ep_id)) || !ep_id) continue;
                    const std::string endpoint = WStringToUtf8(ep_id);
                    CoTaskMemFree(ep_id);

                    ComPtr<IAudioSessionManager2> mgr;
                    if (FAILED(device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL,
                        nullptr, (void**)mgr.GetAddressOf()))) continue;

                    if (reregister_notifications) {
                        ComPtr<SessionNotificationClient> client;
                        client.Attach(new SessionNotificationClient(
                            &impl->resweep_sessions, &impl->cv_mutex, &impl->cv));
                        if (SUCCEEDED(mgr->RegisterSessionNotification(client.Get()))) {
                            registered_managers.emplace_back(mgr, client);
                        }
                    }

                    ComPtr<IAudioSessionEnumerator> session_enum;
                    if (FAILED(mgr->GetSessionEnumerator(session_enum.GetAddressOf()))) continue;

                    int count = 0;
                    session_enum->GetCount(&count);
                    for (int i = 0; i < count; ++i) {
                        ComPtr<IAudioSessionControl> ctrl;
                        if (FAILED(session_enum->GetSession(i, ctrl.GetAddressOf()))) continue;

                        ComPtr<IAudioSessionControl2> ctrl2;
                        if (FAILED(ctrl.As(&ctrl2))) continue;

                        AudioSessionState state;
                        if (FAILED(ctrl2->GetState(&state)) || state == AudioSessionStateExpired) continue;

                        DWORD pid = 0;
                        if (FAILED(ctrl2->GetProcessId(&pid))) continue;
                        if (pid == self_pid) continue;

                        config::MutedSession session;
                        if (!DescribeSession(ctrl.Get(), endpoint, &session)) continue;

                        ComPtr<ISimpleAudioVolume> vol;
                        if (FAILED(ctrl.As(&vol))) continue;

                        BOOL is_muted = FALSE;
                        if (FAILED(vol->GetMute(&is_muted))) continue;

                        auto same_instance = [&](const config::MutedSession& m) {
                            return m.endpoint == session.endpoint && m.instance == session.instance;
                        };
                        // An app that restarts comes back muted, because Windows remembers it.
                        auto ours = [&](const config::MutedSession& m) {
                            return same_instance(m) || (m.endpoint == session.endpoint &&
                                !m.session.empty() && m.session == session.session);
                        };
                        if (!is_muted) {
                            // Record the session first, so a crash can never leave it muted for good.
                            if (std::none_of(muted_sessions.begin(), muted_sessions.end(), same_instance)) {
                                if (!impl->journal->Update([&](config::RouterState& st) {
                                        st.muted_sessions.push_back(session);
                                    })) {
                                    std::cerr << "[audio] session not muted: could not save router state\n";
                                    continue;
                                }
                                muted_sessions.push_back(session);
                            }
                            if (SUCCEEDED(vol->SetMute(TRUE, &kBlockEventContext))) ++current_blocked;
                        } else if (std::any_of(muted_sessions.begin(), muted_sessions.end(), ours)) {
                            ++current_blocked;
                        }
                    }
                }

                impl->blocked_count.store(current_blocked, std::memory_order_relaxed);
            };

            while (!impl->stop_requested.load(std::memory_order_acquire)) {
                bool rebind = impl->rebind_endpoints.exchange(false, std::memory_order_acq_rel);
                impl->resweep_sessions.store(false, std::memory_order_release);
                sweep_and_block(rebind);

                std::unique_lock<std::mutex> lock(impl->cv_mutex);
                impl->cv.wait_for(lock, std::chrono::milliseconds(1000), [&] {
                    return impl->stop_requested.load(std::memory_order_acquire) ||
                           impl->resweep_sessions.load(std::memory_order_acquire) ||
                           impl->rebind_endpoints.load(std::memory_order_acquire);
                });
            }

            unregister_all();

            UnmuteJournaledSessions(*impl->journal);

            impl->blocked_count.store(0, std::memory_order_relaxed);
            if (co_inited) {
                CoUninitialize();
            }
        }
    }
#else
    struct AudioEngine::SessionBlockerImpl {
        std::atomic<bool> running{ false };
        std::atomic<uint32_t> blocked_count{ 0 };
    };
#endif

    void NotifySessionBlockerEndpointsChanged(const std::shared_ptr<AudioEngine::SessionBlockerImpl>& blocker) {
#ifdef _WIN32
        if (!blocker || !blocker->running.load(std::memory_order_acquire)) return;
        blocker->rebind_endpoints.store(true, std::memory_order_release);
        std::lock_guard<std::mutex> lock(blocker->cv_mutex);
        blocker->cv.notify_one();
#else
        (void)blocker;
#endif
    }

    bool AudioEngine::SetBlockDirectAudio(bool enable) {
#ifdef _WIN32
        if (enable) {
            if (session_blocker_ && session_blocker_->running.load(std::memory_order_acquire)) {
                return true;
            }
            if (router_journal_->ReadOnly()) return false;
            if (VirtualCableInstalled() && !VirtualCableActive()) {
                if (EnableVirtualCable()) {
                    vcable_auto_enabled_ = true;
                }
            }
            auto blocker = std::make_shared<SessionBlockerImpl>();
            blocker->journal = router_journal_;
            blocker->running.store(true, std::memory_order_release);
            SessionBlockerImpl* raw = blocker.get();
            blocker->worker_thread = std::thread([raw]() { SessionBlockerThreadMain(raw); });
            session_blocker_ = std::move(blocker);
            return true;
        } else {
            if (session_blocker_) {
                {
                    std::lock_guard<std::mutex> lock(session_blocker_->cv_mutex);
                    session_blocker_->stop_requested.store(true, std::memory_order_release);
                    session_blocker_->running.store(false, std::memory_order_release);
                }
                session_blocker_->cv.notify_all();
                if (session_blocker_->worker_thread.joinable()) {
                    session_blocker_->worker_thread.join();
                }
                session_blocker_.reset();
            }
            if (vcable_auto_enabled_) {
                vcable_auto_enabled_ = false;
                DisableVirtualCable();
            }
            return true;
        }
#else
        return !enable;
#endif
    }

    bool AudioEngine::RecoverRouterState(const std::string& path) {
#ifdef _WIN32
        router_journal_->SetOwnerPid(GetCurrentProcessId());
        router_journal_->Open(path);
        const config::RouterState left = router_journal_->Get();
        if (left.Empty()) return false;
        if (left.owner_pid != GetCurrentProcessId() && IsProcessAlive(left.owner_pid) &&
            ProcessNameForPid(left.owner_pid) == ProcessNameForPid(GetCurrentProcessId())) {
            // Not a crash: another window is using Router-Only Mode right now.
            router_journal_->SetReadOnly();
            return false;
        }

        const auto playback_devices = EnumeratePlaybackDevices();
        const bool restored = WindowsDefaultDevices().Restore(*router_journal_, [&](const std::string& id) {
            return std::any_of(playback_devices.begin(), playback_devices.end(), [&](const DeviceInfo& d) {
                return IsVirtualCableDeviceName(d.name) && id == WStringToUtf8(d.id.wasapi);
            });
        });
        return UnmuteJournaledSessions(*router_journal_) > 0 || restored;
#elif defined(__APPLE__) || defined(__linux__)
        const uint32_t self_pid = static_cast<uint32_t>(getpid());
        router_journal_->SetOwnerPid(self_pid);
        router_journal_->Open(path);
        const config::RouterState left = router_journal_->Get();
        if (left.Empty()) return false;
        const std::string owner = ProcessNameForPid(left.owner_pid);
        if (left.owner_pid != self_pid && !owner.empty() && owner == ProcessNameForPid(self_pid)) {
            // Not a crash: another AudioRouter is using Router-Only Mode right now.
            router_journal_->SetReadOnly();
            return false;
        }
#ifdef __APPLE__
        const auto playback_devices = EnumeratePlaybackDevices();
        return MacDefaultDevices().Restore(*router_journal_, [&](const std::string& uid) {
            return std::any_of(playback_devices.begin(), playback_devices.end(), [&](const DeviceInfo& d) {
                return IsVirtualCableDeviceName(d.name) && uid == d.id.coreaudio;
            });
        });
#else
        const bool restored = LinuxDefaultDevices().Restore(*router_journal_,
            [](const std::string& sink) { return sink == kLinuxCableSink; });
        UnloadLeftoverCableModules();
        return restored;
#endif
#else
        (void)path;
        return false;
#endif
    }

    bool AudioEngine::RouterStateLocked() const { return router_journal_->ReadOnly(); }

#ifdef _WIN32
    void AudioEngine::RetryPendingUnmutes() {
        if (BlockDirectAudio() || router_journal_->ReadOnly()) return;
        const auto now = std::chrono::steady_clock::now();
        if (now < next_unmute_retry_) return;
        next_unmute_retry_ = now + std::chrono::seconds(5);
        UnmuteJournaledSessions(*router_journal_);
    }
#endif

    bool AudioEngine::BlockDirectAudio() const {
        return session_blocker_ && session_blocker_->running.load(std::memory_order_acquire);
    }

    uint32_t AudioEngine::BlockedSessionCount() const {
        return session_blocker_ ? session_blocker_->blocked_count.load(std::memory_order_relaxed) : 0;
    }

}
