// Included in SzponterWindow.cpp, inside namespace Szponter.
void SzponterWindow::Repair::survey(const DirectoryBookmarks::Bookmarks &marks) {
    auto add = [&](Session::Directory old, bool bookmark, size_t window, size_t index) {
        Row row;
        row.old = std::move(old);
        row.bookmark = bookmark;
        row.window = window;
        row.index = index;
        row.label = bookmark ? tr("Bookmark", "Zakładka") : tr("Window ", "Okno ") + std::to_string(window + 1) +
            tr(" · history ", " · historia ") + std::to_string(index + 1) +
            (profile.workspace.windows[window].index == index ? tr(" (current)", " (bieżący)") : "");
        file_version_t now{};
        if (!Session::inspect(row.old.path, now, true)) row.status = tr("Unavailable", "Niedostępne");
        else if (!Session::usable(row.old.identity)) row.status = tr("Unverified", "Niezweryfikowane");
        else row.status = (row.available = row.old.matches(now)) ? tr("Available", "Dostępne") : tr("Replaced", "Podmienione");
        rows.push_back(std::move(row));
    };
    for (size_t i = 0; i < marks.size(); ++i) add({marks[i].path, marks[i].identity}, true, 0, i);
    for (size_t i = 0; i < profile.workspace.windows.size(); ++i) {
        auto &history = profile.workspace.windows[i].history;
        for (size_t j = 0; j < history.size(); ++j) add(history[j], false, i, j);
    }
    std::stable_partition(rows.begin(), rows.end(), [](const Row &r) { return !r.available; });
}

void SzponterWindow::Repair::map() {
    // Match components, not prefixes: /work must never include /work-old.
    const auto prefix = root == "/" ? root : root + "/";
    rows.erase(std::remove_if(rows.begin(), rows.end(), [&](const Row &row) {
        return row.old.path != root && row.old.path.compare(0, prefix.size(), prefix);
    }), rows.end());
    for (auto &row : rows) {
        auto &target = row.target;
        target.path = destination.path;
        if (row.old.path != root) {
            if (target.path != "/") target.path += '/';
            target.path += row.old.path.substr(prefix.size());
        }
        if (!Session::valid(target.path) || (row.bookmark && !valid_bookmark(target.path)) ||
            !Session::inspect(target.path, target.identity, true) ||
            (row.bookmark && !target.identity.filesystem)) {
            row.status = tr("Cannot verify target", "Nie można sprawdzić celu");
            continue;
        }
        bool same = row.old.matches(target.identity);
        if (same && target.path == row.old.path) {
            row.status = tr("Unchanged", "Bez zmian");
            continue;
        }
        row.enabled = true;
        row.checked = same && target.identity.filesystem;
        row.status = row.checked ? tr("Moved · same object", "Przeniesiono · ten sam obiekt") : tr("Rebind · new or unverified identity", "Powiąż · nowa lub niezweryfikowana tożsamość");
    }
}

void SzponterWindow::Repair::execute(DirectoryBookmarks::Job &job) {
    auto &error = job.error;
    if (job.account != geteuid()) { error = tr("Account changed.", "Konto zmienione."); return; }
    if (stage == Map) {
        if (!Session::confirm(destination, true)) { error = tr("Destination changed or unavailable.", "Cel zmieniony lub niedostępny."); return; }
        return map();
    }
    transfer(job);
    if (!job.loaded) return;
    // Probing offline volumes must not block other profile writers.
    for (auto &entry : job.entries) entry.state = DirectoryBookmarks::inspect(entry.path, entry.identity);
    if (stage == Survey) survey(job.entries);
}

