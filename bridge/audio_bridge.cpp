#include "bridge/audio_bridge.h"
#include "audio-router/src/ffi.rs.h"
#include "config_store.h"
#include "net_sockets.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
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

const char* SendStateTag(net::NetworkSender::State state) {
    switch (state) {
    case net::NetworkSender::State::Searching: return "connecting";
    case net::NetworkSender::State::Streaming: return "streaming";
    case net::NetworkSender::State::Error: return "error";
    default: return "idle";
    }
}

const char* KindToConfigString(audio::InputKind k) {
    switch (k) {
    case audio::InputKind::Application: return "app";
    case audio::InputKind::Network: return "network";
    default: return "physical";
    }
}

uint32_t ClampPercent(float v) {
    if (!std::isfinite(v)) return 0;
    float clamped = std::clamp(v, 0.0f, 1.0f);
    int pct = static_cast<int>(clamped * 100.0f + 0.5f);
    if (pct < 0) return 0;
    if (pct > 100) return 100;
    return static_cast<uint32_t>(pct);
}

} // namespace

AudioBackend::AudioBackend() = default;

AudioBackend::~AudioBackend() {
    shutdown();
}

std::unique_ptr<AudioBackend> create_backend() {
    return std::make_unique<AudioBackend>();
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
        if (in.kind == want && in.name == cand.display_name) {
            return in.id;
        }
    }
    return 0;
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

void AudioBackend::refresh_sources_cache() {
    all_sources_.clear();
    for (auto& dev : engine_.EnumerateCaptureDevices()) {
        all_sources_.push_back({ SourceKind::Physical, dev, {}, 0, dev.name });
    }
    for (auto& app : engine_.EnumerateRunningApps()) {
        all_sources_.push_back({ SourceKind::Application, {}, app, 0, app.name });
    }
    for (auto& sender : engine_.EnumerateNetworkSenders()) {
        all_sources_.push_back({ SourceKind::Network, {}, {}, sender.device_id, sender.name });
    }
}

void AudioBackend::compute_channel_send_aggregate(
    uint32_t channel_id, std::string& state_out, uint32_t& count_out) {
    auto it = channel_senders_.find(channel_id);
    if (it == channel_senders_.end() || it->second.empty()) {
        state_out = "idle";
        count_out = 0;
        return;
    }
    count_out = static_cast<uint32_t>(it->second.size());
    bool any_streaming = false;
    bool any_connecting = false;
    bool any_error = false;
    for (const auto& s : it->second) {
        switch (s.sender->GetStatus().state) {
        case net::NetworkSender::State::Streaming: any_streaming = true; break;
        case net::NetworkSender::State::Searching: any_connecting = true; break;
        case net::NetworkSender::State::Error: any_error = true; break;
        default: break;
        }
    }
    state_out = any_streaming ? "streaming"
              : any_connecting ? "connecting"
              : any_error ? "error"
              : "idle";
}

