// Worker-only. A missing side is inferred only after successfully enumerating
// both parents (or proving that one of their ancestors is absent).
constexpr size_t comparison_limit = 8192;

Result comparison_names(Progress &p, int fd, const file_version_t &version,
                        std::set<std::string> &names, size_t room) {
    int copy = dup(fd);
    if (copy < 0) return fail(errno, "directory handle");
    DIR *stream = fdopendir(copy);
    if (!stream) {
        auto r = fail(errno, "open directory");
        finish(copy, r);
        return r;
    }
    auto r = ok();
    while (!p.stop) {
        errno = 0;
        auto entry = readdir(stream);
        if (!entry) {
            if (errno == EINTR) continue;
            if (errno) r = fail(errno, "read directory");
            break;
        }
        std::string name(entry->d_name);
        if (name == "." || name == "..") continue;
        if (name.empty() || name.find('/') != name.npos) { r = fail(EIO, "invalid entry"); break; }
        names.insert(std::move(name));
        if (names.size() > room) { r = fail(E2BIG, "comparison limit: 8192 entries"); break; }
    }
    if (closedir(stream) && r.ok) r = fail(errno, "close directory");
    if (p.stop) return cancelled();
    return r.ok ? check({}, version, fd) : r;
}

Result comparison_side(const Request &req, int fd, const std::string &path,
                       const std::string &name, Comparison::Side &side) {
    if (!fits(path) || !tree_component(name)) return fail(EINVAL, "unsupported path");
    if (reserved_trash_path(path) || (!req.trash_root.empty() && inside(path, req.trash_root)))
        return fail(EACCES, "Trash");
    if (fd < 0) return ok();
    struct stat st{};
    if (retry([&] { return fstatat(fd, name.c_str(), &st, AT_SYMLINK_NOFOLLOW); })) {
        if (errno == ENOENT) return ok();
        return fail(errno, "inspect entry");
    }
    side.mode = st.st_mode;
    if (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) return ok();
    int flags = S_ISDIR(st.st_mode) ? tree_flags : O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW;
    int child = retry([&] { return openat(fd, name.c_str(), flags); });
    if (child < 0) return fail(errno, S_ISDIR(st.st_mode) ? "open directory" : "open document");
    auto r = ok();
    if (fversion(child, &side.version) || fstat(child, &st)) r = fail(errno, "identify entry");
    else if (!side.version.filesystem || (side.mode & S_IFMT) != (st.st_mode & S_IFMT) || st.st_size < 0)
        r = fail(EAGAIN, "entry changed");
    else {
        side.size = st.st_size;
        r = check({}, side.version, child);
    }
    finish(child, r);
    return r;
}

