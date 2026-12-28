#pragma once

// Included inside SzpontView after Worker and Audit. The profile executor owns
// the plan while reading/checking; the review window owns it between passes.
struct ImageViewerWindow::MergePlan {
    ProfileTask read;
    uint64_t generation{};
    std::shared_ptr<MergeLayout> before = std::make_shared<MergeLayout>();
    std::shared_ptr<MergeLayout> result;
    struct Row {
        Entry::State state;
        size_t first, match;
        bool keep;
        Message description;
    };
    std::vector<Row> rows;
    size_t changed{}, missing{}, repeats{}, variants{};
    std::set<size_t> unresolved;
    bool recovering() const { return read.archived.deletion != 0; }

    size_t split() const { return before->files->size(); }
    const Entry &entry(size_t i) const {
        return i < split() ? before->files->at(i) : read.session->files.at(i - split());
    }
    bool locked(size_t i) const {
        return rows[i].state != Entry::Valid || before->pending.count(i);
    }

    int inspect() {
        if (!recovering()) {
            if (int error = read.run()) return error;
        } else if (read.session->named.slot >= 0) {
            ProfileTask disk;
            disk.operation = Library::Open;
            disk.session->named = read.session->named;
            if (int error = disk.run()) return error;
            if (disk.session->damaged_edits) return EINVAL;
            before->files = std::make_shared<Files>(std::move(disk.session->files));
            before->active = disk.session->active;
            read.session->view = disk.session->view;
        } else {
            before->files = std::make_shared<Files>();
            before->active = read.session->active;
        }
        if (read.session->damaged_edits) return EINVAL;
        std::map<Audit::Identity, size_t> first;
        // Exact equality includes the undo/redo branch, not just the visible
        // frame. Use the full codec and a constant slot, never a CRC alone.
        std::map<std::pair<size_t, std::string>, size_t> seen;
        for (size_t i = 0; i < split() + read.session->files.size(); ++i) {
            const auto &file = entry(i);
            Snapshot named;
            auto state = file.audit(named);
            changed += state == Entry::Changed;
            missing += state == Entry::Missing;
            size_t group = i;
            size_t match = i;
            Message description = tr("Original");
            if (state == Entry::Valid) {
                group = first.emplace(Audit::key(named.token()), i).first->second;
                std::string key;
                if (file.edit) {
                    auto edit = *file.edit;
                    uint32_t slot = 0;
                    if (!edit.record(key, false, 0, slot, SessionEdit::full_limit)) return EINVAL;
                    auto &frame = edit.frames[edit.cursor];
                    description = Preset{edit.reference, frame}.description();
                    if (frame.crop) {
                        const auto &box = *frame.crop;
                        description += " · " + std::to_string(box.size.width) + "×" + std::to_string(box.size.height) +
                                       tr(" at ") + std::to_string(box.x) + "," + std::to_string(box.y);
                    }
                }
                match = seen.emplace(std::make_pair(group, std::move(key)), i).first->second;
                repeats += match != i;
                variants += match == i && group != i;
            } else description = state == Entry::Missing ? tr("Missing") : tr("Changed or replaced");
            if (recovering() && i >= split()) {
                if (state != Entry::Valid) return EAGAIN;
                if (group < split() && match == i) unresolved.insert(group);
            }
            rows.push_back({state, group, match, i < split() || (state == Entry::Valid && (recovering() || match == i)),
                            std::move(description)});
        }
        return 0;
    }

