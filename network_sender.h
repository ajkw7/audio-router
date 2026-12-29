#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace net {

    class PacketKey;

    class NetworkSender {
    public:
        NetworkSender();
        ~NetworkSender();

        NetworkSender(const NetworkSender&) = delete;
        NetworkSender& operator=(const NetworkSender&) = delete;

        // Receivers recognise a sender by device_id, so pass the same one after a restart. 0 picks a
        // random id for this run only.
        bool StartExternal(const std::string& display_name, const std::string& receiver_override = "",
            uint32_t device_id = 0);
        static uint32_t NewDeviceId();
        // The time (microseconds since 1970) that the last packet of a device_id was signed with, or 0.
        // Receivers refuse earlier ones, so restore it after a restart: the clock may have been set back.
        static uint64_t LastSignedUs(uint32_t device_id);
        static void RestoreLastSignedUs(uint32_t device_id, uint64_t us);
        // Signs all packets from now on, or none if empty.
        void SetKey(std::shared_ptr<const PacketKey> key);

        void PushSamples(const float* samples, uint32_t frame_count);

        void Stop();
        bool IsRunning() const;

        enum class State { Idle, Searching, Streaming, Error };
        struct Status {
            State state = State::Idle;
            std::string message;
            std::string receiver_name;
        };
        Status GetStatus();

        struct Impl;

    private:
        std::unique_ptr<Impl> impl_;
    };

    struct ReceiverInfo {
        std::string name;
        std::string ip;
        uint16_t port = 0;
        bool needs_key = false;
    };

    // Whether the receiver of a stream is there. Receivers never answer audio packets, but they
    // broadcast an announcement every second. One that was never heard may be off, or may be on a
    // network that the broadcasts do not cross.
    class ReceiverPresence {
    public:
        enum class State { Unconfirmed, Online, Offline };

        ReceiverPresence() = default;
        ReceiverPresence(std::string ip, uint16_t port, std::string name)
            : ip_(std::move(ip)), port_(port), name_(std::move(name)) {}

        // `announced` are the receivers heard lately. Returns true if anything changed.
        bool Update(const std::vector<ReceiverInfo>& announced);
        State Current() const { return state_; }
        // While offline: address of another receiver with the same name, or empty.
        const std::string& SameNameAt() const { return same_name_at_; }
        // Whether the receiver refuses audio that is not signed.
        bool NeedsKey() const { return needs_key_; }

    private:
        std::string ip_;
        uint16_t port_ = 0;
        std::string name_;
        State state_ = State::Unconfirmed;
        std::string same_name_at_;
        bool needs_key_ = false;
    };

    class ReceiverScanner {
    public:
        ReceiverScanner();
        ~ReceiverScanner();

        ReceiverScanner(const ReceiverScanner&) = delete;
        ReceiverScanner& operator=(const ReceiverScanner&) = delete;

        void Start(uint32_t own_instance_id);
        void Stop();

        std::vector<ReceiverInfo> Receivers();

        struct Impl;

    private:
        std::unique_ptr<Impl> impl_;
    };

}
