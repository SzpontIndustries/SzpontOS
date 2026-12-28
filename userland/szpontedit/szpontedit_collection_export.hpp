#pragma once

#include "szpontedit_controls.hpp"

#include "szpontedit_file_list.hpp"
#include "szpontedit_positions_export.hpp"
#include <SzpontUI/SzpontUI.hpp>
#include <algorithm>
#include <map>
#include <set>

namespace SzpontEdit {

class CollectionPanel final : public SzpontUI::Widget {
    using Button = EditorButton;
    std::shared_ptr<Button> toggle{std::make_shared<Button>("Add / remove")};
    std::shared_ptr<Button> all{std::make_shared<Button>("Select all")};
    std::string message;
    std::vector<std::vector<bool>> marks;
    std::vector<std::pair<size_t, size_t>> indices;
    bool complete{};
    std::set<std::string> reviewed;
    unsigned reviewed_depth{1};

    void refresh_import(std::string note) {
        const bool busy = bool(plan.progress);
        auto rows = preview.problems;
        indices.clear();
        size_t count = 0;
        complete = !marks.empty() || !preview.folders.empty();
        for (const auto &folder : preview.folders) {
            bool selected = expanded.count(folder.path);
            if (marks.empty()) complete &= selected;
            rows.push_back({std::string(selected ? "[x] " : "[ ] ") + msg_id("Folder") + " · " +
                display_path(folder.path.substr(folder.path.rfind('/') + 1)), display_path(folder.path), ":folder"});
        }
        for (size_t i = 0; i < marks.size(); ++i) {
            const auto &path = preview.files[i].path;
            auto n = size_t(std::count(marks[i].begin(), marks[i].end(), true));
            count += n;
            complete &= n == marks[i].size();
            indices.emplace_back(i, 0);
            std::string title = !n ? "[ ] " : n == marks[i].size() ? "[x] " : "[-] ";
            rows.push_back({title + notes[i] + display_path(path.substr(path.rfind('/') + 1)), display_path(path), ":file"});
            if (preview.positions.empty()) continue;
            auto context = [&](const Position &p, size_t begin, size_t end) {
                for (size_t k = begin; k < end; ++k) {
                    const auto &line = p.report->records[k];
                    indices.emplace_back(i, SIZE_MAX);
                    rows.push_back({"        · " + std::to_string(line.position.line), display_path(line.text), ":file"});
                }
            };
            for (size_t j = 0; j < marks[i].size(); ++j) {
                auto &p = preview.positions[i][j];
                const auto *hit = p.report ? &p.report->records[p.record] : nullptr;
                if (hit && p.record == hit->first) context(p, hit->before, hit->first);
                indices.emplace_back(i, j + 1);
                rows.push_back({std::string(marks[i][j] ? "    [x] " : "    [ ] ") + std::to_string(p.line) + ":" +
                                std::to_string(p.column) + (hit ? " · " + std::string(hit->encoding) + " · " + display_path(hit->match) : ""),
                                display_path(hit ? hit->text : std::string_view(path)), ":file"});
                if (hit && p.record + 1 == hit->last) context(p, hit->last, hit->after);
            }
        }
        int index = list->selected();
        bool has_rows = !rows.empty();
        list->set_entries(std::move(rows), true);
        if (has_rows) list->restore_selection(index >= 0 && size_t(index) < indices.size() + preview.problems.size() + preview.folders.size() ? index : 0);
        toggle->set_enabled(!busy && (!marks.empty() || !preview.folders.empty()));
        all->set_enabled(!busy && (!marks.empty() || !preview.folders.empty()));
        all->set_text(complete ? "Clear all" : "Select all");
        write->set_enabled(!busy && count != 0 && !needs_scan());
        write->set_text(msg_id("Open (") + std::to_string(count) + ")");
        scan->set_visible(!preview.folders.empty());
        scan->set_enabled(!busy && (!expanded.empty() || needs_scan()));
        scan->set_text(msg_id("Scan folders") + " (" + std::to_string(expanded.size()) + ")");
        recurse->set_visible(!preview.folders.empty());
        recurse->set_enabled(!busy);
        recurse->set_text(msg_id(depth == 1 ? "Top level" : "Recursive · 8"));
        if (note.empty() && needs_scan()) note = msg_id("Scan selected folders to update the document list.");
        if (note.empty() && !preview.manifest.empty()) {
            note = msg_id("Available") + ": " + std::to_string(marks.size()) + " · " +
                msg_id("Skipped") + ": " + std::to_string(preview.skipped) + " · " +
                msg_id("Changed") + ": " + std::to_string(preview.changed) + " · " +
                msg_id("Unavailable") + ": " + std::to_string(preview.unavailable);
        }
        message = note.empty() ? msg_id("Skipped: ") + std::to_string(preview.problems.size()) +
            msg_id(" · Enter toggles document or position · F4 / Shift+F4 navigates") : std::move(note);
        update();
    }

