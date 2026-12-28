#pragma once

// A review owns its snapshots. Neither the live basket nor a list index in the
// underlying picker is a stable reference while the worker is running.
struct PickerCollectionMerge : Widget {
    using Documents = CollectionEdit::Documents;
    struct Row {
        std::string path;
        int base{-1}, local{-1}, disk{-1};
        bool included{};
    };
    CollectionEdit edit;
    bool organizing{}, previewed{};
    bool report{}, format_chosen{}, expand{};
    std::shared_ptr<Button> format{std::make_shared<Button>()};
    std::shared_ptr<Button> folders{std::make_shared<Button>()};
    std::vector<std::string> names;
    std::vector<Row> rows;
    std::string summary, diagnostics, message;
    std::shared_ptr<ListBox> list{std::make_shared<ListBox>()};
    std::shared_ptr<TextBox> name{std::make_shared<TextBox>()};
    std::shared_ptr<TextBox> output{std::make_shared<TextBox>()};
    std::shared_ptr<TextBox> source_file{std::make_shared<TextBox>()}, relative_to{std::make_shared<TextBox>()},
                             old_folder{std::make_shared<TextBox>()}, new_folder{std::make_shared<TextBox>()};
    std::shared_ptr<Button> toggle{std::make_shared<Button>(picker_text("Include / exclude"))};
    std::shared_ptr<Button> up{std::make_shared<Button>(picker_text("Move up"))};
    std::shared_ptr<Button> down{std::make_shared<Button>(picker_text("Move down"))};
    std::shared_ptr<Button> copy{std::make_shared<Button>(picker_text("Save local as"))};
    std::shared_ptr<Button> cancel{std::make_shared<Button>(picker_text("Cancel"))};
    std::shared_ptr<Button> accept{std::make_shared<Button>(picker_text("Accept disk"))};
    std::shared_ptr<Button> remove{std::make_shared<Button>(picker_text("Delete set"))};
    std::shared_ptr<Button> merge{std::make_shared<Button>()};

    PickerCollectionMerge() : Widget("PickerCollectionMerge") {
        add_child(list);
        add_child(format);
        add_child(folders);
        folders->set_visible(false);
        folders->on_click.connect([this] {
            expand = !expand;
            set_format(report);
        });
        format->set_visible(false);
        format->on_click.connect([this] {
            format_chosen = true;
            set_format(!report);
        });
        source_file->on_text_changed.connect([this](const std::string &file) {
            if (!format_chosen) set_format(PickerCollectionImport::positions(file));
        });
        add_child(name);
        add_child(output);
        output->set_visible(false);
        output->set_placeholder(picker_text("New absolute .positions0 filename"));
        for (auto &field : {source_file, relative_to, old_folder, new_folder}) {
            add_child(field);
            field->set_visible(false);
        }
        source_file->set_placeholder(picker_text("Absolute path to .files0 or .positions0"));
        relative_to->set_placeholder(picker_text("Relative paths: default to the list's folder"));
        old_folder->set_placeholder(picker_text("Old folder (optional)"));
        new_folder->set_placeholder(picker_text("New folder (optional)"));
        name->set_placeholder(picker_text("New name for the local set"));
        for (auto &button : {toggle, up, down, copy, cancel, accept, remove, merge}) add_child(button);
        toggle->on_click.connect([this] { flip(); });
        list->on_activated.connect([this](int) { flip(); });
        list->on_selected.connect([this](int) { if (previewed && positions()) update(); });
        up->on_click.connect([this] { move_row(-1); });
        down->on_click.connect([this] { move_row(1); });
        set_visible(false);
    }

    const CollectedDocument *candidate(const Row &row) const {
        if (row.local >= 0 && edit.local_valid[row.local]) return &edit.documents[row.local];
        if (row.disk >= 0 && edit.disk_valid[row.disk]) return &edit.disk[row.disk];
        return nullptr;
    }

    bool importing() const { return organizing && edit.operation == CollectionEdit::Import; }

    bool positions() const { return importing() && edit.import.report; }

    CollectionEdit::Input *hit_row() {
        int index = list->selected();
        if (!previewed || !positions() || index < 0 || size_t(index) >= edit.inputs.size()) return nullptr;
        auto &row = edit.inputs[index];
        return row.hit_indices.empty() ? nullptr : &row;
    }

    void move_hit(int step) {
        auto row = hit_row();
        if (!row || !list->is_enabled()) return;
        auto count = row->hit_indices.size();
        row->cursor = (row->cursor + count + step) % count;
        update();
    }

