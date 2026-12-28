#pragma once

// Included in Collection.cpp. All relinks and selection changes belong to this
// detached snapshot; even selecting every row is a non-consuming operation.
struct ImageViewerWindow::TrashSelection final : Window {
    ImageViewerWindow &viewer;
    std::shared_ptr<ProfileTask> source;
    std::vector<Entry::State> states;
    std::set<size_t> selected, relinked;
    std::shared_ptr<ListBox> images = std::make_shared<ListBox>();
    std::shared_ptr<ListBox> destinations = std::make_shared<ListBox>();
    std::shared_ptr<TextBox> name = std::make_shared<TextBox>();
    std::shared_ptr<Label> hint = std::make_shared<Label>("");

    TrashSelection(ImageViewerWindow &owner, std::shared_ptr<ProfileTask> task, std::vector<Entry::State> audit)
        : Window({ui_px(740), ui_px(554)}, tr("Recover images · ") + task->archived.name), viewer(owner),
          source(std::move(task)), states(std::move(audit)) {
        set_app_id("szpontview");
        auto place = [this](std::shared_ptr<Widget> widget, int x, int y, int w, int h = 32) {
            add_child(widget);
            widget->set_bounds({ui_px(x), ui_px(y), ui_px(w), ui_px(h)});
        };
        auto button = [&](const char *text, int x, int y, int w, auto action) {
            auto b = std::make_shared<Button>(text);
            b->on_click.connect(action);
            place(b, x, y, w);
        };
        place(images, 12, 12, 716, 244);
        images->on_activated.connect([this](int) { toggle(); });
        button(tr("Select / skip"), 12, 264, 150, [this] { toggle(); });
        button(tr("Select available"), 170, 264, 168, [this] {
            for (size_t i = 0; i < states.size(); ++i) if (states[i] == Entry::Valid) selected.insert(i);
            refresh(images->selected());
        });
        button(tr("Clear"), 346, 264, 96, [this] { selected.clear(); refresh(images->selected()); });
        button(tr("Locate original…"), 450, 264, 172, [this] { locate(); });
        button(tr("Cancel"), 630, 264, 98, [this] { close(); });
        place(hint, 12, 300, 716);
        place(std::make_shared<Label>(tr("New name")), 12, 338, 110);
        name->set_text(source->archived.name);
        place(name, 124, 338, 414);
        button(tr("Review new…"), 546, 338, 182, [this] { review(false); });
        std::vector<ListEntry> targets;
        for (const auto &row : source->catalog)
            targets.push_back({row.name, std::to_string(row.count) + tr(" saved images"), {}});
        destinations->set_entries(std::move(targets));
        place(destinations, 12, 382, 526, 158);
        button(tr("Review merge…"), 546, 382, 182, [this] { review(true); });
        refresh(int(source->session->active));
        set_focused_widget(images.get());
    }

    void on_key_down(KeyEvent &event) override { if (event.keysym() == XK_Escape) close(); }

    void refresh(int focus) {
        std::vector<ListEntry> rows;
        for (size_t i = 0; i < states.size(); ++i) {
            const auto &file = source->session->files[i];
            std::string title = selected.count(i) ? "[x] " : "[ ] ";
            title += "#" + std::to_string(i + 1);
            if (i == source->session->active) title += " ★";
            if (states[i] == Entry::Missing) title += tr(" · Missing");
            else if (states[i] == Entry::Changed) title += tr(" · Changed");
            else if (relinked.count(i)) title += tr(" · Relinked");
            title += " · " + viewer.filename_only(file.path);
            std::string detail = file.edit ? Preset{file.edit->reference, file.edit->frames.at(file.edit->cursor)}.description() : tr("Original");
            rows.push_back({title, detail + " · " + file.path, {}});
        }
        images->set_entries(std::move(rows));
        images->set_selected(focus);
        hint->set_text(std::to_string(selected.size()) + tr(" selected · Enter a new name or select a saved collection below."));
    }

    void toggle() {
        int i = images->selected();
        if (i < 0 || size_t(i) >= states.size()) return;
        if (states[i] != Entry::Valid) return hint->set_text(tr("Locate and approve this original before selecting it."));
        if (!selected.erase(i)) selected.insert(i);
        refresh(i);
    }

