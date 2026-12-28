// SZU4 replaces the active transfer slot with a Trash batch. A completed
// step and its history mutation are published in the same atomic snapshot.
bool TrashLog::archive(Archive &a) {
    size_t n = steps.size();
    if (!a.number(id) || !id || !a.number(revision) || !revision || !a.number(cookie) ||
        !a.number(restoring) || restoring > 1 || !a.number(n) || !n || n > 32768) return false;
    if (a.reading) steps.resize(n);
    // SZU7 stores the representatives once per contiguous group, even for
    // large batches. A zero count denotes a normal (non-duplicate) move.
    const bool legacy = a.reading && !a.bytes.compare(0, 4, "SZU4");
    DuplicateKeepers previous;
    for (auto &s : steps) {
        auto &i = s.item;
        auto &t = i.target;
        if (!a.number(s.phase) || s.phase > TrashPhase::Done || !a.path(s.root) ||
            !a.path(i.source.path) || !a.version(i.source.version) || !a.version(i.source_parent)) return false;
        if (legacy) {
            Source keeper;
            if (!a.path(keeper.path, true) || !a.version(keeper.version, keeper.path.empty())) return false;
            if (!keeper.path.empty()) i.keepers = std::make_shared<std::vector<Source>>(1, keeper);
        } else {
            if (i.keepers && i.keepers->empty()) return false;
            size_t count = !i.keepers ? 0 : previous == i.keepers ? SIZE_MAX : i.keepers->size();
            if (!a.number(count)) return false;
            if (count == SIZE_MAX) {
                if (!previous) return false;
                i.keepers = previous;
            } else if (count) {
                if (count > DuplicateSearch::result_limit) return false;
                if (a.reading) i.keepers = std::make_shared<std::vector<Source>>(count);
                for (auto &keeper : *i.keepers)
                    if (!a.path(keeper.path) || !a.version(keeper.version)) return false;
            }
            previous = i.keepers;
        }
        if ((restoring && i.keepers) || !a.version(i.files, true) || !a.version(i.info, true)) return false;
        const bool planned = s.phase == TrashPhase::Planned;
        if (restoring && (!a.path(t.original, planned) || !a.version(t.metadata, planned) || !a.text(t.ancestor.path) ||
            !a.version(t.ancestor.version, planned) || (!t.ancestor.path.empty() && t.ancestor.path != "/" && !inside(t.original, t.ancestor.path)) ||
            parent_of(i.source.path) != s.root + "/files")) return false;
        if (planned) continue;
        if (!a.path(s.destination) || !a.version(s.parent) || !i.files.filesystem || !i.info.filesystem ||
            !a.version(s.metadata, s.phase == TrashPhase::Reserving) ||
            parent_of(s.destination) != (restoring ? parent_of(t.original) : s.root + "/files")) return false;
    }
    return true;
}

Result save_trash(UndoJournal &journal) {
    auto &log = journal.trash;
    ++log.revision;
    auto r = journal.save();
    if (!r.ok) log.error = r.error;
    return r;
}

Result TrashBatch::prepare(const Trash &trash, const std::string &destination,
                           file_version_t parent, file_version_t metadata) {
    step->root = trash.root;
    step->item.files = trash.files.version;
    step->item.info = trash.info.version;
    step->destination = destination;
    step->parent = parent;
    step->metadata = metadata;
    step->phase = metadata.filesystem ? TrashPhase::Ready : TrashPhase::Reserving;
    return save_trash(journal);
}

Result TrashBatch::remember(const Source &folder) {
    // Persist the new ancestor for every sibling still waiting for it. Never
    // adopt a pre-existing directory merely because its name now matches.
    const auto previous = step->item.target.ancestor.version;
    for (auto &s : journal.trash.steps) {
        auto &t = s.item.target;
        if (s.phase == TrashPhase::Planned && t.ancestor.path == parent_of(folder.path) &&
            same_object(t.ancestor.version, previous) &&
            t.original != folder.path && inside(t.original, folder.path)) t.ancestor = folder;
    }
    return save_trash(journal);
}

bool volatile_step(const TrashStep &s) {
    return !persistent_volume(s.item.source.version) ||
           (s.item.keepers && std::any_of(s.item.keepers->begin(), s.item.keepers->end(),
               [](const Source &k) { return !persistent_volume(k.version); }));
}

Result trash_session(TrashLog &log, bool creating) {
    TransferLog guard;
    for (auto &s : log.steps) {
        if (s.phase == TrashPhase::Done || !volatile_step(s)) continue;
        guard.items.emplace_back();
        break;
    }
    guard.boot_cookie = log.cookie;
    auto r = guard_boot(guard, creating);
    log.cookie = guard.boot_cookie;
    return r;
}

