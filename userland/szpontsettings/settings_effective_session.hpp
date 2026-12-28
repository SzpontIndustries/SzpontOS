#pragma once

#include <SzpontSession/SettingsJournal.hpp>
#include <SzpontUI/Platform/X11Backend.hpp>
#include <SzpontSession/active_profile.h>
#include <optional>

namespace EffectiveSession {
using Backend = SzpontUI::X11Backend;
using Controls = Backend::InputControls;
using SzpontSession::ActiveProfile;

inline bool same_desktop(const ActiveProfile &a, const ActiveProfile &b) {
    return a.owner == b.owner && a.session == b.session && a.uid == b.uid;
}

inline bool same_report(const ActiveProfile &a, const ActiveProfile &b) {
    return same_desktop(a, b) && a.sequence == b.sequence && a.result == b.result && a.known == b.known &&
           session_same_version(&a.parent, &b.parent) && session_same_version(&a.attempted, &b.attempted) &&
           session_same_version(&a.active, &b.active) && (!a.known || !session_difference(&a.values, &b.values));
}

// The desktop reports the directory at activation time. Freeze its current
// revision separately: unrelated account writes can advance it before review.
struct Recovery {
    ActiveProfile source;
    file_version_t directory;
    unsigned fields;

    bool matches(const session_update_t &file) const {
        return session_same_version(&directory, &file.parent) && source.matches(file.parent, file.base);
    }
};

inline void copy_fields(session_settings_t &to, const session_settings_t &from, unsigned fields) {
    if (fields & SESSION_LANG) strcpy(to.lang, from.lang);
    if (fields & SESSION_ZONE) strcpy(to.zone, from.zone);
    if (fields & SESSION_LAYOUT) strcpy(to.layout, from.layout);
    if (fields & SESSION_REPEAT) to.input.repeat = from.input.repeat;
    if (fields & SESSION_DELAY) to.input.delay_ms = from.input.delay_ms;
    if (fields & SESSION_RATE) to.input.rate_hz = from.input.rate_hz;
    if (fields & SESSION_ACCEL) to.input.acceleration = from.input.acceleration;
    if (fields & SESSION_THRESHOLD) to.input.threshold = from.input.threshold;
}

class Desktop {
    std::optional<ActiveProfile> last_;
public:
    std::optional<ActiveProfile> read(const file_version_t &parent) {
        auto &backend = Backend::instance();
        auto *d = backend.display();
        Atom atom = XInternAtom(d, SzpontSession::activation_atom, False), type{};
        int format{};
        unsigned long n{}, tail{};
        unsigned char *data{};
        ActiveProfile a{};
        bool ok = XGetWindowProperty(d, backend.root_window(), atom, 0, (sizeof(a) + 3) / 4, False, atom,
                                     &type, &format, &n, &tail, &data) == Success &&
                  type == atom && format == 8 && n == sizeof(a) && !tail && data;
        if (ok) memcpy(&a, data, sizeof(a));
        if (data) XFree(data);
        auto owner = XGetSelectionOwner(d, atom);
        // A cached report is a sequence guard, never evidence of current state.
        if (!ok || a.owner != owner || !session_same_object(&parent, &a.parent) || !a.valid()) return {};
        if (last_ && same_desktop(a, *last_) && a.sequence <= last_->sequence && !same_report(a, *last_)) return {};
        last_ = a;
        return last_;
    }

    bool current(const ActiveProfile &expected) {
        auto now = read(expected.parent);
        return now && same_report(*now, expected);
    }

    bool retry(const ActiveProfile &a) {
        auto &backend = Backend::instance();
        auto *d = backend.display();
        XEvent event{};
        auto &msg = event.xclient;
        msg.type = ClientMessage;
        msg.window = backend.root_window();
        msg.message_type = XInternAtom(d, SzpontSession::retry_atom, False);
        msg.format = 32;
        msg.data.l[0] = uint32_t(a.session);
        msg.data.l[1] = a.session >> 32;
        msg.data.l[2] = a.uid;
        msg.data.l[3] = a.owner;
        msg.data.l[4] = a.sequence;
        if (!XSendEvent(d, msg.window, False, SubstructureRedirectMask, &event)) return false;
        XFlush(d);
        return true;
    }
};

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
