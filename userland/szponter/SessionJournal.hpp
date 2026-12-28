#pragma once

#include <SzpontUI/Theme/ProfileIO.hpp>
#include <sys/stat.h>

namespace Szponter::Session {

using SzpontUI::ProfileRead;
using SzpontUI::ProfileSave;
inline std::string name() { return "szponter-" + std::to_string(geteuid()); }
constexpr size_t max_windows = 24, max_history = 32, max_views = 128;
constexpr size_t max_selection = 64;
constexpr size_t profile_limit = 8 + max_windows * (10 + max_history * (282 + max_selection * 280)) + max_views * 281;

inline bool same(const file_version_t &a, const file_version_t &b) {
    return a.filesystem == b.filesystem && a.inode == b.inode &&
           a.generation == b.generation && a.changes == b.changes;
}

// Absence is a versioned observation too. An inaccessible volume must never
// be mistaken for a free destination or a completed rename.
inline bool observe(const std::string &path, file_version_t &id) {
    if (!szpont_lversion(path.c_str(), &id)) return id.filesystem != 0;
    id = {};
    return errno == ENOENT;
}

// Carried between jobs, including when there is no pending write. Never
// silently redirect an open session to a replacement configuration directory.
struct Publication {
    file_version_t parent{}, pending{}, seen{};
    bool observed{}, outstanding{};
    file_version_t local{};
    bool active() const { return outstanding; }
};

// The caller holds ProfileFile's exclusive lock throughout recovery and save.
// One immutable PREPARED record: rename moves the staged inode to the target,
// atomically changing the effective state to PUBLISHED (barrier outstanding).
class SessionJournal {
    Publication &cursor;
    const std::string dir = SzpontUI::ProfileIO::profile_directory();
    const std::string target, journal;
    int directory{-1};
    static constexpr size_t record_size = 5 + 16 + 3 * 32 + 2 * 8;

    static unsigned long checksum(const std::string &data) {
        unsigned long value = 14695981039346656037UL;
        for (unsigned char c : data) value = (value ^ c) * 1099511628211UL;
        return value;
    }

    struct Intent {
        std::string leaf;
        file_version_t base{}, staged{};
        unsigned long digest{};

        std::string encode(file_version_t parent) const {
            std::string bytes = "SZJ1P" + leaf.substr(1);
            auto put = [&](unsigned long n) {
                for (unsigned i = 0; i < 64; i += 8) bytes.push_back(char(n >> i));
            };
            for (auto id : {parent, base, staged}) {
                put(id.filesystem); put(id.inode); put(id.generation); put(id.changes);
            }
            put(digest);
            put(checksum(bytes));
            return bytes;
        }

        bool decode(const std::string &bytes, const file_version_t &parent) {
            if (bytes.size() != record_size || bytes.compare(0, 5, "SZJ1P")) return false;
            leaf = "." + bytes.substr(5, 16);
            if (leaf.find_first_not_of("0123456789abcdef", 1) != std::string::npos) return false;
            size_t pos = 21;
            auto get = [&] {
                unsigned long n = 0;
                for (unsigned i = 0; i < 64; i += 8)
                    n |= static_cast<unsigned long>(static_cast<unsigned char>(bytes[pos++])) << i;
                return n;
            };
            file_version_t recorded{};
            for (auto id : {&recorded, &base, &staged}) *id = {get(), get(), get(), get()};
            digest = get();
            return same(recorded, parent) && staged.filesystem == parent.filesystem &&
                   staged.inode && staged.generation && staged.inode != base.inode &&
                   (same(base, {}) || (base.filesystem == parent.filesystem && base.inode && base.generation)) &&
                   bytes == encode(parent);
        }
    };

    bool attached(file_version_t &now) const {
        if (szpont_lversion(dir.c_str(), &now)) return false;
        auto identity = now;
        identity.changes = 0;
        return same(identity, cursor.parent);
    }

    static bool matches(const std::string &path, const file_version_t &id) {
        file_version_t now{};
        return observe(path, now) && same(now, id);
    }

