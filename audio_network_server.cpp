#include "audio_internal.h"

#include "net_protocol.h"
#include "net_sockets.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <mutex>
#include <random>
#include <thread>
#include <unordered_map>
#include <vector>

namespace audio {

    bool NetworkStreamTracker::ProcessPacket(uint32_t seq, const float* samples, uint32_t frame_count,
        std::vector<float>& gap_frames_out) {
        gap_frames_out.clear();

        if (has_seq) {
            int32_t diff = static_cast<int32_t>(seq - last_seq);
            if (diff <= 0) {
                if (diff > -500) {
                    return false; // duplicate or out-of-order late packet
                }
                // Sender restarted with same device_id
            } else if (diff > 1 && diff <= 16 && frame_count > 0) {
                uint32_t lost_packets = static_cast<uint32_t>(diff - 1);
                uint32_t total_gap_frames = lost_packets * frame_count;
                gap_frames_out.resize((size_t)total_gap_frames * 2, 0.0f);
                uint32_t fade = std::min<uint32_t>(total_gap_frames, 64);
                for (uint32_t f = 0; f < total_gap_frames; ++f) {
                    float g = (f < fade) ? (1.0f - (float)(f + 1) / (float)fade) : 0.0f;
                    gap_frames_out[(size_t)f * 2] = last_frame[0] * g;
                    gap_frames_out[(size_t)f * 2 + 1] = last_frame[1] * g;
                }
            }
        }

        has_seq = true;
        last_seq = seq;
        if (samples && frame_count > 0) {
            size_t base = (size_t)(frame_count - 1) * 2;
            last_frame[0] = samples[base];
            last_frame[1] = samples[base + 1];
        }
        return true;
    }

    struct AudioEngine::NetworkServerImpl {
        net::SocketHandle audio_socket = net::kInvalidSocket;
        net::SocketHandle announce_socket = net::kInvalidSocket;
        uint16_t audio_port = 0;
        uint16_t discovery_port = 0;
        std::string server_name;
        uint32_t instance_id = 0;

        std::atomic<bool> running{ false };
        std::mutex announce_mutex;
        std::condition_variable announce_cv;
        std::thread receive_thread;
        std::thread announce_thread;

        std::mutex active_mutex;
        std::unordered_map<uint32_t, NetworkInputSource*> active;

        std::mutex seen_mutex;
        struct SeenEntry {
            NetworkSenderInfo info;
            std::chrono::steady_clock::time_point last_seen;
        };
        std::unordered_map<uint32_t, SeenEntry> seen;

        std::unordered_map<uint32_t, NetworkStreamTracker> trackers;
    };

    namespace {
        constexpr auto kNetworkSenderTimeout = std::chrono::seconds(5);
        constexpr int kNetworkRecvTimeoutMs = 200;
        constexpr auto kAnnounceInterval = std::chrono::milliseconds(1000);
        constexpr size_t kMaxDecodedSamples = 512 * 2; // max 512 stereo frames per UDP packet

        uint32_t RandomInstanceId() {
            std::random_device rd;
            std::mt19937 gen(rd());
            std::uniform_int_distribution<uint32_t> dist(1, 0xFFFFFFFEu);
            return dist(gen);
        }