void SzponterWindow::Repair::transfer(DirectoryBookmarks::Job &job) {
    auto &error = job.error;
    // Hold both locks in a fixed order from snapshot through publication. A
    // pending session intent belongs to normal recovery, never supersede it.
    ProfileIO::ProfileFile session(Session::name()), marks("bookmarks-" + std::to_string(job.account));
    Session::SessionJournal journal(revision, Session::name());
    auto pending = ProfileIO::profile_directory() + "/" + Session::name() + ".conf.pending";
    auto clear = [&] {
        struct stat info{};
        return journal.check_parent() == ProfileSave::Saved && lstat(pending.c_str(), &info) && errno == ENOENT;
    };
    error = tr("Cannot lock or verify saved places and session. Retry after saving.", "Nie można zablokować lub sprawdzić miejsc i sesji. Ponów po zapisie.");
    if (session.open_locked(true) != ProfileRead::Loaded || !journal.pin() || !clear() ||
        marks.open_locked(true) != ProfileRead::Loaded) return;
    file_version_t current{}, pins{};
    Session::Profile disk;
    DirectoryBookmarks::Bookmarks original;
    auto ok = [](ProfileRead state) { return state == ProfileRead::Loaded || state == ProfileRead::Missing; };
    if (!ok(session.snapshot([&](int fd, const std::string &) {
            return !fversion(fd, &current) && Session::load(fd, disk);
        })) || !ok(marks.snapshot([&](int fd, const std::string &) {
            return !fversion(fd, &pins) && DirectoryBookmarks::load(fd, original);
        }))) return;
    if (stage == Survey) {
        revision.seen = current;
        revision.observed = true;
        marks_version = pins;
        profile = std::move(disk);
        job.entries = std::move(original);
        error.clear();
    } else {
        error = tr("Bookmarks or session changed. Review again.", "Zakładki lub sesja zmienione. Przejrzyj ponownie.");
        if (!Session::same(current, revision.seen) || !Session::same(pins, marks_version) ||
            Session::encode(profile) != Session::encode(disk)) return;
        job.entries = original;
        bool write_marks = false, write_session = false;
        for (auto &row : rows) if (row.checked) {
            if (row.bookmark) {
                job.entries[row.index] = {row.target.path, row.target.identity};
                write_marks = true;
            } else {
                auto &entry = profile.workspace.windows[row.window].history[row.index];
                if (!entry.matches(row.target.identity) || !row.target.identity.filesystem) entry.selection.clear();
                static_cast<Session::Directory &>(entry) = row.target;
                entry.deferred = false;
                write_session = true;
            }
        }
        std::set<std::string> paths;
        for (auto &mark : job.entries) if (!paths.insert(mark.path).second) {
            error = tr("Destination already bookmarked. No changes saved.", "Cel już w zakładkach. Nie zapisano zmian.");
            return;
        }
        auto valid = [&] {
            if (!clear() || !Session::confirm(destination, true)) return false;
            for (auto &row : rows) if (row.checked && !Session::confirm(row.target, true)) return false;
            return true;
        };
        if (!valid()) { error = tr("A selected directory changed or became unavailable.", "Wybrany katalog zmieniony lub niedostępny."); return; }
        file_version_t installed{}, staged{};
        bool published_marks = false;
        std::string mark_error;
        auto publish_marks = [&](const std::string &, int) {
            if (!write_marks) return valid();
            auto result = marks.publish([&](FILE *out) { return DirectoryBookmarks::write_profile(out, job.entries); },
                [&](const std::string &, int fd) { return !fversion(fd, &installed) && valid(); }, mark_error,
                [&](int fd, const std::string &) {
                    DirectoryBookmarks::Bookmarks check;
                    return DirectoryBookmarks::load(fd, check) && check == job.entries;
                });
            published_marks = result == ProfileSave::Saved || result == ProfileSave::PublishedUnsynced;
            return published_marks;
        };
        if (write_session) {
            // Stage and decode the session first, then publish bookmarks just
            // before the guarded session rename. Compensate only our own revision.
            auto data = Session::encode(profile);
            auto result = session.publish([&](FILE *out) { return fwrite(data.data(), 1, data.size(), out) == data.size(); },
                publish_marks, error, [&](int fd, const std::string &) {
                    Session::Profile check;
                    return !fversion(fd, &staged) && Session::load(fd, check) && Session::encode(check) == data;
                });
            if (result != ProfileSave::Saved && result != ProfileSave::PublishedUnsynced) {
                if (published_marks && result != ProfileSave::Indeterminate) {
                    auto state = marks.snapshot([&](int fd, const std::string &) {
                        file_version_t now{};
                        return !fversion(fd, &now) && Session::same(now, installed);
                    });
                    std::string rollback;
                    if (state != ProfileRead::Loaded || marks.publish([&](FILE *out) {
                            return DirectoryBookmarks::write_profile(out, original);
                        }, {}, rollback) != ProfileSave::Saved) error += tr(" Check bookmark changes.", " Sprawdź zmiany zakładek.");
                }
                return;
            }
            revision.seen = staged;
            if (result == ProfileSave::PublishedUnsynced) {
                revision.outstanding = true;
                revision.pending = staged;
            }
            saved_session = true;
        } else {
            if (!publish_marks({}, -1)) { error = mark_error; return; }
            error.clear();
        }
        if (!mark_error.empty()) error = mark_error;
    }
    job.loaded = true;
}

