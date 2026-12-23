#pragma once

#include "config_store.h"

#include <functional>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace audio {

    // Moves the default playback devices to the virtual cable and back. Calls are the
    // device ("Main", for the console and multimedia roles) and the communications device, which
    // Windows lets the user choose separately. Where there is only one default, `get` returns ""
    // for Communications and `set` does nothing and returns true.
    struct DefaultDevices {
        enum class Role { Main, Communications };

        std::function<std::string(Role)> get;
        std::function<bool(Role, const std::string& device_id)> set;

        // Writes the current devices to the journal first. If this fails, whatever changed is undone.
        bool SwitchTo(const std::string& cable_id, config::RouterStateJournal& journal) const {
            const config::RouterState left = journal.Get();
            auto previous = [&](Role role, const std::string& unrestored) {
                std::string current = get(role);
                // Still on the cable from a run whose default device could not be restored.
                return !unrestored.empty() && current == cable_id ? unrestored : current;
            };
            const std::string main = previous(Role::Main, left.previous_default_device);
            std::string communications = previous(Role::Communications, SavedCommunications(left));
            if (communications.empty()) communications = main;
            if (!journal.Update([&](config::RouterState& st) {
                    st.previous_default_device = main;
                    st.previous_communications_device = communications;
                })) {
                std::cerr << "[audio] could not save the previous default devices\n";
                return false;
            }
            const bool main_ok = set(Role::Main, cable_id);
            const bool communications_ok = set(Role::Communications, cable_id);
            if (main_ok && communications_ok) return true;
            Restore(journal);
            return false;
        }

        // Restores the devices in the journal. Any that fail stay there for the next start. With
        // `is_cable`, a role that is no longer on the cable is left alone, because the user has
        // picked another device. Returns true if a device was changed.
        bool Restore(config::RouterStateJournal& journal,
            const std::function<bool(const std::string& device_id)>& is_cable = {}) const {
            const config::RouterState left = journal.Get();
            const std::string communications = SavedCommunications(left);
            bool changed = false;
            auto restore = [&](Role role, const std::string& device) {
                if (device.empty() || (is_cable && !is_cable(get(role)))) return true;
                if (!set(role, device)) return false;
                return changed = true;
            };
            const bool main_done = restore(Role::Main, left.previous_default_device);
            const bool communications_done = restore(Role::Communications, communications);
            if (!left.previous_default_device.empty() || !communications.empty()) {
                journal.Update([&](config::RouterState& st) {
                    if (main_done) st.previous_default_device.clear();
                    st.previous_communications_device = communications_done ? "" : communications;
                });
            }
            return changed;
        }

    private:
        // Files from before the roles were kept apart have one device for all of them.
        static std::string SavedCommunications(const config::RouterState& st) {
            return st.previous_communications_device.empty()
                ? st.previous_default_device : st.previous_communications_device;
        }
    };

    // Finds the null sinks named `sink` in the output of "pactl list short modules".
    inline std::vector<std::string> CableModuleIndexes(const std::string& modules, const std::string& sink) {
        std::vector<std::string> indexes;
        std::istringstream lines(modules);
        for (std::string line; std::getline(lines, line);) {
            std::istringstream fields(line);
            std::string index, module, arg;
            fields >> index >> module;
            if (module != "module-null-sink" || index.find_first_not_of("0123456789") != std::string::npos) continue;
            while (fields >> arg) {
                if (arg == "sink_name=" + sink) indexes.push_back(index);
            }
        }
        return indexes;
    }

}
