#include <SzpontUI/Widgets/Controls.hpp>
#include <SzpontUI/Gfx/Artwork.hpp>
#include <SzpontUI/Theme/Theme.hpp>
#include <X11/keysym.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <SzpontUI/Platform/X11Backend.hpp>
#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

namespace SzpontUI {

ListBox::ListBox() : Widget("ListBox") {
    set_focusable(true);
}

void ListBox::set_entries(std::vector<ListEntry> entries, bool preserve_view) {
    entries_ = std::move(entries);
    if (preserve_view) {
        if (selected_ >= static_cast<int>(entries_.size())) selected_ = -1;
        update();
    } else {
        first_ = 0;
        set_selected(entries_.empty() ? -1 : 0);
    }
}

void ListBox::set_grid(bool grid) {
    grid_ = grid;
    first_ = 0;
    set_selected(selected_);
}

int ListBox::columns() const { return grid_ ? std::max(1, width() / ui_px(114)) : 1; }

int ListBox::row_height() const {
    return grid_ ? ui_px(92) : ThemeManager::instance().control_height() + ui_px(4);
}
int ListBox::visible_rows() const { return std::max(1, height() / row_height()); }

void ListBox::set_selected(int index, bool notify) {
    if (entries_.empty()) selected_ = -1;
    else selected_ = std::clamp(index, -1, static_cast<int>(entries_.size()) - 1);
    if (selected_ >= 0) {
        int row = selected_ / columns();
        if (row < first_) first_ = row;
        if (row >= first_ + visible_rows()) first_ = row - visible_rows() + 1;
    }
    update();
    if (notify && selected_ >= 0) on_selected(selected_);
}

void ListBox::move_selection(int offset) {
    if (!entries_.empty()) set_selected(std::max(0, selected_ + offset), true);
}

void ListBox::activate_selection() {
    if (selected_ >= 0) on_activated(selected_);
}

void ListBox::on_paint(Painter &painter) {
    auto &theme = current_theme();
    const Rect frame{0, 0, width(), height()};
    painter.fill_rounded_rect(frame, theme.corner_radius_input(), theme.control_bg());
    int line = row_height();
    int padding = ThemeManager::instance().spacing();
    int cols = columns(), cell_width = width() / cols;
    int rows = (static_cast<int>(entries_.size()) + cols - 1) / cols;
    first_ = std::clamp(first_, 0, std::max(0, rows - visible_rows()));
    for (int i = first_ * cols; i < static_cast<int>(entries_.size()); ++i) {
        int y = (i / cols - first_) * line, cell_x = (i % cols) * cell_width;
        if (y + line > height() && y > 0) break;
        const auto &entry = entries_[i];
        Rect row{cell_x + 2, y + 2, cell_width - 4, line - 4};
        if (i == selected_) painter.fill_rounded_rect(row, theme.corner_radius_input(), theme.surface_active());
        if (grid_) {
            int side = ui_px(32), ix = cell_x + (cell_width - side) / 2;
            if (entry.icon == ":folder" || entry.icon == ":file")
                draw_symbol(painter, entry.icon == ":folder" ? Symbol::Folder : Symbol::File,
                            {ix, y + ui_px(12), side, side}, theme.accent());
            else
                painter.draw_bitmap({ix, y + ui_px(10)}, app_icon(entry.icon, entry.icon, side));
            painter.push_clip(row);
            painter.draw_text({row.x + 3, y + ui_px(50), row.width - 6, ui_px(20)}, entry.title,
                              theme.caption_font(), theme.text_primary(), TextAlignment::Center);
            painter.draw_text({row.x + 3, y + ui_px(70), row.width - 6, ui_px(16)}, entry.detail,
                              theme.caption_font(), theme.text_secondary(), TextAlignment::Center);
            painter.pop_clip();
            continue;
        }
        int x = padding + 2;
        if (entry.icon == ":folder" || entry.icon == ":file") {
            draw_symbol(painter, entry.icon == ":folder" ? Symbol::Folder : Symbol::File,
                        {x, y + (line - ui_px(20)) / 2, ui_px(20), ui_px(20)}, theme.accent());
            x += ui_px(28);
        } else if (!entry.icon.empty()) {
            int side = ui_px(24);
            painter.draw_bitmap({x, y + (line - side) / 2}, app_icon(entry.icon, entry.icon, side));
            x += side + padding;
        }
        int text_height = entry.detail.empty() ? line : line / 2 + 3;
        painter.draw_text({x, y, width() - x - padding, text_height}, entry.title,
                          theme.default_font(), theme.text_primary());
        if (!entry.detail.empty())
            painter.draw_text({x, y + line / 2, width() - x - padding, line / 2}, entry.detail,
                              theme.caption_font(), theme.text_secondary());
    }
    if (rows > visible_rows()) {
        int length = std::max(ui_px(12), height() * visible_rows() / rows);
        int offset = (height() - length) * first_ / std::max(1, rows - visible_rows());
        painter.fill_rounded_rect({width() - ui_px(5), offset + 2, ui_px(3), length - 4},
                                  ui_px(2), theme.control_border());
    }
    painter.draw_rounded_rect(frame, theme.corner_radius_input(),
                              is_focused() ? theme.accent() : theme.control_border(), is_focused() ? 2 : 1);
}

void ListBox::on_key_down(KeyEvent &event) {
    switch (event.keysym()) {
        case XK_Left: if (!grid_) return; move_selection(-1); break;
        case XK_Right: if (!grid_) return; move_selection(1); break;
        case XK_Up: move_selection(-columns()); break;
        case XK_Down: move_selection(columns()); break;
        case XK_Page_Up: move_selection(-visible_rows() * columns()); break;
        case XK_Page_Down: move_selection(visible_rows() * columns()); break;
        case XK_Home: set_selected(0, true); break;
        case XK_End: set_selected(static_cast<int>(entries_.size()) - 1, true); break;
        case XK_Return:
        case XK_KP_Enter:
        case XK_space: activate_selection(); break;
        default: return;
    }
    event.accept();
}

void ListBox::on_mouse_down(MouseEvent &event) {
    if (event.button() != MouseButton::Left) return;
    int cols = columns(), cell = std::max(1, width() / cols);
    int index = (first_ + event.y() / row_height()) * cols + std::clamp(event.x() / cell, 0, cols - 1);
    if (index >= static_cast<int>(entries_.size())) return;
    if (index == selected_) activate_selection();
    else set_selected(index, true);
}

void ListBox::on_mouse_wheel(MouseEvent &event) {
    int cols = columns();
    int rows = (static_cast<int>(entries_.size()) + cols - 1) / cols;
    first_ = std::clamp(first_ + event.wheel() * 2, 0, std::max(0, rows - visible_rows()));
    event.accept();
    update();
}

DialogPanel::DialogPanel() : Widget("DialogPanel"),
    alternative_(std::make_shared<Button>()),
    cancel_(std::make_shared<Button>("Cancel")), confirm_(std::make_shared<Button>()) {
    add_child(cancel_);
    add_child(alternative_);
    alternative_->set_visible(false);
    alternative_->on_click.connect([this]() {
        auto callback = std::move(alternate_callback_);
        dismiss();
        if (callback) callback();
    });
    add_child(confirm_);
    cancel_->on_click.connect([this]() { dismiss(); });
    confirm_->set_style(ButtonStyle::Primary);
    confirm_->on_click.connect([this]() {
        auto callback = std::move(callback_);
        dismiss();
        if (callback) callback();
    });
    set_visible(false);
}

void DialogPanel::present(std::string title, std::string message, std::string action,
                          std::function<void()> callback, std::string alternative,
                          std::function<void()> alternate_callback) {
    title_ = std::move(title);
    message_ = std::move(message);
    callback_ = std::move(callback);
    alternate_callback_ = std::move(alternate_callback);
    alternative_->set_text(std::move(alternative));
    alternative_->set_visible(bool(alternate_callback_));
    confirm_->set_text(std::move(action));
    set_visible(true);
    arrange(bounds());
    if (auto *win = window()) win->set_focus_scope(this);
    cancel_->set_focus();
    update();
}

void DialogPanel::dismiss() {
    if (!is_visible()) return;
    update();
    set_visible(false);
    if (auto *win = window()) {
        win->set_focus_scope(nullptr);
        win->set_focused_widget(nullptr);
    }
    callback_ = {};
    alternate_callback_ = {};
    on_dismissed();
}

void DialogPanel::arrange(Rect bounds) {
    Widget::arrange(bounds);
    int width = std::min(bounds.width - ui_px(24), ui_px(460));
    int height = std::min(bounds.height, ui_px(180));
    card_ = {(bounds.width - width) / 2, (bounds.height - height) / 2, width, height};
    int button_height = ThemeManager::instance().control_height();
    int x = card_.x + ui_px(20);
    int y = card_.bottom() - button_height - ui_px(16);
    int count = alternate_callback_ ? 3 : 2;
    int button_width = (card_.width - ui_px(40) - (count - 1) * ui_px(8)) / count;
    cancel_->set_bounds({x, y, button_width, button_height});
    if (alternate_callback_) {
        x += button_width + ui_px(8);
        alternative_->set_bounds({x, y, button_width, button_height});
    }
    confirm_->set_bounds({x + button_width + ui_px(8), y, button_width, button_height});
}

void DialogPanel::on_paint(Painter &painter) {
    const auto &theme = current_theme();
    painter.fill_rect({0, 0, width(), height()}, Color(0, 0, 0, 112));
    painter.fill_rounded_rect(card_, theme.corner_radius_card(), theme.surface());
    painter.draw_rounded_rect(card_, theme.corner_radius_card(), theme.surface_border());
    painter.draw_text({card_.x + ui_px(20), card_.y + ui_px(13), card_.width - ui_px(40), ui_px(38)},
                      title_, theme.title_font(), theme.text_primary());
    auto split = message_.find('\n');
    painter.draw_text({card_.x + ui_px(20), card_.y + ui_px(53), card_.width - ui_px(40), ui_px(24)},
                      message_.substr(0, split), theme.default_font(), theme.text_secondary());
    if (split != std::string::npos) {
        painter.draw_text({card_.x + ui_px(20), card_.y + ui_px(77), card_.width - ui_px(40), ui_px(24)},
                          message_.substr(split + 1), theme.default_font(), theme.text_secondary());
    }
}

void DialogPanel::on_key_down(KeyEvent &event) {
    if (event.keysym() == XK_Escape) { dismiss(); event.accept(); }
}

struct FilePicker::Content : Widget {
    FilePicker &picker;
    bool save;
    std::string directory;
    std::string status;
    std::shared_ptr<TextBox> path{std::make_shared<TextBox>()};
    std::shared_ptr<ListBox> files{std::make_shared<ListBox>()};
    std::shared_ptr<Button> up{std::make_shared<Button>("Up")};
    std::shared_ptr<Button> cancel{std::make_shared<Button>("Cancel")};
    std::shared_ptr<Button> apply;
    std::vector<std::pair<std::string, bool>> entries;