    void locate() {
        int i = images->selected();
        if (i < 0 || size_t(i) >= states.size() || viewer.profile_busy_) return;
        if (viewer.picker_ && viewer.picker_->is_visible()) return;
        auto old = source->session->files[i];
        std::weak_ptr<Window> weak = viewer.library_window_;
        viewer.picker_ = std::make_shared<FilePicker>(tr("Locate ") + viewer.filename_only(old.path), false, "", &viewer);
        viewer.picker_->set_multiple(true);
        viewer.picker_->on_paths.connect([weak, old, i](const Collection &choices) {
            auto self = std::static_pointer_cast<TrashSelection>(weak.lock());
            if (!self || !self->is_visible()) return;
            if (choices.size() != 1) return self->hint->set_text(tr("Choose exactly one original."));
            auto &owner = self->viewer;
            if (owner.profile_busy_ || !owner.session_current(self->source->ticket)) return;
            auto candidate = std::make_shared<Entry>();
            static_cast<FilePicker::OpenFile &>(*candidate) = choices.front();
            candidate->edit = old.edit;
            owner.dispatch([candidate, &owner, ticket = self->source->ticket] {
                Snapshot named;
                if (!candidate->version.inode || !candidate->parent.inode ||
                    candidate->audit(named) != Entry::Valid) return EIO;
                candidate->pinned = named;
                return owner.check_trash_source(*candidate, ticket) ? 0 : EINVAL;
            }, [self, old, candidate, i](int error) {
                auto &owner = self->viewer;
                owner.profile_busy_ = false;
                owner.update();
                if (!self->is_visible() || !owner.session_current(self->source->ticket)) return;
                if (error) return self->hint->set_text(tr("Cannot verify image or edit dimensions differ. Choose another original."));
                owner.confirm_->present(tr("Use this file with the archived edits?"), old.path + "\n→ " + candidate->path,
                    tr("Use file"), [self, candidate, i] {
                        if (!self->is_visible()) return;
                        self->source->session->files[i] = *candidate;
                        self->states[i] = Entry::Valid;
                        self->relinked.insert(i);
                        self->selected.insert(i);
                        self->refresh(i);
                    });
            });
            owner.profile_busy_ = true;
            owner.update();
        });
        viewer.picker_->show();
    }

    void review(bool merge) {
        if (selected.empty()) return hint->set_text(tr("Select at least one image first."));
        if (viewer.profile_busy_ || !viewer.session_current(source->ticket)) return hint->set_text(tr("View busy or changed; reopen Trash."));
        auto incoming = std::make_shared<Session>();
        if (merge) {
            int i = destinations->selected();
            if (i < 0 || size_t(i) >= source->catalog.size()) return hint->set_text(tr("Choose a saved collection below."));
            incoming->named = source->catalog[i];
        } else {
            incoming->named.name = ProfileIO::trim(name->text());
            if (!valid_name(incoming->named.name)) return hint->set_text(tr("Enter a valid name of 1–80 bytes."));
            for (const auto &row : source->catalog) if (row.name == incoming->named.name)
                return hint->set_text(tr("Name in use. Enter another name or review a merge below."));
        }
        for (auto i : selected) {
            if (i == source->session->active) {
                incoming->active = incoming->files.size();
                incoming->view = source->session->view;
            }
            incoming->files.push_back(source->session->files[i]);
        }
        close();
        viewer.preview_trash_merge(source->archived, std::move(incoming));
    }
};

void ImageViewerWindow::inspect_trash(const NamedList &row) try {
    if (refresh_blocked() || profile_busy_ || !worker_available()) return;
    if (pending_profile_) return resolve_profile(false);
    auto task = std::make_shared<ProfileTask>();
    task->operation = Library::Browse;
    task->archived = row;
    task->ticket = worker_ticket();
    auto states = std::make_shared<std::vector<Entry::State>>();
    dispatch([task, states] {
        if (int error = task->run()) return error;
        auto &rows = task->catalog;
        rows.erase(std::remove_if(rows.begin(), rows.end(), [](const NamedList &r) { return !r.count; }), rows.end());
        for (const auto &file : task->session->files) {
            Snapshot named;
            states->push_back(file.audit(named));
        }
        return 0;
    }, [this, task, states](int error) {
        profile_busy_ = false;
        update();
        if (!session_current(task->ticket) || refresh_blocked()) return;
        if (error) return (void)fail(tr("Trash"), error == EINVAL ? tr("Damaged collection or edit history") :
                                    error == EEXIST ? tr("Archive changed; reopen Trash") : viewer_error(error));
        library_window_ = std::make_shared<TrashSelection>(*this, task, std::move(*states));
        library_window_->show();
    });
    profile_busy_ = true;
    update();
} catch (const std::bad_alloc &) { fail(tr("Trash"), tr("Not enough memory to inspect collection")); }
