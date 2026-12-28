#pragma once

// The first `prefix` entries are a snapshot of the working list. The rest
// retain their saved approvals even when the user opts into a newer version.
struct PickerSetAppend : Widget {
    PickerCollections::Documents documents, proposed;
    std::vector<CollectionIssue> issues;
    std::vector<bool> included;
    size_t prefix{}, count{};
    int filter{};
    bool waiting{}, applying{};
    std::string name, summary, message;
    std::shared_ptr<ListBox> list{std::make_shared<ListBox>()};
    std::shared_ptr<Button> toggle{std::make_shared<Button>(picker_text("Include / skip"))};
    std::shared_ptr<Button> clear{std::make_shared<Button>(picker_text("Clear selection"))};
    std::shared_ptr<Button> cancel{std::make_shared<Button>(picker_text("Cancel"))};
    std::shared_ptr<Button> append{std::make_shared<Button>(picker_text("Append"))};

    PickerSetAppend() : Widget("PickerSetAppend") {
        add_child(list);
        for (auto &button : {toggle, clear, cancel, append}) add_child(button);
        append->set_style(ButtonStyle::Primary);
        toggle->on_click.connect([this] { flip(); });
        list->on_activated.connect([this](int) { flip(); });
        list->on_selected.connect([this](int) { update_toggle(); });
        clear->on_click.connect([this] {
            if (waiting) return;
            std::fill(included.begin(), included.end(), false);
            refresh(list->selected());
        });
        set_visible(false);
    }

    const DocumentVersion &version(size_t i) const {
        return issues[i].observed ? *issues[i].observed : documents[i].approved;
    }

    // A stale working entry reserves both its approved identity and the
    // object it now resolves to. Repairing it later must not create an alias.
    size_t duplicate(size_t i) const {
        for (size_t j = 0; j < prefix; ++j)
            if (documents[j].path == documents[i].path) return j;
        const auto &object = version(i).file.object;
        for (size_t j = 0; j < prefix; ++j)
            if (PickerIdentity::same(object, documents[j].approved.file.object) ||
                PickerIdentity::same(object, version(j).file.object)) return j;
        for (size_t j = prefix; j < i; ++j)
            if (documents[j].path == documents[i].path || PickerIdentity::same(object, version(j).file.object)) return j;
        return documents.size();
    }

    bool selectable(size_t i) const {
        if (i < prefix || i >= issues.size() || (issues[i].reason && !issues[i].observed)) return false;
        auto other = duplicate(i);
        return other >= prefix || (!issues[other].reason && !issues[i].reason && !documents[i].positions.empty() &&
            PickerCollectionImport::same_alias_revision(documents[other].approved.file, documents[i].approved.file));
    }

    void update_toggle() {
        size_t i = list->selected();
        bool enabled = !waiting && selectable(i);
        toggle->set_enabled(enabled);
        toggle->set_text(!enabled ? picker_text("Include / skip") : included[i] ? picker_text("Skip") :
                         issues[i].observed ? picker_text("Use current version") : picker_text("Include"));
    }

    void flip() {
        size_t i = list->selected();
        if (waiting || !selectable(i)) return;
        if (!included[i] && (issues[i].reason || documents[i].positions.empty())) {
            const auto &identity = version(i).file.object;
            for (size_t j = prefix; j < documents.size(); ++j)
                if (j != i && (documents[j].path == documents[i].path ||
                               PickerIdentity::same(identity, version(j).file.object))) included[j] = false;
        }
        included[i] = !included[i];
        refresh(int(i));
    }

    void checking(bool commit) {
        waiting = true;
        applying = commit;
        if (!commit) {
            issues.clear();
            included.assign(documents.size(), false);
            list->set_entries({});
            summary.clear();
        }
        message = commit ? picker_text("Rechecking selected versions…") : picker_text("Checking documents…");
        for (auto &button : {toggle, clear, append}) button->set_enabled(false);
        list->set_enabled(false);
        cancel->set_focus();
        update();
    }

    // Recheck against the exact proposal, including individually approved
    // replacements. Never silently commit a smaller subset after a race.
    bool receive(std::vector<CollectionIssue> checked, bool folders_changed) {
        waiting = false;
        auto previous = std::move(issues);
        issues = std::move(checked);
        bool valid = applying && !folders_changed;
        for (size_t i = prefix; i < documents.size(); ++i) {
            if (!applying) {
                included[i] = !issues[i].reason && selectable(i) &&
                    (duplicate(i) == documents.size() || !documents[i].positions.empty());
            } else if (included[i]) {
                const auto &expected = previous[i].observed ? *previous[i].observed : documents[i].approved;
                if (!selectable(i) || !expected.parent.same_revision(version(i).parent) ||
                    !expected.file.same_revision(version(i).file)) {
                    included[i] = false;
                    valid = false;
                }
            }
        }
        if (valid) return true;
        list->set_enabled(true);
        refresh(applying ? list->selected() : int(prefix));
        if (applying) message = picker_text("Selection changed on disk. Nothing added. Review the list again.");
        list->set_focus();
        return false;
    }

