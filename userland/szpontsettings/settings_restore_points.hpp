#pragma once

#include "settings_transfer.hpp"
#include <ctime>

namespace SettingsHistory {
using SzpontSession::FileSnapshot;
constexpr size_t capacity = 5;
constexpr size_t named_capacity = 8;
constexpr size_t slot_count = capacity + named_capacity;
constexpr auto bad_name = "Enter a configuration name (1–64 bytes, no slash or leading dot).";
constexpr auto write_failed = "Cannot confirm configuration save. Check free space and refresh.";
constexpr size_t limit = SettingsTransfer::limit + 4096;
constexpr auto unavailable = "Cannot verify restore history. Refresh and retry.";
constexpr auto invalid = "Restore point damaged or changed. Refresh and retry.";

// Private envelope around an ordinary transfer. Never serialize desktop Exec
// lines, environment variables or the contents of the desktop configuration.
struct Local {
    std::string wallpaper, shell, emulator;

    void overlay(SettingsPresets::Draft &draft) const {
        if (!wallpaper.empty()) draft.look.wallpaper = wallpaper;
        draft.term.shell = shell;
    }

    bool valid() const {
        for (auto value : {&wallpaper, &shell, &emulator}) {
            if (value->size() > 1024 || value->find_first_of("\r\n\0", 0, 3) != value->npos) return false;
            if (!value->empty() && value->front() != '/') return false;
        }
        return !shell.empty();
    }
};

struct Entry {
    std::string path;
    file_version_t version{};
    uint64_t sequence{};
    time_t when{};
    size_t slot{};
    std::string name{};

    bool named() const { return slot >= capacity; }

    std::string label() const {
        if (!sequence) return {};
        struct tm date{};
        char text[48]{};
        if (localtime_r(&when, &date)) strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S", &date);
        return (named() ? name : "#" + std::to_string(sequence)) + "   " + text;
    }
};

class Store {
    int fd_ = -1;
    file_version_t directory_{};
    std::string root_;
    Entry pending_, target_;
    FileSnapshot shortcut_log_;
    static constexpr size_t prefix = 32;
    static constexpr size_t named_prefix = prefix + 65;

    static bool owned(const struct stat &st) {
        return S_ISREG(st.st_mode) && st.st_uid == geteuid() && !(st.st_mode & 0077) && st.st_nlink == 1;
    }

    static uint64_t number(const char *p) {
        uint64_t n;
        memcpy(&n, p, sizeof(n));
        return n;
    }

    static bool header(const char *p, Entry &entry) {
        if (memcmp(p, entry.named() ? "SZNAMED1" : "SZPOINT1", 8) || number(p + 8) != geteuid() || !number(p + 16) ||
            number(p + 16) >= INT64_MAX || number(p + 24) > 253402300799ULL) return false;
        if (entry.named()) {
            size_t length = static_cast<unsigned char>(p[prefix]);
            if (length > 64) return false;
            std::string name(p + prefix + 1, length);
            if (!SettingsPresets::valid_name(name)) return false;
            entry.name = std::move(name);
        }
        entry.sequence = number(p + 16);
        entry.when = number(p + 24);
        return true;
    }

    bool attached() const {
        file_version_t now{};
        struct stat st{};
        return fd_ >= 0 && !fstat(fd_, &st) && st.st_uid == geteuid() && !(st.st_mode & 0077) &&
               !szpont_lversion(root_.c_str(), &now) && session_same_object(&directory_, &now);
    }

    bool move(const Entry &from, const Entry *to) {
        auto epoch = szpont_tree_epoch();
        file_version_t dir{};
        return attached() && !fversion(fd_, &dir) &&
            !szpont_publish_sibling(from.path.c_str(), to ? to->path.c_str() : nullptr, &from.version,
                                    to && to->version.filesystem ? &to->version : nullptr, &dir, epoch) && !fsync(fd_);
    }

public:
    Store() = default;
    Store(const Store &) = delete;
    Store &operator=(const Store &) = delete;
    ~Store() { if (fd_ >= 0) close(fd_); }
    std::vector<Entry> entries;

