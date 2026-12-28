#pragma once

// Included by Collection.cpp alongside the private catalog and session codecs.
struct ImageViewerWindow::Versions : ViewerWindow {
    struct Request {
        NamedList current, selected;
        std::vector<NamedList> rows;
        std::vector<ViewEntry> entries;
        std::shared_ptr<Session> saved;
        std::shared_ptr<const ProfileVersion> resume_base;
        unsigned unreadable{};
        Message summary;

        // Match occurrences, not just distinct paths. Repeated images may
        // have different positions, edit histories and active markers.
        void compare(const Session &live) {
            auto describe = [](const Session &session) {
                const auto &view = session.view;
                char zoom[32], pan[64];
                snprintf(zoom, sizeof zoom, "%.3g", double(view.zoom));
                snprintf(pan, sizeof pan, "%.4g, %.4g", view.pan_x, view.pan_y);
                return tr("Start #") + std::to_string(session.active + 1) + " · " +
                       (view.fit ? tr("Fit") : tr("Manual")) + tr(" · Zoom ") + zoom + tr(" · Pan ") + pan;
            };
            entries.push_back({tr("Version"), describe(*saved), {}});
            entries.push_back({tr("Current"), describe(live), {}});
            if (saved->damaged_edits || live.damaged_edits)
                entries.push_back({tr("Damaged edits ignored"), saved->damaged_edits ?
                    tr("Only intact version edits can be recovered.") : tr("Current collection contains damaged edits."), {}});
            std::map<std::string, std::vector<size_t>> positions;
            for (size_t i = live.files.size(); i; --i) positions[live.files[i - 1].path].push_back(i - 1);
            std::vector<bool> matched(live.files.size());
            size_t common = 0, moved = 0;
            for (size_t i = 0; i < saved->files.size(); ++i) {
                const auto &entry = saved->files[i];
                auto &indices = positions[entry.path];
                auto title = "#" + std::to_string(i + 1) + (saved->active == i ? tr(" · Start") : "");
                if (indices.empty()) title += tr(" · Only in version");
                else {
                    size_t j = indices.back();
                    indices.pop_back();
                    matched[j] = true;
                    ++common;
                    moved += j != i;
                    title += tr(" · Current #") + std::to_string(j + 1) + (live.active == j ? tr(" (start)") : "");
                    const auto &other = live.files[j];
                    if (entry.edit && !other.edit) title += tr(" · Edits only in version");
                    else if (!entry.edit && other.edit) title += tr(" · Edits only in current");
                    else if (entry.edit && (entry.edit->cursor != other.edit->cursor ||
                             !(entry.edit->reference == other.edit->reference) || entry.edit->frames != other.edit->frames))
                        title += tr(" · Edits changed");
                    if (!exact(entry.version, other.version) ||
                        (!entry.version.filesystem && !entry.pinned.matches(other.pinned)))
                        title += tr(" · Different revision");
                }
                if (entry.edit) title += " · " + std::to_string(entry.edit->frames.size()) + tr(" edit states");
                if (!saved->probe(i, entry.path)) {
                    saved->missing.insert(i);
                    title += tr(" · Missing");
                } else if (!saved->changes.empty() && saved->changes.back().index == i) title += tr(" · Review source");
                entries.push_back({title, entry.path, {}});
            }
            for (size_t j = 0; j < live.files.size(); ++j) {
                if (!matched[j]) entries.push_back({tr("Only in current #") + std::to_string(j + 1) +
                    (live.active == j ? tr(" · Start") : ""), live.files[j].path, {}});
            }
            summary = tr("Version only: ") + std::to_string(saved->files.size() - common) + tr(" · Current only: ") +
                std::to_string(live.files.size() - common) + tr(" · Different position: ") + std::to_string(moved);
            saved->inspected = true;
            saved->historical = true;
            saved->named.slot = temporary_selection;
        }