    std::string hit_context() {
        using Hit = PickerCollectionImport::Hit;
        auto row = hit_row();
        if (!row) return {};
        auto &hit = edit.import.reviewed_hits[row->hit_indices[row->cursor]];
        std::string label = hit.included ? "[+] " : "[-] ";
        label += std::to_string(row->cursor + 1) + "/" + std::to_string(row->hit_indices.size()) + " · " +
                 hit.line.substr(hit.line.find_first_not_of('0')) + ":" + hit.column.substr(hit.column.find_first_not_of('0')) +
                 "  " + hit.description() + "  ";
        if (hit.review) label += picker_text("Encoding conflict: ");
        switch (hit.state) {
        case Hit::Current: return label + hit.context;
        case Hit::Stale: return label + picker_text("Document revision differs from the report.");
        case Hit::InvalidText: return label + picker_text("Invalid text or conflicting encoding.");
        case Hit::Outside: return label + picker_text("Position outside the document.");
        case Hit::Limit: return label + picker_text("Read limit: 4 MiB per document, 64 MiB per report.");
        default: return label + picker_text("Missing or unreadable · ");
        }
    }

    void set_format(bool positions) {
        report = positions;
        format->set_text(positions ? picker_text("Format: positions0") : picker_text("Format: files0"));
        folders->set_text(expand ? picker_text("Folders: recursive") : picker_text("Folders: skip"));
        arrange(bounds());
    }

    void organize(const PickerCollections &sets, const std::string &source, const std::string &file = {}) {
        organizing = true;
        list->set_enabled(true);
        edit = {};
        edit.expected_revision = sets.revision;
        edit.expected_version = sets.version;
        if (file.empty()) edit.sources.push_back(source);
        else {
            edit.operation = CollectionEdit::Import;
            format_chosen = false;
            expand = false;
            set_format(PickerCollectionImport::positions(file));
            source_file->set_text(file);
            output->set_text(join_path(parent_dir(file), "selected.positions0"));
            for (auto &field : {relative_to, old_folder, new_folder}) field->set_text({});
        }
        names.clear();
        for (const auto &item : sets.sets) names.push_back(item.first);
        name->set_text({});
        name->set_placeholder(picker_text("Destination: type a new name or choose a saved set"));
        set_visible(true);
        arrange(bounds());
        if (auto *win = window()) win->set_focus_scope(this);
        choose_sources(importing() ? -1 : int(std::find(names.begin(), names.end(), source) - names.begin()));
        if (importing()) source_file->set_focus();
        else list->set_focus();
    }

    void repair_folder() {
        int i = list->selected();
        if (!previewed || i < 0 || size_t(i) >= edit.inputs.size()) return;
        if (!edit.inputs[i].set.empty()) {
            message = picker_text("Select an imported file, not a target entry.");
            update();
            return;
        }
        old_folder->set_text(parent_dir(edit.inputs[i].original));
        new_folder->set_text({});
        choose_sources(-1);
        new_folder->set_focus();
    }

    void choose_sources(int focus) {
        previewed = false;
        std::vector<ListEntry> entries;
        for (const auto &key : names) {
            auto pos = std::find(edit.sources.begin(), edit.sources.end(), key);
            auto prefix = pos == edit.sources.end() ? "[ ] " : "[" + std::to_string(pos - edit.sources.begin() + 1) + "] ";
            entries.push_back({importing() ? key : prefix + key, {}, ":folder"});
        }
        list->set_entries(std::move(entries), true);
        list->set_selected(focus);
        summary = picker_text("Mark sources in order. Merge keeps originals. Move takes one source.");
        message = picker_text("Select a destination and click Use as target, or type a new name below.");
        toggle->set_text(picker_text("Toggle source"));
        copy->set_text(picker_text("Use as target"));
        accept->set_text(picker_text("Preview move"));
        merge->set_text(picker_text("Preview merge"));
        for (auto &button : {up, down, remove}) button->set_visible(false);
        for (auto &button : {copy, accept, merge, toggle}) {
            button->set_visible(true);
            button->set_enabled(true);
        }
        name->set_enabled(true);
        if (importing()) {
            summary = picker_text("Relative paths use the base folder. Remap an old folder to a new one below.");
            message = picker_text("Leave the name blank to add to the working list, or choose a new or existing set.");
            toggle->set_visible(false);
            accept->set_visible(false);
            merge->set_text(picker_text("Preview import"));
        }
        arrange(bounds());
        update();
    }