        void NetworkReceiveLoop(AudioEngine::NetworkServerImpl* impl) {
            std::array<uint8_t, net::kMaxPacketBytes> buf{};
            std::array<float, kMaxDecodedSamples> sample_buf{};
            std::vector<float> gap_buf;
            gap_buf.reserve(16 * net::kMaxPacketFrames * 2);
            auto last_prune = std::chrono::steady_clock::now();

            while (impl->running.load(std::memory_order_acquire)) {
                auto now = std::chrono::steady_clock::now();
                if (now - last_prune > std::chrono::seconds(10)) {
                    last_prune = now;
                    for (auto it = impl->trackers.begin(); it != impl->trackers.end();) {
                        if (now - it->second.last_seen > std::chrono::seconds(60)) {
                            it = impl->trackers.erase(it);
                        } else {
                            ++it;
                        }
                    }
                }

                sockaddr_in from{};
#ifdef _WIN32
                int from_len = sizeof(from);
#else
                socklen_t from_len = sizeof(from);
#endif
                int n = recvfrom(impl->audio_socket, reinterpret_cast<char*>(buf.data()),
                    (int)buf.size(), 0, reinterpret_cast<sockaddr*>(&from), &from_len);
                if (n <= 0) continue;

                net::AudioPacketHeader header;
                size_t sample_count = 0;
                if (!net::DecodeAudioPacket(buf.data(), (size_t)n, &header,
                        sample_buf.data(), sample_buf.size(), &sample_count)) {
                    continue;
                }
                if (header.channels != 2 || header.sample_rate != kEngineSampleRate) {
                    continue;
                }

                now = std::chrono::steady_clock::now();
                {
                    std::lock_guard<std::mutex> lock(impl->seen_mutex);
                    auto& entry = impl->seen[header.device_id];
                    entry.info.device_id = header.device_id;
                    entry.info.name = header.device_name;
                    entry.info.address = net::AddressToString(from);
                    entry.info.sample_rate = header.sample_rate;
                    entry.info.channels = header.channels;
                    entry.last_seen = now;
                }

                auto& tracker = impl->trackers[header.device_id];
                tracker.last_seen = now;
                if (!tracker.ProcessPacket(header.seq, sample_buf.data(), header.frame_count, gap_buf)) {
                    continue;
                }

                std::lock_guard<std::mutex> lock(impl->active_mutex);
                auto it = impl->active.find(header.device_id);
                if (it != impl->active.end() && it->second) {
                    if (!gap_buf.empty()) {
                        it->second->PushPacketSamples(gap_buf.data(), (uint32_t)(gap_buf.size() / 2));
                    }
                    it->second->PushPacketSamples(sample_buf.data(), header.frame_count);
                }
            }
        }

        void NetworkAnnounceLoop(AudioEngine::NetworkServerImpl* impl) {
            net::AnnouncePacket ann;
            ann.receiver_name = impl->server_name;
            ann.audio_port = impl->audio_port;
            ann.sample_rate = kEngineSampleRate;
            ann.channels = 2;
            ann.instance_id = impl->instance_id;
            std::vector<uint8_t> packet = net::EncodeAnnounce(ann);

            std::vector<sockaddr_in> dests;
            int refresh_counter = 0;
            while (impl->running.load(std::memory_order_acquire)) {
                if (refresh_counter % 10 == 0) {
                    dests = net::BroadcastAddresses(impl->announce_socket, impl->discovery_port);
                }
                ++refresh_counter;
                for (const auto& dest : dests) {
                    (void)sendto(impl->announce_socket, reinterpret_cast<const char*>(packet.data()),
                        (int)packet.size(), 0, reinterpret_cast<const sockaddr*>(&dest), sizeof(dest));
                }
                std::unique_lock<std::mutex> lock(impl->announce_mutex);
                impl->announce_cv.wait_for(lock, kAnnounceInterval, [&] {
                    return !impl->running.load(std::memory_order_acquire);
                });
            }
        }
    }

    bool AudioEngine::StartNetworkServer(const std::string& receiver_name, uint16_t audio_port,
        uint16_t discovery_port) {
        if (network_server_ && network_server_->running.load()) return true;
        if (!net::InitSockets()) {
            std::cerr << "[audio] StartNetworkServer: failed to init sockets\n";
            return false;
        }

        auto impl = std::make_shared<NetworkServerImpl>();
        impl->audio_port = audio_port;
        impl->discovery_port = discovery_port;
        impl->server_name = receiver_name;
        impl->instance_id = RandomInstanceId();

        impl->audio_socket = net::CreateUdpSocket();
        if (impl->audio_socket == net::kInvalidSocket || !net::BindSocket(impl->audio_socket, audio_port) ||
            !net::SetReceiveTimeout(impl->audio_socket, kNetworkRecvTimeoutMs)) {
            std::cerr << "[audio] StartNetworkServer: failed to bind UDP audio port " << audio_port << "\n";
            net::CloseSocket(impl->audio_socket);
            net::ShutdownSockets();
            return false;
        }

        impl->announce_socket = net::CreateUdpSocket();
        if (impl->announce_socket == net::kInvalidSocket || !net::EnableBroadcast(impl->announce_socket)) {
            std::cerr << "[audio] StartNetworkServer: failed to create broadcast socket\n";
            net::CloseSocket(impl->audio_socket);
            net::CloseSocket(impl->announce_socket);
            net::ShutdownSockets();
            return false;
        }

        impl->running.store(true, std::memory_order_release);
        NetworkServerImpl* raw = impl.get();
        impl->receive_thread = std::thread([raw] { NetworkReceiveLoop(raw); });
        impl->announce_thread = std::thread([raw] { NetworkAnnounceLoop(raw); });

        network_server_ = std::move(impl);
        std::cerr << "[audio] network audio server listening as \"" << receiver_name << "\" on UDP "
            << audio_port << " (announcing on " << discovery_port << ")\n";
        return true;
    }