rust::Vec<ReceiverItem> AudioBackend::make_receiver_items(uint32_t channel_id) {
    rust::Vec<ReceiverItem> options;
    auto sends_it = channel_senders_.find(channel_id);
    std::unordered_set<std::string> seen;

    for (const auto& r : known_receivers_) {
        ReceiverItem item{};
        item.label = rust::String(r.name);
        item.ip = rust::String(r.ip);
        item.port = r.port;
        item.active = false;
        item.state = rust::String("idle");

        if (sends_it != channel_senders_.end()) {
            for (const auto& s : sends_it->second) {
                if (s.ip == r.ip && s.port == r.port) {
                    item.active = true;
                    auto st = s.sender->GetStatus();
                    item.state = rust::String(SendStateTag(st.state));
                    if (st.state == net::NetworkSender::State::Error) {
                        item.error_message = rust::String(st.message);
                    }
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
            item.label = rust::String(s.target_name);
            item.ip = rust::String(s.ip);
            item.port = s.port;
            item.active = true;
            auto st = s.sender->GetStatus();
            item.state = rust::String(SendStateTag(st.state));
            if (st.state == net::NetworkSender::State::Error) {
                item.error_message = rust::String(st.message);
            }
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

    std::string restored_view_mode = "cards";
    config::AppConfig cfg;
    if (config::LoadConfigFromFile(config::DefaultConfigPath(), &cfg)) {
        engine_.SetNetworkLatencyMs(cfg.network_latency_ms);
        if (cfg.view_mode == "graph" || cfg.view_mode == "cards") {
            restored_view_mode = cfg.view_mode;
        }
        for (const auto& [key, pos] : cfg.graph_positions) {
            GraphPosition gp{};
            gp.key = rust::String(key);
            gp.x = pos.x;
            gp.y = pos.y;
            res.graph_positions.push_back(std::move(gp));
        }

        auto outputs = engine_.Outputs();
        std::unordered_map<std::string, uint32_t> output_id_by_name;
        for (const auto& out : outputs) {
            output_id_by_name[out.device_name] = out.id;
        }
        for (const auto& so : cfg.outputs) {
            auto it = output_id_by_name.find(so.device_name);
            if (it != output_id_by_name.end()) {
                engine_.SetOutputVolume(it->second, so.volume);
                engine_.SetOutputMuted(it->second, so.muted);
            }
        }

        auto cap_devs = engine_.EnumerateCaptureDevices();
        auto apps = engine_.EnumerateRunningApps();
        auto ensure_input = [&](const std::string& kind, const std::string& name) -> uint32_t {
            audio::InputKind want = (kind == "app")
                ? audio::InputKind::Application
                : audio::InputKind::Physical;
            for (const auto& in : engine_.Inputs()) {
                if (in.kind == want && in.name == name) return in.id;
            }
            if (want == audio::InputKind::Physical) {
                for (const auto& d : cap_devs) {
                    if (d.name == name) return engine_.AddInput(d);
                }
            } else {
                for (const auto& a : apps) {
                    if (a.name == name) return engine_.AddAppInput(a);
                }
            }
            return 0;
        };

        for (const auto& si : cfg.inputs) {
            uint32_t iid = ensure_input(si.kind, si.name);
            if (iid != 0) {
                engine_.SetInputVolume(iid, si.volume);
                engine_.SetInputMuted(iid, si.muted);
            }
        }

        std::unordered_map<std::string, uint32_t> channel_id_by_name;
        for (const auto& sc : cfg.channels) {
            uint32_t cid = engine_.CreateChannel(sc.name);
            if (cid == 0) continue;
            channel_id_by_name[sc.name] = cid;
            engine_.SetChannelVolume(cid, sc.volume);
            engine_.SetChannelMuted(cid, sc.muted);

            for (const auto& ci : sc.inputs) {
                uint32_t iid = ensure_input(ci.kind, ci.name);
                if (iid != 0 && engine_.AddInputToChannel(cid, iid)) {
                    engine_.SetChannelInputVolume(cid, iid, ci.volume);
                    engine_.SetChannelInputMuted(cid, iid, ci.muted);
                }
            }

            for (const auto& out_name : sc.outputs) {
                auto oit = output_id_by_name.find(out_name);
                if (oit != output_id_by_name.end()) {
                    engine_.AddOutputChannel(oit->second, cid);
                }
            }

            for (const auto& st : sc.streams) {
                std::string net_name = audio::AudioEngine::DefaultNetworkDeviceName();
                auto sender = std::make_shared<net::NetworkSender>();
                std::string receiver_override = st.ip + ":" + std::to_string(st.port);
                if (sender->StartExternal(net_name + " (" + sc.name + ")", receiver_override)) {
                    ChannelSend send;
                    send.last_reported_state = SendStateTag(sender->GetStatus().state);
                    send.sender = std::move(sender);
                    send.target_name = st.target_name.empty() ? st.ip : st.target_name;
                    send.ip = st.ip;
                    send.port = st.port;
                    channel_senders_[cid].push_back(std::move(send));
                }
            }
            refresh_channel_tap(cid);
        }

        for (const auto& sc : cfg.channels) {
            auto target_it = channel_id_by_name.find(sc.name);
            if (target_it == channel_id_by_name.end()) continue;
            for (const auto& src_name : sc.channel_sources) {
                auto src_it = channel_id_by_name.find(src_name);
                if (src_it != channel_id_by_name.end()) {
                    engine_.AddChannelToChannel(target_it->second, src_it->second);
                }
            }
        }

        if (cfg.block_direct_audio) {
            engine_.SetBlockDirectAudio(true);
        }
    }

    refresh_sources_cache();

    std::string status = "Ready to route your audio.";
    if (network_started) {
        status += " Listening for network audio as \"" + network_name + "\" (UDP "
            + std::to_string(audio::AudioEngine::kDefaultNetworkAudioPort) + ").";
    } else {
        status += " Network audio unavailable (couldn't open UDP port "
            + std::to_string(audio::AudioEngine::kDefaultNetworkAudioPort) + ").";
    }

    res.ok = true;
    res.status_text = rust::String(status);
    res.view_mode = rust::String(restored_view_mode);
    res.network_latency_ms = engine_.NetworkLatencyMs();
    res.network_running = network_started;
    return res;
}

void AudioBackend::shutdown() {
    if (shut_down_) return;
    shut_down_ = true;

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
    VirtualCableInfo info{};
    const char* driver = audio::AudioEngine::VirtualCableDriverName();
    bool has_driver_step = driver && *driver;
    bool installed = engine_.VirtualCableInstalled();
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
        info.description = rust::String(desc);
        info.status_label = rust::String("Driver not installed");
        info.primary_text = rust::String(
            has_driver_step ? std::string("Install ") + driver + " (opens browser)" : "Set up");
        info.show_recheck = has_driver_step;
    } else if (!active) {
        std::string desc = has_driver_step
            ? std::string(driver) + " is installed. Turn on Router-Only Mode to route all system "
              "audio silently into " + driver + " and block direct audio on physical speakers."
            : "Turn on Router-Only Mode to route all system audio through AudioRouter and block "
              "direct audio on physical outputs.";
        info.description = rust::String(desc);
        info.status_label = rust::String("Ready");
        info.primary_text = rust::String("Turn On Router-Only Mode");
        info.show_recheck = false;
    } else {
        std::string desc = has_driver_step
            ? std::string("All non-routed audio is blocked on physical outputs; local apps render "
              "silently into ") + driver + " for capture via [APP] or CABLE Output."
            : "All non-routed audio is blocked on physical outputs; local apps route through AudioRouter.";
        info.description = rust::String(desc);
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
    refresh_sources_cache();
    return vcable_state();
}

ActionResult AudioBackend::toggle_block_direct_audio() {
    bool want = !engine_.BlockDirectAudio();
    if (!engine_.SetBlockDirectAudio(want)) {
        return { false, false, rust::String("Router-only mode is only supported on Windows.") };
    }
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
        item.kind = rust::String(DisplayKindTag(in.kind, in.name));
        item.device_type = rust::String(DeviceTypeTag(in.device_type));
        item.name = rust::String(in.name);
        item.volume = ClampPercent(in.volume);
        item.muted = in.muted;
        item.peak_level = in.peak_level;
        snap.inputs.push_back(std::move(item));
    }

    pending_sources_.clear();
    int32_t next_pending_id = -1;
    for (const auto& cand : all_sources_) {
        if (find_existing_input_id(cand, inputs) != 0) continue;
        int32_t pid = next_pending_id--;
        pending_sources_[pid] = cand;
        PendingSourceItem p{};
        p.id = pid;
        p.kind = rust::String(
            cand.kind == SourceKind::Application ? "app" :
            cand.kind == SourceKind::Network ? "network" :
            audio::AudioEngine::IsVirtualCableDevice(cand.display_name) ? "system" : "physical");
        p.device_type = rust::String(
            cand.kind == SourceKind::Physical ? DeviceTypeTag(cand.device.type) : "unknown");
        p.name = rust::String(cand.display_name);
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
        item.name = rust::String(ch.name);
        item.volume = ClampPercent(ch.volume);
        item.muted = ch.muted;
        item.peak_level = ch.peak_level;

        std::string state;
        uint32_t count = 0;
        compute_channel_send_aggregate(ch.id, state, count);
        item.send_state = rust::String(state);
        item.stream_count = count;
        item.receivers = make_receiver_items(ch.id);

        for (uint32_t iid : ch.input_ids) {
            ChannelInputItem ci{};
            ci.input_id = iid;
            auto it = input_by_id.find(iid);
            if (it != input_by_id.end()) {
                ci.kind = rust::String(DisplayKindTag(it->second.kind, it->second.name));
                ci.device_type = rust::String(DeviceTypeTag(it->second.device_type));
                ci.name = rust::String(it->second.name);
            } else {
                ci.kind = rust::String("physical");
                ci.device_type = rust::String("unknown");
                ci.name = rust::String("(removed)");
            }
            ci.volume = ClampPercent(engine_.ChannelInputVolume(ch.id, iid));
            ci.muted = engine_.ChannelInputMuted(ch.id, iid);
            item.inputs.push_back(std::move(ci));
        }

        std::vector<SourceCandidate> cands;
        for (const auto& cand : all_sources_) {
            uint32_t existing_id = find_existing_input_id(cand, inputs);
            bool already_on = existing_id != 0 &&
                std::find(ch.input_ids.begin(), ch.input_ids.end(), existing_id) != ch.input_ids.end();
            if (already_on) continue;

            SourceOption opt{};
            opt.index = static_cast<uint32_t>(cands.size());
            opt.kind = rust::String(
                cand.kind == SourceKind::Application ? "app" :
                cand.kind == SourceKind::Network ? "network" :
                audio::AudioEngine::IsVirtualCableDevice(cand.display_name) ? "system" : "physical");
            opt.name = rust::String(cand.display_name);
            item.available_sources.push_back(std::move(opt));
            cands.push_back(cand);
        }
        channel_candidates_[ch.id] = std::move(cands);

        for (uint32_t src_id : ch.channel_source_ids) {
            auto it = channel_name_by_id.find(src_id);
            if (it != channel_name_by_id.end()) {
                ChannelRefItem ref{};
                ref.id = src_id;
                ref.name = rust::String(it->second);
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
            ref.name = rust::String(other.name);
            item.available_channel_sources.push_back(std::move(ref));
        }

        snap.channels.push_back(std::move(item));
    }

    for (const auto& out : outputs) {
        OutputItem item{};
        item.id = out.id;
        item.name = rust::String(out.device_name);
        item.device_type = rust::String(DeviceTypeTag(out.type));
        item.running = out.running;
        item.volume = ClampPercent(out.volume);
        item.muted = out.muted;
        item.peak_level = out.peak_level;

        for (size_t i = 0; i < out.channel_ids.size(); ++i) {
            ChannelRefItem ref{};
            ref.id = out.channel_ids[i];
            ref.name = rust::String(out.channel_names[i]);
            item.channels.push_back(std::move(ref));
        }

        for (const auto& ch : channels) {
            bool attached = std::find(out.channel_ids.begin(), out.channel_ids.end(), ch.id) !=
                out.channel_ids.end();
            if (attached) continue;
            ChannelRefItem ref{};
            ref.id = ch.id;
            ref.name = rust::String(ch.name);
            item.available_channels.push_back(std::move(ref));
        }

        snap.outputs.push_back(std::move(item));
    }

    snap.network_latency_ms = engine_.NetworkLatencyMs();
    snap.network_running = engine_.NetworkServerRunning();
    snap.block_direct_audio = engine_.BlockDirectAudio();
    snap.blocked_session_count = engine_.BlockedSessionCount();
    snap.vcable = vcable_state();
    return snap;
}

PollResult AudioBackend::poll_tick(bool poll_devices_and_receivers) {
    PollResult res{};

    for (auto& [cid, sends] : channel_senders_) {
        for (auto& s : sends) {
            const char* state = SendStateTag(s.sender->GetStatus().state);
            if (s.last_reported_state != state) {
                s.last_reported_state = state;
                res.sender_states_changed = true;
            }
        }
    }

    if (poll_devices_and_receivers) {
        auto dev_report = engine_.PollDeviceChanges();
        if (dev_report.changed) {
            res.topology_changed = true;
            res.status_message = rust::String(dev_report.status_message);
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
        return { true, true, rust::String("Added \"" + name + "\" — pick a source for it below.") };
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
    bool ok = engine_.RenameChannel(channel_id, trimmed);
    return { ok, ok, rust::String("") };
}

ActionResult AudioBackend::add_input_to_channel(uint32_t channel_id, uint32_t source_index) {
    auto it = channel_candidates_.find(channel_id);
    if (it == channel_candidates_.end() || source_index >= it->second.size()) {
        return { false, false, rust::String("") };
    }
    const SourceCandidate cand = it->second[source_index];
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
                rust::String("Added \"" + cand.display_name + "\" — note: VB-Cable already includes all Windows apps; remove either CABLE Output or individual [APP] inputs to avoid doubling.")
            };
        }
        return { true, true, rust::String("Added \"" + cand.display_name + "\" to the mix.") };
    }
    return {
        false,
        false,
        rust::String("Couldn't capture \"" + cand.display_name + "\" — it may already be in use elsewhere.")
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
        return { true, true, rust::String(msg) };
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
    refresh_sources_cache();
    if (added > 0) {
        return { true, true, rust::String("Rescanned devices — found " + std::to_string(added) + " new output(s).") };
    }
    if (dev_report.changed && !dev_report.status_message.empty()) {
        return { true, true, rust::String(dev_report.status_message) };
    }
    return { true, dev_report.changed, rust::String("Rescanned audio devices.") };
}

void AudioBackend::set_network_latency_ms(uint32_t ms) {
    engine_.SetNetworkLatencyMs(ms);
}

ActionResult AudioBackend::channel_stream_start(uint32_t channel_id, rust::Str ip, uint16_t port) {
    std::string ip_str = ToStdString(ip);
    in_addr addr{};
    if (port == 0 || inet_pton(AF_INET, ip_str.c_str(), &addr) != 1) {
        return { false, false, rust::String("Invalid receiver address \"" + ip_str + ":" + std::to_string(port) + "\".") };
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
    std::string receiver_override = ip_str + ":" + std::to_string(port);
    if (sender->StartExternal(name + " (" + channel_name + ")", receiver_override)) {
        ChannelSend send;
        send.last_reported_state = SendStateTag(sender->GetStatus().state);
        send.sender = std::move(sender);
        send.target_name = target_name;
        send.ip = ip_str;
        send.port = port;
        sends.push_back(std::move(send));
        refresh_channel_tap(channel_id);
        return { true, true, rust::String("Streaming \"" + channel_name + "\" to " + target_name + ".") };
    }

    if (sends.empty()) channel_senders_.erase(channel_id);
    return { false, false, rust::String("Couldn't start stream to " + target_name + ".") };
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
            return { true, true, rust::String(msg) };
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
            return { true, true, rust::String(msg) };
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
    if (!initialized_) return;

    config::AppConfig cfg;
    cfg.network_latency_ms = engine_.NetworkLatencyMs();
    cfg.view_mode = ToStdString(view_mode);
    cfg.block_direct_audio = engine_.BlockDirectAudio();

    auto inputs = engine_.Inputs();
    auto channels = engine_.Channels();
    auto outputs = engine_.Outputs();

    std::unordered_map<uint32_t, audio::AudioEngine::InputSnapshot> input_by_id;
    for (const auto& in : inputs) {
        input_by_id[in.id] = in;
        if (in.kind == audio::InputKind::Physical || in.kind == audio::InputKind::Application) {
            cfg.inputs.push_back({ KindToConfigString(in.kind), in.name, in.volume, in.muted });
        }
    }

    std::unordered_map<uint32_t, std::string> channel_name_by_id;
    for (const auto& ch : channels) {
        channel_name_by_id[ch.id] = ch.name;
    }

    for (const auto& out : outputs) {
        cfg.outputs.push_back({ out.device_name, out.volume, out.muted });
    }

    for (const auto& ch : channels) {
        config::SavedChannel sc;
        sc.name = ch.name;
        sc.volume = ch.volume;
        sc.muted = ch.muted;

        for (uint32_t iid : ch.input_ids) {
            auto it = input_by_id.find(iid);
            if (it == input_by_id.end()) continue;
            if (it->second.kind != audio::InputKind::Physical &&
                it->second.kind != audio::InputKind::Application) {
                continue;
            }
            sc.inputs.push_back({
                KindToConfigString(it->second.kind),
                it->second.name,
                engine_.ChannelInputVolume(ch.id, iid),
                engine_.ChannelInputMuted(ch.id, iid)
            });
        }

        for (uint32_t src_cid : ch.channel_source_ids) {
            auto it = channel_name_by_id.find(src_cid);
            if (it != channel_name_by_id.end()) {
                sc.channel_sources.push_back(it->second);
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

    for (const auto& gp : graph_positions) {
        cfg.graph_positions[ToStdString(gp.key)] = { gp.x, gp.y };
    }

    config::SaveConfigToFile(config::DefaultConfigPath(), cfg);
}

} // namespace bridge
