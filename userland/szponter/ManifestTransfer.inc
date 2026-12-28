// A manifest is a projection, not a recursive copy of its base. Only the
// listed roots own transfer steps. Shared ancestors are created once.
bool below_base(const std::string &path, const std::string &base) {
    return path != base && (base == "/" ? path.size() > 1 && path.front() == '/' : inside(path, base));
}

Result manifest_roots(const ManifestTransfer &m, bool reviewing) {
    for (auto root : {&m.base, &m.destination}) {
        Source now;
        auto r = directories(root->path, now);
        if (!r.ok) return r;
        if (!same_object(now.version, root->version) || (reviewing && root == &m.base && !same(now.version, root->version)))
            return fail(EAGAIN, tr("collection base changed", "baza kolekcji zmieniona"));
    }
    if (reviewing) return check(m.list.path, m.list.version);
    return ok();
}

Result manifest_fence(const TransferLog &log) {
    if (!log.manifest) return ok();
    auto &m = *log.manifest;
    auto r = manifest_roots(m, false);
    if (!r.ok || !log.current) return r;
    for (auto path = parent_of(log.current->target); path != m.destination.path; path = parent_of(path)) {
        auto branch = m.folders.find(path);
        file_version_t id{};
        if (branch == m.folders.end() || szpont_lversion(path.c_str(), &id) || !same_object(branch->second, id))
            return fail(EAGAIN, tr("collection branch replaced", "gałąź kolekcji podmieniona"));
    }
    return ok();
}

Result map_manifest(Progress &p, Request &request, const std::set<std::string> &sources) {
    auto &m = *request.manifest;
    m.folders.clear();
    m.targets.clear();
    m.skipped.clear();
    std::map<std::string, std::string> branches;
    std::set<std::string> reserved, used;
    const auto offset = m.base.path.size() + (m.base.path != "/");
    for (const auto &src : request.sources) {
        p.item = m.targets.size() + 1;
        if (!below_base(src.path, m.base.path) || inside(m.list.path, src.path))
            return fail(EINVAL, tr("source outside base or contains collection list", "źródło poza bazą lub zawiera listę kolekcji"));
        auto start = m.flatten ? src.path.rfind('/') + 1 : offset;
        std::string parent = m.destination.path;
        bool skip = false;
        for (;;) {
            if (p.stop) return cancelled();
            auto slash = src.path.find('/', start);
            const bool folder = slash != std::string::npos;
            auto key = src.path.substr(0, slash);
            auto path = parent + (parent == "/" ? "" : "/") + src.path.substr(start, slash - start);
            if (!fits(path)) return fail(ENAMETOOLONG, tr("collection path", "ścieżka kolekcji"));
            if (reserved_trash_path(path) || (!request.trash_root.empty() && inside(path, request.trash_root)))
                return fail(EACCES, tr("protected collection destination", "chroniony cel kolekcji"));
            auto known = branches.find(key);
            if (known != branches.end()) {
                if (known->second.empty()) skip = true;
                else path = known->second;
            } else if (!skip) {
                struct stat st{};
                bool exists = !retry([&] { return lstat(path.c_str(), &st); });
                if (!exists && errno != ENOENT) return fail(errno, tr("inspect collection path", "kontrola ścieżki kolekcji"));
                file_version_t id{};
                if (reserved.count(path) || (exists && !(folder && S_ISDIR(st.st_mode)))) {
                    Conflict conflict{};
                    conflict.existing.file.path = path;
                    conflict.keep_only = true;
                    if (ask_conflict(p, conflict) != Decision::KeepBoth) skip = true;
                    if (p.stop) return cancelled();
                    if (!skip) {
                        Publication name(path, Naming::Alternate);
                        name.folder = folder;
                        name.limit = std::min(name.limit, path_limit - name.prefix.size());
                        do {
                            auto r = name.alternate(p);
                            if (!r.ok) return r;
                        } while (reserved.count(name.path));
                        path = name.path;
                    }
                } else if (exists) {
                    Source pinned;
                    auto r = directories(path, pinned);
                    if (!r.ok) return r;
                    id = pinned.version;
                }
                if (!skip) {
                    for (auto ancestor = path; ancestor != "/"; ancestor = parent_of(ancestor))
                        if (sources.count(ancestor)) return fail(EINVAL, tr("target overlaps collection source", "cel pokrywa się ze źródłem kolekcji"));
                    reserved.insert(path);
                    if (folder) m.folders.emplace(path, id);
                }
                if (folder) branches.emplace(key, skip ? std::string{} : path);
            }
            if (!folder) {
                m.targets.emplace(src.path, path);
                m.skipped.push_back(skip);
                if (!skip) for (; parent != m.destination.path; parent = parent_of(parent)) used.insert(parent);
                break;
            }
            parent = path;
            start = slash + 1;
        }
    }
    for (auto it = m.folders.begin(); it != m.folders.end();) {
        if (!used.count(it->first)) it = m.folders.erase(it);
        else ++it;
    }
    return ok();
}

Source manifest_parent(const ManifestTransfer &m, const std::string &target) {
    for (auto path = parent_of(target); path != m.destination.path; path = parent_of(path)) {
        auto it = m.folders.find(path);
        if (it == m.folders.end()) return {};
        if (it->second.filesystem) return {path, it->second};
    }
    return m.destination;
}