    // Fixed names bound both the number of committed points and abandoned
    // stages. Only read headers while listing; images can be up to 32 MiB.
    bool open_history(bool named = false) {
        if (fd_ >= 0) return false;
        auto home = getenv("HOME");
        struct stat st{};
        if (!home || *home != '/' || getuid() != geteuid() || getgid() != getegid() || lstat(home, &st) ||
            !S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0022)) return false;
        root_ = (strcmp(home, "/") ? std::string(home) : std::string{}) + "/.config/szpontos/history";
        if (!settings_config_root(home, root_.c_str(), SETTINGS_CREATE)) return false;
        fd_ = open(root_.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd_ < 0 || flock(fd_, LOCK_EX | LOCK_NB) || fversion(fd_, &directory_) || !attached()) return false;
        const auto size = named ? named_prefix : prefix;
        for (size_t i = 0; i < (named ? named_capacity : capacity); ++i) {
            Entry item{root_ + (named ? "/named-" : "/point-") + std::to_string(i)};
            item.slot = named ? capacity + i : i;
            int file = open(item.path.c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
            if (file < 0) {
                if (errno != ENOENT) return false;
                target_ = item;
                continue;
            }
            char bytes[named_prefix];
            bool ok = !fstat(file, &st) && owned(st) && !fversion(file, &item.version);
            if (ok && st.st_size >= off_t(size) && st.st_size <= off_t(limit)) {
                ok = read(file, bytes, size) == ssize_t(size);
                if (ok) header(bytes, item);
            }
            if (close(file) || !ok || !settings_matches(item.path.c_str(), &item.version)) return false;
            entries.push_back(item);
        }
        std::sort(entries.begin(), entries.end(), [](const Entry &a, const Entry &b) { return a.sequence > b.sequence; });
        if (!named && entries.size() == capacity) target_ = entries.back();
        return attached();
    }

    bool contains(const Entry &expected) const {
        for (const auto &entry : entries)
            if (expected.path == entry.path && session_same_version(&expected.version, &entry.version)) return true;
        return false;
    }

    bool erase(const Entry &entry) { return contains(entry) && move(entry, nullptr); }

    bool read_import(FileSnapshot &file) const {
        return attached() && file.capture(root_ + "/.shortcut-import", SettingsTransfer::Bindings::Interrupted::maximum) &&
            (!file.base.filesystem || owned(file.original)) && file.matches(file.base) && attached();
    }

    bool discard_import(const FileSnapshot &reviewed) {
        return reviewed.base.filesystem && reviewed.path == root_ + "/.shortcut-import" &&
            move(Entry{reviewed.path, reviewed.base}, nullptr);
    }

    // Hold the history lock from staging through the WM response. A retry
    // may replace only the exact recovery record shown to the user.
    bool stage_import(const SettingsTransfer::Bindings::Interrupted &change, const FileSnapshot *reviewed) {
        auto bytes = change.encode_record();
        if (bytes.empty() || !read_import(shortcut_log_)) return false;
        if (reviewed ? (reviewed->path != shortcut_log_.path || !reviewed->base.filesystem ||
                        !session_same_version(&reviewed->base, &shortcut_log_.base)) : !!shortcut_log_.base.filesystem)
            return false;
        FileSnapshot check;
        return settings_replace_in(shortcut_log_.path.c_str(), bytes.data(), bytes.size(), 0600, &shortcut_log_.base,
                                   &shortcut_log_.published, nullptr, nullptr, &directory_) && !fsync(fd_) &&
            read_import(check) && session_same_version(&check.base, &shortcut_log_.published) && check.data == bytes;
    }

    // A journal identifies a fixed slot, never a caller-supplied pathname.
    bool current(size_t slot, const file_version_t &version) const {
        for (const auto &entry : entries)
            if (entry.slot == slot && entry.sequence && session_same_version(&entry.version, &version))
                return attached() && settings_matches(entry.path.c_str(), &version);
        return false;
    }

    bool read_point(const Entry &entry, FileSnapshot &file, Local &local) const {
        if (!contains(entry) || !attached() || !file.capture(entry.path, limit) || !owned(file.original) ||
            !session_same_version(&file.base, &entry.version)) return false;
        auto &data = file.data;
        Entry parsed;
        parsed.slot = entry.slot;
        size_t pos = entry.named() ? named_prefix : prefix;
        if (data.size() < pos + 8 || !header(data.data(), parsed) || parsed.sequence != entry.sequence ||
            parsed.name != entry.name || parsed.when != entry.when ||
            number(data.data() + data.size() - 8) != settings_hash(data.data(), data.size() - 8)) return false;
        data.resize(data.size() - 8);
        for (auto value : {&local.wallpaper, &local.shell, &local.emulator}) {
            auto end = data.find('\n', pos);
            if (end == data.npos || end - pos > 1024) return false;
            *value = data.substr(pos, end - pos);
            pos = end + 1;
        }
        data.erase(0, pos);
        return local.valid() && attached();
    }

