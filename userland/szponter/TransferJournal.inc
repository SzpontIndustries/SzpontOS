// SZU2 extends the SZU1 group list with one in-flight transaction. The same
// directory lock and compare-and-publish cover checkpoints and promotion.
using LogItem = TransferLog::Item;
using LogStep = TransferPlan::Step;

// An intent with an exact final name but no publication acknowledgement
// straddles rename. Only reconciliation may classify that outcome.
enum class PublicationState : unsigned { Before, Ambiguous, NeedsSync, Confirmed, Skipped };

PublicationState publication_state(const LogStep &s) {
    if (s.skipped) return PublicationState::Skipped;
    if (s.sync_failed) return PublicationState::NeedsSync;
    if (s.done) return PublicationState::Confirmed;
    return s.published_name.empty() ? PublicationState::Before : PublicationState::Ambiguous;
}

std::string branch_path(const LogItem &item, const LogStep &step) {
    auto path = item.target + item.plan->tree[step.index].suffix;
    if (!step.published_name.empty()) path.replace(path.find_last_of('/') + 1, std::string::npos, step.published_name);
    return path;
}

bool archive_transfer(Archive &a, TransferLog &log) {
    size_t count = log.items.size(), batch = log.batch;
    unsigned op = static_cast<unsigned>(log.operation);
    if (!a.number(log.id) || !log.id || !a.number(log.revision) || !log.revision || !a.number(op) ||
        op > static_cast<unsigned>(Operation::Move) || !a.number(batch) || batch > 1 ||
        !a.number(count) || !count || count > 32768 || (!batch && count != 1)) return false;
    log.operation = static_cast<Operation>(op);
    log.batch = batch;
    std::set<std::string> sources;
    for (size_t n = 0; n < count; ++n) {
        if (a.reading) log.items.emplace_back();
        auto &item = log.items[n];
        auto &p = *item.plan;
        unsigned flags = item.skipped | (item.removing << 1);
        if (!a.path(item.source.path) || !sources.insert(item.source.path).second || !a.version(item.source.version) ||
            !a.path(item.target) || !a.version(p.source_parent.version) || !a.version(p.destination_parent.version) ||
            !a.number(flags) || flags > 3 || !a.number(item.remaining)) return false;
        item.skipped = flags & 1;
        item.removing = flags & 2;
        p.source_parent.path = parent_of(item.source.path);
        p.destination_parent.path = parent_of(item.target);
        Receipt snapshot;
        snapshot.published = item.source.path;
        snapshot.tree.swap(p.tree);
        bool valid = a.tree(snapshot, true);
        snapshot.tree.swap(p.tree);
        if (!valid || p.tree.empty() || !same(p.tree.front().source, item.source.version) ||
            item.remaining > p.tree.size()) return false;
        size_t steps = p.steps.size(), next = 0;
        if (!a.number(steps) || steps > p.tree.size()) return false;
        std::vector<size_t> ends(p.tree.size());
        for (size_t i = p.tree.size(); i-- > 0;) {
            ends[i] = std::max(ends[i], i + 1);
            auto parent = p.tree[i].parent;
            ends[parent] = std::max(ends[parent], ends[i]);
        }
        for (size_t i = 0; i < steps; ++i) {
            if (a.reading) p.steps.emplace_back();
            auto &s = p.steps[i];
            unsigned naming = static_cast<unsigned>(s.naming);
            auto state = publication_state(s);
            if (!a.number(s.index) || s.index != next || next >= p.tree.size() || !a.number(s.end) ||
                s.end != ends[next] || !a.version(s.folder, true) || !a.version(s.replace, true) ||
                !a.number(naming) || naming > static_cast<unsigned>(Naming::Alternate) || !a.number(state) ||
                state > PublicationState::Skipped ||
                !a.number(s.reclaim_sectors) || !a.number(s.target_links) || !a.text(s.published_name, component_limit) ||
                s.published_name.find('/') != std::string::npos || !a.path(s.temporary, true) || !a.number(s.ready) ||
                s.ready > s.end - s.index || (s.ready && s.temporary.empty()) ||
                !a.number(s.finalized) || s.finalized > s.ready || (s.finalized && s.ready != s.end - s.index) ||
                !a.path(s.scratch, true)) return false;
            s.naming = static_cast<Naming>(naming);
            s.skipped = state == PublicationState::Skipped;
            s.done = state == PublicationState::Confirmed;
            s.sync_failed = state == PublicationState::NeedsSync;
            if (!s.scratch.empty() && (!s.ready || s.ready == s.end - s.index ||
                parent_of(s.scratch) != parent_of(s.temporary) || !p.tree[next + s.ready].staged.filesystem)) return false;
            if (publication_state(s) != state || s.published_name == "." || s.published_name == ".." ||
                ((s.done || s.sync_failed) && s.published_name.empty()) || (s.folder.filesystem && !S_ISDIR(p.tree[next].st.st_mode)) ||
                (!s.temporary.empty() && parent_of(s.temporary) != parent_of(branch_path(item, s))) ||
                (!s.published_name.empty() && (!fits(branch_path(item, s)) || !p.tree[next].staged.filesystem))) return false;
            for (size_t j = 0; j < s.ready; ++j)
                if (p.tree[next + j].staged_owner < next) return false;
            next = s.folder.filesystem ? next + 1 : s.end;
        }
        if (steps && next != p.tree.size()) return false;
    }
    return true;
}

