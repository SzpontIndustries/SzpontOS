#pragma once

#include "ClipboardPinMerge.hpp"
#include <SzpontSession/session_settings.h>
#include <SzpontUI/Core/Utf8.hpp>
#include <SzpontUI/Theme/ProfileIO.hpp>
#include <atomic>
#include <optional>
#include <sys/stat.h>
#include <unistd.h>

namespace SzpontDesktop {

struct ClipboardPins {
    using List = std::vector<ClipboardEntry>;
    enum class State { Busy, Ready, Invalid, Full, Failed, Conflict, Unsynced };
    static constexpr size_t max_item = 256 * 1024, max_bytes = 1024 * 1024, max_count = 32;
    static constexpr size_t max_name = 96;
    static constexpr size_t max_record = 17 + max_bytes + max_count * (16 + max_name);
    static std::string profile_name() { return "clipboard-pins-" + std::to_string(geteuid()); }
    static bool valid_name(const std::string &name) {
        if (name.size() > max_name || name.find_first_not_of(' ') == name.npos || !SzpontUI::Utf8::valid(name))
            return false;
        for (unsigned char c : name) if (c < 32 || c == 127) return false;
        return true;
    }

    static bool fits(const List &list) {
        size_t bytes = 0;
        for (const auto &entry : list) bytes += entry.text.size();
        return list.size() <= max_count && bytes <= max_bytes;
    }

    std::string directory;
    uid_t uid{geteuid()};
    // No baseline means a full load. A zero version is a verified absence.
    std::optional<file_version_t> baseline;
    file_version_t revision{};
    bool unchanged() const {
        return baseline && baseline->filesystem == revision.filesystem && baseline->inode == revision.inode &&
               baseline->generation == revision.generation && baseline->changes == revision.changes;
    }
    List base, entries, reviewed;
    ClipboardPinMerge merge;
    bool saving{}, retry{}, review_ready{};
    std::atomic<bool> done{};
    State result{State::Failed};

    void run() try {
        using namespace SzpontUI;
        auto attached = [&] {
            return !directory.empty() && getuid() == uid && geteuid() == uid &&
                   directory == ProfileIO::profile_directory();
        };
        if (!attached()) return;
        if (saving) {
            // Ensure a first-ever pin writer also holds the shared, permanent
            // coordinator lock. Recovery may otherwise start between its
            // final check and the atomic publication.
            char path[256];
            if (session_profile_path(getenv("HOME"), path, 1)) return;
            auto lock = std::string(path) + "/.settings.lock";
            int fd = open(lock.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0600);
            if (fd < 0 || close(fd)) return;
        }
        ProfileIO::CommittedRead account;
        if (!account.begin() || (saving && !account.versions()[5].filesystem)) return;
        auto profile = profile_name();
        auto load = [&](int fd, List &out) {
            if (fversion(fd, &revision) || !revision.filesystem) return false;
            return decode(fd, out, !saving && unchanged());
        };
        if (!saving) {
            ProfileIO::ProfileFile file(profile);
            auto status = file.open_locked(false);
            if (status == ProfileRead::Loaded) {
                status = file.snapshot([&](int fd, const std::string &path) {
                    return path == directory + "/" + profile + ".conf" && load(fd, entries);
                });
            }
            if (attached() && account.stable() && (status == ProfileRead::Loaded || status == ProfileRead::Missing))
                result = State::Ready;
            return;
        }
        for (auto &entry : entries) if (!entry.key) {
            uint64_t key;
            if (getentropy(&key, sizeof(key))) return;
            entry.key = key | (uint64_t(1) << 63);
        }
        List installed, candidate;
        std::string error;
        // update_profile also calls load on the validated file about to be installed.
        auto status = ProfileIO::update_profile(profile, installed, load, [&](const List &current) {
            if (current == base) candidate = entries;
            else {
                merge.compare(base, entries, current, retry);
                candidate = merge.selected();
                // A reviewed decision only authorizes the snapshot shown to the user.
                if (retry || merge.conflict || !fits(candidate)) {
                    reviewed = current;
                    review_ready = true;
                    return ProfileSave::Conflict;
                }
            }
            return ProfileSave::Saved;
        }, [&](FILE *file) {
            auto data = encode(candidate);
            return fwrite(data.data(), 1, data.size(), file) == data.size();
        }, error, [&](const std::string &path, int) {
            return attached() && path == directory + "/" + profile + ".conf";
        });
        if (status == ProfileSave::Conflict) result = State::Conflict;
        else if (installed == candidate) {
            if (status == ProfileSave::Saved || status == ProfileSave::PublishedUnsynced)
                entries = std::move(candidate);
            if (status == ProfileSave::Saved) result = State::Ready;
            if (status == ProfileSave::PublishedUnsynced) result = State::Unsynced;
        }
    } catch (const std::bad_alloc &) { result = State::Failed; }

private:
    // Little-endian lengths preserve arbitrary multiline UTF-8. The trailing
    // checksum also detects damage that happens to leave valid UTF-8 behind.
    static uint32_t checksum(std::string_view data) {
        uint32_t hash = 2166136261u;
        for (unsigned char byte : data) hash = (hash ^ byte) * 16777619u;
        return hash;
    }

public:
    // Portable copies use the same record with a neutral owner. Native reads
    // still require both the authenticated account UID and a private file.
    static std::string encode(const List &list, uid_t owner = geteuid()) {
        std::string data = "SZCP2";
        auto put = [&](uint32_t n) {
            for (int i = 0; i < 4; ++i) data += static_cast<char>(n >> (8 * i));
        };
        put(owner);
        put(list.size());
        for (const auto &entry : list) {
            put(entry.key);
            put(entry.key >> 32);
            put(entry.name.size());
            put(entry.text.size());
            data += entry.name;
            data += entry.text;
        }
        put(checksum(data));
        return data;
    }

