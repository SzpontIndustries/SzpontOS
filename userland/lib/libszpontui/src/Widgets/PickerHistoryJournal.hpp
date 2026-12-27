#pragma once

// Included in Controls.cpp's private namespace. One intent per locked profile;
// the fsynced staging file is the payload, never a path supplied by the record.
struct PickerJournal {
    enum Kind : uint64_t { Add, Remove, Clear, Enable, Disable, OpenView, SaveView };
    struct Record {
        uint64_t format, account, operation, epoch;
        file_version_t parent, original, staged;
        uint64_t nonce, checksum;

        uint64_t digest() const {
            uint64_t hash = 14695981039346656037ULL;
            auto bytes = reinterpret_cast<const unsigned char *>(this);
            for (size_t i = 0; i < offsetof(Record, checksum); ++i)
                hash = (hash ^ bytes[i]) * 1099511628211ULL;
            return hash;
        }
    } record{};

    const PickerViewProfile &profile;
    const std::string name, path, marker;
    ProfileIO::ProfileFile target, journal;
    file_version_t version{}, intent{};
    static constexpr uint64_t format = 0x31524a4b505a53ULL;

    PickerJournal(const PickerViewProfile &p, const std::string &key)
        : profile(p), name(key), path(p.directory + "/" + key + ".conf"),
          marker(p.directory + "/." + key + ".pending.conf"), target(key), journal("." + key + ".pending") {}

    std::string stage() const {
        char suffix[24];
        snprintf(suffix, sizeof(suffix), "/.fp-%016lx", (unsigned long)record.nonce);
        return profile.directory + suffix;
    }

    bool owned(int fd, bool private_file = true) const {
        struct stat st{};
        return !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == profile.account &&
               st.st_nlink == 1 && !(st.st_mode & (private_file ? 077 : 022));
    }

    bool valid() const {
        if (record.format != format || record.account != profile.account || record.checksum != record.digest() ||
            !PickerIdentity::same(record.parent, profile.pinned) || !record.staged.filesystem ||
            record.staged.filesystem != record.parent.filesystem ||
            (record.original.filesystem && record.original.filesystem != record.parent.filesystem) ||
            PickerIdentity::same(record.staged, record.original) ||
            (!record.original.filesystem && !picker_revision(record.original, {}))) return false;
        if (name == "file-picker-open") return record.operation == OpenView && !record.epoch;
        if (name == "file-picker-save") return record.operation == SaveView && !record.epoch;
        return name == "file-picker-recent-" + std::to_string(profile.account) && record.operation <= Disable;
    }

    static bool matches(const std::string &file, const file_version_t &expected) {
        file_version_t now{};
        if (szpont_lversion(file.c_str(), &now)) return errno == ENOENT && !expected.filesystem;
        return picker_revision(now, expected);
    }

    // All mutations use the same observation of the parent, marker and target.
    bool change(const std::string &source, const file_version_t &token, bool install) const {
        for (int i = 0; i < 4; ++i) {
            auto tree = szpont_tree_epoch();
            file_version_t parent{};
            if (!profile.attached() || szpont_lversion(profile.directory.c_str(), &parent) ||
                !PickerIdentity::same(parent, record.parent) || !matches(marker, intent) ||
                !matches(path, version)) return false;
            if (!szpont_publish_sibling(source.c_str(), install ? path.c_str() : nullptr, &token,
                                        install && version.filesystem ? &version : nullptr, &parent, tree)) return true;
            if (errno != EAGAIN) break;
        }
        return false;
    }

    PickerSaveResult finish() {
        auto result = sync_picker(profile, name, record.parent, version);
        if (result.state != ProfileSave::Saved) return result;
        if (!change(marker, intent, false)) return {ProfileSave::Indeterminate, EIO};
        intent = {};
        return sync_picker(profile, name, record.parent, version);
    }

