#pragma once

// Share the picker's pinned sibling CAS, private staging names and sync/cleanup
// protocol. For sets, Record::epoch is the resulting catalogue revision.
struct PickerCollectionJournal : private PickerJournal {
    enum Change : uint64_t { Create = 1, Update, Delete, Merge, Move };
    static constexpr uint64_t magic = 0x31524a5343505a53ULL; // SZPCSJR1

    explicit PickerCollectionJournal(const PickerViewProfile &p)
        : PickerJournal(p, "file-picker-sets-" + std::to_string(p.account)) {}

    // Decoding can allocate up to the profile limit. Close even if it throws.
    struct Stage {
        int fd;
        ~Stage() { if (fd >= 0) close(fd); }
        bool matches_revision(const file_version_t &expected) const {
            file_version_t held{};
            return !fversion(fd, &held) && picker_revision(expected, held);
        }
        bool finish() {
            int result = close(fd);
            fd = -1;
            return result == 0;
        }
    };

    bool valid_record() const {
        return record.format == magic && record.account == profile.account &&
               record.checksum == record.digest() && record.epoch &&
               record.operation >= Create && record.operation <= Move &&
               PickerIdentity::same(record.parent, profile.pinned) && record.parent.filesystem &&
               record.staged.filesystem == record.parent.filesystem &&
               !PickerIdentity::same(record.staged, record.original) &&
               (record.epoch == 1 ? record.operation == Create && picker_revision(record.original, {})
                                  : record.original.filesystem == record.parent.filesystem);
    }

    static void recover(const PickerViewProfile &profile) {
        if (!profile.attached()) return;
        PickerCollectionJournal pending(profile);
        if (matches(pending.marker, {})) return;
        PickerCollections current;
        pending.resolve(current);
    }

    ProfileSave resolve(PickerCollections &current) {
        if (!profile.attached() || target.open_locked(true) != ProfileRead::Loaded ||
            !profile.attached() || journal.open_locked(true) != ProfileRead::Loaded)
            return ProfileSave::Failed;
        auto state = target.snapshot([&](int fd, const std::string &) {
            return !fversion(fd, &version) && version.filesystem && PickerCollections::load(fd, current);
        });
        if (state != ProfileRead::Loaded && state != ProfileRead::Missing) return ProfileSave::Conflict;
        current.version = version;
        auto pending = journal.snapshot([&](int fd, const std::string &) {
            struct stat st{};
            return owned(fd) && !fstat(fd, &st) && st.st_size == sizeof(record) &&
                   !fversion(fd, &intent) && intent.filesystem &&
                   read(fd, &record, sizeof(record)) == sizeof(record) && valid_record();
        });
        if (!profile.attached()) return ProfileSave::Conflict;
        if (pending == ProfileRead::Missing) return ProfileSave::Saved;
        if (pending != ProfileRead::Loaded) return ProfileSave::Conflict;

        const auto temp = stage();
        if (picker_revision(version, record.original)) {
            if (current.revision != record.epoch - 1) return ProfileSave::Conflict;
            int fd = ::open(temp.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
            if (fd < 0) return ProfileSave::Conflict;
            Stage input{fd};
            PickerCollections next;
            bool ok = !fversion(fd, &next.version) && picker_revision(next.version, record.staged) &&
                      PickerCollections::load(fd, next) && next.revision == record.epoch &&
                      input.matches_revision(record.staged);
            if (!input.finish() || !ok) return ProfileSave::Conflict;
            size_t added = 0, removed = 0;
            for (const auto &item : next.sets) added += !current.sets.count(item.first);
            for (const auto &item : current.sets) removed += !next.sets.count(item.first);
            if (record.operation == Merge || record.operation == Move) {
                // Moving the last entry can retire the source and create the
                // destination in the same publication.
                if (current.sets.empty() || next.sets.empty() || added > 1 ||
                    removed > size_t(record.operation == Move)) return ProfileSave::Conflict;
            } else if (added != (record.operation == Create) || removed != (record.operation == Delete) ||
                       (record.operation == Update && next.sets.empty())) return ProfileSave::Conflict;
            // The marker itself may have been installed without a confirmed sync.
            int dir = ::open(profile.directory.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
            if (dir < 0) return ProfileSave::Indeterminate;
            file_version_t parent{};
            ok = !fversion(dir, &parent) && PickerIdentity::same(parent, record.parent) && !fsync(dir);
            if (close(dir) || !ok) return ProfileSave::Indeterminate;
            if (!change(temp, record.staged, true)) return ProfileSave::Indeterminate;
            version = record.staged;
            current = std::move(next);
        } else if (picker_revision(version, record.staged)) {
            if (current.revision != record.epoch || !matches(temp, {})) return ProfileSave::Conflict;
        } else {
            // A newer independent publication wins. Retire only our exact stage.
            if (current.revision <= record.epoch || PickerIdentity::same(version, record.original) ||
                PickerIdentity::same(version, record.staged)) return ProfileSave::Conflict;
            if (!matches(temp, {}) && !change(temp, record.staged, false)) return ProfileSave::Conflict;
        }
        if (finish().state != ProfileSave::Saved) return ProfileSave::Indeterminate;
        // Reset the marker CAS base before a subsequent edit under these locks.
        return journal.snapshot([](int, const std::string &) { return false; }) == ProfileRead::Missing
            ? ProfileSave::Saved : ProfileSave::Conflict;
    }

    template<class Validate>
    ProfileSave save(Change kind, PickerCollections &next, const std::string &bytes, Validate validate) {
        record = {magic, profile.account, kind, next.revision, profile.pinned, version, {}, 0, 0};
        if (!profile.attached() || getentropy(&record.nonce, sizeof(record.nonce))) return ProfileSave::Failed;
        const auto temp = stage();
        int fd = ::open(temp.c_str(), O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd < 0) return ProfileSave::Failed;
        Stage output{fd};
        size_t pos = 0;
        while (pos < bytes.size()) {
            auto n = write(fd, bytes.data() + pos, bytes.size() - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            pos += n;
        }
        bool ok = pos == bytes.size() && !fsync(fd);
        bool known = !fversion(fd, &record.staged) && record.staged.filesystem;
        record.checksum = record.digest();
        PickerCollections check;
        ok = ok && known && valid_record() && lseek(fd, 0, SEEK_SET) == 0 &&
             PickerCollections::load(fd, check, &bytes) && check.revision == next.revision &&
             output.matches_revision(record.staged);
        if (!output.finish() || !ok) {
            if (known) change(temp, record.staged, false);
            return ProfileSave::Failed;
        }
        std::string message;
        file_version_t prepared{};
        auto status = journal.publish([&](FILE *out) { return fwrite(&record, sizeof(record), 1, out) == 1; },
            [&](const std::string &dest, int output) {
                return dest == marker && validate() && profile.attached() && matches(temp, record.staged) &&
                       matches(path, version) && owned(output) && !fversion(output, &prepared);
            }, message);
        if (status != ProfileSave::Saved && matches(marker, {})) {
            change(temp, record.staged, false);
            return ProfileSave::Failed;
        }
        if (!prepared.filesystem || !matches(marker, prepared)) return ProfileSave::Conflict;
        intent = prepared;
        if (status != ProfileSave::Saved || !change(temp, record.staged, true)) return ProfileSave::Indeterminate;
        next.version = version = record.staged;
        return finish().state;
    }
};
