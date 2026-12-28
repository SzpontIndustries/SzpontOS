#pragma once

#include <SzpontUI/Theme/ProfileIO.hpp>
#include <sys/stat.h>

namespace SzpontDesktop {

// Always lock the search profile first. The sidecar contains one exact
// replacement (active entries and history), never a log of completed edits.
class SearchProfileJournal {
    using Header = std::array<uint64_t, 13>;
    static constexpr uint64_t magic = 0x535a534541520001ULL;
    SzpontUI::ProfileIO::ProfileFile file_;
    std::string path_;
    file_version_t version_{};

    static uint64_t checksum(const Header &header, const std::string &data) {
        uint64_t hash = 14695981039346656037ULL;
        for (size_t i = 0; i + 1 < header.size(); ++i) hash = (hash ^ header[i]) * 1099511628211ULL;
        for (unsigned char c : data) hash = (hash ^ c) * 1099511628211ULL;
        return hash;
    }

public:
    static constexpr size_t max_bytes = 3 * 40960; // 32 active + 64 previous versions
    struct Intent {
        file_version_t parent{}, base{};
        uint64_t action{}, revision{};
        std::string data;
    };

    SearchProfileJournal(const std::string &directory, const std::string &profile)
        : file_("." + profile + ".pending"), path_(directory + "/." + profile + ".pending.conf") {}

    static bool same(const file_version_t &a, const file_version_t &b) {
        return a.filesystem == b.filesystem && a.inode == b.inode &&
               a.generation == b.generation && a.changes == b.changes;
    }

    static bool read_bytes(int fd, void *out, size_t length) {
        for (size_t pos = 0; pos < length;) {
            auto n = read(fd, static_cast<char *>(out) + pos, length - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            pos += n;
        }
        return true;
    }

    bool decode(int fd, Intent &intent) {
        struct stat st{};
        Header h{};
        if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() || st.st_nlink != 1 ||
            (st.st_mode & 0077) || st.st_size < off_t(sizeof(h) + 3) || st.st_size > off_t(sizeof(h) + max_bytes) ||
            fversion(fd, &version_) || !version_.filesystem || !read_bytes(fd, h.data(), sizeof(h)) ||
            h[0] != magic || h[1] != geteuid() || !h[2] || h[10] > 5 || !h[11]) return false;
        intent = {{h[2], h[3], h[4], h[5]}, {h[6], h[7], h[8], h[9]}, h[10], h[11], {}};
        intent.data.resize(st.st_size - sizeof(h));
        return read_bytes(fd, intent.data.data(), intent.data.size()) && h.back() == checksum(h, intent.data);
    }

    SzpontUI::ProfileRead load(Intent &intent) {
        using namespace SzpontUI;
        if (file_.open_locked(true) != ProfileRead::Loaded) return ProfileRead::Unreadable;
        return file_.snapshot([&](int fd, const std::string &path) { return path == path_ && decode(fd, intent); });
    }

    SzpontUI::ProfileSave prepare(const Intent &intent) {
        const auto &p = intent.parent, &b = intent.base;
        Header h{magic, geteuid(), p.filesystem, p.inode, p.generation, p.changes,
                 b.filesystem, b.inode, b.generation, b.changes, intent.action, intent.revision};
        h.back() = checksum(h, intent.data);
        std::string error;
        return file_.publish([&](FILE *out) {
            return fwrite(h.data(), sizeof(h), 1, out) == 1 &&
                   fwrite(intent.data.data(), intent.data.size(), 1, out) == 1;
        }, [&](const std::string &path, int) { return path == path_; }, error,
        [&](int fd, const std::string &) {
            Intent check;
            return decode(fd, check) && same(check.parent, p) && same(check.base, b) &&
                   check.action == intent.action && check.revision == intent.revision && check.data == intent.data;
        });
    }

    bool present() const {
        file_version_t now{};
        return !szpont_lversion(path_.c_str(), &now) && same(now, version_);
    }
    bool retire() const {
        return !szpont_publish_file(path_.c_str(), nullptr, 0, &version_, nullptr) &&
               SzpontUI::sync_parent_directory(path_);
    }
};

} // namespace SzpontDesktop
