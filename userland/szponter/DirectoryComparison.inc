// Worker-only. A missing side is inferred only after successfully enumerating
// both parents (or proving that one of their ancestors is absent).

Result comparison_names(Progress &p, int fd, const file_version_t &version,
                        std::set<std::string> &names, size_t room) {
    int copy = dup(fd);
    if (copy < 0) return fail(errno, tr("directory handle", "uchwyt katalogu"));
    DIR *stream = fdopendir(copy);
    if (!stream) {
        auto r = fail(errno, tr("open directory", "otwarcie katalogu"));
        finish(copy, r);
        return r;
    }
    auto r = ok();
    while (!p.stop) {
        errno = 0;
        auto entry = readdir(stream);
        if (!entry) {
            if (errno == EINTR) continue;
            if (errno) r = fail(errno, tr("read directory", "odczyt katalogu"));
            break;
        }
        std::string name(entry->d_name);
        if (name == "." || name == "..") continue;
        if (name.empty() || name.find('/') != name.npos) { r = fail(EIO, tr("invalid entry", "błędny wpis")); break; }
        names.insert(std::move(name));
        if (names.size() > room) { r = fail(E2BIG, tr("comparison limit: 8192 entries", "limit porównania: 8192 wpisy")); break; }
    }
    if (closedir(stream) && r.ok) r = fail(errno, tr("close directory", "zamknięcie katalogu"));
    if (p.stop) return cancelled();
    return r.ok ? check({}, version, fd) : r;
}

Result comparison_side(const Request &req, int fd, const std::string &path,
                       const std::string &name, Comparison::Side &side) {
    if (!fits(path) || !tree_component(name)) return fail(EINVAL, tr("unsupported path", "nieobsługiwana ścieżka"));
    if (reserved_trash_path(path) || (!req.trash_root.empty() && inside(path, req.trash_root)))
        return fail(EACCES, tr("Trash", "Kosz"));
    if (fd < 0) return ok();
    struct stat st{};
    if (retry([&] { return fstatat(fd, name.c_str(), &st, AT_SYMLINK_NOFOLLOW); })) {
        if (errno == ENOENT) return ok();
        return fail(errno, tr("inspect entry", "kontrola wpisu"));
    }
    side.mode = st.st_mode;
    if (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) return ok();
    int flags = S_ISDIR(st.st_mode) ? tree_flags : O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW;
    int child = retry([&] { return openat(fd, name.c_str(), flags); });
    if (child < 0) return fail(errno, S_ISDIR(st.st_mode) ? tr("open directory", "otwarcie katalogu") : tr("open document", "otwarcie dokumentu"));
    auto r = ok();
    if (fversion(child, &side.version) || fstat(child, &st)) r = fail(errno, tr("identify entry", "identyfikacja wpisu"));
    else if (!side.version.filesystem || (side.mode & S_IFMT) != (st.st_mode & S_IFMT) || st.st_size < 0)
        r = fail(EAGAIN, tr("entry changed", "wpis zmieniony"));
    else {
        side.size = st.st_size;
        r = check({}, side.version, child);
    }
    finish(child, r);
    return r;
}

bool unchanged_comparison_path(const Comparison &old, const Comparison &now, const std::string &path) {
    for (size_t end = path.find('/');; end = path.find('/', end + 1)) {
        auto name = path.substr(0, end);
        auto before = old.rows.find(name);
        if (before == old.rows.end()) return false;
        auto &after = now.rows.at(name);
        for (unsigned side = 0; side < 2; ++side) {
            auto a = before->second.sides[side].version, b = after.sides[side].version;
            if (!a.filesystem && !b.filesystem) continue;
            if (end == path.npos ? !same(a, b) : !same_object(a, b)) return false;
        }
        if (end == path.npos) return true;
    }
}