Result checkpoint(TransferLog &log) {
    if (log.error) return fail(log.error, "transfer journal stopped");
    ++log.revision;
    auto r = log.owner->save();
    if (!r.ok) log.error = r.error;
    return r;
}

std::string pending_document(TransferLog &log) { return log.step->scratch; }

Result stage_intent(TransferLog &log, const std::string &scratch, const file_version_t &version) {
    auto &s = *log.step;
    s.scratch = scratch;
    log.current->plan->tree[s.index + s.ready].staged = version;
    return checkpoint(log);
}

Result staged_prefix(TransferLog &log, const Tree &tree, const std::string &tmp, size_t ready, size_t finalized) {
    auto &s = *log.step;
    s.temporary = tmp;
    s.scratch.clear();
    s.ready = ready;
    s.finalized = finalized;
    for (size_t i = 0; i < ready; ++i) {
        auto &e = log.current->plan->tree[s.index + i];
        e.staged = tree[tree[i].staged_owner].staged;
        e.staged_owner = s.index + tree[i].staged_owner;
    }
    return checkpoint(log);
}

Result before_publish(TransferLog &log, const Tree &tree, const std::string &dst,
                      const std::string &temporary, Naming naming) {
    auto &item = *log.current;
    auto &step = *log.step;
    step.temporary = temporary;
    step.ready = temporary.empty() ? 0 : tree.size();
    step.naming = naming;
    step.published_name = dst.substr(dst.find_last_of('/') + 1);
    for (size_t i = 0; i < tree.size(); ++i) {
        auto &e = item.plan->tree[step.index + i];
        e.staged = temporary.empty() ? tree[i].source : tree[tree[i].staged_owner].staged;
        e.staged_owner = step.index + (temporary.empty() ? i : tree[i].staged_owner);
        if (step.index) e.merged_suffix = dst.substr(item.target.size()) + tree[i].suffix;
    }
    // This write changes the global tree epoch. Take the publication fence
    // only after the intent and exact staged versions are durable.
    return checkpoint(log);
}

Result awaiting_sync(TransferLog &log) {
    log.step->sync_failed = true;
    return checkpoint(log);
}

Result published_step(TransferLog &log, bool renamed) {
    log.step->sync_failed = false;
    log.step->done = true;
    if (renamed) log.current->removing = true;
    return checkpoint(log);
}

Result removal_checkpoint(TransferLog &log, size_t remaining) {
    auto &item = *log.current;
    item.removing = true;
    item.remaining = remaining;
    if (!remaining) {
        auto r = sync_folder(item.plan->source_parent.path);
        if (!r.ok) { log.error = r.error; return r; }
    }
    return checkpoint(log);
}

