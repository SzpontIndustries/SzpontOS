#pragma once
#include <cstdio>
#include <string>
#include <string_view>

namespace SzpontDesktop {

// One intent per locked configuration directory. Store only sibling names:
// recovery must not depend on the next process's XDG_CURRENT_DESKTOP.
struct AssociationJournal {
    static constexpr const char *name = "/.xdg-associations.journal";
    file_version_t parent{}, original{}, staged{};
    std::string profile, sibling;

    static unsigned long checksum(std::string_view bytes) {
        unsigned long hash = 14695981039346656037UL;
        for (unsigned char c : bytes) hash = (hash ^ c) * 1099511628211UL;
        return hash;
    }

    std::string encode() const {
        std::string out = "SZPXDG01";
        auto put = [&](unsigned long value) {
            for (int shift = 60; shift >= 0; shift -= 4)
                out += "0123456789abcdef"[(value >> shift) & 15];
        };
        for (const auto &v : {parent, original, staged}) {
            put(v.filesystem); put(v.inode); put(v.generation); put(v.changes);
        }
        out += sibling;
        out += profile;
        put(checksum(out));
        return out;
    }

    bool decode(std::string_view bytes) {
        constexpr size_t fixed = 8 + 12 * 16 + 11 + 16;
        if (bytes.size() <= fixed + 14 || bytes.size() > fixed + 255 || bytes.substr(0, 8) != "SZPXDG01")
            return false;
        auto sum = checksum(bytes.substr(0, bytes.size() - 16));
        bytes.remove_prefix(8);
        auto get = [&]() {
            unsigned long value = 0;
            for (char c : bytes.substr(0, 16)) value = value * 16 + (c <= '9' ? c - '0' : c - 'a' + 10);
            bytes.remove_prefix(16);
            return value;
        };
        constexpr auto hex = "0123456789abcdef";
        if (bytes.substr(0, 192).find_first_not_of(hex) != bytes.npos ||
            bytes.substr(bytes.size() - 16).find_first_not_of(hex) != bytes.npos) return false;
        for (auto *v : {&parent, &original, &staged}) *v = {get(), get(), get(), get()};
        sibling = bytes.substr(0, 11);
        bytes.remove_prefix(11);
        profile = bytes.substr(0, bytes.size() - 16);
        bytes.remove_prefix(profile.size());
        constexpr auto lower = "abcdefghijklmnopqrstuvwxyz0123456789._-";
        return get() == sum && parent.filesystem && staged.filesystem == parent.filesystem &&
               (!original.filesystem || original.filesystem == parent.filesystem) &&
               sibling.compare(0, 5, ".xdg-") == 0 &&
               sibling.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-", 5) == sibling.npos &&
               profile.find_first_not_of(lower) == profile.npos &&
               profile.compare(profile.size() - 14, 14, "-mimeapps.list") == 0;
    }
};

} // namespace SzpontDesktop
