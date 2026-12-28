#pragma once

#include "../szpontedit/szpontedit_document.hpp"
#include <SzpontSession/SettingsJournal.hpp>

namespace SettingsTransfer::Editor {
// The five printable fields also serve as the Settings draft representation.
// Only the native profile and the portable section carry the binary checksum.
using Values = std::string;
using Section = std::optional<Values>;
inline constexpr std::string_view header = "SzpontEdit/1\n", magic = "SZEDPRF1";
inline constexpr size_t record_size = magic.size() + 5 + sizeof(uint64_t);
inline constexpr size_t limit = header.size() + record_size;

inline bool valid(std::string_view v) {
    using SzpontEdit::Buffer;
    return v.size() == 5 && (v[0] == '0' || v[0] == '1') && (v[1] == '0' || v[1] == '1') &&
           v[2] >= '0' && v[2] <= '5' && (v[3] == Buffer::lf || v[3] == Buffer::crlf || v[3] == Buffer::cr) &&
           v[4] >= '0' && unsigned(v[4] - '0') < std::size(SzpontEdit::EditorPreferences::delays);
}

inline std::string bytes(const Values &values) {
    if (!valid(values)) return {};
    auto data = std::string(magic) + values;
    auto sum = settings_hash(data.data(), data.size());
    data.append(reinterpret_cast<const char *>(&sum), sizeof(sum));
    return data;
}

inline bool decode(std::string_view data, Values &out) {
    if ((data.size() != record_size && data.size() != record_size - 1) || data.substr(0, magic.size()) != magic)
        return false;
    uint64_t sum;
    memcpy(&sum, data.data() + data.size() - sizeof(sum), sizeof(sum));
    data.remove_suffix(sizeof(sum));
    if (settings_hash(data.data(), data.size()) != sum) return false;
    Values fields(data.substr(magic.size()));
    if (fields.size() == 4) fields += '0'; // pre-autosave profile
    if (!valid(fields)) return false;
    out = fields;
    return true;
}

inline bool consume(std::string_view &tail, Section &out) {
    out.reset();
    if (tail.substr(0, header.size()) != header) return true;
    Values fields;
    if (tail.size() < limit || !decode(tail.substr(header.size(), record_size), fields)) return false;
    out = fields;
    tail.remove_prefix(limit);
    return true;
}

inline std::string root() {
    const char *home = getenv("HOME");
    struct stat st{};
    if (!home || *home != '/' || getuid() != geteuid() || lstat(home, &st) || !S_ISDIR(st.st_mode) ||
        st.st_uid != geteuid() || (st.st_mode & 0022)) return {};
    return (strcmp(home, "/") ? std::string(home) : std::string{}) + "/.szpontedit";
}

inline bool owned(const struct stat &st) {
    return st.st_uid == geteuid() && !(st.st_mode & 0077) && S_ISREG(st.st_mode) && st.st_nlink == 1;
}

struct Snapshot {
    SzpontSession::FileSnapshot file;
    file_version_t directory{}, lease{};
    Values values = "000L0";

    bool matches() const {
        auto dir = root();
        file_version_t now{}, absent{};
        return !dir.empty() && file.path == dir + "/preferences" && !session_probe_name(dir.c_str(), &now) &&
               (directory.filesystem ? session_same_object(&directory, &now) : !now.filesystem) &&
               settings_matches((file.path + ".lock").c_str(), &lease) &&
               settings_matches((file.path + ".pending").c_str(), &absent) && file.matches(file.base);
    }
};

// The editor alone can resolve its pending intent. Never replay or remove it.
// Keep its stable sibling locked across final verification and publication.
class Lock {
    int fd = -1;
    Snapshot current;
public:
    Lock() = default;
    Lock(const Lock &) = delete;
    Lock &operator=(const Lock &) = delete;
    ~Lock() { if (fd >= 0) close(fd); }

    bool read(Snapshot &out, bool create = false) {
        auto dir = root();
        if (dir.empty() || !settings_config_root(getenv("HOME"), dir.c_str(), create ? SETTINGS_CREATE : SETTINGS_OPTIONAL))
            return false;
        out = {};
        out.file.path = dir + "/preferences";
        if (session_probe_name(dir.c_str(), &out.directory)) return false;
        if (!out.directory.filesystem) return !create && out.matches();
        struct stat st{};
        if (lstat(dir.c_str(), &st) || !S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0077)) return false;
        fd = open((out.file.path + ".lock").c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0600);
        return fd >= 0 && !fstat(fd, &st) && owned(st) && !flock(fd, LOCK_EX | LOCK_NB) &&
               !fversion(fd, &out.lease) && out.file.capture(dir + "/preferences", record_size) &&
               (!out.file.base.filesystem || (owned(out.file.original) && decode(out.file.data, out.values))) && out.matches();
    }

    bool prepare(const Snapshot &base) {
        return base.matches() && read(current, true) && current.file.path == base.file.path &&
               (!base.directory.filesystem || (session_same_object(&current.directory, &base.directory) &&
                session_same_version(&current.lease, &base.lease))) &&
               session_same_version(&current.file.base, &base.file.base) && current.file.data == base.file.data;
    }

    SzpontUI::ProfileSave publish(const Values &desired) {
        auto data = bytes(desired);
        auto &file = current.file;
        auto check = [](void *ctx, const file_version_t *) -> int { return static_cast<Snapshot *>(ctx)->matches(); };
        if (data.empty() || !current.matches() || !settings_replace_in(file.path.c_str(), data.data(), data.size(),
            0600, &file.base, &file.published, check, &current, &current.directory)) return SzpontUI::ProfileSave::Conflict;
        file.base = file.published;
        return settings_sync(file.path.c_str()) && current.matches() ? SzpontUI::ProfileSave::Saved :
               SzpontUI::ProfileSave::PublishedUnsynced;
    }
};

inline bool capture(Snapshot &out) { return Lock().read(out); }
} // namespace SettingsTransfer::Editor
