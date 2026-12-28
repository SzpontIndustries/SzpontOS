// Included in FileOperations.cpp's worker namespace.
constexpr int tree_flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;

bool tree_component(const std::string &name) {
    return !name.empty() && name != "." && name != ".." && name.size() <= component_limit &&
           name.find('/') == std::string::npos &&
           std::none_of(name.begin(), name.end(), [](unsigned char c) { return c < 32 || c == 127; });
}

// Reopen from the namespace root, never through a multi-component open.
// A descriptor alone would remain usable after its ancestor was moved away.
Result tree_parent(const Request &request, const std::vector<DirectoryLevel> &levels,
                   size_t count, int &fd, file_version_t &version) {
    fd = retry([] { return open("/", tree_flags); });
    if (fd < 0) return fail(errno, tr("open root", "otwarcie katalogu głównego"));
    auto descend = [&](const std::string &name) {
        int next = retry([&] { return openat(fd, name.c_str(), tree_flags); });
        if (next < 0) return fail(errno, name.c_str());
        Result r = ok();
        finish(fd, r);
        fd = next;
        return r;
    };
    auto identify = [&](const file_version_t &expected) {
        if (retry([&] { return fversion(fd, &version); })) return fail(errno, tr("identify folder", "identyfikacja katalogu"));
        return same_object(expected, version) ? ok() : fail(EAGAIN, tr("folder replaced", "katalog podmieniony"));
    };
    const auto &base = request.destination;
    for (size_t start = 1; start < base.size();) {
        auto end = base.find('/', start);
        auto name = base.substr(start, end - start);
        if (!tree_component(name)) return fail(EINVAL, tr("base folder", "katalog bazowy"));
        auto r = descend(name);
        if (!r.ok) return r;
        if (end == std::string::npos) break;
        start = end + 1;
    }
    auto r = identify(request.directory);
    for (size_t i = 0; r.ok && i < count; ++i) {
        r = descend(levels[i].name);
        if (r.ok) r = identify(levels[i].identity);
    }
    return r;
}

Result tree_level(Progress &progress, int parent, file_version_t before,
                  DirectoryLevel &level, bool preview) {
    const char *name = level.name.c_str();
    const bool publish = !preview && !level.identity.filesystem;
    if (publish) {
        if (level.created) return fail(EAGAIN, tr("unknown folder identity", "nieznana tożsamość katalogu"));
        progress.phase = Phase::Publishing;
        if (progress.stop || !progress.commit()) return cancelled();
        if (retry([&] { return mkdirat(parent, name, 0755); })) return fail(errno, name);
        level.created = level.needs_sync = true;
    }

    int child = retry([&] { return openat(parent, name, tree_flags); });
    file_version_t actual{};
    Result r = ok();
    if (child < 0) {
        if (preview && errno == ENOENT) return ok();
        r = fail(errno, name);
    } else if (retry([&] { return fversion(child, &actual); })) r = fail(errno, name);
    else if (!actual.filesystem) r = fail(ENOTSUP, name);
    else if (publish) {
        // mkdirat has no returned handle. Require exactly one parent mutation
        // between the snapshot and opening the child, as in create_entry.
        ++before.changes;
        r = check({}, before, parent);
        if (r.ok && actual.filesystem != before.filesystem) r = fail(EAGAIN, name);
    } else if (!preview && !same_object(level.identity, actual)) r = fail(EAGAIN, name);
    if (r.ok) level.identity = actual;

    // Never interrupt a publication between mkdir and the two sync attempts.
    // On retry, only sync an already published directory after reidentifying it.
    if (publish || (r.ok && level.needs_sync)) {
        progress.phase = Phase::Syncing;
        Result child_sync = ok(), parent_sync = ok();
        if (child >= 0) flush(child, child_sync);
        flush(parent, parent_sync);
        if (r.ok) r = child_sync.ok ? parent_sync : child_sync;
    }
    if (child >= 0) finish(child, r);
    return r;
}

