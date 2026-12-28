// The inspected name is always known, even when it lies outside the search root.
struct HardLinkScan {
    Progress &p;
    const Request &req;
    Result result{ok()};
    struct stat document{};
    size_t skipped{};
    std::set<std::pair<dev_t, ino_t>> visited{};

    void walk(int fd, const std::string &path) {
        struct stat folder{};
        file_version_t parent{};
        if (fstat(fd, &folder) || !visited.emplace(folder.st_dev, folder.st_ino).second) {
            ++skipped;
            close(fd);
            return;
        }
        // A mount point may lead back to the volume containing the document.
        if (fversion(fd, &parent)) parent = {};
        DIR *dir = fdopendir(fd);
        if (!dir) { close(fd); ++skipped; return; }
        while (!p.cancelled() && result.selection.size() < document.st_nlink) {
            errno = 0;
            auto *entry = readdir(dir);
            if (!entry) {
                if (errno == EINTR) continue;
                if (errno) ++skipped;
                break;
            }
            const char *name = entry->d_name;
            if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
            ++p.total_entries;
            auto child = (path == "/" ? path : path + "/") + name;
            if (child == req.source) continue;
            if (!fits(child) || reserved_trash_path(child) || (!req.trash_root.empty() && inside(child, req.trash_root))) {
                ++skipped;
                continue;
            }
            struct stat st{};
            if (fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW)) { ++skipped; continue; }
            if (S_ISDIR(st.st_mode)) {
                int sub = openat(fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                if (sub < 0) ++skipped;
                else walk(sub, child);
            } else if (S_ISREG(st.st_mode) && st.st_dev == document.st_dev && st.st_ino == document.st_ino) {
                if (!parent.filesystem || !check(path, parent).ok || !check(child, req.version).ok) {
                    ++skipped;
                    continue;
                }
                result.selection.push_back({child, req.version});
                result.selection_parents.push_back(parent);
            }
        }
        if (closedir(dir)) ++skipped;
    }

    Result run() {
        Source parent, root;
        auto r = pin_parent(req.source, parent, req.compared_parent);
        if (r.ok) r = check(req.source, req.version);
        if (!r.ok) return r;
        if (lstat(req.source.c_str(), &document)) return fail(errno, tr("Document", "Dokument"));
        if (!S_ISREG(document.st_mode) || document.st_nlink < 2) return fail(EAGAIN, tr("No other names", "Brak innych nazw"));
        result.selection.push_back({req.source, req.version});
        result.selection_parents.push_back(parent.version);
        r = directories(req.destination, root);
        if (r.ok && !same_object(root.version, req.directory)) return fail(EAGAIN, tr("Search folder replaced", "Podmieniono katalog wyszukiwania"));
        int fd = r.ok ? open(root.path.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC) : -1;
        if (fd >= 0 && check(root.path, root.version, fd).ok) walk(fd, root.path);
        else { if (fd >= 0) close(fd); ++skipped; }
        if (p.cancelled()) return cancelled();
        for (size_t i = result.selection.size(); i-- > 0;) {
            const auto &path = result.selection[i].path;
            if (p.cancelled()) return cancelled();
            if (!pin_parent(path, parent, result.selection_parents[i]).ok || !check(path, req.version).ok)
                return fail(EAGAIN, tr("Links changed during search", "Zmieniono dowiązania podczas wyszukiwania"));
        }
        const size_t missing = document.st_nlink - result.selection.size();
        result.partial = missing || skipped;
        result.detail = tr("Names: ", "Nazwy: ") + std::to_string(result.selection.size()) + tr(" · undetected: ", " · niewykryte: ") + std::to_string(missing) +
                        tr(" · skipped: ", " · pominięto: ") + std::to_string(skipped);
        return std::move(result);
    }
};