    static bool decode(int fd, List &out, bool cached) {
        struct stat st{};
        if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() || st.st_nlink != 1 ||
            (st.st_mode & 0077) || st.st_size < 17 ||
            size_t(st.st_size) > max_record) return false;
        if (cached) return true;
        std::string data(st.st_size, '\0');
        for (size_t pos = 0; pos < data.size();) {
            auto n = read(fd, data.data() + pos, data.size() - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            pos += n;
        }
        return decode_record(data, out, geteuid());
    }

    static bool decode_record(std::string_view data, List &out, uid_t owner, bool allow_legacy = true) {
        if (data.size() < 17 || data.size() > max_record) return false;
        auto get = [&](size_t offset) {
            uint32_t value = 0;
            for (int i = 0; i < 4; ++i) value |= uint32_t(uint8_t(data[offset + i])) << (8 * i);
            return value;
        };
        size_t end = data.size() - 4, pos = 13, count = get(9);
        bool legacy = !data.compare(0, 5, "SZCP1");
        if ((legacy ? !allow_legacy : data.compare(0, 5, "SZCP2") != 0) || get(5) != owner || count > max_count ||
            get(end) != checksum(std::string_view(data.data(), end))) return false;
        List list;
        while (count--) {
            if (end - pos < (legacy ? 8u : 16u)) return false;
            // Readers of the same v1 snapshot must agree even for duplicate pins.
            uint64_t key = (uint64_t(get(end)) << 8) | (list.size() + 1);
            if (!legacy) {
                key = get(pos) | (uint64_t(get(pos + 4)) << 32);
                pos += 8;
            }
            if (!key || ClipboardPinMerge::position(list, key) >= 0) return false;
            size_t name = get(pos), text = get(pos + 4);
            pos += 8;
            if (name > max_name || !text || text > max_item || name + text > end - pos) return false;
            ClipboardEntry entry{0, std::string(data.substr(pos + name, text)), std::string(data.substr(pos, name)), key};
            if (!valid_name(entry.name) || entry.text.find('\0') != entry.text.npos ||
                !SzpontUI::Utf8::valid(entry.text)) return false;
            list.push_back(std::move(entry));
            pos += name + text;
        }
        if (pos != end || !fits(list)) return false;
        out = std::move(list);
        return true;
    }
};

} // namespace SzpontDesktop
