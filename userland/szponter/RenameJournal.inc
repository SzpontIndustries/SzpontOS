// SZR1 is immutable. The directory itself checkpoints a prefix of the two
// passes: source -> temporary in order, then temporary -> target in order.
// Rollback traverses exactly the same prefixes backwards. No progress write
// (or free space for one) is required after a successful namespace change.
struct RenameJournal {
    UndoJournal &state; // Shared nonblocking account lock, held through cleanup.
    Request plan{};
    std::vector<std::string> temporary;
    std::vector<size_t> moves;
    unsigned long id{}, cookie{};
    file_version_t manifest{}, parent{};
    size_t cursor{};

    explicit RenameJournal(UndoJournal &owner) : state(owner) {}
    std::string path() const { return state.dir + "/rename"; }

    bool archive(Archive &a) {
        size_t n = plan.sources.size();
        if (!a.number(id) || !id || !a.number(cookie) || !a.text(plan.destination) ||
            !a.version(plan.directory) || !a.number(n) || !n || n > 32768 ||
            plan.destination == state.dir) return false;
        std::set<std::string> originals, targets, staging;
        if (a.reading) {
            plan.sources.resize(n);
            plan.rename_targets.resize(n);
            temporary.resize(n);
        }
        for (size_t i = 0; i < n; ++i) {
            auto &src = plan.sources[i];
            auto &dst = plan.rename_targets[i];
            auto &tmp = temporary[i];
            if (!a.path(src.path) || !a.version(src.version) || !a.path(tmp, true) || !a.path(dst) ||
                src.version.filesystem != plan.directory.filesystem || parent_of(src.path) != plan.destination ||
                parent_of(dst) != plan.destination || !originals.insert(src.path).second || !targets.insert(dst).second ||
                reserved_trash_path(src.path) || reserved_trash_path(dst) || inside(state.dir, src.path) ||
                inside(state.dir, dst) || tmp.empty() != (src.path == dst)) return false;
            if (tmp.empty()) continue;
            if (parent_of(tmp) != plan.destination || tmp.compare(tmp.rfind('/') + 1, 5, ".szr-") ||
                !staging.insert(tmp).second || inside(state.dir, tmp)) return false;
            moves.push_back(i);
        }
        for (auto &tmp : staging) if (originals.count(tmp) || targets.count(tmp)) return false;
        return !moves.empty();
    }

    Result boot(bool creating) {
        // All entries are siblings on the same volume. Reuse the transfer
        // session guard for filesystems whose identifiers repeat after boot.
        TransferLog guard;
        auto &item = guard.items.emplace_back();
        item.source.version = item.plan->source_parent.version = item.plan->destination_parent.version = plan.directory;
        guard.boot_cookie = cookie;
        auto r = guard_boot(guard, creating);
        cookie = guard.boot_cookie;
        return r;
    }

