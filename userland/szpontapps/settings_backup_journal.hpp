#pragma once

#include "settings_restore_points.hpp"
#include "settings_backup_snapshot.hpp"

namespace SettingsBackup {
enum class State { Empty, Pending, Unsynced, Conflict, PointChanged, Unavailable, Invalid, Complete, Discarded, Failed };

// One outstanding export per account. The picker and the recovery buttons
// never hold this lock across user interaction; buttons carry the log version.
class Journal {
    using FileSnapshot = SzpontSession::FileSnapshot;
    int lock = -1, dir = -1;
    std::string root, log, parent, sibling;
    file_version_t owner{}, directory{}, expected{}, staged{};
    file_version_t source{};
    size_t slot{};
    bool ready = false, valid_record = false;

    bool valid_payload(const Selection *selection = nullptr) const {
        std::string preset;
        SettingsTransfer::Mime::Registry::Choices choices;
        SettingsTransfer::DocumentPins::Section pins;
        SettingsTransfer::Calc::Section formats;
        if (!SettingsTransfer::unpack(bytes, preset, choices, nullptr, nullptr, nullptr, nullptr, nullptr,
                nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
                nullptr, nullptr, &pins, &formats)) return false;
        // Verify consent at handoff. Recovery uses only the checksummed image,
        // never a fresh profile or a later selection made in the picker.
        return !selection || (selection->calc_mask == formats.mask && selection->documents == bool(pins) &&
            (!pins || (selection->positions == SettingsTransfer::DocumentPins::with_positions(*pins) &&
             pins->size() == size_t(std::count(selection->document_marks.begin(), selection->document_marks.end(), true)))));
    }

    bool paths() {
        char folder[256];
        constexpr size_t suffix = sizeof(".szsettings") - 1;
        if (path.size() >= 256 || path.size() <= suffix || path.front() != '/' ||
            strcasecmp(path.c_str() + path.size() - suffix, ".szsettings") ||
            path.find_first_of("\r\n\0", 0, 3) != std::string::npos ||
            path.find("//") != std::string::npos || path.find("/../") != std::string::npos ||
            path.find("/./") != std::string::npos || !settings_parent(path.c_str(), folder)) return false;
        parent = folder;
        sibling = (parent == "/" ? "" : parent) + "/.szbackup-" + std::to_string(geteuid()) + "-" +
                  std::to_string(settings_hash(path.data(), path.size()));
        return sibling.size() < 256 && directory.filesystem;
    }

    std::string encode() const {
        std::string data = source.filesystem ? "SZBAK002" : "SZBAK001";
        auto put = [&](uint64_t n) { data.append(reinterpret_cast<const char *>(&n), sizeof(n)); };
        put(geteuid());
        put(ready);
        for (auto v : {directory, expected, staged}) {
            put(v.filesystem); put(v.inode); put(v.generation); put(v.changes);
        }
        if (source.filesystem) {
            put(slot);
            put(source.filesystem); put(source.inode); put(source.generation); put(source.changes);
        }
        data += path + '\n' + bytes;
        put(settings_hash(data.data(), data.size()));
        return data;
    }

    bool decode(const std::string &data) {
        bool point = !data.compare(0, 8, "SZBAK002");
        size_t header = 8 + (point ? 19 : 14) * sizeof(uint64_t);
        auto end = data.find('\n', header);
        if (end == std::string::npos || end + 9 >= data.size()) return false;
        size_t offset = 16;
        auto get = [&] {
            uint64_t n;
            memcpy(&n, data.data() + offset, sizeof(n));
            offset += sizeof(n);
            return n;
        };
        ready = get();
        for (auto v : {&directory, &expected, &staged}) *v = {get(), get(), get(), get()};
        if (point) {
            slot = get();
            source = {get(), get(), get(), get()};
            if (!source.filesystem || slot >= SettingsHistory::slot_count) return false;
        }
        path = data.substr(header, end - header);
        bytes = data.substr(end + 1, data.size() - end - 9);
        return paths() && valid_payload() && (!ready || staged.filesystem) &&
               !session_same_object(&expected, &staged) && encode() == data;
    }

    bool attached() const {
        file_version_t now{};
        return !szpont_lversion(root.c_str(), &now) && session_same_object(&owner, &now) &&
               settings_matches(log.c_str(), &version);
    }