Result directory_tree(Progress &progress, const Request &request) {
    const auto &base = request.destination;
    const auto &name = request.name;
    if (base.empty() || base.front() != '/' || (base.size() > 1 && base.back() == '/') ||
        name.empty() || name.front() == '/') return fail(EINVAL, tr("relative path required", "wymagana ścieżka względna"));
    const auto target = (base == "/" ? "" : base) + "/" + name;
    if (target.size() > path_limit || std::count(target.begin(), target.end(), '/') > depth_limit)
        return fail(ENAMETOOLONG, tr("destination", "cel"));
    if (reserved_trash_path(target) || (!request.trash_root.empty() && inside(target, request.trash_root)))
        return fail(EACCES, tr("reserved Trash location", "lokalizacja zastrzeżona dla kosza"));

    const bool preview = request.levels.empty();
    std::vector<DirectoryLevel> levels;
    for (size_t start = 0;;) {
        auto end = name.find('/', start);
        auto part = name.substr(start, end - start);
        if (!tree_component(part)) return fail(part.size() > component_limit ? ENAMETOOLONG : EINVAL, tr("folder name", "nazwa katalogu"));
        if (preview) levels.push_back({part});
        else {
            size_t i = levels.size();
            if (i >= request.levels.size() || request.levels[i].name != part) return fail(EINVAL, tr("folder plan", "plan katalogów"));
            levels.push_back(request.levels[i]);
        }
        if (end == std::string::npos) break;
        start = end + 1;
    }
    if (!preview && levels.size() != request.levels.size()) return fail(EINVAL, tr("folder plan", "plan katalogów"));

    progress.count = levels.size();
    Result r = ok();
    size_t i = 0;
    for (; i < levels.size(); ++i) {
        progress.item = i + 1;
        progress.phase = Phase::Verifying;
        if (progress.stop || progress.cancelled()) { r = cancelled(); break; }
        int fd;
        file_version_t parent{};
        r = tree_parent(request, levels, i, fd, parent);
        if (r.ok) r = tree_level(progress, fd, parent, levels[i], preview);
        if (fd >= 0) finish(fd, r);
        if (!r.ok || (preview && !levels[i].identity.filesystem)) break;
        levels[i].needs_sync = false;
        // Each directory is its own commit boundary. stop latches cancellation
        // requested while the gate was closed for the preceding mkdir/sync.
        if (progress.gate == Gate::Committed) progress.gate = Gate::Open;
    }
    if (r.ok && !preview) {
        int fd;
        file_version_t leaf{};
        r = tree_parent(request, levels, levels.size(), fd, leaf);
        if (fd >= 0) finish(fd, r);
        if (r.ok) r.created = leaf;
    }

    if (r.ok) r.detail = preview ? tr("Folder hierarchy plan", "Plan hierarchii katalogów") : tr("Destination folder: ", "Katalog docelowy: ") + target;
    else {
        r.report.push_back(r.detail);
        r.report.push_back(tr("Stopped at: ", "Zatrzymano przy: ") + levels[std::min(i, levels.size() - 1)].name);
    }
    r.report.push_back(tr("Base folder: ", "Katalog bazowy: ") + base);
    bool resumable = !preview, missing = false;
    for (const auto &level : levels) {
        if (level.created) {
            r.published = true;
            r.sync_failed |= level.needs_sync;
            if (!level.identity.filesystem) resumable = false;
        } else if (!level.identity.filesystem && !missing && !preview) {
            missing = true;
            if (!r.ok) r.report.push_back(tr("First not created: ", "Pierwszy nieutworzony: ") + level.name);
        }
        const char *label = level.created ? (!level.identity.filesystem ? tr("Created, uncertain identity: ", "Utworzono, niepewna tożsamość: ") :
            level.needs_sync ? tr("Created, save unconfirmed: ", "Utworzono, zapis niepotwierdzony: ") : tr("Created: ", "Utworzono: ")) :
            level.identity.filesystem ? tr("Exists: ", "Istnieje: ") : preview && !r.ok ? tr("Unverified: ", "Niezweryfikowany: ") : tr("To create: ", "Do utworzenia: ");
        r.report.push_back(label + level.name);
    }
    r.partial = r.published && !r.ok;
    if ((preview && r.ok) || resumable) r.levels = std::move(levels);
    return r;
}
