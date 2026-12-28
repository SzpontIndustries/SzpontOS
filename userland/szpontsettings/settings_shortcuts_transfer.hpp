#pragma once

#include "Shortcuts.hpp"
#include <SzpontSession/SettingsJournal.hpp>
#include <optional>

namespace SettingsTransfer::Bindings {
namespace Keys = SzpontDesktop::Shortcuts;
using Section = std::optional<Keys::Profile>;
inline constexpr std::string_view marker = "ContainsShortcuts\n", header = "SzpontShortcuts/1\n";
inline constexpr size_t limit = 8192;

// Stable action IDs, never account-specific revisions or launch commands.
inline std::string encode(const Keys::Profile &profile) {
    std::string bytes(header);
    for (size_t i = 0; i < profile.keys.size(); ++i) {
        auto &def = Keys::definitions[i];
        auto chord = Keys::parse(profile.keys[i]);
        if (!chord.key || profile.conflict(i, chord) >= 0) return {};
        bytes += std::string(def.id) + '=' + profile.keys[i] + '\n';
        if (def.action == Keys::Action::Launch) {
            auto &id = profile.apps[def.index];
            if (id.size() > 255 || !SzpontDesktop::XdgRegistry::valid_id(id)) return {};
            bytes += id + '\n';
        }
    }
    bytes += std::to_string(settings_hash(bytes.data(), bytes.size())) + '\n';
    return bytes.size() <= limit ? bytes : std::string{};
}

inline bool consume(std::string_view &tail, Section &out) {
    if (tail.substr(0, header.size()) != header) return false;
    auto body = tail.substr(header.size(), limit - header.size());
    auto line = [&](std::string &value, const std::string &prefix) {
        auto end = body.find('\n');
        if (end == body.npos || end <= prefix.size() || body.substr(0, prefix.size()) != prefix) return false;
        value = body.substr(prefix.size(), end - prefix.size());
        body.remove_prefix(end + 1);
        return true;
    };
    Keys::Profile profile;
    for (size_t i = 0; i < profile.keys.size(); ++i) {
        auto &def = Keys::definitions[i];
        if (!line(profile.keys[i], std::string(def.id) + '=') ||
            (def.action == Keys::Action::Launch && !line(profile.apps[def.index], {}))) return false;
    }
    auto canonical = encode(profile);
    if (canonical.empty() || tail.substr(0, canonical.size()) != canonical) return false;
    tail.remove_prefix(canonical.size());
    out = std::move(profile);
    return true;
}

struct Snapshot {
    Keys::Profile profile;
    std::string path;
    file_version_t version{};

    bool matches() const {
        return !path.empty() && !session_system_only() && getuid() == geteuid() &&
            path == SzpontUI::ProfileIO::profile_directory() + '/' + Keys::name(false) + ".conf" &&
            settings_matches(path.c_str(), &version);
    }
    bool capture() {
        path = SzpontUI::ProfileIO::profile_directory() + '/' + Keys::name(false) + ".conf";
        if (session_probe_name(path.c_str(), &version)) return false;
        bool damaged;
        profile = Keys::load(false, &damaged);
        return !damaged && matches();
    }
};

inline bool differs(const Keys::Profile &a, const Keys::Profile &b, size_t i) {
    const auto &def = Keys::definitions[i];
    return !(Keys::parse(a.keys[i]) == Keys::parse(b.keys[i])) ||
        (def.action == Keys::Action::Launch && a.apps[def.index] != b.apps[def.index]);
}

// The desktop can publish after Settings exits. Keep both sides of the
// reviewed change, independently of the rotating restore-point slots.
struct Interrupted {
    static constexpr size_t maximum = 2 * limit + 128;
    Keys::Profile before, proposed;

    std::string encode_record() const {
        auto old = encode(before), next = encode(proposed);
        if (old.empty() || next.empty()) return {};
        auto data = "SzpontShortcutImport/1\n" + std::to_string(geteuid()) + '\n' + old + next;
        return data + std::to_string(settings_hash(data.data(), data.size())) + '\n';
    }

    bool decode_record(std::string_view bytes) {
        auto prefix = "SzpontShortcutImport/1\n" + std::to_string(geteuid()) + '\n';
        if (bytes.size() > maximum || bytes.substr(0, prefix.size()) != prefix) return false;
        auto tail = bytes.substr(prefix.size());
        Section old, next;
        if (!consume(tail, old) || !consume(tail, next) ||
            tail != std::to_string(settings_hash(bytes.data(), bytes.size() - tail.size())) + '\n') return false;
        before = std::move(*old);
        proposed = std::move(*next);
        return true;
    }
};
} // namespace SettingsTransfer::Bindings
