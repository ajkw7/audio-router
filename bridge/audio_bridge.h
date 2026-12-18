#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "audio_engine.h"
#include "network_sender.h"
#include "rust/cxx.h"

namespace bridge {

struct GraphPosition;
struct InitResult;
struct InputItem;
struct PendingSourceItem;
struct ChannelInputItem;
struct ChannelRefItem;
struct SourceOption;
struct ReceiverItem;
struct ChannelItem;
struct OutputItem;
struct VirtualCableInfo;
struct BackendSnapshot;
struct PeakReading;
struct PollResult;
struct ActionResult;

class AudioBackend {
public:
    AudioBackend();
    ~AudioBackend();

    AudioBackend(const AudioBackend&) = delete;
    AudioBackend& operator=(const AudioBackend&) = delete;

    InitResult init();
    void shutdown();

    BackendSnapshot snapshot();
    PollResult poll_tick(bool poll_devices_and_receivers);

    ActionResult add_channel();
    ActionResult remove_channel(uint32_t channel_id);
    ActionResult rename_channel(uint32_t channel_id, rust::Str name);

    ActionResult add_input_to_channel(uint32_t channel_id, uint32_t source_index);
    ActionResult capture_all_sources(uint32_t channel_id);
    ActionResult remove_input_from_channel(uint32_t channel_id, uint32_t input_id);

    void set_channel_input_volume(uint32_t channel_id, uint32_t input_id, uint32_t volume_pct);
    ActionResult toggle_channel_input_mute(uint32_t channel_id, uint32_t input_id);

    void set_channel_volume(uint32_t channel_id, uint32_t volume_pct);
    ActionResult toggle_channel_mute(uint32_t channel_id);

    ActionResult add_channel_source(uint32_t target_channel_id, uint32_t source_channel_id);
    ActionResult remove_channel_source(uint32_t target_channel_id, uint32_t source_channel_id);

    ActionResult output_add_channel(uint32_t output_id, uint32_t channel_id);
    ActionResult output_remove_channel(uint32_t output_id, uint32_t channel_id);
    void set_output_volume(uint32_t output_id, uint32_t volume_pct);
    ActionResult toggle_output_mute(uint32_t output_id);

    void set_input_volume(uint32_t input_id, uint32_t volume_pct);
    ActionResult toggle_input_mute(uint32_t input_id);

    ActionResult rescan_devices();
    void set_network_latency_ms(uint32_t ms);

    VirtualCableInfo vcable_primary_action();
    VirtualCableInfo vcable_state();
    ActionResult toggle_block_direct_audio();

    ActionResult channel_stream_start(uint32_t channel_id, rust::Str ip, uint16_t port);
    ActionResult channel_stream_stop(uint32_t channel_id, rust::Str ip, uint16_t port);

    ActionResult graph_connect_ports(rust::Str from_kind, int32_t from_id,
                                     rust::Str to_kind, int32_t to_id);
    ActionResult graph_disconnect(rust::Str remove_kind, uint32_t a, uint32_t b);

    void save_config(rust::Str view_mode, rust::Slice<const GraphPosition> graph_positions);

private:
    enum class SourceKind { Physical, Application, Network };

    struct SourceCandidate {
        SourceKind kind = SourceKind::Physical;
        audio::DeviceInfo device;
        audio::AppInfo app;
        uint32_t network_device_id = 0;
        std::string display_name;
    };

    struct ChannelSend {
        std::shared_ptr<net::NetworkSender> sender;
        std::string target_name;
        std::string ip;
        uint16_t port = 0;
        std::string last_reported_state;
    };

    void refresh_sources_cache();
    void refresh_channel_tap(uint32_t channel_id);
    void cleanup_unused_input(uint32_t input_id);
    bool channel_has_vcable_and_app_overlap(uint32_t channel_id);
    uint32_t start_capture(const SourceCandidate& cand);
    uint32_t find_existing_input_id(
        const SourceCandidate& cand,
        const std::vector<audio::AudioEngine::InputSnapshot>& inputs) const;
    uint32_t resolve_input_id(int32_t id);
    std::string next_channel_name();
    void compute_channel_send_aggregate(uint32_t channel_id, std::string& state_out, uint32_t& count_out);
    rust::Vec<ReceiverItem> make_receiver_items(uint32_t channel_id);

    audio::AudioEngine engine_;
    net::ReceiverScanner receiver_scanner_;
    std::vector<net::ReceiverInfo> known_receivers_;
    std::unordered_map<uint32_t, std::vector<ChannelSend>> channel_senders_;
    std::vector<SourceCandidate> all_sources_;
    std::unordered_map<uint32_t, std::vector<SourceCandidate>> channel_candidates_;
    std::unordered_map<int32_t, SourceCandidate> pending_sources_;
    bool initialized_ = false;
    bool shut_down_ = false;
};

std::unique_ptr<AudioBackend> create_backend();

} // namespace bridge
