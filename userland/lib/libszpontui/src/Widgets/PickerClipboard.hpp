#pragma once

struct PickerClipboard : Widget {
    Window_X11 owner{};
    std::vector<CollectedDocument> documents;
    std::string message;
    bool multiple{}, dropped{}, copying{};
    std::shared_ptr<ListBox> list{std::make_shared<ListBox>()};
    std::shared_ptr<Button> cancel{std::make_shared<Button>(picker_text("Cancel"))};
    std::shared_ptr<Button> use{std::make_shared<Button>(picker_text("Open"))};

    PickerClipboard() : Widget("PickerClipboard") {
        add_child(list);
        add_child(cancel);
        add_child(use);
        list->on_selected.connect([this](int) { enable_choice(); });
        set_visible(false);
    }

    void enable_choice() {
        use->set_enabled(!documents.empty() && (multiple || size_t(list->selected()) < documents.size()));
    }

    void display(std::string text, std::vector<ListEntry> skipped = {}) {
        message = std::move(text);
        std::vector<ListEntry> rows;
        // Copy reviews act on all verified documents, so show problems first.
        // Paste keeps document indices aligned with the selectable rows.
        bool partial = !skipped.empty();
        if (copying) rows.swap(skipped);
        for (const auto &doc : documents)
            rows.push_back({doc.path.substr(doc.path.rfind('/') + 1), parent_dir(doc.path), ":file"});
        for (auto &row : skipped) rows.push_back(std::move(row));
        list->set_entries(std::move(rows));
        if (copying) {
            use->set_text(partial ? (picker_polish() ? "Kopiuj dostępne" : "Copy available") :
                                    (picker_polish() ? "Kopiuj" : "Copy"));
        } else use->set_text(multiple ? picker_text("Add ") + std::to_string(documents.size()) + picker_text(" to list") : picker_text("Open"));
        enable_choice();
        list->set_focus();
        update();
    }

    void arrange(Rect bounds) override {
        Widget::arrange(bounds);
        int gap = ui_px(12), h = ThemeManager::instance().control_height(), w = ui_px(148);
        int y = height() - gap - h;
        list->set_bounds({gap, ui_px(80), width() - 2 * gap, y - gap - ui_px(80)});
        cancel->set_bounds({width() - 2 * (gap + w), y, w, h});
        use->set_bounds({width() - gap - w, y, w, h});
    }

    void on_paint(Painter &p) override {
        const auto &theme = current_theme();
        p.fill_rect({0, 0, width(), height()}, theme.surface());
        Rect line{ui_px(12), ui_px(8), width() - ui_px(24), ui_px(30)};
        auto title = copying ? (picker_polish() ? "Kopiowanie plików do schowka" : "Copy files to clipboard") :
                     dropped ? picker_text("Review") : multiple ? picker_text("Clipboard documents") : picker_text("Choose one document");
        p.draw_text(line, title, theme.title_font(), theme.text_primary());
        line.y += line.height;
        p.draw_text(line, message, theme.caption_font(), theme.text_secondary());
    }
};
