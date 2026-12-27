#pragma once

#include <SzpontUI/Theme/ProfileIO.hpp>
#include <sys/stat.h>

namespace SzpontDesktop {

// Access only under the corresponding clipboard profile's exclusive lock.
// Fixed-width metadata only; no selection data enters the persistence layer.
class ClipboardPreferenceJournal {
    using Record = std::array<uint64_t, 9>;
    static constexpr uint64_t format = 0x535a434c49500001ULL;
    static uint64_t checksum(const Record &record) {
        uint64_t hash = 14695981039346656037ULL;
        for (size_t i = 0; i + 1 < record.size(); ++i)
            hash = (hash ^ record[i]) * 1099511628211ULL;
        return hash;
    }

    bool decode(int fd, Record &record) {
        struct stat st{};
        if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
            st.st_nlink != 1 || (st.st_mode & 0077) || st.st_size != sizeof(record) ||
            fversion(fd, &version_) || !version_.filesystem) return false;
        for (size_t pos = 0; pos < sizeof(record);) {
            auto n = read(fd, reinterpret_cast<char *>(record.data()) + pos, sizeof(record) - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            pos += n;
        }
        return record[0] == format && record[1] == geteuid() && record[2] <= 1 &&
               record[3] == 1 - record[2] && record.back() == checksum(record) &&
               (record[4] || !(record[2] || record[5] || record[6] || record[7]));
    }

    std::string path_;
    SzpontUI::ProfileIO::ProfileFile file_;
    file_version_t version_{};

public:
    ClipboardPreferenceJournal(const std::string &directory, const std::string &profile)
        : path_(directory + "/." + profile + ".pending.conf"), file_("." + profile + ".pending") {}

    file_version_t base{};
    bool intended{};

    SzpontUI::ProfileRead load() {
        using namespace SzpontUI;
        if (file_.open_locked(true) != ProfileRead::Loaded) return ProfileRead::Unreadable;
        return file_.snapshot([&](int fd, const std::string &path) {
            Record record{};
            if (path != path_ || !decode(fd, record)) return false;
            base = {record[4], record[5], record[6], record[7]};
            intended = record[3];
            return true;
        });
    }

    bool prepare(const file_version_t &v, bool enabled) {
        Record record{format, geteuid(), !enabled, enabled, v.filesystem, v.inode, v.generation, v.changes};
        record.back() = checksum(record);
        std::string error;
        return file_.publish([&](FILE *out) {
            return fwrite(record.data(), sizeof(record), 1, out) == 1;
        }, [&](const std::string &path, int) { return path == path_; }, error,
        [&](int fd, const std::string &) {
            Record check{};
            return decode(fd, check) && check == record;
        }) == SzpontUI::ProfileSave::Saved;
    }

    bool present() const {
        file_version_t now{};
        return !szpont_lversion(path_.c_str(), &now) && now.filesystem == version_.filesystem &&
               now.inode == version_.inode && now.generation == version_.generation &&
               now.changes == version_.changes;
    }

    bool retire() const {
        return !szpont_publish_file(path_.c_str(), nullptr, 0, &version_, nullptr) &&
               SzpontUI::sync_parent_directory(path_);
    }
};

} // namespace SzpontDesktop
