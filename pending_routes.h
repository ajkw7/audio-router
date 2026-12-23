#pragma once

#include "config_store.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace config {

    // Saved routes whose device, app or LAN sender is not available yet. They are attached when
    // it appears, and written back to the config until then.
    struct PendingRoutes {
        struct ChannelRoutes {
            std::vector<SavedChannelInput> inputs;
            std::vector<std::string> outputs;
        };

        // Engine operations. Ids are 0 when the thing is not available.
        struct Host {
            std::function<uint32_t(const std::string& name)> find_output;
            std::function<void(uint32_t output_id, const SavedOutput&)> apply_output;
            std::function<bool(uint32_t channel_id, uint32_t output_id)> connect_output;
            std::function<uint32_t(const std::string& kind, const std::string& name,
                uint32_t network_id)> find_or_open_input;
            std::function<void(uint32_t input_id, const SavedInput&)> apply_input;
            std::function<bool(uint32_t channel_id, uint32_t input_id, const SavedChannelInput&)>
                connect_input;
        };

        std::vector<SavedOutput> outputs;
        std::vector<SavedInput> inputs;
        std::unordered_map<uint32_t, ChannelRoutes> channels;

        bool Empty() const {
            return outputs.empty() && inputs.empty() &&
                std::all_of(channels.begin(), channels.end(), [](const auto& entry) {
                    return entry.second.inputs.empty() && entry.second.outputs.empty();
                });
        }

        template <class A, class B>
        static bool SameInput(const A& a, const B& b) {
            if (a.kind != b.kind) return false;
            return a.kind == "network" ? a.network_id == b.network_id : a.name == b.name;
        }

        // Attaches everything that is available now. Returns true if anything was attached.
        bool Attach(const Host& host) {
            bool attached = false;

            std::erase_if(outputs, [&](const SavedOutput& o) {
                uint32_t id = host.find_output(o.device_name);
                if (id == 0) return false;
                host.apply_output(id, o);
                return attached = true;
            });

            // Opening a device can be slow, so try each one only once per pass.
            std::vector<std::pair<SavedInput, uint32_t>> tried;
            auto open_input = [&](const std::string& kind, const std::string& name, uint32_t network_id) {
                SavedInput key{ kind, name, 1.0f, false, network_id };
                for (const auto& [input, id] : tried) {
                    if (SameInput(input, key)) return id;
                }
                uint32_t id = host.find_or_open_input(kind, name, network_id);
                tried.emplace_back(std::move(key), id);
                return id;
            };

            std::erase_if(inputs, [&](const SavedInput& in) {
                uint32_t id = open_input(in.kind, in.name, in.network_id);
                if (id == 0) return false;
                host.apply_input(id, in);
                return attached = true;
            });

            for (auto& [channel_id, routes] : channels) {
                const uint32_t cid = channel_id;
                std::erase_if(routes.inputs, [&](const SavedChannelInput& ci) {
                    uint32_t id = open_input(ci.kind, ci.name, ci.network_id);
                    if (id == 0 || !host.connect_input(cid, id, ci)) return false;
                    return attached = true;
                });
                std::erase_if(routes.outputs, [&](const std::string& name) {
                    uint32_t id = host.find_output(name);
                    if (id == 0 || !host.connect_output(cid, id)) return false;
                    return attached = true;
                });
            }
            return attached;
        }

        // Forgets a deleted channel, and the absent inputs that only it used.
        void RemoveChannel(uint32_t channel_id) {
            auto it = channels.find(channel_id);
            if (it == channels.end()) return;
            const auto removed = std::move(it->second.inputs);
            channels.erase(it);
            for (const auto& ci : removed) ForgetUnusedInput(ci);
        }

        // Forgets one route of a channel. Returns false if it is no longer pending.
        bool RemoveInputRoute(uint32_t channel_id, const SavedChannelInput& route) {
            auto it = channels.find(channel_id);
            if (it == channels.end()) return false;
            const SavedChannelInput removed = route; // may be an element of the list
            if (std::erase_if(it->second.inputs,
                [&](const SavedChannelInput& ci) { return SameInput(ci, removed); }) == 0) return false;
            ForgetUnusedInput(removed);
            return true;
        }
        bool RemoveOutputRoute(uint32_t channel_id, const std::string& device_name) {
            auto it = channels.find(channel_id);
            if (it == channels.end()) return false;
            const std::string removed = device_name;
            return std::erase(it->second.outputs, removed) != 0;
        }

        // Adds the pending entries to a config built from the running engine. channel_ids[i] is the
        // engine id of cfg->channels[i].
        void MergeInto(AppConfig* cfg, const std::vector<uint32_t>& channel_ids) const {
            for (const auto& o : outputs) {
                if (std::none_of(cfg->outputs.begin(), cfg->outputs.end(),
                    [&](const SavedOutput& live) { return live.device_name == o.device_name; })) {
                    cfg->outputs.push_back(o);
                }
            }
            for (const auto& in : inputs) {
                if (std::none_of(cfg->inputs.begin(), cfg->inputs.end(),
                    [&](const SavedInput& live) { return SameInput(live, in); })) {
                    cfg->inputs.push_back(in);
                }
            }
            for (size_t i = 0; i < cfg->channels.size() && i < channel_ids.size(); ++i) {
                auto it = channels.find(channel_ids[i]);
                if (it == channels.end()) continue;
                auto& ch = cfg->channels[i];
                for (const auto& ci : it->second.inputs) {
                    if (std::none_of(ch.inputs.begin(), ch.inputs.end(),
                        [&](const SavedChannelInput& live) { return SameInput(live, ci); })) {
                        ch.inputs.push_back(ci);
                    }
                }
                for (const auto& name : it->second.outputs) {
                    if (std::find(ch.outputs.begin(), ch.outputs.end(), name) == ch.outputs.end()) {
                        ch.outputs.push_back(name);
                    }
                }
            }
        }

    private:
        void ForgetUnusedInput(const SavedChannelInput& ci) {
            bool still_used = std::any_of(channels.begin(), channels.end(), [&](const auto& entry) {
                const auto& ins = entry.second.inputs;
                return std::any_of(ins.begin(), ins.end(),
                    [&](const SavedChannelInput& other) { return SameInput(other, ci); });
            });
            if (!still_used) {
                std::erase_if(inputs, [&](const SavedInput& in) { return SameInput(in, ci); });
            }
        }
    };

}
