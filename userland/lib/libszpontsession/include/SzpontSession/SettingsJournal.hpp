#pragma once
#include <SzpontSession/settings_recovery.h>
#include <algorithm>
#include <array>
#include <dirent.h>
#include <string>

namespace SzpontSession {

inline bool replace_text(const std::string &path, const std::string &content, mode_t mode,
                         const file_version_t &expected, file_version_t &published) {
    return settings_replace(path.c_str(), content.data(), content.size(), mode, &expected, &published);
}

struct FileSnapshot {
    std::string path, data;
    struct stat original{};
    file_version_t base{}, published{};

    bool matches(const file_version_t &expected) const { return settings_matches(path.c_str(), &expected); }

    bool capture(const std::string &name, off_t limit = SETTINGS_MAX) {
        settings_snapshot_t snap;
        if (!settings_capture(name.c_str(), limit, &snap)) return false;
        path = name;
        base = snap.version;
        original = snap.st;
        data.assign(snap.bytes ? snap.bytes : "", original.st_size);
        free(snap.bytes);
        return true;
    }

    bool restore() const {
        return settings_restore(path.c_str(), data.data(), data.size(), original.st_mode, !!base.filesystem, &published);
    }
};

class SettingsJournal {
    settings_journal_t journal_{};
    settings_proof_t proof_{};
    unsigned recorded_{};
    std::string bytes_;
    std::array<std::string, SETTINGS_COUNT> paths_;
    static constexpr const char *IoError = "Settings journal I/O failed. Check disk space and permissions.";
    // Fixed-width little endian on SzpontOS x86_64. Never serialize struct padding.
    static void put(std::string &out, uint64_t value) {
        out.append(reinterpret_cast<const char *>(&value), sizeof(value));
    }
    static void put_version(std::string &out, const file_version_t &v) {
        put(out, v.filesystem); put(out, v.inode); put(out, v.generation); put(out, v.changes);
    }

    bool fail(const char *reason = IoError) {
        error = reason;
        return false;
    }

    // Publishers expose the staged version before rename, sometimes after
    // closing the write-only fd. Locate that exact sibling under their lock.
    bool witness(const FileSnapshot &file, size_t index, size_t offset) {
        const auto parent = file.path.substr(0, file.path.rfind('/'));
        DIR *dir = opendir(parent.c_str());
        if (!dir) return false;
        FileSnapshot staged;
        bool found = false;
        while (auto entry = readdir(dir)) {
            if (entry->d_name[0] != '.') continue;
            auto path = parent + "/" + entry->d_name;
            if (!settings_matches(path.c_str(), &file.published)) continue;
            found = staged.capture(path) && session_same_object(&staged.base, &file.published) &&
                    staged.base.changes == file.published.changes;
            break;
        }
        if (closedir(dir) || !found) return false;
        proof_.files[index] = {settings_hash(bytes_.data() + offset, bytes_.size() - offset),
                               settings_hash(staged.data.data(), staged.data.size()), staged.data.size(),
                               staged.original.st_mode & 0777u};
        proof_.checksum = settings_hash(reinterpret_cast<const char *>(proof_.files), sizeof(proof_.files));
        file_version_t prior{};
        if (szpont_lversion(journal_.proof, &prior) && errno != ENOENT) return false;
        return settings_replace(journal_.proof, reinterpret_cast<const char *>(&proof_), sizeof(proof_),
                                0600, &prior, &prior) && settings_sync(journal_.proof);
    }

public:
    const char *error{}, *notice{};
    SettingsJournal() { journal_.lock = -1; }
    SettingsJournal(const SettingsJournal &) = delete;
    SettingsJournal &operator=(const SettingsJournal &) = delete;
    ~SettingsJournal() { release(); }
    void release() {
        if (journal_.lock >= 0) close(journal_.lock);
        journal_.lock = -1;
    }

