#pragma once

#include <SzpontUI/Theme/ProfileIO.hpp>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <set>
#include <string_view>
#include <sys/stat.h>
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

inline Places load(const std::string &config, const std::string &home) {
    static constexpr struct { const char *key, *label; } specs[] = {
        {"DESKTOP", "Desktop"}, {"DOCUMENTS", "Documents"}, {"DOWNLOAD", "Downloads"},
        {"PICTURES", "Pictures"}, {"MUSIC", "Music"}, {"VIDEOS", "Videos"},
        {"TEMPLATES", "Templates"}, {"PUBLICSHARE", "Public"}
    };
    auto file = config + "/user-dirs.dirs";
    struct stat st{};
    if (config.empty() || file.size() >= 256 || lstat(config.c_str(), &st) ||
        !S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0022)) return {};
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

} // namespace SzpontUI::PickerLocations
