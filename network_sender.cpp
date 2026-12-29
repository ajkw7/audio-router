#include "network_sender.h"

#include "net_sockets.h"
#include "net_protocol.h"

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

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <mutex>
#include <random>
#include <semaphore>
#include <thread>
#include <unordered_map>

namespace net {

    namespace {
        constexpr ma_uint32 kSendRingCapacityFrames = 48000 / 5; // 200 ms @ 48 kHz
        constexpr uint32_t kSendChannels = 2;
        constexpr uint32_t kSendSampleRate = 48000;
    }

    struct NetworkSender::Impl {
        std::thread worker_thread;
        std::atomic<bool> stop_requested{ false };
        std::atomic<bool> running{ false };

        SocketHandle send_socket = kInvalidSocket;
        sockaddr_in dest{};
        uint32_t device_id = 0;
        bool persistent_id = false;
        std::string device_name;
        uint32_t seq = 0;
        std::chrono::steady_clock::time_point start_time;
        std::mutex key_mutex;
        std::shared_ptr<const PacketKey> key;

        ma_pcm_rb send_rb{};
        bool send_rb_initialized = false;
        std::binary_semaphore wake_sem{ 0 };
        std::atomic<bool> sem_signaled{ false };

        std::atomic<bool> send_ready{ false };

        std::mutex status_mutex;
        NetworkSender::Status status;
    };

    namespace {

        uint32_t RandomDeviceId() {
            std::random_device rd;
            std::mt19937 gen(rd());
            std::uniform_int_distribution<uint32_t> dist(1, 0xFFFFFFFEu);
            return dist(gen);
        }

        // Outlives the senders: a stream that is stopped and started again continues from here.
        struct SignedTimes {
            std::mutex mutex;
            std::unordered_map<uint32_t, uint64_t> by_device;
        };
        SignedTimes& LastSignedTimes() {
            static SignedTimes times;
            return times;
        }

        void SetStatus(NetworkSender::Impl* impl, NetworkSender::State state, const std::string& message,
            const std::string& receiver_name = "") {
            std::lock_guard<std::mutex> lock(impl->status_mutex);
            impl->status.state = state;
            impl->status.message = message;
            if (!receiver_name.empty()) impl->status.receiver_name = receiver_name;
        }

        void SignalWake(NetworkSender::Impl* impl) {
            if (!impl->sem_signaled.exchange(true, std::memory_order_acq_rel)) {
                impl->wake_sem.release();
            }
        }

        uint16_t ParsePortStrict(const std::string& s) {
            if (s.empty()) return 0;
            for (unsigned char c : s) {
                if (c < '0' || c > '9') return 0;
            }
            char* end = nullptr;
            long val = std::strtol(s.c_str(), &end, 10);
            if (!end || *end != '\0' || val < 1 || val > 65535) return 0;
            return static_cast<uint16_t>(val);
        }

        bool DiscoverReceiver(std::atomic<bool>& cancel_flag, std::chrono::steady_clock::time_point deadline,
            AnnouncePacket* out, std::string* out_ip) {
            SocketHandle sock = CreateUdpSocket();
            if (sock == kInvalidSocket) return false;
            (void)SetReuseAddr(sock);
            if (!BindSocket(sock, kDiscoveryPort) || !SetReceiveTimeout(sock, 500)) {
                CloseSocket(sock);
                return false;
            }

            while (!cancel_flag.load() && std::chrono::steady_clock::now() < deadline) {
                sockaddr_in from{};
#ifdef _WIN32
                int from_len = sizeof(from);
#else
                socklen_t from_len = sizeof(from);
#endif
                uint8_t buf[256];
                int n = recvfrom(sock, reinterpret_cast<char*>(buf), sizeof(buf), 0,
                    reinterpret_cast<sockaddr*>(&from), &from_len);
                if (n > 0 && DecodeAnnounce(buf, (size_t)n, out)) {
                    char ip[INET_ADDRSTRLEN] = {};
                    inet_ntop(AF_INET, &from.sin_addr, ip, sizeof(ip));
                    *out_ip = ip;
                    CloseSocket(sock);
                    return true;
                }
            }
            CloseSocket(sock);
            return false;
        }