Result compare_directories(Progress &p, const Request &req) {
    if (req.source == "/" || req.destination == "/" || inside(req.source, req.destination) ||
        inside(req.destination, req.source) || same_object(req.version, req.directory))
        return fail(EINVAL, tr("Choose two disjoint folders", "Wybierz dwa rozłączne katalogi"));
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
            if (r.ok && !folder.empty() && !same(expected, versions[side])) r = fail(EAGAIN, tr("directory changed", "katalog zmieniony"));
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
                    result = fail(EXDEV, tr("nested mount", "zagnieżdżone montowanie"));
                if (!result.ok) { row.status = (i ? "B: " : "A: ") + result.detail; break; }
            }
            if (!row.status.empty()) continue;
            const auto &a = row.sides[0], &b = row.sides[1];
            bool missing = !a.mode || !b.mode;
            auto mode = a.mode ? a.mode : b.mode;
            std::string only = !a.mode ? tr("B only", "Tylko B") : !b.mode ? tr("A only", "Tylko A") : "";
            if (S_ISLNK(a.mode) || S_ISLNK(b.mode)) {
                row.status = (missing ? only + ": " : "") + (S_ISLNK(a.mode) && S_ISLNK(b.mode) ? tr("Links", "Dowiązania") :
                    S_ISLNK(a.mode) ? tr("Link A", "Dowiązanie A") : tr("Link B", "Dowiązanie B"));
            } else if (!mode) row.status = tr("Entry disappeared", "Wpis zniknął");
            else if (!missing && (a.mode & S_IFMT) != (b.mode & S_IFMT)) row.status = tr("Type conflict", "Konflikt typów");
            else if (S_ISDIR(mode)) {
                if (missing) row.status = only + tr(" (folder)", " (katalog)");
                pending.push_back(relative);
            } else if (!S_ISREG(mode)) row.status = tr("Special file", "Plik specjalny");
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
                row.status = different ? tr("Different content", "Różna treść") : tr("Identical", "Identyczne");
                if (!different) ++identical;
            }
            if (row.selectable) {
                row.from = !a.mode;
                if (req.comparison && !req.comparison->checkpoint.filesystem &&
                    unchanged_comparison_path(*req.comparison, *data, relative)) {
                    const auto &previous = req.comparison->rows.at(relative);
                    row.selected = previous.selected;
                    row.skip = previous.skip;
                    row.from = previous.from;
                    row.marked = previous.marked;
                }
                ++changes;
            }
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
    result.detail = tr("To copy: ", "Do kopiowania: ") + std::to_string(changes) + tr(" · Identical: ", " · Identyczne: ") + std::to_string(identical);
    return result;
}

// Keep Both must leave even currently vacant names for later queue entries.
bool comparison_reserved(TransferLog &log, const std::string &destination) {
    if (!log.owner->comparison) return false;
    auto &data = *log.owner->comparison;
    for (auto &root : data.roots) {
        if (inside(destination, root.path) && destination.size() > root.path.size())
            return data.rows.count(destination.substr(root.path.size() + 1));
    }
    return true;
}

// Inside the publication epoch, also verify the complete ancestry: a pinned
// leaf directory could otherwise have been moved under a replacement root.
Result check_comparison_fence(TransferLog &log, const std::string &destination) {
    auto &journal = *log.owner;
    if (!journal.comparison) return ok();
    auto &data = *journal.comparison;
    const auto &source = log.current->source.path;
    unsigned from = inside(source, data.roots[1].path);
    auto path = source.substr(data.roots[from].path.size() + 1);
    if (data.rows.at(path).from != from || (destination != log.current->target && comparison_reserved(log, destination)))
        return fail(EEXIST, tr("Name reserved in sync plan", "Nazwa zarezerwowana w planie synchronizacji"));
    for (unsigned side = 0; side < 2; ++side) {
        auto &root = data.roots[side];
        std::vector<DirectoryLevel> levels;
        for (size_t start = 0, pos = path.find('/'); pos != path.npos; pos = path.find('/', start)) {
            auto &row = data.rows.at(path.substr(0, pos));
            levels.push_back({path.substr(start, pos - start), row.sides[side].version});
            start = pos + 1;
        }
        Request base{Operation::DirectoryTree, {}, root.path, {}, root.version};
        int fd;
        file_version_t version{};
        auto r = tree_parent(base, levels, levels.size(), fd, version);
        if (fd >= 0) finish(fd, r);
        if (!r.ok) return r;
    }
    return check(journal.path, journal.base);
}