    std::unique_ptr<CollectionEdit> request(CollectionEdit::Operation op) {
        auto job = std::make_unique<CollectionEdit>();
        job->expected_revision = edit.expected_revision;
        job->expected_version = edit.expected_version;
        job->sources = edit.sources;
        job->name = ProfileIO::trim(name->text());
        job->preview = !previewed;
        if (importing()) {
            job->operation = CollectionEdit::Import;
            job->import = previewed ? edit.import : PickerCollectionImport{source_file->text(), relative_to->text(),
                                                                          old_folder->text(), new_folder->text()};
            if (!previewed) {
                job->import.report = report;
                job->import.expand = !report && expand;
            }
        }
        if (previewed) {
            if (op == CollectionEdit::Import && positions()) {
                job->output = output->text();
                if (job->output.empty()) {
                    message = picker_text("Choose a new absolute .positions0 filename.");
                    output->set_focus();
                    update();
                    return {};
                }
            } else if (!edit.error.empty()) return {};
            job->operation = edit.operation;
            job->inputs = edit.inputs;
            job->working_base = edit.working_base;
            job->unavailable_targets = edit.unavailable_targets;
            job->name = edit.name;
            return job;
        }
        if (!importing()) job->operation = op;
        auto &sources = job->sources;
        sources.erase(std::remove(sources.begin(), sources.end(), job->name), sources.end());
        if (!job->working() && !PickerCollections::valid_text(job->name, 64)) message = picker_text("Enter a destination (1–64 UTF-8 bytes).");
        else if (!importing() && (sources.empty() || (op == CollectionEdit::Move && sources.size() != 1)))
            message = picker_text("Choose a different destination and mark one source for a move.");
        else return job;
        update();
        return {};
    }