    void refresh(int focus) {
        std::vector<ListEntry> rows;
        size_t duplicates = 0, changed = 0, unavailable = 0, fresh = 0;
        count = 0;
        proposed.assign(documents.begin(), documents.begin() + prefix);
        std::string error;
        for (size_t i = 0; i < documents.size(); ++i) {
            const auto &doc = documents[i];
            std::string label, detail;
            if (i < prefix) {
                label = picker_text("Keep #") + std::to_string(i + 1);
                detail = picker_text("Current list");
            } else {
                auto other = duplicate(i);
                if (other < documents.size()) {
                    ++duplicates;
                    detail = documents[other].path == doc.path ? picker_text("Duplicate path") : picker_text("Same object");
                    detail += other < prefix ? picker_text(" · list #") + std::to_string(other + 1) :
                                               picker_text(" · set #") + std::to_string(other - prefix + 1);
                } else if (!issues[i].reason) {
                    ++fresh;
                    detail = picker_text("New");
                }
                if (issues[i].observed) ++changed;
                else if (issues[i].reason) ++unavailable;
                if (included[i]) {
                    ++count;
                    auto next = doc;
                    if (!next.approved.file.same_revision(version(i).file)) next.positions.clear();
                    next.approved = version(i);
                    auto before = proposed.size();
                    if (!CollectionEdit::combine(proposed, next, error)) label = picker_text("Encoding conflict: ") +
                        (next.positions.empty() ? "" : next.positions.front().encoding);
                    else label = before == proposed.size() ? picker_text("Apply merge") : "+ #" + std::to_string(proposed.size());
                } else label = selectable(i) ? " " : picker_text("Skip");
                if (!doc.positions.empty()) detail += " · " + doc.positions.front().encoding + " · " +
                    picker_text("Hits: ") + std::to_string(doc.positions.size());
            }
            if (issues[i].reason) {
                if (!detail.empty()) detail += " · ";
                detail += issues[i].reason;
                if (included[i]) detail += picker_text(" · use current version");
            }
            rows.push_back({"[" + label + "] " + PickerCollectionExport::display(doc.path), detail, ":file"});
        }
        list->set_entries(std::move(rows), true);
        list->set_selected(focus);
        update_toggle();
        size_t total = proposed.size();
        bool over = total > FilePicker::collection_limit;
        summary = std::to_string(total) + "/" + std::to_string(FilePicker::collection_limit) + picker_text(" in list · ") +
                  std::to_string(fresh) + picker_text(" new · ") + std::to_string(duplicates) + picker_text(" duplicates · ") +
                  std::to_string(changed) + picker_text(" changed · ") + std::to_string(unavailable) + picker_text(" unavailable");
        message = over ? picker_text("Limit exceeded. Exclude ") + std::to_string(total - FilePicker::collection_limit) + picker_text(" or more files.") :
                  picker_text("Choose changed versions individually. Only the working list will change.");
        clear->set_enabled(count > 0);
        append->set_text(picker_text("Append ") + std::to_string(count));
        if (!error.empty()) message = error;
        append->set_enabled(count && !over && error.empty());
        update();
    }

    void arrange(Rect bounds) override {
        Widget::arrange(bounds);
        int gap = ui_px(12), h = ThemeManager::instance().control_height();
        int y = height() - h - gap, w = (width() - 5 * gap) / 4, x = gap;
        for (auto &button : {toggle, clear, cancel, append}) {
            button->set_bounds({x, y, w, h});
            x += w + gap;
        }
        list->set_bounds({gap, ui_px(124), width() - 2 * gap, std::max(0, y - gap - ui_px(124))});
    }

    void on_paint(Painter &p) override {
        const auto &theme = current_theme();
        p.fill_rect({0, 0, width(), height()}, theme.surface());
        int x = ui_px(12), w = width() - 2 * x;
        p.draw_text({x, ui_px(6), w, ui_px(36)}, picker_text("Append from: ") + name, theme.title_font(), theme.text_primary());
        p.draw_text({x, ui_px(42), w, ui_px(26)}, summary, theme.default_font(), theme.text_primary());
        draw_message(p, {x, ui_px(68), w, ui_px(48)}, message, theme.default_font(), theme.text_secondary(), 2);
    }
};
