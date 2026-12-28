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

// The desktop increments a uint32_t and skips zero on wrap. Reject the
// ambiguous half-range as well as delayed responses from before the wrap.
inline bool newer(uint32_t sequence, uint32_t prior) {
    const uint32_t distance = sequence - prior;
    return sequence && distance && distance < (uint32_t{1} << 31);
}

inline bool recoverable(const ActiveProfile &a) {
    using Result = SzpontSession::Activation;
    return a.known == 1 && (a.result == Result::Rejected || a.result == Result::Restored);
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
    std::string account;
    uint64_t owner_epoch;

    bool matches(const session_update_t &file) const {
        return fields && recoverable(source) && source.valid() && file.base.filesystem &&
               session_same_version(&directory, &file.parent) && source.matches(file.parent, file.base);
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
    if (fields & SESSION_DPMS) to.dpms_minutes = from.dpms_minutes;
}

class Desktop {
    std::optional<ActiveProfile> last_;
    Window owner_{};
    uint64_t epoch_{}, report_epoch_{};
    bool retry_pending_{};
    const uid_t uid_{geteuid()};
    const std::string home_{environment("HOME")}, session_{environment(SzpontSession::activation_env)};

    static const char *environment(const char *name) {
        auto value = getenv(name);
        return value ? value : "";
    }

    void observe(Window owner) {
        if (owner_ == owner) return;
        owner_ = owner;
        ++epoch_;
        retry_pending_ = false;
    }
public:
    uint64_t epoch() const { return epoch_; }
    bool awaiting_retry() const { return retry_pending_; }

    bool same_account() const {
        return uid_ == geteuid() && uid_ == getuid() && !home_.empty() && home_ == environment("HOME") &&
               !session_.empty() && session_ == environment(SzpontSession::activation_env);
    }

    // For diagnostic labels only. Never substitute this for a property read.
    std::optional<ActiveProfile> remembered(const file_version_t &parent) const {
        if (last_ && report_epoch_ == epoch_ && same_account() && last_->valid() &&
            session_same_object(&last_->parent, &parent)) return last_;
        return {};
    }

    std::optional<ActiveProfile> read(const file_version_t &parent) {
        auto &backend = Backend::instance();
        auto *d = backend.display();
        Atom atom = XInternAtom(d, SzpontSession::activation_atom, False), type{};
        observe(XGetSelectionOwner(d, atom));
        if (!owner_ || !same_account()) return {};
        int format{};
        unsigned long n{}, tail{};
        unsigned char *data{};
        ActiveProfile a{};
        bool ok = XGetWindowProperty(d, backend.root_window(), atom, 0, (sizeof(a) + 3) / 4, False, atom,
                                     &type, &format, &n, &tail, &data) == Success &&
                  type == atom && format == 8 && n == sizeof(a) && !tail && data;
        if (ok) memcpy(&a, data, sizeof(a));
        if (data) XFree(data);
        const auto before = owner_;
        observe(XGetSelectionOwner(d, atom));
        if (!ok || before != owner_ || a.owner != owner_ || !session_same_object(&parent, &a.parent) || !a.valid()) return {};
        if (last_ && same_desktop(a, *last_) && !newer(a.sequence, last_->sequence)) {
            // The root property can outlive its selection owner. Even an
            // identical property cannot revalidate a recycled owner XID.
            if (report_epoch_ != epoch_ || !same_report(a, *last_)) return {};
            return a;
        }
        retry_pending_ = false;
        report_epoch_ = epoch_;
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
        // The same attempted version is expected on retry. Keep the old
        // response diagnostic-only even if the UI's wait timer expires.
        retry_pending_ = true;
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
