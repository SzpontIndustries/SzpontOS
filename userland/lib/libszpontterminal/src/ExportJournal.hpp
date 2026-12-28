#pragma once

#include "ExportEncoding.hpp"
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <memory>
#include <string>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace SzpontTerminal {

// One private manifest per random staging name. The lock belongs to the
// directory, not the manifest inode (which changes on every checkpoint).
class ExportJournal {
    friend class ExportHistory;
    struct File {
        int fd{-1};
        ~File() { if (fd >= 0) close(fd); }
    } directory_, lock_;
    std::string root_;

    static bool version_equal(const file_version_t &a, const file_version_t &b) {
        return a.filesystem && a.filesystem == b.filesystem && a.inode == b.inode &&
               a.generation == b.generation && a.changes == b.changes;
    }

    static int private_file(int fd, bool directory = false) {
        struct stat st{};
        if (fd < 0 || fstat(fd, &st)) return errno;
        if (st.st_uid != geteuid() || (st.st_mode & 07777) != (directory ? 0700 : 0600)) return EACCES;
        return (directory ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode) && st.st_nlink == 1) ? 0 : EACCES;
    }

    static bool valid_id(const std::string &id) {
        return id.size() == 12 && id.find_first_not_of("0123456789abcdef") == std::string::npos;
    }

    // A prepared positions export may carry private source pins after the
    // fixed record. Empty tails preserve existing manifests and history.
    static constexpr size_t max_pins = 18 * 1024 * 1024;
    template<class T>
    static unsigned long digest(const T &record, std::string_view pins = {}) {
        unsigned long hash = 14695981039346656037UL;
        auto bytes = reinterpret_cast<const unsigned char *>(&record);
        for (size_t i = 0; i < offsetof(T, checksum); ++i)
            hash = (hash ^ bytes[i]) * 1099511628211UL;
        for (unsigned char byte : pins) hash = (hash ^ byte) * 1099511628211UL;
        return hash;
    }

    int publish(const char *from, const char *to, const file_version_t &source, const file_version_t *old) {
        for (int i = 0; i < 4; ++i) {
            auto epoch = szpont_tree_epoch();
            file_version_t parent{};
            if (fversion(directory_.fd, &parent)) return errno;
            if (!szpont_publish_sibling(from, to, &source, old, &parent, epoch)) return 0;
            if (errno != EAGAIN) return errno;
        }
        return EAGAIN;
    }

