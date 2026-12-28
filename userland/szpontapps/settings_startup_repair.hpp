#pragma once

#include "AutostartSchedule.hpp"
#include "XdgApp.hpp"
#include <SzpontSession/settings_recovery.h>

namespace SzpontDesktop {

struct StartupRepair {
    using Entry = XdgRegistry::AutostartEntry;
    static constexpr auto option = "--startup-entry";
    std::string id, reason, snapshot;

    // Pass the filename as a single argv element. Strip exactly one suffix:
    // foo.desktop.desktop and foo.desktop are distinct XDG entries.
    bool parse(int argc, char **argv) {
        if (argc != 3 && argc != 5) return false;
        std::string_view name(argv[2]);
        if (name.size() <= 8 || name.substr(name.size() - 8) != ".desktop") return false;
        name.remove_suffix(8);
        if (!AutostartProfile::valid_id(name)) return false;
        id = name;
        if (argc == 5) {
            reason = argv[3];
            snapshot = argv[4];
            if (reason.size() > 256 || snapshot.size() > 20 || snapshot.find_first_not_of("0123456789") != std::string::npos)
                return false;
            for (unsigned char c : reason) if (c < 32 || c == 127) return false;
        }
        return true;
    }

    // Advisory only: commands never cross the process boundary. Settings
    // obtains the actual write tokens from its own account catalog.
    static std::string signature(const Entry &entry) {
        std::string data;
        for (const auto *app : {&entry.app, &entry.system}) {
            for (const auto *field : {&app->id, &app->desktop_file, &app->exec, &app->try_exec, &app->path})
                data += *field + '\0';
            data += char(app->terminal);
            data += char(app->hidden);
        }
        data += entry.skip_reason + '\0' + entry.schedule.encode() + '\0' + entry.default_schedule.encode();
        data += char(entry.editable);
        data += char(entry.default_enabled);
        return std::to_string(settings_hash(data.data(), data.size()));
    }
};

} // namespace SzpontDesktop
