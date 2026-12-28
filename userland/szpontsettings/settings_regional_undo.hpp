#pragma once

#include "settings_regional_profiles.hpp"
#include <optional>

namespace RegionalProfiles {

// Both the account journal and the session directory are locked, in that
// order. A pending record is never an instruction to write session.conf.
class UndoJournal {
    using Snapshot = SzpontSession::FileSnapshot;
    Snapshot current, pending;
    file_version_t directory{};

    static bool capture(Snapshot &file, const std::string &path) {
        return file.capture(path, 2048) && (!file.base.filesystem ||
            (file.original.st_uid == geteuid() && file.original.st_nlink == 1 &&
             (file.original.st_mode & 07777) == 0600));
    }

    static std::string pack(const Undo &undo, const file_version_t &prior) {
        std::string data = "SZRUNDO1";
        auto put = [&](uint64_t n) { data.append(reinterpret_cast<const char *>(&n), sizeof(n)); };
        put(geteuid());
        put(undo.parent.filesystem); put(undo.parent.inode); put(undo.parent.generation);
        for (auto v : {undo.version, prior}) {
            put(v.filesystem); put(v.inode); put(v.generation); put(v.changes);
        }
        put(undo.rows);
        auto before = encode(undo.before);
        put(before.size());
        data += before + encode(undo.after);
        put(settings_hash(data.data(), data.size()));
        return data;
    }

    bool unpack(const std::string &data, Undo &undo, file_version_t &prior) const {
        constexpr size_t header = 15 * sizeof(uint64_t);
        if (data.size() < header + 8) return false;
        auto get = [&](size_t index) {
            uint64_t n;
            memcpy(&n, data.data() + index * sizeof(n), sizeof(n));
            return n;
        };
        undo.parent = directory;
        undo.version = {get(5), get(6), get(7), get(8)};
        prior = {get(9), get(10), get(11), get(12)};
        undo.rows = get(13);
        size_t length = get(14), payload = data.size() - header - 8;
        if (length > payload || get(13) >= (1u << count) || undo.version.filesystem != directory.filesystem ||
            !parse_record(data.substr(header, length), undo.before) ||
            !parse_record(data.substr(header + length, payload - length), undo.after) ||
            pack(undo, prior) != data) return false;
        for (int i = 0; i < count; ++i)
            if ((undo.rows & (1u << i)) && undo.before[i] == undo.after[i]) return false;
        return true;
    }

    bool promote(const session_update_t &file, const file_version_t &version) const {
        auto target = file;
        if (current.path.size() >= sizeof(target.path)) return false;
        strcpy(target.path, current.path.c_str());
        return session_matches(&file, &version) && session_same_object(&directory, &file.parent) &&
            session_publish(&target, pending.path.c_str(), &pending.base, &current.base) == SESSION_UNSYNCED &&
            !fsync(file.dir) && current.matches(pending.base) && session_matches(&file, &version);
    }

public:
    std::optional<Undo> previous;
    bool invalid{};
    file_version_t revision() const { return current.base; }

    // Called only after SettingsJournal::begin has ruled out an unfinished
    // account save. Rollback can recreate the old profile with a new inode.
    bool load(const session_update_t &file, const Values &disk) {
        previous.reset();
        invalid = false;
        directory = file.parent;
        std::string path = file.path;
        path.replace(path.rfind('/'), path.npos, "/.region.undo");
        if (!session_matches(&file, &file.base) || !capture(current, path) || !capture(pending, path + ".pending"))
            return false;
        Undo record;
        file_version_t prior{};
        if (pending.base.filesystem) {
            if (!unpack(pending.data, record, prior) || !session_same_version(&prior, &current.base)) {
                invalid = true;
            } else if (session_same_version(&record.version, &file.base)) {
                if (fsync(file.dir)) return false;
                if (record.after != disk || !promote(file, file.base)) return false;
                current.base = pending.base;
                current.data = std::move(pending.data);
            } else if (!session_matches(&file, &file.base) ||
                       session_publish(&file, pending.path.c_str(), &pending.base, nullptr) != SESSION_UNSYNCED || fsync(file.dir))
                return false;
            if (!invalid) pending.base = {};
        }
        if (!invalid && current.base.filesystem) {
            // Also retry the barrier if the last rename was visible but
            // the previous instance could not confirm directory durability.
            if (fsync(file.dir)) return false;
            invalid = !unpack(current.data, record, prior) ||
                (session_same_version(&record.version, &file.base) && record.after != disk);
            if (!invalid && file.base.filesystem && record.rows) previous = std::move(record);
        }
        return current.matches(current.base) && pending.matches(pending.base) && session_matches(&file, &file.base);
    }

    bool prepare(const session_update_t &file, const Values &disk, const Values &next,
                 const std::optional<Selection> &selection) {
        if (!session_same_object(&directory, &file.parent) || !current.matches(current.base) || !pending.matches(pending.base))
            return false;
        if (selection && !selection->undo) {
            previous = Undo{disk, next, directory, {}, selection->rows};
        } else if (previous) {
            if (selection) {
                if (!session_same_version(&selection->history, &current.base) ||
                    (selection->rows & ~previous->rows)) return false;
                for (int i = 0; i < count; ++i) if (selection->rows & (1u << i))
                    if (disk[i] != previous->after[i] || next[i] != previous->before[i]) return false;
            }
            // Retire independent edits permanently, even if a subsequent
            // ordinary save happens to write the switched value again.
            unsigned original = previous->rows;
            for (int i = 0; i < count; ++i)
                if (previous->after[i] != disk[i] || disk[i] != next[i]) previous->rows &= ~(1u << i);
            if (original == previous->rows) {
                previous.reset(); // No history update for unrelated session writes.
                return true;
            }
            previous->after = next;
            if (!previous->rows) previous->before = next;
        } else if (selection) return false;
        return true;
    }

    bool stage(const session_update_t &file) {
        if (!previous) return true;
        previous->version = file.published;
        auto data = pack(*previous, current.base);
        Undo checked;
        file_version_t prior{}, expected = pending.base;
        return unpack(data, checked, prior) && session_matches(&file, &file.published) && current.matches(current.base) &&
            settings_replace_in(pending.path.c_str(), data.data(), data.size(), 0600, &expected, &pending.base,
                                nullptr, nullptr, &directory) && !fsync(file.dir) && pending.matches(pending.base) &&
            current.matches(current.base) && session_matches(&file, &file.published);
    }

    bool finish(const session_update_t &file) const {
        return !previous || promote(file, file.published);
    }
};
} // namespace RegionalProfiles
