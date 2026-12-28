// Included inside Controls.cpp's picker namespace. Never opens the leaf:
// even a FIFO, device or dangling symlink must be safe to inspect.
struct PickerDestination {
    std::string folder, ancestor;
    PickerIdentity identity, ancestor_identity;
    std::optional<uint64_t> available;
    FilePicker::SaveRequirements requirements;
    bool existing{}, directory_name{}, cannot_replace{};
    int error{};

    bool overflow() const {
        return requirements.minimum_bytes.value_or(0) > UINT64_MAX - requirements.workspace_bytes;
    }

    uint64_t required() const {
        return requirements.minimum_bytes.value_or(0) + requirements.workspace_bytes;
    }

    static bool needs_suffix(const std::string &path, const std::string &suffix) {
        return !suffix.empty() && (path.size() < suffix.size() ||
            picker_key(path.substr(path.size() - suffix.size())) != suffix);
    }

    int inspect(std::string target, const std::string &suffix, const PickerIdentity &expected) {
        folder = parent_dir(target);
        if (int rc = identity.read(folder, -1, false)) return rc;
        if (!S_ISDIR(identity.type)) return ENOTDIR;
        if (expected.type && !identity.same_revision(expected)) return EAGAIN;
        struct statvfs fs{};
        if (!statvfs(folder.c_str(), &fs)) {
            uint64_t unit = fs.f_frsize ? fs.f_frsize : fs.f_bsize;
            if (unit && fs.f_blocks && fs.f_bavail <= fs.f_blocks && fs.f_bavail <= UINT64_MAX / unit)
                available = fs.f_bavail * unit;
            if (fs.f_flag & ST_RDONLY) return EROFS;
        }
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
        // Never credit the old file's blocks: the temporary sibling must fit
        // before rename. Unknown output size still permits a workspace bound.
        if (overflow()) return EOVERFLOW;
        return available && (!*available || *available < required()) ? ENOSPC : 0;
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
            case ENOSPC: text = picker_text(available.value_or(0) ? "Insufficient space." : "No space left on device."); break;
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
        if (available) text += picker_text("Available: ") + size_label(*available);
        else text += picker_text("Available space unknown.");
        if (!overflow() && (requirements.minimum_bytes || requirements.workspace_bytes)) {
            text += " · ";
            text += picker_text("Required: ") + size_label(required());
        }
        return text;
    }
};