// Forward replaces one name with a private copy. Reverse stages an extra
// name of the surviving inode, so neither direction needs an unlink window.
Result change_hard_link(Progress &p, UndoJournal &journal, Receipt &item, unsigned long id) {
    const bool split = id != 0;
    const auto &path = item.published;
    const auto &other = item.original;
    const auto destination = split ? item.shared : item.independent;
    if (path == other || !item.parent.filesystem || !item.original_parent.filesystem)
        return fail(EINVAL, tr("Invalid links", "Nieprawidłowe dowiązania"));
    for (const auto *name : {&path, &other}) {
        std::string decoded;
        if (!fits(*name) || !decode_path(encode_path(*name), decoded) || reserved_trash_path(*name) || inside(*name, journal.dir))
            return fail(EINVAL, tr("Protected or invalid name", "Chroniona lub nieprawidłowa nazwa"));
    }
    Source parent, keeper;
    auto r = pin_parent(path, parent, item.parent);
    if (r.ok) r = pin_parent(other, keeper, item.original_parent);
    if (r.ok) r = check(path, destination);
    if (r.ok) r = check(other, item.shared);
    if (!r.ok) return r;
    Entry file{};
    file.source = destination;
    struct stat survivor{};
    if (lstat(path.c_str(), &file.st) || lstat(other.c_str(), &survivor)) return fail(errno, tr("Checking names", "Sprawdzenie nazw"));
    if (!S_ISREG(file.st.st_mode) || !S_ISREG(survivor.st_mode) || file.st.st_size < 0 ||
        (split ? file.st.st_nlink < 2 : file.st.st_nlink != 1)) return fail(EAGAIN, tr("Links changed", "Zmieniono dowiązania"));
    if (p.stop) return cancelled();
    unsigned long nonce;
    if (getentropy(&nonce, sizeof(nonce))) return fail(errno, tr("Temporary name", "Nazwa tymczasowa"));
    Source stage{path.substr(0, path.rfind('/') + 1)};
    stage.path += ("." + std::to_string(nonce) + ".split").substr(0, path_limit - stage.path.size());
    if (!fits(stage.path)) return fail(ENAMETOOLONG, tr("Temporary name", "Nazwa tymczasowa"));
    std::vector<UndoGroup> previous;
    bool recorded = false;
    auto shared = item.shared;
    if (split) {
        p.phase = Phase::Copying;
        p.total_entries = 1;
        p.total_bytes = payload(file);
        int dir = open(parent.path.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (dir < 0) return fail(errno, tr("Copy folder", "Katalog kopii"));
        r = check(parent.path, parent.version, dir);
        if (r.ok) {
            struct statfs fs{};
            p.sparse_block = fstatfs(dir, &fs) ? 0 : sparse_unit(fs);
            p.staged_holes = false;
            r = copy_file(p, file, path, stage.path, dir);
        }
        finish(dir, r);
        stage.version = file.staged;
        if (r.ok) {
            p.entries = 1;
            p.verified_entries = p.verified_bytes = 0;
            p.verify_entries = 1;
            p.verify_bytes = payload(file);
            p.phase = Phase::ComparingStage;
            r = compare_file(p, file, path, stage.path);
            if (r.ok) p.verified_entries = 1;
        }
        if (r.ok && p.stop) r = cancelled();
        if (r.ok) {
            previous = journal.groups;
            auto saved = std::make_shared<Receipt>(item);
            saved->independent = stage.version;
            ++saved->shared.changes; // Atomic replacement drops exactly one name.
            if (journal.groups.size() == group_limit) journal.groups.erase(journal.groups.begin());
            journal.groups.push_back({id, 1, {}, {saved}});
            recorded = true;
            r = journal.save();
        }
    } else {
        if (link(other.c_str(), stage.path.c_str())) return fail(errno, tr("Preparing link", "Przygotowanie dowiązania"));
        ++shared.changes;
        stage.version = shared;
    }
    ++parent.version.changes;
    for (int pass = 0; r.ok && pass < 8; ++pass) {
        auto epoch = szpont_tree_epoch();
        Source current;
        r = pin_parent(path, current, parent.version);
        if (r.ok && !same(current.version, parent.version)) r = fail(EAGAIN, tr("Copy folder changed", "Zmieniono katalog kopii"));
        if (r.ok) r = pin_parent(other, current, keeper.version);
        if (r.ok) r = check(other, shared);
        if (!r.ok) break;
        if (p.stop || !p.commit()) { r = cancelled(); break; }
        p.phase = Phase::Publishing;
        int rc = szpont_publish_link(stage.path.c_str(), path.c_str(), &stage.version, &destination, &parent.version, epoch);
        int error = errno;
        if (!rc || (error != EAGAIN && check(path, stage.version).ok)) {
            p.phase = Phase::Syncing;
            r = sync_folder(parent.path, parent.version);
            if (rc && r.ok) r = fail(error, tr("Publication", "Publikacja"));
            r.published = true;
            r.created = stage.version;
            r.sync_failed = !r.ok;
            r.detail = std::string(split ? tr("Independent copy created.", "Utworzono niezależną kopię.") : tr("Link restored.", "Przywrócono dowiązanie.")) +
                       (r.ok ? "" : tr(" Save unconfirmed: ", " Nie potwierdzono zapisu: ") + r.detail);
            return r;
        }
        if (error != EAGAIN || pass == 7 || epoch == szpont_tree_epoch()) r = fail(error, tr("Link publication", "Publikacja dowiązania"));
        else p.gate = Gate::Open;
    }
    if (stage.version.filesystem) cleanup(stage, r);
    if (!split && !r.cleanup_failed) {
        // Undo can be retried after the two known link-count changes only.
        ++shared.changes;
        if (check(other, shared).ok) item.shared = shared;
    }
    if (recorded) {
        journal.groups = std::move(previous);
        auto restored = journal.save();
        if (!restored.ok) {
            r.cleanup_failed = true;
            r.detail += tr("; check history: ", "; sprawdź historię: ") + restored.detail;
        }
    }
    return r;
}
