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
    std::vector<Row> rows;
    std::string summary, message;
    std::shared_ptr<ListBox> list{std::make_shared<ListBox>()};
    std::shared_ptr<TextBox> name{std::make_shared<TextBox>()};
    std::shared_ptr<Button> toggle{std::make_shared<Button>("Include / exclude")};
    std::shared_ptr<Button> up{std::make_shared<Button>("Move up")};
    std::shared_ptr<Button> down{std::make_shared<Button>("Move down")};
    std::shared_ptr<Button> copy{std::make_shared<Button>("Save local as")};
    std::shared_ptr<Button> cancel{std::make_shared<Button>("Cancel")};
    std::shared_ptr<Button> accept{std::make_shared<Button>("Accept disk")};
    std::shared_ptr<Button> remove{std::make_shared<Button>("Delete set")};
    std::shared_ptr<Button> merge{std::make_shared<Button>()};

    PickerCollectionMerge() : Widget("PickerCollectionMerge") {
        add_child(list);
        add_child(name);
        name->set_placeholder("New name for the local set");
        for (auto &button : {toggle, up, down, copy, cancel, accept, remove, merge}) add_child(button);
        toggle->on_click.connect([this] { flip(); });
        list->on_activated.connect([this](int) { flip(); });
        up->on_click.connect([this] { move_row(-1); });
        down->on_click.connect([this] { move_row(1); });
        set_visible(false);
    }

    const CollectedDocument *candidate(const Row &row) const {
        if (row.local >= 0 && edit.local_valid[row.local]) return &edit.documents[row.local];
        if (row.disk >= 0 && edit.disk_valid[row.disk]) return &edit.disk[row.disk];
        return nullptr;
    }

    void present(CollectionEdit &&conflict) {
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
        summary = "Base: " + std::to_string(edit.base.size()) + "   ·   Local: " +
            (edit.documents.empty() ? "delete" : std::to_string(edit.documents.size())) + "   ·   Disk: " +
            (edit.disk.empty() ? "deleted" : std::to_string(edit.disk.size()));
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
                if (r.base < 0) info += " new";
                else if (!CollectionEdit::same(edit.base[r.base], source[i])) info += " changed";
                if (!valid[i]) info += " stale";
                return info;
            };
            std::string detail = "Base " + (r.base < 0 ? std::string("—") : "#" + std::to_string(r.base + 1)) +
                "   ·   Local " + describe(r.local, edit.documents, edit.local_valid) +
                "   ·   Disk " + describe(r.disk, edit.disk, edit.disk_valid);
            auto prefix = r.included ? "[" + std::to_string(++count) + "] " :
                          candidate(r) ? "[ ] " : "[unavailable] ";
            entries.push_back({prefix + r.path, std::move(detail), ":file"});
        }
        list->set_entries(std::move(entries), true);
        list->set_selected(selected);
        merge->set_text("Merge " + std::to_string(count));
        merge->set_enabled(count && count <= FilePicker::collection_limit);
        remove->set_enabled(edit.operation == CollectionEdit::Delete && !edit.disk.empty());
        copy->set_enabled(!edit.documents.empty() &&
            std::find(edit.local_valid.begin(), edit.local_valid.end(), false) == edit.local_valid.end());
        message = count > FilePicker::collection_limit ? "Too many documents. Exclude entries before merging." :
                  "Only current versions can be included. The working list stays unchanged.";
        update();
    }

    void flip() {
        int i = list->selected();
        if (i < 0 || !candidate(rows[i])) return;
        rows[i].included = !rows[i].included;
        refresh(i);
    }

    void set_waiting(bool waiting) {
        for (auto &button : {toggle, up, down, cancel, accept}) button->set_enabled(!waiting);
        name->set_enabled(!waiting);
        list->set_enabled(!waiting);
        if (waiting) {
            for (auto &button : {merge, copy, remove}) button->set_enabled(false);
        } else refresh(list->selected());
    }

    void move_row(int step) {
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
        y -= gap + h;
        toggle->set_bounds({gap, y, 2 * w + gap, h});
        up->set_bounds({3 * gap + 2 * w, y, w, h});
        down->set_bounds({4 * gap + 3 * w, y, w, h});
        list->set_bounds({gap, ui_px(100), width() - gap * 2, y - gap - ui_px(100)});
    }

    void on_paint(Painter &p) override {
        const auto &theme = current_theme();
        p.fill_rect({0, 0, width(), height()}, theme.surface());
        p.draw_text({ui_px(12), ui_px(6), width() - ui_px(24), ui_px(36)}, "Set conflict: " + edit.name,
                    theme.title_font(), theme.text_primary());
        p.draw_text({ui_px(12), ui_px(42), width() - ui_px(24), ui_px(26)}, summary,
                    theme.default_font(), theme.text_primary());
        p.draw_text({ui_px(12), ui_px(68), width() - ui_px(24), ui_px(26)}, message,
                    theme.default_font(), theme.text_secondary());
    }
};