    bool persist() {
        auto data = encode();
        return attached() && settings_replace_in(log.c_str(), data.data(), data.size(), 0600, &version,
                                                 &version, nullptr, nullptr, &owner) && !fsync(lock) && attached();
    }

    bool open_parent() {
        if (dir < 0) dir = open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        file_version_t current{};
        return dir >= 0 && !fversion(dir, &current) && session_same_object(&current, &directory);
    }

    static bool private_file(const FileSnapshot &file) {
        return file.original.st_uid == geteuid() && !(file.original.st_mode & 0077) && file.original.st_nlink == 1;
    }

    bool verified(const std::string &name) const {
        FileSnapshot file;
        return staged.filesystem && file.capture(name, SettingsTransfer::limit) && private_file(file) &&
               session_same_version(&file.base, &staged) && file.data == bytes;
    }

    // Compare both names within one directory revision. Equal bytes at a
    // different inode are not proof of our publication.
    State inspect() {
        if (!open_parent()) return State::Conflict;
        file_version_t before{}, after{}, src{}, dst{};
        auto epoch = szpont_tree_epoch();
        if (fversion(dir, &before) || session_probe_name(sibling.c_str(), &src) ||
            session_probe_name(path.c_str(), &dst)) return State::Unavailable;
        State state = State::Conflict;
        if (ready && session_same_version(&dst, &staged) && !session_same_object(&src, &staged) && verified(path))
            state = State::Unsynced;
        else if (session_same_version(&dst, &expected) &&
                 ((!ready && !src.filesystem) || (session_same_version(&src, &staged) && verified(sibling))))
            state = State::Pending;
        if (fversion(dir, &after) || !session_same_version(&before, &after) ||
            !settings_matches(parent.c_str(), &after) || epoch != szpont_tree_epoch()) return State::Unavailable;
        return state;
    }

    bool move_stage(bool publish, const SettingsHistory::Store *history = nullptr) const {
        auto epoch = szpont_tree_epoch();
        file_version_t now{};
        return attached() && !fversion(dir, &now) && session_same_object(&directory, &now) &&
               (!publish || !source.filesystem || (history && history->current(slot, source))) &&
               !szpont_publish_sibling(sibling.c_str(), publish ? path.c_str() : nullptr, &staged,
                                       publish && expected.filesystem ? &expected : nullptr, &now, epoch);
    }

    State retire(State result) {
        auto epoch = szpont_tree_epoch();
        file_version_t now{};
        if (!attached() || fversion(lock, &now) || szpont_publish_sibling(log.c_str(), nullptr, &version,
            nullptr, &now, epoch) || fsync(lock)) return State::Failed;
        return result;
    }

public:
    std::string path, bytes;
    file_version_t version{};
    Journal() = default;
    Journal(const Journal &) = delete;
    Journal &operator=(const Journal &) = delete;
    ~Journal() {
        if (dir >= 0) close(dir);
        if (lock >= 0) close(lock);
    }