void record_trash(UndoJournal &journal, TrashStep &s) {
    auto &groups = journal.groups;
    auto &i = s.item;
    s.phase = TrashPhase::Done;
    if (!journal.trash.restoring) {
        auto id = journal.trash.id;
        if (groups.empty() || groups.back().id != id) {
            if (groups.size() == group_limit) groups.erase(groups.begin());
            groups.push_back({id, 0, {}, {}});
        }
        auto &g = groups.back();
        ++g.revision;
        g.trash.push_back({{s.destination, i.source.version},
            {i.source.path, s.metadata, {parent_of(i.source.path), i.source_parent}}, i.files, i.info});
        return;
    }
    for (auto &g : groups) {
        auto end = std::remove_if(g.trash.begin(), g.trash.end(), [&](const auto &old) {
            return old.source.path == i.source.path && same(old.source.version, i.source.version) &&
                   same_object(old.files, i.files) && same(old.target.metadata, s.metadata);
        });
        if (end != g.trash.end()) { g.trash.erase(end, g.trash.end()); ++g.revision; }
    }
    groups.erase(std::remove_if(groups.begin(), groups.end(), [](const auto &g) {
        return g.trash.empty() && g.transfers.empty();
    }), groups.end());
}

// Only ENOENT means absent. In particular a disconnected mount, inaccessible
// parent or different generation must never be interpreted as a rename.
Result trash_slot(const std::string &path, file_version_t expected, bool &present) {
    file_version_t actual{};
    present = !szpont_lversion(path.c_str(), &actual);
    if (!present) return errno == ENOENT ? ok() : fail(errno, tr("inspect Trash operation", "kontrola operacji kosza"));
    return same(actual, expected) ? ok() : fail(EAGAIN, tr("occupied or replaced", "zajęte lub podmienione"));
}

Result trash_step(Progress &p, TrashBatch &batch, bool resume, bool stop) {
    auto &s = *batch.step;
    auto &i = s.item;
    const bool restoring = batch.journal.trash.restoring;
    const auto &src = i.source;
    if (restoring && (i.target.original.empty() || !i.target.metadata.filesystem || !i.target.ancestor.version.filesystem))
        return fail(EINVAL, tr("unverified restore target; select again after repair", "cel przywracania niezweryfikowany; wybierz ponownie po naprawie"));
    Source from;
    auto r = pin_parent(src.path, from, i.source_parent);
    if (!r.ok) return r;
    Request one{restoring ? Operation::Restore : Operation::Trash, src.path, s.root, src.version, from.version};
    one.keepers = i.keepers;
    bool source{};
    r = trash_slot(src.path, src.version, source);
    if (!r.ok) return r;
    // Also verify Ready steps on resume. A rename already published only
    // needs reconciliation; its original path is no longer available.
    if (source && resume && i.keepers) {
        // Compare every representative once per run, then compare each
        // remaining candidate to the first. relocate checks all pinned
        // versions again, so equality is transitive only for those versions.
        if (i.keepers->empty()) return fail(EINVAL, tr("Missing retained copy", "Brak zachowanej kopii"));
        for (const auto &keeper : *i.keepers) {
            if (DuplicateSearch::compare(p, keeper, src) != DuplicateSearch::Match::Equal)
                return p.stop ? cancelled() : fail(EAGAIN, tr("Cannot confirm retained copy", "Nie można potwierdzić zachowanej kopii"));
            if (batch.compared == i.keepers) break;
        }
        batch.compared = i.keepers;
    }
    if (s.phase != TrashPhase::Planned) {
        Trash trash{s.root};
        r = trash.open(false, src.version.filesystem);
        if (!r.ok) return r;
        if (!same_object(i.files, trash.files.version) || !same_object(i.info, trash.info.version))
            return fail(EAGAIN, tr("Trash directories replaced", "katalogi kosza podmienione"));
        Source to;
        r = pin_parent(s.destination, to, s.parent);
        if (!r.ok) return r;
        Source info{trash.metadata(restoring ? src.path : s.destination), s.metadata};
        bool destination{}, metadata{};
        r = trash_slot(s.destination, src.version, destination);
        if (!r.ok) return r;
        r = trash_slot(info.path, s.metadata, metadata);
        if (!r.ok) { r.detail += ": " + info.path; return r; }
        if (source == destination) return fail(EEXIST, tr("ambiguous Trash publication", "niejednoznaczna publikacja w koszu"));
        if (s.phase == TrashPhase::Reserving) {
            // An unversioned sidecar is never claimed or removed.
            if (!source || metadata) return fail(EAGAIN, tr("unconfirmed Trash reservation", "niepotwierdzona rezerwacja w koszu"));
            struct stat st{};
            auto temp = pending_info(info.path);
            if (!lstat(temp.c_str(), &st)) {
                auto conflict = fail(EEXIST, tr("unconfirmed metadata staging file", "niepotwierdzony plik tymczasowy metadanych"));
                conflict.detail += ": " + temp;
                return conflict;
            }
            if (errno != ENOENT) return fail(errno, tr("inspect staged metadata", "kontrola tymczasowych metadanych"));
            s.phase = TrashPhase::Planned;
        } else {
            const bool staged = !metadata && !restoring && source;
            if (staged) {
                info.path = pending_info(info.path);
                r = trash_slot(info.path, s.metadata, metadata);
                if (!r.ok) return r;
            }
            if (metadata) {
                std::string original;
                r = read_info(info, original, trash.volume, src.version.filesystem);
                if (!r.ok) return r;
                if (!same(info.version, s.metadata) || original != (restoring ? i.target.original : src.path))
                    return fail(EAGAIN, tr("Trash metadata changed", "metadane kosza zmienione"));
            } else if (!restoring || source) return fail(EAGAIN, tr("missing Trash metadata", "brak metadanych kosza"));
            if (source) {
                if (stop && !restoring) {
                    cleanup(info, r, s.destination);
                    return r.ok ? sync_folder(trash.info.path, i.info) : r;
                }
                if (!resume) return ok();
                if (staged) {
                    info.path = trash.metadata(s.destination);
                    r = publish_info(trash, info);
                    if (!r.ok) return r;
                }
                r = relocate(p, one, info, to, s.destination, trash);
                if (!r.published) return r;
            } else {
                r = sync_folder(to.path, to.version);
                if (r.ok) r = sync_folder(from.path, from.version);
                r.published = true;
            }
            if (r.ok && restoring) {
                if (metadata) cleanup(info, r, src.path);
                if (r.ok) r = sync_folder(trash.info.path, i.info);
                r.published = true;
            }
            return r;
        }
    }
    if (!source) return fail(ENOENT, tr("missing source", "brak źródła"));
    if (!resume) return ok();
    return trash_operation(p, one, &batch);
}