    void mark(int index) {
        if (plan.progress || index < 0) return;
        if (source) {
            size_t row = size_t(index) - preview.problems.size();
            if (row < preview.folders.size()) {
                auto &path = preview.folders[row].path;
                if (!expanded.erase(path)) expanded.insert(path);
                return refresh();
            }
            row -= preview.folders.size();
            if (row >= indices.size()) return;
            auto [i, child] = indices[row];
            if (child == SIZE_MAX) return;
            auto &group = marks[i];
            if (child) group[child - 1].flip();
            else std::fill(group.begin(), group.end(), std::find(group.begin(), group.end(), false) != group.end());
            return refresh();
        }
        if (size_t(index) >= indices.size()) return;
        auto id = plan.tabs[indices[index].first].owner;
        auto &order = plan.order;
        auto it = std::find(order.begin(), order.end(), id);
        if (it == order.end()) order.push_back(id);
        else order.erase(it);
        refresh();
    }
public:
    CollectionExport plan;
    std::optional<SzpontUI::FilePicker::OpenFile> source;
    FileList preview;
    std::set<std::string> expanded;
    unsigned depth{1};
    std::shared_ptr<Button> scan{std::make_shared<Button>()};
    std::shared_ptr<Button> recurse{std::make_shared<Button>()};
    std::shared_ptr<Button> retry{std::make_shared<Button>(msg_id("Retry import"))};
    bool can_retry{};
    bool needs_scan() const {
        return expanded != reviewed || (!expanded.empty() && reviewed_depth != depth);
    }
    void scanned(bool expanded_folders) {
        reviewed = expanded_folders ? expanded : std::set<std::string>{};
        reviewed_depth = depth;
    }
    void skip_live(size_t index) {
        if (preview.positions.empty()) marks[index][0] = false;
    }
    std::vector<std::string> notes;
    std::shared_ptr<Button> load{std::make_shared<Button>("Import list…")};
    std::shared_ptr<Button> format{std::make_shared<Button>()};
    std::shared_ptr<Button> reveal{std::make_shared<Button>("Show selected in folder")};
    bool revealing{};
    std::string reveal_message;
    std::map<unsigned long, const char *> reveal_problems;
    std::shared_ptr<EditorList> list{std::make_shared<EditorList>()};
    std::shared_ptr<EditorDialog> confirm{std::make_shared<EditorDialog>()};
    std::shared_ptr<SzpontUI::FilePicker> picker;
    std::shared_ptr<Button> base{std::make_shared<Button>("Relative to…")};
    std::shared_ptr<Button> absolute{std::make_shared<Button>("Absolute")};
    std::shared_ptr<Button> save{std::make_shared<Button>("Save selected")};
    std::shared_ptr<Button> check{std::make_shared<Button>("Refresh")};
    std::shared_ptr<Button> write{std::make_shared<Button>("Export…")};
    std::shared_ptr<Button> back{std::make_shared<Button>("Cancel")};

    CollectionPanel() : Widget("CollectionPanel") {
        add_child(list);
        add_child(format);
        for (auto button : {toggle, all, base, absolute, save, check, write, back, load, reveal, scan, recurse, retry}) add_child(button);
        recurse->on_click.connect([this]() { depth = depth == 1 ? 8 : 1; refresh(); });
        add_child(confirm);
        confirm->on_dismissed.connect([this]() { focus_list(); });
        list->on_activated.connect([this](int index) { mark(index); });
        toggle->on_click.connect([this]() { mark(list->selected()); });
        all->on_click.connect([this]() {
            if (source) {
                if (marks.empty()) {
                    expanded.clear();
                    if (!complete) for (auto &folder : preview.folders) expanded.insert(folder.path);
                }
                for (auto &group : marks) std::fill(group.begin(), group.end(), !complete);
                return refresh();
            }
            if (plan.order.size() == indices.size()) plan.order.clear();
            else for (auto index : indices) {
                auto owner = plan.tabs[index.first].owner;
                if (std::find(plan.order.begin(), plan.order.end(), owner) == plan.order.end())
                    plan.order.push_back(owner);
            }
            refresh();
        });
        set_visible(false);
    }