    void show_plan(int focus) {
        previewed = true;
        edit.plan();
        bool moving = edit.operation == CollectionEdit::Move;
        std::vector<ListEntry> entries;
        for (const auto &r : edit.inputs) {
            std::string label = r.included ? (!edit.working() && r.set == edit.name ? picker_text("Target") : moving ? picker_text("Move") : picker_text("Copy")) :
                                moving ? picker_text("Keep") : picker_text("Skip");
            if (r.position) label += " #" + std::to_string(r.position);
            std::string detail;
            if (r.conflict) detail = picker_text("Revision conflict · ");
            if (r.duplicate) detail = picker_text("Duplicate · ");
            if (r.collision) detail += picker_text("Remap collision · ");
            if (importing() && !positions() && r.set.empty()) {
                if (r.issue) detail += picker_error(r.issue) + " · ";
                else detail += r.discovered ? picker_text("From folder · ") : picker_text("Direct · ");
            } else if (r.issue && r.hit_indices.empty()) detail += r.issue == EAGAIN ? picker_text("Changed · ") : picker_text("Missing or unreadable · ");
            if (!r.locations.empty()) detail += r.locations + " · ";
            if (!r.original.empty() && r.original != r.doc.path)
                detail += picker_text("From ") + PickerCollectionExport::display(r.original);
            else detail += r.set.empty() ? (positions() ? (edit.import.versioned ? "SZPOS1" : "positions0") : "files0") : r.set;
            entries.push_back({"[" + label + "] " + PickerCollectionExport::display(r.doc.path), detail, ":file"});
        }
        // Diagnostics are not selectable documents and never enter the job.
        for (const auto &reason : edit.import.invalid)
            entries.push_back({reason, picker_text("Skip"), ":file"});
        for (const auto &skip : edit.import.skipped)
            entries.push_back({"[" + std::string(picker_text("Skip")) + "] " + PickerCollectionExport::display(skip.path),
                               picker_text(skip.reason), ":file"});
        list->set_entries(std::move(entries), true);
        list->set_selected(focus);
        summary = std::to_string(edit.documents.size()) + picker_text(" in target · ") + std::to_string(edit.duplicates) +
            picker_text(" duplicates · ") + std::to_string(edit.unavailable) + picker_text(" unavailable · ") +
            std::to_string(edit.conflicts) + picker_text(" conflicts");
        message = !edit.error.empty() ? edit.error : !moving ? picker_text("Source sets stay unchanged. Original approvals are preserved.") :
            edit.base.empty() ? picker_text("All entries moved: the empty source set will be deleted.") :
            std::to_string(edit.base.size()) + picker_text(" remain in the source. Original approvals are preserved.");
        name->set_enabled(false);
        toggle->set_visible(true);
        toggle->set_text(moving ? picker_text("Move / keep") : picker_text("Include / skip"));
        copy->set_visible(false);
        accept->set_visible(false);
        remove->set_visible(true);
        remove->set_enabled(true);
        remove->set_text(picker_text("Back"));
        merge->set_text(moving ? picker_text("Apply move") : picker_text("Apply merge"));
        if (importing()) {
            accept->set_visible(true);
            accept->set_enabled(true);
            accept->set_text(picker_text("Repair folder…"));
            merge->set_text(edit.result.sets.count(edit.name) ? picker_text("Apply merge") : picker_text("Create set"));
            if (edit.working()) merge->set_text(picker_text("Add to list"));
            if (edit.error.empty()) message = picker_text("Unavailable imports are skipped. Select a file to remap its folder.");
            if (positions()) {
                toggle->set_text(picker_text("Include / skip hit"));
                up->set_text(picker_text("Previous hit"));
                down->set_text(picker_text("Next hit"));
                for (auto &button : {up, down}) {
                    button->set_visible(true);
                    button->set_enabled(true);
                }
                summary = picker_text("Hits: ") + std::to_string(edit.selected_hits) + "/" + std::to_string(edit.import.hit_count) + " · " +
                    picker_text("Unique documents: ") + std::to_string(edit.import.unique_count) + " · " +
                    std::to_string(edit.selected) + picker_text(" selected · ") +
                    picker_text("Remapped: ") + std::to_string(edit.import.remapped);
                auto invalid = edit.import.invalid.size() + std::count_if(edit.import.reviewed_hits.begin(),
                    edit.import.reviewed_hits.end(), [](const auto &hit) { return hit.state != PickerCollectionImport::Hit::Current; });
                diagnostics = picker_text("Invalid: ") + std::to_string(invalid) + " · " +
                    std::to_string(edit.unavailable) + picker_text(" unavailable · ") +
                    std::to_string(edit.duplicates) + picker_text(" duplicates · ") +
                    std::to_string(edit.conflicts) + picker_text(" conflicts") + " · " +
                    picker_text("Remap collisions: ") + std::to_string(edit.import.collisions);
                copy->set_visible(true);
                copy->set_enabled(edit.selected != 0);
                copy->set_text(picker_text("Export positions"));
                if (edit.error.empty()) message = picker_text("Sets keep repeated hits. Export keeps selected hits in report order.");
                if (std::any_of(edit.import.reviewed_hits.begin(), edit.import.reviewed_hits.end(),
                    [](const auto &hit) { return hit.review; }) && (edit.error.empty() || !edit.selected))
                    message = picker_text("Select one encoding per document.");
                if (edit.import.collisions && (edit.error.empty() || !edit.selected))
                    message = picker_text("Remap collisions are skipped by default. Include only if both paths mean the same document.");
            } else {
                copy->set_visible(true);
                copy->set_text(picker_text("Clear selection"));
                copy->set_enabled(edit.selected != 0);
                diagnostics = picker_text("Direct: ") + std::to_string(edit.import.direct) + " · " +
                    picker_text("From folders: ") + std::to_string(edit.import.discovered) +
                    picker_text(" · Skipped: ") + std::to_string(edit.import.skipped.size()) + " · " +
                    std::to_string(edit.selected) + picker_text(" selected · ") +
                    std::to_string(edit.import.folders.size()) + picker_text(" folders scanned");
            }
        }
        merge->set_enabled(edit.error.empty());
        arrange(bounds());
        update();
    }