    Content(FilePicker &parent, bool save_mode, const std::string &initial)
        : Widget("FilePicker"), picker(parent), save(save_mode),
          apply(std::make_shared<Button>(save ? "Save" : "Open")) {
        add_child(path);
        add_child(up);
        add_child(files);
        add_child(cancel);
        add_child(apply);
        apply->set_style(ButtonStyle::Primary);
        apply->on_click.connect([this]() { submit(); });
        cancel->on_click.connect([this]() { picker.close(); });
        path->on_return_pressed.connect([this](const std::string &) { submit(); });
        up->on_click.connect([this]() { browse(parent_dir(directory)); });
        files->on_selected.connect([this](int index) { path->set_text(join(entries[index].first)); });
        files->on_activated.connect([this](int index) {
            path->set_text(join(entries[index].first));
            submit();
        });
        char cwd[256]{};
        const char *home = getenv("HOME");
        auto start = initial;
        if (start.empty()) start = home && *home == '/' ? home : "/";
        if (start.front() != '/') {
            if (getcwd(cwd, sizeof(cwd))) start = std::string(cwd) + "/" + start;
            else start = "/" + start;
        }
        struct stat info {};
        const bool folder = stat(start.c_str(), &info) == 0 && S_ISDIR(info.st_mode);
        browse(folder ? start : parent_dir(start));
        if (!folder) path->set_text(start);
    }