Result compare_directories(Progress &p, const Request &req) {
    if (req.source == "/" || req.destination == "/" || inside(req.source, req.destination) ||
        inside(req.destination, req.source) || same_object(req.version, req.directory))
        return fail(EINVAL, "Wybierz dwa rozłączne katalogi");
    auto data = std::make_shared<Comparison>();
    data->roots[0] = {req.source, req.version};
    data->roots[1] = {req.destination, req.directory};
    std::vector<std::string> pending{std::string{}};
    size_t identical = 0, changes = 0;
    for (size_t index = 0; index < pending.size(); ++index) {
        if (p.stop) return cancelled();
        const auto folder = pending[index];
        auto prefix = folder.empty() ? "" : folder + "/";
        int fd[2]{-1, -1};
        file_version_t versions[2]{};
        std::set<std::string> names;
        auto r = ok();
        unsigned side = 0;
        for (; side < 2 && r.ok; ++side) {
            auto &root = data->roots[side];
            auto expected = folder.empty() ? root.version : data->rows.at(folder).sides[side].version;
            if (!expected.filesystem) continue;
            Request sub{Operation::Compare, {}, root.path + (folder.empty() ? "" : "/" + folder), {}, expected};
            r = tree_parent(sub, {}, 0, fd[side], versions[side]);
            if (r.ok && !folder.empty() && !same(expected, versions[side])) r = fail(EAGAIN, "directory changed");
            if (r.ok) r = comparison_names(p, fd[side], versions[side], names, comparison_limit - data->rows.size());
        }
        if (r.ok) for (auto &name : names) {
            if (p.stop) { r = cancelled(); break; }
            const auto relative = prefix + name;
            auto &row = data->rows[relative];
            ++p.total_entries;
            for (unsigned i = 0; i < 2; ++i) {
                auto &entry = row.sides[i];
                auto &root = data->roots[i];
                auto result = comparison_side(req, fd[i], root.path + "/" + relative, name, entry);
                if (result.ok && entry.version.filesystem && entry.version.filesystem != root.version.filesystem)
                    result = fail(EXDEV, "nested mount");
                if (!result.ok) { row.status = (i ? "B: " : "A: ") + result.detail; break; }
            }
            if (!row.status.empty()) continue;
            const auto &a = row.sides[0], &b = row.sides[1];
            bool missing = !a.mode || !b.mode;
            auto mode = a.mode ? a.mode : b.mode;
            std::string only = !a.mode ? "Tylko B" : !b.mode ? "Tylko A" : "";
            if (S_ISLNK(a.mode) || S_ISLNK(b.mode)) {
                row.status = (missing ? only + ": " : "") + (S_ISLNK(a.mode) && S_ISLNK(b.mode) ? "Dowiązania" :
                    S_ISLNK(a.mode) ? "Dowiązanie A" : "Dowiązanie B");
            } else if (!mode) row.status = "Wpis zniknął";
            else if (!missing && (a.mode & S_IFMT) != (b.mode & S_IFMT)) row.status = "Konflikt typów";
            else if (S_ISDIR(mode)) {
                if (missing) row.status = only + " (katalog)";
                pending.push_back(relative);
            } else if (!S_ISREG(mode)) row.status = "Plik specjalny";
            else if (missing) { row.status = only; row.selectable = true; }
            else {
                bool different = a.size != b.size;
                if (!different) {
                    Entry e{};
                    e.st.st_mode = a.mode;
                    e.st.st_size = a.size;
                    e.source = a.version;
                    e.staged = b.version;
                    auto result = compare_file(p, e, name, name, &different, fd[0], fd[1]);
                    if (!result.ok) { row.status = result.detail; continue; }
                }
                row.selectable = different;
                row.status = different ? "Różna treść" : "Identyczne";
                if (!different) ++identical;
            }
            if (row.selectable) ++changes;
        }
        bool enumerated = r.ok;
        for (unsigned i = 0; i < 2; ++i) if (fd[i] >= 0) {
            if (r.ok) r = check({}, versions[i], fd[i]);
            finish(fd[i], r);
        }
        if (p.stop) return cancelled();
        if (!r.ok) {
            if (enumerated || folder.empty() || r.error == E2BIG) {
                r.detail += ": " + (enumerated ? (folder.empty() ? req.source + " / " + req.destination : folder)
                                              : data->roots[side - 1].path + "/" + folder);
                return r;
            }
            data->rows.at(folder).status = (side == 1 ? "A: " : "B: ") + r.detail;
        }
    }
    auto result = ok();
    result.comparison = std::move(data);
    result.detail = "Do kopiowania: " + std::to_string(changes) + " · Identyczne: " + std::to_string(identical);
    return result;
}