// Reopen each component against its listing identity. Only create missing
// ancestors of selected files, and pin those identities for later siblings.
Result comparison_parent(Progress &p, UndoJournal &journal, unsigned side, const std::string &relative,
                         bool create, file_version_t &parent, std::vector<std::string> &report) {
    auto &data = *journal.comparison;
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
            auto &row = data.rows.at(path);
            auto &identity = row.sides[side].version;
            DirectoryLevel level{relative.substr(start, end - start), identity};
            level.needs_sync = create && side != row.from && row.state == SyncState::NeedsSync;
            if (!identity.filesystem && !create) r = fail(EAGAIN, tr("missing source parent", "brak katalogu źródła"));
            if (r.ok && !identity.filesystem) {
                // An interrupted mkdir without a captured identity is never
                // adopted by name. mkdirat must still prove vacancy on retry.
                row.state = SyncState::Creating;
                r = journal.save();
            }
            if (r.ok) r = tree_level(p, fd, parent, level, false);
            if (level.created) {
                report.push_back(tr("Created folder: ", "Utworzono katalog: ") + root.path + "/" + path);
                p.gate = Gate::Open;
            }
            if (level.needs_sync && level.identity.filesystem && (level.created || r.ok)) {
                identity = level.identity;
                row.state = r.ok ? SyncState::Created : SyncState::NeedsSync;
                auto saved = journal.save();
                if (!saved.ok) r = saved;
            }
            levels.push_back(std::move(level));
        }
        if (fd >= 0) finish(fd, r);
        if (!r.ok || end == relative.npos) return r;
        start = end + 1;
    }
}

Result review_comparison(UndoJournal &journal) {
    auto &data = *journal.comparison;
    data.checkpoint = journal.base;
    for (auto &[path, row] : data.rows) {
        row.selected = row.selectable = false;
        switch (row.state) {
        case SyncState::Pending: row.status = tr("Pending", "Oczekuje"); row.selected = row.selectable = true; break;
        case SyncState::Skipped: row.status = tr("Skipped", "Pominięto"); break;
        case SyncState::Done: row.status = tr("Confirmed → ", "Potwierdzono → ") + encode_path(row.publication.path); break;
        case SyncState::Existing: row.status.clear(); break;
        case SyncState::Missing: row.status = tr("Folder to create", "Katalog do utworzenia"); break;
        case SyncState::Creating: row.status = tr("Folder creation unconfirmed", "Niepotwierdzone utworzenie katalogu"); break;
        case SyncState::NeedsSync: row.status = tr("Folder created · durability uncertain", "Utworzono katalog · trwałość niepewna"); break;
        case SyncState::Created: row.status = tr("Folder created", "Utworzono katalog"); break;
        case SyncState::Active: {
            auto &item = journal.active.items.front();
            auto &steps = item.plan->steps;
            row.selected = true;
            row.selectable = !item.skipped && (steps.empty() || !steps.front().done);
            row.status = tr("Interrupted transfer · resume first", "Przerwany transfer · najpierw wznów");
            if (item.skipped) row.status = tr("Confirm skip", "Potwierdź pominięcie");
            else if (!steps.empty()) {
                auto &step = steps.front();
                if (step.done) row.status = tr("Copy confirmed · finish saving", "Kopia potwierdzona · zakończ zapis");
                else if (step.sync_failed) row.status = tr("Published · durability uncertain", "Opublikowano · trwałość niepewna");
                else if (!step.published_name.empty()) row.status = tr("Publication uncertain", "Niepewna publikacja");
                if (!step.published_name.empty()) row.status += " → " + encode_path(step.published_name);
            }
            break;
        }
        }
    }
    auto r = ok();
    r.detail = tr("Sync · resume saved plan", "Synchronizacja · wznów zapisany plan");
    r.comparison = journal.comparison;
    return r;
}