    void set_preview(FileList selection, bool preserve = false) {
        std::set<std::string> excluded;
        if (preserve && !preview.manifest.empty()) {
            for (size_t i = 0; i < marks.size(); ++i)
                if (!marks[i][0]) excluded.insert(preview.files[i].path);
        }
        if (!preserve) { expanded.clear(); reviewed.clear(); depth = 1; }
        else for (auto it = expanded.begin(); it != expanded.end();) {
            if (std::none_of(selection.folders.begin(), selection.folders.end(),
                [&](auto &folder) { return folder.path == *it; })) it = expanded.erase(it);
            else ++it;
        }
        for (auto it = reviewed.begin(); it != reviewed.end();) {
            if (!expanded.count(*it)) it = reviewed.erase(it);
            else ++it;
        }
        preview = std::move(selection);
        notes.assign(preview.files.size(), {});
        indices.clear();
        marks.clear();
        for (size_t i = 0; i < preview.files.size(); ++i)
            marks.emplace_back(preview.positions.empty() ? 1 : preview.positions[i].size(), !excluded.count(preview.files[i].path));
        list->set_entries({});
    }

    FileList selected() const {
        FileList result;
        result.project = preview.project;
        result.matches = preview.matches;
        for (size_t i = 0; i < marks.size(); ++i) {
            if (std::find(marks[i].begin(), marks[i].end(), true) == marks[i].end()) continue;
            result.files.push_back(preview.files[i]);
            if (preview.positions.empty()) continue;
            result.positions.emplace_back();
            for (size_t j = 0; j < marks[i].size(); ++j)
                if (marks[i][j]) result.positions.back().push_back(preview.positions[i][j]);
        }
        return result;
    }

    void focus_list() {
        window()->set_focus_scope(this);
        list->set_focus();
    }