void SzponterWindow::review_places(const std::string &preferred) {
    if (bookmark_edit_ || !repair_ready() || waiting_ || locations_panel_->is_visible())
        return paste_status(tr("Finish the current operation and retry with Ctrl+Shift+B.", "Zakończ bieżącą operację i ponów przez Ctrl+Shift+B."));
    auto edit = std::make_unique<BookmarkEdit>();
    edit->repair = std::make_shared<Repair>();
    edit->repair->preferred = preferred;
    start_bookmarks(std::move(edit));
}

void SzponterWindow::render_repair(size_t index) {
    auto &panel = *locations_panel_;
    if (repair_->rows.empty()) {
        repair_.reset();
        return paste_status(tr("No bookmarks or saved session locations.", "Brak zakładek lub zapisanych lokalizacji sesji."));
    }
    bool preview = repair_->stage == Repair::Map;
    std::vector<ListEntry> entries;
    size_t count = 0;
    for (auto &row : repair_->rows) {
        auto title = FileOperations::encode_path(row.old.path);
        if (preview) {
            if (row.checked) ++count;
            title = (row.checked ? "[x] " : row.enabled ? "[ ] " : "— ") + title + " → " +
                    FileOperations::encode_path(row.target.path);
        }
        entries.push_back({title, row.label + " · " + row.status, ":folder"});
    }
    panel.title = preview ? tr("Review changes · ", "Przejrzyj zmiany · ") + std::to_string(count) + tr(" selected", " zazn.") :
        tr("Repair places · select a folder or its parent tree", "Napraw miejsca · wybierz katalog lub drzewo nadrzędne");
    panel.retry->set_text(preview ? tr("Toggle", "Przełącz") : tr("Parent tree ↑", "Drzewo wyżej ↑"));
    panel.replace->set_text(preview ? tr("Apply…", "Zastosuj…") : tr("Choose folder…", "Wybierz katalog…"));
    panel.forget->set_text(preview ? tr("Back", "Wstecz") : tr("Reload", "Wczytaj ponownie"));
    panel.rows->set_entries(std::move(entries));
    panel.rows->set_selected(static_cast<int>(index), false);
    panel.set_visible(true);
    set_focus_scope(&panel);
    panel.rows->set_focus();
    panel.update();
}