// Reopen each component against its listing identity. Only create missing
// ancestors of selected files, and pin those identities for later siblings.
Result comparison_parent(Progress &p, Comparison &data, unsigned side, const std::string &relative,
                         bool create, file_version_t &parent, std::vector<std::string> &report) {
    auto &root = data.roots[side];
    Request base{Operation::DirectoryTree, {}, root.path, {}, root.version};
    std::vector<DirectoryLevel> levels;
    for (size_t start = 0;;) {
        if (p.stop) return cancelled();
        int fd;
        auto r = tree_parent(base, levels, levels.size(), fd, parent);
        auto end = relative.find('/', start);
        if (r.ok && end != relative.npos) {
            auto path = relative.substr(0, end);
            auto &identity = data.rows.at(path).sides[side].version;
            DirectoryLevel level{relative.substr(start, end - start), identity};
            if (!identity.filesystem && !create) r = fail(EAGAIN, "missing source parent");
            else r = tree_level(p, fd, parent, level, false);
            if (level.created) {
                report.push_back("Utworzono katalog: " + root.path + "/" + path);
                p.gate = Gate::Open;
            }
            if (r.ok) identity = level.identity;
            levels.push_back(std::move(level));
        }
        if (fd >= 0) finish(fd, r);
        if (!r.ok || end == relative.npos) return r;
        start = end + 1;
    }
}

Result synchronize(Progress &p, Request &req) {
    if (!req.comparison || req.comparison->from > 1) return fail(EINVAL, "comparison");
    auto &data = *req.comparison;
    unsigned from = data.from, to = 1 - from;
    for (auto &[path, row] : data.rows) if (row.selected && row.selectable && row.sides[from].mode) ++p.count;
    if (!p.count) return fail(EINVAL, "empty comparison selection");
    Result summary = ok();
    size_t done = 0;
    for (auto &[path, row] : data.rows) {
        if (!row.selected || !row.selectable || !row.sides[from].mode) continue;
        p.gate = Gate::Open;
        if (p.stop) break;
        ++p.item;
        Request copy{Operation::Copy, data.roots[from].path + "/" + path,
                     data.roots[to].path + "/" + path, row.sides[from].version};
        copy.target_version = row.sides[to].version;
        file_version_t parent{};
        auto r = comparison_parent(p, data, from, path, false, parent, summary.report);
        if (r.ok) r = check(copy.source, copy.version);
        if (r.ok) r = comparison_parent(p, data, to, path, true, copy.directory, summary.report);
        if (r.ok && copy.target_version.filesystem) r = check(copy.destination, copy.target_version);
        else if (r.ok) {
            struct stat st{};
            if (!lstat(copy.destination.c_str(), &st)) r = fail(EAGAIN, "destination appeared");
            else if (errno != ENOENT) r = fail(errno, "inspect destination");
        }
        if (p.stop) break;
        if (r.ok) {
            copy.compared_parent = parent;
            p.irreversible = false;
            show_capacity(p, {});
            r = dispatch_journal(p, copy);
            if (r.history_loaded) {
                summary.history_loaded = true;
                summary.history = std::move(r.history);
            }
        }
        if (!r.ok) {
            summary.report.push_back(path + ": " + r.detail);
            summary.report.insert(summary.report.end(), r.report.begin(), r.report.end());
            summary.error = r.error;
            summary.capacity = r.capacity;
            summary.recovery = r.recovery;
            summary.trash_recovery = r.trash_recovery;
            summary.recovery_review = r.recovery_review;
            summary.cleanup_failed = r.cleanup_failed;
            summary.sync_failed = r.sync_failed;
            summary.published |= r.published;
            if (r.remaining || r.recovery.id || r.error == ENOSPC || r.error == EBUSY || r.cleanup_failed || r.published || p.stop) {
                summary.remaining = std::move(r.remaining);
                break;
            }
            continue;
        }
        if (r.skipped) summary.report.push_back("Pominięto: " + path);
        else {
            ++done;
            summary.published = true;
            summary.report.push_back(copy.source + " → " + parent_of(copy.destination) + "/" + r.published_name);
        }
    }
    summary.ok = done == p.count;
    if (p.stop && !summary.ok && !summary.error) summary.error = ECANCELED;
    summary.detail = std::string(p.stop ? "Anulowano. " : "") + "Skopiowano: " + std::to_string(done) + "/" + std::to_string(p.count);
    if (p.item < p.count) summary.report.push_back("Nie rozpoczęto: " + std::to_string(p.count - p.item));
    return summary;
}
