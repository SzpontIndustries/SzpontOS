// Freeze the entire preorder at discovery. Neither preview nor confirmation
// may adopt a newer descendant just because the root still matches.
bool scan_project(Progress &p, DocumentTemplate &doc) {
    if (doc.file.version.filesystem != doc.directory.filesystem) return false;
    // Opening the undo journal can itself create directories or checkpoints.
    const char *state = getenv("XDG_STATE_HOME"), *home = getenv("HOME");
    std::string journal;
    if (state && *state == '/') journal = state;
    else if (home && *home == '/') {
        journal = home;
        while (!journal.empty() && journal.back() == '/') journal.pop_back();
        journal += "/.local/state";
    }
    while (!journal.empty() && journal.back() == '/') journal.pop_back();
    if (inside(journal + "/szponter", doc.file.path)) return false;
    auto plan = std::make_shared<TransferPlan>();
    auto &tree = plan->tree;
    if (!snapshot(p, tree, doc.file.path, true).ok || !same(tree.front().source, doc.file.version) ||
        !S_ISDIR(tree.front().st.st_mode) || !validate(p, tree, doc.file.path, false).ok) return false;
    for (const auto &e : tree) {
        if (!S_ISREG(e.st.st_mode)) continue;
        if (payload(e) > SIZE_MAX - doc.size) return false;
        doc.size += payload(e);
        ++doc.files;
    }
    plan->source_parent = {parent_of(doc.file.path), doc.directory};
    auto &step = plan->steps.emplace_back();
    step.end = tree.size();
    step.naming = Naming::Fixed;
    doc.project = std::move(plan);
    return true;
}

Result project_target(const std::string &src, const std::string &dst, const TransferPlan &plan) {
    if (inside(dst, src) || descendant(src, dst)) return fail(EINVAL, tr("destination inside template", "cel wewnątrz szablonu"));
    struct stat st{};
    if (!retry([&] { return lstat(dst.c_str(), &st); })) return fail(EEXIST, tr("project name", "nazwa projektu"));
    if (errno != ENOENT) return fail(errno, tr("inspect project destination", "kontrola celu projektu"));
    for (const auto &e : plan.tree)
        if (S_ISDIR(e.st.st_mode) && same_object(e.source, plan.destination_parent.version))
            return fail(EINVAL, tr("destination inside template", "cel wewnątrz szablonu"));
    return ok();
}

Result plan_project(Progress &p, const Request &req, TransferPlan &plan) {
    const auto &doc = req.document_template;
    const auto &dst = req.destination;
    std::string checked;
    if (!doc.project || req.source != doc.file.path || !same(req.version, doc.file.version) ||
        !req.directory.filesystem || !fits(dst) || !decode_path(encode_path(dst), checked) || checked != dst ||
        reserved_trash_path(dst) || (!req.trash_root.empty() && inside(dst, req.trash_root)))
        return fail(EINVAL, tr("invalid project destination", "błędny cel projektu"));
    plan = *doc.project;
    auto r = pin_parent(req.source, plan.source_parent, doc.directory);
    if (r.ok) r = check(plan.source_parent.path, doc.directory);
    if (r.ok) r = pin_parent(dst, plan.destination_parent, req.directory);
    if (r.ok) r = project_target(req.source, dst, plan);
    if (r.ok) r = validate(p, plan.tree, req.source, false);
    if (r.ok) r = Publication(dst, Naming::Fixed).prepare(p, plan.tree);
    if (r.ok) r = plan_capacity(p, plan, req.source, false);
    return r;
}

Result preview_project(Progress &p, const Request &req) {
    TransferPlan plan;
    auto r = plan_project(p, req, plan);
    if (p.cancelled()) return cancelled();
    r.report.push_back(tr("Target: ", "Cel: ") + req.destination);
    r.report.push_back(tr("Template: ", "Szablon: ") + req.source);
    if (!r.ok && r.error != ENOSPC) return r;
    const auto &doc = req.document_template;
    auto summary = std::to_string(doc.files) + tr(" files · ", " plików · ") + std::to_string(plan.tree.size() - doc.files) +
                   tr(" folders · ", " katalogów · ") + std::to_string(doc.size) + " B";
    if (r.ok) r.detail = tr("New project · ", "Nowy projekt · ") + summary;
    r.report.push_back(summary);
    for (const auto &e : plan.tree) {
        if (p.cancelled()) return cancelled();
        r.report.push_back(req.name + e.suffix + (S_ISDIR(e.st.st_mode) ? "/" : " · " + std::to_string(payload(e)) + " B"));
    }
    return r;
}