    std::string join(const std::string &name) const {
        return directory == "/" ? directory + name : directory + "/" + name;
    }

    static std::string parent_dir(const std::string &value) {
        auto slash = value.find_last_of('/');
        return slash == 0 || slash == std::string::npos ? "/" : value.substr(0, slash);
    }

    void browse(std::string next) {
        DIR *dir = opendir(next.c_str());
        if (!dir) { status = "This folder could not be opened."; update(); return; }
        while (next.size() > 1 && next.back() == '/') next.pop_back();
        directory = std::move(next);
        entries.clear();
        while (auto *entry = readdir(dir)) {
            std::string name(entry->d_name);
            if (name == "." || name == "..") continue;
            struct stat info {};
            if (stat(join(name).c_str(), &info) != 0) continue;
            if (S_ISDIR(info.st_mode) || S_ISREG(info.st_mode))
                entries.emplace_back(std::move(name), S_ISDIR(info.st_mode));
        }
        closedir(dir);
        std::sort(entries.begin(), entries.end(), [](const auto &a, const auto &b) {
            return a.second != b.second ? a.second : a.first < b.first;
        });
        std::vector<ListEntry> rows;
        for (const auto &entry : entries)
            rows.push_back({entry.first, {}, entry.second ? ":folder" : ":file"});
        files->set_entries(std::move(rows));
        files->set_selected(-1);
        path->set_text(directory == "/" ? directory : directory + "/");
        status.clear();
        update();
    }