        void SendChunk(NetworkSender::Impl* impl, const float* samples, uint32_t frame_count,
            std::array<uint8_t, kMaxPacketBytes>& packet_buf) {
            AudioPacketHeader h;
            h.format = kAudioFormatS16LE;
            h.channels = kSendChannels;
            h.sample_rate = kSendSampleRate;
            h.device_id = impl->device_id;
            h.persistent_id = impl->persistent_id;
            h.device_name = impl->device_name;
            h.seq = impl->seq++;
            h.timestamp_us = (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - impl->start_time).count();
            h.frame_count = frame_count;

            std::shared_ptr<const PacketKey> key;
            {
                std::lock_guard<std::mutex> lock(impl->key_mutex);
                key = impl->key;
            }
            if (key) {
                // Receivers refuse a time that they have seen, so two packets never have the same.
                const auto now = std::chrono::system_clock::now().time_since_epoch();
                const auto now_us = (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(now).count();
                SignedTimes& times = LastSignedTimes();
                std::lock_guard<std::mutex> lock(times.mutex);
                uint64_t& last = times.by_device[impl->device_id];
                h.timestamp_us = last = NextSignedTime(last, now_us);
            }

            size_t packet_len = 0;
            if (EncodeAudioPacketInto(packet_buf.data(), packet_buf.size(), h, samples, &packet_len, key.get())) {
                (void)sendto(impl->send_socket, reinterpret_cast<const char*>(packet_buf.data()),
                    (int)packet_len, 0, reinterpret_cast<sockaddr*>(&impl->dest), sizeof(impl->dest));
            }
        }

        bool SetupSendSocket(NetworkSender::Impl* impl, const std::string& receiver_ip, uint16_t receiver_port,
            const std::string& display_name) {
            if (receiver_port == 0) return false;
            impl->send_socket = CreateUdpSocket();
            if (impl->send_socket == kInvalidSocket) return false;
            impl->dest = sockaddr_in{};
            impl->dest.sin_family = AF_INET;
            impl->dest.sin_port = htons(receiver_port);
            if (inet_pton(AF_INET, receiver_ip.c_str(), &impl->dest.sin_addr) != 1) {
                CloseSocket(impl->send_socket);
                impl->send_socket = kInvalidSocket;
                return false;
            }
            impl->device_name = display_name;
            impl->start_time = std::chrono::steady_clock::now();
            impl->seq = 0;
            if (impl->send_rb_initialized) {
                ma_pcm_rb_reset(&impl->send_rb);
            }
            impl->send_ready.store(true, std::memory_order_release);
            return true;
        }

        void WorkerMain(NetworkSender::Impl* impl, std::string display_name, std::string receiver_override) {
            std::string receiver_ip;
            uint16_t receiver_port = kAudioPort;
            std::string receiver_name;

            if (!receiver_override.empty()) {
                auto colon = receiver_override.find(':');
                receiver_ip = colon == std::string::npos ? receiver_override : receiver_override.substr(0, colon);
                receiver_port = colon == std::string::npos ? kAudioPort
                    : ParsePortStrict(receiver_override.substr(colon + 1));
                receiver_name = receiver_ip;
            } else {
                AnnouncePacket ann;
                if (!DiscoverReceiver(impl->stop_requested, std::chrono::steady_clock::time_point::max(),
                    &ann, &receiver_ip)) {
                    if (!impl->stop_requested.load()) {
                        SetStatus(impl, NetworkSender::State::Error, "No receiver found on the LAN.");
                    }
                    impl->running = false;
                    return;
                }
                receiver_port = ann.audio_port;
                receiver_name = ann.receiver_name;
            }

            if (impl->stop_requested.load()) {
                impl->running = false;
                return;
            }

            if (!SetupSendSocket(impl, receiver_ip, receiver_port, display_name)) {
                SetStatus(impl, NetworkSender::State::Error, "Failed to set up the network connection.");
                impl->running = false;
                return;
            }

            SetStatus(impl, NetworkSender::State::Streaming, "Streaming to " + receiver_name, receiver_name);

            std::array<float, kMaxPacketFrames * kSendChannels> frame_scratch{};
            std::array<uint8_t, kMaxPacketBytes> packet_buf{};

            while (!impl->stop_requested.load(std::memory_order_acquire)) {
                bool sent_any = false;
                while (impl->send_rb_initialized &&
                       ma_pcm_rb_available_read(&impl->send_rb) >= kMaxPacketFrames) {
                    ma_uint32 remaining = kMaxPacketFrames;
                    ma_uint32 copied = 0;
                    while (remaining > 0) {
                        ma_uint32 chunk = remaining;
                        void* read_ptr = nullptr;
                        if (ma_pcm_rb_acquire_read(&impl->send_rb, &chunk, &read_ptr) != MA_SUCCESS || chunk == 0) {
                            break;
                        }
                        std::memcpy(&frame_scratch[copied * kSendChannels], read_ptr,
                            (size_t)chunk * kSendChannels * sizeof(float));
                        ma_pcm_rb_commit_read(&impl->send_rb, chunk);
                        copied += chunk;
                        remaining -= chunk;
                    }
                    if (copied == kMaxPacketFrames) {
                        SendChunk(impl, frame_scratch.data(), kMaxPacketFrames, packet_buf);
                        sent_any = true;
                    } else {
                        break;
                    }
                }
                if (!sent_any) {
                    if (impl->wake_sem.try_acquire_for(std::chrono::milliseconds(10))) {
                        impl->sem_signaled.store(false, std::memory_order_seq_cst);
                    }
                }
            }
        }

    }

