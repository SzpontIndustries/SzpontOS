#pragma once

#include "szpontedit_document.hpp"
#include "szpontedit_locale.hpp"
#include "szpontedit_file_list.hpp"

namespace SzpontEdit {

class WorkspacePanel final : public SzpontUI::Widget {
public:
    using Action = WorkspaceTask::Action;
    using Button = SzpontUI::Button;
    using Control = std::shared_ptr<Button>;
    static Control button(const char *label) { return std::make_shared<Button>(std::string(tr(label))); }

    Control create = button("Save new"), rename = button("Rename"), refresh = button("Refresh"),
            overwrite = button("Update"), erase = button("Delete"), preview = button("Review…"),
            toggle = button("Toggle"), copy = button("Draft / disk"), locate = button("Locate…"),
            append = button("Append"), replace = button("Replace session"), back = button("Back (Esc)"),
            confirm = button("Confirm"), cancel = button("Cancel");
    std::shared_ptr<SzpontUI::TextBox> name{std::make_shared<SzpontUI::TextBox>()};
    std::shared_ptr<SzpontUI::ListBox> list{std::make_shared<SzpontUI::ListBox>()};
    std::shared_ptr<SzpontUI::FilePicker> picker;
    WorkspaceTask model;
    std::optional<Action> pending;
    std::string message;
    bool reviewing{}, busy{};

    WorkspacePanel() : Widget("Workspaces") {
        add_child(name);
        add_child(list);
        for (auto &b : controls()) add_child(b);
        name->set_placeholder(std::string(tr("Name for save or rename")));
        list->on_activated.connect([this](int i) {
            if (busy || pending) return;
            if (reviewing) mark(i, false);
            else preview->on_click();
        });
        toggle->on_click.connect([this]() { mark(list->selected(), false); });
        copy->on_click.connect([this]() { mark(list->selected(), true); });
        cancel->on_click.connect([this]() { pending.reset(); show(); });
        set_visible(false);
    }

    void show(std::string notice = {}) {
        message = std::move(notice);
        for (auto &b : controls()) b->set_visible(false);
        auto group = reviewing ? std::vector<Control>{toggle, copy, locate, append, replace, back} :
                                 std::vector<Control>{create, rename, refresh, overwrite, erase, preview, back};
        if (pending) group = {confirm, cancel};
        for (auto &b : group) { b->set_visible(true); b->set_enabled(!busy); }
        name->set_visible(!reviewing && !pending);
        name->set_enabled(!busy);
        list->set_enabled(!busy && !pending);
        arrange(bounds());
        update();
    }

    void render(int selected = 0, std::string notice = {}) {
        std::vector<SzpontUI::ListEntry> entries;
        if (reviewing) {
            for (auto &row : model.rows) {
                std::string label = row.selected ? "[x] " : "[ ] ";
                if (row.view.active) label += "★ ";
                if (row.conflict) label += "! ";
                label += tr(row.status);
                if (row.draft) {
                    label += " · ";
                    label += tr(row.copy ? "Detached draft" : row.disk_only ? "Disk only" : "Draft");
                    if (!row.disk_only) label += " · " + row.draft->format();
                }
                if (row.live && !row.copy) label += tr(" · Append keeps open tab");
                auto path = display_path(row.view.path);
                if (row.location) path = display_path(row.location->original.path) + " → " + path;
                entries.push_back({label, path + "  " + std::to_string(row.view.line + 1) + ":" +
                                   std::to_string(row.view.column + 1), ":file"});
            }
        } else for (auto &key : model.names) entries.push_back({key, {}, ":file"});
        if (entries.empty()) selected = -1;
        list->set_entries(std::move(entries));
        list->set_selected(selected);
        show(std::move(notice));
        if (selected < 0) name->set_focus();
        else list->set_focus();
    }

    void arrange(SzpontUI::Rect bounds) override {
        using namespace SzpontUI;
        Widget::arrange(bounds);
        int gap = ui_px(8), row = ThemeManager::instance().control_height(), step = row + gap;
        int y = step;
        if (name->is_visible()) {
            name->set_bounds({gap, y, width() - 2 * gap, row});
            y += step;
        }
        list->set_bounds({gap, y, width() - 2 * gap, std::max(1, height() - y - 2 * step - gap)});
        auto line = [&](int top, std::initializer_list<Control> buttons) {
            int x = gap, count = 0;
            for (auto &b : buttons) if (b->is_visible()) ++count;
            if (!count) return;
            int w = (width() - gap) / count - gap;
            for (auto &b : buttons) if (b->is_visible()) {
                b->set_bounds({x, top, w, row});
                x += w + gap;
            }
        };
        line(height() - 2 * step, {create, rename, refresh, toggle, copy, locate});
        line(height() - step, {overwrite, erase, preview, append, replace, back, confirm, cancel});
    }

private:
    std::vector<Control> controls() const {
        return {create, rename, refresh, overwrite, erase, preview, toggle, copy, locate, append, replace, back, confirm, cancel};
    }
    void mark(int i, bool change_source) {
        if (busy || pending || i < 0 || size_t(i) >= model.rows.size()) return;
        auto &row = model.rows[i];
        if (change_source) {
            if (!row.draft || !row.observed) return;
            // Conflicts permit only detached text or the reviewed disk image.
            if (row.copy) { row.copy = false; row.disk_only = true; }
            else if (row.disk_only && !row.conflict) row.disk_only = false;
            else { row.copy = true; row.disk_only = false; }
            row.selected = true;
        } else if (row.observed || row.draft) row.selected = !row.selected;
        render(i);
    }
    void on_paint(SzpontUI::Painter &p) override {
        using namespace SzpontUI;
        auto &theme = current_theme();
        p.fill_rect({0, 0, width(), height()}, theme.surface());
        auto label = reviewing ? model.name + " · " + std::string(tr("Enter: toggle · ! conflict · ★ active")) :
                                 std::string(tr("Account workspaces"));
        p.draw_text({ui_px(8), 0, width() - ui_px(16), ThemeManager::instance().control_height()},
                    message.empty() ? label : message, theme.default_font(), theme.text_primary());
    }
};

} // namespace SzpontEdit