        int read(const Session &live) {
            CollectionJournal journal;
            if (int error = journal.recover(true)) return error;
            file_version_t token{};
            auto path = journal.root + "/" + (current.slot < 0 ? profile_name() : slot_name(current.slot)) + ".conf";
            if (szpont_lversion(path.c_str(), &token) || !exact(current.version, token)) return EEXIST;
            journal.history = true;
            for (int i = 0; i < history_slots; ++i) {
                if (selected.deletion && i != selected.slot) continue;
                CollectionJournal::File file(journal.bin(i));
                CollectionJournal::Archive item;
                auto state = file.open_locked(false);
                if (state == ProfileRead::Loaded)
                    state = file.snapshot([&](int fd, const std::string &) { return item.read(fd, i, true); });
                if (state == ProfileRead::Missing) continue;
                if (state != ProfileRead::Loaded) { ++unreadable; continue; }
                // A crash before intent publication can leave a synced copy
                // of the still-current revision. It is not a previous version.
                // Restoring from Trash can move a collection to another slot.
                // Follow the identity, but never cross the Resume boundary.
                if ((item.source < 0) != (current.slot < 0) || exact(item.version, current.version) ||
                    (item.lineage && item.lineage != live.lease)) continue;
                auto &row = item.row;
                std::string payload;
                auto snapshot = std::make_shared<Session>();
                if (!unwrap(item.bytes, row.name, payload) || row.name.empty() || !snapshot->decode(payload) ||
                    snapshot->files.empty()) { ++unreadable; continue; }
                if (!live.lease || (snapshot->lease ? snapshot->lease : item.lineage) != live.lease) continue;
                if (selected.deletion) {
                    if (!exact(selected.version, row.version) || selected.deletion != row.deletion) return EEXIST;
                    saved = std::move(snapshot);
                    return 0;
                }
                row.count = snapshot->files.size();
                row.position = snapshot->active;
                rows.push_back(std::move(row));
            }
            if (selected.deletion) return EEXIST;
            std::sort(rows.begin(), rows.end(), [](const auto &a, const auto &b) { return a.deletion > b.deletion; });
            for (const auto &row : rows) {
                time_t time = row.deleted_at;
                struct tm local{};
                char stamp[32]{};
                if (localtime_r(&time, &local)) strftime(stamp, sizeof stamp, "%Y-%m-%d %H:%M:%S", &local);
                entries.push_back({"#" + std::to_string(row.deletion) + " · " + stamp + " · " +
                    (current.slot < 0 ? tr("Resume list") : row.name),
                    std::to_string(row.count) + tr(" images · Start #") + std::to_string(row.position + 1), {}});
            }
            summary = rows.empty() ? tr("No previous versions for this collection.") :
                tr("Choose a version to compare with the current collection.");
            if (unreadable) summary += tr(" · Unreadable: ") + std::to_string(unreadable);
            return 0;
        }

        int load() {
            ProfileTask task;
            task.operation = current.slot < 0 ? Library::Legacy : Library::Open;
            task.resume = true;
            task.session->named = current;
            if (int error = task.run()) return error;
            if (current.slot < 0) {
                if (current.version.filesystem && !exact(current.version, task.candidate->token)) return EEXIST;
                if (task.session->files.empty()) {
                    summary = tr("No saved Resume list.");
                    return 0;
                }
                current.version = task.candidate->token;
                resume_base = task.candidate;
            }
            if (int error = read(*task.session)) return error;
            // Probe source files only after releasing the catalog lock.
            if (saved) compare(*task.session);
            return 0;
        }
    };