    NetworkSender::NetworkSender() : impl_(std::make_unique<Impl>()) {
        if (!InitSockets()) {
            std::cerr << "[net] NetworkSender: WSAStartup failed\n";
        }
        if (ma_pcm_rb_init(ma_format_f32, kSendChannels, kSendRingCapacityFrames,
                           nullptr, nullptr, &impl_->send_rb) == MA_SUCCESS) {
            impl_->send_rb_initialized = true;
        }
    }

    NetworkSender::~NetworkSender() {
        Stop();
        if (impl_->send_rb_initialized) {
            ma_pcm_rb_uninit(&impl_->send_rb);
            impl_->send_rb_initialized = false;
        }
        ShutdownSockets();
    }

    uint32_t NetworkSender::NewDeviceId() { return RandomDeviceId(); }

    uint64_t NetworkSender::LastSignedUs(uint32_t device_id) {
        SignedTimes& times = LastSignedTimes();
        std::lock_guard<std::mutex> lock(times.mutex);
        const auto it = times.by_device.find(device_id);
        return it == times.by_device.end() ? 0 : it->second;
    }

    void NetworkSender::RestoreLastSignedUs(uint32_t device_id, uint64_t us) {
        SignedTimes& times = LastSignedTimes();
        std::lock_guard<std::mutex> lock(times.mutex);
        uint64_t& last = times.by_device[device_id];
        last = std::max(last, us);
    }

    void NetworkSender::SetKey(std::shared_ptr<const PacketKey> key) {
        std::lock_guard<std::mutex> lock(impl_->key_mutex);
        impl_->key = std::move(key);
    }

    bool NetworkSender::StartExternal(const std::string& display_name, const std::string& receiver_override,
        uint32_t device_id) {
        if (impl_->running.load()) return true;
        if (impl_->worker_thread.joinable()) impl_->worker_thread.join();
        while (impl_->wake_sem.try_acquire()) {}
        impl_->sem_signaled.store(false, std::memory_order_relaxed);

        impl_->stop_requested = false;
        impl_->running = true;
        impl_->persistent_id = device_id != 0;
        impl_->device_id = device_id != 0 ? device_id : RandomDeviceId();
        SetStatus(impl_.get(), State::Searching, "Looking for a receiver on the LAN\xE2\x80\xA6");

        Impl* impl = impl_.get();
        impl_->worker_thread = std::thread([impl, display_name, receiver_override] {
            WorkerMain(impl, display_name, receiver_override);
        });
        return true;
    }

    void NetworkSender::PushSamples(const float* samples, uint32_t frame_count) {
        if (!impl_->send_ready.load(std::memory_order_acquire) || !impl_->send_rb_initialized || !samples || frame_count == 0) {
            return;
        }

        const ma_uint8* src = reinterpret_cast<const ma_uint8*>(samples);
        const ma_uint32 bytes_per_frame = kSendChannels * sizeof(float);
        ma_uint32 remaining = frame_count;
        while (remaining > 0) {
            ma_uint32 chunk = remaining;
            void* write_ptr = nullptr;
            if (ma_pcm_rb_acquire_write(&impl_->send_rb, &chunk, &write_ptr) != MA_SUCCESS || chunk == 0) {
                break;
            }
            std::memcpy(write_ptr, src, (size_t)chunk * bytes_per_frame);
            ma_pcm_rb_commit_write(&impl_->send_rb, chunk);
            src += (size_t)chunk * bytes_per_frame;
            remaining -= chunk;
        }
        SignalWake(impl_.get());
    }

    void NetworkSender::Stop() {
        if (!impl_->running.load() && !impl_->worker_thread.joinable()) return;

        impl_->send_ready.store(false, std::memory_order_release);
        impl_->stop_requested.store(true, std::memory_order_release);
        SignalWake(impl_.get());
        if (impl_->worker_thread.joinable()) impl_->worker_thread.join();

        CloseSocket(impl_->send_socket);
        impl_->send_socket = kInvalidSocket;

        impl_->stop_requested = false;
        impl_->running = false;
        SetStatus(impl_.get(), State::Idle, "Stopped");
    }

    bool NetworkSender::IsRunning() const {
        return impl_->running.load();
    }

    NetworkSender::Status NetworkSender::GetStatus() {
        std::lock_guard<std::mutex> lock(impl_->status_mutex);
        return impl_->status;
    }

