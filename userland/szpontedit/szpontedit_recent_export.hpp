#pragma once

#include "szpontedit_collection_export.hpp"
#include "szpontedit_positions_export.hpp"

namespace SzpontEdit {

// The review owns a frozen history snapshot. A picker changes only the export
// path, never the account history or the path of a live editor.
struct RecentExport final : SearchTask {
    struct Row {
        RecentEntry item;
        std::string location;
        bool selected{}, changed{}, approved{};
        SessionBase reviewed;
        std::optional<SzpontUI::FilePicker::OpenFile> picked;
        std::string problem;
    };
    std::vector<Row> rows;
    CollectionExport plan;
    bool positions{true};
    std::string error;

    // Invert TextArea::column on decoded, newline-normalized text. The
    // collection writer will convert the boundary back to a one-based pair.
    static std::optional<size_t> offset(const RecentEntry &item, const std::string &text) {
        size_t at = 0;
        for (size_t line = 0; line < item.line; ++line) {
            auto end = text.find('\n', at);
            if (end == text.npos) return {};
            at = end + 1;
        }
        size_t column = 0;
        while (column < item.column && at < text.size() && text[at] != '\n') {
            column += text[at] == '\t' ? 4 - column % 4 : 1;
            at = SzpontUI::Utf8::next_grapheme(text, at);
        }
        if (column != item.column) return {};
        return at;
    }

    void run() override {
        FileJob preview(Operation::Collection, 0, 0);
        for (auto &row : rows) {
            if (plan.progress->state == ExportProgress::Cancelled) return;
            FileJob read(Operation::Open, 0, 0);
            read.workspace_open = read.skip_position = true; // No recovery lease or history lookup.
            read.path = row.location;
            read.picked = std::move(row.picked);
            row.picked.reset();
            read.run();
            auto doc = std::make_shared<Document>(std::move(read.document));
            auto id = plan.tabs.size() + 1;
            plan.tabs.push_back({id, 0, 0, doc, false});
            row.problem = read.error;
            if (!row.problem.empty()) {
                row.approved = row.changed = false;
                continue;
            }
            row.changed = !row.item.matches(*doc);
            row.approved = row.changed && row.approved && row.reviewed.matches_snapshot(*doc);
            row.reviewed = SessionBase::capture(*doc);
            if (!positions) continue;
            if (read.preview_encoding || doc->preview) {
                row.problem = "Use files0 for this document";
                continue;
            }
            auto at = offset(row.item, doc->baseline.text);
            if (!at) row.problem = "Saved position outside document";
            else plan.positions.emplace(id, CollectionExport::Positions{0, doc, {*at}});
        }
        preview.collection = std::make_unique<CollectionExport>(std::move(plan));
        preview.run();
        plan = std::move(*preview.collection);
        error = std::move(preview.error);
        for (size_t i = 0; i < rows.size(); ++i)
            if (rows[i].problem.empty()) rows[i].problem = plan.tabs[i].problem;
    }
};

class RecentExportPanel final : public SzpontUI::Widget {
    using Button = EditorButton;
    std::string message;
    std::shared_ptr<Button> toggle{std::make_shared<Button>("Add / remove")};
    std::shared_ptr<Button> all{std::make_shared<Button>("Select all")};
    std::shared_ptr<Button> accept{std::make_shared<Button>("Use current version")};
public:
    RecentExport state;
    std::shared_ptr<EditorList> list{std::make_shared<EditorList>()};
    std::shared_ptr<Button> format{std::make_shared<Button>()};
    std::shared_ptr<Button> locate{std::make_shared<Button>("Locate (F4)…")};
    std::shared_ptr<Button> base{std::make_shared<Button>("Relative to…")};
    std::shared_ptr<Button> absolute{std::make_shared<Button>("Absolute")};
    std::shared_ptr<Button> check{std::make_shared<Button>("Refresh")};
    std::shared_ptr<Button> write{std::make_shared<Button>("Export…")};
    std::shared_ptr<Button> back{std::make_shared<Button>("Back (Esc)")};
    std::shared_ptr<SzpontUI::FilePicker> picker;
    std::shared_ptr<EditorDialog> confirm{std::make_shared<EditorDialog>()};

