// Included inside Controls.cpp's picker namespace.
struct PickerCapacity {
    std::optional<uint64_t> available, available_files;
    FilePicker::SaveRequirements requirements;
    uint64_t required{}, required_files{};
    bool overflow{};

    int probe(const std::string &folder) {
        struct statvfs fs{};
        if (statvfs(folder.c_str(), &fs)) fs = {};
        available.reset();
        available_files.reset();
        uint64_t unit = fs.f_frsize ? fs.f_frsize : fs.f_bsize;
        if (unit && fs.f_blocks && fs.f_blocks != UINT64_MAX && fs.f_bavail <= fs.f_blocks &&
            fs.f_bavail <= UINT64_MAX / unit) available = fs.f_bavail * unit;
        // Unmetered volumes can report 0/0; only a known pool can be exhausted.
        if (fs.f_files && fs.f_files != UINT64_MAX && fs.f_favail <= fs.f_files)
            available_files = fs.f_favail;

        // The sibling becomes the output by rename. It needs one fresh inode
        // even on replacement; neither its blocks nor scratch can use the old file.
        required_files = requirements.workspace_files;
        if (!required_files && requirements.workspace_bytes) required_files = 1;
        overflow = required_files == UINT64_MAX;
        if (!overflow) ++required_files;
        required = 0;
        for (uint64_t bytes : {requirements.minimum_bytes.value_or(0), requirements.workspace_bytes}) {
            uint64_t padding = unit && bytes % unit ? unit - bytes % unit : 0;
            if (bytes > UINT64_MAX - padding || required > UINT64_MAX - (bytes + padding)) {
                overflow = true;
                break;
            }
            required += bytes + padding;
        }
        if (fs.f_flag & ST_RDONLY) return EROFS;
        if (overflow) return EOVERFLOW;
        if (short_of_files() || (available && (!*available || *available < required))) return ENOSPC;
        return 0;
    }

    bool short_of_files() const {
        return available_files && *available_files < required_files;
    }

    const char *space_error() const {
        if (short_of_files()) return picker_text("Not enough free inodes for temporary files.");
        return picker_text(available.value_or(0) ? "Insufficient space." : "No space left on device.");
    }
};

// Never opens the leaf: even a FIFO, device or dangling symlink must be safe to inspect.
struct PickerDestination : PickerCapacity {
    std::string folder, ancestor;
    PickerIdentity identity, ancestor_identity;
    bool existing{}, directory_name{}, cannot_replace{};
    int error{};

    static bool needs_suffix(const std::string &path, const std::string &suffix) {
        return !suffix.empty() && (path.size() < suffix.size() ||
            picker_key(path.substr(path.size() - suffix.size())) != suffix);
    }

    int inspect(std::string target, const std::string &suffix, const PickerIdentity &expected) {
        folder = parent_dir(target);
        if (int rc = identity.read(folder, -1, false)) return rc;
        if (!S_ISDIR(identity.type)) return ENOTDIR;
        if (expected.type && !identity.same_revision(expected)) return EAGAIN;
        int capacity = probe(folder);
        if (capacity == EROFS) return capacity;
        if (access(folder.c_str(), W_OK | X_OK)) return errno;
        if (target.back() != '/') {
            struct stat st{};
            directory_name = !stat(target.c_str(), &st) && S_ISDIR(st.st_mode);
            if (!directory_name && needs_suffix(target, suffix)) target += suffix;
            if (target.size() >= 256) return ENAMETOOLONG;
            if (!lstat(target.c_str(), &st)) {
                if (!S_ISREG(st.st_mode)) return EISDIR;
                existing = true;
                // A sibling copy remains possible even if Replace is denied.
                if (access(target.c_str(), W_OK)) {
                    if (errno != EACCES && errno != EPERM) return errno;
                    cannot_replace = true;
                }
            } else if (errno != ENOENT) return errno;
        }
        PickerIdentity after;
        if (int rc = after.read(folder, -1, false)) return rc;
        if (!after.same_revision(identity)) return EAGAIN;
        return capacity;
    }

    void find_ancestor() {
        if (folder.size() >= 256) return;
        for (auto candidate = folder; candidate != "/";) {
            candidate = parent_dir(candidate);
            PickerIdentity id;
            if (!id.read(candidate, -1, false) && S_ISDIR(id.type) &&
                !access(candidate.c_str(), R_OK | W_OK | X_OK)) {
                ancestor = candidate;
                ancestor_identity = id;
                return;
            }
        }
    }

    static std::string size_label(uint64_t bytes) {
        // Keep exact totals for close comparisons instead of rounding a
        // shortfall down to two identical numbers.
        const char *units[] = {" B", " KiB", " MiB", " GiB", " TiB", " PiB", " EiB"};
        unsigned unit = 0;
        while (bytes && bytes % 1024 == 0) { bytes /= 1024; ++unit; }
        return std::to_string(bytes) + units[unit];
    }

    std::string message() const {
        std::string text;
        switch (error) {
            case 0:
                if (cannot_replace) text = picker_text("Cannot replace. Save a copy.");
                else text = picker_text(existing ? "File exists. Review before replacing." : "Folder writable");
                break;
            case EACCES: case EPERM:
                text = picker_text("No permission to create files.");
                break;
            case EROFS: text = picker_text("Read-only file system."); break;
            case ENOSPC: text = space_error(); break;
            case EOVERFLOW: text = picker_text("Space requirement too large."); break;
            case EISDIR:
                text = picker_text("Name occupied by a non-regular file.");
                break;
            case EAGAIN: text = picker_text("Folder changed. Reopen it."); break;
            case ENOENT: case ENOTDIR: case ELOOP:
                text = picker_text("Destination folder changed or unavailable."); break;
            default: text = picker_error(error); break;
        }
        text += '\n';
        if (error == ENOSPC && short_of_files()) {
            text += picker_text("Free inodes: ") + std::to_string(*available_files) + " · ";
            return text + picker_text("Required: ") + std::to_string(required_files);
        }
        if (available) text += picker_text("Available: ") + size_label(*available);
        else text += picker_text("Available space unknown.");
        if (!overflow && required_files && (requirements.minimum_bytes || requirements.workspace_bytes)) {
            text += " · ";
            text += picker_text("Required: ") + size_label(required);
        }
        return text;
    }
};
