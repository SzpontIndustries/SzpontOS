/*
 * SzpontOS text editor
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#ifndef SZPONTEDIT_DOCUMENT_ONLY
#include <SzpontUI/SzpontUI.hpp>
#include <SzpontUI/Core/Utf8.hpp>
#include <X11/keysym.h>
#endif
#include <SzpontUI/Widgets/TextArea.hpp>
#include <SzpontUI/Core/FileSync.hpp>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

using namespace SzpontUI;

enum class FileResult { Ok, Missing, Unavailable, TooLarge };

bool same_file(const struct stat &a, const struct stat &b) {
    return a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

bool same_ownership(const struct stat &a, const struct stat &b) {
    return a.st_uid == b.st_uid && a.st_gid == b.st_gid;
}

FileResult load_file(const std::string &path, std::string &data, struct stat &status) {
    if (lstat(path.c_str(), &status) != 0) return errno == ENOENT ? FileResult::Missing : FileResult::Unavailable;
    if (!S_ISREG(status.st_mode)) return FileResult::Unavailable;
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return errno == ENOENT ? FileResult::Missing : FileResult::Unavailable;
    if (fstat(fd, &status) != 0 || !S_ISREG(status.st_mode)) {
        close(fd);
        return FileResult::Unavailable;
    }
    if (status.st_size > static_cast<off_t>(TextArea::max_bytes)) {
        close(fd);
        return FileResult::TooLarge;
    }
    data.clear();
    char buffer[8192];
    FileResult result = FileResult::Ok;
    for (;;) {
        ssize_t size = read(fd, buffer, sizeof(buffer));
        if (size == 0) break;
        if (size < 0) {
            if (errno == EINTR) continue;
            result = FileResult::Unavailable;
            break;
        }
        if (data.size() + size > TextArea::max_bytes) { result = FileResult::TooLarge; break; }
        data.append(buffer, static_cast<size_t>(size));
    }
    close(fd);
    return result;
}

enum class StoreResult { Rejected, SyncPending, Saved };

StoreResult reject_deleted(std::string &error) {
    error = "The file was deleted. Use Save as to recover your edits.";
    std::printf("[SzpontEdit] Save rejected: file deleted on disk\n");
    return StoreResult::Rejected;
}

StoreResult sync_document(const std::string &path, std::string &error) {
    if (sync_parent_directory(path)) return StoreResult::Saved;
    error = "File replaced; folder sync failed. Save again to retry.";
    return StoreResult::SyncPending;
}

StoreResult store_file(const std::string &path, const std::string &contents, bool exists,
                       const std::string &before, const struct stat &expected, struct stat &saved, std::string &error) {
    auto slash = path.find_last_of('/');
    auto temporary = (slash == std::string::npos ? std::string{} : path.substr(0, slash + 1)) + ".szpontedit-XXXXXX";
    int fd = mkstemp(temporary.data());
    if (fd < 0) { error = "Could not create a file in this folder."; return StoreResult::Rejected; }
    bool ok = true;
    for (size_t offset = 0; offset < contents.size();) {
        auto size = write(fd, contents.data() + offset, contents.size() - offset);
        if (size < 0 && errno == EINTR) continue;
        if (size <= 0) { ok = false; break; }
        offset += static_cast<size_t>(size);
    }
    if (ok) {
        std::string latest;
        struct stat current {};
        auto state = load_file(path, latest, current);
        if (exists && state == FileResult::Missing) {
            reject_deleted(error);
            ok = false;
        } else if ((exists && (state != FileResult::Ok || latest != before)) ||
            (!exists && state != FileResult::Missing)) {
            error = "The destination changed. Use Save as to keep your edits.";
            std::printf("[SzpontEdit] Save rejected: destination changed\n");
            ok = false;
        } else if (exists && !same_file(current, expected)) {
            error = "The destination was replaced. Use Save as to keep your edits.";
            std::printf("[SzpontEdit] Save rejected: destination replaced\n");
            ok = false;
        } else if (exists && !same_ownership(current, expected)) {
            error = "The destination ownership changed. Use Save as to keep your edits.";
            std::printf("[SzpontEdit] Save rejected: destination ownership changed\n");
            ok = false;
        } else if (exists && (current.st_mode & 0777) != (expected.st_mode & 0777)) {
            error = "The destination permissions changed. Use Save as to keep your edits.";
            std::printf("[SzpontEdit] Save rejected: destination permissions changed\n");
            ok = false;
        }
    }
    struct stat written {};
    auto inspect_temporary = [&]() {
        if (fstat(fd, &written) != 0) return false;
        if (!exists || same_ownership(written, expected)) return true;
        error = "Saving would change file ownership. Use Save as to keep your edits.";
        std::printf("[SzpontEdit] Save rejected: temporary file ownership mismatch\n");
        return false;
    };
    // Never grant the destination's group permissions to a different group.
    if (ok && exists) ok = inspect_temporary() && fchmod(fd, expected.st_mode & 0777) == 0;
    if (ok) ok = fsync(fd) == 0 && inspect_temporary();
    if (close(fd) != 0) ok = false;
    if (!ok && error.empty()) error = "Could not write the document. The original was kept.";
    if (ok && rename(temporary.c_str(), path.c_str()) != 0) {
        ok = false;
        error = "The document could not replace the destination file.";
    }
    if (!ok) {
        unlink(temporary.c_str());
        return StoreResult::Rejected;
    }
    saved = written;
    return sync_document(path, error);
}

struct Destination {
    std::string path, before;
    struct stat expected {};
    FileResult state;

    explicit Destination(const std::string &name) : path(name), state(load_file(path, before, expected)) {}
};

struct Document {
    std::string path, saved;
    struct stat identity {};
    bool sync_pending{false};

    bool dirty(const std::string &text) const { return sync_pending || text != saved; }

    StoreResult save(const Destination &target, const std::string &text, std::string &error) {
        if (target.path == path) {
            if (target.state == FileResult::Missing) return reject_deleted(error);
            if (target.state != FileResult::Ok || target.before != saved) {
                error = "The file changed on disk. Use Save as to keep your edits.";
                std::printf("[SzpontEdit] Save rejected: file changed on disk\n");
                return StoreResult::Rejected;
            }
            if (!same_file(target.expected, identity)) {
                error = "The file was replaced on disk. Use Save as to keep your edits.";
                std::printf("[SzpontEdit] Save rejected: file replaced on disk\n");
                return StoreResult::Rejected;
            }
            if (!same_ownership(target.expected, identity)) {
                error = "File ownership changed. Use Save as to keep your edits.";
                std::printf("[SzpontEdit] Save rejected: file ownership changed on disk\n");
                return StoreResult::Rejected;
            }
            if ((target.expected.st_mode & 0777) != (identity.st_mode & 0777)) {
                error = "File permissions changed. Use Save as to keep your edits.";
                std::printf("[SzpontEdit] Save rejected: file permissions changed on disk\n");
                return StoreResult::Rejected;
            }
            if (sync_pending && text == saved) {
                auto result = sync_document(path, error);
                sync_pending = result == StoreResult::SyncPending;
                return result;
            }
        } else if (target.state != FileResult::Ok && target.state != FileResult::Missing) {
            error = "The destination is unavailable for saving.";
            return StoreResult::Rejected;
        }
        auto result = store_file(target.path, text, target.state == FileResult::Ok,
                                 target.before, target.expected, identity, error);
        if (result != StoreResult::Rejected) {
            path = target.path;
            saved = text;
            sync_pending = result == StoreResult::SyncPending;
        }
        return result;
    }
};

#ifndef SZPONTEDIT_DOCUMENT_ONLY
class Editor;

class EditorWindow final : public Window {
public:
    EditorWindow() : Window({ui_px(707), ui_px(492)}, "Text Editor") {}
    Editor *editor{nullptr};
protected:
    void on_key_down(KeyEvent &event) override;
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
            if (!dirty() || allow_close_) {
                if (picker_ && picker_->is_visible()) picker_->close();
                return true;
            }
            confirm_discard([this]() { allow_close_ = true; window_.close(); });
            return false;
        });
    }

    void open_initial(const std::string &argument) {
        char cwd[256]{};
        if (!argument.empty() && argument.front() != '/' && getcwd(cwd, sizeof(cwd)))
            open_file(std::string(cwd) + "/" + argument);
        else if (!argument.empty()) open_file(argument);
    }

    void focus_editor() { text_->set_focus(); }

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

    void choose_file(bool save) {
        if (picker_ && picker_->is_visible()) picker_->close();
        picker_ = std::make_shared<FilePicker>(save ? "Save Document" : "Open Document", save, document_.path, &window_);
        picker_->on_path.connect([this, save](const std::string &selected) {
            if (save) save_to(selected);
            else open_file(selected);
        });
        picker_->show();
    }

    void open_file(const std::string &path) {
        std::string contents;
        struct stat opened {};
        auto result = load_file(path, contents, opened);
        if (result != FileResult::Ok || !Utf8::valid(contents)) {
            if (result == FileResult::TooLarge) status("The file exceeds the 2 MiB editor limit.", true);
            else if (result == FileResult::Ok) status("This file is not a UTF-8 text document.", true);
            else status("The document could not be opened.", true);
            return;
        }
        document_ = {path, contents, opened};
        text_->set_text(std::move(contents));
        title();
        status("UTF-8");
        focus_editor();
        std::printf("[SzpontEdit] Document opened\n");
    }

    void save_document(bool choose) {
        if (choose || document_.path.empty()) choose_file(true);
        else save_to(document_.path);
    }

    void save_to(const std::string &destination) {
        Destination target(destination);
        bool confirm = destination != document_.path && target.state == FileResult::Ok;
        auto write = [this, target = std::move(target)]() {
            std::string error;
            auto result = document_.save(target, text_->text(), error);
            title();
            if (result == StoreResult::Saved) status("Saved");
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

void EditorWindow::on_key_down(KeyEvent &event) {
    if (editor) editor->shortcut(event);
}

#endif
} // namespace

#ifndef SZPONTEDIT_DOCUMENT_ONLY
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
#endif