Result trash_journal(Progress &p, Request &req, UndoJournal &journal) {
    auto &log = journal.trash;
    const auto op = req.operation;
    const bool fresh = !log.id;
    const bool stop = op == Operation::StopTrash;
    const bool inspect = op == Operation::History || op == Operation::OpenTrash;
    if (fresh) {
        if (req.items.empty()) return fail(EAGAIN, tr("Trash operation no longer pending", "operacja kosza już nie oczekuje"));
        if (op == Operation::Trash && !req.source.empty()) {
            // Usage selections may span many parents. Reject stale approvals
            // before writing an intent or publishing the first name.
            for (const auto &item : req.items) {
                if (p.stop) return cancelled();
                Source parent;
                auto r = pin_parent(item.source.path, parent, item.source_parent);
                if (r.ok) r = check(item.source.path, item.source.version);
                if (!r.ok) {
                    r.detail = tr("Scan again: ", "Ponów analizę: ") + encode_path(item.source.path) + " · " + r.detail;
                    return r;
                }
            }
        }
        if (op == Operation::Trash && std::any_of(req.items.begin(), req.items.end(),
                [](const auto &item) { return bool(item.keepers); })) {
            std::set<DuplicateSearch::Identity> moving;
            for (const auto &item : req.items) {
                if (!item.keepers || item.keepers->empty() || !item.source_parent.filesystem ||
                    !moving.insert(DuplicateSearch::identity(item.source.version)).second)
                    return fail(EINVAL, tr("Invalid duplicate selection", "Nieprawidłowy wybór duplikatów"));
            }
            DuplicateKeepers previous;
            for (const auto &item : req.items) {
                if (previous == item.keepers) continue;
                previous = item.keepers;
                for (const auto &keeper : *previous)
                    if (moving.count(DuplicateSearch::identity(keeper.version)))
                        return fail(EINVAL, tr("Retained copy is marked for Trash", "Zachowana kopia jest na liście do Kosza"));
            }
        }
        if (getentropy(&log.id, sizeof(log.id)) || !log.id || std::any_of(journal.groups.begin(), journal.groups.end(),
            [&](const auto &g) { return g.id == log.id; })) return fail(EIO, tr("Trash identifier", "identyfikator kosza"));
        log.restoring = op != Operation::Trash;
        for (auto &item : req.items) {
            if (inside(journal.dir, item.source.path) || parent_of(item.source.path) == journal.dir ||
                (log.restoring && !item.target.original.empty() &&
                 (inside(journal.dir, item.target.original) || parent_of(item.target.original) == journal.dir)))
                return fail(EACCES, tr("cannot relocate active state directory", "nie można przenieść aktywnego katalogu stanu"));
            auto &s = log.steps.emplace_back();
            s.item = item;
            s.root = op == Operation::Undo ? parent_of(parent_of(item.source.path)) : req.destination;
            if (op == Operation::Undo) s.item.source_parent = item.files;
            else if (op != Operation::Trash || !item.source_parent.filesystem) s.item.source_parent = req.directory;
        }
    } else if (!inspect && ((op != Operation::ResumeTrash && !stop) || req.history_entry.id != log.id ||
                            req.history_entry.revision != log.revision)) {
        return fail(EBUSY, tr("Open Undo history to review the pending Trash operation", "Otwórz historię cofania, aby sprawdzić oczekującą operację kosza"));
    }
    auto summary = trash_session(log, fresh);
    if (fresh && summary.ok) summary = save_trash(journal);
    if (!summary.ok && fresh) {
        for (auto &s : log.steps) summary.report.push_back(tr("Pending: ", "Oczekuje: ") + encode_path(s.item.source.path) + " — " + summary.detail);
        return summary;
    }
    TrashBatch batch{journal, {}, {}};
    p.count = log.steps.size();
    size_t done = 0;
    const auto session = summary;
    DuplicateKeepers blocked;
    for (auto &s : log.steps) {
        ++p.item;
        batch.step = &s;
        auto label = encode_path(s.item.source.path);
        auto r = ok();
        if (s.phase != TrashPhase::Done) {
            p.phase = Phase::Verifying;
            p.gate = Gate::Open;
            if (p.stop) r = cancelled();
            else if (log.error) r = fail(log.error, tr("Trash journal stopped", "dziennik kosza zatrzymany"));
            else if (!session.ok && volatile_step(s)) r = session;
            else if (blocked && blocked == s.item.keepers) r = fail(EAGAIN, tr("Duplicate group paused", "Wstrzymano grupę duplikatów"));
            else r = trash_step(p, batch, !inspect && !stop, stop);
            summary.published |= r.published;
            if (r.ok && r.published) {
                record_trash(journal, s);
                r = save_trash(journal);
            }
        }
        if (!s.destination.empty()) label += " → " + encode_path(s.destination);
        const bool complete = s.phase == TrashPhase::Done;
        if (complete && s.item.keepers) summary.completed_duplicates.push_back(s.item.source);
        if (complete && log.restoring) batch.created.emplace(s.destination, s.item.source.version);
        done += complete;
        if (!r.ok) {
            if (!inspect && !stop) blocked = s.item.keepers;
            if (!summary.error) summary.error = r.error;
            label += " — " + r.detail;
        }
        summary.report.push_back((complete ? tr("Completed: ", "Ukończono: ") : r.published ? tr("Published; pending sync: ", "Opublikowano, oczekuje na synchronizację: ") : tr("Pending: ", "Oczekuje: ")) + label);
    }
    auto pending = log.steps.size() - done;
    summary.detail = std::string(log.restoring ? tr("Restored: ", "Przywrócono: ") : tr("Trashed: ", "W koszu: ")) + std::to_string(done) +
                     tr(", pending: ", ", oczekuje: ") + std::to_string(pending);
    summary.partial = done && pending;
    // Return untouched duplicate choices to the preview for editing. A
    // reservation or uncertain publication still belongs to recovery.
    const bool editable = fresh && pending && std::all_of(log.steps.begin(), log.steps.end(), [](const auto &s) {
        return s.item.keepers && (s.phase == TrashPhase::Done || s.phase == TrashPhase::Planned);
    });
    if ((!pending || editable || (stop && !p.stop)) && !log.error) {
        auto id = log.id;
        log.id = 0;
        auto saved = save_trash(journal);
        if (!saved.ok) { log.id = id; summary.error = saved.error; summary.report.push_back(saved.detail); }
        else if (stop) { summary.error = 0; summary.detail += tr(" — stopped", " — zatrzymano"); }
    }
    summary.ok = !summary.error;
    if (log.id) {
        summary.trash_recovery = true;
        // A failed atomic save may have published either revision. Require a
        // fresh locked read before offering any further mutations.
        summary.recovery = {log.id, log.error ? 0UL : log.revision, pending, summary.detail};
    }
    if (op == Operation::History && !log.id) summary.report.clear();
    if (op == Operation::OpenTrash && !log.id && summary.ok) return execute(p, req);
    return summary;
}
