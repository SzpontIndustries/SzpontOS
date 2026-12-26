/*
 * SzpontOS text editor
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#include <SzpontUI/SzpontUI.hpp>
#include <SzpontUI/Core/Utf8.hpp>
#include <X11/keysym.h>
#include <SzpontUI/Widgets/TextArea.hpp>
#include "szpontedit_document.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

using namespace SzpontUI;
using namespace SzpontEdit;

class Editor;

class EditorWindow final : public Window {
public:
    EditorWindow() : Window({ui_px(707), ui_px(492)}, "Text Editor") {}
    Editor *editor{nullptr};
protected:
    void on_focus_in(Event &event) override;
    void on_key_down(KeyEvent &event) override;
private:
    bool ready_reported_{false};
};

class Editor final : public Widget {
public:
    explicit Editor(EditorWindow &window) : Widget("Editor"), window_(window) {
        for (auto &item : std::vector<std::shared_ptr<Widget>>{
                 open_, save_, save_as_, undo_, redo_, find_, query_, next_, text_, dialog_}) add_child(item);
        save_->set_style(ButtonStyle::Primary);
        query_->set_visible(false);
        next_->set_visible(false);
        open_->on_click.connect([this]() { action_open(); });
        save_->on_click.connect([this]() { save_document(false); });
        save_as_->on_click.connect([this]() { save_document(true); });
        undo_->on_click.connect([this]() { text_->undo(); });
        redo_->on_click.connect([this]() { text_->redo(); });
        find_->on_click.connect([this]() { toggle_search(); });
        next_->on_click.connect([this]() { find_next(); });
        query_->on_return_pressed.connect([this](const std::string &) { find_next(); });
        dialog_->on_dismissed.connect([this]() { text_->set_focus(); });
        text_->on_changed.connect([this]() { title(); update(); });
        text_->on_cursor.connect([this]() { update(status_rect_); });
        window_.set_close_guard([this]() {
            if (dialog_->is_visible() || (picker_ && picker_->is_visible())) return false;
            if (!dirty() || allow_close_) return true;
            dialog_->present("Save changes before closing?",
                document_.sync_pending ? "Folder sync failed. Save again to confirm your changes."
                                       : "Discarding will lose your unsaved changes.",
                "Save", [this]() { save_document(false, true); },
                "Discard", [this]() { allow_close_ = true; window_.close(); });
            return false;
        });
    }

    void open_initial(const std::string &argument) {
        char cwd[256]{};
        if (!argument.empty() && argument.front() != '/' && getcwd(cwd, sizeof(cwd)))
            open_file(std::string(cwd) + "/" + argument);
        else if (!argument.empty()) open_file(argument);
    }

    bool focus_editor() {
        text_->set_focus();
        return window_.focused_widget() == text_.get();
    }

    void shortcut(KeyEvent &event) {
        const auto key = event.keysym();
        if (key == XK_Escape) {
            if (dialog_->is_visible()) dialog_->dismiss();
            else if (query_->is_visible()) toggle_search();
            return;
        }
        if (!event.modifiers().ctrl || dialog_->is_visible()) return;
        if (key == XK_o || key == XK_O) action_open();
        else if (key == XK_s || key == XK_S) save_document(event.modifiers().shift);
        else if (key == XK_f || key == XK_F) {
            if (!query_->is_visible()) toggle_search();
            else query_->set_focus();
        }
    }

    void arrange(Rect bounds) override {
        Widget::arrange(bounds);
        int pad = ui_px(12), gap = ThemeManager::instance().spacing();
        int row = ThemeManager::instance().control_height();
        int left = pad, top = pad;
        for (auto &button : {open_, save_, save_as_, undo_, redo_, find_}) {
            int w = button == save_as_ ? ui_px(96) : ui_px(72);
            if (left + w > width() - pad && left > pad) { left = pad; top += row + gap; }
            button->set_bounds({left, top, w, row});
            left += w + gap;
        }
        int y = top + row + gap;
        if (query_->is_visible()) {
            int w = ui_px(84);
            query_->set_bounds({pad, y, width() - 2 * pad - gap - w, row});
            next_->set_bounds({width() - pad - w, y, w, row});
            y += row + gap;
        }
        status_rect_ = {pad, height() - ui_px(33), width() - 2 * pad, ui_px(24)};
        text_->set_bounds({pad, y, width() - 2 * pad, status_rect_.y - y - gap});
        dialog_->arrange({0, 0, width(), height()});
    }

protected:
    void on_paint(Painter &painter) override {
        auto &theme = current_theme();
        painter.draw_text({status_rect_.x, status_rect_.y, status_rect_.width - ui_px(110), status_rect_.height},
                          status_, theme.caption_font(), error_ ? theme.danger() : theme.text_secondary());
        std::string position = "Ln " + std::to_string(text_->line() + 1) + ", Col " + std::to_string(text_->column() + 1);
        painter.draw_text(status_rect_, position, theme.caption_font(), theme.text_secondary(), TextAlignment::Right);
    }

private:
    bool dirty() const { return document_.dirty(text_->text()); }

    void title() {
        const auto &path = document_.path;
        std::string name = path.empty() ? "Untitled" : path.substr(path.find_last_of('/') + 1);
        window_.set_title(name + (dirty() ? " • Text Editor" : " — Text Editor"));
    }

    void status(std::string text, bool error = false) {
        status_ = std::move(text);
        error_ = error;
        update(status_rect_);
    }

    void confirm_discard(std::function<void()> action) {
        if (document_.sync_pending) {
            dialog_->present("Save not confirmed", "Folder sync failed. Changes may be lost. Save again to retry.",
                             "Discard changes", std::move(action));
            return;
        }
        dialog_->present("Discard unsaved changes?", "This document contains unsaved changes.",
                         "Discard changes", std::move(action));
    }

    void action_open() {
        if (dirty()) confirm_discard([this]() { choose_file(false); });
        else choose_file(false);
    }

    void choose_file(bool save, bool close_after = false) {
        if (picker_ && picker_->is_visible()) picker_->close();
        picker_ = std::make_shared<FilePicker>(save ? "Save Document" : "Open Document", save, document_.path, &window_);
        picker_->on_path.connect([this, save, close_after](const std::string &selected) {
            if (save) save_to(selected, close_after);
            else open_file(selected);
        });
        picker_->show();
    }

    void open_file(const std::string &path) {
        std::string contents;
        struct stat opened {};
        file_version_t version {};
        auto result = load_file(path, contents, opened, version);
        if (result != FileResult::Ok || !Utf8::valid(contents)) {
            if (result == FileResult::TooLarge) status("The file exceeds the 2 MiB editor limit.", true);
            else if (result == FileResult::Ok) status("This file is not a UTF-8 text document.", true);
            else status("The document could not be opened.", true);
            return;
        }
        document_ = {path, contents, opened, version};
        text_->set_text(std::move(contents));
        title();
        status("UTF-8");
        focus_editor();
        std::printf("[SzpontEdit] Document opened\n");
    }

    void save_document(bool choose, bool close_after = false) {
        if (choose || document_.path.empty()) choose_file(true, close_after);
        else save_to(document_.path, close_after);
    }

    void save_to(const std::string &destination, bool close_after) {
        Destination target(destination);
        bool confirm = destination != document_.path && target.state == FileResult::Ok;
        auto write = [this, close_after, target = std::move(target)]() {
            std::string error;
            auto result = document_.save(target, text_->text(), error);
            title();
            if (result == StoreResult::Saved) {
                if (close_after) return window_.close();
                status("Saved");
            }
            else if (result == StoreResult::Conflict) status("Save conflict: " + error, true);
            else status(error, true);
            focus_editor();
        };
        if (confirm) {
            dialog_->present("Replace the existing file?", "Saving here will replace the previous contents.",
                             "Replace file", std::move(write));
            std::printf("[SzpontEdit] Awaiting replacement confirmation\n");
        } else write();
    }

    void toggle_search() {
        const bool showing = !query_->is_visible();
        query_->set_visible(showing);
        next_->set_visible(showing);
        arrange(bounds());
        if (showing) query_->set_focus();
        else focus_editor();
        update();
    }

    void find_next() {
        if (query_->text().empty()) return;
        if (text_->find_next(query_->text())) { status("Match found"); focus_editor(); }
        else status("No match found.", true);
    }

    EditorWindow &window_;
    std::shared_ptr<Button> open_{std::make_shared<Button>("Open")};
    std::shared_ptr<Button> save_{std::make_shared<Button>("Save")};
    std::shared_ptr<Button> save_as_{std::make_shared<Button>("Save as")};
    std::shared_ptr<Button> undo_{std::make_shared<Button>("Undo")};
    std::shared_ptr<Button> redo_{std::make_shared<Button>("Redo")};
    std::shared_ptr<Button> find_{std::make_shared<Button>("Find")};
    std::shared_ptr<TextBox> query_{std::make_shared<TextBox>()};
    std::shared_ptr<Button> next_{std::make_shared<Button>("Next")};
    std::shared_ptr<TextArea> text_{std::make_shared<TextArea>()};
    std::shared_ptr<DialogPanel> dialog_{std::make_shared<DialogPanel>()};
    std::shared_ptr<FilePicker> picker_;
    Rect status_rect_;
    Document document_;
    std::string status_;
    bool error_{false}, allow_close_{false};
};

void EditorWindow::on_focus_in(Event &) {
    if (ready_reported_ || !editor || !editor->focus_editor()) return;
    ready_reported_ = true;
    std::printf("[SzpontEdit] Editor ready\n");
    std::fflush(stdout);
}

void EditorWindow::on_key_down(KeyEvent &event) {
    if (editor) editor->shortcut(event);
}

} // namespace

int main(int argc, char **argv) {
    Application app(argc, argv);
    if (!X11Backend::instance().display()) return 1;
    auto window = std::make_shared<EditorWindow>();
    window->set_app_id("szpontedit");
    auto editor = std::make_shared<Editor>(*window);
    window->editor = editor.get();
    window->set_root_widget(editor);
    if (argc > 1) editor->open_initial(argv[1]);
    window->show();
    editor->focus_editor();
    return app.exec();
}