    void submit() {
        auto value = path->text();
        if (value.empty()) return;
        if (value.front() != '/') value = join(value);
        struct stat info {};
        if (stat(value.c_str(), &info) == 0) {
            if (S_ISDIR(info.st_mode)) { browse(value); return; }
            if (!S_ISREG(info.st_mode)) { status = "Choose a regular file."; update(); return; }
        } else if (!save) {
            status = "The selected file could not be opened.";
            update();
            return;
        }
        picker.close();
        picker.on_path(value);
    }

    void arrange(Rect bounds) override {
        Widget::arrange(bounds);
        int gap = ui_px(12);
        int button = ui_px(92);
        int row = ThemeManager::instance().control_height();
        path->set_bounds({gap, gap, width() - gap * 3 - button, row});
        up->set_bounds({width() - button - gap, gap, button, row});
        files->set_bounds({gap, row + gap * 2, width() - gap * 2, height() - row * 2 - gap * 4});
        cancel->set_bounds({width() - button * 2 - gap * 2, height() - row - gap, button, row});
        apply->set_bounds({width() - button - gap, height() - row - gap, button, row});
    }

    void on_paint(Painter &painter) override {
        auto &theme = current_theme();
        painter.draw_text({ui_px(12), height() - ui_px(44), width() - ui_px(220), ui_px(36)},
                          status, theme.caption_font(), theme.danger());
    }
};

FilePicker::FilePicker(std::string title, bool save, const std::string &initial, Window *parent)
    : Window({ui_px(520), ui_px(380)}, std::move(title)),
      content_(std::make_shared<Content>(*this, save, initial)) {
    set_root_widget(content_);
    content_->path->set_focus();
    auto *handle = static_cast<X11WindowData *>(backend_handle());
    auto *owner = parent ? static_cast<X11WindowData *>(parent->backend_handle()) : nullptr;
    auto *display = X11Backend::instance().display();
    if (handle && display) {
        if (owner) XSetTransientForHint(display, handle->x_win, owner->x_win);
        Atom kind = static_cast<Atom>(X11Backend::instance().atom_net_wm_window_type_dialog());
        Atom property = static_cast<Atom>(X11Backend::instance().atom_net_wm_window_type());
        XChangeProperty(display, handle->x_win, property, XA_ATOM, 32, PropModeReplace,
                        reinterpret_cast<const unsigned char *>(&kind), 1);
        // Publish modality before the first MapRequest.
        Atom state_property = XInternAtom(display, "_NET_WM_STATE", False);
        Atom modal_state = XInternAtom(display, "_NET_WM_STATE_MODAL", False);
        XChangeProperty(display, handle->x_win, state_property, XA_ATOM, 32, PropModeReplace,
                        reinterpret_cast<const unsigned char *>(&modal_state), 1);
        XClassHint hint{};
        if (owner && XGetClassHint(display, owner->x_win, &hint)) {
            XSetClassHint(display, handle->x_win, &hint);
            if (hint.res_name) XFree(hint.res_name);
            if (hint.res_class) XFree(hint.res_class);
        }
    }
}

Switch::Switch(std::string text, bool checked)
    : Widget("Switch"), text_(std::move(text)), checked_(checked) {
    set_focusable(true);
}

void Switch::set_text(std::string text) {
    text_ = std::move(text);
    update();
}

void Switch::set_checked(bool checked, bool notify) {
    if (checked_ == checked) return;
    checked_ = checked;
    if (notify) on_toggled(checked_);
    update();
}

Size Switch::measure(Size) {
    BitmapSurface dummy(1, 1);
    Painter painter(dummy);
    Size ts = painter.measure_text(text_, current_theme().default_font());
    int tw = ui_px(42);
    return Size{tw + (text_.empty() ? 0 : ui_px(10) + ts.width),
                std::max(ThemeManager::instance().control_height(), ui_px(28))};
}

void Switch::on_paint(Painter &painter) {
    auto &theme = current_theme();
    const int track_w = ui_px(42);
    const int track_h = ui_px(22);
    const int track_y = (height() - track_h) / 2;
    const int track_x = text_.empty() ? 0 : width() - track_w;
    Rect track{track_x, track_y, track_w, track_h};

    if (!text_.empty()) {
        painter.draw_text({0, 0, std::max(0, track_x - ui_px(10)), height()}, text_,
                          theme.default_font(), is_enabled() ? theme.text_primary() : theme.text_muted(),
                          TextAlignment::Left, VerticalAlignment::Center);
    }

    Color bg = checked_ ? theme.accent() : theme.control_bg();
    Color border = is_focused() ? theme.accent_hover() : (checked_ ? theme.accent() : theme.control_border());
    painter.fill_rounded_rect(track, track_h / 2, is_enabled() ? bg : bg.with_opacity(0.5f));
    painter.draw_rounded_rect(track, track_h / 2, border, is_focused() ? ui_px(2) : 1);

    int pad = std::max(2, ui_px(3));
    int knob = track_h - 2 * pad;
    int kx = checked_ ? track.right() - pad - knob : track.x + pad;
    Color knob_col = checked_ ? theme.accent_text() : theme.text_secondary();
    painter.fill_rounded_rect({kx, track_y + pad, knob, knob}, knob / 2, knob_col);
}

void Switch::on_mouse_down(MouseEvent &event) {
    if (event.button() == MouseButton::Left && is_enabled()) {
        set_focus();
        set_checked(!checked_, true);
    }
}

void Switch::on_key_down(KeyEvent &event) {
    if (is_enabled() && (event.keysym() == XK_space || event.keysym() == XK_Return || event.keysym() == XK_KP_Enter)) {
        event.accept();
        set_checked(!checked_, true);
    }
}

SegmentedControl::SegmentedControl() : Widget("SegmentedControl") {
    set_focusable(true);
}

void SegmentedControl::set_options(std::vector<std::string> options) {
    options_ = std::move(options);
    if (options_.empty()) selected_ = -1;
    else selected_ = std::clamp(selected_, 0, static_cast<int>(options_.size()) - 1);
    hovered_ = -1;
    update();
}

void SegmentedControl::set_selected(int index, bool notify) {
    if (options_.empty()) { selected_ = -1; return; }
    int clamped = std::clamp(index, 0, static_cast<int>(options_.size()) - 1);
    if (selected_ == clamped) return;
    selected_ = clamped;
    if (notify) on_selected(selected_);
    update();
}

Size SegmentedControl::measure(Size) {
    return Size{ui_px(240), ThemeManager::instance().control_height()};
}

void SegmentedControl::on_paint(Painter &painter) {
    auto &theme = current_theme();
    Rect bounds{0, 0, width(), height()};
    int r = theme.corner_radius_button();
    painter.fill_rounded_rect(bounds, r, theme.control_bg());

    const int n = static_cast<int>(options_.size());
    if (n > 0) {
        const int pad = ui_px(3);
        const int inner_w = std::max(1, width() - 2 * pad);
        const int seg_h = std::max(1, height() - 2 * pad);
        for (int i = 0; i < n; ++i) {
            int x0 = pad + (inner_w * i) / n;
            int x1 = pad + (inner_w * (i + 1)) / n;
            Rect cell{x0, pad, std::max(1, x1 - x0), seg_h};
            bool is_sel = (i == selected_);
            if (is_sel) {
                painter.fill_rounded_rect(cell, std::max(2, r - pad), theme.accent());
            } else if (i == hovered_) {
                painter.fill_rounded_rect(cell, std::max(2, r - pad), theme.surface_hover());
            }
            painter.push_clip(cell);
            painter.draw_text(cell, options_[i], theme.default_font(),
                              is_sel ? theme.accent_text() : theme.text_primary(),
                              TextAlignment::Center, VerticalAlignment::Center);
            painter.pop_clip();
        }
    }

    painter.draw_rounded_rect(bounds, r, is_focused() ? theme.accent() : theme.control_border(),
                              is_focused() ? ui_px(2) : 1);
}

void SegmentedControl::on_mouse_down(MouseEvent &event) {
    if (event.button() != MouseButton::Left || !is_enabled() || options_.empty()) return;
    set_focus();
    int n = static_cast<int>(options_.size());
    int idx = std::clamp((event.x() * n) / std::max(1, width()), 0, n - 1);
    set_selected(idx, true);
}

void SegmentedControl::on_mouse_move(MouseEvent &event) {
    if (options_.empty()) return;
    int n = static_cast<int>(options_.size());
    int idx = std::clamp((event.x() * n) / std::max(1, width()), 0, n - 1);
    if (idx != hovered_) { hovered_ = idx; update(); }
}

void SegmentedControl::on_mouse_leave(MouseEvent &) {
    if (hovered_ != -1) { hovered_ = -1; update(); }
}

void SegmentedControl::on_key_down(KeyEvent &event) {
    if (!is_enabled() || options_.empty()) return;
    if (event.keysym() == XK_Left) {
        set_selected(std::max(0, selected_ - 1), true);
        event.accept();
    } else if (event.keysym() == XK_Right) {
        set_selected(std::min(static_cast<int>(options_.size()) - 1, selected_ + 1), true);
        event.accept();
    }
}

ScrollView::ScrollView() : Widget("ScrollView") {}

void ScrollView::set_content(std::shared_ptr<Widget> content) {
    if (content_) remove_child(content_);
    content_ = std::move(content);
    if (content_) add_child(content_);
    scroll_y_ = 0;
    sync_content_bounds();
    update();
}

void ScrollView::set_content_height(int h) {
    content_height_ = std::max(0, h);
    scroll_y_ = std::clamp(scroll_y_, 0, max_scroll_y());
    sync_content_bounds();
    update();
}

int ScrollView::max_scroll_y() const {
    return std::max(0, content_height_ - height());
}

int ScrollView::scrollbar_gutter() const {
    return ui_px(10);
}

int ScrollView::viewport_width() const {
    return std::max(1, width() - scrollbar_gutter());
}

void ScrollView::set_scroll_y(int y) {
    int next = std::clamp(y, 0, max_scroll_y());
    if (next == scroll_y_) return;
    scroll_y_ = next;
    sync_content_bounds();
    update();
}

void ScrollView::sync_content_bounds() {
    if (!content_) return;
    int h = std::max(height(), content_height_);
    content_->arrange({0, -scroll_y_, viewport_width(), h});
}

void ScrollView::arrange(Rect bounds) {
    Widget::arrange(bounds);
    scroll_y_ = std::clamp(scroll_y_, 0, max_scroll_y());
    sync_content_bounds();
}

Rect ScrollView::thumb_rect() const {
    int max_s = max_scroll_y();
    if (max_s <= 0 || content_height_ <= 0 || height() <= 0) return {};
    int track_h = std::max(1, height() - ui_px(8));
    int thumb_h = std::clamp(track_h * height() / content_height_, ui_px(24), track_h);
    int thumb_y = ui_px(4) + (track_h - thumb_h) * scroll_y_ / std::max(1, max_s);
    int bar_w = ui_px(5);
    return {width() - bar_w - ui_px(2), thumb_y, bar_w, thumb_h};
}

void ScrollView::on_paint(Painter &painter) {
    if (max_scroll_y() <= 0) return;
    auto &theme = current_theme();
    Rect thumb = thumb_rect();
    if (thumb.is_empty()) return;
    Color track_col = theme.surface_border().with_opacity(0.25f);
    painter.fill_rounded_rect({thumb.x, ui_px(4), thumb.width, std::max(1, height() - ui_px(8))},
                              thumb.width / 2, track_col);
    painter.fill_rounded_rect(thumb, thumb.width / 2,
                              dragging_thumb_ ? theme.accent() : theme.control_border());
}

void ScrollView::on_mouse_down(MouseEvent &event) {
    if (event.button() != MouseButton::Left || max_scroll_y() <= 0) return;
    if (event.x() >= width() - scrollbar_gutter() - ui_px(4)) {
        Rect thumb = thumb_rect();
        if (thumb.contains(event.pos())) {
            dragging_thumb_ = true;
            drag_start_y_ = event.y();
            drag_start_scroll_ = scroll_y_;
        } else {
            int track_h = std::max(1, height() - ui_px(8));
            float ratio = std::clamp(static_cast<float>(event.y() - ui_px(4)) / track_h, 0.0f, 1.0f);
            set_scroll_y(static_cast<int>(ratio * max_scroll_y()));
        }
        update();
    }
}

void ScrollView::on_mouse_move(MouseEvent &event) {
    if (!dragging_thumb_) return;
    int max_s = max_scroll_y();
    Rect thumb = thumb_rect();
    int usable = std::max(1, height() - ui_px(8) - thumb.height);
    int dy = event.y() - drag_start_y_;
    set_scroll_y(drag_start_scroll_ + dy * max_s / usable);
}

void ScrollView::on_mouse_up(MouseEvent &event) {
    if (dragging_thumb_ && event.button() == MouseButton::Left) {
        dragging_thumb_ = false;
        update();
    }
}

void ScrollView::on_mouse_wheel(MouseEvent &event) {
    if (max_scroll_y() <= 0) return;
    set_scroll_y(scroll_y_ + event.wheel() * ui_px(36));
    event.accept();
}

} // namespace SzpontUI
