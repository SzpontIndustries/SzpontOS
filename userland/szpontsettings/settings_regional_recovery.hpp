#pragma once

#include <SzpontSession/profile_repair.h>
#include <algorithm>
#include <array>
#include <dirent.h>
#include <string>
#include <string_view>
#include <time.h>
#include <vector>

namespace RegionalRecovery {

inline bool backup_name(std::string_view name) {
    constexpr std::string_view prefix = "session.conf.bak-";
    return name.size() == prefix.size() + 16 && name.substr(0, prefix.size()) == prefix &&
           name.find_first_not_of("0123456789abcdef", prefix.size()) == std::string_view::npos;
}

inline bool private_file(const struct stat &st) {
    return profile_safe_file(&st) && !(st.st_mode & 0077) && st.st_size >= 0 &&
           st.st_size < (off_t)sizeof(session_update_t::original);
}

struct Entry {
    std::string name, path;
    file_version_t parent{}, version{};
    time_t modified{};

    bool current(struct stat &st) const {
        char dir[256];
        file_version_t now{};
        return getuid() == geteuid() && getgid() == getegid() && backup_name(name) &&
               !session_profile_path(getenv("HOME"), dir, 0) && path == std::string(dir) + "/" + name &&
               !szpont_lversion(dir, &now) && session_same_object(&parent, &now) &&
               !lstat(path.c_str(), &st) && private_file(st) && settings_matches(path.c_str(), &version);
    }

    bool current() const {
        struct stat st{};
        return current(st);
    }

    std::string label() const {
        struct tm local{};
        char stamp[32];
        if (modified <= 0 || !localtime_r(&modified, &local) ||
            !strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &local)) return name;
        return std::string(stamp) + "  " + name;
    }

    bool erase() const {
        if (!current()) return false;
        session_update_t u{};
        strcpy(u.home, getenv("HOME"));
        strcpy(u.path, path.c_str());
        u.parent = parent;
        u.dir = session_lock_profile(u.home, LOCK_EX);
        if (u.dir < 0) return false;
        // The checked sibling operation compares parent, epoch and source
        // version atomically. Never fall back to a pathname-only unlink.
        u.pending = SESSION_REMOVE;
        u.published = version;
        bool ok = current() && session_finish_pending(&u, session_publish(&u, u.path, &version, nullptr)) == SESSION_DURABLE;
        close(u.dir);
        return ok;
    }
};

inline bool list(std::vector<Entry> &entries) {
    entries.clear();
    char dir[256];
    if (getuid() != geteuid() || getgid() != getegid()) return false;
    if (session_profile_path(getenv("HOME"), dir, 0)) return errno == ENOENT;
    int fd = session_lock_profile(getenv("HOME"), LOCK_SH);
    if (fd < 0) return false;
    DIR *stream = fdopendir(fd);
    if (!stream) { close(fd); return false; }
    file_version_t parent{};
    bool ok = !fversion(fd, &parent) && settings_matches(dir, &parent);
    while (ok) {
        errno = 0;
        auto *item = readdir(stream);
        if (!item) { ok = !errno; break; }
        if (!backup_name(item->d_name)) continue;
        Entry entry{item->d_name, std::string(dir) + "/" + item->d_name, parent};
        struct stat st{};
        if (!szpont_lversion(entry.path.c_str(), &entry.version) && entry.current(st)) {
            entry.modified = st.st_mtime;
            entries.push_back(std::move(entry));
        }
    }
    if (closedir(stream) || !ok || !settings_matches(dir, &parent)) {
        entries.clear();
        return false;
    }
    std::sort(entries.begin(), entries.end(), [](const Entry &a, const Entry &b) {
        return a.modified != b.modified ? a.modified > b.modified : a.name < b.name;
    });
    return true;
}

struct Preview {
    Entry entry;
    std::array<std::string, PROFILE_COUNT> values{};
    std::array<unsigned, PROFILE_COUNT> occurrences{};

    bool load(const Entry &source) {
        settings_snapshot_t snap{};
        profile_repair_t repair{};
        if (!source.current() || !settings_capture(source.path.c_str(), sizeof(repair.source.original) - 1, &snap) ||
            !snap.bytes) return false;
        bool valid = private_file(snap.st) && session_same_version(&source.version, &snap.version);
        if (valid) {
            repair.length = snap.st.st_size;
            memcpy(repair.source.original, snap.bytes, repair.length);
        }
        free(snap.bytes);
        if (!valid || !source.current() || !profile_salvage(&repair)) return false;

        // Login validates candidates through session_parse_profile. Count keys
        // separately to distinguish missing, malformed and ambiguous records.
        entry = source;
        occurrences.fill(0);
        std::string_view bytes(repair.source.original, repair.length);
        while (!bytes.empty()) {
            auto end = bytes.find('\n');
            auto line = bytes.substr(0, end);
            if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
            auto key = line.substr(0, line.find('='));
            for (int i = 0; i < PROFILE_COUNT; ++i)
                if (key == profile_keys[i]) ++occurrences[i];
            if (end == bytes.npos) break;
            bytes.remove_prefix(end + 1);
        }
        for (int i = 0; i < PROFILE_COUNT; ++i)
            values[i] = occurrences[i] == 1 && repair.recovered[i] ? repair.values[i] : "";
        return true;
    }
};

} // namespace RegionalRecovery