void SzponterWindow::repair_action(int action) {
    auto plan = repair_;
    auto &panel = *locations_panel_;
    size_t index = panel.rows->selected();
    if (index >= plan->rows.size() || bookmark_edit_ || closing_) return;
    auto &row = plan->rows[index];
    if (action == 2) {
        panel.done->on_click();
        return review_places(row.old.path);
    }
    if (plan->stage == Repair::Survey) {
        if (action == 0) {
            auto parent = row.old.path.substr(0, row.old.path.find_last_of('/'));
            if (parent.empty()) parent = "/";
            if (parent == row.old.path) return;
            Repair::Row tree;
            tree.tree = true;
            tree.old.path = parent;
            tree.label = tr("Tree", "Drzewo");
            tree.status = tr("Map all saved descendants", "Mapuj wszystkie zapisane podkatalogi");
            if (plan->rows.front().tree) plan->rows.front() = std::move(tree);
            else plan->rows.insert(plan->rows.begin(), std::move(tree));
            return render_repair(0);
        }
        plan->root = plan->preferred = row.old.path;
        if (plan->rows.front().tree) plan->rows.erase(plan->rows.begin());
        panel.done->on_click();
        manifest_picker_ = std::make_shared<FilePicker>(tr("New root for ", "Nowa baza dla ") + FileOperations::encode_path(plan->root),
                                                       false, unavailable_ ? home_dir_ : current_path_, this);
        manifest_picker_->choose_directory().connect([this, plan](const std::string &path, file_version_t id) {
            if (closing_ || bookmark_edit_ || plan->stage != Repair::Survey || !Session::valid(path) || !Session::usable(id))
                return paste_status(tr("Cannot review this directory. Retry with Ctrl+Shift+B.", "Nie można sprawdzić katalogu. Ponów przez Ctrl+Shift+B."));
            plan->destination = {path, id};
            plan->stage = Repair::Map;
            auto edit = std::make_unique<BookmarkEdit>();
            edit->repair = plan;
            start_bookmarks(std::move(edit));
        });
        manifest_picker_->show();
        return;
    }
    if (action == 0) {
        if (row.enabled) row.checked = !row.checked;
        return render_repair(index);
    }
    size_t count = 0, replacements = 0;
    for (auto &item : plan->rows) if (item.checked) {
        ++count;
        if (!item.old.matches(item.target.identity) || !item.target.identity.filesystem) ++replacements;
    }
    if (!count) { panel.title = tr("Toggle at least one available target", "Zaznacz przynajmniej jeden dostępny cel"); panel.update(); return; }
    panel.done->on_click();
    auto message = std::to_string(count) + tr(" selected. ", " zazn. ") + std::to_string(replacements) +
        tr(" new or unverified identities will lose saved child selections.", " nowych lub niezweryfikowanych lokalizacji utraci zapisane zaznaczenia.");
    dialog_->present(replacements ? tr("Accept different directory identities?", "Zaakceptować inne tożsamości katalogów?") : tr("Update moved directories?", "Zaktualizować przeniesione katalogi?"),
                     message, replacements ? tr("Accept and apply", "Akceptuj i zastosuj") : tr("Apply", "Zastosuj"), [this, plan] {
        if (closing_ || bookmark_edit_ || !reserve_repair(plan->revision))
            return paste_status(tr("Session busy or changed. Review again with Ctrl+Shift+B.", "Sesja zajęta lub zmieniona. Ponów przez Ctrl+Shift+B."));
        plan->stage = Repair::Apply;
        auto edit = std::make_unique<BookmarkEdit>();
        edit->repair = plan;
        start_bookmarks(std::move(edit));
    });
}

void SzponterWindow::apply_repair(const Session::Location &before, const Session::Location &after) {
    auto live = location();
    bool changed = false, reopen = false;
    for (size_t i = 0; i < before.history.size() && i < live.history.size(); ++i) {
        auto &old = before.history[i];
        auto &now = after.history[i];
        auto &entry = live.history[i];
        if ((old.path == now.path && old.matches(now.identity)) || entry.path != old.path ||
            !entry.matches(old.identity)) continue;
        if (!old.matches(now.identity) || !now.identity.filesystem) entry.selection.clear();
        static_cast<Session::Directory &>(entry) = now;
        entry.deferred = false;
        changed = true;
        if (i == live.index) reopen = true;
    }
    if (!changed) return;
    if (detached_ || reopen) detached_ = live;
    else {
        history_ = live.history;
        history_index_ = static_cast<int>(live.index);
    }
    navigated();
    if (reopen && !closing_) restore_window(std::move(live), true);
    update();
}
