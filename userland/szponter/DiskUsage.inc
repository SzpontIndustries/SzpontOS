// Included in FileOperations' worker namespace. Keep the mount pinned across
// both samples, including the journal sync (which can itself consume blocks).
struct VolumeSample {
    int fd{-1};
    ~VolumeSample() { if (fd >= 0) close(fd); }

    void pin(const std::string &path, const file_version_t &expected) {
        fd = retry([&] { return open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW); });
        if (fd >= 0 && !check(path, expected, fd).ok) {
            close(fd);
            fd = -1;
        }
    }

    void sample(DiskUsage &usage) const {
        struct statvfs stats{};
        usage.known = false;
        if (fd < 0 || retry([&] { return fstatvfs(fd, &stats); })) return;
        size_t unit = stats.f_frsize ? stats.f_frsize : stats.f_bsize;
        if (!unit || !stats.f_blocks || stats.f_bavail > stats.f_blocks || stats.f_blocks > SIZE_MAX / unit) return;
        usage.available = stats.f_bavail * unit;
        usage.total = stats.f_blocks * unit;
        usage.known = true;
    }
};

void find_volume_trashes(DiskUsage &usage, const std::string &path, unsigned long fs, const std::string &home) {
    auto add = [&](const std::string &root) {
        Trash trash{root};
        if (!root.empty() && trash.open(false, fs).ok) usage.trashes.push_back(trash.files);
    };
    add(home);
    std::string volume;
    if (mount_root(path, fs, volume).ok) {
        add(local_root(volume, true));
        add(local_root(volume, false));
    }
}

struct UsageScan {
    Progress &p;
    const Request &req;
    DiskUsage data{};
    Result result = ok();
    dev_t device{};
    // Only multiply linked inodes require persistent state. Once full, omit
    // unknown aliases from allocated bytes rather than risk counting twice.
    std::set<ino_t> links{};
    static constexpr size_t link_limit = 65536;
    std::vector<DiskUsage::Branch> logical_files{}, logical_branches{};

    void issue(const std::string &path, int code) {
        if (++data.errors <= 16) result.report.push_back(encode_path(path) + ": " + error_text(code));
    }

    static void rank(DiskUsage::Ranking &ranking, std::vector<DiskUsage::Branch> &by_size,
                     const DiskUsage::Branch &entry) {
        ++ranking.count;
        // Truncating before changing sort order would lose sparse files.
        auto insert = [&](auto &rows, bool logical) {
            auto larger = [logical](const auto &a, const auto &b) {
                return DiskUsage::Ranking::larger(a, b, logical);
            };
            if (rows.size() == ranking.limit && !larger(entry, rows.back())) return;
            rows.insert(std::lower_bound(rows.begin(), rows.end(), entry, larger), entry);
            if (rows.size() > ranking.limit) rows.pop_back();
        };
        insert(ranking.rows, false);
        insert(by_size, true);
    }

    // Keep the union so changing sort order never drops a marked file.
    static void combine(DiskUsage::Ranking &ranking, std::vector<DiskUsage::Branch> &by_size) {
        std::set<std::string> paths;
        for (auto &row : ranking.rows) paths.insert(row.source.path);
        for (auto &row : by_size)
            if (paths.insert(row.source.path).second) ranking.rows.push_back(std::move(row));
    }

