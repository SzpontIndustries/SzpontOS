#pragma once

#include "XdgApp.hpp"
#include <SzpontUI/Theme/ProfileIO.hpp>
#include <SzpontSession/session_settings.h>
#include <X11/keysym.h>
#include <algorithm>
#include <array>
#include <strings.h>
#include <unistd.h>

namespace SzpontDesktop::Shortcuts {

enum class Action { Next, Previous, Close, Move, Resize, Minimize, Menu, Documents, Logout, Desktop, ToggleAbove,
                    Direction, Corner, Workspace, Send, Launch };
struct Definition {
    const char *id, *label, *initial;
    Action action;
    unsigned index{};
};
inline constexpr Definition definitions[] = {
    {"next", "Next window", "Alt+Tab", Action::Next},
    {"previous", "Previous window", "Alt+Shift+Tab", Action::Previous},
    {"close", "Close window", "Alt+F4", Action::Close},
    {"close-alt", "Close window (alternate)", "Alt+W", Action::Close},
    {"move", "Move window", "Alt+F7", Action::Move},
    {"resize", "Resize window", "Alt+F8", Action::Resize},
    {"minimize", "Minimize window", "Alt+M", Action::Minimize},
    {"menu", "Applications", "Alt+F1", Action::Menu},
    {"menu-alt", "Applications (alternate)", "Alt+Space", Action::Menu},
    {"documents", "Open documents", "Super+O", Action::Documents},
    {"logout", "Session menu", "Alt+Q", Action::Logout},
    {"desktop", "Show desktop", "Super+D", Action::Desktop},
    {"above", "Always on top", "Super+T", Action::ToggleAbove},
    {"left", "Tile left", "Super+Left", Action::Direction, 0},
    {"up", "Tile up / maximize", "Super+Up", Action::Direction, 1},
    {"right", "Tile right", "Super+Right", Action::Direction, 2},
    {"down", "Tile down / restore", "Super+Down", Action::Direction, 3},
    {"nw", "Top left", "Super+Home", Action::Corner, 0},
    {"ne", "Top right", "Super+PageUp", Action::Corner, 1},
    {"sw", "Bottom left", "Super+End", Action::Corner, 2},
    {"se", "Bottom right", "Super+PageDown", Action::Corner, 3},
    {"desk1", "Workspace 1", "Super+1", Action::Workspace, 0},
    {"desk2", "Workspace 2", "Super+2", Action::Workspace, 1},
    {"desk3", "Workspace 3", "Super+3", Action::Workspace, 2},
    {"desk4", "Workspace 4", "Super+4", Action::Workspace, 3},
    {"send1", "Move to workspace 1", "Super+Shift+1", Action::Send, 0},
    {"send2", "Move to workspace 2", "Super+Shift+2", Action::Send, 1},
    {"send3", "Move to workspace 3", "Super+Shift+3", Action::Send, 2},
    {"send4", "Move to workspace 4", "Super+Shift+4", Action::Send, 3},
    {"launch1", "Launch 1", "Alt+1", Action::Launch, 0},
    {"launch2", "Launch 2", "Alt+2", Action::Launch, 1},
    {"launch3", "Launch 3", "Alt+3", Action::Launch, 2},
    {"launch4", "Launch 4", "Alt+4", Action::Launch, 3},
};

struct Chord {
    unsigned key{};
    bool ctrl{}, alt{}, super{}, shift{};
    bool operator==(const Chord &b) const {
        return key == b.key && ctrl == b.ctrl && alt == b.alt && super == b.super && shift == b.shift;
    }
};

inline Chord parse(std::string text) {
    if (text.size() > 64 || text.find_first_of("\r\n\0", 0, 3) != text.npos) return {};
    Chord chord;
    for (;;) {
        auto pos = text.find('+');
        if (pos == text.npos) break;
        auto part = SzpontUI::ProfileIO::trim(text.substr(0, pos));
        text.erase(0, pos + 1);
        if (!strcasecmp(part.c_str(), "Ctrl") && !chord.ctrl) chord.ctrl = true;
        else if (!strcasecmp(part.c_str(), "Alt") && !chord.alt) chord.alt = true;
        else if (!strcasecmp(part.c_str(), "Super") && !chord.super) chord.super = true;
        else if (!strcasecmp(part.c_str(), "Shift") && !chord.shift) chord.shift = true;
        else return {};
    }
    if (!chord.alt && !chord.super && !chord.ctrl) return {};
    text = SzpontUI::ProfileIO::trim(text);
    if (text.size() == 1) {
        char c = text[0];
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) chord.key = c;
    } else if (!text.empty() && (text[0] == 'f' || text[0] == 'F')) {
        for (unsigned i = 1; i <= 24; ++i)
            if (text.substr(1) == std::to_string(i)) chord.key = XK_F1 + i - 1;
    } else {
        static constexpr struct { const char *name; unsigned key; } special[] = {
            {"Tab", XK_Tab}, {"Space", XK_space}, {"Enter", XK_Return}, {"Backspace", XK_BackSpace},
            {"Home", XK_Home}, {"End", XK_End}, {"PageUp", XK_Page_Up}, {"PageDown", XK_Page_Down},
            {"Left", XK_Left}, {"Right", XK_Right}, {"Up", XK_Up}, {"Down", XK_Down},
            {"Insert", XK_Insert}, {"Delete", XK_Delete}
        };
        for (auto entry : special) if (!strcasecmp(text.c_str(), entry.name)) chord.key = entry.key;
    }
    return chord;
}