    template<class Load, class Validate>
    ProfileRead open(Load load, Validate validate) {
        if (!profile.attached() || target.open_locked(true) != ProfileRead::Loaded || !profile.attached())
            return ProfileRead::Unreadable;
        auto snapshot = [&] {
            version = {};
            return target.snapshot([&](int fd, const std::string &) {
                return owned(fd, false) && !fversion(fd, &version) && load(fd);
            });
        };
        auto state = snapshot();
        if (state != ProfileRead::Loaded && state != ProfileRead::Missing) return state;
        if (journal.open_locked(true) != ProfileRead::Loaded) return ProfileRead::Unreadable;
        auto pending = journal.snapshot([&](int fd, const std::string &) {
            struct stat st{};
            return owned(fd) && !fstat(fd, &st) && st.st_size == sizeof(record) &&
                   !fversion(fd, &intent) && read(fd, &record, sizeof(record)) == sizeof(record) && valid();
        });
        if (!profile.attached()) return ProfileRead::Conflict;
        if (pending == ProfileRead::Missing) return state;
        if (pending != ProfileRead::Loaded) return pending;

        const auto temp = stage();
        const bool original = picker_revision(version, record.original);
        const bool installed = picker_revision(version, record.staged);
        if (!original && (!version.filesystem || PickerIdentity::same(version, record.original) ||
            (!installed && PickerIdentity::same(version, record.staged)) || !validate(record, -1)))
            return ProfileRead::Conflict;
        if (original || !matches(temp, {})) {
            if (installed) return ProfileRead::Conflict;
            int fd = ::open(temp.c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
            if (fd < 0) return ProfileRead::Unreadable;
            struct Guard { int fd; ~Guard() { close(fd); } } guard{fd};
            file_version_t opened{};
            if (!owned(fd) || fversion(fd, &opened) || !picker_revision(opened, record.staged) ||
                (original && !validate(record, fd))) return ProfileRead::Conflict;
            // A successor already passed policy validation. Only discard our
            // exact leftover stage; never install a stale list over that file.
            if (!change(temp, record.staged, original)) return ProfileRead::Conflict;
            if (original) {
                state = snapshot();
                if (state != ProfileRead::Loaded || !picker_revision(version, record.staged)) return ProfileRead::Conflict;
            }
        }
        if (finish().state != ProfileSave::Saved) return ProfileRead::Unreadable;
        // Refresh ProfileFile's compare-and-swap base for an edit immediately
        // following recovery, without dropping either writer lock.
        auto absent = journal.snapshot([](int, const std::string &) { return false; });
        return absent == ProfileRead::Missing ? state : ProfileRead::Conflict;
    }

    template<class Write, class Validate>
    PickerSaveResult publish(Kind kind, uint64_t epoch, Write write, Validate validate, bool &handed_off) {
        handed_off = false;
        record = {format, profile.account, kind, epoch, profile.pinned, version, {}, 0, 0};
        if (!profile.attached() || getentropy(&record.nonce, sizeof(record.nonce))) return {ProfileSave::Failed, EIO};
        const auto temp = stage();
        std::string message;
        int fd = ::open(temp.c_str(), O_CREAT | O_EXCL | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd < 0) return {ProfileSave::Failed, errno};
        std::unique_ptr<FILE, decltype(&fclose)> stream(fdopen(fd, "w+"), fclose);
        bool ok = stream && write(stream.get()) && !fflush(stream.get()) && !ferror(stream.get()) && !fsync(fd);
        int error = errno;
        bool known = !fversion(fd, &record.staged) && record.staged.filesystem;
        record.checksum = record.digest();
        if (ok) ok = known && owned(fd) && valid() && lseek(fd, 0, SEEK_SET) == 0 && validate(fd);
        if (stream ? fclose(stream.release()) : close(fd)) ok = false;
        if (!ok) {
            if (known) change(temp, record.staged, false);
            return {ProfileSave::Failed, error == ENOSPC ? ENOSPC : EIO};
        }
        file_version_t prepared{};
        auto result = journal.publish([&](FILE *out) { return fwrite(&record, sizeof(record), 1, out) == 1; },
            [&](const std::string &dest, int output) {
                return dest == marker && profile.attached() && matches(temp, record.staged) &&
                       matches(path, version) && !fversion(output, &prepared);
            }, message);
        error = errno;
        if (result != ProfileSave::Saved && matches(marker, {})) {
            change(temp, record.staged, false);
            return {ProfileSave::Failed, error};
        }
        // From here the queue only needs to resolve the durable intent. A
        // second process may already have resolved it by the next retry.
        if (!prepared.filesystem || !matches(marker, prepared)) return {ProfileSave::Conflict};
        handed_off = true;
        intent = prepared;
        if (result != ProfileSave::Saved || !change(temp, record.staged, true))
            return {ProfileSave::Indeterminate, EIO};
        version = record.staged;
        return finish();
    }
};