    RecentExportPanel() : Widget("RecentExportPanel") {
        add_child(list);
        for (auto b : {toggle, all, accept, format, locate, base, absolute, check, write, back}) add_child(b);
        add_child(confirm);
        confirm->on_dismissed.connect([this]() { focus(); });
        list->on_activated.connect([this](int i) {
            if (state.plan.progress || size_t(i) >= state.rows.size()) return;
            state.rows[i].selected = !state.rows[i].selected;
            refresh();
        });
        toggle->on_click.connect([this]() { list->activate_selection(); });
        all->on_click.connect([this]() {
            bool select = state.plan.order.size() != state.rows.size();
            for (auto &row : state.rows) row.selected = select;
            refresh();
        });
        accept->on_click.connect([this]() {
            size_t i = list->selected();
            if (i >= state.rows.size()) return;
            auto &row = state.rows[i];
            if (!row.changed || !row.problem.empty()) return;
            row.approved = row.selected = true;
            refresh();
        });
        set_visible(false);
    }

    void focus() {
        window()->set_focus_scope(this);
        list->set_focus();
    }

    void refresh(std::string note = {}) {
        auto &plan = state.plan;
        bool busy = bool(plan.progress), valid = state.error.empty() && plan.tabs.size() == state.rows.size();
        plan.order.clear();
        std::vector<SzpontUI::ListEntry> entries;
        for (size_t i = 0; i < state.rows.size(); ++i) {
            auto &row = state.rows[i];
            auto &item = row.item;
            bool pending = row.changed && !row.approved;
            if (row.selected) {
                plan.order.push_back(i + 1);
                valid &= !pending && row.problem.empty();
            }
            std::string title = row.selected ? "[x] " : "[ ] ";
            if (!row.problem.empty()) title += message_part(row.problem) + " · ";
            else if (row.changed) title += msg_id(pending ? "Changed" : "Approved version") + " · ";
            title += display_path(row.location.substr(row.location.rfind('/') + 1)) + "  " +
                     std::to_string(item.line + 1) + ":" + std::to_string(item.column + 1);
            entries.push_back({title, display_path(row.location), ":file"});
        }
        int index = list->selected();
        list->set_entries(std::move(entries), true);
        if (!state.rows.empty()) list->restore_selection(size_t(index) < state.rows.size() ? index : 0);
        for (auto b : {toggle, all, accept, format, locate, base, absolute, check}) b->set_enabled(!busy);
        all->set_text(plan.order.size() == state.rows.size() ? "Clear all" : "Select all");
        format->set_text(state.positions ? "positions0 → files0" : "files0 → positions0");
        write->set_enabled(!busy && valid && !plan.order.empty());
        write->set_text(msg_id("Export (") + std::to_string(plan.order.size()) + ")…");
        message = note.empty() ? state.error : std::move(note);
        update();
    }

    void arrange(SzpontUI::Rect bounds) override {
        using namespace SzpontUI;
        Widget::arrange(bounds);
        int gap = ui_px(6), h = ThemeManager::instance().control_height(), w = (width() - 6 * gap) / 5;
        int y = height() - 2 * (h + gap), i = 0;
        list->set_bounds({gap, 2 * h, width() - 2 * gap, std::max(1, y - gap - 2 * h)});
        for (auto b : {toggle, all, locate, accept, check, format, base, absolute, write, back}) {
            b->set_bounds({gap + (i % 5) * (w + gap), y + (i / 5) * (h + gap), w, h});
            ++i;
        }
        confirm->arrange({0, 0, width(), height()});
    }

    void on_paint(SzpontUI::Painter &painter) override {
        using namespace SzpontUI;
        auto &theme = current_theme();
        int h = ThemeManager::instance().control_height(), gap = ui_px(6);
        painter.fill_rect({0, 0, width(), height()}, theme.surface());
        painter.draw_text({gap, 0, width() - 2 * gap, h}, message.empty() ? ui_text("Enter selects documents · Review changed versions before export") : render(message),
                          theme.default_font(), theme.text_primary());
        painter.draw_text({gap, h, width() - 2 * gap, h}, std::string(state.positions ? "positions0 · " : "files0 · ") +
                          (state.plan.folder.empty() ? ui_text("Absolute paths") : display_path(state.plan.folder)),
                          theme.default_font(), theme.text_primary());
    }
};

} // namespace SzpontEdit
