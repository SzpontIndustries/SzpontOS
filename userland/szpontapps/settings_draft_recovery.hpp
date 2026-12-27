#pragma once

#include "settings_presets.hpp"
#include <map>

namespace SettingsDraft {
struct Edit {
    std::string base, value, context;
};
using Edits = std::map<std::string, Edit>;

// The preset schema supplies the field order and all typed value checks. Only
// reconstruct a full preset in memory, overlaying edits on today's account.
inline std::string preset(const std::vector<SettingsPresets::Field> &fields) {
    std::string bytes = "SzpontPreset/1\n";
    for (const auto &field : fields) bytes += field.value + '\n';
    return bytes + std::to_string(settings_hash(bytes.data(), bytes.size())) + '\n';
}

class Store {
    static constexpr size_t limit = 256 * 1024;
    std::string root, path, previous;
    file_version_t version{};
    int lock{-1};
    bool unsynced{};

    static bool private_file(const struct stat &st) {
        return S_ISREG(st.st_mode) && st.st_uid == geteuid() && !(st.st_mode & 0077) && st.st_nlink == 1;
    }

    bool safe() const {
        struct stat st{};
        const char *home = getenv("HOME");
        return home && *home == '/' && getuid() == geteuid() && !lstat(home, &st) && S_ISDIR(st.st_mode) &&
               st.st_uid == geteuid() && !(st.st_mode & 0022) &&
               settings_config_root(home, root.c_str(), SETTINGS_CREATE) && !lstat(root.c_str(), &st) && !(st.st_mode & 0077);
    }

    static std::string header() { return "SzpontDraft/1\n" + std::to_string(geteuid()) + "\n"; }

    static bool decode(const std::string &bytes, Edits &out) {
        auto prefix = header();
        if (bytes.size() <= prefix.size() + 8 || bytes.compare(0, prefix.size(), prefix)) return false;
        size_t pos = prefix.size(), end = bytes.size() - 8;
        uint64_t hash;
        memcpy(&hash, bytes.data() + end, sizeof hash);
        if (hash != settings_hash(bytes.data(), end)) return false;
        auto get = [&](std::string &text) {
            uint32_t length;
            if (end - pos < sizeof length) return false;
            memcpy(&length, bytes.data() + pos, sizeof length);
            pos += sizeof length;
            if (length > end - pos || length > 8192) return false;
            text.assign(bytes, pos, length);
            pos += length;
            return true;
        };
        Edits decoded;
        while (pos < end) {
            std::string key;
            Edit e;
            if (decoded.size() >= 512 || !get(key) || key.empty() || key.size() > 256 ||
                !get(e.base) || !get(e.value) || !get(e.context) ||
                (key != "viewer" && (e.value.find('\0') != key.npos || e.base.find('\0') != key.npos)) ||
                !decoded.emplace(key, std::move(e)).second) return false;
        }
        out = std::move(decoded);
        return true;
    }

public:
    Store() = default;
    Store(const Store &) = delete;
    Store &operator=(const Store &) = delete;
    ~Store() { if (lock >= 0) close(lock); }

    bool pending() const { return version.filesystem || unsynced; }

    // Prefer abandoned slots over empty ones. The lock survives atomic file
    // replacement, but is released by the OS even if the editor crashes.
    bool open(Edits &out) {
        auto home = getenv("HOME");
        if (!home || strlen(home) > 200) return false;
        root = (strcmp(home, "/") ? std::string(home) : std::string{}) + "/.config/szpontos/drafts";
        if (!safe()) return false;
        for (bool occupied : {true, false}) for (int i = 0; i < 16; ++i) {
            auto slot = root + "/" + std::to_string(i);
            struct stat st{};
            if ((!lstat(slot.c_str(), &st)) != occupied) continue;
            int fd = ::open((slot + ".lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
            if (fd < 0) continue;
            SzpontSession::FileSnapshot file;
            if (fstat(fd, &st) || !private_file(st) || flock(fd, LOCK_EX | LOCK_NB) ||
                !file.capture(slot, limit) || (file.base.filesystem && !private_file(file.original))) {
                close(fd);
                continue;
            }
            lock = fd;
            path = slot;
            version = file.base;
            previous = std::move(file.data);
            return !version.filesystem || decode(previous, out);
        }
        return false;
    }

    bool save(const Edits &edits) {
        if (lock < 0 || edits.size() > 512) return false;
        std::string bytes;
        if (!edits.empty()) {
            bytes = header();
            for (const auto &[key, e] : edits) {
                if (key.empty() || key.size() > 256) return false;
                for (auto text : {&key, &e.base, &e.value, &e.context}) {
                    if (text->size() > 8192) return false;
                    uint32_t n = text->size();
                    bytes.append(reinterpret_cast<const char *>(&n), sizeof n);
                    bytes += *text;
                }
                if (bytes.size() > limit - 8) return false;
            }
            uint64_t hash = settings_hash(bytes.data(), bytes.size());
            bytes.append(reinterpret_cast<const char *>(&hash), sizeof hash);
        }
        if (bytes != previous || (bytes.empty() && version.filesystem)) {
            if (!safe()) return false;
            if (bytes.empty()) {
                if (szpont_publish_file(path.c_str(), nullptr, 0, &version, nullptr)) return false;
                version = {};
            } else if (!SzpontSession::replace_text(path, bytes, 0600, version, version)) return false;
            previous = std::move(bytes);
            unsynced = true;
        }
        if (unsynced && !settings_sync(path.c_str())) return false;
        unsynced = false;
        return true;
    }
};
} // namespace SettingsDraft
