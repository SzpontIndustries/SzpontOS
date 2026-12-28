// Included inside Controls.cpp's picker namespace. Never opens the leaf:
// even a FIFO, device or dangling symlink must be safe to inspect.
struct PickerDestination {
    std::string folder, ancestor;
    PickerIdentity identity, ancestor_identity;
    std::optional<uint64_t> available;
    bool existing{}, directory_name{};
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
        struct statvfs fs{};
        if (!statvfs(folder.c_str(), &fs)) {
            uint64_t unit = fs.f_frsize ? fs.f_frsize : fs.f_bsize;
            if (unit && fs.f_blocks && fs.f_bavail <= UINT64_MAX / unit)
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
            } else if (errno != ENOENT) return errno;
        }
        PickerIdentity after;
        if (int rc = after.read(folder, -1, false)) return rc;
        if (!after.same_revision(identity)) return EAGAIN;
        return available == 0 ? ENOSPC : 0;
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

    std::string message() const {
        std::string text;
        switch (error) {
            case 0:
                if (existing) text = picker_text("File exists. Review before replacing.");
                break;
            case EACCES: case EPERM:
                text = picker_polish() ? "Brak uprawnień do tworzenia plików." : "No permission to create files.";
                break;
            case EROFS: text = picker_text("Read-only file system."); break;
            case ENOSPC: text = picker_text("No space left on device."); break;
            case EISDIR:
                text = picker_polish() ? "Nazwa zajęta przez obiekt inny niż zwykły plik." : "Name occupied by a non-regular file.";
                break;
            case EAGAIN: text = picker_text("Folder changed. Reopen it."); break;
            case ENOENT: case ENOTDIR: case ELOOP:
                text = picker_text("Destination folder changed or unavailable."); break;
            default: text = picker_error(error); break;
        }
        if (available) {
            if (!text.empty()) text += " · ";
            auto bytes = *available;
            const char *units[] = {" B", " KiB", " MiB", " GiB", " TiB", " PiB", " EiB"};
            unsigned unit = 0;
            while (bytes >= 1024) { bytes /= 1024; ++unit; }
            text += (picker_polish() ? "Wolne: " : "Available: ") + std::to_string(bytes) + units[unit];
        } else if (!error) text += picker_polish() ? " Wolne miejsce nieznane." : " Available space unknown.";
        return text;
    }
};