Result begin_transfer(Progress &p, Request &request, TransferLog &log) {
    if (getentropy(&log.id, sizeof(log.id)) || !log.id ||
        std::any_of(log.owner->groups.begin(), log.owner->groups.end(), [&](auto &g) { return g.id == log.id; }))
        return fail(EIO, "transfer identifier");
    log.operation = request.operation;
    log.batch = !request.sources.empty();
    if (log.batch) {
        std::set<std::string> paths;
        std::map<std::string, int> unavailable;
        auto r = validate_group(p, request, paths, unavailable);
        if (!r.ok) return r;
        if (!unavailable.empty()) return fail(unavailable.begin()->second, "identify transfer sources");
        request.snapshot_sources = false;
    }
    // Freeze descendants even for later items: a directory's own version
    // cannot detect a write to a file several levels down.
    for (size_t n = 0; n < std::max<size_t>(1, request.sources.size()); ++n) {
        auto &item = log.items.emplace_back();
        item.source = log.batch ? request.sources[n] : Source{request.source, request.version};
        item.target = request.destination;
        if (log.batch) item.target += (item.target == "/" ? "" : "/") +
            item.source.path.substr(item.source.path.find_last_of('/') + 1);
        auto &plan = *item.plan;
        auto r = pin_parent(item.target, plan.destination_parent, request.directory);
        if (r.ok) r = pin_parent(item.source.path, plan.source_parent);
        if (r.ok) r = check(item.source.path, item.source.version);
        if (r.ok) r = snapshot(p, plan.tree, item.source.path);
        if (!r.ok) return r;
        if (!same(item.source.version, plan.tree.front().source)) return fail(EAGAIN, "source changed");
    }
    return checkpoint(log);
}

bool needs_removal(const TransferLog &log, const LogItem &item) {
    const auto &plan = *item.plan;
    return log.operation == Operation::Move && !item.skipped && !plan.steps.empty() && !plan.unfinished() &&
        (!item.removing || item.remaining) &&
        std::none_of(plan.steps.begin(), plan.steps.end(), [](auto &s) { return s.skipped; });
}

bool pending_item(const TransferLog &log, const LogItem &item) {
    return !item.skipped && (item.plan->steps.empty() || item.plan->unfinished() || needs_removal(log, item));
}

// erase consumes a preorder tree backwards. Only a missing suffix, with
// exactly the predicted parent/link counters, can extend a saved checkpoint.
Result remaining_source(Progress &p, LogItem &item, Tree &tree) {
    tree = item.plan->tree;
    if (item.removing) {
        while (!tree.empty()) {
            const auto &e = tree.back();
            file_version_t actual{};
            if (!szpont_lversion((item.source.path + e.suffix).c_str(), &actual)) break;
            if (errno != ENOENT) return fail(errno, "inspect remaining source");
            if (tree.size() > 1) {
                ++tree[e.parent].source.changes;
                if (S_ISREG(e.st.st_mode) && e.st.st_nlink > 1)
                    for (size_t j = 0; j + 1 < tree.size(); ++j)
                        if (same(tree[j].source, e.source)) ++tree[j].source.changes;
            }
            tree.pop_back();
        }
        if (tree.size() > item.remaining) return fail(EAGAIN, "removed source reappeared");
    }
    auto r = validate(p, tree, item.source.path, false);
    if (r.ok && item.removing) item.remaining = tree.size();
    return r;
}

