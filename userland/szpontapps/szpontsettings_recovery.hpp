#pragma once

// Included alongside FileSnapshot. The lock inode is permanent; the two journal
// names are mutually exclusive. Rename to .committed is the point of no return.
class SettingsJournal {
    static constexpr size_t MaxProfile = 4 * 1024 * 1024;
    static constexpr const char *IoError = "Settings journal I/O failed. Check disk space and permissions.";
    static constexpr const char *Invalid = "Invalid settings journal. Recovery data retained.";
    std::string active_, committed_, bytes_;
    int lock_{-1};
    file_version_t version_{};
    std::array<std::string, 4> paths_;

    // Fixed-width little endian on SzpontOS x86_64. Never serialize struct padding.
    static void put(std::string &out, uint64_t value) {
        out.append(reinterpret_cast<const char *>(&value), sizeof(value));
    }
    static void put_version(std::string &out, const file_version_t &v) {
        put(out, v.filesystem); put(out, v.inode); put(out, v.generation); put(out, v.changes);
    }
    static uint64_t checksum(std::string_view data) {
        uint64_t hash = 14695981039346656037ULL;
        for (unsigned char c : data) hash = (hash ^ c) * 1099511628211ULL;
        return hash;
    }

    bool decode(std::string_view data, std::vector<FileSnapshot> &files) const {
        if (data.size() < 24 || data.substr(0, 8) != "SZPSET01") return false;
        uint64_t sum;
        memcpy(&sum, data.data() + data.size() - 8, 8);
        data.remove_suffix(8);
        if (checksum(data) != sum) return false;
        data.remove_prefix(8);
        auto take = [&]() {
            uint64_t n;
            memcpy(&n, data.data(), sizeof(n));
            data.remove_prefix(sizeof(n));
            return n;
        };
        if (take() != geteuid()) return false;
        unsigned seen = 0;
        while (!data.empty()) {
            if (data.size() < 12 * 8) return false;
            auto index = take(), length = take(), size = take(), mode = take();
            if (index >= paths_.size() || (seen & (1u << index)) || mode > 0777 || size > MaxProfile ||
                length != paths_[index].size() || length + size > data.size() - 8 * 8) return false;
            seen |= 1u << index;
            auto &file = files.emplace_back();
            file.base = {take(), take(), take(), take()};
            file.published = {take(), take(), take(), take()};
            // Only act on the current account's known destinations, never a
            // pathname supplied by a journal from another XDG environment.
            file.path = paths_[index];
            if (data.substr(0, length) != file.path || !file.published.filesystem ||
                (!file.base.filesystem && (size || mode)) || session_same_object(&file.base, &file.published))
                return false;
            data.remove_prefix(length);
            file.original.st_mode = mode;
            file.data.assign(data.data(), size);
            data.remove_prefix(size);
        }
        return seen != 0;
    }

    bool fail(const char *reason = IoError) {
        error = reason;
        return false;
    }
    bool remove(const std::string &name) {
        if (szpont_publish_file(name.c_str(), nullptr, 0, &version_, nullptr)) return fail();
        version_ = {};
        return sync_parent_directory(name) || fail();
    }