    bool stage(const Local &local, const std::string &transfer,
               const SettingsTransfer::Workspaces::Snapshot *workspaces = nullptr,
               const SettingsTransfer::Bookmarks::Snapshot *bookmarks = nullptr,
               const SettingsTransfer::Launcher::Snapshot *searches = nullptr,
               const SettingsTransfer::Bindings::Snapshot *keys = nullptr,
               const SettingsTransfer::Picker::Snapshot *sets = nullptr,
               const SettingsTransfer::Regions::Snapshot *regions = nullptr,
               const FileSnapshot *source = nullptr,
               const SettingsTransfer::DocumentPins::Snapshot *documents = nullptr) {
        if (documents && !documents->matches()) return false;
        if (regions && !regions->matches()) return false;
        if (sets && !sets->matches()) return false;
        if (keys && !keys->matches()) return false;
        if (searches && !searches->matches()) return false;
        if (bookmarks && !bookmarks->file.matches(bookmarks->file.base)) return false;
        if (workspaces && !workspaces->matches()) return false;
        if (!local.valid() || transfer.empty() || !open_history()) return false;
        // Creating the undo point must not rotate out the point being restored.
        if (source && target_.path == source->path) {
            if (entries.size() < 2) return false;
            target_ = entries[entries.size() - 2];
        }
        return stage_bytes(local, transfer, {}, time(nullptr));
    }

    // A name is checksummed metadata, never a path. Creation only targets a
    // vacant slot; rename republishes the exact reviewed image in its slot.
    const char *save_named(const std::string &name, const Local &local, const std::string &transfer,
                           const Entry *rename = nullptr) {
        if (!SettingsPresets::valid_name(name)) return bad_name;
        if (!open_history(true)) return unavailable;
        for (const auto &entry : entries)
            if (entry.name == name) return "A configuration with this name already exists.";
        FileSnapshot original;
        Local saved;
        if (rename) {
            if (!rename->named() || !read_point(*rename, original, saved)) return invalid;
            target_ = *rename;
        } else if (target_.path.empty()) return "All eight configurations are in use. Delete one first.";
        bool staged = rename ? stage_bytes(saved, original.data, name, rename->when)
                             : stage_bytes(local, transfer, name, time(nullptr));
        if (!staged || !ready()) {
            finish(false);
            return write_failed;
        }
        return finish(true) ? nullptr : write_failed;
    }

private:
    bool stage_bytes(const Local &local, const std::string &transfer, const std::string &name, time_t when) {
        if (!local.valid() || transfer.empty()) return false;
        std::string bytes = name.empty() ? "SZPOINT1" : "SZNAMED1";
        auto put = [&](uint64_t n) { bytes.append(reinterpret_cast<const char *>(&n), sizeof(n)); };
        put(geteuid());
        put(entries.empty() ? 1 : entries.front().sequence + 1);
        put(when);
        pending_.slot = target_.slot;
        if (!name.empty()) {
            bytes += static_cast<char>(name.size());
            bytes += name;
            bytes.resize(named_prefix, '\0');
        }
        if (!header(bytes.data(), pending_)) return false;
        bytes += local.wallpaper + '\n' + local.shell + '\n' + local.emulator + '\n';
        bytes += transfer;
        put(settings_hash(bytes.data(), bytes.size()));
        pending_.path = root_ + (name.empty() ? "/.pending" : "/.named-pending");
        file_version_t previous{};
        FileSnapshot check;
        return bytes.size() <= limit && !session_probe_name(pending_.path.c_str(), &previous) && attached() &&
            settings_replace_in(pending_.path.c_str(), bytes.data(), bytes.size(), 0600, &previous,
                                &pending_.version, nullptr, nullptr, &directory_) && !fsync(fd_) &&
            check.capture(pending_.path, limit) && owned(check.original) && check.data == bytes &&
            session_same_version(&check.base, &pending_.version) && attached();
    }

public:
    bool ready() const {
        return !pending_.version.filesystem || (attached() && settings_matches(pending_.path.c_str(), &pending_.version) &&
                                               settings_matches(target_.path.c_str(), &target_.version));
    }

    bool finish(bool committed, bool uncertain = false) {
        bool ok = !pending_.version.filesystem || move(pending_, committed ? &target_ : nullptr);
        if (ok && shortcut_log_.published.filesystem && !uncertain) {
            if (!committed && shortcut_log_.base.filesystem)
                ok = attached() && shortcut_log_.restore() && !fsync(fd_);
            else ok = move(Entry{shortcut_log_.path, shortcut_log_.published}, nullptr);
        }
        if (fd_ >= 0) close(fd_);
        fd_ = -1;
        return ok;
    }
};
} // namespace SettingsHistory