Result reconcile(Progress &p, TransferLog &log, LogItem &item) {
    auto &plan = *item.plan;
    Source parent;
    auto r = pin_parent(item.target, parent, plan.destination_parent.version);
    if (r.ok) r = pin_parent(item.source.path, parent, plan.source_parent.version);
    if (!r.ok) return r;
    for (auto &step : plan.steps) {
        if (p.stop) return cancelled();
        if (step.skipped) continue;
        auto &root = plan.tree[step.index];
        auto path = branch_path(item, step);
        file_version_t v{};
        bool exists = !szpont_lversion(path.c_str(), &v);
        if (!exists && errno != ENOENT) return fail(errno, "inspect transfer destination");
        if (step.folder.filesystem) {
            if (!same_object(v, step.folder)) return fail(EAGAIN, "merge folder replaced");
            root.staged = v;
            continue;
        }
        if (!step.published_name.empty() && same(v, root.staged)) {
            // Never infer a commit from a matching name or file size.
            const bool rename = step.temporary.empty();
            auto &old = rename ? item.source.path : step.temporary;
            if ((!step.done || rename) && (!szpont_lversion(old.c_str(), &v) || errno != ENOENT))
                return fail(EAGAIN, "ambiguous publication");
            for (size_t i = step.index; i < step.end; ++i) {
                auto &e = plan.tree[i];
                r = check(path + e.suffix.substr(root.suffix.size()), e.staged);
                if (!r.ok) return r;
            }
            if (!step.done) {
                step.sync_failed = true;
                r = sync_folder(parent_of(path));
                if (!r.ok) return r;
                step.sync_failed = false;
            }
            step.done = true;
            if (rename) item.removing = true;
        } else if (step.done || step.sync_failed || (step.replace.filesystem ? !same(v, step.replace) :
                   exists && (step.naming != Naming::Alternate || !step.published_name.empty())))
            return fail(EAGAIN, "destination changed since planning");
        else {
            if (step.ready && szpont_lversion(step.temporary.c_str(), &v)) {
                if (errno != ENOENT) return fail(errno, "inspect temporary tree");
                return fail(EAGAIN, "staging tree missing");
            }
            step.published_name.clear();
            if (!step.ready) step.temporary.clear();
            if (!step.scratch.empty()) {
                // Exactly one guarded rename may have occurred between the
                // scratch intent and the next durable prefix.
                auto &entry = plan.tree[step.index + step.ready];
                const auto dst = step.temporary + entry.suffix.substr(root.suffix.size());
                if (szpont_lversion(step.scratch.c_str(), &v)) {
                    if (errno != ENOENT) return fail(errno, "inspect staged document");
                    r = check(dst, entry.staged);
                    if (!r.ok) return r;
                    ++plan.tree[entry.parent].staged.changes;
                    ++step.ready;
                    step.scratch.clear();
                } else if (!same(v, entry.staged) || !szpont_lversion(dst.c_str(), &v) || errno != ENOENT)
                    return fail(EAGAIN, "ambiguous staged document");
            }
            for (size_t i = step.index; i < step.end; ++i) {
                auto &e = plan.tree[i];
                if (i - step.index < step.ready) {
                    r = check(step.temporary + e.suffix.substr(root.suffix.size()), e.staged);
                    if (!r.ok) return fail(r.error, "temporary tree changed");
                } else if (step.scratch.empty() || i != step.index + step.ready) {
                    e.staged = {};
                    e.staged_owner = i;
                }
                e.merged_suffix.clear();
            }
        }
    }
    if (pending_item(log, item) || item.removing) {
        Tree rest;
        r = remaining_source(p, item, rest);
        if (r.ok && item.removing) r = sync_folder(plan.source_parent.path);
    }
    return r;
}

Result resume_removal(Progress &p, TransferLog &log, LogItem &item) {
    Tree tree;
    auto r = remaining_source(p, item, tree);
    if (!r.ok || tree.empty()) return r;
    auto &plan = *item.plan;
    auto dst = branch_path(item, plan.steps.front());
    p.gate = Gate::Open;
    if (p.stop) return cancelled();
    r = compare_tree(p, tree, item.source.path, dst, Phase::ComparingPublished);
    Source parent;
    if (r.ok) r = pin_parent(item.source.path, parent, plan.source_parent.version);
    if (!r.ok) return r;
    log.current = &item;
    return erase(p, tree, item.source.path, false, dst, &parent.version, false, nullptr, &plan.destination_parent.version);
}