    bool recover(const FileSnapshot &journal, bool committed) {
        std::vector<FileSnapshot> files;
        if (!decode(journal.data, files)) return fail(Invalid);
        version_ = journal.base;
        if (committed) return sync_parent_directory(committed_) ? remove(committed_) : fail();

        bool conflict = false;
        for (auto it = files.rbegin(); it != files.rend(); ++it) {
            const auto &file = *it;
            file_version_t current{};
            if (szpont_lversion(file.path.c_str(), &current) && errno != ENOENT) return fail();
            if (session_same_object(&current, &file.published) && current.changes == file.published.changes) {
                // restore() also compares the full version inside the rename
                // lock. On a race or failed sync leave the whole log for retry.
                if (!file.restore()) return fail();
            } else {
                // A previous recovery may already have restored identical
                // bytes under a fresh inode, or died just before directory sync.
                if (current.filesystem || file.base.filesystem) {
                    FileSnapshot prior;
                    if (!current.filesystem || !file.base.filesystem || !prior.capture(file.path) ||
                        file.data != prior.data || ((file.original.st_mode ^ prior.original.st_mode) & 0777))
                        conflict = true;
                }
                if (!sync_parent_directory(file.path)) return fail();
            }
        }
        if (!remove(active_)) return false;
        notice = conflict ? "Recovery conflict. Newer settings were kept." : "Interrupted settings save rolled back.";
        return true;
    }

public:
    const char *error{}, *notice{};
    SettingsJournal() = default;
    SettingsJournal(const SettingsJournal &) = delete;
    SettingsJournal &operator=(const SettingsJournal &) = delete;
    ~SettingsJournal() { release(); }
    void release() {
        if (lock_ >= 0) close(lock_);
        lock_ = -1;
    }

    bool begin(bool startup) {
        char dir[256];
        if (session_profile_path(getenv("HOME"), dir, 1)) return fail();
        std::string prefix = std::string(dir) + "/.settings";
        active_ = prefix + ".journal";
        committed_ = prefix + ".committed";
        lock_ = open((prefix + ".lock").c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0600);
        struct stat st{};
        if (lock_ < 0 || fstat(lock_, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid()) return fail();
        if (flock(lock_, LOCK_EX | LOCK_NB)) return fail("Settings busy. Retry after the other save finishes.");
        auto ui = ProfileIO::profile_directory();
        paths_ = {ui + "/appearance.conf", ui + "/terminal.conf", std::string(dir) + "/session.conf",
                  XdgRegistry::defaults_path()};
        FileSnapshot pending, done;
        constexpr off_t limit = 4 * MaxProfile + 4096;
        if (!pending.capture(active_, limit) || !done.capture(committed_, limit) ||
            (pending.base.filesystem && done.base.filesystem)) return fail(Invalid);
        if (!pending.base.filesystem && !done.base.filesystem) return true;
        if (!startup) return fail("Restart Settings to recover the previous save.");
        return done.base.filesystem ? recover(done, true) : recover(pending, false);
    }

    // Called under each publisher's lock after staging and before rename. An
    // interrupted rewrite leaves the preceding complete prefix recoverable.
    bool record(const FileSnapshot &file) {
        auto it = std::find(paths_.begin(), paths_.end(), file.path);
        if (it == paths_.end() || !file.published.filesystem || file.path.size() >= 256) return fail();
        if (bytes_.empty()) {
            // On first use .config and szpontos may themselves be new entries.
            std::string config = std::string(getenv("HOME")) + "/.config";
            if (!sync_parent_directory(config) || !sync_parent_directory(config + "/szpontos")) return fail();
            bytes_ = "SZPSET01";
            put(bytes_, geteuid());
        }
        put(bytes_, it - paths_.begin());
        put(bytes_, file.path.size()); put(bytes_, file.data.size()); put(bytes_, file.original.st_mode & 0777);
        put_version(bytes_, file.base); put_version(bytes_, file.published);
        bytes_ += file.path;
        bytes_ += file.data;
        put(bytes_, checksum(bytes_));
        if (!replace_text(active_, bytes_, 0600, version_, version_) || !sync_parent_directory(active_)) return fail();
        bytes_.resize(bytes_.size() - 8);
        return true;
    }

    bool commit() {
        if (!version_.filesystem) return true;
        if (szpont_publish_file(active_.c_str(), committed_.c_str(), RENAME_NOREPLACE, &version_, nullptr))
            return fail();
        // Once visible, never undo a commit even if its durability is uncertain.
        if (!sync_parent_directory(committed_) || !remove(committed_))
            error = "Settings committed. Journal sync failed; restart Settings.";
        return true;
    }
    bool discard() { return !version_.filesystem || remove(active_); }
};