    bool ReceiverPresence::Update(const std::vector<ReceiverInfo>& announced) {
        State state = state_ == State::Unconfirmed ? State::Unconfirmed : State::Offline;
        std::string same_name_at;
        bool needs_key = needs_key_;
        for (const auto& r : announced) {
            if (r.ip == ip_ && r.port == port_) {
                state = State::Online;
                name_ = r.name;
                needs_key = r.needs_key;
                same_name_at.clear();
                break;
            }
            if (same_name_at.empty() && !name_.empty() && r.name == name_) {
                // Announcements do arrive here, and the one with this name has another address.
                state = State::Offline;
                same_name_at = r.ip + ":" + std::to_string(r.port);
            }
        }
        const bool changed = state != state_ || same_name_at != same_name_at_ || needs_key != needs_key_;
        state_ = state;
        needs_key_ = needs_key;
        same_name_at_ = std::move(same_name_at);
        return changed;
    }

    struct ReceiverScanner::Impl {
        std::atomic<bool> running{ false };
        bool wsa_initialized = false;
        std::thread thread;
        SocketHandle sock = kInvalidSocket;
        uint32_t own_instance_id = 0;

        struct SeenReceiver {
            ReceiverInfo info;
            std::chrono::steady_clock::time_point last_seen;
        };
        std::mutex mutex;
        std::unordered_map<std::string, SeenReceiver> seen;
    };

    namespace {
        constexpr auto kReceiverTimeout = std::chrono::seconds(5);

        void ScanLoop(ReceiverScanner::Impl* impl) {
            while (impl->running.load()) {
                sockaddr_in from{};
#ifdef _WIN32
                int from_len = sizeof(from);
#else
                socklen_t from_len = sizeof(from);
#endif
                uint8_t buf[256];
                int n = recvfrom(impl->sock, reinterpret_cast<char*>(buf), sizeof(buf), 0,
                    reinterpret_cast<sockaddr*>(&from), &from_len);

                AnnouncePacket ann;
                if (n > 0 && DecodeAnnounce(buf, (size_t)n, &ann)) {
                    if (impl->own_instance_id != 0 && ann.instance_id == impl->own_instance_id) continue;

                    char ip[INET_ADDRSTRLEN] = {};
                    inet_ntop(AF_INET, &from.sin_addr, ip, sizeof(ip));
                    std::string key = std::string(ip) + ":" + std::to_string(ann.audio_port);

                    std::lock_guard<std::mutex> lock(impl->mutex);
                    impl->seen[key] = { { ann.receiver_name, ip, ann.audio_port, ann.needs_key },
                        std::chrono::steady_clock::now() };
                }
            }
        }
    }

    ReceiverScanner::ReceiverScanner() : impl_(std::make_unique<Impl>()) {}

    ReceiverScanner::~ReceiverScanner() { Stop(); }

    void ReceiverScanner::Start(uint32_t own_instance_id) {
        if (impl_->running.load()) return;
        if (impl_->thread.joinable()) impl_->thread.join();
        if (!impl_->wsa_initialized) {
            if (!InitSockets()) return;
            impl_->wsa_initialized = true;
        }
        impl_->own_instance_id = own_instance_id;

        impl_->sock = CreateUdpSocket();
        if (impl_->sock == kInvalidSocket) {
            ShutdownSockets();
            impl_->wsa_initialized = false;
            return;
        }
        (void)SetReuseAddr(impl_->sock);
        if (!BindSocket(impl_->sock, kDiscoveryPort) || !SetReceiveTimeout(impl_->sock, 500)) {
            CloseSocket(impl_->sock);
            impl_->sock = kInvalidSocket;
            ShutdownSockets();
            impl_->wsa_initialized = false;
            return;
        }

        impl_->running = true;
        Impl* impl = impl_.get();
        impl_->thread = std::thread([impl] { ScanLoop(impl); });
    }

    void ReceiverScanner::Stop() {
        if (!impl_->running.load() && !impl_->thread.joinable() && !impl_->wsa_initialized) return;
        impl_->running = false;
        if (impl_->thread.joinable()) impl_->thread.join();
        CloseSocket(impl_->sock);
        impl_->sock = kInvalidSocket;
        if (impl_->wsa_initialized) {
            ShutdownSockets();
            impl_->wsa_initialized = false;
        }
    }

    std::vector<ReceiverInfo> ReceiverScanner::Receivers() {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        auto now = std::chrono::steady_clock::now();
        std::vector<ReceiverInfo> out;
        for (auto it = impl_->seen.begin(); it != impl_->seen.end(); ) {
            if (now - it->second.last_seen > kReceiverTimeout) {
                it = impl_->seen.erase(it);
            } else {
                out.push_back(it->second.info);
                ++it;
            }
        }
        std::sort(out.begin(), out.end(), [](const ReceiverInfo& a, const ReceiverInfo& b) {
            if (a.name != b.name) return a.name < b.name;
            if (a.ip != b.ip) return a.ip < b.ip;
            return a.port < b.port;
        });
        return out;
    }

}