// Derive receipts only from pre-publication versions, never from a fresh
// snapshot. A retained move must guard both copies when undone.
Receipts confirmed(const TransferLog &log, bool &irreversible) {
    Receipts receipts;
    for (const auto &item : log.items) {
        auto &plan = *item.plan;
        const bool moving = log.operation == Operation::Move;
        const bool removed = item.removing && !item.remaining;
        std::map<size_t, std::shared_ptr<Receipt>> folders;
        for (const auto &s : plan.steps) {
            const auto &root = plan.tree[s.index];
            if (s.folder.filesystem && removed) {
                auto folder = std::make_shared<Receipt>();
                folder->original = item.source.path + root.suffix;
                folder->original_parent = plan.source_parent.version;
                folder->folder_mode = root.st.st_mode & 0777;
                if (s.index) folder->container = folders.at(root.parent);
                folders.emplace(s.index, folder);
            }
            if (!s.done) continue;
            auto path = branch_path(item, s);
            if (s.replace.filesystem) {
                irreversible = true;
                receipts.erase(std::remove_if(receipts.begin(), receipts.end(), [&](auto &r) {
                    return r->published == path;
                }), receipts.end());
                continue;
            }
            auto r = std::make_shared<Receipt>();
            r->published = path;
            r->parent = s.index ? plan.tree[root.parent].staged : plan.destination_parent.version;
            if (moving) {
                r->original = item.source.path + root.suffix;
                r->original_parent = s.index ? plan.tree[root.parent].source : plan.source_parent.version;
                r->retained = !removed;
                if (removed && s.index) r->container = folders.at(root.parent);
            }
            for (size_t i = s.index; i < s.end; ++i) {
                auto &e = r->tree.emplace_back(plan.tree[i]);
                e.suffix.erase(0, root.suffix.size());
                e.merged_suffix.clear();
                e.parent = i == s.index ? 0 : e.parent - s.index;
                e.first = e.staged_owner = i - s.index;
                std::swap(e.source, e.staged);
            }
            receipts.push_back(std::move(r));
        }
        for (auto it = folders.rbegin(); it != folders.rend(); ++it) receipts.push_back(it->second);
    }
    return receipts;
}

Result promote(TransferLog &log, bool discard) {
    auto &groups = log.owner->groups;
    if (!discard) {
        bool irreversible = false;
        auto receipts = confirmed(log, irreversible);
        if (irreversible) groups.clear();
        if (!receipts.empty()) {
            if (groups.size() == group_limit) groups.erase(groups.begin());
            groups.push_back({log.id, log.revision, {}, std::move(receipts)});
        }
    }
    log.id = 0;
    auto r = log.owner->save();
    if (!r.ok) log.error = r.error;
    return r;
}

Result recovery_report(TransferLog &log, Result r) {
    r.recovery = {log.id, log.revision, 0, log.operation == Operation::Move ? "Move" : "Copy"};
    if (!r.ok) r.report.insert(r.report.begin(), (r.conflict ? "Conflict: " : "") + r.detail);
    r.detail = "Interrupted transfer · " + r.recovery.label;
    for (const auto &item : log.items) {
        if (item.skipped) continue;
        auto &plan = *item.plan;
        r.report.push_back(item.source.path + " → " + item.target);
        if (plan.steps.empty()) r.report.push_back("Not started");
        for (auto &s : plan.steps) {
            if (s.folder.filesystem) continue;
            if (s.done && !s.replace.filesystem) ++r.recovery.count;
            auto state = publication_state(s);
            r.report.push_back(std::string(state == PublicationState::NeedsSync ? "Sync required: " :
                state == PublicationState::Ambiguous ? "Unconfirmed: " : s.done ? "Published: " :
                s.skipped ? "Skipped: " : "Pending: ") + branch_path(item, s));
            if (!s.done && s.ready) r.report.push_back("Staged: " + std::to_string(s.ready) + "/" + std::to_string(s.end - s.index));
            if (!s.done && !s.temporary.empty()) r.report.push_back("Temporary path: " + s.temporary);
            if (!s.scratch.empty()) r.report.push_back("Temporary document: " + s.scratch);
        }
        if (needs_removal(log, item)) r.report.push_back("Resume will verify the published data and remove the remaining source.");
    }
    r.report.push_back("Discard removes the recovery record only. Published files stay in place.");
    return r;
}

