#pragma once

#include <SzpontSession/session_settings.h>
#include <array>
#include <string>

namespace SzpontSession {
// The chooser pipe and native desktop use the same validated record.
// Descendants of the desktop follow the live X11 snapshot instead.
struct SessionOverride {
    static constexpr std::array<const char *, 3> languages{"en_US.UTF-8", "pl_PL.UTF-8", "C.UTF-8"};
    static constexpr std::array<const char *, 2> layouts{"us", "pl"};
    static constexpr char prefix[] = "--session-region=";

    const char *language{}, *layout{};

    std::string zone; // Omitted for the account's own time zone.

    explicit operator bool() const { return language && layout; }

    std::string argument() const {
        auto value = std::string(prefix) + language + "," + layout;
        if (!zone.empty()) value += "," + zone;
        return value;
    }

    static SessionOverride parse(const char *argument) {
        for (auto lang : languages) for (auto keys : layouts) {
            SessionOverride result{lang, keys, {}};
            auto pair = result.argument();
            if (strncmp(argument, pair.c_str(), pair.size())) continue;
            auto tail = argument + pair.size();
            if (!*tail) return result;
            if (*tail != ',' || !zone_available("", tail + 1)) return {};
            result.zone = tail + 1;
            return result;
        }
        return {};
    }

    session_settings_t effective(session_settings_t saved) const {
        if (*this) {
            session_setting(&saved, "LANG", language);
            session_setting(&saved, "XKB_DEFAULT_LAYOUT", layout);
            if (!zone.empty()) session_setting(&saved, "TZ", zone.c_str());
        }
        return saved;
    }

    // System-only and non-desktop clients have no active-profile selection.
    bool export_fixed() const {
        return *this && !setenv(SESSION_LANG_ENV, language, 1) && !setenv(SESSION_LAYOUT_ENV, layout, 1) &&
               (zone.empty() ? !unsetenv(SESSION_ZONE_ENV) : !setenv(SESSION_ZONE_ENV, zone.c_str(), 1));
    }
};
} // namespace SzpontSession
