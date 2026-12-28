#pragma once

#include <SzpontSession/active_profile.h>
#include <SzpontUI/Platform/X11Backend.hpp>

namespace SzpontDesktop {

// Local LP64 X11 records. A request identifies the reviewed state; neither
// mode timings nor a path to write are ever taken from the client.
struct DisplayRecoveryStatus {
    static constexpr const char *name = "_SZPONT_DISPLAY_RECOVERY_V1";
    static constexpr const char *confirm = "_SZPONT_CONFIRM_LAYOUT_V1";
    uint32_t protocol{1}, uid{}, owner{}, sequence{};
    uint64_t session{}, layout{};
    uint32_t safe{}, busy{};

    static uint64_t fingerprint(const std::vector<SzpontUI::DisplayMode> &modes) {
        uint64_t hash = 14695981039346656037ULL;
        auto mix = [&](uint64_t n) { hash = (hash ^ n) * 1099511628211ULL; };
        auto text = [&](const std::string &s) {
            mix(s.size());
            for (unsigned char c : s) mix(c);
        };
        bool active = false;
        for (const auto &m : modes) {
            if (m.topology_id.empty() || m.topology_id != modes.front().topology_id) return 0;
            active |= m.current;
            text(m.topology_id); text(m.monitor_id); text(m.key);
            mix(m.output); mix(m.crtc); mix(m.mode); mix(m.config_time); mix(m.current);
            mix(m.origin.x); mix(m.origin.y); mix(m.rotation);
            mix(m.framebuffer.width); mix(m.framebuffer.height);
            mix(m.outputs.size());
            for (auto output : m.outputs) mix(output);
        }
        return active ? hash : 0;
    }

    template<class T>
    static bool read(Display *d, XID window, Atom atom, T &record) {
        Atom type{};
        int format{};
        unsigned long count{}, rest{};
        unsigned char *bytes = nullptr;
        bool ok = XGetWindowProperty(d, window, atom, 0, (sizeof(T) + 3) / 4, False, atom,
                                     &type, &format, &count, &rest, &bytes) == Success &&
                  type == atom && format == 8 && count == sizeof(T) && !rest && bytes;
        if (ok) memcpy(&record, bytes, sizeof(T));
        if (bytes) XFree(bytes);
        return ok;
    }

    bool current(SzpontUI::X11Backend &backend) const {
        auto *d = backend.display();
        auto expected = getenv(SzpontSession::activation_env);
        return protocol == 1 && owner && sequence && session && safe <= 1 && busy <= 1 &&
               uid == geteuid() && !session_system_only() && expected && std::to_string(session) == expected &&
               XGetSelectionOwner(d, XInternAtom(d, SzpontSession::activation_atom, False)) == owner;
    }
};

struct LayoutApproval {
    DisplayRecoveryStatus reviewed;
    file_version_t directory{}, profile{};
    uint32_t serial{};
};

} // namespace SzpontDesktop