Result transfer_journal(Progress &p, Request &request, UndoJournal &journal) {
    auto &log = journal.active;
    const auto op = request.operation;
    const bool inspect = op == Operation::History;
    const bool rollback = op == Operation::Rollback;
    const bool discard = op == Operation::Discard;
    const bool resume = op == Operation::Resume || !request.resume.empty();
    const bool recovering = log.id != 0;
    if (inspect || rollback || discard || resume) {
        if (!recovering || (!inspect && (request.history_entry.id != log.id || request.history_entry.revision != log.revision)))
            return fail(EAGAIN, "Transfer changed; reopen Undo history");
    } else if (recovering) return fail(EBUSY, "Interrupted transfer pending; open Undo history");

    // Discard is purely a journal transition, even for an offline volume or
    // a path now occupied by someone else's files. Never walk those paths.
    if (discard) {
        if (!p.commit()) return cancelled();
        auto saved = promote(log, true);
        if (saved.ok) saved.detail = "Recovery record discarded.";
        return saved;
    }

    auto pending = [&] {
        return std::any_of(log.items.begin(), log.items.end(), [&](auto &item) { return pending_item(log, item); });
    };
    auto r = ok();
    if (recovering) {
        for (auto &item : log.items) {
            if (item.skipped) continue;
            auto checked = reconcile(p, log, item);
            if (!checked.ok) {
                checked.detail += ": " + item.source.path + " → " + item.target;
                return recovery_report(log, std::move(checked));
            }
            if (rollback && item.removing && item.remaining && item.remaining < item.plan->tree.size())
                return fail(EAGAIN, "Partial source removal; resume before undo");
        }
        if (inspect && pending()) return recovery_report(log, ok());
        if (rollback || !pending()) {
            if (!p.commit()) return cancelled();
            auto id = log.id;
            r = promote(log, false);
            if (!r.ok) return r;
            r.detail = "Transfer recorded.";
            // Publish the transition first. Even a crash in undo can never
            // make the original transfer runnable again.
            if (rollback && !journal.groups.empty() && journal.groups.back().id == id) {
                auto &group = journal.groups.back();
                r = undo_group(p, group.transfers);
                group.transfers = std::move(r.receipts);
                if (group.transfers.empty()) journal.groups.pop_back();
                else ++group.revision;
                auto saved = journal.save();
                if (!saved.ok) { log.error = saved.error; return saved; }
            }
            return r;
        }
        p.log = &log;
        Request next{log.operation, {}, {}};
        for (auto &item : log.items) {
            next.protected_sources.push_back(item.source.path);
            if (item.plan->has_publications()) next.protected_sources.push_back(item.target);
            if (!pending_item(log, item)) continue;
            if (needs_removal(log, item)) {
                r = resume_removal(p, log, item);
                if (!r.ok) return r;
                r.published = true;
                continue;
            }
            auto &plan = *item.plan;
            if (request.redirected) {
                if (plan.has_publications()) return fail(EAGAIN, "cannot redirect a partial merge");
                item.target = request.destination;
                if (log.batch) item.target += (item.target == "/" ? "" : "/") +
                    item.source.path.substr(item.source.path.find_last_of('/') + 1);
                plan.steps.clear();
                r = pin_parent(item.target, plan.destination_parent, request.directory);
                if (!r.ok) return r;
                log.operation = next.operation = request.operation;
            }
            next.directory = plan.destination_parent.version;
            next.destination = log.batch ? plan.destination_parent.path : item.target;
            if (log.batch) next.sources.push_back(item.source);
            else { next.source = item.source.path; next.version = item.source.version; }
            next.resume.push_back(plan.steps.empty() ? nullptr : item.plan);
        }
        if (!next.resume.empty()) r = execute(p, next);
    } else {
        r = begin_transfer(p, request, log);
        if (!r.ok) return r;
        p.log = &log;
        r = execute(p, request);
    }
    p.log = nullptr;
    r.receipts.clear();
    if (r.remaining) {
        r.remaining->history_entry = {log.id, log.revision, 0, {}};
    }
    // Failed writes (including late fsync errors) leave the last on-disk
    // envelope authoritative. Never follow them with a speculative save.
    if (log.error || r.sync_failed || r.cleanup_failed || (r.error && (r.published || r.error != EEXIST)) || pending()) {
        if (!recovering && !log.batch && !r.published && r.error == EEXIST && !r.cleanup_failed && !log.error) {
            auto saved = promote(log, true);
            if (!saved.ok) return saved;
            return r;
        }
        if (log.error || r.sync_failed || r.cleanup_failed) r.remaining.reset();
        if (log.error) { r.error = log.error; r.detail = "Transfer checkpoint failed: " + std::string(strerror(log.error)); }
        r.ok = false;
        r.report.push_back("Open Undo history to review the interrupted transfer.");
        return r;
    }
    p.phase = Phase::Syncing;
    auto saved = promote(log, false);
    if (!saved.ok) {
        r.ok = false;
        r.error = saved.error;
        r.detail = "Undo history not confirmed: " + saved.detail;
        r.report.push_back(r.detail);
    } else if (recovering && r.detail.empty()) r.detail = "Transfer complete.";
    return r;
}
