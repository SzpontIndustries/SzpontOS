#pragma once

#include "szpontedit_file_list.hpp"
#include <SzpontUI/SzpontUI.hpp>
#include <algorithm>

namespace SzpontEdit {

class CollectionPanel final : public SzpontUI::Widget {
    using Button = SzpontUI::Button;
    std::shared_ptr<Button> toggle{std::make_shared<Button>("Add / remove")};
    std::shared_ptr<Button> all{std::make_shared<Button>("Select all")};
    std::string message;

    void mark(int index) {
        if (plan.progress || index < 0 || size_t(index) >= plan.tabs.size()) return;
        auto id = plan.tabs[index].owner;
        auto &order = plan.order;
        auto it = std::find(order.begin(), order.end(), id);
        if (it == order.end()) order.push_back(id);
        else order.erase(it);
        refresh();
    }
public:
    CollectionExport plan;
    std::shared_ptr<SzpontUI::ListBox> list{std::make_shared<SzpontUI::ListBox>()};
    std::shared_ptr<SzpontUI::DialogPanel> confirm{std::make_shared<SzpontUI::DialogPanel>()};
    std::shared_ptr<SzpontUI::FilePicker> picker;
    std::shared_ptr<Button> base{std::make_shared<Button>("Relative to…")};
    std::shared_ptr<Button> absolute{std::make_shared<Button>("Absolute")};
    std::shared_ptr<Button> save{std::make_shared<Button>("Save selected")};
    std::shared_ptr<Button> check{std::make_shared<Button>("Refresh")};
    std::shared_ptr<Button> write{std::make_shared<Button>("Export…")};
    std::shared_ptr<Button> back{std::make_shared<Button>("Cancel")};

    CollectionPanel() : Widget("CollectionPanel") {
        add_child(list);
        for (auto button : {toggle, all, base, absolute, save, check, write, back}) add_child(button);
        add_child(confirm);
        confirm->on_dismissed.connect([this]() { focus_list(); });
        list->on_activated.connect([this](int index) { mark(index); });
        toggle->on_click.connect([this]() { mark(list->selected()); });
        all->on_click.connect([this]() {
            if (plan.order.size() == plan.tabs.size()) plan.order.clear();
            else for (const auto &entry : plan.tabs)
                if (std::find(plan.order.begin(), plan.order.end(), entry.owner) == plan.order.end())
                    plan.order.push_back(entry.owner);
            refresh();
        });
        set_visible(false);
    }

    void focus_list() {
        window()->set_focus_scope(this);
        list->set_focus();
    }

    void refresh(std::string note = {}) {
        const bool busy = bool(plan.progress);
        bool unsaved = false, invalid = plan.order.empty() || plan.order.size() > session_limit;
        std::vector<SzpontUI::ListEntry> rows;
        for (const auto &entry : plan.tabs) {
            auto it = std::find(plan.order.begin(), plan.order.end(), entry.owner);
            bool selected = it != plan.order.end();
            std::string title = selected ? "#" + std::to_string(it - plan.order.begin() + 1) + "  " : "—  ";
            if (entry.unsaved) title += "Unsaved · ";
            if (!entry.problem.empty()) title += entry.problem + " · ";
            const auto &path = entry.document->path;
            title += path.empty() ? "Untitled " + std::to_string(entry.owner) : display_path(path.substr(path.rfind('/') + 1));
            rows.push_back({title, display_path(entry.record.empty() ? path : entry.record), ":file"});
            unsaved |= selected && entry.unsaved;
            invalid |= selected && (!entry.problem.empty() || entry.record.empty());
        }
        int index = list->selected();
        list->set_entries(std::move(rows), true);
        if (!plan.tabs.empty()) list->restore_selection(index >= 0 && size_t(index) < plan.tabs.size() ? index : 0);
        for (auto button : {toggle, all, base, absolute, check}) button->set_enabled(!busy);
        all->set_text(plan.order.size() == plan.tabs.size() ? "Clear all" : "Select all");
        save->set_enabled(!busy && unsaved);
        write->set_enabled(!busy && !invalid && !unsaved);
        write->set_text("Export (" + std::to_string(plan.order.size()) + ")…");
        message = note.empty() ? "Files0 collection · Enter adds in order or removes · Only saved, current files can be exported" : std::move(note);
        update();
    }

    void arrange(SzpontUI::Rect bounds) override {
        using namespace SzpontUI;
        Widget::arrange(bounds);
        int gap = ui_px(6), row = ThemeManager::instance().control_height();
        int w = (width() - 5 * gap) / 4, y = height() - 2 * (row + gap);
        list->set_bounds({gap, 2 * row, width() - 2 * gap, std::max(1, y - gap - 2 * row)});
        int i = 0;
        for (auto button : {toggle, all, base, absolute, save, check, write, back}) {
            button->set_bounds({gap + (i % 4) * (w + gap), y + (i / 4) * (row + gap), w, row});
            ++i;
        }
        confirm->arrange({0, 0, width(), height()});
    }

    void on_paint(SzpontUI::Painter &painter) override {
        using namespace SzpontUI;
        auto &theme = current_theme();
        painter.fill_rect({0, 0, width(), height()}, theme.surface());
        int row = ThemeManager::instance().control_height(), gap = ui_px(6);
        painter.draw_text({gap, 0, width() - 2 * gap, row}, message, theme.default_font(), theme.text_primary());
        painter.draw_text({gap, row, width() - 2 * gap, row}, plan.folder.empty() ? "Absolute paths" :
            "Relative paths · Open the list from: " + display_path(plan.folder), theme.default_font(), theme.text_primary());
    }
};

} // namespace SzpontEdit