// Only a new, explicit selection in the refreshed preview can authorize a
// different document version. Directory identities and active intents stay fixed.
Result recompare(Progress &p, Request &req, UndoJournal &journal) {
    auto &data = *journal.comparison;
    auto view = review_comparison(journal);
    auto scan = compare_directories(p, req);
    if (!scan.ok) return scan;
    for (auto &[path, row] : data.rows) {
        if (row.state != SyncState::Pending && row.state != SyncState::Active) continue;
        auto found = scan.comparison->rows.find(path);
        if (row.state == SyncState::Active) {
            row.status += " · " + (found == scan.comparison->rows.end() ? tr("Missing entry", "Brak wpisu") : found->second.status);
            continue;
        }
        row.selected = row.selectable = false;
        if (found == scan.comparison->rows.end()) { row.status = tr("Missing entry", "Brak wpisu"); continue; }
        auto &now = found->second;
        row.status = tr("Compare again: ", "Ponowne porównanie: ") + now.status;
        if (!now.selectable) continue;
        bool valid = true;
        for (size_t pos = path.find('/'); pos != path.npos; pos = path.find('/', pos + 1)) {
            auto prefix = path.substr(0, pos);
            auto &old = data.rows.at(prefix);
            auto &current = scan.comparison->rows.at(prefix);
            for (unsigned side = 0; side < 2; ++side) {
                auto v = old.sides[side].version;
                auto w = current.sides[side].version;
                if ((v.filesystem || w.filesystem) && !same_object(v, w)) valid = false;
            }
        }
        if (!valid) { row.status = tr("Parent folder changed", "Zmieniono katalog nadrzędny"); continue; }
        row.selectable = row.reconsidered = true;
        if (unchanged_comparison_path(*req.comparison, *scan.comparison, path)) {
            auto &previous = req.comparison->rows.at(path);
            row.selected = previous.selected;
            row.skip = previous.skip;
            row.from = previous.from;
            row.marked = previous.marked;
        }
        if (!S_ISREG(now.sides[row.from].mode)) row.from = now.from;
        for (unsigned side = 0; side < 2; ++side) row.sides[side] = now.sides[side];
    }
    return view;
}

Result sync_document(Progress &p, UndoJournal &journal, const std::string &path, Comparison::Row &row,
                     std::vector<std::string> &report) {
    auto &data = *journal.comparison;
    auto &log = journal.active;
    unsigned from = row.from, to = 1 - from;
    Request copy{Operation::Copy, data.roots[from].path + "/" + path,
                 data.roots[to].path + "/" + path, row.sides[from].version};
    copy.target_version = row.sides[to].version;
    auto r = comparison_parent(p, journal, from, path, false, copy.compared_parent, report);
    if (r.ok && !log.id) r = check(copy.source, copy.version);
    if (r.ok) r = comparison_parent(p, journal, to, path, true, copy.directory, report);
    if (!r.ok) return r;
    if (log.id) {
        r = guard_boot(log, false);
        if (r.ok && !log.items.front().skipped) r = reconcile(p, log, log.items.front());
        if (!r.ok) return r;
    }
    if (!log.id || pending_item(log, log.items.front())) {
        r = check(copy.source, copy.version);
        if (r.ok && copy.target_version.filesystem) r = check(copy.destination, copy.target_version);
        else if (r.ok) {
            struct stat st{};
            if (!lstat(copy.destination.c_str(), &st)) r = fail(EAGAIN, tr("destination appeared", "pojawił się cel"));
            else if (errno != ENOENT) r = fail(errno, tr("inspect destination", "sprawdzanie celu"));
        }
        if (!r.ok || p.stop) return r.ok ? cancelled() : r;
        if (!log.id) {
            row.state = SyncState::Active;
            r = begin_transfer(p, copy, log);
            if (!r.ok) return r;
        }
        p.irreversible = false;
        p.log = &log;
        r = execute(p, copy);
        p.log = nullptr;
        if (!r.ok || log.error || r.sync_failed || r.cleanup_failed) return r;
    }
    auto &item = log.items.front();
    if (item.skipped) {
        row.state = SyncState::Skipped;
        report.push_back(tr("Skipped: ", "Pominięto: ") + path);
    } else {
        auto &plan = *item.plan;
        if (plan.steps.empty() || !plan.steps.front().done || plan.steps.front().sync_failed)
            return fail(EAGAIN, tr("Unconfirmed copy", "Niepotwierdzona kopia"));
        row.state = SyncState::Done;
        row.publication = {plan.steps.front().published_name, plan.tree.front().staged};
        report.push_back(copy.source + " → " + branch_path(item, plan.steps.front()));
    }
    // One CAS records both the final name/version and the undo receipt.
    r = promote(log, false);
    r.published = !item.skipped;
    log = {};
    log.owner = &journal;
    return r;
}

