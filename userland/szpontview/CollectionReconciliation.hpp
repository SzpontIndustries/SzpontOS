#pragma once

// Included by Collection.cpp. Decisions are per slot: two edits of the same
// image can have different histories. Leave the saved snapshot intact until
// every approved replacement has survived a decode and a final audit.
struct ImageViewerWindow::Reconciliation final : Window {
    enum Decision { Undecided, Skip, Keep, Use, Reset, Invalid };
    struct Row {
        size_t index;
        Entry candidate;
        Decision decision{Undecided}; // Defaults to Skip, but still eligible for folder matching.
        PngSize size{};
        std::string error{};
    };
    ImageViewerWindow &viewer;
    std::shared_ptr<Session> session;
    std::vector<Row> rows;
    std::shared_ptr<ListBox> list = std::make_shared<ListBox>();
    std::shared_ptr<Label> hint = std::make_shared<Label>("");

    Reconciliation(ImageViewerWindow &owner, std::shared_ptr<Session> data)
        : Window({ui_px(752), ui_px(488)}, tr("Review originals")), viewer(owner), session(std::move(data)) {
        set_app_id("szpontview");
        for (auto &match : session->changes) rows.push_back({match.index, std::move(match.candidate)});
        for (auto i : session->missing) rows.push_back({i, {}});
        std::sort(rows.begin(), rows.end(), [](const Row &a, const Row &b) { return a.index < b.index; });
        auto place = [this](std::shared_ptr<Widget> widget, int x, int y, int w, int h = 32) {
            add_child(widget);
            widget->set_bounds({ui_px(x), ui_px(y), ui_px(w), ui_px(h)});
        };
        auto button = [&](const char *title, int x, int y, int w, auto action) {
            auto b = std::make_shared<Button>(title);
            b->on_click.connect(action);
            place(b, x, y, w);
        };
        place(std::make_shared<Label>(tr("Keep retains the old link in the list. Skip hides it for this opening only.")), 12, 4, 728);
        place(list, 12, 40, 728, 278);
        place(hint, 12, 324, 728);
        button(tr("Keep link"), 12, 364, 140, [this] { choose(Keep); });
        button(tr("Use version"), 160, 364, 140, [this] { choose(Use); });
        button(tr("Locate…"), 308, 364, 120, [this] { locate(false); });
        button(tr("New folder"), 436, 364, 140, [this] { locate(true); });
        button(tr("Skip"), 584, 364, 156, [this] { choose(Skip); });
        button(tr("Use without edits"), 12, 436, 194, [this] { choose(Reset); });
        button(tr("Apply"), 448, 436, 140, [this] { apply(); });
        button(tr("Cancel"), 596, 436, 144, [this] { close(); });
        place(std::make_shared<Label>(tr("Use version checks all saved edits. Locate selects a replacement for the same checks.")), 12, 400, 728);
        refresh(0);
        set_focused_widget(list.get());
    }

    void on_key_down(KeyEvent &event) override { if (event.keysym() == XK_Escape) close(); }

    bool ready() const {
        return is_visible() && !viewer.profile_busy_ && !viewer.pending_profile_ && !viewer.closing_ &&
               viewer.session_current(session->ticket) && session->profile_generation == viewer.profile_generation_ &&
               session->edit_generation == viewer.edit_generation_;
    }

    static std::string dimensions(PngSize size) {
        return std::to_string(size.width) + "×" + std::to_string(size.height);
    }

    void refresh(int focus) {
        std::vector<ListEntry> entries;
        size_t approved = 0;
        for (const auto &row : rows) {
            const auto &old = session->files[row.index];
            approved += row.decision == Use || row.decision == Reset;
            std::string title = "#" + std::to_string(row.index + 1) + " · ";
            title += row.decision == Invalid ? row.error : row.decision == Keep ? tr("Keep link") :
                     row.decision == Undecided ? tr("Skip") : row.decision == Skip ? tr("Skipped") :
                     row.decision == Reset ? tr("Use without edits") : tr("Use version");
            title += session->missing.count(row.index) ? tr(" · Missing") : tr(" · Changed");
            if (old.edit) title += " · " + dimensions(old.edit->reference) + " · " +
                std::to_string(old.edit->frames.size()) + tr(" edit states");
            if (row.size.valid()) title += " → " + dimensions(row.size);
            title += " · " + viewer.filename_only(old.path);
            auto detail = old.path;
            if (!row.candidate.path.empty() && row.candidate.path != old.path &&
                row.decision != Skip && row.decision != Keep) {
                title += " → " + viewer.filename_only(row.candidate.path);
                detail = row.candidate.path + " ← " + old.path;
            }
            entries.push_back({title, detail, {}});
        }
        list->set_entries(std::move(entries));
        list->set_selected(focus);
        hint->set_text(std::to_string(approved) + " / " + std::to_string(rows.size()) + tr(" selected for verification"));
    }