struct Profile {
    std::array<std::string, std::size(definitions)> keys;
    std::array<std::string, 4> apps{"szponter", "szponterm", "szpontview", "szpontmon"};
    std::string revision{"0"}, base{"0"};
    Profile() {
        for (size_t i = 0; i < keys.size(); ++i) keys[i] = definitions[i].initial;
    }
    int conflict(size_t index, Chord chord) const {
        for (size_t i = 0; i < keys.size(); ++i)
            if (i != index && parse(keys[i]) == chord) return int(i);
        return -1;
    }
};

inline constexpr char message[] = "_SZPONT_SHORTCUTS_APPLY";
enum class Reply { Waiting, Saved, Busy, Changed, Failed, Unsynced };
inline std::string name(bool pending) {
    return std::string(pending ? "shortcuts-request-" : "shortcuts-") + std::to_string(geteuid());
}

inline bool decode(int fd, Profile &out) {
    SzpontUI::ProfileIO::Entries entries;
    struct stat st{};
    if (fstat(fd, &st) || st.st_uid != geteuid() || st.st_nlink != 1 || (st.st_mode & 0022) ||
        !SzpontUI::ProfileIO::read_ini(fd, entries) || entries.size() != out.keys.size() + out.apps.size() + 2) return false;
    out.revision = entries["revision"];
    out.base = entries["base"];
    for (auto &s : {out.revision, out.base})
        if (s.empty() || s.size() > 20 || s.find_first_not_of("0123456789") != s.npos) return false;
    for (size_t i = 0; i < out.apps.size(); ++i) {
        auto &id = out.apps[i] = entries["app" + std::to_string(i)];
        if (id.size() > 255 || !XdgRegistry::valid_id(id)) return false;
    }
    std::array<Chord, std::size(definitions)> seen{};
    for (size_t i = 0; i < out.keys.size(); ++i) {
        out.keys[i] = entries[definitions[i].id];
        auto chord = parse(out.keys[i]);
        if (!chord.key || std::find(seen.begin(), seen.end(), chord) != seen.end()) return false;
        seen[i] = chord;
    }
    return true;
}

inline Profile load(bool pending = false, bool *damaged = nullptr) {
    SzpontUI::ProfileRead state = SzpontUI::ProfileRead::Unreadable;
    Profile result;
    if (!session_system_only() && getuid() == geteuid())
        result = SzpontUI::ProfileIO::read_profile(name(pending), Profile{}, decode, &state);
    if (damaged) *damaged = state != SzpontUI::ProfileRead::Loaded && state != SzpontUI::ProfileRead::Missing;
    return result;
}

inline Reply save(const Profile &target, bool pending) {
    using namespace SzpontUI;
    if (session_system_only() || getuid() != geteuid()) return Reply::Failed;
    ProfileIO::ProfileFile file(name(pending));
    if (file.open_locked(true) != ProfileRead::Loaded) return Reply::Failed;
    Profile current;
    auto state = file.snapshot([&](int fd, const std::string &) {
        // An invalid profile is displayed as defaults and can be repaired.
        struct stat st{};
        if (fstat(fd, &st) || st.st_uid != geteuid()) return false;
        if (!decode(fd, current)) current = Profile{};
        return true;
    });
    if (state != ProfileRead::Loaded && state != ProfileRead::Missing) return Reply::Failed;
    if (!pending && target.base != current.revision) return Reply::Changed;
    std::string error;
    Profile checked;
    auto result = file.publish([&](FILE *f) {
        if (fprintf(f, "revision=%s\nbase=%s\n", target.revision.c_str(), target.base.c_str()) < 0) return false;
        for (size_t i = 0; i < target.keys.size(); ++i)
            if (fprintf(f, "%s=%s\n", definitions[i].id, target.keys[i].c_str()) < 0) return false;
        for (size_t i = 0; i < target.apps.size(); ++i)
            if (fprintf(f, "app%zu=%s\n", i, target.apps[i].c_str()) < 0) return false;
        return true;
    }, {}, error, ProfileIO::reader(checked, decode));
    if (result == ProfileSave::Saved) return Reply::Saved;
    if (result == ProfileSave::Conflict) return Reply::Changed;
    if (result == ProfileSave::PublishedUnsynced) return Reply::Unsynced;
    return Reply::Failed;
}

} // namespace SzpontDesktop::Shortcuts
