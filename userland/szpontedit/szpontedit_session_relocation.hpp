#pragma once

#include "szpontedit_controls.hpp"

#include "szpontedit_document.hpp"
#include "szpontedit_file_list.hpp"

namespace SzpontEdit {

class RelocationPanel final : public SzpontUI::Widget {
public:
    RelocationPanel() : Widget("SessionRelocation") {
        add_child(from);
        add_child(to);
        add_child(list);
        for (auto button : {check, toggle, apply, back, use_folder, browse}) add_child(button);
        from->set_placeholder("Old base folder");
        to->set_placeholder("New base folder");
        to->on_text_changed.connect([this](const std::string &) { picked = {}; });
        use_folder->on_click.connect([this]() {
            if (closed) return;
            int i = list->selected();
            if (i < 0 || size_t(i) >= items.size()) return;
            const auto &path = items[i].original.path;
            auto end = path.rfind('/');
            from->set_text(path.substr(0, end ? end : 1));
            to->set_focus();
        });
        for (auto field : {from, to}) field->on_text_changed.connect([this](const std::string &) {
            invalidate_preview();
        });
        toggle->on_click.connect([this]() { mark(list->selected()); });
        list->on_activated.connect([this](int i) { mark(i); });
        set_visible(false);
    }

    void invalidate_preview() {
        ++serial;
        message.clear();
        check->set_enabled(true);
        check->set_text("Preview");
        for (auto &item : items) {
            item.preview.reset();
            item.rebound.reset();
            item.path.clear();
            item.status.clear();
            item.selected = item.moved = false;
        }
        refresh();
    }

    void publishing(bool busy) {
        saving = busy;
        for (auto button : {check, toggle, apply, back, use_folder, browse}) button->set_enabled(!busy);
        to->set_enabled(!busy);
        list->set_enabled(!busy);
        from->set_enabled(!busy && !live);
        use_folder->set_enabled(!busy && !live);
        if (busy) message = closed ? "Checking selected files and saving closed tabs…" : "Checking selected files and saving the session…";
        update();
    }

    void refresh() {
        std::vector<SzpontUI::ListEntry> rows;
        size_t count = 0;
        for (const auto &item : items) {
            if (item.selected) ++count;
            auto label = item.preview ? (item.selected ? "[x] " : "[ ] ") : "— ";
            auto name = display_path(item.original.path);
            rows.push_back({label + message_part(item.status) + "  " + name,
                            item.path.empty() ? "" : "→ " + display_path(item.path), ":file"});
        }
        list->set_entries(std::move(rows), true);
        toggle->set_enabled(std::any_of(items.begin(), items.end(), [](const auto &v) { return bool(v.preview); }));
        apply->set_text(msg_id(closed ? "Fix + open (" : live ? "Update tabs (" : "Open selected (") + std::to_string(count) + ")");
        apply->set_enabled(count != 0);
        update();
    }

    void arrange(SzpontUI::Rect bounds) override {
        using namespace SzpontUI;
        Widget::arrange(bounds);
        int gap = ui_px(8), row = ThemeManager::instance().control_height(), step = row + gap;
        int label = ui_px(108), w = (width() - 5 * gap) / 4;
        int action = ui_px(142), field = std::max(1, width() - label - 2 * gap - action);
        from->set_bounds({label, step, field, row});
        to->set_bounds({label, 2 * step, field, row});
        use_folder->set_bounds({width() - gap - action, step, action, row});
        browse->set_bounds({width() - gap - action, 2 * step, action, row});
        list->set_bounds({gap, 3 * step, width() - 2 * gap, std::max(1, height() - 4 * step - gap)});
        int x = gap;
        for (auto button : {check, toggle, apply, back}) {
            button->set_bounds({x, height() - step, w, row});
            x += w + gap;
        }
    }

    unsigned long serial{};
    bool saving{}, live{}, closed{};
    unsigned long observed_at{};
    std::string message;
    file_version_t picked{};
    std::shared_ptr<SzpontUI::FilePicker> picker;
    std::vector<Relocation> items;
    std::shared_ptr<EditorField> from{std::make_shared<EditorField>()}, to{std::make_shared<EditorField>()};
    std::shared_ptr<EditorList> list{std::make_shared<EditorList>()};
    std::shared_ptr<EditorButton> check{std::make_shared<EditorButton>("Preview")},
        use_folder{std::make_shared<EditorButton>("Use row folder")},
        browse{std::make_shared<EditorButton>("Browse…")},
        toggle{std::make_shared<EditorButton>("Toggle approval")},
        apply{std::make_shared<EditorButton>("Open selected")}, back{std::make_shared<EditorButton>("Later (Esc)")};

private:
    void mark(int i) {
        if (i < 0 || size_t(i) >= items.size() || !items[i].preview) return;
        items[i].selected = !items[i].selected;
        refresh();
        list->set_selected(i);
    }

    void on_paint(SzpontUI::Painter &painter) override {
        using namespace SzpontUI;
        auto &theme = current_theme();
        painter.fill_rect({0, 0, width(), height()}, theme.surface());
        auto label = [&](int y, const std::string &text) {
            painter.draw_text({ui_px(8), y, width() - ui_px(16), from->height()}, render(text),
                              theme.default_font(), theme.text_primary());
        };
        label(0, !message.empty() ? message : closed ? "Closed tabs — pick one file or preview folders. Toggle to approve changes or replacements." :
              live ? "Locate moved folder — only verified originals can update open tabs. Edits are kept." :
              "Repair session — only verified moves are preselected. Toggle to approve a replacement.");
        label(from->bounds().y, "Old folder");
        label(to->bounds().y, "New folder");
    }
};

} // namespace SzpontEdit