    void choose(Decision decision) {
        int i = list->selected();
        if (!ready() || size_t(i) >= rows.size()) return;
        auto &row = rows[i];
        if ((decision == Use || decision == Reset) && row.candidate.path.empty())
            return hint->set_text(tr("Locate and approve this original before selecting it."));
        row.decision = decision;
        refresh(i);
    }

    void locate(bool folder) {
        int i = list->selected();
        if (!ready() || size_t(i) >= rows.size() || (viewer.picker_ && viewer.picker_->is_visible())) return;
        std::weak_ptr<Window> weak = viewer.library_window_;
        viewer.picker_ = std::make_shared<FilePicker>(folder ? tr("Choose any file in the new folder") :
            tr("Locate original…"), false, "", &viewer);
        viewer.picker_->set_multiple(true);
        viewer.picker_->on_paths.connect([weak, i, folder](const Collection &choices) {
            auto self = std::static_pointer_cast<Reconciliation>(weak.lock());
            if (!self || !self->ready()) return;
            if (choices.size() != 1 || !choices.front().version.inode || !choices.front().parent.inode)
                return self->hint->set_text(tr("Choose exactly one original."));
            auto &row = self->rows[i];
            if (!folder) {
                row = Row{row.index, Entry{choices.front()}, Use};
                return self->refresh(i);
            }
            // Match only undecided siblings. Never overwrite an explicit link.
            auto scan = std::make_shared<Session>();
            scan->files = self->session->files;
            auto parent = folder_of(scan->files[row.index].path);
            for (auto &r : self->rows)
                if ((r.decision == Undecided || r.decision == Invalid) && folder_of(scan->files[r.index].path) == parent)
                    scan->missing.insert(r.index);
            if (scan->missing.empty()) return self->hint->set_text(tr("No matching images"));
            auto &owner = self->viewer;
            owner.dispatch([scan, choice = choices.front()] { return scan->locate_folder(choice); }, [self, scan, i](int error) {
                self->viewer.profile_busy_ = false;
                self->viewer.update();
                if (!self->ready()) return;
                if (error || scan->changes.empty()) return self->hint->set_text(tr("No matching images"));
                auto it = self->rows.begin();
                for (auto &match : scan->changes) {
                    while (it != self->rows.end() && it->index < match.index) ++it;
                    if (it != self->rows.end() && it->index == match.index)
                        *it = Row{match.index, std::move(match.candidate), Use};
                }
                self->refresh(i);
            });
            owner.profile_busy_ = true;
            owner.update();
        });
        viewer.picker_->show();
    }

    int verify(std::vector<Row> &batch) {
        for (auto &row : batch) {
            if (row.decision != Use && row.decision != Reset) continue;
            if (!viewer.session_current(session->ticket)) return ECANCELED;
            auto &file = row.candidate;
            Snapshot named;
            if (file.audit(named) != Entry::Valid) {
                row.decision = Invalid;
                row.error = tr("Changed during review");
                continue;
            }
            file.pinned = named;
            file.edit = row.decision == Use ? session->files[row.index].edit : nullptr;
            row.size = {};
            if (!viewer.check_trash_source(file, session->ticket, &row.size)) {
                row.decision = Invalid;
                row.error = row.size.valid() ? tr("Incompatible edits") : tr("Original cannot be verified");
            }
        }
        // Earlier decodes may have gone stale while later ones were running.
        for (auto &row : batch) {
            Snapshot named;
            if ((row.decision == Use || row.decision == Reset) && row.candidate.audit(named) != Entry::Valid) {
                row.decision = Invalid;
                row.error = tr("Changed during review");
            }
        }
        return 0;
    }

    void apply() {
        if (!ready() || (viewer.picker_ && viewer.picker_->is_visible())) return;
        auto self = std::static_pointer_cast<Reconciliation>(viewer.library_window_);
        auto batch = std::make_shared<std::vector<Row>>(rows);
        hint->set_text(tr("Checking selected originals…"));
        viewer.dispatch([self, batch] { return self->verify(*batch); }, [self, batch](int error) {
            self->viewer.profile_busy_ = false;
            self->viewer.update();
            if (!self->ready()) return;
            if (error) return self->hint->set_text(viewer_error(error));
            self->rows.swap(*batch);
            for (size_t i = 0; i < self->rows.size(); ++i) {
                if (self->rows[i].decision != Invalid) continue;
                self->refresh(int(i));
                return self->hint->set_text(tr("Review the marked row, locate another file or skip it."));
            }
            auto &result = *self->session;
            for (auto &row : self->rows) {
                if (row.decision != Use && row.decision != Reset) {
                    result.skipped.insert(row.index);
                    if (row.decision == Keep) result.kept.insert(row.index);
                } else {
                    result.files[row.index] = std::move(row.candidate);
                    if (row.index == result.active && row.decision == Reset) result.view = {};
                    ++result.repaired;
                }
            }
            result.changes.clear();
            result.missing.clear();
            self->close();
            self->viewer.review_collection(self->session);
        });
        viewer.profile_busy_ = true;
        viewer.update();
    }
};