    void visit(int parent, const char *leaf, const std::string &path, const file_version_t &location,
               const file_version_t *expected = nullptr,
               bool top = false) {
        if (p.cancelled()) return;
        if (!fits(path)) return issue(path, ENAMETOOLONG);
        // Capture the approval token before sampling sizes, so a concurrent
        // write cannot pair an old size with an already updated version.
        file_version_t version{};
        if (retry([&] { return szpont_lversion(path.c_str(), &version); })) return issue(path, errno);
        if (version.filesystem != req.directory.filesystem) { ++data.mounts; return; }
        struct stat st{};
        if (retry([&] { return fstatat(parent, leaf, &st, AT_SYMLINK_NOFOLLOW); })) return issue(path, errno);
        if (st.st_dev != device) { ++data.mounts; return; }
        bool folder = S_ISDIR(st.st_mode);
        if (version.inode != st.st_ino || (expected && !same(version, *expected))) return issue(path, EAGAIN);
        const size_t logical = data.logical, allocated = data.allocated, errors = data.errors;
        ++p.total_entries;
        if (st.st_size < 0 || size_t(st.st_size) > SIZE_MAX - logical) issue(path, EOVERFLOW);
        else data.logical += st.st_size;
        bool count = true;
        if (!folder && st.st_nlink > 1) {
            if (links.count(st.st_ino)) { ++data.aliases; count = false; }
            else if (links.size() == link_limit) { issue(path, E2BIG); count = false; }
            else links.insert(st.st_ino);
        }
        if (count) {
            if (st.st_blocks > (SIZE_MAX - allocated) / 512) issue(path, EOVERFLOW);
            else data.allocated += st.st_blocks * 512;
        }
        p.total_bytes = data.allocated;
        // One representative per inode: a move cannot take two aliases, and
        // removing this name alone cannot release a multiply linked file.
        if (S_ISREG(st.st_mode) && count && st.st_size >= 0 && st.st_blocks <= SIZE_MAX / 512)
            rank(data.files, logical_files, {{path, version}, size_t(st.st_size), size_t(st.st_blocks) * 512,
                              0, false, false, location, size_t(st.st_nlink)});
        if (folder) {
            int fd = retry([&] { return openat(parent, leaf, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC); });
            if (fd < 0) issue(path, errno);
            else if (!check(path, version, fd).ok) { close(fd); issue(path, EAGAIN); }
            else walk(fd, path, version, false);
        }
        if (!top || p.cancelled()) return;
        rank(data.largest, logical_branches, {{path, version}, data.logical - logical, data.allocated - allocated,
                            data.errors - errors, folder, false, location});
    }

    void walk(int fd, const std::string &path, const file_version_t &version, bool top) {
        DIR *dir = fdopendir(fd);
        if (!dir) { issue(path, errno); close(fd); return; }
        while (!p.cancelled()) {
            errno = 0;
            auto *entry = readdir(dir);
            if (!entry) {
                if (errno == EINTR) continue;
                if (errno) issue(path, errno);
                break;
            }
            auto name = entry->d_name;
            if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
            if (!*name || strchr(name, '/')) { issue(path, EIO); break; }
            visit(fd, name, (path == "/" ? "" : path) + "/" + name, version, nullptr, top);
        }
        if (!p.cancelled() && !check(path, version, fd).ok) issue(path, EAGAIN);
        if (closedir(dir)) issue(path, errno);
    }

    Result run() {
        if (req.sources.size() > DiskUsage::selection_limit) return fail(E2BIG, tr("selection", "zaznaczenie"));
        Source root;
        auto r = directories(req.source, root);
        if (!r.ok) return r;
        VolumeSample volume;
        volume.pin(req.source, req.directory);
        if (volume.fd < 0) return fail(EAGAIN, tr("open scan root", "otwarcie katalogu skanowania"));
        struct stat st{};
        if (fstat(volume.fd, &st)) return fail(errno, tr("inspect scan root", "kontrola katalogu skanowania"));
        device = st.st_dev;
        if (req.sources.empty()) {
            int fd = dup(volume.fd);
            if (fd < 0) return fail(errno, tr("scan directory", "skan katalogu"));
            walk(fd, req.source, req.directory, true);
        } else {
            for (auto &source : req.sources) {
                if (p.cancelled()) return cancelled();
                ++p.item;
                if (parent_of(source.path) != req.source) return fail(EINVAL, tr("selection outside scan root", "zaznaczenie poza katalogiem skanowania"));
                visit(volume.fd, source.path.c_str() + source.path.rfind('/') + 1, source.path, req.directory, &source.version, true);
            }
            if (!check(req.source, req.directory, volume.fd).ok) issue(req.source, EAGAIN);
        }
        if (p.cancelled()) return cancelled();
        combine(data.files, logical_files);
        combine(data.largest, logical_branches);
        volume.sample(data);
        find_volume_trashes(data, req.source, req.directory.filesystem, req.trash_root);
        result.partial = data.errors != 0;
        result.usage = std::make_shared<DiskUsage>(std::move(data));
        return std::move(result);
    }
};