    Result load() {
        int fd = openat(state.fd, "rename", O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) return errno == ENOENT ? ok() : fail(errno, tr("Reading rename journal", "Odczyt dziennika zmiany nazw"));
        struct stat st{};
        auto r = ok();
        if (fstat(fd, &st) || fversion(fd, &manifest)) r = fail(errno, tr("Checking journal", "Kontrola dziennika"));
        else if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || st.st_nlink != 1 || (st.st_mode & 0077) ||
                 st.st_size < 12 || size_t(st.st_size) > journal_limit) r = fail(EINVAL, tr("Unsafe rename journal", "Niebezpieczny dziennik zmiany nazw"));
        std::string bytes;
        if (r.ok) bytes.resize(st.st_size);
        for (size_t pos = 0; pos < bytes.size();) {
            auto n = retry([&] { return read(fd, bytes.data() + pos, bytes.size() - pos); });
            if (n <= 0) { r = fail(n ? errno : EIO, tr("Reading journal", "Odczyt dziennika")); break; }
            pos += n;
        }
        if (r.ok) r = check(path(), manifest, fd);
        finish(fd, r);
        if (!r.ok) return r;
        unsigned long sum;
        memcpy(&sum, bytes.data() + bytes.size() - sizeof(sum), sizeof(sum));
        bytes.resize(bytes.size() - sizeof(sum));
        Archive in{bytes, true};
        if (bytes.compare(0, 4, "SZR1") || checksum(bytes) != sum || !archive(in) || in.pos != bytes.size())
            return fail(EINVAL, tr("Corrupt rename journal — file preserved", "Uszkodzony dziennik zmiany nazw — zachowano plik"));
        return check(path(), manifest);
    }

    Result publish(Progress &p) {
        if (getentropy(&id, sizeof(id)) || !id) return fail(EIO, tr("Rename identifier", "Identyfikator zmiany nazw"));
        auto r = boot(true);
        if (!r.ok) return r;
        std::string bytes = "SZR1";
        Archive out{bytes, false};
        if (!archive(out)) return fail(EINVAL, tr("Cannot save rename plan", "Nie można zapisać planu zmiany nazw"));
        auto sum = checksum(bytes);
        if (!out.number(sum)) return fail(EFBIG, tr("Rename plan too large", "Za duży plan zmiany nazw"));
        // Reject ambiguous hard-link permutations and stale previews before
        // installing a record that would itself be impossible to recover.
        r = reconcile(p, true);
        if (!r.ok) return r;
        auto name = ".rename-" + std::to_string(id);
        auto tmp = state.dir + "/" + name;
        int fd = openat(state.fd, name.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd < 0) return fail(errno, tr("Creating journal", "Tworzenie dziennika"));
        for (size_t pos = 0; pos < bytes.size();) {
            auto n = retry([&] { return write(fd, bytes.data() + pos, bytes.size() - pos); });
            if (n <= 0) { r = fail(n ? errno : EIO, tr("Writing journal", "Zapis dziennika")); break; }
            pos += n;
        }
        flush(fd, r);
        file_version_t staged{};
        if (fversion(fd, &staged) && r.ok) r = fail(errno, tr("Checking journal write", "Kontrola zapisu dziennika"));
        finish(fd, r);
        for (int pass = 0; r.ok && pass < 8; ++pass) {
            auto epoch = szpont_tree_epoch();
            Source dir;
            r = directories(state.dir, dir, state.dir);
            if (r.ok && !same_object(state.directory, dir.version)) r = fail(EAGAIN, tr("Journal folder replaced", "Podmieniono katalog dziennika"));
            if (!r.ok || !szpont_publish_sibling(tmp.c_str(), path().c_str(), &staged, nullptr, &dir.version, epoch)) break;
            int error = errno;
            if (pass == 7 || error != EAGAIN || epoch == szpont_tree_epoch()) r = fail(error, tr("Publishing journal", "Publikacja dziennika"));
        }
        if (!r.ok) {
            // Publication can return a late I/O error after installing the
            // complete file. Leave that record available for a fresh check.
            if (staged.filesystem && check(path(), staged).ok) manifest = staged;
            if (staged.filesystem) szpont_publish_file(tmp.c_str(), nullptr, 0, &staged, nullptr);
            return r;
        }
        manifest = staged;
        return r;
    }

    // Check vacancies as well as occupied slots, including names shared by
    // opposite ends of a cycle. Never infer identity from the basename.
    Result reconcile(Progress &p, bool fresh) {
        Source dir;
        auto r = directories(plan.destination, dir);
        if (!r.ok) return r;
        if (!(fresh ? same(plan.directory, dir.version) : same_object(plan.directory, dir.version)))
            return fail(EAGAIN, tr("Folder changed or replaced", "Zmieniono lub podmieniono katalog"));
        parent = dir.version;
        std::map<std::string, file_version_t> slots;
        for (size_t i = 0; i < plan.sources.size(); ++i) {
            slots[plan.sources[i].path];
            slots[plan.rename_targets[i]];
            if (!temporary[i].empty()) slots[temporary[i]];
        }
        for (auto &[name, v] : slots) {
            if (p.stop) return cancelled();
            if (szpont_lversion(name.c_str(), &v)) {
                if (errno != ENOENT) return fail(errno, name.c_str());
                v = {};
            }
        }
        size_t staged = 0;
        for (auto i : moves) if (slots[temporary[i]].filesystem) ++staged;
        // A prefix of temporaries means pass one; a suffix means pass two.
        // With no temporaries, compare both complete endpoint layouts.
        auto matches = [&](size_t step) -> Result {
            std::set<std::string> used;
            size_t rank = 0;
            for (size_t i = 0; i < plan.sources.size(); ++i) {
                auto &src = plan.sources[i];
                const auto &name = temporary[i].empty() || step <= rank ? src.path :
                    step <= moves.size() + rank ? temporary[i] : plan.rename_targets[i];
                if (!temporary[i].empty()) ++rank;
                if (!same(slots[name], src.version)) return fail(EAGAIN, name.c_str());
                used.insert(name);
            }
            for (auto &[name, v] : slots) if (v.filesystem && !used.count(name)) return fail(EEXIST, name.c_str());
            return ok();
        };
        cursor = staged;
        if (staged && !slots[temporary[moves.front()]].filesystem) cursor = 2 * moves.size() - staged;
        r = matches(cursor);
        if (!staged) {
            auto end = matches(2 * moves.size());
            if (end.ok && r.ok) return fail(EINVAL, tr("Indistinguishable hard link cycle", "Nierozróżnialny cykl dowiązań twardych"));
            if (end.ok && !fresh) { cursor = 2 * moves.size(); r = ok(); }
            else if (!r.ok) r.detail += " / " + end.detail;
        }
        return r.ok ? check(plan.destination, parent) : r;
    }

    Result batch_rename(Progress &p, bool back, bool fresh) {
        auto r = ok();
        flush(state.fd, r); // Also retry an interrupted initial publication.
        if (r.ok) r = check(path(), manifest);
        if (!r.ok) return r;
        bool cancelling = false;
        const size_t n = moves.size();
        for (;;) {
            p.phase = back ? Phase::Cleanup : Phase::Publishing;
            if (p.stop && !cancelling) {
                if (!fresh) return cancelled();
                cancelling = back = true;
            }
            if (cursor == (back ? 0 : 2 * n)) break;
            size_t step = back ? cursor - 1 : cursor;
            auto i = moves[step % n];
            p.item = i + 1;
            const auto &src = plan.sources[i];
            const auto &a = step < n ? src.path : temporary[i];
            const auto &b = step < n ? temporary[i] : plan.rename_targets[i];
            r = check(path(), manifest);
            if (r.ok) r = rename_step(plan, parent, {back ? b : a, src.version}, back ? a : b, false);
            if (!r.ok) {
                r.detail += ": " + (back ? b : a) + " → " + (back ? a : b);
                return r; // Even a late error requires a new inspection.
            }
            if (back) --cursor; else ++cursor;
        }
        p.phase = Phase::Syncing;
        r = sync_folder(plan.destination, parent);
        if (!r.ok) { r.sync_failed = true; return r; }
        p.phase = Phase::Verifying;
        auto expected = parent;
        Progress cleanup;
        r = reconcile(fresh ? cleanup : p, false);
        if (!r.ok) return r;
        if (!same(parent, expected) || cursor != (back ? 0 : 2 * n)) return fail(EAGAIN, tr("Unconfirmed name layout", "Niepotwierdzony układ nazw"));
        if (!cancelling && !p.commit()) {
            // Cancellation won during the final sync or verification. The
            // original request still owns the lock; reverse the verified plan.
            if (fresh && !back) return batch_rename(p, true, true);
            return cancelled();
        }
        if (szpont_publish_file(path().c_str(), nullptr, 0, &manifest, nullptr)) return fail(errno, tr("Removing journal", "Usuwanie dziennika"));
        manifest = {};
        flush(state.fd, r);
        if (!r.ok) {
            r.sync_failed = true;
            r.published = true;
            r.report.push_back(tr("Names confirmed. Journal removal unconfirmed: ", "Nazwy potwierdzone. Nie potwierdzono usunięcia dziennika: ") + path());
            return r;
        }
        if (cancelling) r = cancelled();
        r.detail = (cancelling ? tr("Cancelled and undone: ", "Anulowano i cofnięto: ") : back ? tr("Names restored: ", "Przywrócono nazwy: ") : tr("Renamed: ", "Zmieniono nazw: ")) + std::to_string(n);
        r.selection = plan.sources;
        if (!back) for (auto i : moves) r.selection[i].path = plan.rename_targets[i];
        r.published = !cancelling;
        return r;
    }

    Result report(Result r) const {
        r.rename_recovery = true;
        r.recovery = {id, cursor + 1, moves.size(), plan.destination};
        if (r.ok) r.detail = tr("Unfinished rename: ", "Niedokończona zmiana nazw: ") + plan.destination;
        else r.report.push_back(r.detail);
        r.report.push_back(tr("Journal: ", "Dziennik: ") + path());
        if (r.ok) r.report.push_back(tr("Confirmed steps: ", "Potwierdzone kroki: ") + std::to_string(cursor) + "/" + std::to_string(2 * moves.size()));
        for (size_t rank = 0; rank < moves.size(); ++rank) {
            auto i = moves[rank];
            std::string status;
            if (r.ok) status = cursor <= rank ? "Źródło: " : cursor <= moves.size() + rank ? tr("Temporary: ", "Tymczasowa: ") : tr("Target: ", "Cel: ");
            r.report.push_back(status + plan.sources[i].path + " → " + temporary[i] + " → " + plan.rename_targets[i]);
        }
        return r;
    }
};

