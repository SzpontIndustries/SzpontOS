Result writable_folder(const std::string &path) {
    struct statvfs fs{};
    if (!statvfs(path.c_str(), &fs) && (fs.f_flag & ST_RDONLY)) return fail(EROFS, "read-only volume");
    if (retry([&] { return access(path.c_str(), W_OK | X_OK); })) return fail(errno, "write folder");
    return ok();
}

Result transfer_access(Progress &p, const LogItem &item, bool moving) {
    auto &plan = *item.plan;
    auto r = writable_folder(plan.destination_parent.path);
    if (r.ok && moving) r = writable_folder(plan.source_parent.path);
    if (!r.ok || (!plan.steps.empty() && rename_only(plan, moving))) return r;
    auto readable = [&](size_t first, size_t end) {
        for (size_t i = first; i < end; ++i) {
            if (p.stop) return cancelled();
            const auto &entry = plan.tree[i];
            if (S_ISLNK(entry.st.st_mode)) continue;
            auto path = item.source.path + entry.suffix;
            int mode = S_ISDIR(entry.st.st_mode) ? R_OK | X_OK | (moving ? W_OK : 0) : R_OK;
            if (retry([&] { return access(path.c_str(), mode); })) {
                auto denied = fail(errno, "source access");
                denied.detail += ": " + encode_path(path);
                return denied;
            }
        }
        return ok();
    };
    if (plan.steps.empty()) return readable(0, plan.tree.size());
    for (const auto &step : plan.steps) {
        if (step.done || step.skipped) continue;
        if (step.folder.filesystem) {
            if (plan.local_merge(moving) && step.cleanup == Cleanup::Pending) {
                r = writable_folder(item.source.path + plan.tree[step.index].suffix);
                if (!r.ok) return r;
            }
            continue;
        }
        if (step.index) {
            r = writable_folder(parent_of(branch_path(item, step)));
            if (!r.ok) return r;
        }
        if (plan.local_merge(moving)) {
            if (step.replace.filesystem && !fits(parent_of(branch_path(item, step)) + "/.szponter-undo-18446744073709551615"))
                return fail(ENAMETOOLONG, "undo name");
            continue;
        }
        r = readable(step.index + step.ready, step.end);
        if (!r.ok) return r;
    }
    return ok();
}