// Paths are unique relative to disjoint roots. Reject aliased ancestors and
// hard-linked targets too: replacing one may invalidate another row's source.
Result comparison_dependencies(const Comparison &data) {
    using Key = std::pair<unsigned long, unsigned long>;
    auto key = [](file_version_t v) -> Key { return {v.filesystem, v.inode}; };
    std::set<Key> parents, sources, targets;
    for (auto &root : data.roots)
        if (!parents.insert(key(root.version)).second) return fail(EINVAL, tr("Repeated folder", "Powtórzony katalog"));
    for (auto &[path, row] : data.rows) {
        if (row.state >= SyncState::Existing) {
            for (auto &side : row.sides)
                if (side.version.filesystem && !parents.insert(key(side.version)).second)
                    return fail(EINVAL, tr("Repeated folder in plan", "Powtórzony katalog w planie"));
        } else if (row.state == SyncState::Pending || row.state == SyncState::Active) {
            auto source = row.sides[row.from].version, target = row.sides[1 - row.from].version;
            sources.insert(key(source));
            if (target.filesystem && !targets.insert(key(target)).second)
                return fail(EINVAL, tr("Shared destination file", "Wspólny plik docelowy"));
        }
    }
    for (auto &id : targets) if (sources.count(id)) return fail(EINVAL, tr("Destination is another copy source", "Cel jest źródłem innej kopii"));
    return ok();
}

// Nested mounts are excluded by compare_directories and archive_comparison.
// Each document is staged independently on the destination root's filesystem.
Result comparison_capacity(Progress &p, UndoJournal &journal, const std::vector<std::string> &queue) {
    auto &data = *journal.comparison;
    auto valid = comparison_dependencies(data);
    if (!valid.ok) return valid;
    TransferPlan plans[2];
    const bool shared = data.roots[0].version.filesystem == data.roots[1].version.filesystem;
    std::set<std::string> missing[2];
    auto append = [](TransferPlan &plan, Entry entry) -> TransferPlan::Step & {
        auto &step = plan.steps.emplace_back();
        step.index = plan.tree.size();
        plan.tree.push_back(std::move(entry));
        step.end = plan.tree.size();
        return step;
    };
    for (const auto &path : queue) {
        if (p.stop) return cancelled();
        const auto &row = data.rows.at(path);
        const unsigned from = row.from, to = 1 - from;
        auto &plan = plans[shared ? 0 : to];
        plan.destination_parent = data.roots[to];
        const TransferPlan::Step *active = nullptr;
        if (row.state == SyncState::Active) {
            const auto &item = journal.active.items.front();
            if (!pending_item(journal.active, item)) continue;
            if (!item.plan->steps.empty()) active = &item.plan->steps.front();
            // Reconciliation owns a staged or possibly published document.
            if (active && (active->ready || !active->published_name.empty())) continue;
        }
        Entry file{};
        file.source = row.sides[from].version;
        // The shared pool may see sources from either root during sparse scans.
        file.suffix = data.roots[from].path + "/" + path;
        auto inspect = [&](unsigned side) {
            const auto &root = data.roots[side];
            Request base{Operation::DirectoryTree, {}, root.path, {}, root.version};
            std::vector<DirectoryLevel> levels;
            size_t start = 0;
            std::string absent;
            for (size_t end = path.find('/'); end != path.npos; end = path.find('/', start)) {
                auto prefix = path.substr(0, end);
                auto identity = data.rows.at(prefix).sides[side].version;
                if (identity.filesystem) levels.push_back({path.substr(start, end - start), identity});
                else {
                    if (side == from) return fail(EAGAIN, tr("missing source parent", "brak katalogu źródła"));
                    if (absent.empty()) absent = path.substr(start, end - start);
                    if (missing[side].insert(prefix).second) {
                        Entry folder{};
                        folder.st.st_mode = S_IFDIR;
                        append(plan, std::move(folder));
                    }
                }
                start = end + 1;
            }
            int fd;
            file_version_t parent{};
            auto r = tree_parent(base, levels, levels.size(), fd, parent);
            auto expected = row.sides[side].version;
            if (r.ok && parent.filesystem != root.version.filesystem) r = fail(EXDEV, tr("nested mount", "zagnieżdżone montowanie"));
            if (r.ok && !expected.filesystem) {
                struct stat st{};
                if (absent.empty()) absent = path.substr(start);
                if (!retry([&] { return fstatat(fd, absent.c_str(), &st, AT_SYMLINK_NOFOLLOW); }))
                    r = fail(EAGAIN, tr("destination appeared", "pojawił się cel"));
                else if (errno != ENOENT) r = fail(errno, tr("inspect destination", "sprawdzanie celu"));
            } else if (r.ok) {
                const auto full = root.path + "/" + path;
                if (side == from && retry([&] { return lstat(full.c_str(), &file.st); })) r = fail(errno, tr("inspect source", "kontrola źródła"));
                if (r.ok) r = check(full, expected);
            }
            if (fd >= 0) finish(fd, r);
            return r;
        };
        auto r = inspect(from);
        if (r.ok) r = inspect(to);
        if (!r.ok) {
            r.detail = encode_path(path) + ": " + r.detail;
            return r;
        }
        auto &step = append(plan, std::move(file));
        // Until a conflict decision is durable, Keep Both is possible. Never
        // finance a later stage with an unconfirmed replacement.
        if (active && active->replace.filesystem) {
            step.replace = active->replace;
            step.target_links = active->target_links;
            step.reclaim_sectors = active->reclaim_sectors;
        }
    }
    auto result = ok();
    for (auto &plan : plans) {
        if (plan.steps.empty()) continue;
        auto r = plan_capacity(p, plan, {}, false, true, true);
        if (!r.ok && r.error != ENOSPC) return r;
        if (result.capacity.state == SpaceState::None) result.capacity = p.capacity;
        else result.second_capacity = p.capacity;
        if (!r.ok) {
            result.ok = false;
            result.error = r.error;
            result.detail = r.detail;
        }
    }
    if (result.capacity.state == SpaceState::None) result.capacity.state = SpaceState::Estimate;
    return result;
}

