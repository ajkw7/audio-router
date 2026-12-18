#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace config {

    struct SavedOutput {
        std::string device_name;
        float volume = 1.0f;
        bool muted = false;
    };

    struct SavedInput {
        std::string kind; // "physical" | "app"
        std::string name;
        float volume = 1.0f;
        bool muted = false;
    };

    struct SavedChannelInput {
        std::string kind;
        std::string name;
        float volume = 1.0f;
        bool muted = false;
    };

    struct SavedStream {
        std::string target_name;
        std::string ip;
        uint16_t port = 47991;
    };

    struct SavedChannel {
        std::string name;
        float volume = 1.0f;
        bool muted = false;
        std::vector<SavedChannelInput> inputs;
        std::vector<std::string> channel_sources;
        std::vector<std::string> outputs;
        std::vector<SavedStream> streams;
    };

    struct SavedGraphPos {
        float x = 0.0f;
        float y = 0.0f;
    };

    struct AppConfig {
        uint32_t network_latency_ms = 30;
        std::string view_mode = "cards";
        bool block_direct_audio = false;
        std::vector<SavedOutput> outputs;
        std::vector<SavedInput> inputs;
        std::vector<SavedChannel> channels;
        std::unordered_map<std::string, SavedGraphPos> graph_positions;
    };

    std::string DefaultConfigPath();
    std::string SerializeConfigJson(const AppConfig& cfg);
    bool ParseConfigJson(const std::string& json, AppConfig* out);
    bool SaveConfigToFile(const std::string& path, const AppConfig& cfg);
    bool LoadConfigFromFile(const std::string& path, AppConfig* out);

}