// A preview owns no journal lock and performs no checkpoint, staging or
// cleanup. Admission repeats the checks against the exact reviewed trees.
Result plan_collection(Progress &p, Request &request, TransferLog &log, bool recovering) {
    const bool approved = !request.planned.empty();
    const bool moving = request.operation == Operation::Move;
    if (!recovering && request.operation != Operation::Copy &&
        (!request.included.empty() || std::any_of(request.planned.begin(), request.planned.end(),
            [](const auto &plan) { return plan && (plan->subset || plan->continuation); })))
        return fail(EINVAL, "Branch selection requires Copy");
    if (!request.held.empty() && request.held.size() != request.sources.size()) return fail(EINVAL, "invalid root selection");
    if (approved && request.planned.size() != request.sources.size()) return fail(EINVAL, "invalid transfer plan");
    std::set<std::string> paths;
    std::map<std::string, int> unavailable;
    auto result = validate_group(p, request, paths, unavailable);
    if (!result.ok) return result;
    paths.insert(request.protected_sources.begin(), request.protected_sources.end());
    std::map<std::string, LogItem *> pending;
    if (recovering) for (auto &item : log.items)
        if (!item.plan->continuation || !item.plan->steps.empty() || item.plan->tree.front().staged.filesystem)
            pending[item.source.path] = &item;
    std::map<unsigned long, VolumeBudget> volumes;
    if (request.manifest) {
        log.manifest = request.manifest;
        auto &m = *log.manifest;
        if (request.destination != m.destination.path || !same_object(request.directory, m.destination.version))
            return fail(EAGAIN, "collection destination changed");
        if (!approved && !recovering) {
            auto r = manifest_roots(m, true);
            if (r.ok) r = map_manifest(p, request, paths);
            if (!r.ok) return r;
        }
        if (!recovering) {
            auto r = manifest_folders(p, log, false, &result);
            if (!r.ok) return r;
            for (const auto &[path, v] : m.folders) if (!v.filesystem) {
                auto &budget = volumes[manifest_parent(m, path).version.filesystem];
                budget.peak.nodes = ++budget.live_nodes;
                budget.peak_blocks = ++budget.estimated;
            }
        }
    }
    std::set<std::string> reserved;
    p.count = request.sources.size();
    const auto prefix = request.destination == "/" ? "/" : request.destination + "/";
    for (size_t i = 0; i < request.sources.size(); ++i) {
        if (p.stop) return cancelled();
        p.item = i + 1;
        const auto &source = request.sources[i];
        const auto target = request.manifest ? request.manifest->targets.at(source.path) :
            prefix + source.path.substr(source.path.find_last_of('/') + 1);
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
        const bool held = !request.held.empty() && request.held[i];
        if (approved && plan.deferred) {
            ++result.deferred;
            result.report.push_back("[ ] Deferred: " + encode_path(source.path));
            continue;
        }
        bool deferrable = !request.manifest && !approved && !recovering && request.operation != Operation::Duplicate;
        bool complete_tree = false, complete_plan = false, changed_source = false;
        auto inspect = [&]() -> Result {
            if (!request.source_parents.empty() && (!request.source_parents[i].filesystem ||
                reserved_trash_path(source.path) || reserved_trash_path(target) || (!request.trash_root.empty() &&
                (inside(source.path, request.trash_root) || inside(target, request.trash_root))))) {
                deferrable = false;
                return fail(EACCES, "protected move location");
            }
            if (!approved && !recovering) {
                auto parent = request.source_parents.empty() ? file_version_t{} : request.source_parents[i];
                plan.destination_parent = {request.destination, request.directory};
                plan.source_parent = {parent_of(source.path), parent};
                Source pinned;
                auto r = pin_parent(source.path, pinned, parent);
                if (r.ok) plan.source_parent = pinned;
                if (auto missing = unavailable.find(source.path); missing != unavailable.end())
                    return fail(missing->second, "identify source");
                file_version_t current{};
                if (r.ok && szpont_lversion(source.path.c_str(), &current)) return fail(errno, "identify source");
                if (r.ok && !same(current, source.version)) {
                    changed_source = true;
                    return fail(EAGAIN, "source changed");
                }
                if (r.ok) r = snapshot(p, plan.tree, source.path);
                if (!r.ok) return r;
                complete_tree = true;
                if (request.manifest) {
                    if (!request.manifest->skipped[i]) {
                        plan.destination_parent = manifest_parent(*request.manifest, target);
                        plan.steps.emplace_back().end = plan.tree.size();
                    }
                } else r = select_branches(p, request, plan, result);
                if (!r.ok) return r;
                if (plan.subset) deferrable = false;
            }
            if (plan.tree.empty() || !same(plan.tree.front().source, source.version) ||
                (!request.manifest && !same_object(plan.destination_parent.version, request.directory))) return fail(EAGAIN, "snapshot changed");
            if (request.manifest && !recovering && request.manifest->skipped[i]) {
                record->skipped = true;
                return ok();
            }
            // Keep the full snapshot, but no decisions about names or
            // replacements. Recovery resolves those against live targets.
            if (held) {
                if (approved || !fits(target)) return fail(EINVAL, "invalid deferred target");
                plan.deferred = ENOSPC;
                ++result.deferred;
                return ok();
            }
            if (approved || recovering) {
                Source parent;
                auto r = pin_parent(source.path, parent, plan.source_parent.version);
                if (r.ok) r = validate_source(p, plan, source.path, moving);
                if (r.ok && approved && plan.subset) r = validate(p, plan.later, source.path, false);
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
            if (plan.subset) {
                ++result.deferred;
                if (std::any_of(plan.steps.begin(), plan.steps.end(), [](const auto &s) { return s.skipped; }))
                    return fail(EINVAL, "Uncheck skipped branches before confirming");
            }
            complete_plan = true;
            auto &root = plan.steps.front();
            // On recovery a changed target can turn a cheap rename into a
            // staged replacement. Resolve that choice before measuring it.
            // Staged branches retain their cleanup path in run_transfer_item.
            if (recovering && root.review_target && !root.ready && !root.folder.filesystem) {
                if (plan.subset) return fail(EAGAIN, "shared destination changed");
                Request local{request.operation, {}, plan.destination_parent.path, {}, plan.destination_parent.version};
                local.preserve_conflicts = true;
                auto r = resolve_target(p, request.manifest ? local : request, source, target, protect, root, plan.source_parent.version, nullptr, true);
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
                    if (szpont_lversion(path.c_str(), &v)) return fail(errno, "inspect merge folder");
                    if (!same_object(v, step.folder)) return fail(EAGAIN, "merge folder replaced");
                    if (approved && (plan.subset || plan.local_merge(moving)) && !same(v, step.folder))
                        return fail(EAGAIN, "reviewed merge folder changed");
                    plan.tree[step.index].staged = v;
                } else {
                    if (approved && step.naming == Naming::Ask) {
                        struct stat existing{};
                        if (!retry([&] { return lstat(path.c_str(), &existing); })) return fail(EAGAIN, "destination appeared");
                        if (errno != ENOENT) return fail(errno, "inspect destination");
                    }
                    if (step.protected_target) {
                        auto r = check(step.backup, step.replace);
                        if (!r.ok) return r;
                    } else if (step.replace.filesystem && !step.review_target) {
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
            auto access = transfer_access(p, *record, moving);
            if (!access.ok) return access;
            // A race during sparse measurement can leave a partial link or
            // replacement balance. Never admit another root on that basis.
            deferrable = false;
            auto &budget = volumes[plan.destination_parent.version.filesystem];
            return plan_capacity(p, plan, source.path, moving, true, false, &budget);
        };
        auto r = inspect();
        if (p.stop || r.error == ECANCELED) return cancelled();
        std::string status;
        if (!r.ok && deferrable && (access_failure(r.error) || changed_source) && fits(target)) {
            if (!complete_tree) plan.tree.clear();
            if (!complete_plan || !plan.unfinished()) plan.steps.clear(); // Never archive a prefix of a merge plan.
            plan.deferred = r.error;
            ++result.deferred;
            status = "Deferred · " + r.detail;
        } else if (!r.ok) {
            if (result.ok) {
                result.ok = false;
                result.error = r.error;
                result.conflict = r.conflict;
            }
            status = r.detail;
        } else if (held) status = "Pending in Undo history";
        else if (record->skipped) status = "Skip";
        else if (rename_only(plan, moving)) status = "Rename · no staging";
        else {
            status = plan.steps.front().folder.filesystem ? "Merge" : plan.steps.front().replace.filesystem ?
                "Replace" : plan.steps.front().naming == Naming::Alternate ? "Keep both" : moving ? "Move" : "Copy";
            status += " · " + std::to_string(plan.tree.size()) + " entries";
        }
        auto line = std::string(held ? "[ ] " : plan.deferred || record->skipped ? "[-] " : "[x] ") + status + ": " + encode_path(source.path);
        if (request.manifest) {
            auto &m = *request.manifest;
            auto offset = m.flatten ? source.path.rfind('/') + 1 : m.base.path.size() + (m.base.path != "/");
            bool renamed = target != prefix + source.path.substr(offset);
            line += " → " + encode_path(target);
            if (record->skipped || renamed) line += record->skipped ? " (conflict)" : " (keep both)";
        }
        if (!request.branch_rows.empty()) result.report.insert(result.report.begin(), line);
        else result.report.push_back(line);
    }
    p.item = 0;
    for (const auto &[fs, volume] : volumes) {
        const auto &c = volume.peak;
        if (c.state == SpaceState::Shortage && result.ok) {
            result.ok = false;
            result.error = ENOSPC;
        }
        if (result.capacity.state != SpaceState::Shortage) result.capacity = c;
        auto usage = [](bool known, size_t needed, size_t free) {
            if (!known) return std::string("unknown");
            return std::to_string(needed) + " / " + std::to_string(free) + (needed > free ? " (insufficient)" : "");
        };
        result.report.insert(result.report.begin(), "FS " + std::to_string(fs) + " · peak / available · blocks" +
            (c.blocks_known ? " (" + std::to_string(c.unit) + " B)" : "") + ": " +
            usage(c.blocks_known, c.blocks, c.free_blocks) + " · inodes: " + usage(c.nodes_known, c.nodes, c.free_nodes));
    }
    if (result.deferred && std::none_of(log.items.begin(), log.items.end(), [](const auto &item) {
        return !item.skipped && !item.plan->deferred;
    })) {
        result.ok = false;
        result.error = EACCES;
        result.detail = "Select at least one available root";
        return result;
    }
    result.detail = result.error == ENOSPC ? (!request.branch_rows.empty() ? "Insufficient space · toggle branches to fit" : !request.manifest && request.sources.size() > 1 ? "Insufficient space · toggle roots to fit" : "Insufficient space") :
        !result.ok ? "Transfer blocked · review sources" : result.deferred ?
        "Leave " + std::to_string(result.deferred) + " pending in Undo history?" : "Review transfer";
    return result;
}

Result collection_review(Request &request, TransferLog &log, Result r) {
    if (r.error == ECANCELED) return cancelled();
    if (r.report.size() < request.sources.size()) {
        r.report.push_back(r.detail);
        for (const auto &source : request.sources) r.report.push_back(encode_path(source.path));
    }
    r.report.insert(r.report.begin(), "Destination: " + encode_path(request.destination));
    if (!request.planned.empty() || request.branch_rows.size() >= r.report.size()) request.branch_rows.clear();
    if (!request.branch_rows.empty())
        r.report.insert(r.report.begin() + 1, "Enter or double-click to toggle a branch or expand folders. [~] = partial. Unchecked branches stay pending.");
    if (request.manifest) {
        r.report.insert(r.report.begin(), std::string(request.operation == Operation::Move ? "Move" : "Copy") +
            (request.manifest->flatten ? " · flatten: " : " · keep tree: ") + encode_path(request.manifest->base.path));
    } else if (request.sources.size() > 1) {
        if (request.held.empty()) request.held.resize(request.sources.size());
        r.report.insert(r.report.begin() + 1, "Enter or double-click a root to toggle and recalculate. Unchecked roots stay pending.");
    }
    request.planned.clear();
    if (r.ok) for (auto &item : log.items) request.planned.push_back(std::move(item.plan));
    request.can_redirect = !request.manifest;
    r.review = std::make_shared<Request>(request);
    return r;
}

Result preview_collection(Progress &p, Request &request) {
    if (!request.source_parents.empty() && ((!request.manifest && request.operation != Operation::Move) ||
        request.source_parents.size() != request.sources.size())) return fail(EINVAL, "invalid move selection");
    TransferLog log;
    auto r = plan_collection(p, request, log, false);
    return p.stop ? cancelled() : collection_review(request, log, std::move(r));
}
