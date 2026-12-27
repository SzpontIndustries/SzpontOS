// Included in SzponterWindow.cpp, inside namespace Szponter.
void SzponterWindow::Repair::survey(const DirectoryBookmarks::Bookmarks &marks) {
    auto add = [&](Session::Directory old, bool bookmark, size_t window, size_t index) {
        Row row;
        row.old = std::move(old);
        row.bookmark = bookmark;
        row.window = window;
        row.index = index;
        row.label = bookmark ? "Bookmark" : "Window " + std::to_string(window + 1) +
            " · history " + std::to_string(index + 1) +
            (profile.workspace.windows[window].index == index ? " (current)" : "");
        file_version_t now{};
        if (!Session::inspect(row.old.path, now, true)) row.status = "Unavailable";
        else if (!Session::usable(row.old.identity)) row.status = "Unverified";
        else row.status = row.old.matches(now) ? "Available" : "Replaced";
        rows.push_back(std::move(row));
    };
    for (size_t i = 0; i < marks.size(); ++i) add({marks[i].path, marks[i].identity}, true, 0, i);
    for (size_t i = 0; i < profile.workspace.windows.size(); ++i) {
        auto &history = profile.workspace.windows[i].history;
        for (size_t j = 0; j < history.size(); ++j) add(history[j], false, i, j);
    }
    std::stable_partition(rows.begin(), rows.end(), [](const Row &r) { return r.status != "Available"; });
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
            row.status = "Cannot verify target";
            continue;
        }
        bool same = row.old.matches(target.identity);
        if (same && target.path == row.old.path) {
            row.status = "Unchanged";
            continue;
        }
        row.enabled = true;
        row.checked = same && target.identity.filesystem;
        row.status = row.checked ? "Moved · same object" : "Rebind · new or unverified identity";
    }
}

void SzponterWindow::Repair::execute(DirectoryBookmarks::Job &job) {
    auto &error = job.error;
    if (job.account != geteuid()) { error = "Account changed."; return; }
    if (stage == Map) {
        if (!Session::confirm(destination, true)) { error = "Destination changed or unavailable."; return; }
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
    error = "Cannot lock or verify saved places and session. Retry after saving.";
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
        error = "Bookmarks or session changed. Review again.";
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
            error = "Destination already bookmarked. No changes saved.";
            return;
        }
        auto valid = [&] {
            if (!clear() || !Session::confirm(destination, true)) return false;
            for (auto &row : rows) if (row.checked && !Session::confirm(row.target, true)) return false;
            return true;
        };
        if (!valid()) { error = "A selected directory changed or became unavailable."; return; }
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
                        }, {}, rollback) != ProfileSave::Saved) error += " Check bookmark changes.";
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
        return paste_status("Finish the current operation and retry with Ctrl+Shift+B.");
    auto edit = std::make_unique<BookmarkEdit>();
    edit->repair = std::make_shared<Repair>();
    edit->repair->preferred = preferred;
    start_bookmarks(std::move(edit));
}

void SzponterWindow::render_repair(size_t index) {
    auto &panel = *locations_panel_;
    if (repair_->rows.empty()) {
        repair_.reset();
        return paste_status("No bookmarks or saved session locations.");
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
    panel.title = preview ? "Review changes · " + std::to_string(count) + " selected" :
        "Repair places · select a folder or its parent tree";
    panel.retry->set_text(preview ? "Toggle" : "Parent tree ↑");
    panel.replace->set_text(preview ? "Apply…" : "Choose folder…");
    panel.forget->set_text(preview ? "Back" : "Reload");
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
            tree.label = "Tree";
            tree.status = "Map all saved descendants";
            if (plan->rows.front().tree) plan->rows.front() = std::move(tree);
            else plan->rows.insert(plan->rows.begin(), std::move(tree));
            return render_repair(0);
        }
        plan->root = plan->preferred = row.old.path;
        if (plan->rows.front().tree) plan->rows.erase(plan->rows.begin());
        panel.done->on_click();
        manifest_picker_ = std::make_shared<FilePicker>("New root for " + FileOperations::encode_path(plan->root),
                                                       false, unavailable_ ? home_dir_ : current_path_, this);
        manifest_picker_->choose_directory().connect([this, plan](const std::string &path, file_version_t id) {
            if (closing_ || bookmark_edit_ || plan->stage != Repair::Survey || !Session::valid(path) || !Session::usable(id))
                return paste_status("Cannot review this directory. Retry with Ctrl+Shift+B.");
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
    if (!count) { panel.title = "Toggle at least one available target"; panel.update(); return; }
    panel.done->on_click();
    auto message = std::to_string(count) + " selected. " + std::to_string(replacements) +
        " new or unverified identities will lose saved child selections.";
    dialog_->present(replacements ? "Accept different directory identities?" : "Update moved directories?",
                     message, replacements ? "Accept and apply" : "Apply", [this, plan] {
        if (closing_ || bookmark_edit_ || !reserve_repair(plan->revision))
            return paste_status("Session busy or changed. Review again with Ctrl+Shift+B.");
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