    void refresh(std::string note = {}) {
        const bool busy = bool(plan.progress);
        const bool positions = !plan.positions.empty();
        load->set_visible(!positions);
        format->set_visible(positions && !source);
        format->set_enabled(!busy);
        format->set_text(plan.versioned ? "SZPOS1 → Portable" : "Portable → SZPOS1");
        retry->set_visible(!source && !positions && can_retry);
        retry->set_enabled(!busy);
        scan->set_visible(false);
        recurse->set_visible(false);
        save->set_text(positions ? "Save & recalculate" : "Save selected");
        load->set_enabled(!busy);
        save->set_visible(!source);
        base->set_text(source ? msg_id("Project folder…") : "Relative to…");
        absolute->set_text(source ? msg_id("Use working folder") : "Absolute");
        check->set_text(msg_id("Refresh"));
        reveal->set_visible(!source);
        reveal->set_enabled(!busy && !revealing && !plan.order.empty());
        if (source) {
            base->set_enabled(!busy && !preview.matches);
            check->set_enabled(!busy && (!preview.matches || source->version.filesystem));
            absolute->set_enabled(!busy && !preview.matches && !plan.folder.empty());
            return refresh_import(std::move(note));
        }
        bool unsaved = false, invalid = plan.order.empty() || plan.order.size() > session_limit;
        std::vector<SzpontUI::ListEntry> rows;
        indices.clear();
        size_t count = 0;
        PositionsSize size(plan.versioned);
        bool measured = true;
        for (size_t i = 0; i < plan.tabs.size(); ++i) {
            const auto &entry = plan.tabs[i];
            if (positions && !plan.positions.count(entry.owner)) continue;
            indices.emplace_back(i, 0);
            auto it = std::find(plan.order.begin(), plan.order.end(), entry.owner);
            bool selected = it != plan.order.end();
            std::string title = selected ? "#" + std::to_string(it - plan.order.begin() + 1) + "  " : "—  ";
            if (positions) {
                auto n = plan.positions.at(entry.owner).offsets.size();
                title += std::to_string(n) + msg_id(" positions · ");
                if (selected) {
                    count += n;
                    if (measured) measured = size.add(entry);
                }
                if (plan.versioned && !entry.metadata.empty()) title += std::string(encoding_name(entry.document->baseline.encoding)) + " · ";
            }
            if (entry.unsaved) title += msg_id("Unsaved · ");
            auto failure = reveal_problems.find(entry.owner);
            if (failure != reveal_problems.end()) title += msg_id(failure->second) + " · ";
            else if (!entry.problem.empty()) title += message_part(entry.problem) + " · ";
            const auto &path = entry.document->path;
            title += path.empty() ? msg_id("Untitled ") + std::to_string(entry.owner) : display_path(path.substr(path.rfind('/') + 1));
            rows.push_back({title, display_path(entry.record.empty() ? path : entry.record), ":file"});
            unsaved |= selected && entry.unsaved;
            invalid |= selected && (!entry.problem.empty() || entry.record.empty());
        }
        int index = list->selected();
        list->set_entries(std::move(rows), true);
        if (!indices.empty()) list->restore_selection(index >= 0 && size_t(index) < indices.size() ? index : 0);
        for (auto button : {toggle, all, base, absolute, check}) button->set_enabled(!busy);
        all->set_text(plan.order.size() == indices.size() ? "Clear all" : "Select all");
        save->set_enabled(!busy && unsaved);
        if (positions && !busy && !invalid && !unsaved) {
            invalid = !measured;
            if (note.empty()) {
                if (!measured) note = "Select at most 4096 positions and 512 KiB. Remove documents or narrow the selection.";
                else note = msg_id(plan.versioned ? "SZPOS1 · Encoding and disk version" : "Portable · Path, line and column") +
                            " · " + std::to_string(size.bytes) + " B";
            }
        }
        write->set_enabled(!busy && !invalid && !unsaved);
        write->set_text(msg_id("Export (") + std::to_string(positions ? count : plan.order.size()) + ")…");
        if (!note.empty()) message = std::move(note);
        else if (positions) message = msg_id(plan.versioned ? "SZPOS1 · Encoding and disk version" : "Portable · Path, line and column") +
                                      " · " + msg_id("Enter toggles documents · Save to recalculate positions");
        else message = "Files0 collection · Enter adds in order or removes · Only saved, current files can be exported";
        update();
    }

    void arrange(SzpontUI::Rect bounds) override {
        using namespace SzpontUI;
        Widget::arrange(bounds);
        int gap = ui_px(6), row = ThemeManager::instance().control_height();
        int w = (width() - 5 * gap) / 4, y = height() - 2 * (row + gap);
        load->set_bounds({width() - gap - w, 0, w, row});
        format->set_bounds(load->bounds());
        retry->set_bounds({width() - gap - w, row, w, row});
        int list_y = 3 * row;
        reveal->set_bounds({width() - gap - w, 2 * row, w, row});
        scan->set_bounds({gap, y + row + gap, w, row});
        recurse->set_bounds({width() - gap - w, row, w, row});
        list->set_bounds({gap, list_y, width() - 2 * gap, std::max(1, y - gap - list_y)});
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
        painter.draw_text({gap, 0, width() - 3 * gap - load->width(), row}, render(message), theme.default_font(), theme.text_primary());
        painter.draw_text({gap, row, width() - 3 * gap - load->width(), row}, source ? display_path(source->path) : plan.folder.empty() ? ui_text("Absolute paths") :
            ui_text("Relative paths · Open the list from: ") + display_path(plan.folder), theme.default_font(), theme.text_primary());
        if (!source) painter.draw_text({gap, 2 * row, width() - 3 * gap - reveal->width(), row},
            render(reveal_message), theme.default_font(), theme.text_primary());
        else painter.draw_text({gap, 2 * row, width() - 2 * gap, row},
            preview.matches ? ui_text("SZGREP1 · Context lines are for review only") :
            plan.folder.empty() ? ui_text("Relative paths use the working folder") :
                ui_text("Project folder: ") + display_path(plan.folder), theme.default_font(), theme.text_primary());
    }
};

} // namespace SzpontEdit
