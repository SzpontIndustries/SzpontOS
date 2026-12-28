#pragma once

#include <SzpontSession/session_settings.h>
#include <array>
#include <string>

namespace SzpontSession {
// The chooser returns a bounded exit status. Only the native desktop consumes
// the corresponding argument; descendants must follow the live X11 snapshot.
struct SessionOverride {
    static constexpr int first = 64;
    static constexpr std::array<const char *, 3> languages{"en_US.UTF-8", "pl_PL.UTF-8", "C.UTF-8"};
    static constexpr std::array<const char *, 2> layouts{"us", "pl"};
    static constexpr int count = languages.size() * layouts.size();
    static constexpr char prefix[] = "--session-region=";

    const char *language{}, *layout{};

    static SessionOverride decode(int status) {
        if (status < first || status >= first + count) return {};
        size_t i = status - first;
        return {languages[i / layouts.size()], layouts[i % layouts.size()]};
    }

    explicit operator bool() const { return language && layout; }

    std::string argument() const { return std::string(prefix) + language + "," + layout; }

    static SessionOverride parse(const char *argument) {
        for (int i = first; i < first + count; ++i) {
            auto pair = decode(i);
            if (pair.argument() == argument) return pair;
        }
        return {};
    }

    session_settings_t effective(session_settings_t saved) const {
        if (*this) {
            session_setting(&saved, "LANG", language);
            session_setting(&saved, "XKB_DEFAULT_LAYOUT", layout);
        }
        return saved;
    }

    // System-only and non-desktop clients have no active-profile selection.
    bool export_fixed() const {
        return *this && !setenv(SESSION_LANG_ENV, language, 1) && !setenv(SESSION_LAYOUT_ENV, layout, 1);
    }
};
} // namespace SzpontSession