// Checkpoint an empty sibling before publishing it. A restart can then
// distinguish our own directory from an unrelated arrival at the same name.
Result publish_manifest_folder(Progress &p, TransferLog &log, const std::string &path,
                               const Source &parent, file_version_t &version) {
    auto &m = *log.manifest;
    auto &temp = m.staging;
    if (m.publishing.empty()) {
        unsigned long nonce{};
        if (getentropy(&nonce, sizeof(nonce))) return fail(errno, tr("collection staging name", "tymczasowa nazwa kolekcji"));
        DirectoryLevel level{".sz-dir-" + std::to_string(nonce)};
        temp.path = parent.path + (parent.path == "/" ? "" : "/") + level.name;
        if (!fits(temp.path) || temp.path == path) return fail(ENAMETOOLONG, tr("collection staging name", "tymczasowa nazwa kolekcji"));
        Request root{Operation::DirectoryTree, {}, parent.path, {}, parent.version};
        int fd = -1;
        file_version_t before{};
        auto r = tree_parent(root, {}, 0, fd, before);
        p.gate = Gate::Open;
        if (r.ok) r = tree_level(p, fd, before, level, false);
        if (fd >= 0) finish(fd, r);
        if (!r.ok) return r;
        temp.version = level.identity;
        m.publishing = path;
        r = checkpoint(log);
        if (!r.ok) return r;
    }
    if (m.publishing != path || parent_of(temp.path) != parent.path) return fail(EAGAIN, tr("collection intent changed", "plan kolekcji zmieniony"));
    for (int pass = 0;; ++pass) {
        auto epoch = szpont_tree_epoch();
        auto r = manifest_roots(m, false);
        Source current;
        if (r.ok) r = pin_parent(path, current, parent.version);
        if (!r.ok) return r;
        file_version_t id{};
        if (szpont_lversion(temp.path.c_str(), &id)) {
            if (errno == ENOENT && check(path, temp.version).ok) break;
            return fail(EAGAIN, tr("collection staging folder changed", "tymczasowy katalog kolekcji zmieniony"));
        }
        if (!same(id, temp.version)) return fail(EAGAIN, tr("collection staging folder replaced", "tymczasowy katalog kolekcji podmieniony"));
        if (!epoch) return fail(EAGAIN, tr("collection publication fence", "bariera publikacji kolekcji"));
        if (p.stop || !p.commit()) return cancelled();
        if (!szpont_publish_tree(temp.path.c_str(), path.c_str(), &id, &current.version, epoch)) break;
        int error = errno;
        if (error != EAGAIN || pass == 7 || epoch == szpont_tree_epoch()) return fail(error, tr("publish collection folder", "publikacja katalogu kolekcji"));
    }
    auto r = sync_folder(parent.path, parent.version);
    if (r.ok) r = check(path, temp.version);
    if (!r.ok) return r;
    version = temp.version;
    temp = {};
    m.publishing.clear();
    return checkpoint(log);
}

Result abandon_manifest_folder(TransferLog &log) {
    auto &m = *log.manifest;
    if (m.publishing.empty()) return ok();
    const auto &temp = m.staging;
    auto parent = manifest_parent(m, m.publishing);
    auto epoch = szpont_tree_epoch();
    Source current;
    auto r = pin_parent(temp.path, current, parent.version);
    if (!r.ok) return r;
    file_version_t id{};
    if (szpont_lversion(temp.path.c_str(), &id)) {
        if (errno != ENOENT) return fail(errno, tr("inspect staged collection folder", "kontrola tymczasowego katalogu kolekcji"));
    } else if (!epoch || !same(id, temp.version) ||
               szpont_publish_tree(temp.path.c_str(), nullptr, &id, &current.version, epoch)) {
        return fail(EAGAIN, tr("cannot retire staged collection folder", "nie można usunąć tymczasowego katalogu kolekcji"));
    }
    return sync_folder(parent.path, parent.version);
}

// Preview uses the nearest existing ancestor for statvfs/access. Once the
// intent is durable, bind each plan to its actual parent before staging.
Result manifest_folders(Progress &p, TransferLog &log, bool create, Result *preview = nullptr) {
    auto &m = *log.manifest;
    auto r = manifest_roots(m, !create);
    if (!r.ok) return r;
    for (auto &[path, v] : m.folders) {
        if (p.stop) return cancelled();
        if (v.filesystem) {
            Source current;
            r = directories(path, current);
            if (!r.ok) return r;
            if (!same_object(current.version, v)) return fail(EAGAIN, tr("collection branch replaced", "gałąź kolekcji podmieniona"));
        } else if (!create) {
            if (!fits(path.substr(0, path.rfind('/') + 1) + ".sz-dir-18446744073709551615"))
                return fail(ENAMETOOLONG, tr("collection staging name", "tymczasowa nazwa kolekcji"));
            struct stat st{};
            if (!lstat(path.c_str(), &st) || errno != ENOENT) return fail(EAGAIN, tr("collection branch appeared", "pojawiła się gałąź kolekcji"));
            if (preview) preview->report.push_back(tr("Create folder: ", "Utwórz katalog: ") + encode_path(path));
        } else {
            auto parent = manifest_parent(m, path);
            if (parent.path != parent_of(path)) return fail(EINVAL, tr("missing collection parent", "brak katalogu nadrzędnego kolekcji"));
            r = publish_manifest_folder(p, log, path, parent, v);
            if (!r.ok) return r;
        }
    }
    if (create) for (auto &item : log.items) {
        if (item.skipped) continue;
        auto parent = manifest_parent(m, item.target);
        if (parent.path != parent_of(item.target)) return fail(EINVAL, tr("invalid collection parent", "błędny katalog nadrzędny kolekcji"));
        item.plan->destination_parent = parent;
    }
    return ok();
}