    static void show_for(ImageViewerWindow &viewer, const NamedList &current, NamedList selected = {}) try {
        viewer.stop_slides();
        if (viewer.refresh_blocked() || viewer.profile_busy_ || !viewer.worker_available()) return;
        if (viewer.pending_profile_) return viewer.resolve_profile(false);
        auto request = std::make_shared<Request>();
        request->current = current;
        request->selected = selected;
        auto ticket = viewer.worker_ticket(), revision = viewer.worker_revision();
        viewer.dispatch([request] { return request->load(); }, [&viewer, request, ticket, revision](int error) {
            viewer.profile_busy_ = false;
            viewer.update();
            if (!viewer.session_current(ticket) || revision != viewer.worker_revision() || viewer.refresh_blocked()) return;
            if (error) {
                viewer.fail(tr("Versions"), error == EEXIST ? tr("Collection or version changed; reopen Collections") :
                            tr("Cannot verify collection history"));
                return;
            }
            viewer.library_window_ = std::make_shared<Versions>(viewer, request);
            viewer.library_window_->show();
        });
        ++viewer.profile_generation_;
        viewer.profile_busy_ = true;
        viewer.update();
    } catch (const std::bad_alloc &) { viewer.fail(tr("Versions"), tr("Not enough memory to load history")); }

    ImageViewerWindow &viewer;
    std::shared_ptr<Request> data;
    std::shared_ptr<ViewList> list = std::make_shared<ViewList>();
    std::shared_ptr<ViewLabel> hint = std::make_shared<ViewLabel>("");
    std::shared_ptr<CollectionCopyName> name;

    Versions(ImageViewerWindow &owner, std::shared_ptr<Request> request)
        : ViewerWindow(640, 448, tr("Versions · ") +
                 (request->current.slot < 0 ? tr("Resume list") : request->current.name)), viewer(owner), data(request) {
        set_app_id("szpontview");
        auto place = [this](std::shared_ptr<Widget> widget, int x, int y, int width, int height = 32) {
            place_control(widget, x, y, width, height);
        };
        auto button = [&](Message title, int x, int width, auto action) {
            auto control = std::make_shared<ViewButton>(title);
            control->on_click.connect(action);
            place(control, x, 402, width);
        };
        list->set_entries(std::move(data->entries));
        place(list, 12, 12, 616, 300);
        hint->set_text(data->summary);
        place(hint, 12, 318, 616);
        button(tr("Close"), 530, 98, [this] { close(); });
        if (!data->saved) {
            place(std::make_shared<ViewLabel>(tr("The account keeps the last ") + std::to_string(history_slots) +
                  tr(" updates across all collections.")), 12, 356, 616);
            list->on_activated.connect([this](int) { select_version(); });
            if (!data->rows.empty()) list->set_selected(0);
            button(tr("Compare…"), 12, 150, [this] { select_version(); });
            button(tr("Collections"), 170, 150, [this] { close(); viewer.browse_collections(); });
        } else {
            place(std::make_shared<ViewLabel>("#" + std::to_string(data->selected.deletion) + tr(" · New name")), 12, 356, 180);
            name = std::make_shared<CollectionCopyName>(data->current.slot < 0 ? tr("Resume list") : data->current.name);
            place(name, 196, 356, 432);
            button(tr("Open copy"), 12, 116, [this] { apply(Library::Open); });
            button(tr("Restore as…"), 136, 130, [this] { apply(Library::Create); });
            button(tr("Restore…"), 274, 114, [this] { apply(Library::Update); });
            button(tr("Back"), 396, 100, [this] { close(); show_for(viewer, data->current); });
        }
        set_focused_widget(list.get());
    }

    void on_key_down(KeyEvent &event) override { if (event.keysym() == XK_Escape) close(); }

    void select_version() {
        int i = list->selected();
        if (i < 0 || size_t(i) >= data->rows.size()) return;
        close();
        show_for(viewer, data->current, data->rows[i]);
    }

    void apply(Library operation) {
        auto session = data->saved;
        if (operation == Library::Create) {
            auto target = ProfileIO::trim(name->text());
            if (!valid_name(target) || target == data->current.name)
                return hint->set_text(tr("Enter a different name of 1–80 bytes."));
            session->restore_target = NamedList{-1, target};
        } else if (operation == Library::Update) {
            session->restore_target = data->current;
            session->resume_target = data->resume_base;
        }
        close();
        session->ticket = viewer.worker_ticket();
        session->profile_generation = viewer.profile_generation_;
        session->edit_generation = viewer.edit_generation_;
        viewer.review_collection(session);
    }
};
