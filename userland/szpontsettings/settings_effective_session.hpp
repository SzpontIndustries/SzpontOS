#pragma once

#include <SzpontSession/SettingsJournal.hpp>
#include <SzpontUI/Platform/X11Backend.hpp>

namespace EffectiveSession {
using Backend = SzpontUI::X11Backend;
using Controls = Backend::InputControls;

inline bool same_repeat(const Controls &a, const Controls &b) {
    return a.repeat == b.repeat && a.delay_ms == b.delay_ms && a.interval_ms == b.interval_ms;
}

struct Keyboard {
    std::string layout;
    Controls controls{};

    bool read() {
        auto &backend = Backend::instance();
        layout = backend.keyboard_layout();
        return backend.input_controls(controls) && !layout.empty();
    }

    bool matches() const {
        Keyboard now;
        return now.read() && layout == now.layout && same_repeat(controls, now.controls) &&
               controls.numerator == now.controls.numerator && controls.denominator == now.controls.denominator &&
               controls.threshold == now.controls.threshold;
    }

    bool install() const {
        auto &backend = Backend::instance();
        // Loading a map can reset repeat, even for a layout-only change.
        if (backend.keyboard_layout() != layout && !backend.set_keyboard_layout(layout)) return false;
        return backend.set_input_controls(controls) && matches();
    }
};

// Keep the same lock order as the save worker. No locks survive a user prompt.
struct Profile {
    SzpontSession::SettingsJournal journal;
    session_update_t file{};
    session_settings_t values{};
    int fd{-1};

    ~Profile() { if (fd >= 0) close(fd); }
    bool read(const std::string &directory, const std::string &defaults, bool exclusive) {
        if (!journal.begin(false, directory, defaults) || journal.notice) return false;
        auto home = getenv("HOME");
        fd = session_lock_profile(home, exclusive ? LOCK_EX : LOCK_SH);
        values = session_settings(0);
        return fd >= 0 && !session_begin_profile(home, fd, &file, &values) && session_matches(&file, &file.base);
    }
};
} // namespace EffectiveSession