    bool read_private(const std::string &path, const file_version_t &id,
                      size_t limit, std::string &bytes) const {
        int fd = openat(directory, path.c_str() + dir.size() + 1,
                        O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
        if (fd < 0) return false;
        struct stat st{};
        file_version_t opened{};
        bool ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
                  !(st.st_mode & 077) && st.st_nlink == 1 && st.st_size > 0 &&
                  size_t(st.st_size) <= limit && !fversion(fd, &opened) && same(opened, id);
        if (ok) bytes.resize(st.st_size);
        for (size_t pos = 0; ok && pos < bytes.size();) {
            auto n = read(fd, bytes.data() + pos, bytes.size() - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) ok = false;
            else pos += n;
        }
        return !close(fd) && ok && matches(path, id);
    }

    // Recheck both names at the epoch consumed by the guarded mutation.
    bool change(const std::string &from, const char *to, const file_version_t &source,
                const file_version_t *current = nullptr, const file_version_t *record = nullptr) const {
        for (int i = 0; i < 4; ++i) {
            auto epoch = szpont_tree_epoch();
            file_version_t parent{};
            if (!epoch || !attached(parent) || (current && !matches(target, *current)) ||
                (record && !matches(journal, *record))) return false;
            auto dest = to && target == to && current && current->filesystem ? current : nullptr;
            if (!szpont_publish_sibling(from.c_str(), to, &source, dest, &parent, epoch)) return true;
            if (errno != EAGAIN) break;
        }
        return false;
    }

    bool stage(const std::string &data, std::string &leaf, file_version_t &version) const {
        unsigned char random[16];
        if (getentropy(random, sizeof(random))) return false;
        leaf = ".";
        for (auto c : random) leaf += "0123456789abcdef"[c & 15];
        int fd = openat(directory, leaf.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd < 0) return false;
        size_t pos = 0;
        while (pos < data.size()) {
            auto n = write(fd, data.data() + pos, data.size() - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            pos += n;
        }
        bool known = !fversion(fd, &version) && version.filesystem == cursor.parent.filesystem;
        bool ok = known && pos == data.size() && !fsync(fd);
        if (close(fd)) ok = false;
        if (!ok && known) change(dir + "/" + leaf, nullptr, version);
        return ok;
    }

public:
    SessionJournal(Publication &state, const std::string &name)
        : cursor(state), target(dir + "/" + name + ".conf"), journal(target + ".pending") {}
    ~SessionJournal() { if (directory >= 0) close(directory); }

    enum class State { Clear, Prepared, Published, Conflict };

    // Advisory only. The session writer reopens under its own profile lock.
    State inspect() {
        file_version_t record{}, current{};
        if (dir.empty() || !observe(journal, record)) return State::Conflict;
        if (!record.filesystem) return State::Clear;
        Intent intent;
        std::string bytes;
        if (!pin() || !read_private(journal, record, record_size, bytes) ||
            !intent.decode(bytes, cursor.parent) || !observe(target, current)) return State::Conflict;
        const auto temp = dir + "/" + intent.leaf;
        const bool published = same(current, intent.staged);
        if (!(published ? matches(temp, {}) : same(current, intent.base)) ||
            !read_private(published ? target : temp, intent.staged, profile_limit, bytes) ||
            checksum(bytes) != intent.digest || !matches(journal, record) || !matches(target, current))
            return State::Conflict;
        return published ? State::Published : State::Prepared;
    }

    ProfileSave check_parent() const {
        if (!cursor.parent.filesystem) return ProfileSave::Saved;
        file_version_t now{};
        if (szpont_lversion(dir.c_str(), &now))
            return errno == ENOENT || errno == ENOTDIR ? ProfileSave::Conflict : ProfileSave::Failed;
        now.changes = 0;
        return same(now, cursor.parent) ? ProfileSave::Saved : ProfileSave::Conflict;
    }

    bool pin() {
        if (dir.empty() || journal.size() >= 256 || dir.size() + 18 >= 256) return false;
        directory = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        file_version_t id{};
        if (directory < 0 || fversion(directory, &id) || !id.filesystem || !id.generation) return false;
        id.changes = 0;
        if (!cursor.parent.filesystem) cursor.parent = id;
        return same(cursor.parent, id) && attached(id);
    }

    // A merge producing identical bytes has no guarded rename. Validate its
    // read set too, before treating the widget batch as committed.
    bool settled(const file_version_t &base) const {
        file_version_t parent{};
        return !cursor.active() && attached(parent) && matches(target, base) && matches(journal, {});
    }

    template<typename Validate>
    ProfileSave recover(Validate validate) {
        file_version_t record{}, current{}, parent{};
        if (!attached(parent) || !observe(journal, record) || !observe(target, current))
            return ProfileSave::Conflict;
        if (!record.filesystem) {
            if (!cursor.active()) return ProfileSave::Saved;
            // A peer may have completed our intent and published again. Sync
            // the winning name and let the locked snapshot drive a new merge.
            if (!current.filesystem && cursor.pending.filesystem) return ProfileSave::Conflict;
            if (fsync(directory)) return ProfileSave::PublishedUnsynced;
            if (!attached(parent) || !matches(target, current)) return ProfileSave::Conflict;
            cursor.outstanding = false;
            return ProfileSave::Saved;
        }
        Intent intent;
        std::string bytes;
        if (!read_private(journal, record, record_size, bytes) || !intent.decode(bytes, cursor.parent))
            return ProfileSave::Conflict;
        const auto temp = dir + "/" + intent.leaf;
        cursor.outstanding = true;
        cursor.pending = intent.staged;
        if (same(current, intent.base)) {
            if (!read_private(temp, intent.staged, profile_limit, bytes) ||
                checksum(bytes) != intent.digest || !validate(bytes))
                return ProfileSave::Conflict;
            // Both names must be durable before exposing the new profile.
            if (fsync(directory)) return ProfileSave::Indeterminate;
            change(temp, target.c_str(), intent.staged, &current, &record);
            // A late error can follow a successful rename.
            if (!attached(parent) || !matches(journal, record)) return ProfileSave::Conflict;
            if (!observe(target, current) || same(current, intent.base)) return ProfileSave::Indeterminate;
        }
        if (same(current, intent.staged)) {
            if (!read_private(target, current, profile_limit, bytes) ||
                checksum(bytes) != intent.digest || !validate(bytes))
                return ProfileSave::Conflict;
        } else {
            // Independent writer won. Never replay or remove its data.
            fprintf(stderr, "szponter: session journal superseded by another writer\n");
        }
        cursor.pending = current;
        if (fsync(directory)) return ProfileSave::PublishedUnsynced;
        if (!same(current, intent.staged) && matches(temp, intent.staged))
            change(temp, nullptr, intent.staged, &current, &record);
        if (!change(journal, nullptr, record, &current)) return ProfileSave::Indeterminate;
        if (fsync(directory)) return ProfileSave::PublishedUnsynced;
        if (!attached(parent) || !matches(target, current)) return ProfileSave::Conflict;
        cursor.outstanding = false;
        return ProfileSave::Saved;
    }

    ProfileSave prepare(const file_version_t &base, const std::string &data) {
        if (!settled(base)) return ProfileSave::Conflict;
        Intent intent;
        intent.base = base;
        intent.digest = checksum(data);
        if (!stage(data, intent.leaf, intent.staged)) return ProfileSave::Failed;
        std::string leaf;
        file_version_t record{};
        if (!stage(intent.encode(cursor.parent), leaf, record)) {
            change(dir + "/" + intent.leaf, nullptr, intent.staged);
            return ProfileSave::Failed;
        }
        auto temp = dir + "/" + leaf;
        errno = 0; // A failed version guard need not set errno.
        const file_version_t absent{};
        if (!change(temp, journal.c_str(), record, &base, &absent)) {
            int error = errno;
            if (!matches(journal, record)) {
                if (change(temp, nullptr, record)) change(dir + "/" + intent.leaf, nullptr, intent.staged);
                if (error == ENOSPC || error == EACCES || error == EROFS || error == EIO)
                    return ProfileSave::Failed;
                return ProfileSave::Conflict;
            }
        }
        cursor.outstanding = true;
        cursor.pending = intent.staged;
        cursor.local = intent.staged;
        return ProfileSave::Saved;
    }
};

} // namespace Szponter::Session