public:
    enum class Kind : unsigned long { Legacy, Selection, History, Matches, Command, Positions };
    enum class Outcome : unsigned long { Unpublished, Published, SyncPending, Ambiguous, HistoryPending };
    struct Record {
        // Keep the original eight-byte header and checksum coverage. Version 1
        // had a zero reserved byte and always staged UTF-8 with LF.
        unsigned long header{0x535A544558500002UL};
        bool append() const { return (header & 15) == 4 || (header & 15) == 6; }
        bool split() const { return (header & 15) == 5 || (header & 15) == 6; }
        // V5/6 store the original link count above the 32-bit mode, keeping
        // older manifests readable with the same size and checksum boundary.
        unsigned long links() const { return split() ? mode >> 32 : 1; }
        void set_format(ExportFormat f, Kind kind, bool append = false, unsigned long links = 1) {
            header = (0x535A544558500003UL + append + (links > 1 ? 2 : 0)) | (unsigned(kind) << 4) |
                     (unsigned(f.encoding) << 8) | (unsigned(f.ending) << 12);
            mode = (mode & 0xffffffffUL) | (links > 1 ? links << 32 : 0);
        }
        Kind kind() const { return Kind((header >> 4) & 15); }
        ExportFormat format() const {
            return {ExportFormat::Encoding((header >> 8) & 15), ExportFormat::Ending((header >> 12) & 15)};
        }
        bool valid_header() const {
            if (kind() == Kind::Positions && (append() || format().encoding != ExportFormat::Utf8 ||
                                             format().ending != ExportFormat::LF)) return false;
            if (split())
                return (header & ~0xfff0UL) == (append() ? 0x535A544558500006UL : 0x535A544558500005UL) &&
                       previous.filesystem && previous.filesystem == staged.filesystem &&
                       previous.inode != staged.inode && links() > 1 && S_ISREG(mode & 0xffffffffUL) &&
                       !(mode & (S_ISUID | S_ISGID | S_ISVTX)) && kind() <= Kind::Positions && format().valid();
            return header == 0x535A544558500001UL ||
                   ((header & ~0xff00UL) == 0x535A544558500002UL && format().valid()) ||
                   ((header & ~0xfff0UL) == (append() ? 0x535A544558500004UL : 0x535A544558500003UL) &&
                    (!append() || previous.filesystem) && kind() <= Kind::Positions && format().valid());
        }
        Outcome outcome{};
        file_version_t parent{}, staged{}, previous{};
        // HistoryPending reuses the obsolete replacement owner as the save time.
        unsigned long owner{}, group{}, mode{};
        char path[256]{};
        unsigned long checksum{};

    };

    ExportJournal() = default;
    ExportJournal(const ExportJournal &) = delete;
    ExportJournal &operator=(const ExportJournal &) = delete;

    int acquire(bool create) {
        const char *home = getenv("HOME");
        if (!home || *home != '/') return EINVAL;
        root_ = std::string(home) + "/.szponterm-exports";
        if (root_.size() + 32 >= 256) return ENAMETOOLONG;
        if (create && mkdir(root_.c_str(), 0700) && errno != EEXIST) return errno;
        constexpr int flags = O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK;
        directory_.fd = open(root_.c_str(), O_RDONLY | O_DIRECTORY | flags);
        if (int rc = private_file(directory_.fd, true)) return rc;
        lock_.fd = openat(directory_.fd, ".lock", O_RDWR | flags | (create ? O_CREAT : 0), 0600);
        if (int rc = private_file(lock_.fd)) return rc;
        if (flock(lock_.fd, LOCK_EX | LOCK_NB)) return errno;
        file_version_t held{}, named{};
        if (fversion(lock_.fd, &held) || szpont_lversion((root_ + "/.lock").c_str(), &named) ||
            !version_equal(held, named)) return EAGAIN;
        if (create) {
            File parent{open(home, O_RDONLY | O_DIRECTORY | O_CLOEXEC)};
            if (parent.fd < 0 || fsync(parent.fd)) return errno;
        }
        return 0;
    }

    bool contains(int fd) const {
        file_version_t a{}, b{};
        return fversion(fd, &a) || fversion(directory_.fd, &b) ||
               (a.filesystem == b.filesystem && a.inode == b.inode && a.generation == b.generation);
    }

    int verify(const std::string &id, const file_version_t &version) const {
        file_version_t named{}, held{};
        if (fversion(lock_.fd, &held) || szpont_lversion((root_ + "/.lock").c_str(), &named) ||
            !version_equal(held, named) || szpont_lversion((root_ + "/" + id).c_str(), &named) ||
            !version_equal(version, named)) return EAGAIN;
        return 0;
    }

private:
    template<class T>
    int read_private(const std::string &id, T &record, file_version_t &version, std::string *pins = nullptr) {
        File file{openat(directory_.fd, id.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)};
        if (int rc = private_file(file.fd)) return rc;
        file_version_t before{};
        if (fversion(file.fd, &before)) return errno;
        if (version.filesystem && !version_equal(before, version)) return EAGAIN;
        struct stat st{};
        if (fstat(file.fd, &st) || st.st_size < off_t(sizeof(record)) ||
            size_t(st.st_size) - sizeof(record) > (pins ? max_pins : 0)) return EINVAL;
        auto read_all = [&](char *data, size_t size) {
            for (size_t pos = 0; pos < size;) {
                auto n = read(file.fd, data + pos, size - pos);
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) return n ? errno : EIO;
                pos += n;
            }
            return 0;
        };
        if (int rc = read_all(reinterpret_cast<char *>(&record), sizeof(record))) return rc;
        if (pins) {
            pins->resize(size_t(st.st_size) - sizeof(record));
            if (int rc = read_all(pins->data(), pins->size())) return rc;
        }
        file_version_t named{};
        if (szpont_lversion((root_ + "/" + id).c_str(), &named) || !version_equal(before, named)) return EAGAIN;
        if (record.checksum != digest(record, pins ? std::string_view(*pins) : std::string_view{})) return EINVAL;
        version = before;
        return 0;
    }