    int build() {
        // Reopen under the same slot/version guard. Do not merge a different
        // revision or reapprove a changed image after the user reviewed it.
        if (!recovering()) {
            ProfileTask verify;
            verify.operation = Library::Open;
            verify.session->named = read.session->named;
            if (int error = verify.run()) return error;
        } else if (!unresolved.empty()) return EINVAL;
        auto out = std::make_shared<Files>();
        result = std::make_shared<MergeLayout>();
        result->undo = before;
        result->dirty = true;
        const auto active = before->active;
        size_t target = active;
        if (!rows[active].keep) {
            target = 0;
            while (target < rows.size() && (!rows[target].keep || rows[target].first != rows[active].first)) ++target;
            if (target == rows.size() && recovering() && !split()) {
                target = 0;
                while (target < rows.size() && !rows[target].keep) ++target;
            }
            if (target == rows.size()) return EINVAL;
            if (recovering()) read.session->view = {};
        }
        for (size_t i = 0; i < rows.size(); ++i) {
            if (!rows[i].keep) continue;
            size_t pos = out->size();
            if (pos >= CollectionInput::max_records) return EFBIG;
            const auto &file = entry(i);
            Snapshot named;
            if (file.audit(named) != rows[i].state) return EAGAIN;
            if (rows[i].state != Entry::Valid) result->problems.insert(pos);
            if (i == target) result->active = result->cursor = pos;
            if (before->pending.count(i)) result->pending.insert(pos);
            if (before->exported.count(i)) result->exported.insert(pos);
            out->push_back(file);
        }
        // Exercise the real save limits, including absolute path expansion,
        // stat records and bounded individual edit histories, before swapping.
        Session check;
        check.active = result->active;
        std::string bytes;
        if (!check.encode(bytes, out.get())) return EFBIG;
        result->files = std::move(out);
        return 0;
    }
};

struct ImageViewerWindow::MergeWindow final : ViewerWindow {
    ImageViewerWindow &viewer;
    std::shared_ptr<MergePlan> plan;
    std::shared_ptr<ViewList> list = std::make_shared<ViewList>();
    std::shared_ptr<ViewLabel> hint = std::make_shared<ViewLabel>("");
    std::shared_ptr<ViewButton> apply = std::make_shared<ViewButton>(tr("Merge"));

    MergeWindow(ImageViewerWindow &owner, std::shared_ptr<MergePlan> data)
        : ViewerWindow(720, 472, tr("Merge · ") + data->read.session->named.name), viewer(owner), plan(std::move(data)) {
        set_app_id("szpontview");
        auto place = [this](std::shared_ptr<Widget> widget, int x, int y, int w, int h = 32) {
            place_control(widget, x, y, w, h);
        };
        auto button = [&](Message label, int x, int w, auto action) {
            auto control = std::make_shared<ViewButton>(label);
            control->on_click.connect(action);
            place(control, x, 428, w);
        };
        place(std::make_shared<ViewLabel>(std::to_string(plan->repeats) + tr(" repeats · ") + std::to_string(plan->variants) +
              tr(" other edits · ") + std::to_string(plan->changed) + tr(" changed · ") + std::to_string(plan->missing) + tr(" missing")), 12, 4, 696);
        place(list, 12, 40, 696, 302);
        if (plan->recovering()) apply->set_text(plan->split() ? tr("Update") : tr("Create"));
        place(std::make_shared<ViewLabel>(plan->recovering() ?
              tr("Resolve conflicts with Only this or Keep all. Saving keeps the complete Trash entry.") :
              tr("Only this / Keep all affect versions of one image. Unavailable and unsaved rows are locked.")), 12, 348, 696);
        place(hint, 12, 384, 696);
        list->on_activated.connect([this](int) { choose(Toggle); });
        button(tr("Keep / skip"), 12, 128, [this] { choose(Toggle); });
        button(tr("Only this"), 148, 120, [this] { choose(Only); });
        button(tr("Keep all"), 276, 120, [this] { choose(All); });
        place(apply, 476, 428, 112);
        apply->on_click.connect([this] {
            close();
            viewer.run_merge(plan, true);
        });
        button(tr("Cancel"), 596, 112, [this] { close(); });
        refresh(plan->split());
        set_focused_widget(list.get());
    }

    void on_key_down(KeyEvent &event) override {
        if (event.keysym() == XK_Escape) close();
    }

    enum Choice { Toggle, Only, All };
    void choose(Choice action) {
        int selected = list->selected();
        auto &rows = plan->rows;
        if (selected < 0 || size_t(selected) >= rows.size()) return;
        size_t index = selected;
        auto group = rows[index].first;
        if (action == Toggle && index < plan->split() && rows[index].keep)
            return hint->set_text(tr("To replace a current version, select the preferred version and click Only this."));
        bool group_kept = false;
        auto keep = [&](size_t i) {
            if (rows[i].first != group) return rows[i].keep;
            if (action == Toggle) return i == index ? !rows[i].keep : rows[i].keep;
            return action == All || i == index;
        };
        for (size_t i = 0; i < rows.size(); ++i) {
            if (keep(i) != rows[i].keep && plan->locked(i))
                return hint->set_text(tr("Locked version: save local edits or repair unavailable sources first."));
            if (rows[i].first == group && keep(i)) group_kept = true;
        }
        if (!group_kept && group < plan->split()) return hint->set_text(tr("Keep at least one version of each current image."));
        for (size_t i = 0; i < rows.size(); ++i) rows[i].keep = keep(i);
        if (action != Toggle) plan->unresolved.erase(group);
        refresh(index);
    }