Result synchronize(Progress &p, Request &req) {
    if (!req.comparison) return fail(EINVAL, tr("comparison", "porównanie"));
    UndoJournal journal;
    auto &preview = *req.comparison;
    const bool fresh = !preview.checkpoint.filesystem;
    const bool estimate = req.operation == Operation::EstimateSync;
    auto r = fresh && estimate ? ok() : journal.load(true);
    if (!r.ok) return r;
    // A preview only needs the checkpoint snapshot. Do not lock history
    // across sparse reads; execution loads and validates it again.
    if (estimate && journal.fd >= 0) {
        close(journal.fd);
        journal.fd = -1;
    }
    if (fresh) {
        if ((!estimate && req.operation != Operation::Synchronize) || journal.comparison || journal.active.id || journal.trash.id)
            return fail(EBUSY, tr("Check unfinished operation in history", "Sprawdź niedokończoną operację w historii"));
        struct stat st{};
        if (!estimate && (!fstatat(journal.fd, "rename", &st, AT_SYMLINK_NOFOLLOW) || errno != ENOENT))
            return fail(EBUSY, tr("Check rename journal", "Sprawdź dziennik zmiany nazw"));
        journal.comparison = std::make_shared<Comparison>();
        auto &plan = *journal.comparison;
        for (unsigned i = 0; i < 2; ++i) plan.roots[i] = preview.roots[i];
        for (auto &[path, row] : preview.rows) {
            if (!row.selected && !row.skip) continue;
            if (!row.selectable || row.from > 1 || !S_ISREG(row.sides[row.from].mode))
                return fail(EINVAL, tr("Invalid source", "Nieprawidłowe źródło"));
            auto &file = plan.rows.emplace(path, row).first->second;
            file.state = row.skip ? SyncState::Skipped : SyncState::Pending;
            for (size_t pos = path.find('/'); pos != path.npos; pos = path.find('/', pos + 1)) {
                auto prefix = path.substr(0, pos);
                auto &parent = plan.rows.try_emplace(prefix, preview.rows.at(prefix)).first->second;
                if (!S_ISDIR(parent.sides[row.from].mode)) return fail(EINVAL, tr("Missing source folder", "Brak katalogu źródłowego"));
                parent.from = row.from;
                parent.state = parent.sides[1 - row.from].mode ? SyncState::Existing : SyncState::Missing;
            }
        }
    } else if (!journal.comparison || !same(preview.checkpoint, journal.base))
        return fail(EAGAIN, tr("Plan changed — reopen history", "Zmieniono plan — otwórz historię ponownie"));
    if (req.operation == Operation::DiscardComparison) {
        if (!p.commit()) return cancelled();
        journal.comparison.reset();
        r = journal.active.id ? promote(journal.active, false) : journal.save();
        if (r.ok) r.detail = tr("Plan discarded. Files and folders retained.", "Porzucono plan. Zachowano pliki i katalogi.");
        return r;
    }
    auto &data = *journal.comparison;
    // Creating the volatile-volume cookie is itself a write.
    if (!fresh) r = comparison_boot(data, false);
    if (!r.ok) return r;
    if (req.operation == Operation::Recompare) return recompare(p, req, journal);
    std::vector<std::string> queue;
    std::string skipped;
    size_t omitted = 0;
    for (auto &[path, row] : data.rows) {
        auto it = preview.rows.find(path);
        bool selected = it != preview.rows.end() && it->second.selectable && it->second.selected;
        if (row.state == SyncState::Active) {
            if (req.skip_active && !selected) {
                skipped = path;
                row.state = SyncState::Skipped;
            } else if (it != preview.rows.end() && it->second.selected) queue.insert(queue.begin(), path);
            else return fail(EBUSY, tr("Select interrupted transfer first", "Najpierw zaznacz przerwany transfer"));
        } else if (row.state == SyncState::Pending && it != preview.rows.end() && it->second.skip) {
            row.state = SyncState::Skipped;
            ++omitted;
        } else if (row.state == SyncState::Pending && selected) {
            row.from = it->second.from;
            if (it->second.reconsidered) for (unsigned side = 0; side < 2; ++side) row.sides[side] = it->second.sides[side];
            if (row.from > 1 || !S_ISREG(row.sides[row.from].mode)) return fail(EINVAL, tr("Invalid source", "Nieprawidłowe źródło"));
            queue.push_back(path);
        }
    }
    if (queue.empty() && skipped.empty() && !omitted) return fail(EINVAL, tr("No documents selected", "Brak zaznaczonych dokumentów"));
    p.count = queue.size();
    r = comparison_capacity(p, journal, queue);
    if (estimate || !r.ok) {
        if (!estimate && r.error != ECANCELED) r.comparison = req.comparison;
        return r;
    }
    if (p.stop) return cancelled();
    if (fresh) {
        r = comparison_boot(data, true);
        if (!r.ok) return r;
    }
    if (!skipped.empty()) {
        if (!p.commit()) return cancelled();
        r = promote(journal.active, false);
        journal.active = {};
        journal.active.owner = &journal;
    } else r = journal.save();
    if (!r.ok) return r;
    auto summary = ok();
    if (!skipped.empty()) summary.report.push_back(tr("Skipped interrupted transfer: ", "Pominięto przerwany transfer: ") + skipped);
    size_t done = 0;
    for (auto &path : queue) {
        p.gate = Gate::Open;
        if (p.stop) { r = cancelled(); break; }
        ++p.item;
        show_capacity(p, {});
        auto &row = data.rows.at(path);
        r = sync_document(p, journal, path, row, summary.report);
        if (!r.ok && r.capacity.state == SpaceState::None) r.capacity = p.capacity;
        summary.published |= r.published;
        if (!r.ok) {
            summary.report.push_back(path + ": " + r.detail);
            summary.report.insert(summary.report.end(), r.report.begin(), r.report.end());
            break; // Never checkpoint again after an indeterminate save.
        }
        if (row.state == SyncState::Done) ++done;
    }
    size_t waiting = 0;
    for (auto &[path, row] : data.rows) if (row.state == SyncState::Pending || row.state == SyncState::Active) ++waiting;
    if (r.ok && !waiting) {
        journal.comparison.reset();
        r = journal.save();
    }
    summary.ok = r.ok;
    summary.error = r.error;
    summary.capacity = r.capacity;
    summary.sync_failed = r.sync_failed;
    summary.cleanup_failed = r.cleanup_failed;
    summary.detail = tr("Copied: ", "Skopiowano: ") + std::to_string(done) + "/" + std::to_string(queue.size());
    if (!r.ok) summary.report.push_back(r.detail);
    if (waiting || !r.ok) summary.report.push_back(tr("Open history to review and resume sync.", "Otwórz historię, aby sprawdzić i wznowić synchronizację."));
    if (r.ok) {
        summary.history_loaded = true;
        for (auto &group : journal.groups) summary.history.push_back(group.describe());
    }
    return summary;
}
