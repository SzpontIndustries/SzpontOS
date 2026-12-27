#pragma once

#include <SzpontUI/Theme/ProfileIO.hpp>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <memory>
#include <set>
#include <string_view>
#include <sys/stat.h>
#include <sys/inotify.h>
#include <unistd.h>
#include <vector>

namespace SzpontUI::PickerLocations {

using Places = std::vector<std::pair<std::string, std::string>>;

inline std::string location_key(uid_t account, std::string_view application) {
    if (application.empty() || application.size() > 256) return {};
    std::string key = "location." + std::to_string(account) + ".";
    for (unsigned char c : application) {
        key += "0123456789abcdef"[c >> 4];
        key += "0123456789abcdef"[c & 15];
    }
    return key;
}

inline std::string directory(const std::string &path) {
    if (path.empty() || path.front() != '/' || path.size() >= 256 ||
        path.find_first_of("\r\n\0", 0, 3) != path.npos ||
        (path + "/").find("/../") != path.npos) return {};
    std::unique_ptr<char, decltype(&free)> resolved(realpath(path.c_str(), nullptr), free);
    struct stat st{};
    if (!resolved || strlen(resolved.get()) >= 256 || stat(resolved.get(), &st) ||
        !S_ISDIR(st.st_mode) || access(resolved.get(), R_OK | X_OK)) return {};
    return resolved.get();
}

// XDG assignments are quoted strings, not shell commands. Only expand HOME
// at a component boundary and handle the four double-quote escapes.
inline std::string expand(const std::string &value, const std::string &home) {
    if (value.empty() || value.front() != '"') return {};
    std::string path;
    size_t i = 1;
    if (value.compare(i, 6, "$HOME/") == 0 || value.compare(i, 8, "${HOME}/") == 0) {
        if (home.empty() || home == "/") return {};
        path = home;
        i += value[2] == '{' ? 7 : 5;
    }
    for (; i < value.size(); ++i) {
        char c = value[i];
        if (c == '"') {
            auto tail = ProfileIO::trim(value.substr(i + 1));
            return tail.empty() || tail.front() == '#' ? directory(path) : std::string{};
        }
        if (c == '$' || c == '`' || static_cast<unsigned char>(c) < 32) return {};
        if (c == '\\' && i + 1 < value.size() && strchr("\\\"$`", value[i + 1])) c = value[++i];
        path += c;
    }
    return {};
}

// Each worker snapshot owns a fresh watch until the UI takes it. Watch the
// name as well as the inode: rename-over and in-place edits are both common.
struct Watch {
    int fd{-1};
    Watch() = default;
    Watch(const Watch &) = delete;
    ~Watch() { if (fd >= 0) close(fd); }

    void arm(const std::string &config, const std::string &file) {
        fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        if (fd < 0) return;
        constexpr unsigned self = IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF | IN_DONT_FOLLOW;
        int parent = inotify_add_watch(fd, config.c_str(), self | IN_ONLYDIR | IN_CREATE | IN_DELETE | IN_MOVE);
        if (inotify_add_watch(fd, file.c_str(), self | IN_CLOSE_WRITE | IN_MODIFY) < 0 && parent < 0) {
            close(fd);
            fd = -1;
        }
    }
};

inline Places load(const std::string &config, const std::string &home, Watch &watch) {
    static constexpr struct { const char *key, *label; } specs[] = {
        {"DESKTOP", "Desktop"}, {"DOCUMENTS", "Documents"}, {"DOWNLOAD", "Downloads"},
        {"PICTURES", "Pictures"}, {"MUSIC", "Music"}, {"VIDEOS", "Videos"},
        {"TEMPLATES", "Templates"}, {"PUBLICSHARE", "Public"}
    };
    auto file = config + "/user-dirs.dirs";
    struct stat st{};
    if (config.empty() || file.size() >= 256 || lstat(config.c_str(), &st) ||
        !S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0022)) return {};
    watch.arm(config, file);
    int fd = open(file.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return {};
    ProfileIO::Entries fields;
    file_version_t before{}, after{};
    bool ok;
    try {
        ok = !fstat(fd, &st) && st.st_uid == geteuid() && !(st.st_mode & 0022) &&
             !fversion(fd, &before) && ProfileIO::read_ini(fd, fields);
    } catch (...) {
        close(fd);
        throw;
    }
    if (close(fd) || !ok) return {};
    Places result;
    std::set<std::string> seen{"", "/", directory(home)};
    for (auto &spec : specs) {
        auto field = fields.find(std::string("XDG_") + spec.key + "_DIR");
        if (field == fields.end()) continue;
        auto target = expand(field->second, home);
        if (seen.insert(target).second) result.emplace_back(spec.label, std::move(target));
    }
    if (szpont_lversion(file.c_str(), &after) || before.filesystem != after.filesystem ||
        before.inode != after.inode || before.generation != after.generation || before.changes != after.changes)
        return {};
    return result;
}

// Assignments are hints only. A changed Documents preference alone never
// proves that the directory (or a descendant of it) actually moved.
inline std::string relocated(const std::string &path, const file_version_t &expected,
                             const Places &original, const Places &current) {
    if (!expected.filesystem || !expected.generation || path == "/") return {};
    auto matches = [&](const std::string &candidate) {
        file_version_t now{};
        return candidate != path && candidate.size() < 256 && !szpont_lversion(candidate.c_str(), &now) &&
               now.filesystem == expected.filesystem && now.inode == expected.inode &&
               now.generation == expected.generation && directory(candidate) == candidate;
    };
    for (const auto &[label, base] : current) {
        if (matches(base)) return base;
        for (const auto &[old_label, old] : original) {
            if (label != old_label || path.compare(0, old.size() + 1, old + "/")) continue;
            auto candidate = base + path.substr(old.size());
            if (matches(candidate)) return candidate;
        }
    }
    // A plain rename need not change any XDG assignment. Bound work on the
    // shared worker even if the parent contains thousands of entries.
    auto prefix = path.substr(0, path.rfind('/') + 1);
    std::unique_ptr<DIR, decltype(&closedir)> siblings(opendir(prefix.c_str()), closedir);
    for (int left = 512; siblings && left--; ) {
        auto *entry = readdir(siblings.get());
        if (!entry) break;
        if (entry->d_ino && entry->d_ino != expected.inode) continue;
        auto candidate = prefix + entry->d_name;
        if (matches(candidate)) return candidate;
    }
    return {};
}

} // namespace SzpontUI::PickerLocations