    void refresh(size_t focus) {
        std::vector<ViewEntry> items;
        size_t count = 0, incoming = 0, bytes = Import::header;
        for (size_t i = 0; i < plan->rows.size(); ++i) {
            const auto &row = plan->rows[i];
            const auto &path = plan->entry(i).path;
            count += row.keep;
            if (row.keep) bytes += Import::per_file + path.size();
            incoming += row.keep && i >= plan->split();
            Message title = "#" + std::to_string(i + 1) + (i < plan->split() ? tr(" Current") : tr(" Incoming"));
            if (plan->unresolved.count(row.first)) title += tr(" · Conflict");
            if (i == plan->before->active) title += " ★";
            title += row.keep ? tr(" · Keep") : tr(" · Skip");
            if (row.match != i) title += tr(" · Repeat #") + std::to_string(row.match + 1);
            else if (row.first != i) title += tr(" · Other edit #") + std::to_string(row.first + 1);
            items.push_back({title + " · " + viewer.filename_only(path), row.description + " · " + path, {}});
        }
        list->set_entries(std::move(items));
        list->set_selected(int(focus));
        bool fits = count <= CollectionInput::max_records && bytes <= CollectionInput::max_bytes;
        apply->set_enabled(incoming && fits && plan->unresolved.empty());
        if (!plan->unresolved.empty()) return hint->set_text(tr("Resolve competing edits for #") +
            std::to_string(*plan->unresolved.begin() + 1) + tr(" first."));
        if (plan->recovering() && fits) return hint->set_text(std::to_string(incoming) + tr(" incoming · ") +
            std::to_string(count) + tr(" total → ") + plan->read.session->named.name);
        hint->set_text(std::to_string(incoming) + tr(" incoming · ") + std::to_string(count) +
                       (fits ? tr(" total · Use Collections → Save new to keep a separate copy.") : tr(" total · Limit: 4096 images / 512 KiB metadata.")));
    }
};

// Shared by selective Trash recovery and saved collection reconciliation.
// Decode only the original; validate the entire branch, including redo frames.
bool ImageViewerWindow::check_trash_source(const Entry &entry, uint64_t ticket, PngSize *decoded) {
    Worker::Job job;
    job.generation = ticket;
    job.document = std::make_shared<Document>();
    job.document->path = entry.path;
    job.document->collection = std::make_shared<Files>(1, entry);
    if (!worker_->decode(job)) return false;
    auto size = job.document->original.oriented_size();
    if (decoded) *decoded = size;
    History history;
    return size.valid() && (!entry.edit || entry.edit->restore(size, history));
}

void ImageViewerWindow::preview_trash_merge(const NamedList &archive, std::shared_ptr<Session> incoming) try {
    auto plan = std::make_shared<MergePlan>();
    plan->read.archived = archive;
    plan->read.session = std::move(incoming);
    plan->read.ticket = worker_ticket();
    plan->read.revision = worker_revision();
    plan->generation = profile_generation_;
    run_merge(plan, false);
} catch (const std::bad_alloc &) { fail(tr("Trash"), tr("Not enough memory for preview")); }

void ImageViewerWindow::preview_merge(const NamedList &row) try {
    stop_slides();
    if (!current_ || !current_->collection || !worker_available()) return;
    if (draft_.deferred) return (void)fail(tr("Merge"), tr("Resolve deferred recovery edits first"));
    auto plan = std::make_shared<MergePlan>();
    plan->read.operation = Library::Open;
    plan->read.session->named = row;
    plan->read.ticket = worker_ticket();
    plan->read.revision = worker_revision();
    plan->generation = profile_generation_;
    auto &before = *plan->before;
    before.files = current_->collection;
    before.active = current_->position;
    before.cursor = collection_cursor_;
    before.pending = draft_.pending;
    before.exported = draft_.exported;
    before.problems = problems_;
    before.dirty = collection_dirty_;
    run_merge(plan, false);
} catch (const std::bad_alloc &) { fail(tr("Merge"), tr("Not enough memory for preview")); }

