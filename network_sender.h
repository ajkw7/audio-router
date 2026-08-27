#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace net {

    class NetworkSender {
    public:
        NetworkSender();
        ~NetworkSender();

        NetworkSender(const NetworkSender&) = delete;
        NetworkSender& operator=(const NetworkSender&) = delete;

        bool StartExternal(const std::string& display_name, const std::string& receiver_override = "");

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