    State load(bool create = false) {
        const char *home = getenv("HOME");
        struct stat st{};
        if (!home || *home != '/' || getuid() != geteuid() || lstat(home, &st) || !S_ISDIR(st.st_mode) ||
            st.st_uid != geteuid() || (st.st_mode & 0022)) return State::Unavailable;
        root = (strcmp(home, "/") ? std::string(home) : std::string{}) + "/.config/szpontos/exports";
        if (!settings_config_root(home, root.c_str(), create ? SETTINGS_CREATE : SETTINGS_OPTIONAL))
            return State::Unavailable;
        log = root + "/.backup.journal";
        lock = open(root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (!create && lock < 0 && errno == ENOENT) return State::Empty;
        FileSnapshot file;
        if (lock < 0 || fstat(lock, &st) || st.st_uid != geteuid() || (st.st_mode & 0077) ||
            flock(lock, LOCK_EX | LOCK_NB) || fversion(lock, &owner) || !settings_matches(root.c_str(), &owner) ||
            !file.capture(log, SettingsTransfer::limit + 512)) return State::Unavailable;
        if (!file.base.filesystem) return State::Empty;
        if (!private_file(file)) return State::Invalid;
        version = file.base;
        valid_record = decode(file.data);
        if (!valid_record) {
            path.clear();
            return State::Invalid;
        }
        auto state = inspect();
        if (state == State::Pending && source.filesystem) {
            SettingsHistory::Store history;
            if (!history.open_history(slot >= SettingsHistory::capacity)) return State::Unavailable;
            if (!history.current(slot, source)) return State::PointChanged;
        }
        return state;
    }

    State begin(const SzpontUI::FilePicker::SaveTarget &target, const Snapshot &image) {
        return begin(target.path, image.bytes, target.version.value_or(file_version_t{}), target.parent, nullptr, &image.selected);
    }

    bool relocatable() const { return valid_record && !source.filesystem; }

    // Keep the old log recoverable until its atomic replacement. An uncertain
    // rename (including an already visible but unsynced file) cannot be moved.
    State relocate(const SzpontUI::FilePicker::SaveTarget &target) {
        if (!relocatable() || !attached()) return State::Unavailable;
        auto state = inspect();
        if (state != State::Pending) return state;
        if (ready) {
            ready = false;
            if (!persist()) return State::Failed;
        }
        file_version_t absent{};
        if (!settings_matches(sibling.c_str(), &absent) &&
            (!verified(sibling) || !move_stage(false) || fsync(dir))) return State::Failed;
        if (inspect() != State::Pending || !settings_matches(sibling.c_str(), &absent)) return State::Unavailable;
        close(dir);
        dir = -1;
        staged = {};
        path = target.path;
        expected = target.version.value_or(file_version_t{});
        directory = target.parent;
        if (!paths()) return State::Failed;
        state = inspect();
        if (state != State::Pending) return state;
        return persist() ? finish() : State::Failed;
    }

    State begin(const std::string &name, const std::string &data, file_version_t base, file_version_t folder,
                const SettingsHistory::Entry *point = nullptr, const Selection *selection = nullptr) {
        if (point) {
            if (!point->version.filesystem || point->slot >= SettingsHistory::slot_count) return State::PointChanged;
            source = point->version;
            slot = point->slot;
        }
        path = name;
        bytes = data;
        expected = base;
        directory = folder;
        if (version.filesystem || !paths() || !valid_payload(selection)) return State::Failed;
        auto state = inspect();
        if (state != State::Pending) return state;
        if (!persist()) return State::Failed;
        valid_record = true;
        return finish();
    }

    State finish() {
        if (!valid_record || !attached() || fsync(lock)) return State::Failed;
        State state = inspect();
        if (state == State::Pending && !ready) {
            // Record the inode before the hidden sibling becomes visible. Only
            // this pre-publication phase may rebuild a missing sibling.
            file_version_t absent{}, created{};
            if (settings_matches(sibling.c_str(), &absent)) {
                auto witness = [](void *ctx, const file_version_t *v) -> int {
                    auto &journal = *static_cast<Journal *>(ctx);
                    journal.staged = *v;
                    return journal.persist();
                };
                if (!settings_replace_in(sibling.c_str(), bytes.data(), bytes.size(), 0600, &absent,
                                         &created, witness, this, &directory)) return inspect();
            }
            if (!verified(sibling) || fsync(dir)) return State::Pending;
            ready = true;
            if (!persist()) return State::Failed;
            state = inspect();
        }
        if (state == State::Pending) {
            // Pin the history directory through publication, including retries.
            // Already published files only need sync, even after point rotation.
            SettingsHistory::Store history;
            if (source.filesystem && !history.open_history(slot >= SettingsHistory::capacity)) return State::Unavailable;
            if (!move_stage(true, &history) && source.filesystem && !history.current(slot, source))
                return State::PointChanged;
            state = inspect();
        }
        if (state != State::Unsynced || fsync(dir)) return state;
        state = inspect();
        return state == State::Unsynced ? retire(State::Complete) : state;
    }

    State discard() {
        // Never remove the destination, even if the rename already succeeded.
        if (!version.filesystem) return State::Failed;
        if (valid_record && open_parent() && verified(sibling) && (!move_stage(false) || fsync(dir)))
            return State::Failed;
        return retire(State::Discarded);
    }
};
} // namespace SettingsBackup