void ImageViewerWindow::run_merge(std::shared_ptr<MergePlan> plan, bool apply) try {
    auto current = [this, plan] {
        return session_current(plan->read.ticket) && worker_revision() == plan->read.revision &&
               profile_generation_ == plan->generation && (plan->recovering() || (current_ && current_->collection == plan->before->files)) &&
               !refresh_blocked() && !pending_sync_ && !pending_profile_ && !profile_busy_;
    };
    if (!current()) return (void)fail(tr("Merge"), tr("View changed or busy; reopen Collections"));
    dispatch([plan, apply] { return apply ? plan->build() : plan->inspect(); },
        [this, current, plan, apply](int error) {
            profile_busy_ = false;
            update();
            if (!current()) return (void)fail(tr("Merge"), tr("View changed; review collections again"));
            if (error) return (void)fail(tr("Merge"), error == EFBIG ? tr("Result exceeds saved collection limits or cannot be encoded") :
                error == EEXIST || error == EAGAIN ? tr("Collection or source changed; review again") :
                error == EINVAL ? tr("Damaged collection or edit history") : viewer_error(error));
            if (apply && plan->recovering()) {
                auto task = std::make_shared<ProfileTask>();
                task->operation = plan->split() ? Library::Update : Library::Create;
                task->action = ProfileTask::Action::Save;
                task->ticket = plan->read.ticket;
                task->revision = plan->read.revision;
                task->archived = plan->read.archived;
                task->session = plan->read.session;
                task->session->files = *plan->result->files;
                task->session->active = plan->result->active;
                task->session->skipped = plan->result->problems;
                task->repair = true;
                return submit_profile(task);
            }
            if (apply) return apply_layout(plan->result);
            library_window_ = std::make_shared<MergeWindow>(*this, plan);
            library_window_->show();
        });
    profile_busy_ = true;
    status_.clear();
    update();
} catch (const std::bad_alloc &) { fail(tr("Merge"), tr("Not enough memory to merge")); }

bool ImageViewerWindow::can_undo_merge() const {
    return merge_undo_ && current_ && current_->collection && merged_files_.lock() == current_->collection;
}

void ImageViewerWindow::apply_layout(std::shared_ptr<MergeLayout> layout) {
    stop_slides();
    if (refresh_blocked() || profile_busy_ || pending_sync_ || pending_profile_ || !worker_available())
        return (void)fail(tr("Merge"), tr("View busy; reopen Collections"));
    const auto &target = layout->files->at(layout->active);
    const auto &active = current_->collection->at(current_->position);
    // Changing the selected edit (or undoing after navigation) must render
    // successfully before publishing any of the new slot indices.
    if (target.path != active.path || target.edit != active.edit || !displayed_.matches_token(target.version)) {
        if (start_open(target.path, layout->files, layout->active, OpenMode::Merge, 0, 0, {}, nullptr, true))
            loading_->layout = std::move(layout);
        return;
    }
    current_->collection = layout->files;
    current_->position = layout->active;
    finish_layout(*layout);
    checkpoint_collection();
    if (!layout->retire_png.empty()) retire_png(layout->retire_png);
    update_title();
    layout_strip(true);
}

void ImageViewerWindow::finish_layout(MergeLayout &layout) {
    merge_undo_ = std::move(layout.undo);
    merged_files_ = current_->collection;
    collection_cursor_ = layout.cursor;
    collection_dirty_ = layout.dirty;
    draft_.pending.swap(layout.pending);
    draft_.exported.swap(layout.exported);
    problems_.swap(layout.problems);
    ++edit_generation_;
    ++profile_generation_;
    ++worker_->generation;
    drop_watch();
    invalidate_strip();
    full_audit_ = deferred_sync_ = true;
    status_.clear();
    notice_ = layout.notice ? layout.notice : merge_undo_ ? tr("Merged · Collections → Save new or Undo merge") : tr("Merge undone");
    update();
}