    bool begin(bool startup, const std::string &ui, const std::string &defaults) {
        char dir[256];
        if (session_profile_path(getenv("HOME"), dir, 1)) return fail();
        auto root = ui.substr(0, ui.rfind('/'));
        paths_ = {ui + "/appearance.conf", ui + "/terminal.conf", std::string(dir) + "/session.conf", defaults,
                  root + "/user-dirs.dirs", std::string(dir) + "/.settings.xdg"};
        switch (settings_begin(&journal_, dir, getenv("HOME"), startup)) {
        case SETTINGS_OK: return true;
        case SETTINGS_ROLLED_BACK: notice = "Interrupted settings save rolled back."; return true;
        case SETTINGS_CONFLICT: notice = "Recovery conflict. Newer settings were kept."; return true;
        case SETTINGS_BUSY: return fail("Settings busy. Retry after the other save finishes.");
        case SETTINGS_INVALID: return fail("Invalid settings journal. Recovery data retained.");
        case SETTINGS_PENDING: return fail("Restart Settings to recover the previous save.");
        default: return fail();
        }
    }

    const std::string &path(size_t index) const { return paths_[index]; }

    bool publish(FileSnapshot &file, const std::string &content) {
        struct Context { SettingsJournal *journal; FileSnapshot *file; } context{this, &file};
        auto before = [](void *arg, const file_version_t *staged) -> int {
            auto &ctx = *static_cast<Context *>(arg);
            ctx.file->published = *staged;
            return ctx.journal->record(*ctx.file);
        };
        return settings_replace_checked(file.path.c_str(), content.data(), content.size(), 0600,
                                        &file.base, &file.published, before, &context);
    }

    // Called under each publisher's lock after staging and before rename. An
    // interrupted rewrite leaves the preceding complete prefix recoverable.
    bool record(const FileSnapshot &file) {
        auto it = std::find(paths_.begin(), paths_.end(), file.path);
        if (it == paths_.end() || !file.published.filesystem || file.path.size() >= 256) return fail();
        size_t index = it - paths_.begin();
        if (index != 2 && index != SETTINGS_XDG) {
            auto parent = file.path.substr(0, file.path.rfind('/'));
            if (!settings_config_root(getenv("HOME"), parent.c_str(), SETTINGS_EXISTING) ||
                (index == 3 && file.path != parent + "/szpontos-mimeapps.list")) return fail();
        }
        if (recorded_ & (1u << index)) return fail();
        recorded_ |= 1u << index;
        if (bytes_.empty()) {
            // On first use .config and szpontos may themselves be new entries.
            std::string config = std::string(getenv("HOME")) + "/.config";
            if (!settings_sync(config.c_str()) || !settings_sync((config + "/szpontos").c_str())) return fail();
            bytes_ = "SZPSET02";
            put(bytes_, geteuid());
        }
        size_t offset = bytes_.size();
        put(bytes_, index);
        put(bytes_, file.path.size()); put(bytes_, file.data.size()); put(bytes_, file.original.st_mode & 0777);
        put_version(bytes_, file.base); put_version(bytes_, file.published);
        bytes_ += file.path;
        bytes_ += file.data;
        if (!witness(file, index, offset)) return fail();
        put(bytes_, settings_hash(bytes_.data(), bytes_.size()));
        if (!replace_text(journal_.active, bytes_, 0600, journal_.version, journal_.version) ||
            !settings_sync(journal_.active)) return fail();
        bytes_.resize(bytes_.size() - 8);
        return true;
    }

    bool commit() {
        if (!journal_.version.filesystem) return true;
        if (szpont_publish_file(journal_.active, journal_.committed, RENAME_NOREPLACE, &journal_.version, nullptr))
            return fail();
        // Once visible, never undo a commit even if its durability is uncertain.
        if (!settings_sync(journal_.committed) || !settings_remove(&journal_, journal_.committed))
            error = "Settings committed. Journal sync failed; restart Settings.";
        return true;
    }
    bool discard() { return !journal_.version.filesystem || settings_remove(&journal_, journal_.active); }
};

} // namespace SzpontSession
