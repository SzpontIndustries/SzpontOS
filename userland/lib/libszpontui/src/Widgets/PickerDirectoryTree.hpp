// Private to Controls.cpp. The plan crosses the worker mailbox by value;
// descriptors belong only to a single traversal on the I/O thread.
struct PickerDirectoryTree {
    enum class Operation { Review, Apply, Undo };
    struct Node {
        std::string name, path;
        PickerIdentity identity;
    };
    struct Directory {
        int fd{-1};
        Directory() = default;
        Directory(const Directory &) = delete;
        Directory &operator=(const Directory &) = delete;
        ~Directory() { if (fd >= 0) ::close(fd); }
        int acquire(int parent, const std::string &name) {
            do { fd = openat(parent, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC); }
            while (fd < 0 && errno == EINTR);
            return fd < 0 ? errno : 0;
        }
        int sync() const {
            int rc;
            do { rc = fsync(fd); } while (rc && errno == EINTR);
            return rc ? errno : 0;
        }
    };

    std::string input;
    std::vector<Node> nodes;
    // [0, existing) includes the selected base. Only [existing, known)
    // was created and positively identified by this operation.
    size_t existing{}, known{}, segment{};
    bool sync_pending{}, uncertain{};

    bool owns_entries() const { return known > existing; }
    bool complete() const { return known && known == nodes.size(); }

    int prepare(const std::string &base, const PickerIdentity &parent) {
        if (parent.link.inode) return ELOOP;
        if (!parent.object.filesystem) return ENOTSUP;
        if (input.size() >= 256 || join_path(base, input).size() >= 256) return ENAMETOOLONG;
        nodes.push_back({{}, base, parent});
        size_t start = 0;
        for (;;) {
            auto end = input.find('/', start);
            auto name = input.substr(start, end - start);
            segment = nodes.size();
            if (name.empty() || name == "." || name == ".." || !Utf8::valid(name) ||
                std::any_of(name.begin(), name.end(), [](unsigned char c) { return c < 32 || c == 127; }))
                return EINVAL;
            if (name.size() >= 128) return ENAMETOOLONG;
            nodes.push_back({name, join_path(nodes.back().path, name), {}});
            if (end == input.npos) break;
            start = end + 1;
        }
        known = existing = 1;
        return 0;
    }

    int verify(size_t count) const {
        for (size_t i = 0; i < count; ++i) {
            PickerIdentity current;
            int error = current.read(nodes[i].path, -1, false);
            if (error) return error == ENOENT ? EAGAIN : error;
            if (!current.same_revision(nodes[i].identity)) return EAGAIN;
        }
        return 0;
    }

    static int pinned(const Node &node, int fd) {
        PickerIdentity opened;
        if (int error = opened.read(node.path, fd, false)) return error;
        return opened.same_revision(node.identity) ? 0 : EAGAIN;
    }

    template<class Cancelled>
    int walk(Operation operation, Directory &parent, Cancelled cancelled) {
        segment = 0;
        if (int error = parent.acquire(AT_FDCWD, nodes.front().path))
            return error == ENOENT || error == ENOTDIR ? EAGAIN : error;
        if (int error = pinned(nodes.front(), parent.fd)) return error;
        if (operation == Operation::Undo) return undo(cancelled);
        for (size_t i = 1; i < nodes.size(); ++i) {
            segment = i;
            auto &before = nodes[i - 1];
            auto &child = nodes[i];
            if (cancelled()) return ECANCELED;
            bool create = operation == Operation::Apply && i >= known;
            if (create) {
                if (int error = verify(i)) return error;
                if (int error = pinned(before, parent.fd)) return error;
                if (mkdirat(parent.fd, child.name.c_str(), 0777)) return errno;
                uncertain = true;
                ++before.identity.object.changes;
            }
            Directory opened;
            int error = opened.acquire(parent.fd, child.name);
            if (error == ENOENT && operation == Operation::Review) break;
            if (error) {
                if (i < known && (error == ENOENT || error == ENOTDIR)) return EAGAIN;
                return error;
            }
            PickerIdentity entry;
            if (int rc = entry.read(child.path, opened.fd, false)) return rc;
            if (!S_ISDIR(entry.type)) return ENOTDIR;
            if (entry.object.filesystem != before.identity.object.filesystem) return ENOTSUP;
            if (i < known && !entry.same_revision(child.identity)) return EAGAIN;
            // A replacement between mkdirat and openat would require more
            // than one parent mutation. Never journal such an entry.
            if (int rc = pinned(before, parent.fd)) return rc;
            child.identity = entry;
            if (i == known) {
                ++known;
                if (!create) ++existing;
            }
            if (create || (sync_pending && i + 1 == known)) {
                uncertain = false;
                sync_pending = true;
                int child_error = opened.sync();
                int parent_error = parent.sync();
                if (child_error || parent_error) return child_error ? child_error : parent_error;
                sync_pending = false;
            }
            std::swap(parent.fd, opened.fd);
        }
        return verify(known);
    }

    template<class Cancelled>
    int undo(Cancelled cancelled) {
        while (owns_entries()) {
            segment = known - 1;
            auto &child = nodes[segment];
            auto &parent = nodes[segment - 1];
            Directory opened;
            if (int error = opened.acquire(AT_FDCWD, parent.path)) return error;
            auto epoch = szpont_tree_epoch();
            if (!epoch) return ENOTSUP;
            if (int error = verify(known)) return error;
            if (int error = pinned(parent, opened.fd)) return error;
            if (cancelled()) return ECANCELED;
            // Atomic, nonrecursive rmdir with both revisions and the tree
            // epoch checked by VFS; never fall back to unchecked unlinkat.
            if (szpont_publish_tree(child.path.c_str(), nullptr, &child.identity.object,
                                    &parent.identity.object, epoch)) return errno;
            --known;
            ++parent.identity.object.changes;
            sync_pending = false;
            if (int error = opened.sync()) return error;
        }
        return 0;
    }

    std::string summary() const {
        if (complete()) return picker_text("Already exists · Open folder");
        std::string result;
        for (size_t i = 1; i < nodes.size(); ++i) {
            if (i == existing) result += i == 1 ? picker_text("New: ") : picker_text(" · New: ");
            else result += i == 1 ? picker_text("Existing: ") : "/";
            result += nodes[i].name;
        }
        return result;
    }
};