    void present(CollectionEdit &&conflict) {
        organizing = previewed = false;
        up->set_text(picker_text("Move up"));
        down->set_text(picker_text("Move down"));
        list->set_enabled(true);
        for (auto &button : {up, down, toggle, accept}) button->set_enabled(true);
        for (auto &button : {up, down, remove, copy, accept, toggle}) button->set_visible(true);
        name->set_enabled(true);
        name->set_placeholder(picker_text("New name for the local set"));
        toggle->set_text(picker_text("Include / exclude"));
        copy->set_text(picker_text("Save local as"));
        accept->set_text(picker_text("Accept disk"));
        remove->set_text(picker_text("Delete set"));
        edit = std::move(conflict);
        rows.clear();
        std::map<std::string, size_t> index;
        auto add = [&](const Documents &docs, int Row::*field) {
            for (size_t i = 0; i < docs.size(); ++i) {
                auto pos = index.emplace(docs[i].path, rows.size());
                if (pos.second) rows.push_back({docs[i].path});
                rows[pos.first->second].*field = int(i);
            }
        };
        add(edit.documents, &Row::local);
        add(edit.disk, &Row::disk);
        add(edit.base, &Row::base);
        // Local order, then disk additions in disk order. A removal on either
        // side stays excluded by default, but can be explicitly reversed.
        for (auto &row : rows)
            row.included = candidate(row) && (row.base < 0 || (row.local >= 0 && row.disk >= 0));
        summary = picker_text("Base: ") + std::to_string(edit.base.size()) + picker_text("   ·   Local: ") +
            (edit.documents.empty() ? picker_text("delete") : std::to_string(edit.documents.size())) + picker_text("   ·   Disk: ") +
            (edit.disk.empty() ? picker_text("deleted") : std::to_string(edit.disk.size()));
        name->set_text({});
        set_visible(true);
        arrange(bounds());
        if (auto *win = window()) win->set_focus_scope(this);
        refresh(0);
        list->set_focus();
    }

    void refresh(int selected) {
        std::vector<ListEntry> entries;
        size_t count = 0;
        for (const auto &r : rows) {
            auto describe = [&](int i, const Documents &source, const std::vector<bool> &valid) {
                if (i < 0) return std::string("—");
                std::string info = "#" + std::to_string(i + 1);
                if (r.base < 0) info += picker_text(" new");
                else if (!CollectionEdit::same(edit.base[r.base], source[i])) info += picker_text(" changed");
                if (!valid[i]) info += picker_text(" stale");
                if (!source[i].positions.empty()) info += " · " + source[i].positions.front().encoding + " · " +
                    picker_text("Hits: ") + std::to_string(source[i].positions.size());
                return info;
            };
            std::string detail = picker_text("Base ") + (r.base < 0 ? std::string("—") : "#" + std::to_string(r.base + 1)) +
                picker_text("   ·   Local ") + describe(r.local, edit.documents, edit.local_valid) +
                picker_text("   ·   Disk ") + describe(r.disk, edit.disk, edit.disk_valid);
            auto prefix = r.included ? "[" + std::to_string(++count) + "] " :
                          candidate(r) ? "[ ] " : picker_text("[unavailable] ");
            entries.push_back({prefix + PickerCollectionExport::display(r.path), std::move(detail), ":file"});
        }
        list->set_entries(std::move(entries), true);
        list->set_selected(selected);
        merge->set_text(picker_text("Merge ") + std::to_string(count));
        merge->set_enabled(count && count <= FilePicker::collection_limit);
        remove->set_enabled(edit.operation == CollectionEdit::Delete && !edit.disk.empty());
        copy->set_enabled(!edit.documents.empty() &&
            std::find(edit.local_valid.begin(), edit.local_valid.end(), false) == edit.local_valid.end());
        message = count > FilePicker::collection_limit ? picker_text("Too many documents. Exclude entries before merging.") :
                  picker_text("Only current versions can be included. The working list stays unchanged.");
        update();
    }

    void flip() {
        int i = list->selected();
        if (organizing && i >= 0) {
            if (previewed) {
                if (size_t(i) >= edit.inputs.size()) return;
                auto &row = edit.inputs[i];
                if ((!edit.working() && row.set == edit.name) || (importing() && row.issue)) return;
                if (positions()) {
                    if (row.hit_indices.empty()) return;
                    auto &hits = edit.import.reviewed_hits;
                    auto &hit = hits[row.hit_indices[row.cursor]];
                    if (hit.state != PickerCollectionImport::Hit::Current) return;
                    if (!hit.included && std::any_of(row.hit_indices.begin(), row.hit_indices.end(), [&](size_t index) {
                        return hits[index].included && hits[index].encoding != hit.encoding;
                    })) {
                        message = picker_text("Select one encoding per document.");
                        update();
                        return;
                    }
                    hit.included = !hit.included;
                    row.included = std::any_of(row.hit_indices.begin(), row.hit_indices.end(),
                        [&](size_t index) { return hits[index].included; });
                } else row.included = !row.included;
                show_plan(i);
            } else {
                if (importing()) return name->set_text(names[i]);
                auto &sources = edit.sources;
                auto it = std::find(sources.begin(), sources.end(), names[i]);
                if (it == sources.end()) sources.push_back(names[i]);
                else sources.erase(it);
                choose_sources(i);
            }
            return;
        }
        if (i < 0 || !candidate(rows[i])) return;
        rows[i].included = !rows[i].included;
        refresh(i);
    }

