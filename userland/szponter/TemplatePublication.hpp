// Included beside DirectoryTemplates.inc, inside the file worker namespace.
// A single selection is the root itself. For siblings, project only the
// selected branches onto a private copy of their common directory.
Result template_selection(Progress &p, const Request &req, TransferPlan &plan, const std::string &root) {
    auto &tree = plan.tree;
    const bool group = req.sources.size() > 1;
    std::vector<PendingEntry> pending;
    if (group) {
        auto &base = tree.emplace_back();
        base.source = req.directory;
        if (lstat(root.c_str(), &base.st)) return fail(errno, "inspect selection folder");
        if (!S_ISDIR(base.st.st_mode)) return fail(ENOTDIR, "selection folder");
        ++p.total_entries;
    }
    std::map<std::string, file_version_t> selected;
    for (const auto &item : req.sources) {
        if (p.cancelled()) return cancelled();
        if (!fits(item.path) || parent_of(item.path) != req.source || reserved_trash_path(item.path) ||
            (!req.trash_root.empty() && inside(item.path, req.trash_root)) ||
            !selected.emplace(item.path, item.version).second) return fail(EINVAL, "invalid selection");
        if (inside(req.destination, item.path) || descendant(item.path, req.destination))
            return fail(EINVAL, "template folder inside selection");
        pending.push_back({group ? item.path.substr(item.path.find_last_of('/')) : "", 0});
    }
    std::reverse(pending.begin(), pending.end());
    auto r = snapshot(p, tree, root, true, std::move(pending));
    if (!r.ok) return r;
    for (auto &entry : tree) {
        if (p.cancelled()) return cancelled();
        if (!group || !entry.suffix.empty()) {
            if (same_object(entry.source, plan.destination_parent.version))
                return fail(EINVAL, "template folder inside selection");
            if (group ? !entry.parent : entry.suffix.empty()) {
                auto path = group && root == "/" ? entry.suffix : root + entry.suffix;
                auto it = selected.find(path);
                if (it == selected.end() || !same(entry.source, it->second)) return fail(EAGAIN, "selection changed");
            }
        }
        // Never propagate public access or special mode bits into Templates.
        entry.st.st_mode = S_ISDIR(entry.st.st_mode) ? S_IFDIR | 0700 : S_IFREG | 0600 | (entry.st.st_mode & 0100);
    }
    auto &step = plan.steps.emplace_back();
    step.end = tree.size();
    step.naming = Naming::Fixed;
    return ok();
}

Result save_template(Progress &p, const Request &req) {
    const auto &folder = req.destination;
    const auto &name = req.name;
    const auto dst = folder + "/" + name;
    if (req.sources.empty() || req.sources.size() > 65535 || !req.directory.filesystem ||
        folder.empty() || folder == "/" || folder.back() == '/' || reserved_trash_path(dst) ||
        (!req.trash_root.empty() && inside(dst, req.trash_root)) || !fits(dst) || name.empty() ||
        name.front() == '.' || name.find('/') != name.npos ||
        std::any_of(name.begin(), name.end(), [](unsigned char c) { return c < 32 || c == 127; }))
        return fail(EINVAL, "invalid template name or location");
    Source source, destination;
    auto r = directories(req.source, source);
    if (r.ok) r = directories(folder, destination);
    if (!r.ok) return r;
    if (!same_object(source.version, req.directory)) return fail(EAGAIN, "selection folder changed");
    struct stat st{};
    if (lstat(folder.c_str(), &st) || st.st_uid != geteuid() || (st.st_mode & 0022) ||
        access(folder.c_str(), R_OK | W_OK | X_OK)) return fail(EACCES, "unsafe or unwritable template folder");
    if (!lstat(dst.c_str(), &st)) return fail(EEXIST, "Nazwa zajęta. Wybierz inną nazwę szablonu");
    if (errno != ENOENT) return fail(errno, "inspect template name");

    const bool group = req.sources.size() > 1;
    const auto &root = group ? req.source : req.sources.front().path;
    auto plan = req.template_plan;
    if (!plan) {
        auto preview = std::make_shared<TransferPlan>();
        preview->source_parent = source;
        preview->destination_parent = destination;
        r = template_selection(p, req, *preview, root);
        if (!r.ok) return r;
        plan = std::move(preview);
    } else if (plan->tree.empty() || plan->destination_parent.path != folder ||
               !same(plan->destination_parent.version, destination.version) ||
               !same_object(plan->source_parent.version, source.version)) return fail(EAGAIN, "template location changed");

    const auto &tree = plan->tree;
    Publication target(dst, Naming::Fixed);
    target.saving_template = true;
    r = validate(p, tree, root, false);
    if (r.ok) r = target.prepare(p, tree);
    if (r.ok) r = plan_capacity(p, *plan, root, false);
    if (r.ok) r = check(folder, destination.version);
    if (!r.ok) return r;
    if (req.template_plan) {
        p.total_entries = tree.size();
        for (const auto &entry : tree) p.total_bytes += payload(entry);
        Transfer expected{tree.front().source, destination.version, false};
        if (!group) expected.source_parent = source.version;
        return publish_copy(p, root, target, expected, nullptr, nullptr, {}, &tree);
    }
    r.detail = S_ISDIR(tree.front().st.st_mode) ? "Szablon projektu" : "Szablon dokumentu";
    r.report.push_back("Źródło: " + root);
    r.report.push_back("Cel: " + dst);
    for (const auto &entry : tree) {
        if (p.cancelled()) return cancelled();
        r.report.push_back(name + entry.suffix + (S_ISDIR(entry.st.st_mode) ? "/" : " · " + std::to_string(payload(entry)) + " B"));
    }
    r.template_plan = std::move(plan);
    return r;
}