    void AudioEngine::StopNetworkServer() {
        if (!network_server_) return;
        {
            std::lock_guard<std::mutex> lock(network_server_->announce_mutex);
            network_server_->running.store(false, std::memory_order_release);
        }
        network_server_->announce_cv.notify_all();
        if (network_server_->receive_thread.joinable()) network_server_->receive_thread.join();
        if (network_server_->announce_thread.joinable()) network_server_->announce_thread.join();
        net::CloseSocket(network_server_->audio_socket);
        net::CloseSocket(network_server_->announce_socket);
        network_server_.reset();
        net::ShutdownSockets();
    }

    bool AudioEngine::NetworkServerRunning() const {
        return network_server_ && network_server_->running.load(std::memory_order_acquire);
    }

    uint32_t AudioEngine::NetworkServerInstanceId() const {
        return network_server_ ? network_server_->instance_id : 0;
    }

    std::vector<NetworkSenderInfo> AudioEngine::EnumerateNetworkSenders() {
        std::vector<NetworkSenderInfo> result;
        if (!network_server_) return result;

        auto now = std::chrono::steady_clock::now();
        std::lock_guard<std::mutex> lock(network_server_->seen_mutex);
        for (auto it = network_server_->seen.begin(); it != network_server_->seen.end();) {
            if (now - it->second.last_seen > kNetworkSenderTimeout) {
                it = network_server_->seen.erase(it);
            } else {
                result.push_back(it->second.info);
                ++it;
            }
        }
        std::sort(result.begin(), result.end(), [](const NetworkSenderInfo& a, const NetworkSenderInfo& b) {
            if (a.name != b.name) return a.name < b.name;
            return a.device_id < b.device_id;
        });
        return result;
    }

    uint32_t AudioEngine::AddNetworkInput(uint32_t device_id) {
        if (!network_server_) return 0;

        std::string name;
        {
            std::lock_guard<std::mutex> lock(network_server_->seen_mutex);
            auto it = network_server_->seen.find(device_id);
            if (it == network_server_->seen.end()) return 0;
            name = it->second.info.name;
        }

        std::lock_guard<std::mutex> lock(state_mutex_);
        uint32_t id = next_input_id_;
        auto input = std::make_shared<NetworkInputSource>(id, device_id, name, channel_count_, this);
        if (!input->Start()) return 0;

        ++next_input_id_;
        inputs_.push_back(std::move(input));
        PublishRoutingSnapshotLocked();
        StartMixerThreadIfNeeded();
        return id;
    }

    std::string AudioEngine::DefaultNetworkDeviceName() {
        return net::LocalDeviceName("AudioRouter");
    }

    void AudioEngine::RegisterNetworkInput(uint32_t device_id, NetworkInputSource* source) {
        if (!network_server_) return;
        std::lock_guard<std::mutex> lock(network_server_->active_mutex);
        network_server_->active[device_id] = source;
    }

    void AudioEngine::UnregisterNetworkInput(uint32_t device_id, NetworkInputSource* source) {
        if (!network_server_) return;
        std::lock_guard<std::mutex> lock(network_server_->active_mutex);
        auto it = network_server_->active.find(device_id);
        if (it != network_server_->active.end() && it->second == source) {
            network_server_->active.erase(it);
        }
    }

}