public:
    int load(const std::string &id, Record &record, file_version_t &version, std::string *sources = nullptr) {
        if (!valid_id(id)) return EINVAL;
        file_version_t before = version;
        std::string pins;
        if (int rc = read_private(id, record, before, &pins)) return rc;
        if (!record.valid_header() || (!pins.empty() && record.kind() != Kind::Positions) ||
            record.outcome > Outcome::HistoryPending || !record.staged.filesystem || !record.parent.filesystem ||
            record.path[0] != '/' || record.path[255]) return EINVAL;
        std::string path(record.path);
        if (path.back() == '/' || path.find("//") != std::string::npos ||
            (path + "/").find("/../") != std::string::npos || (path + "/").find("/./") != std::string::npos ||
            path.substr(path.rfind('/') + 1) == ".szponterm-" + id) return EINVAL;
        if (sources) *sources = std::move(pins);
        version = before;
        return 0;
    }

    template<class Visit>
    int scan(Visit visit) {
        int fd = openat(directory_.fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd < 0) return errno;
        std::unique_ptr<DIR, decltype(&closedir)> entries(fdopendir(fd), closedir);
        if (!entries) { close(fd); return ENOMEM; }
        int error = 0;
        for (;;) {
            errno = 0;
            auto *entry = readdir(entries.get());
            if (!entry) { if (errno) return errno; break; }
            std::string id(entry->d_name);
            if (!valid_id(id)) continue;
            Record candidate{};
            file_version_t token{};
            if (int rc = load(id, candidate, token)) { error = rc; continue; }
            visit(id, candidate, token);
        }
        return error;
    }

    int next(std::string &cursor, Record &record, file_version_t &version, bool discover) {
        std::string best;
        int error = scan([&](const std::string &id, const Record &candidate, const file_version_t &token) {
            if (!discover && candidate.outcome == Outcome::HistoryPending) return;
            // Cycle through records even if an earlier conflict is deferred.
            if (!best.empty()) {
                bool wraps = id <= cursor, best_wraps = best <= cursor;
                if (wraps != best_wraps ? wraps : id >= best) return;
            }
            best = id;
            record = candidate;
            version = token;
        });
        if (best.empty()) return error ? error : ENOENT;
        cursor = best;
        return 0;
    }

    int store(const std::string &id, Record record, file_version_t &version, std::string_view pins = {}) {
        if (!valid_id(id) || pins.size() > max_pins) return EINVAL;
        return write_private(id, record, version, pins);
    }

private:
    template<class T>
    int write_private(const std::string &id, T &record, file_version_t &version, std::string_view pins = {}) {
        std::string path = root_ + "/" + id, tmp = path + ".new";
        if (id == "history" || version.filesystem) {
            // A crash during a prior update must not block future updates.
            File stale{openat(directory_.fd, (id + ".new").c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)};
            if (stale.fd >= 0) {
                if (int rc = private_file(stale.fd)) return rc;
                file_version_t abandoned{};
                if (fversion(stale.fd, &abandoned)) return errno;
                if (int rc = publish(tmp.c_str(), nullptr, abandoned, nullptr)) return rc;
            } else if (errno != ENOENT) return errno;
        }
        File file{openat(directory_.fd, (id + ".new").c_str(),
                         O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600)};
        if (int rc = private_file(file.fd)) return rc;
        record.checksum = digest(record, pins);
        int rc = 0;
        for (auto part : {std::string_view(reinterpret_cast<const char *>(&record), sizeof(record)), pins}) {
            while (!part.empty()) {
                auto n = write(file.fd, part.data(), part.size());
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) { rc = n ? errno : EIO; break; }
                part.remove_prefix(n);
            }
            if (rc) break;
        }
        file_version_t source{};
        if (!rc && fsync(file.fd)) rc = errno;
        if (fversion(file.fd, &source)) return errno;
        if (!rc) rc = publish(tmp.c_str(), path.c_str(), source, version.filesystem ? &version : nullptr);
        if (rc) {
            publish(tmp.c_str(), nullptr, source, nullptr);
            return rc;
        }
        version = source;
        return sync();
    }

public:
    int sync() const { return fsync(directory_.fd) ? errno : 0; }

    int erase(const std::string &id, const file_version_t &version) {
        if (!valid_id(id) || !version.filesystem) return EINVAL;
        if (int rc = publish((root_ + "/" + id).c_str(), nullptr, version, nullptr)) return rc;
        return sync();
    }
};

} // namespace SzpontTerminal
