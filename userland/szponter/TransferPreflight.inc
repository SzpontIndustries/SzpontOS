// A preview owns no journal lock and performs no checkpoint, staging or
// cleanup. Admission repeats the checks against the exact reviewed trees.
Result plan_collection(Progress &p, Request &request, TransferLog &log, bool recovering) {
    const bool approved = !request.planned.empty();
    const bool moving = request.operation == Operation::Move;
    if (approved && request.planned.size() != request.sources.size()) return fail(EINVAL, "invalid transfer plan");
    std::set<std::string> paths;
    std::map<std::string, int> unavailable;
    auto result = validate_group(p, request, paths, unavailable);
    if (!result.ok) return result;
    paths.insert(request.protected_sources.begin(), request.protected_sources.end());
    std::map<std::string, LogItem *> pending;
    if (recovering) for (auto &item : log.items) pending.emplace(item.source.path, &item);
    std::map<unsigned long, VolumeBudget> volumes;
    std::set<std::string> reserved;
    p.count = request.sources.size();
    const auto prefix = request.destination == "/" ? "/" : request.destination + "/";
    for (size_t i = 0; i < request.sources.size(); ++i) {
        if (p.stop) return cancelled();
        p.item = i + 1;
        const auto &source = request.sources[i];
        const auto target = prefix + source.path.substr(source.path.find_last_of('/') + 1);
        LogItem *record;
        if (recovering) {
            auto found = pending.find(source.path);
            if (found == pending.end() || found->second->target != target) return fail(EAGAIN, "transfer intent changed");
            record = found->second;
        } else {
            record = &log.items.emplace_back();
            record->source = source;
            record->target = target;
            if (approved) record->plan = request.planned[i];
            if (!record->plan) return fail(EINVAL, "missing transfer snapshot");
        }
        auto &plan = *record->plan;
        auto inspect = [&]() -> Result {
            if (auto missing = unavailable.find(source.path); missing != unavailable.end())
                return fail(missing->second, "identify source");
            if (!request.source_parents.empty() && (!request.source_parents[i].filesystem ||
                reserved_trash_path(source.path) || reserved_trash_path(target) || (!request.trash_root.empty() &&
                (inside(source.path, request.trash_root) || inside(target, request.trash_root)))))
                return fail(EACCES, "protected move location");
            if (!approved && !recovering) {
                auto parent = request.source_parents.empty() ? file_version_t{} : request.source_parents[i];
                auto r = pin_parent(source.path, plan.source_parent, parent);
                if (r.ok) r = pin_parent(target, plan.destination_parent, request.directory);
                if (r.ok) r = check(source.path, source.version);
                if (r.ok) r = snapshot(p, plan.tree, source.path);
                if (!r.ok) return r;
            }
            if (plan.tree.empty() || !same(plan.tree.front().source, source.version) ||
                !same_object(plan.destination_parent.version, request.directory)) return fail(EAGAIN, "snapshot changed");
            if (approved || recovering) {
                Source parent;
                auto r = pin_parent(source.path, parent, plan.source_parent.version);
                if (r.ok) r = validate(p, plan.tree, source.path, false);
                if (!r.ok) return r;
            }
            auto child = paths.lower_bound(target + "/");
            bool protect = paths.count(target) || (child != paths.end() && inside(*child, target));
            if (plan.steps.empty()) {
                if (approved) record->skipped = true;
                else {
                    auto r = prepare_transfer(p, request, source, target, protect, plan);
                    if (!r.ok) return r;
                    record->skipped = r.skipped;
                }
            }
            if (record->skipped) return ok();
            auto &root = plan.steps.front();
            // On recovery a changed target can turn a cheap rename into a
            // staged replacement. Resolve that choice before measuring it.
            // Staged branches retain their cleanup path in run_transfer_item.
            if (recovering && root.review_target && !root.ready && !root.folder.filesystem) {
                auto r = resolve_target(p, request, source, target, protect, root, plan.source_parent.version, nullptr, true);
                if (!r.ok) return r;
                root.review_target = false;
                if (r.skipped) {
                    record->skipped = true;
                    return ok();
                }
            }
            if (root.naming == Naming::Ask && !root.folder.filesystem && reserved.count(target) &&
                !approved && !root.ready && !root.review_target) {
                // An earlier item will create this currently absent name.
                Conflict conflict{};
                conflict.existing.file.path = target;
                conflict.keep_only = true;
                if (ask_conflict(p, conflict) != Decision::KeepBoth) {
                    record->skipped = true;
                    plan.steps.clear();
                    return ok();
                }
                root.naming = Naming::Alternate;
            }
            paths.insert(target);
            for (auto &step : plan.steps) {
                if (p.stop) return cancelled();
                if (step.skipped || step.done) continue;
                const auto path = target + plan.tree[step.index].suffix;
                if (step.folder.filesystem) {
                    file_version_t v{};
                    if (szpont_lversion(path.c_str(), &v) || !same_object(v, step.folder))
                        return fail(EAGAIN, "merge folder replaced");
                    plan.tree[step.index].staged = v;
                } else {
                    if (approved && step.naming == Naming::Ask) {
                        struct stat existing{};
                        if (!retry([&] { return lstat(path.c_str(), &existing); })) return fail(EAGAIN, "destination appeared");
                        if (errno != ENOENT) return fail(errno, "inspect destination");
                    }
                    if (step.replace.filesystem && !step.review_target) {
                        auto r = check(path, step.replace);
                        if (!r.ok) return r;
                    }
                    Publication name(path, step.naming);
                    auto r = name.prepare(p, plan.tree, step.index, step.end);
                    while (r.ok && step.naming == Naming::Alternate && reserved.count(name.path))
                        r = name.alternate(p);
                    if (!r.ok) return r;
                    reserved.insert(name.path);
                    paths.insert(name.path);
                }
            }
            if (rename_only(plan, moving)) return ok();
            auto &budget = volumes[plan.destination_parent.version.filesystem];
            return plan_capacity(p, plan, source.path, moving, true, false, &budget);
        };
        auto r = inspect();
        if (p.stop || r.error == ECANCELED) return cancelled();
        std::string status;
        if (!r.ok) {
            if (result.ok) {
                result.ok = false;
                result.error = r.error;
                result.conflict = r.conflict;
            }
            status = r.error == ENOSPC && p.capacity.state == SpaceState::Shortage ?
                (p.capacity.node_shortage ? "Insufficient inodes" : "Insufficient blocks") : r.detail;
        } else if (record->skipped) status = "Skip";
        else if (rename_only(plan, moving)) status = "Rename · no staging";
        else {
            status = plan.steps.front().folder.filesystem ? "Merge" : plan.steps.front().replace.filesystem ?
                "Replace" : plan.steps.front().naming == Naming::Alternate ? "Keep both" : moving ? "Move" : "Copy";
            status += " · " + std::to_string(plan.tree.size()) + " entries";
        }
        result.report.push_back(status + ": " + encode_path(source.path));
    }
    p.item = 0;
    for (const auto &[fs, volume] : volumes) {
        const auto &c = volume.peak;
        if (result.capacity.state != SpaceState::Shortage) result.capacity = c;
        auto usage = [](bool known, size_t needed, size_t free) {
            if (!known) return std::string("unknown");
            return std::to_string(needed) + " / " + std::to_string(free) + (needed > free ? " (insufficient)" : "");
        };
        result.report.insert(result.report.begin(), "FS " + std::to_string(fs) + " · peak / available · blocks" +
            (c.blocks_known ? " (" + std::to_string(c.unit) + " B)" : "") + ": " +
            usage(c.blocks_known, c.blocks, c.free_blocks) + " · inodes: " + usage(c.nodes_known, c.nodes, c.free_nodes));
    }
    result.detail = result.ok ? "Review transfer" : "Transfer blocked · review sources";
    return result;
}

Result collection_review(Request &request, TransferLog &log, Result r) {
    if (r.error == ECANCELED) return cancelled();
    if (r.report.empty()) {
        r.report.push_back(r.detail);
        for (const auto &source : request.sources) r.report.push_back(encode_path(source.path));
    }
    r.report.insert(r.report.begin(), "Destination: " + encode_path(request.destination));
    request.planned.clear();
    if (r.ok) for (auto &item : log.items) request.planned.push_back(std::move(item.plan));
    request.can_redirect = true;
    r.review = std::make_shared<Request>(request);
    return r;
}

Result preview_collection(Progress &p, Request &request) {
    if (!request.source_parents.empty() && (request.operation != Operation::Move ||
        request.source_parents.size() != request.sources.size())) return fail(EINVAL, "invalid move selection");
    TransferLog log;
    auto r = plan_collection(p, request, log, false);
    return p.stop ? cancelled() : collection_review(request, log, std::move(r));
}