Result dispatch_journal(Progress &p, Request &req) {
    const bool fresh = req.operation == Operation::BatchRename;
    const bool history = req.operation == Operation::History;
    const bool back = req.operation == Operation::RollbackRename;
    if (!fresh && !history && !back && req.operation != Operation::ResumeRename) return journaled(p, req);
    UndoJournal state;
    auto r = state.load();
    if (!r.ok) return r;
    RenameJournal log(state);
    r = log.load();
    if (!r.ok) return r;
    if (history && !log.id) {
        if (state.active.id) {
            r = transfer_journal(p, req, state);
            p.log = nullptr;
        }
        if (!state.active.error) {
            r.history_loaded = true;
            for (auto &g : state.groups) r.history.push_back(g.describe());
        }
        return r;
    }
    p.phase = Phase::Verifying;
    if (fresh) {
        if (log.id) return log.report(fail(EBUSY, tr("Recover rename first", "Najpierw odzyskaj zmianę nazw")));
        if (state.active.id) return fail(EBUSY, tr("Recover transfer first", "Najpierw odzyskaj transfer"));
        r = prepare_rename(p, req, log.temporary);
        if (!r.ok) return r;
        if (std::all_of(log.temporary.begin(), log.temporary.end(), [](auto &s) { return s.empty(); })) {
            r.detail = tr("No changes", "Bez zmian");
            r.selection = req.sources;
            return r;
        }
        log.plan = req;
        r = log.publish(p);
    } else {
        if (!log.id) return fail(ENOENT, tr("Missing rename journal", "Brak dziennika zmiany nazw"));
        r = log.boot(false);
    }
    p.count = log.plan.sources.size();
    if (r.ok && !fresh) r = log.reconcile(p, false);
    if (r.ok && history) return log.report(std::move(r));
    if (r.ok && !fresh && (req.history_entry.id != log.id || req.history_entry.revision != log.cursor + 1))
        r = fail(EAGAIN, tr("Operation state changed — check again", "Zmieniono stan operacji — sprawdź ponownie"));
    if (r.ok) r = log.batch_rename(p, back, fresh);
    if (!r.ok && log.manifest.filesystem) {
        r.partial = true;
        return log.report(std::move(r));
    }
    return r;
}
