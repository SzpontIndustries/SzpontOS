#pragma once

// One outstanding rename per account, shared by Open and Save. The marker
// revision doubles as the ticket for a decision made in another event loop.
struct PickerRenameJournal : private PickerJournal {
    enum class State { Unknown, Original, Installed };
    enum class Request { Start, Inspect, Retry, Sync, Forget };
    struct Intent {
        std::string directory, from, to;
        PickerIdentity parent, source;
        file_version_t ticket{};
        State state{State::Unknown};
        bool sync_only{};

        std::string destination(const CollectedDocument &doc) const {
            const auto old_path = join_path(directory, from);
            if (S_ISDIR(source.type)) {
                if (doc.path.compare(0, old_path.size() + 1, old_path + "/")) return {};
            } else if (doc.path != old_path || !(doc.approved.parent == parent) ||
                       !doc.approved.file.same_revision(source)) return {};
            return join_path(directory, to) + doc.path.substr(old_path.size());
        }

        State inspect() const {
            const auto old_path = join_path(directory, from), new_path = join_path(directory, to);
            for (int pass = 0; pass < 4; ++pass) {
                auto epoch = szpont_tree_epoch();
                PickerIdentity folder, before, after;
                if (folder.read(directory, -1, false) || !(folder == parent)) return State::Unknown;
                int left = before.read(old_path, -1, false), right = after.read(new_path, -1, false);
                if (epoch != szpont_tree_epoch()) continue;
                if (left == ENOENT && !right && after.same_revision(source)) return State::Installed;
                if (!sync_only && !left && before.same_revision(source) && right == ENOENT &&
                    folder.same_revision(parent)) return State::Original;
                break;
            }
            return State::Unknown;
        }
    };

    explicit PickerRenameJournal(const PickerViewProfile &p)
        : PickerJournal(p, "file-picker-rename-" + std::to_string(p.account)) {}

    struct Data {
        uint64_t magic, account, sync_only, type;
        file_version_t profile, parent, source;
        char directory[256], from[128], to[128];
        uint64_t checksum;

        uint64_t digest() const {
            auto bytes = reinterpret_cast<const unsigned char *>(this);
            uint64_t hash = 14695981039346656037ULL;
            for (size_t i = 0; i < offsetof(Data, checksum); ++i)
                hash = (hash ^ bytes[i]) * 1099511628211ULL;
            return hash;
        }
    };
    static constexpr uint64_t magic = 0x31524a4e52505a53ULL;

    static bool valid(const Intent &item) {
        auto leaf = [&](const std::string &s) {
            return !s.empty() && s != "." && s != ".." && s.size() < 128 &&
                   std::none_of(s.begin(), s.end(), [](unsigned char c) { return c < 32 || c == 127 || c == '/'; }) &&
                   join_path(item.directory, s).size() < 256;
        };
        return valid_bookmark(item.directory) && leaf(item.from) && leaf(item.to) && item.from != item.to &&
               item.parent.object.filesystem && item.parent.object.inode && item.source.object.inode &&
               item.source.object.filesystem == item.parent.object.filesystem &&
               (item.source.type == S_IFREG || item.source.type == S_IFDIR) &&
               !item.parent.link.inode && !item.source.link.inode;
    }

    ProfileRead load(Intent &item, bool creating = false) {
        if (!profile.attached()) return ProfileRead::Unreadable;
        if (!creating && matches(marker, {})) return ProfileRead::Missing;
        if (journal.open_locked(true) != ProfileRead::Loaded || !profile.attached()) return ProfileRead::Unreadable;
        return journal.snapshot([&](int fd, const std::string &) {
            Data data{};
            struct stat st{};
            if (!owned(fd) || fstat(fd, &st) || st.st_size != sizeof(data) || fversion(fd, &intent) ||
                !intent.filesystem || read(fd, &data, sizeof(data)) != sizeof(data) || data.magic != magic ||
                data.account != profile.account || data.checksum != data.digest() || data.sync_only > 1 ||
                !PickerIdentity::same(data.profile, profile.pinned) || data.directory[255] || data.from[127] ||
                data.to[127] || (data.type != S_IFDIR && data.type != S_IFREG)) return false;
            item = {data.directory, data.from, data.to, {data.parent, {}, S_IFDIR},
                    {data.source, {}, mode_t(data.type)}, intent, State::Unknown, bool(data.sync_only)};
            return valid(item);
        });
    }

    bool store(Intent &item) {
        if (!valid(item) || !profile.attached()) return false;
        Data data{magic, profile.account, item.sync_only, item.source.type, profile.pinned,
                  item.parent.object, item.source.object, {}, {}, {}, 0};
        memcpy(data.directory, item.directory.data(), item.directory.size());
        memcpy(data.from, item.from.data(), item.from.size());
        memcpy(data.to, item.to.data(), item.to.size());
        data.checksum = data.digest();
        file_version_t prepared{};
        std::string error;
        auto result = journal.publish([&](FILE *out) { return fwrite(&data, sizeof(data), 1, out) == 1; },
            [&](const std::string &dest, int fd) {
                return dest == marker && profile.attached() && owned(fd) && !fversion(fd, &prepared);
            }, error);
        if (!prepared.filesystem || !matches(marker, prepared)) return false;
        item.ticket = intent = prepared;
        return result == ProfileSave::Saved;
    }

    bool pinned() const { return profile.attached() && matches(marker, intent); }

    // Refresh ProfileFile's CAS base after the first publication, while still
    // holding its lock. A failed replacement leaves the prepared intent usable.
    void mark_installed(Intent &item) {
        if (journal.snapshot([&](int fd, const std::string &) {
                file_version_t now{};
                return owned(fd) && !fversion(fd, &now) && picker_revision(now, item.ticket);
            }) == ProfileRead::Loaded) store(item);
    }

    bool flush() const {
        return sync_picker(profile, "." + name + ".pending", profile.pinned, intent).state == ProfileSave::Saved;
    }

    bool retire() const {
        for (int i = 0; i < 4; ++i) {
            auto epoch = szpont_tree_epoch();
            file_version_t parent{};
            if (!pinned() || szpont_lversion(profile.directory.c_str(), &parent) ||
                !PickerIdentity::same(parent, profile.pinned)) return false;
            if (!szpont_publish_sibling(marker.c_str(), nullptr, &intent, nullptr, &parent, epoch)) {
                int fd = ::open(profile.directory.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                if (fd < 0) return false;
                file_version_t opened{};
                bool ok = !fversion(fd, &opened) && PickerIdentity::same(opened, parent) && !fsync(fd);
                return !close(fd) && ok;
            }
            if (errno != EAGAIN) break;
        }
        return false;
    }
};
