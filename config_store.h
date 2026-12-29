#pragma once

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace config {

    // Written to every config file. Files without a version predate it and load as version 1.
    constexpr uint32_t kConfigVersion = 1;

    // Volumes are saved as gains, 1.0 for 100%. Older versions stop at 1.0 and load more as 1.0.
    constexpr float kMaxVolume = 2.0f;

    struct SavedOutput {
        std::string device_name;
        float volume = 1.0f;
        bool muted = false;
    };

    struct SavedInput {
        std::string kind; // "physical" | "app" | "network"
        std::string name;
        float volume = 1.0f;
        bool muted = false;
        uint32_t network_id = 0; // sender's persistent id, "network" only
    };

    struct SavedChannelInput {
        std::string kind;
        std::string name;
        float volume = 1.0f;
        bool muted = false;
        uint32_t network_id = 0;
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
        // Which of AppConfig::channels each name above means, as two channels can have the same name.
        // Empty in files from older versions.
        std::vector<uint32_t> channel_source_indexes;
        std::vector<std::string> outputs;
        std::vector<SavedStream> streams;
        uint32_t sender_id = 0; // id this channel streams under; receivers recognise it
        uint64_t last_signed_us = 0; // time that its last signed packet carried, or a little later
    };

    struct SavedGraphPos {
        float x = 0.0f;
        float y = 0.0f;
    };

    struct AppConfig {
        uint32_t network_latency_ms = 30;
        std::string view_mode = "cards";
        bool block_direct_audio = false;
        std::string lan_key; // as typed; empty if LAN audio is not signed
        std::vector<SavedOutput> outputs;
        std::vector<SavedInput> inputs;
        std::vector<SavedChannel> channels;
        std::unordered_map<std::string, SavedGraphPos> graph_positions;
    };

    std::string DefaultConfigPath();
    std::string SerializeConfigJson(const AppConfig& cfg);
    bool ParseConfigJson(const std::string& json, AppConfig* out);
    // The indexes in `channels` of the sources of each channel. Falls back to the name, where the last
    // other channel with it counts.
    std::vector<std::vector<size_t>> ResolveChannelSources(const std::vector<SavedChannel>& channels);
    // Patchbay positions of channels have keys like "channel:3". While AudioRouter runs that is the id
    // of the channel, in the file its place in AppConfig::channels from 1, because ids are given out
    // anew in each run. `channel_ids` has the id at each place, or 0. These return the key for the
    // other side: empty if the channel is gone, unchanged for keys of anything else.
    std::string PositionKeyForFile(const std::string& key, const std::vector<uint32_t>& channel_ids);
    std::string PositionKeyFromFile(const std::string& key, const std::vector<uint32_t>& channel_ids);
    bool SaveConfigToFile(const std::string& path, const AppConfig& cfg);
    bool LoadConfigFromFile(const std::string& path, AppConfig* out);

    enum class LoadStatus {
        Loaded,
        Missing,
        Corrupt,      // renamed to backup_path
        NewerVersion, // known fields loaded, original copied to backup_path
        Unreadable,
    };
    struct LoadResult {
        LoadStatus status = LoadStatus::Missing;
        std::string backup_path;
        // False if saving would destroy a file that could not be read or backed up.
        bool safe_to_save = true;
    };
    LoadResult LoadConfigWithBackup(const std::string& path, AppConfig* out);

    // -------------------------------------------------------------------------
    // Router-Only Mode state, kept on disk so a crash can be undone
    // -------------------------------------------------------------------------

    struct MutedSession {
        std::string endpoint;
        std::string instance; // this run of the app
        std::string session;  // the app across runs; Windows remembers its mute by this
    };

    struct RouterState {
        uint32_t owner_pid = 0;
        std::string previous_default_device;
        // Empty in files from before this was kept apart; previous_default_device then covers it too.
        std::string previous_communications_device;
        std::vector<MutedSession> muted_sessions;

        bool Empty() const {
            return previous_default_device.empty() && previous_communications_device.empty() &&
                muted_sessions.empty();
        }
    };

    std::string DefaultRouterStatePath();
    std::string SerializeRouterStateJson(const RouterState& state);
    bool ParseRouterStateJson(const std::string& json, RouterState* out);

    // Picks the live sessions that were muted by us and removes them from `saved`. Entries whose
    // app is not running stay in `saved`. A session matches by instance, or by app if the muted
    // instance is gone.
    std::vector<size_t> TakeSessionsToUnmute(std::vector<MutedSession>& saved,
        const std::vector<MutedSession>& live);

    // Holds the RouterState and writes each change to disk before the change is made to Windows.
    // Without a path it only keeps the state in memory.
    class RouterStateJournal {
    public:
        void Open(const std::string& path);
        void SetReadOnly() { std::lock_guard<std::mutex> lock(mutex_); read_only_ = true; }
        bool ReadOnly() const { std::lock_guard<std::mutex> lock(mutex_); return read_only_; }
        void SetOwnerPid(uint32_t pid) { std::lock_guard<std::mutex> lock(mutex_); owner_pid_ = pid; }

        RouterState Get() const { std::lock_guard<std::mutex> lock(mutex_); return state_; }
        // Returns false, leaving the state unchanged, if it could not be written.
        bool Update(const std::function<void(RouterState&)>& change);

    private:
        mutable std::mutex mutex_;
        std::string path_;
        uint32_t owner_pid_ = 0;
        bool read_only_ = false;
        RouterState state_;
    };

    // -------------------------------------------------------------------------
    // One running copy per settings folder
    // -------------------------------------------------------------------------

    std::string DefaultInstanceLockPath();

    // Two running copies would overwrite each other's settings. The operating system drops the lock
    // when the process ends in any way, so the file that a crash leaves behind blocks nothing.
    class InstanceLock {
    public:
        enum class Result { Acquired, HeldByOther, Unavailable };

        InstanceLock() = default;
        ~InstanceLock() { Release(); }
        InstanceLock(const InstanceLock&) = delete;
        InstanceLock& operator=(const InstanceLock&) = delete;

        Result Acquire(const std::string& path);
        void Release();

    private:
        intptr_t handle_ = -1;
    };

}