    void set_waiting(bool waiting) {
        for (auto &button : {toggle, up, down, cancel, accept, format, folders}) button->set_enabled(!waiting);
        output->set_enabled(!waiting);
        name->set_enabled(!waiting);
        for (auto &field : {source_file, relative_to, old_folder, new_folder}) field->set_enabled(!waiting);
        list->set_enabled(!waiting);
        if (waiting) {
            for (auto &button : {merge, copy, remove}) button->set_enabled(false);
        } else if (!organizing) refresh(list->selected());
        else if (previewed) show_plan(list->selected());
        else choose_sources(list->selected());
    }

    void move_row(int step) {
        if (positions()) return move_hit(step);
        int i = list->selected();
        if (i < 0 || i + step < 0 || i + step >= int(rows.size())) return;
        std::swap(rows[i], rows[i + step]);
        refresh(i + step);
    }

    void arrange(Rect bounds) override {
        Widget::arrange(bounds);
        int gap = ui_px(12), h = ThemeManager::instance().control_height();
        int y = height() - gap - h, w = (width() - 5 * gap) / 4;
        int x = gap;
        for (auto &button : {cancel, accept, remove, merge}) {
            button->set_bounds({x, y, w, h});
            x += w + gap;
        }
        y -= gap + h;
        copy->set_bounds({x - gap - w, y, w, h});
        name->set_bounds({gap, y, 3 * w + 2 * gap, h});
        output->set_bounds(name->bounds());
        output->set_visible(previewed && positions());
        name->set_visible(!output->is_visible());
        y -= gap + h;
        toggle->set_bounds({gap, y, 2 * w + gap, h});
        up->set_bounds({3 * gap + 2 * w, y, w, h});
        down->set_bounds({4 * gap + 3 * w, y, w, h});
        int top = ui_px(124) + (previewed && importing() ? ui_px(26) : 0);
        if (previewed && positions()) top += ui_px(26);
        format->set_visible(importing() && !previewed);
        folders->set_visible(importing() && !previewed && !report);
        for (auto &field : {source_file, relative_to, old_folder, new_folder}) field->set_visible(importing() && !previewed);
        if (importing() && !previewed) {
            y += h + gap;
            int fw = std::max(w, ui_px(160));
            source_file->set_bounds({gap, top, width() - gap * 3 - fw, h});
            format->set_bounds({width() - gap - fw, top, fw, h});
            top += h + gap;
            relative_to->set_bounds({gap, top, width() - gap * 2 - (report ? 0 : fw + gap), h});
            folders->set_bounds({width() - gap - fw, top, fw, h});
            top += h + gap;
            int half = (width() - gap * 3) / 2;
            old_folder->set_bounds({gap, top, half, h});
            new_folder->set_bounds({2 * gap + half, top, half, h});
            top += h + gap;
        }
        list->set_bounds({gap, top, width() - gap * 2, std::max(0, y - gap - top)});
    }

    void on_paint(Painter &p) override {
        const auto &theme = current_theme();
        p.fill_rect({0, 0, width(), height()}, theme.surface());
        auto title = !organizing ? picker_text("Set conflict: ") + edit.name : !previewed ? (importing() ? picker_text("Import .files0 or .positions0") : picker_text("Merge or move saved documents")) :
            edit.working() ? picker_text("Add to list") : (edit.result.sets.count(edit.name) ? picker_text("Append to: ") : picker_text("New set: ")) + edit.name;
        p.draw_text({ui_px(12), ui_px(6), width() - ui_px(24), ui_px(36)}, title,
                    theme.title_font(), theme.text_primary());
        p.draw_text({ui_px(12), ui_px(42), width() - ui_px(24), ui_px(26)}, summary,
                    theme.default_font(), theme.text_primary());
        int y = ui_px(68);
        if (previewed && importing()) {
            p.draw_text({ui_px(12), y, width() - ui_px(24), ui_px(26)}, diagnostics,
                        theme.default_font(), theme.text_primary());
            y += ui_px(26);
            if (positions()) {
                p.draw_text({ui_px(12), y, width() - ui_px(24), ui_px(26)}, hit_context(),
                            theme.default_font(), theme.text_primary());
                y += ui_px(26);
            }
        }
        draw_message(p, {ui_px(12), y, width() - ui_px(24), ui_px(48)}, message,
                     theme.default_font(), theme.text_secondary(), 2);
    }
};
