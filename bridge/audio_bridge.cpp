#include "bridge/audio_bridge.h"
#include "audio-router/src/ffi.rs.h"
#include "config_store.h"
#include "net_sockets.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <iostream>
#include <optional>
#include <thread>
#include <unordered_set>

namespace bridge {

namespace {

std::string ToStdString(rust::Str s) {
    return std::string(s.data(), s.size());
}

const char* DeviceTypeTag(audio::ChannelType t) {
    switch (t) {
    case audio::ChannelType::BuiltinSpeaker: return "speaker";
    case audio::ChannelType::Wired: return "wired";
    case audio::ChannelType::Bluetooth: return "bluetooth";
    default: return "unknown";
    }
}

const char* InputKindTag(audio::InputKind k) {
    switch (k) {
    case audio::InputKind::Application: return "app";
    case audio::InputKind::Network: return "network";
    default: return "physical";
    }
}

const char* DisplayKindTag(audio::InputKind k, const std::string& name) {
    if (k == audio::InputKind::Physical && audio::AudioEngine::IsVirtualCableDevice(name)) {
        return "system";
    }
    return InputKindTag(k);
}

const char* KindToConfigString(audio::InputKind k) {
    switch (k) {
    case audio::InputKind::Application: return "app";
    case audio::InputKind::Network: return "network";
    default: return "physical";
    }
}

static_assert(audio::kMaxGain == config::kMaxVolume);

uint32_t ClampPercent(float v) {
    if (!std::isfinite(v)) return 0;
    return static_cast<uint32_t>(std::clamp(v, 0.0f, audio::kMaxGain) * 100.0f + 0.5f);
}

} // namespace

AudioBackend::AudioBackend() = default;

AudioBackend::~AudioBackend() {
    shutdown();
}

std::unique_ptr<AudioBackend> create_backend() {
    return std::make_unique<AudioBackend>();
}

bool acquire_instance_lock() {
    static config::InstanceLock lock;
    // The lock of a copy that is just closing, or has just crashed, can take a moment to go.
    for (int attempt = 0; attempt < 20; ++attempt) {
        // Without a lock file AudioRouter still starts: refusing would be worse.
        if (lock.Acquire(config::DefaultInstanceLockPath()) != config::InstanceLock::Result::HeldByOther) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return false;
}

void show_already_running() {
#ifdef _WIN32
    MessageBoxW(nullptr, L"AudioRouter is already running. Use the window that is already open.",
        L"AudioRouter", MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
#else
    std::cerr << "AudioRouter is already running.\n";
#endif
}

// The socket only says that audio is being sent. Whether a receiver is there is known from its
// announcements.
const char* AudioBackend::send_state(const ChannelSend& send) {
    switch (send.sender->GetStatus().state) {
    case net::NetworkSender::State::Searching: return "connecting";
    case net::NetworkSender::State::Error: return "error";
    case net::NetworkSender::State::Streaming: break;
    default: return "idle";
    }
    switch (send.presence.Current()) {
    case net::ReceiverPresence::State::Online: return "streaming";
    case net::ReceiverPresence::State::Offline: return "offline";
    default: return "unconfirmed";
    }
}

void AudioBackend::fill_active_receiver(ReceiverItem& item, const ChannelSend& send) const {
    const std::string state = send_state(send);
    item.active = true;
    item.state = rust::String(state);
    if (state == "error") {
        item.detail = rust::String::lossy(send.sender->GetStatus().message);
    } else if (state == "offline") {
        item.detail = rust::String::lossy(send.presence.SameNameAt().empty()
            ? "Receiver is off or unreachable"
            : "Receiver not found here. One with the same name is at " + send.presence.SameNameAt());
    } else if (state == "unconfirmed") {
        item.detail = rust::String("Sending, but no receiver has been heard at this address");
    } else if (state == "streaming" && send.presence.NeedsKey() && !packet_key_) {
        item.state = rust::String("error");
        item.detail = rust::String("This receiver needs a LAN key. Enter it under Latency");
    }
}

void AudioBackend::refresh_channel_tap(uint32_t channel_id) {
    auto it = channel_senders_.find(channel_id);
    if (it == channel_senders_.end() || it->second.empty()) {
        engine_.ClearChannelTap(channel_id);
        return;
    }
    std::vector<std::shared_ptr<net::NetworkSender>> senders;
    senders.reserve(it->second.size());
    for (auto& send : it->second) {
        if (send.sender) senders.push_back(send.sender);
    }
    engine_.SetChannelTap(channel_id, [senders](const float* samples, uint32_t frames) {
        for (const auto& s : senders) {
            s->PushSamples(samples, frames);
        }
    });
}

uint32_t AudioBackend::start_capture(const SourceCandidate& cand) {
    switch (cand.kind) {
    case SourceKind::Application: return engine_.AddAppInput(cand.app);
    case SourceKind::Network: return engine_.AddNetworkInput(cand.network_device_id);
    default: return engine_.AddInput(cand.device);
    }
}

uint32_t AudioBackend::find_existing_input_id(
    const SourceCandidate& cand,
    const std::vector<audio::AudioEngine::InputSnapshot>& inputs) const {
    audio::InputKind want = audio::InputKind::Physical;
    if (cand.kind == SourceKind::Application) want = audio::InputKind::Application;
    else if (cand.kind == SourceKind::Network) want = audio::InputKind::Network;

    for (const auto& in : inputs) {
        if (in.kind != want) continue;
        // Names are not unique on a LAN, and a sender that comes back with a new id needs a new input.
        bool same = want == audio::InputKind::Network
            ? in.network_device_id == cand.network_device_id
            : in.name == cand.display_name;
        if (same) return in.id;
    }
    return 0;
}

bool AudioBackend::attach_pending_routes(bool scan_devices) {
    if (pending_routes_.Empty()) return false;
    next_attach_ = std::chrono::steady_clock::now() + std::chrono::seconds(3);

    config::PendingRoutes::Host host;
    host.find_output = [this](const std::string& name) -> uint32_t {
        for (const auto& out : engine_.Outputs()) {
            if (out.device_name == name) return out.id;
        }
        return 0;
    };
    host.apply_output = [this](uint32_t id, const config::SavedOutput& so) {
        engine_.SetOutputVolume(id, so.volume);
        engine_.SetOutputMuted(id, so.muted);
    };
    host.connect_output = [this](uint32_t cid, uint32_t oid) { return engine_.AddOutputChannel(oid, cid); };
    const audio::SourceScan scan = source_watcher_.Latest();
    std::optional<std::vector<audio::DeviceInfo>> devices;
    host.find_or_open_input = [&](const std::string& kind, const std::string& name,
        uint32_t network_id) -> uint32_t {
        for (const auto& in : engine_.Inputs()) {
            if (kind != KindToConfigString(in.kind)) continue;
            if (kind == "network" ? in.network_device_id == network_id : in.name == name) return in.id;
        }
        if (kind == "network") {
            for (const auto& s : engine_.EnumerateNetworkSenders()) {
                if (s.persistent_id && s.device_id == network_id) return engine_.AddNetworkInput(network_id);
            }
        } else if (kind == "app") {
            for (const auto& a : scan.apps) {
                if (a.name == name) return engine_.AddAppInput(a);
            }
        } else if (scan_devices) {
            if (!devices) devices = engine_.EnumerateCaptureDevices();
            for (const auto& d : *devices) {
                if (d.name == name) return engine_.AddInput(d);
            }
        }
        return 0;
    };
    host.apply_input = [this](uint32_t id, const config::SavedInput& si) {
        engine_.SetInputVolume(id, si.volume);
        engine_.SetInputMuted(id, si.muted);
    };
    host.connect_input = [this](uint32_t cid, uint32_t iid, const config::SavedChannelInput& ci) {
        if (!engine_.AddInputToChannel(cid, iid)) return false;
        engine_.SetChannelInputVolume(cid, iid, ci.volume);
        engine_.SetChannelInputMuted(cid, iid, ci.muted);
        return true;
    };
    return pending_routes_.Attach(host);
}

uint32_t AudioBackend::sender_id_for_channel(uint32_t channel_id) {
    uint32_t& id = channel_sender_ids_[channel_id];
    if (id == 0) id = net::NetworkSender::NewDeviceId();
    return id;
}

uint32_t AudioBackend::resolve_input_id(int32_t id) {
    if (id > 0) return static_cast<uint32_t>(id);
    auto it = pending_sources_.find(id);
    if (it == pending_sources_.end()) return 0;
    return start_capture(it->second);
}

std::string AudioBackend::next_channel_name() {
    static const std::string kPrefix = "Channel ";
    std::unordered_set<int> taken;
    for (const auto& ch : engine_.Channels()) {
        if (ch.name.rfind(kPrefix, 0) != 0) continue;
        const std::string suffix = ch.name.substr(kPrefix.size());
        if (suffix.empty()) continue;
        int val = 0;
        const char* begin = suffix.data();
        const char* end = begin + suffix.size();
        auto [ptr, ec] = std::from_chars(begin, end, val);
        if (ec == std::errc{} && ptr == end && val > 0) {
            taken.insert(val);
        }
    }
    int n = 1;
    while (taken.count(n)) ++n;
    return kPrefix + std::to_string(n);
}

void AudioBackend::cleanup_unused_input(uint32_t input_id) {
    if (input_id == 0) return;
    for (const auto& ch : engine_.Channels()) {
        if (std::find(ch.input_ids.begin(), ch.input_ids.end(), input_id) != ch.input_ids.end()) {
            return;
        }
    }
    engine_.RemoveInput(input_id);
}

bool AudioBackend::channel_has_vcable_and_app_overlap(uint32_t channel_id) {
    std::vector<uint32_t> iids;
    for (const auto& ch : engine_.Channels()) {
        if (ch.id == channel_id) {
            iids = ch.input_ids;
            break;
        }
    }
    if (iids.size() < 2) return false;
    bool has_vcable = false;
    bool has_app = false;
    for (const auto& in : engine_.Inputs()) {
        if (std::find(iids.begin(), iids.end(), in.id) == iids.end()) continue;
        if (in.kind == audio::InputKind::Physical && audio::AudioEngine::IsVirtualCableDevice(in.name)) {
            has_vcable = true;
        } else if (in.kind == audio::InputKind::Application) {
            has_app = true;
        }
    }
    return has_vcable && has_app;
}

audio::SourceScan AudioBackend::scan_sources() {
    audio::SourceScan scan{ engine_.EnumerateCaptureDevices(), engine_.EnumerateRunningApps(),
        engine_.VirtualCableInstalled() };
#ifndef _WIN32
    // Windows reports changes by itself
    engine_.CompareDevices(engine_.EnumeratePlaybackDevices(), scan.capture_devices);
#endif
    return scan;
}

void AudioBackend::refresh_sources_cache() {
    shown_scan_ = source_watcher_.Latest();
    shown_senders_ = engine_.EnumerateNetworkSenders();

    all_sources_.clear();
    for (const auto& dev : shown_scan_.capture_devices) {
        const std::string device_id(reinterpret_cast<const char*>(&dev.id), sizeof(dev.id));
        all_sources_.push_back({ SourceKind::Physical, dev, {}, 0, dev.name, ids_.For("device:" + device_id) });
    }
    for (const auto& app : shown_scan_.apps) {
        all_sources_.push_back({ SourceKind::Application, {}, app, 0, app.name,
            ids_.For("app:" + std::to_string(app.pid) + ":" + app.name) });
    }
    for (const auto& sender : shown_senders_) {
        all_sources_.push_back({ SourceKind::Network, {}, {}, sender.device_id, sender.name,
            ids_.For("network:" + std::to_string(sender.device_id)) });
    }
}

uint32_t AudioBackend::absent_input_id(const config::SavedChannelInput& input) {
    return ids_.For("absent:" + input.kind + ":" +
        (input.kind == "network" ? std::to_string(input.network_id) : input.name));
}

uint32_t AudioBackend::absent_output_id(const std::string& device_name) {
    return ids_.For("absent-output:" + device_name);
}

void AudioBackend::compute_channel_send_aggregate(
    uint32_t channel_id, std::string& state_out, uint32_t& count_out, uint32_t& live_out) {
    state_out = "idle";
    count_out = 0;
    live_out = 0;
    auto it = channel_senders_.find(channel_id);
    if (it == channel_senders_.end()) return;
    count_out = static_cast<uint32_t>(it->second.size());

    std::unordered_set<std::string> states;
    for (const auto& s : it->second) {
        const std::string state = send_state(s);
        if (state == "streaming") ++live_out;
        states.insert(state);
    }
    for (const char* state : { "streaming", "connecting", "unconfirmed", "offline", "error" }) {
        if (states.count(state)) {
            state_out = state;
            return;
        }
    }
}

rust::Vec<ReceiverItem> AudioBackend::make_receiver_items(uint32_t channel_id) {
    rust::Vec<ReceiverItem> options;
    auto sends_it = channel_senders_.find(channel_id);
    std::unordered_set<std::string> seen;

    for (const auto& r : known_receivers_) {
        ReceiverItem item{};
        item.label = rust::String::lossy(r.name);
        item.ip = rust::String::lossy(r.ip);
        item.port = r.port;
        item.active = false;
        item.state = rust::String("idle");

        if (sends_it != channel_senders_.end()) {
            for (const auto& s : sends_it->second) {
                if (s.ip == r.ip && s.port == r.port) {
                    fill_active_receiver(item, s);
                    break;
                }
            }
        }
        options.push_back(std::move(item));
        seen.insert(r.ip + ":" + std::to_string(r.port));
    }

    if (sends_it != channel_senders_.end()) {
        for (const auto& s : sends_it->second) {
            std::string key = s.ip + ":" + std::to_string(s.port);
            if (seen.count(key)) continue;
            ReceiverItem item{};
            item.label = rust::String::lossy(s.target_name);
            item.ip = rust::String::lossy(s.ip);
            item.port = s.port;
            fill_active_receiver(item, s);
            options.push_back(std::move(item));
        }
    }

    return options;
}

InitResult AudioBackend::init() {
    InitResult res{};
    if (!engine_.Init()) {
        res.ok = false;
        res.status_text = rust::String("Failed to initialize audio engine.");
        res.view_mode = rust::String("cards");
        res.network_latency_ms = 30;
        return res;
    }
    initialized_ = true;
    shut_down_ = false;
    bool router_state_restored = engine_.RecoverRouterState(config::DefaultRouterStatePath());

    if (engine_.Outputs().empty()) {
        for (const auto& dev : engine_.EnumeratePlaybackDevices()) {
            if (audio::AudioEngine::IsVirtualCableDevice(dev.name)) continue;
            engine_.CreateOutput(dev, 0);
        }
    }

    std::string network_name = audio::AudioEngine::DefaultNetworkDeviceName();
    bool network_started = engine_.StartNetworkServer(network_name);
    receiver_scanner_.Start(engine_.NetworkServerInstanceId());
    known_receivers_ = receiver_scanner_.Receivers();

    source_watcher_.Refresh();
    std::string restored_view_mode = "cards";
    config::AppConfig cfg;
    const config::LoadResult load = config::LoadConfigWithBackup(config::DefaultConfigPath(), &cfg);
    config_save_safe_ = load.safe_to_save;
    if (load.status == config::LoadStatus::Loaded || load.status == config::LoadStatus::NewerVersion) {
        engine_.SetNetworkLatencyMs(cfg.network_latency_ms);
        use_lan_key(cfg.lan_key);
        if (cfg.view_mode == "graph" || cfg.view_mode == "cards") {
            restored_view_mode = cfg.view_mode;
        }
        pending_routes_.outputs = cfg.outputs;
        pending_routes_.inputs = cfg.inputs;

        std::vector<uint32_t> channel_ids; // by position in cfg.channels, 0 if it could not be created
        bool new_sender_ids = false;
        for (auto& sc : cfg.channels) {
            uint32_t cid = engine_.CreateChannel(sc.name);
            channel_ids.push_back(cid);
            if (cid == 0) continue;
            engine_.SetChannelVolume(cid, sc.volume);
            engine_.SetChannelMuted(cid, sc.muted);

            pending_routes_.channels[cid] = { sc.inputs, sc.outputs };

            if (sc.sender_id != 0) {
                channel_sender_ids_[cid] = sc.sender_id;
                net::NetworkSender::RestoreLastSignedUs(sc.sender_id, sc.last_signed_us);
            }
            if (sc.sender_id == 0 && !sc.streams.empty()) {
                sc.sender_id = sender_id_for_channel(cid);
                new_sender_ids = true;
            }
            for (const auto& st : sc.streams) {
                std::string net_name = audio::AudioEngine::DefaultNetworkDeviceName();
                auto sender = std::make_shared<net::NetworkSender>();
                sender->SetKey(packet_key_);
                std::string receiver_override = st.ip + ":" + std::to_string(st.port);
                if (sender->StartExternal(net_name + " (" + sc.name + ")", receiver_override, sc.sender_id)) {
                    ChannelSend send;
                    send.sender = std::move(sender);
                    send.target_name = st.target_name.empty() ? st.ip : st.target_name;
                    send.ip = st.ip;
                    send.port = st.port;
                    send.presence = net::ReceiverPresence(send.ip, send.port, send.target_name);
                    send.presence.Update(known_receivers_);
                    send.last_reported_state = send_state(send);
                    channel_senders_[cid].push_back(std::move(send));
                }
            }
            refresh_channel_tap(cid);
        }
        for (const auto& [key, pos] : cfg.graph_positions) {
            const std::string current_key = config::PositionKeyFromFile(key, channel_ids);
            if (current_key.empty()) continue;
            GraphPosition gp{};
            gp.key = rust::String::lossy(current_key);
            gp.x = pos.x;
            gp.y = pos.y;
            res.graph_positions.push_back(std::move(gp));
        }
        attach_pending_routes(true);
        // Receivers must see the same ids next time, even if nothing else is changed in this run.
        if (new_sender_ids && config_save_safe_) {
            config::SaveConfigToFile(config::DefaultConfigPath(), cfg);
        }

        const auto channel_sources = config::ResolveChannelSources(cfg.channels);
        for (size_t target = 0; target < channel_sources.size(); ++target) {
            for (size_t source : channel_sources[target]) {
                if (channel_ids[target] != 0 && channel_ids[source] != 0) {
                    engine_.AddChannelToChannel(channel_ids[target], channel_ids[source]);
                }
            }
        }

        if (cfg.block_direct_audio) {
            engine_.SetBlockDirectAudio(true);
        }
    }

    source_watcher_.Start(std::chrono::seconds(2));
    refresh_sources_cache();

    std::string status = "Ready to route your audio.";
    if (network_started) {
        status += " Listening for network audio as \"" + network_name + "\" (UDP "
            + std::to_string(audio::AudioEngine::kDefaultNetworkAudioPort) + ").";
    } else {
        status += " Network audio unavailable (couldn't open UDP port "
            + std::to_string(audio::AudioEngine::kDefaultNetworkAudioPort) + ").";
    }

    if (router_state_restored) {
        status += " Restored the system audio settings that Router-Only Mode had changed before the last run ended.";
    }
    if (load.status == config::LoadStatus::Corrupt) {
        status += load.backup_path.empty()
            ? " Your saved settings are damaged and could not be backed up, so changes will not be saved."
            : " Your saved settings were damaged and could not be loaded. Kept a copy at " + load.backup_path + ".";
    } else if (load.status == config::LoadStatus::NewerVersion) {
        status += load.backup_path.empty()
            ? " Your settings come from a newer AudioRouter and could not be backed up, so changes will not be saved."
            : " Your settings come from a newer AudioRouter. Kept a copy at " + load.backup_path + ".";
    } else if (load.status == config::LoadStatus::Unreadable) {
        status += " Your saved settings could not be read, so changes will not be saved.";
    }

    res.ok = true;
    res.status_text = rust::String::lossy(status);
    res.view_mode = rust::String::lossy(restored_view_mode);
    res.network_latency_ms = engine_.NetworkLatencyMs();
    res.network_running = network_started;
    return res;
}

void AudioBackend::shutdown() {
    if (shut_down_) return;
    shut_down_ = true;

    source_watcher_.Stop();
    receiver_scanner_.Stop();
    for (auto& [cid, sends] : channel_senders_) {
        engine_.ClearChannelTap(cid);
        for (auto& s : sends) {
            if (s.sender) s.sender->Stop();
        }
    }
    channel_senders_.clear();

    if (initialized_) {
        engine_.Shutdown();
        initialized_ = false;
    }
}

VirtualCableInfo AudioBackend::vcable_state() {
    return describe_vcable(engine_.VirtualCableInstalled());
}

VirtualCableInfo AudioBackend::describe_vcable(bool installed) {
    VirtualCableInfo info{};
    const char* driver = audio::AudioEngine::VirtualCableDriverName();
#ifdef _WIN32
    static const std::string kCableCapture = "[APP] or CABLE Output";
#else
    static const std::string kCableCapture = "its input device"; // no per-app capture here
#endif
    bool has_driver_step = driver && *driver;
    bool active = engine_.VirtualCableActive();

    info.installed = installed;
    info.active = active;
    info.title = rust::String("Router-Only Mode");

    if (!installed) {
        std::string desc = "Block direct Windows audio so you never hear doubled sound. "
            "Muting apps directly on speakers also silences Windows per-app capture, so capturing "
            "local apps in Router-Only Mode requires a free, one-time silent virtual sink";
        if (has_driver_step) desc += std::string(" (") + driver + ")";
        desc += ".";
        info.description = rust::String::lossy(desc);
        info.status_label = rust::String("Driver not installed");
        info.primary_text = rust::String::lossy(
            has_driver_step ? std::string("Install ") + driver + " (opens browser)" : "Set up");
        info.show_recheck = has_driver_step;
    } else if (!active) {
        std::string desc = has_driver_step
            ? std::string(driver) + " is installed. Turn on Router-Only Mode to route all system "
              "audio silently into " + driver + " and block direct audio on physical speakers."
            : "Turn on Router-Only Mode to route all system audio through AudioRouter and block "
              "direct audio on physical outputs.";
        info.description = rust::String::lossy(desc);
        info.status_label = rust::String("Ready");
        info.primary_text = rust::String("Turn On Router-Only Mode");
        info.show_recheck = false;
    } else {
        std::string desc = has_driver_step
            ? std::string("All non-routed audio is blocked on physical outputs; local apps render "
              "silently into ") + driver + " for capture via " + kCableCapture + "."
            : "All non-routed audio is blocked on physical outputs; local apps route through AudioRouter.";
        info.description = rust::String::lossy(desc);
        info.status_label = rust::String("Active");
        info.primary_text = rust::String("Turn Off Router-Only Mode");
        info.show_recheck = false;
    }
    return info;
}

VirtualCableInfo AudioBackend::vcable_primary_action() {
    if (!engine_.VirtualCableInstalled()) {
        audio::AudioEngine::OpenVirtualCableDownloadPage();
    } else if (engine_.VirtualCableActive()) {
        engine_.DisableVirtualCable();
    } else {
        engine_.EnableVirtualCable();
    }
    source_watcher_.Refresh();
    refresh_sources_cache();
    return vcable_state();
}

ActionResult AudioBackend::toggle_block_direct_audio() {
    bool want = !engine_.BlockDirectAudio();
    if (want && engine_.RouterStateLocked()) {
        return { false, false, rust::String("Another AudioRouter window is already using Router-Only Mode.") };
    }
    if (!engine_.SetBlockDirectAudio(want)) {
        return { false, false, rust::String("Router-only mode is only supported on Windows.") };
    }
    source_watcher_.Refresh();
    refresh_sources_cache();
    if (want) {
        if (engine_.VirtualCableActive()) {
            return { true, true, rust::String("Router-only mode ON — system audio routed via VB-Cable and direct physical output blocked. Add [APP] sources or CABLE Output to a channel.") };
        }
        return { true, true, rust::String("Router-only mode ON (mics & LAN only) — local Windows apps are muted (install VB-Cable to capture local apps without doubling).") };
    }
    return { true, true, rust::String("Router-only mode OFF — restored direct Windows audio.") };
}

BackendSnapshot AudioBackend::snapshot() {
    BackendSnapshot snap{};
    refresh_sources_cache();

    auto inputs = engine_.Inputs();
    auto channels = engine_.Channels();
    auto outputs = engine_.Outputs();

    std::unordered_map<uint32_t, audio::AudioEngine::InputSnapshot> input_by_id;
    for (const auto& in : inputs) {
        input_by_id[in.id] = in;
        InputItem item{};
        item.id = in.id;
        item.kind = rust::String::lossy(DisplayKindTag(in.kind, in.name));
        item.device_type = rust::String::lossy(DeviceTypeTag(in.device_type));
        item.name = rust::String::lossy(in.name);
        item.volume = ClampPercent(in.volume);
        item.muted = in.muted;
        item.peak_level = in.peak_level;
        snap.inputs.push_back(std::move(item));
    }

    pending_sources_.clear();
    for (const auto& cand : all_sources_) {
        if (find_existing_input_id(cand, inputs) != 0) continue;
        const int32_t pid = -static_cast<int32_t>(cand.id);
        pending_sources_[pid] = cand;
        PendingSourceItem p{};
        p.id = pid;
        p.kind = rust::String::lossy(
            cand.kind == SourceKind::Application ? "app" :
            cand.kind == SourceKind::Network ? "network" :
            audio::AudioEngine::IsVirtualCableDevice(cand.display_name) ? "system" : "physical");
        p.device_type = rust::String::lossy(
            cand.kind == SourceKind::Physical ? DeviceTypeTag(cand.device.type) : "unknown");
        p.name = rust::String::lossy(cand.display_name);
        snap.pending_sources.push_back(std::move(p));
    }

    std::unordered_map<uint32_t, std::string> channel_name_by_id;
    for (const auto& ch : channels) {
        channel_name_by_id[ch.id] = ch.name;
    }

    channel_candidates_.clear();
    for (const auto& ch : channels) {
        ChannelItem item{};
        item.id = ch.id;
        item.name = rust::String::lossy(ch.name);
        item.volume = ClampPercent(ch.volume);
        item.muted = ch.muted;
        item.solo = ch.solo;
        item.peak_level = ch.peak_level;

        std::string state;
        uint32_t count = 0;
        uint32_t live = 0;
        compute_channel_send_aggregate(ch.id, state, count, live);
        item.send_state = rust::String::lossy(state);
        item.stream_count = count;
        item.live_stream_count = live;
        item.receivers = make_receiver_items(ch.id);

        for (uint32_t iid : ch.input_ids) {
            ChannelInputItem ci{};
            ci.input_id = iid;
            auto it = input_by_id.find(iid);
            if (it != input_by_id.end()) {
                ci.kind = rust::String::lossy(DisplayKindTag(it->second.kind, it->second.name));
                ci.device_type = rust::String::lossy(DeviceTypeTag(it->second.device_type));
                ci.name = rust::String::lossy(it->second.name);
                // A LAN input keeps running, silently, while its sender is away.
                ci.available = it->second.running && (it->second.kind != audio::InputKind::Network ||
                    std::any_of(shown_senders_.begin(), shown_senders_.end(),
                        [&](const auto& s) { return s.device_id == it->second.network_device_id; }));
            } else {
                ci.kind = rust::String("physical");
                ci.device_type = rust::String("unknown");
                ci.name = rust::String("(removed)");
            }
            ci.volume = ClampPercent(engine_.ChannelInputVolume(ch.id, iid));
            ci.muted = engine_.ChannelInputMuted(ch.id, iid);
            item.inputs.push_back(std::move(ci));
        }

        if (auto it = pending_routes_.channels.find(ch.id); it != pending_routes_.channels.end()) {
            for (const auto& route : it->second.inputs) {
                const bool system = route.kind == "physical" &&
                    audio::AudioEngine::IsVirtualCableDevice(route.name);
                item.absent_inputs.push_back({ absent_input_id(route),
                    rust::String::lossy(system ? "system" : route.kind), rust::String::lossy(route.name) });
            }
            for (const auto& name : it->second.outputs) {
                item.absent_outputs.push_back({ absent_output_id(name), rust::String("output"),
                    rust::String::lossy(name) });
            }
        }

        std::vector<SourceCandidate> cands;
        for (const auto& cand : all_sources_) {
            uint32_t existing_id = find_existing_input_id(cand, inputs);
            bool already_on = existing_id != 0 &&
                std::find(ch.input_ids.begin(), ch.input_ids.end(), existing_id) != ch.input_ids.end();
            if (already_on) continue;

            SourceOption opt{};
            opt.id = cand.id;
            opt.kind = rust::String::lossy(
                cand.kind == SourceKind::Application ? "app" :
                cand.kind == SourceKind::Network ? "network" :
                audio::AudioEngine::IsVirtualCableDevice(cand.display_name) ? "system" : "physical");
            opt.name = rust::String::lossy(cand.display_name);
            item.available_sources.push_back(std::move(opt));
            cands.push_back(cand);
        }
        channel_candidates_[ch.id] = std::move(cands);

        for (uint32_t src_id : ch.channel_source_ids) {
            auto it = channel_name_by_id.find(src_id);
            if (it != channel_name_by_id.end()) {
                ChannelRefItem ref{};
                ref.id = src_id;
                ref.name = rust::String::lossy(it->second);
                item.channel_sources.push_back(std::move(ref));
            }
        }

        for (const auto& other : channels) {
            if (other.id == ch.id) continue;
            if (std::find(ch.channel_source_ids.begin(), ch.channel_source_ids.end(), other.id) !=
                ch.channel_source_ids.end()) {
                continue;
            }
            if (engine_.WouldCreateChannelCycle(other.id, ch.id)) continue;
            ChannelRefItem ref{};
            ref.id = other.id;
            ref.name = rust::String::lossy(other.name);
            item.available_channel_sources.push_back(std::move(ref));
        }

        snap.channels.push_back(std::move(item));
    }

    for (const auto& out : outputs) {
        OutputItem item{};
        item.id = out.id;
        item.name = rust::String::lossy(out.device_name);
        item.device_type = rust::String::lossy(DeviceTypeTag(out.type));
        item.running = out.running;
        item.volume = ClampPercent(out.volume);
        item.muted = out.muted;
        item.peak_level = out.peak_level;

        for (size_t i = 0; i < out.channel_ids.size(); ++i) {
            ChannelRefItem ref{};
            ref.id = out.channel_ids[i];
            ref.name = rust::String::lossy(out.channel_names[i]);
            item.channels.push_back(std::move(ref));
        }

        for (const auto& ch : channels) {
            bool attached = std::find(out.channel_ids.begin(), out.channel_ids.end(), ch.id) !=
                out.channel_ids.end();
            if (attached) continue;
            ChannelRefItem ref{};
            ref.id = ch.id;
            ref.name = rust::String::lossy(ch.name);
            item.available_channels.push_back(std::move(ref));
        }

        snap.outputs.push_back(std::move(item));
    }

    snap.network_latency_ms = engine_.NetworkLatencyMs();
    snap.network_running = engine_.NetworkServerRunning();
    snap.lan_key_set = packet_key_ != nullptr;
    snap.block_direct_audio = engine_.BlockDirectAudio();
    snap.blocked_session_count = engine_.BlockedSessionCount();
    snap.vcable = describe_vcable(shown_scan_.virtual_cable_installed);
    return snap;
}

PollResult AudioBackend::poll_tick(bool poll_devices_and_receivers) {
    PollResult res{};

    if (poll_devices_and_receivers) {
        res.refused_sender = rust::String::lossy(engine_.RefusedNetworkSender());
        auto dev_report = engine_.PollDeviceChanges();
        if (dev_report.changed) {
            res.topology_changed = true;
            res.status_message = rust::String::lossy(dev_report.status_message);
        }
        if ((dev_report.devices_scanned || std::chrono::steady_clock::now() >= next_attach_) &&
            attach_pending_routes(dev_report.devices_scanned)) {
            res.topology_changed = true;
        }

        auto next_receivers = receiver_scanner_.Receivers();
        if (next_receivers.size() != known_receivers_.size()) {
            res.receivers_changed = true;
        } else {
            for (size_t i = 0; i < next_receivers.size(); ++i) {
                if (next_receivers[i].name != known_receivers_[i].name ||
                    next_receivers[i].ip != known_receivers_[i].ip ||
                    next_receivers[i].port != known_receivers_[i].port) {
                    res.receivers_changed = true;
                    break;
                }
            }
        }
        known_receivers_ = std::move(next_receivers);
        for (auto& [cid, sends] : channel_senders_) {
            for (auto& s : sends) {
                if (s.presence.Update(known_receivers_)) res.sender_states_changed = true;
            }
        }

        if (!audio::SameSources(source_watcher_.Latest(), shown_scan_) ||
            !audio::SameSenders(engine_.EnumerateNetworkSenders(), shown_senders_)) {
            res.topology_changed = true;
        }

        for (const auto& s : engine_.NetworkStreamStats()) {
            res.stream_stats.push_back({ s.input_id, s.receiving, s.loss_percent, s.buffer_ms });
        }
    }

    for (auto& [cid, sends] : channel_senders_) {
        for (auto& s : sends) {
            const std::string state = send_state(s);
            if (s.last_reported_state == state) continue;
            if (state == "offline" && res.status_message.empty()) {
                const std::string& same_name_at = s.presence.SameNameAt();
                res.status_message = rust::String::lossy("Receiver \"" + s.target_name + (same_name_at.empty()
                    ? "\" stopped responding. The stream continues when it is back at the same address."
                    : "\" was not found at " + s.ip + ". One with the same name is at " + same_name_at + "."));
            }
            s.last_reported_state = state;
            res.sender_states_changed = true;
        }
    }

    for (const auto& out : engine_.Outputs()) {
        res.output_peaks.push_back({ out.id, out.peak_level });
    }
    for (const auto& ch : engine_.Channels()) {
        res.channel_peaks.push_back({ ch.id, ch.peak_level });
    }
    for (const auto& in : engine_.Inputs()) {
        res.input_peaks.push_back({ in.id, in.peak_level });
    }
    res.blocked_session_count = engine_.BlockedSessionCount();

    return res;
}

ActionResult AudioBackend::add_channel() {
    std::string name = next_channel_name();
    uint32_t id = engine_.CreateChannel(name);
    if (id != 0) {
        return { true, true, rust::String::lossy("Added \"" + name + "\" — pick a source for it below.") };
    }
    return { false, false, rust::String("Couldn't create that channel. Mind trying again?") };
}

ActionResult AudioBackend::remove_channel(uint32_t channel_id) {
    std::vector<uint32_t> old_inputs;
    for (const auto& ch : engine_.Channels()) {
        if (ch.id == channel_id) {
            old_inputs = ch.input_ids;
            break;
        }
    }
    engine_.RemoveChannel(channel_id);
    pending_routes_.RemoveChannel(channel_id);
    channel_sender_ids_.erase(channel_id);
    for (uint32_t iid : old_inputs) {
        cleanup_unused_input(iid);
    }
    auto it = channel_senders_.find(channel_id);
    if (it != channel_senders_.end()) {
        for (auto& send : it->second) {
            if (send.sender) send.sender->Stop();
        }
        channel_senders_.erase(it);
    }
    return { true, true, rust::String("") };
}

ActionResult AudioBackend::rename_channel(uint32_t channel_id, rust::Str name) {
    std::string trimmed = ToStdString(name);
    size_t start = trimmed.find_first_not_of(" \t\n\r");
    if (start == std::string::npos) return { false, false, rust::String("") };
    size_t end = trimmed.find_last_not_of(" \t\n\r");
    trimmed = trimmed.substr(start, end - start + 1);
    for (const auto& c : engine_.Channels()) {
        if (c.id != channel_id && c.name == trimmed) {
            return { false, false, rust::String("A channel with that name already exists.") };
        }
    }
    bool ok = engine_.RenameChannel(channel_id, trimmed);
    return { ok, ok, rust::String("") };
}

ActionResult AudioBackend::add_input_to_channel(uint32_t channel_id, uint32_t source_id) {
    auto it = channel_candidates_.find(channel_id);
    if (it == channel_candidates_.end()) return { false, false, rust::String("") };
    auto cand_it = std::find_if(it->second.begin(), it->second.end(),
        [&](const SourceCandidate& c) { return c.id == source_id; });
    if (cand_it == it->second.end()) {
        return { false, false, rust::String("That source is no longer available.") };
    }
    const SourceCandidate cand = *cand_it;
    auto inputs = engine_.Inputs();
    uint32_t input_id = find_existing_input_id(cand, inputs);
    if (input_id == 0) {
        input_id = start_capture(cand);
    }
    if (input_id != 0) {
        engine_.AddInputToChannel(channel_id, input_id);
        if (channel_has_vcable_and_app_overlap(channel_id)) {
            return {
                true,
                true,
                rust::String::lossy("Added \"" + cand.display_name + "\" — note: VB-Cable already includes all Windows apps; remove either CABLE Output or individual [APP] inputs to avoid doubling.")
            };
        }
        return { true, true, rust::String::lossy("Added \"" + cand.display_name + "\" to the mix.") };
    }
    return {
        false,
        false,
        rust::String::lossy("Couldn't capture \"" + cand.display_name + "\" — it may already be in use elsewhere.")
    };
}

ActionResult AudioBackend::capture_all_sources(uint32_t channel_id) {
    auto it = channel_candidates_.find(channel_id);
    if (it == channel_candidates_.end()) return { false, false, rust::String("") };

    auto is_vcable_cand = [](const SourceCandidate& c) {
        return c.kind == SourceKind::Physical && audio::AudioEngine::IsVirtualCableDevice(c.display_name);
    };

    bool has_non_vcable_cand = false;
    bool has_app_cand = false;
    for (const auto& cand : it->second) {
        if (!is_vcable_cand(cand)) has_non_vcable_cand = true;
        if (cand.kind == SourceKind::Application) has_app_cand = true;
    }

    bool channel_has_app = false;
    std::vector<uint32_t> existing_vcable_ids;
    std::vector<uint32_t> ch_input_ids;
    for (const auto& ch : engine_.Channels()) {
        if (ch.id == channel_id) {
            ch_input_ids = ch.input_ids;
            break;
        }
    }
    for (const auto& in : engine_.Inputs()) {
        if (std::find(ch_input_ids.begin(), ch_input_ids.end(), in.id) == ch_input_ids.end()) continue;
        if (in.kind == audio::InputKind::Application) channel_has_app = true;
        if (in.kind == audio::InputKind::Physical && audio::AudioEngine::IsVirtualCableDevice(in.name)) {
            existing_vcable_ids.push_back(in.id);
        }
    }

    const bool skip_vcable = has_non_vcable_cand || channel_has_app;
    bool skipped_vcable = false;
    bool detached_vcable = false;

    if (has_app_cand && !existing_vcable_ids.empty()) {
        for (uint32_t vcid : existing_vcable_ids) {
            if (engine_.RemoveInputFromChannel(channel_id, vcid)) {
                cleanup_unused_input(vcid);
                detached_vcable = true;
            }
        }
    }

    int added = 0;
    for (const auto& cand : it->second) {
        if (skip_vcable && is_vcable_cand(cand)) {
            skipped_vcable = true;
            continue;
        }
        auto inputs = engine_.Inputs();
        uint32_t input_id = find_existing_input_id(cand, inputs);
        if (input_id == 0) input_id = start_capture(cand);
        if (input_id != 0) {
            engine_.AddInputToChannel(channel_id, input_id);
            ++added;
        }
    }
    if (added > 0) {
        std::string msg = "Added " + std::to_string(added) + " source" + (added == 1 ? "" : "s") + " to the mix";
        if (detached_vcable) {
            msg += " (replaced CABLE Output with individual app sources to avoid doubling)";
        } else if (skipped_vcable) {
            msg += " (skipped VB-Cable system mix to avoid doubling)";
        }
        msg += ".";
        return { true, true, rust::String::lossy(msg) };
    }
    if (skipped_vcable) {
        return { false, false, rust::String("Skipped VB-Cable system mix because this channel already captures individual apps.") };
    }
    return { false, false, rust::String("Couldn't capture any of the available sources.") };
}

ActionResult AudioBackend::remove_input_from_channel(uint32_t channel_id, uint32_t input_id) {
    bool ok = engine_.RemoveInputFromChannel(channel_id, input_id);
    if (ok) {
        cleanup_unused_input(input_id);
    }
    return { ok, ok, rust::String("") };
}

ActionResult AudioBackend::forget_absent_route(uint32_t channel_id, uint32_t route_id) {
    auto it = pending_routes_.channels.find(channel_id);
    if (it == pending_routes_.channels.end()) return { false, false, rust::String("") };
    for (const auto& route : it->second.inputs) {
        if (absent_input_id(route) != route_id) continue;
        const std::string name = route.name;
        bool ok = pending_routes_.RemoveInputRoute(channel_id, route);
        return { ok, ok, rust::String::lossy("Removed the saved route from \"" + name + "\".") };
    }
    for (const auto& output : it->second.outputs) {
        if (absent_output_id(output) != route_id) continue;
        const std::string name = output;
        bool ok = pending_routes_.RemoveOutputRoute(channel_id, name);
        return { ok, ok, rust::String::lossy("Removed the saved route to \"" + name + "\".") };
    }
    return { false, false, rust::String("") };
}

void AudioBackend::set_channel_input_volume(uint32_t channel_id, uint32_t input_id, uint32_t volume_pct) {
    engine_.SetChannelInputVolume(channel_id, input_id, static_cast<float>(volume_pct) / 100.0f);
}

ActionResult AudioBackend::toggle_channel_input_mute(uint32_t channel_id, uint32_t input_id) {
    bool cur = engine_.ChannelInputMuted(channel_id, input_id);
    engine_.SetChannelInputMuted(channel_id, input_id, !cur);
    return { true, true, rust::String("") };
}

void AudioBackend::set_channel_volume(uint32_t channel_id, uint32_t volume_pct) {
    engine_.SetChannelVolume(channel_id, static_cast<float>(volume_pct) / 100.0f);
}

ActionResult AudioBackend::toggle_channel_mute(uint32_t channel_id) {
    for (const auto& ch : engine_.Channels()) {
        if (ch.id == channel_id) {
            engine_.SetChannelMuted(ch.id, !ch.muted);
            return { true, true, rust::String("") };
        }
    }
    return { false, false, rust::String("") };
}

ActionResult AudioBackend::toggle_channel_solo(uint32_t channel_id) {
    const auto channels = engine_.Channels();
    for (const auto& ch : channels) {
        if (ch.id != channel_id) continue;
        engine_.SetChannelSolo(ch.id, !ch.solo);
        const bool others = std::any_of(channels.begin(), channels.end(),
            [&](const auto& other) { return other.id != ch.id && other.solo; });
        // Solo is not saved, so there is nothing to write.
        return { true, false, rust::String(!ch.solo || others
            ? "Solo is on: outputs and LAN streams get only the soloed channels."
            : "Solo is off.") };
    }
    return { false, false, rust::String("") };
}

ActionResult AudioBackend::add_channel_source(uint32_t target_channel_id, uint32_t source_channel_id) {
    if (engine_.AddChannelToChannel(target_channel_id, source_channel_id)) {
        return { true, true, rust::String("") };
    }
    return { false, false, rust::String("Can't connect those channels — that would create a loop.") };
}

ActionResult AudioBackend::remove_channel_source(uint32_t target_channel_id, uint32_t source_channel_id) {
    bool ok = engine_.RemoveChannelFromChannel(target_channel_id, source_channel_id);
    return { ok, ok, rust::String("") };
}

ActionResult AudioBackend::output_add_channel(uint32_t output_id, uint32_t channel_id) {
    bool ok = engine_.AddOutputChannel(output_id, channel_id);
    return { ok, ok, rust::String("") };
}

ActionResult AudioBackend::output_remove_channel(uint32_t output_id, uint32_t channel_id) {
    bool ok = engine_.RemoveOutputChannel(output_id, channel_id);
    return { ok, ok, rust::String("") };
}

void AudioBackend::set_output_volume(uint32_t output_id, uint32_t volume_pct) {
    engine_.SetOutputVolume(output_id, static_cast<float>(volume_pct) / 100.0f);
}

ActionResult AudioBackend::toggle_output_mute(uint32_t output_id) {
    for (const auto& out : engine_.Outputs()) {
        if (out.id == output_id) {
            engine_.SetOutputMuted(out.id, !out.muted);
            return { true, true, rust::String("") };
        }
    }
    return { false, false, rust::String("") };
}

void AudioBackend::set_input_volume(uint32_t input_id, uint32_t volume_pct) {
    engine_.SetInputVolume(input_id, static_cast<float>(volume_pct) / 100.0f);
}

ActionResult AudioBackend::toggle_input_mute(uint32_t input_id) {
    for (const auto& in : engine_.Inputs()) {
        if (in.id == input_id) {
            engine_.SetInputMuted(in.id, !in.muted);
            return { true, true, rust::String("") };
        }
    }
    return { false, false, rust::String("") };
}

ActionResult AudioBackend::rescan_devices() {
    engine_.MarkTopologyDirty();
    auto dev_report = engine_.PollDeviceChanges();

    std::unordered_set<std::string> existing_output_names;
    for (const auto& out : engine_.Outputs()) {
        existing_output_names.insert(out.device_name);
    }
    int added = 0;
    for (const auto& dev : engine_.EnumeratePlaybackDevices()) {
        if (audio::AudioEngine::IsVirtualCableDevice(dev.name)) continue;
        if (existing_output_names.count(dev.name)) continue;
        if (engine_.CreateOutput(dev, 0) != 0) ++added;
    }
    source_watcher_.Refresh();
    attach_pending_routes(true);
    refresh_sources_cache();
    if (added > 0) {
        return { true, true, rust::String::lossy("Rescanned devices — found " + std::to_string(added) + " new output(s).") };
    }
    if (dev_report.changed && !dev_report.status_message.empty()) {
        return { true, true, rust::String::lossy(dev_report.status_message) };
    }
    return { true, dev_report.changed, rust::String("Rescanned audio devices.") };
}

void AudioBackend::set_network_latency_ms(uint32_t ms) {
    engine_.SetNetworkLatencyMs(ms);
}

void AudioBackend::use_lan_key(const std::string& key) {
    lan_key_ = key;
    packet_key_ = key.empty() ? nullptr : net::PacketKey::FromPassword(key);
    engine_.SetNetworkKey(packet_key_);
    for (auto& [cid, sends] : channel_senders_) {
        for (auto& send : sends) {
            if (send.sender) send.sender->SetKey(packet_key_);
        }
    }
}

ActionResult AudioBackend::set_lan_key(rust::Str key) {
    const std::string text = ToStdString(key);
    if (text == lan_key_) return { true, false, rust::String("") };
    if (!text.empty() && text.size() < net::kMinLanKeyLen) {
        return { false, false, rust::String::lossy("The LAN key needs at least "
            + std::to_string(net::kMinLanKeyLen) + " characters.") };
    }
    use_lan_key(text);
    return { true, true, rust::String(text.empty()
        ? "LAN key removed. Audio from anyone on the network is accepted."
        : "LAN key set. Only audio from senders with the same key is accepted.") };
}

ActionResult AudioBackend::channel_stream_start(uint32_t channel_id, rust::Str ip, uint16_t port) {
    std::string ip_str = ToStdString(ip);
    in_addr addr{};
    if (port == 0 || inet_pton(AF_INET, ip_str.c_str(), &addr) != 1) {
        return { false, false, rust::String::lossy("Invalid receiver address \"" + ip_str + ":" + std::to_string(port) + "\".") };
    }

    auto& sends = channel_senders_[channel_id];
    for (const auto& s : sends) {
        if (s.ip == ip_str && s.port == port) {
            return { true, false, rust::String("") };
        }
    }

    std::string channel_name;
    for (const auto& ch : engine_.Channels()) {
        if (ch.id == channel_id) {
            channel_name = ch.name;
            break;
        }
    }
    std::string target_name = ip_str;
    for (const auto& r : known_receivers_) {
        if (r.ip == ip_str && r.port == port) {
            target_name = r.name;
            break;
        }
    }

    std::string name = audio::AudioEngine::DefaultNetworkDeviceName();
    auto sender = std::make_shared<net::NetworkSender>();
    sender->SetKey(packet_key_);
    std::string receiver_override = ip_str + ":" + std::to_string(port);
    if (sender->StartExternal(name + " (" + channel_name + ")", receiver_override,
            sender_id_for_channel(channel_id))) {
        ChannelSend send;
        send.sender = std::move(sender);
        send.target_name = target_name;
        send.ip = ip_str;
        send.port = port;
        send.presence = net::ReceiverPresence(ip_str, port, target_name);
        send.presence.Update(known_receivers_);
        send.last_reported_state = send_state(send);
        const bool online = send.presence.Current() == net::ReceiverPresence::State::Online;
        sends.push_back(std::move(send));
        refresh_channel_tap(channel_id);
        return { true, true, rust::String::lossy(online
            ? "Streaming \"" + channel_name + "\" to " + target_name + "."
            : "Sending \"" + channel_name + "\" to " + target_name + ", but no receiver has been heard there yet.") };
    }

    if (sends.empty()) channel_senders_.erase(channel_id);
    return { false, false, rust::String::lossy("Couldn't start stream to " + target_name + ".") };
}

ActionResult AudioBackend::channel_stream_stop(uint32_t channel_id, rust::Str ip, uint16_t port) {
    std::string ip_str = ToStdString(ip);
    auto ch_it = channel_senders_.find(channel_id);
    if (ch_it == channel_senders_.end()) return { false, false, rust::String("") };

    auto& sends = ch_it->second;
    auto send_it = std::find_if(sends.begin(), sends.end(), [&](const ChannelSend& s) {
        return s.ip == ip_str && s.port == port;
    });
    if (send_it == sends.end()) return { false, false, rust::String("") };

    std::shared_ptr<net::NetworkSender> removed = std::move(send_it->sender);
    sends.erase(send_it);
    refresh_channel_tap(channel_id);
    if (removed) removed->Stop();
    if (sends.empty()) channel_senders_.erase(ch_it);
    return { true, true, rust::String("") };
}

ActionResult AudioBackend::graph_connect_ports(
    rust::Str from_kind, int32_t from_id, rust::Str to_kind, int32_t to_id) {
    std::string fk = ToStdString(from_kind);
    std::string tk = ToStdString(to_kind);

    if (fk == "input" && tk == "channel-in") {
        uint32_t input_id = resolve_input_id(from_id);
        uint32_t cid = static_cast<uint32_t>(to_id);
        if (input_id != 0 && engine_.AddInputToChannel(cid, input_id)) {
            std::string msg = channel_has_vcable_and_app_overlap(cid)
                ? "Note: VB-Cable already includes all Windows apps; remove either CABLE Output or individual [APP] inputs to avoid doubling."
                : "";
            return { true, true, rust::String::lossy(msg) };
        }
        return { false, false, rust::String("Couldn't capture that source — it may already be in use.") };
    }
    if (fk == "channel-in" && tk == "input") {
        uint32_t input_id = resolve_input_id(to_id);
        uint32_t cid = static_cast<uint32_t>(from_id);
        if (input_id != 0 && engine_.AddInputToChannel(cid, input_id)) {
            std::string msg = channel_has_vcable_and_app_overlap(cid)
                ? "Note: VB-Cable already includes all Windows apps; remove either CABLE Output or individual [APP] inputs to avoid doubling."
                : "";
            return { true, true, rust::String::lossy(msg) };
        }
        return { false, false, rust::String("Couldn't capture that source — it may already be in use.") };
    }
    if (fk == "channel-in" && tk == "channel-out") {
        if (!engine_.AddChannelToChannel(static_cast<uint32_t>(from_id), static_cast<uint32_t>(to_id))) {
            return { false, false, rust::String("Can't connect those channels — that would create a loop.") };
        }
        return { true, true, rust::String("") };
    }
    if (fk == "channel-out" && tk == "channel-in") {
        if (!engine_.AddChannelToChannel(static_cast<uint32_t>(to_id), static_cast<uint32_t>(from_id))) {
            return { false, false, rust::String("Can't connect those channels — that would create a loop.") };
        }
        return { true, true, rust::String("") };
    }
    if (fk == "channel-out" && tk == "output") {
        bool ok = engine_.AddOutputChannel(static_cast<uint32_t>(to_id), static_cast<uint32_t>(from_id));
        return { ok, ok, rust::String("") };
    }
    if (fk == "output" && tk == "channel-out") {
        bool ok = engine_.AddOutputChannel(static_cast<uint32_t>(from_id), static_cast<uint32_t>(to_id));
        return { ok, ok, rust::String("") };
    }
    return { false, false, rust::String("") };
}

ActionResult AudioBackend::graph_disconnect(rust::Str remove_kind, uint32_t a, uint32_t b) {
    std::string rk = ToStdString(remove_kind);
    bool ok = false;
    if (rk == "input-channel") {
        ok = engine_.RemoveInputFromChannel(b, a);
        if (ok) cleanup_unused_input(a);
    }
    else if (rk == "channel-output") ok = engine_.RemoveOutputChannel(b, a);
    else if (rk == "channel-channel") ok = engine_.RemoveChannelFromChannel(b, a);
    return { ok, ok, rust::String("") };
}

void AudioBackend::save_config(rust::Str view_mode, rust::Slice<const GraphPosition> graph_positions) {
    if (!initialized_ || !config_save_safe_) return;

    config::AppConfig cfg;
    cfg.network_latency_ms = engine_.NetworkLatencyMs();
    cfg.lan_key = lan_key_;
    cfg.view_mode = ToStdString(view_mode);
    cfg.block_direct_audio = engine_.BlockDirectAudio();

    auto inputs = engine_.Inputs();
    auto channels = engine_.Channels();
    auto outputs = engine_.Outputs();

    // Senders without a persistent id could never be recognised again.
    auto can_save = [](const audio::AudioEngine::InputSnapshot& in) {
        return in.kind == audio::InputKind::Physical || in.kind == audio::InputKind::Application ||
            (in.kind == audio::InputKind::Network && in.persistent_id);
    };

    std::unordered_map<uint32_t, audio::AudioEngine::InputSnapshot> input_by_id;
    for (const auto& in : inputs) {
        input_by_id[in.id] = in;
        if (can_save(in)) {
            cfg.inputs.push_back({ KindToConfigString(in.kind), in.name, in.volume, in.muted,
                in.network_device_id });
        }
    }

    std::unordered_map<uint32_t, std::string> channel_name_by_id;
    for (const auto& ch : channels) {
        channel_name_by_id[ch.id] = ch.name;
    }

    for (const auto& out : outputs) {
        cfg.outputs.push_back({ out.device_name, out.volume, out.muted });
    }

    std::vector<uint32_t> channel_ids;
    for (const auto& ch : channels) {
        config::SavedChannel sc;
        channel_ids.push_back(ch.id);
        if (auto it = channel_sender_ids_.find(ch.id); it != channel_sender_ids_.end()) {
            sc.sender_id = it->second;
            // Streams go on for a moment after the last save.
            constexpr uint64_t kMarginUs = 5'000'000;
            const uint64_t last_signed = net::NetworkSender::LastSignedUs(sc.sender_id);
            if (last_signed != 0) sc.last_signed_us = last_signed + kMarginUs;
        }
        sc.name = ch.name;
        sc.volume = ch.volume;
        sc.muted = ch.muted;

        for (uint32_t iid : ch.input_ids) {
            auto it = input_by_id.find(iid);
            if (it == input_by_id.end() || !can_save(it->second)) continue;
            sc.inputs.push_back({
                KindToConfigString(it->second.kind),
                it->second.name,
                engine_.ChannelInputVolume(ch.id, iid),
                engine_.ChannelInputMuted(ch.id, iid),
                it->second.network_device_id
            });
        }

        for (uint32_t src_cid : ch.channel_source_ids) {
            auto it = channel_name_by_id.find(src_cid);
            if (it != channel_name_by_id.end()) {
                sc.channel_sources.push_back(it->second);
                const auto source = std::find_if(channels.begin(), channels.end(),
                    [&](const auto& c) { return c.id == src_cid; });
                sc.channel_source_indexes.push_back(static_cast<uint32_t>(source - channels.begin()));
            }
        }

        for (const auto& out : outputs) {
            if (std::find(out.channel_ids.begin(), out.channel_ids.end(), ch.id) != out.channel_ids.end()) {
                sc.outputs.push_back(out.device_name);
            }
        }

        auto sit = channel_senders_.find(ch.id);
        if (sit != channel_senders_.end()) {
            for (const auto& s : sit->second) {
                sc.streams.push_back({ s.target_name, s.ip, s.port });
            }
        }

        cfg.channels.push_back(std::move(sc));
    }
    pending_routes_.MergeInto(&cfg, channel_ids);

    for (const auto& gp : graph_positions) {
        const std::string key = config::PositionKeyForFile(ToStdString(gp.key), channel_ids);
        if (!key.empty()) cfg.graph_positions[key] = { gp.x, gp.y };
    }

    if (!config::SaveConfigToFile(config::DefaultConfigPath(), cfg)) {
        std::cerr << "[bridge] failed to save config\n";
    }
}

} // namespace bridge
