#pragma once
#include <SzpontSession/settings_recovery.h>
#include <algorithm>
#include <array>
#include <dirent.h>
#include <string>
#include <vector>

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
    struct Startup {
        settings_record_t record{};
        std::string path;
        size_t offset{};
    };
    std::vector<Startup> startup_;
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

    bool start_log() {
        if (!bytes_.empty()) return true;
        std::string config = std::string(getenv("HOME")) + "/.config";
        if (!settings_sync(config.c_str()) || !settings_sync((config + "/szpontos").c_str())) return fail();
        bytes_ = "SZPSET08";
        put(bytes_, geteuid());
        return true;
    }

    bool persist() {
        if (bytes_.size() + 8 > SETTINGS_LOG_MAX) return fail();
        put(bytes_, settings_hash(bytes_.data(), bytes_.size()));
        bool ok = replace_text(journal_.active, bytes_, 0600, journal_.version, journal_.version) &&
                  settings_sync(journal_.active);
        bytes_.resize(bytes_.size() - 8);
        return ok || fail();
    }

    // Rebind borrowed fields after string/vector reallocations. The same probe
    // and guarded undo handle live cancellation and recovery at the next login.
    settings_record_t startup_record(const Startup &change) const {
        auto r = change.record;
        r.path = change.path.c_str();
        r.data = bytes_.data() + change.offset;
        return r;
    }

    bool finish_startup(bool committed) const {
        bool ok = true;
        for (auto it = startup_.rbegin(); it != startup_.rend(); ++it) {
            auto r = startup_record(*it);
            if (!settings_startup_finish(&r, committed)) ok = false;
        }
        return ok;
    }

    // Stream even oversized, malformed logs without trusting their length fields.
    static bool archive(const char *source, const std::string &dest, const file_version_t &expected) {
        int in = open(source, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (in < 0) return false;
        struct stat st{};
        file_version_t v{};
        bool ok = !fstat(in, &st) && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
                  !(st.st_mode & 0022) && !fversion(in, &v) && session_same_object(&v, &expected) &&
                  v.changes == expected.changes && st.st_size >= 0;
        int out = ok ? open(dest.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600) : -1;
        if (out < 0) { close(in); return false; }
        char buffer[8192];
        for (off_t left = st.st_size; ok && left;) {
            ssize_t n = read(in, buffer, std::min<off_t>(left, sizeof(buffer)));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { ok = false; break; }
            for (ssize_t pos = 0; pos < n;) {
                ssize_t written = write(out, buffer + pos, n - pos);
                if (written < 0 && errno == EINTR) continue;
                if (written <= 0) { ok = false; break; }
                pos += written;
            }
            left -= n;
        }
        if (close(in) || fsync(out)) ok = false;
        return !close(out) && ok;
    }

    settings_result quarantine(const char *dir, const settings_plan_t &plan, std::string &location) {
        std::string folder = std::string(dir) + "/.recovery-XXXXXX";
        if (!mkdtemp(folder.data())) return SETTINGS_IO;
        location = folder;
        for (int i = 0; i < 3; ++i) {
            if (!plan.artifacts[i].filesystem) continue;
            const char *name = settings_artifact(&journal_, i);
            if (!archive(name, folder + strrchr(name, '/'), plan.artifacts[i])) return SETTINGS_IO;
        }
        // Persist the complete set and its directory entry before retiring any
        // source. Remove active first so a crash cannot expose it for rollback.
        if (!settings_sync_directory(folder.c_str()) || !settings_sync(folder.c_str()) ||
            !settings_unchanged(&journal_, &plan)) return SETTINGS_IO;
        for (int i = 0; i < 3; ++i) {
            if (!plan.artifacts[i].filesystem) continue;
            const char *name = settings_artifact(&journal_, i);
            if (szpont_publish_file(name, nullptr, 0, &plan.artifacts[i], nullptr) || !settings_sync(name))
                return SETTINGS_IO;
        }
        return SETTINGS_QUARANTINED;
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
    static constexpr const char *SystemOnly = "System settings only. Profile protected. Sign in again to retry recovery.";
    enum class Action { Status, Recover, Quarantine };
    struct Report {
        settings_result state = SETTINGS_IO;
        std::array<settings_file_state, SETTINGS_RECORDS> files{};
        std::array<std::string, SETTINGS_RECORDS> paths;
        std::string location;
    };

    static const char *message(settings_result result) {
        switch (result) {
        case SETTINGS_OK: return "No pending settings journal.";
        case SETTINGS_ACTIVE: return "Interrupted settings save. Run szpontsettings --recover.";
        case SETTINGS_COMMITTED: return "Settings committed. Run szpontsettings --recover to finish cleanup.";
        case SETTINGS_ROLLED_BACK: return "Interrupted settings save rolled back.";
        case SETTINGS_CONFLICT: return "Recovery conflict. Newer settings were kept.";
        case SETTINGS_BUSY: return "Settings busy. Retry after the other save finishes.";
        case SETTINGS_INVALID: return "Invalid settings journal. Recovery data retained. Run szpontsettings --status.";
        case SETTINGS_PENDING: return "Restart Settings to recover the previous save.";
        case SETTINGS_OWNER: return "Unsafe settings owner or permissions. Access refused.";
        case SETTINGS_QUARANTINED: return "Journal quarantined. Current settings were kept.";
        default: return IoError;
        }
    }

    settings_result inspect(Action action, Report &report) {
        char dir[256];
        const char *home = getenv("HOME");
        if (getuid() != geteuid() || getgid() != getegid()) return report.state = SETTINGS_OWNER;
        settings_plan_t plan{};
        if (session_profile_path(home, dir, 0)) {
            if (errno != ENOENT) return report.state = errno == EACCES ? SETTINGS_OWNER : SETTINGS_IO;
            report.state = SETTINGS_OK;
            snprintf(dir, sizeof(dir), "%s/.config/szpontos", home);
        } else {
            report.state = settings_begin(&journal_, dir, home, &plan);
        }
        auto result = report.state;
        if (result == SETTINGS_BUSY || ((result == SETTINGS_OWNER || result == SETTINGS_IO) && !plan.count)) {
            free(plan.log.bytes);
            return result;
        }
        // A console login may have suppressed the account's XDG selector.
        char selector[221];
        bool selected = !settings_read_config(home, dir, selector);
        const char *xdg = *selector ? selector : session_system_only() ? nullptr : getenv("XDG_CONFIG_HOME");
        std::string root = xdg && *xdg ? xdg : std::string(home) + "/.config";
        for (int i = 0; i < SETTINGS_RECORDS; ++i) {
            if (i >= SETTINGS_COUNT && (!plan.count || !plan.paths[i][0])) break;
            auto &path = report.paths[i];
            auto &state = report.files[i];
            state = plan.states[i];
            if (plan.count && plan.paths[i][0]) path = plan.paths[i];
            else if (i == 2 || i == SETTINGS_XDG) path = std::string(dir) + settings_suffix[i];
            else {
                char viewer[64];
                path = root + settings_profile_suffix(i, viewer);
            }
            if (state != SETTINGS_UNKNOWN || i >= SETTINGS_COUNT) continue;
            struct stat st{};
            if (i == SETTINGS_XDG && !selected) state = SETTINGS_UNREADABLE;
            else if (i != 2 && i != SETTINGS_XDG && (!selected || !settings_config_root(home,
                    path.substr(0, path.rfind('/')).c_str(), SETTINGS_OPTIONAL))) state = SETTINGS_UNREADABLE;
            else if (lstat(path.c_str(), &st)) state = errno == ENOENT ? SETTINGS_ABSENT : SETTINGS_UNREADABLE;
            else if (st.st_uid != geteuid() || !S_ISREG(st.st_mode)) state = SETTINGS_FOREIGN;
            else state = SETTINGS_PRESENT;
        }
        if (action == Action::Recover) result = settings_replay(&journal_, &plan, result);
        if (action == Action::Quarantine && result == SETTINGS_INVALID)
            result = quarantine(dir, plan, report.location);
        if (result == SETTINGS_OK && !selected) result = SETTINGS_IO;
        free(plan.log.bytes);
        return result;
    }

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
        if (session_system_only()) return fail(SystemOnly);
        char dir[256];
        if (getuid() != geteuid() || getgid() != getegid()) return fail(message(SETTINGS_OWNER));
        if (session_profile_path(getenv("HOME"), dir, 1)) return fail(message(errno == EACCES ? SETTINGS_OWNER : SETTINGS_IO));
        auto root = ui.substr(0, ui.rfind('/'));
        char viewer[64];
        paths_ = {ui + "/appearance.conf", ui + "/terminal.conf", std::string(dir) + "/session.conf", defaults,
                  root + "/user-dirs.dirs", std::string(dir) + "/.settings.xdg", root + settings_suffix[SETTINGS_DESKTOP],
                  root + settings_profile_suffix(SETTINGS_VIEWER, viewer),
                  root + settings_profile_suffix(SETTINGS_CLIPBOARD, viewer),
                  root + settings_profile_suffix(SETTINGS_SEARCHES, viewer),
                  root + settings_profile_suffix(SETTINGS_SCOPE, viewer),
                  root + settings_profile_suffix(SETTINGS_SZPONTER_SEARCHES, viewer),
                  root + settings_profile_suffix(SETTINGS_TERMINAL_SEARCHES, viewer)};
        auto result = settings_open_profile(&journal_, dir, getenv("HOME"), startup);
        if (result > SETTINGS_CONFLICT) return fail(message(result));
        if (result != SETTINGS_OK) notice = message(result);
        return true;
    }

    const std::string &path(size_t index) const { return paths_[index]; }

    bool publish(FileSnapshot &file, const std::string &content, const file_version_t *directory = nullptr) {
        struct Context { SettingsJournal *journal; FileSnapshot *file; } context{this, &file};
        auto before = [](void *arg, const file_version_t *staged) -> int {
            auto &ctx = *static_cast<Context *>(arg);
            ctx.file->published = *staged;
            return ctx.journal->record(*ctx.file);
        };
        return settings_replace_in(file.path.c_str(), content.data(), content.size(), 0600,
                                   &file.base, &file.published, before, &context, directory);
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
        if (!start_log()) return false;
        size_t offset = bytes_.size();
        put(bytes_, index);
        put(bytes_, file.path.size()); put(bytes_, file.data.size()); put(bytes_, file.original.st_mode & 0777);
        put_version(bytes_, file.base); put_version(bytes_, file.published);
        bytes_ += file.path;
        bytes_ += file.data;
        if (!witness(file, index, offset)) return fail();
        return persist();
    }

    int record_startup(const std::string &path, const std::string &sibling, const file_version_t &parent,
                       const file_version_t &previous, const file_version_t &staged, const std::string *replacement) {
        if (startup_.size() >= SETTINGS_STARTUP_MAX || path.size() >= SETTINGS_PATH_MAX || sibling.size() >= 256)
            return EFBIG;
        char root[256]{};
        auto leaf = sibling.substr(sibling.rfind('/') + 1);
        if (settings_startup_path(getenv("HOME"), path.c_str(), leaf.c_str(), root) != 1 ||
            paths_[SETTINGS_DIRS] != std::string(root) + settings_suffix[SETTINGS_DIRS]) return EAGAIN;
        auto dir = std::string(root) + "/autostart";
        file_version_t named{};
        if (sibling != dir + "/" + leaf || szpont_lversion(dir.c_str(), &named) || !session_same_object(&parent, &named) ||
            !!staged.filesystem != !!replacement || (!replacement && !previous.filesystem) ||
            (previous.filesystem && previous.filesystem != parent.filesystem) ||
            (staged.filesystem && staged.filesystem != parent.filesystem)) return EAGAIN;
        for (const auto &other : startup_)
            if (path == other.path || sibling == other.record.sibling || !session_same_object(&parent, &other.record.parent))
                return EAGAIN;
        FileSnapshot file, temp;
        if (!file.capture(path) || !session_same_version(&file.base, &previous) ||
            (previous.filesystem && file.original.st_uid != geteuid()) || !temp.capture(sibling) ||
            !session_same_version(&temp.base, &staged) || (replacement && (temp.original.st_uid != geteuid() ||
            temp.data != *replacement))) return EAGAIN;
        if (!settings_sync(dir.c_str()) || !start_log()) return EIO;
        Startup change;
        change.path = path;
        auto &r = change.record;
        r.index = SETTINGS_COUNT + startup_.size();
        r.size = file.data.size();
        r.mode = file.original.st_mode & 0777;
        r.base = previous;
        r.published = staged;
        r.parent = parent;
        strcpy(r.sibling, sibling.c_str());
        if (replacement) r.witness = {0, settings_hash(temp.data.data(), temp.data.size()), temp.data.size(),
                                      temp.original.st_mode & 0777u};
        put(bytes_, r.index); put(bytes_, path.size()); put(bytes_, r.size); put(bytes_, r.mode);
        put_version(bytes_, previous); put_version(bytes_, staged); put_version(bytes_, parent);
        put(bytes_, r.witness.content); put(bytes_, r.witness.size); put(bytes_, r.witness.mode);
        bytes_ += leaf;
        bytes_ += path;
        change.offset = bytes_.size();
        bytes_ += file.data;
        if (!persist()) return EIO;
        startup_.push_back(std::move(change));
        return 0;
    }

    bool verify_startup(std::string &path) const {
        for (const auto &change : startup_) {
            auto r = startup_record(change);
            file_version_t now{};
            if (settings_startup_probe(&r, &now) != SETTINGS_PUBLISHED) {
                path = change.path;
                return false;
            }
        }
        return true;
    }

    bool commit() {
        if (!journal_.version.filesystem) return true;
        if (szpont_publish_file(journal_.active, journal_.committed, RENAME_NOREPLACE, &journal_.version, nullptr))
            return fail();
        // Once visible, never undo a commit even if its durability is uncertain.
        if (!settings_sync(journal_.committed) || !finish_startup(true) || !settings_remove(&journal_, journal_.committed))
            error = "Settings committed. Journal sync failed; restart Settings.";
        return true;
    }
    bool rollback_startup() const { return finish_startup(false); }
    bool discard() { return !journal_.version.filesystem || settings_remove(&journal_, journal_.active); }
};

} // namespace SzpontSession
