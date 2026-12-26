#include "Shell.hpp"
#include <SzpontSession/session_clock.hpp>
#include "RoundedShape.hpp"
#include "WindowManager.hpp"
#include <X11/keysym.h>
#include <cctype>
#include <ctime>
#include <cstdio>

namespace SzpontDesktop {
using namespace SzpontUI;

static void shape_popup_window(SzpontUI::Window &window, int radius) {
    auto &backend = X11Backend::instance();
    auto *handle = static_cast<X11WindowData *>(window.backend_handle());
    if (!handle || !backend.display()) return;
    int event = 0, error = 0;
    if (!XShapeQueryExtension(backend.display(), &event, &error)) return;
    apply_rounded_shape(backend.display(), handle->x_win, window.width(), window.height(), radius, true, true);
}

void focus_popup(SzpontUI::Window &window) {
    auto &backend = X11Backend::instance();
    auto *handle = static_cast<X11WindowData *>(window.backend_handle());
    if (!handle) return;
    XRaiseWindow(backend.display(), handle->x_win);
    XSetInputFocus(backend.display(), handle->x_win, RevertToPointerRoot, CurrentTime);
    XFlush(backend.display());
}

RecoveryWindow::RecoveryWindow(WindowManager &wm)
    : Window({1, 1}, "Application recovery"), wm_(wm),
      wait_(std::make_shared<Button>("Keep waiting")), cancel_(std::make_shared<Button>("Cancel")),
      force_(std::make_shared<Button>("Force quit…")) {
    set_override_redirect(true);
    set_visible(false);
    add_child(wait_);
    add_child(cancel_);
    add_child(force_);
    force_->set_style(ButtonStyle::Danger);
    set_close_guard([this] { resolve(RecoveryAction::Cancel); return false; });
    cancel_->on_click.connect([this] { resolve(RecoveryAction::Cancel); });
    wait_->on_click.connect([this] { resolve(RecoveryAction::Wait); });
    force_->on_click.connect([this] {
        if (!confirming_) {
            confirming_ = true;
            force_->set_text("Quit now");
            cancel_->set_focus();
            update();
            return;
        }
        resolve(RecoveryAction::Force);
    });
}

void RecoveryWindow::resolve(RecoveryAction action) {
    wm_.resolve_close(serial_, action);
    serial_ = 0;
    hide();
}

void RecoveryWindow::review() {
    auto *client = wm_.expired_close(serial_);
    if (!client) {
        if (serial_) resolve(RecoveryAction::Cancel);
        return;
    }
    const Rect area = wm_.workarea();
    const int pad = ui_px(12);
    const Size desired{std::min(ui_px(468), area.width), std::min(ui_px(150), area.height)};
    if (size() != desired) resize(desired);
    const Point origin{std::max(area.x, area.right() - width() - pad),
                       std::max(area.y, area.bottom() - height() - pad)};
    if (pos() != origin) set_position(origin);
    if (!serial_) {
        const auto &watch = client->close_watch;
        serial_ = watch.serial;
        title_ = client->title;
        detail_ = !watch.delete_sent ? "This app does not support normal closing." :
                  watch.ping_time ? "The application is not responding." :
                                    "Still open. Check for a save prompt.";
        confirming_ = false;
        force_->set_text("Force quit…");
        show();
        wait_->set_focus();
    } else if (client != wm_.focused_client()) return;
    // Raise without taking X input focus or grabbing input from other apps.
    if (auto *handle = static_cast<X11WindowData *>(backend_handle()))
        XRaiseWindow(X11Backend::instance().display(), handle->x_win);
}

void RecoveryWindow::on_resize(ResizeEvent &event) {
    Window::on_resize(event);
    int pad = ui_px(12), row = ThemeManager::instance().control_height();
    int w = (width() - 4 * pad) / 3, x = pad;
    for (auto &button : {wait_, cancel_, force_}) {
        button->set_bounds({x, height() - pad - row, w, row});
        x += w + pad;
    }
}

void RecoveryWindow::on_paint(Painter &painter) {
    auto &theme = current_theme();
    painter.fill_rect({0, 0, width(), height()}, theme.surface());
    int pad = ui_px(12), w = width() - 2 * pad;
    Rect heading{pad, ui_px(8), w, ui_px(26)};
    painter.push_clip(heading);
    painter.draw_text(heading, title_, theme.title_font(), theme.text_primary());
    painter.pop_clip();
    painter.draw_text({pad, ui_px(38), w, ui_px(24)},
                      confirming_ ? "Force quit all windows of this app?" : detail_,
                      theme.default_font(), theme.text_primary());
    painter.draw_text({pad, ui_px(64), w, ui_px(22)}, "Forcing quit may lose unsaved changes.",
                      theme.caption_font(), theme.danger());
}

void RecoveryWindow::on_key_down(KeyEvent &event) {
    if (event.keysym() == XK_Escape) resolve(RecoveryAction::Cancel);
}

PanelWindow::PanelWindow(WindowManager &wm)
    : Window({960, 48}, "Szpont Taskbar"), wm_(wm), recovery_(wm), group_(*this) {
    set_override_redirect(true);
    set_visible(false);
    update_time();
}

void PanelWindow::report(std::string message) {
    message_ = std::move(message);
    message_until_ = time(nullptr) + 4;
    update();
}

void PanelWindow::set_launcher_active(bool active) {
    if (launcher_active_ == active) return;
    launcher_active_ = active;
    update();
}

void PanelWindow::set_session_active(bool active) {
    if (session_active_ == active) return;
    session_active_ = active;
    update();
}

int PanelWindow::launcher_anchor_x() const {
    return pos().x + start_rect_.x + start_rect_.width / 2;
}

int PanelWindow::panel_right_x() const {
    return pos().x + width();
}

void PanelWindow::update_time() {
    recovery_.review();
    auto now = time(nullptr);
    SessionClock clock(now);
    if (!message_.empty() && now >= message_until_) {
        message_.clear();
        update();
    }
    if (clock_time_ == clock.time && clock_date_ == clock.short_date) return;
    clock_time_ = clock.time;
    clock_date_ = clock.short_date;
    invalidate_window(clock_rect_);
}

void PanelWindow::shape() {
    int radius = std::min(height() / 2, ui_px(14));
    shape_popup_window(*this, radius);
}

// StartupWMClass is an alias for matching windows, not a persistent pin ID.
static const XdgApp *catalog_entry(const AppCatalog &apps, const std::string &id) {
    auto it = std::find_if(apps->begin(), apps->end(), [&](const auto &app) { return app.id == id; });
    return it == apps->end() ? nullptr : &*it;
}

void PanelWindow::refresh(Size screen, const DesktopConfig &config, AppCatalog apps) {
    if (apps_ != apps) hovered_item_ = -1;
    apps_ = std::move(apps);
    align_ = config.taskbar_align == "left" ? "left" : "center";

    items_.clear();
    for (const auto &id : config.pinned_apps) {
        const auto *app = catalog_entry(apps_, id);
        if (app) items_.push_back({app->id, app->name, app->icon, true, {}});
    }
    for (const auto &entry : wm_.clients()) {
        if (entry->owner) continue;
        auto *root = entry.get();
        const auto *app = XdgRegistry::find_by_id(*apps_, root->app_id);
        auto id = app ? app->id : root->app_id;
        if (id.empty()) id = std::to_string(root->client);
        auto item = std::find_if(items_.begin(), items_.end(), [&](const Item &i) { return i.id == id; });
        if (item == items_.end()) {
            items_.push_back({id, app ? app->name : root->title, app ? app->icon : "", false, {}});
            item = std::prev(items_.end());
        }
        item->windows.push_back({root->client, root->frame});
    }

    int margin_x = ui_px(12);
    int margin_bottom = ui_px(10);
    int panel_h = std::min(ui_px(std::clamp(config.panel_height, 34, 64)),
                           std::max(ui_px(34), screen.height / 5));
    int panel_w = std::max(ui_px(320), screen.width - 2 * margin_x);
    resize({panel_w, panel_h});
    set_position({(screen.width - panel_w) / 2, screen.height - margin_bottom - panel_h});
    update_layout();
    shape();
    if (!is_visible()) show();
    group_.refresh();
    update();
}

void PanelWindow::update_layout() {
    const int pad_x = ui_px(8);
    const int pad_y = ui_px(5);
    const int inner_h = std::max(ui_px(24), height() - 2 * pad_y);

    // Right system tray: clock + session pill
    int sess_w = ui_px(86);
    int clk_w = ui_px(height() >= ui_px(44) ? 100 : 144);
    session_rect_ = {width() - pad_x - sess_w, pad_y, sess_w, inner_h};
    clock_rect_ = {session_rect_.x - ui_px(8) - clk_w, pad_y, clk_w, inner_h};

    cell_w_ = std::clamp(height() - ui_px(4), ui_px(38), ui_px(50));
    int start_w = width() >= ui_px(560) ? ui_px(96) : cell_w_;
    int gap = ui_px(4);

    int left_bound = pad_x;
    int right_bound = std::max(left_bound + start_w, clock_rect_.x - ui_px(12));
    int avail_for_icons = std::max(0, right_bound - left_bound - start_w - ui_px(8));
    int max_visible = avail_for_icons > 0 ? std::max(0, (avail_for_icons + gap) / (cell_w_ + gap)) : 0;
    int visible_count = std::min(static_cast<int>(items_.size()), max_visible);
    first_ = std::clamp(first_, 0, std::max(0, static_cast<int>(items_.size()) - visible_count));
    visible_count = std::min(visible_count, static_cast<int>(items_.size()) - first_);

    int icons_w = visible_count > 0 ? visible_count * cell_w_ + (visible_count - 1) * gap : 0;
    int cluster_w = start_w + (icons_w > 0 ? ui_px(8) + icons_w : 0);

    int start_x = left_bound;
    if (align_ != "left") {
        int centered = (width() - cluster_w) / 2;
        start_x = std::clamp(centered, left_bound, std::max(left_bound, right_bound - cluster_w));
    }

    start_rect_ = {start_x, pad_y, start_w, inner_h};
    item_rects_.clear();
    int ix = start_rect_.right() + ui_px(8);
    for (int i = 0; i < visible_count; ++i) {
        item_rects_.push_back({ix, ui_px(4), cell_w_, height() - ui_px(8)});
        ix += cell_w_ + gap;
    }

    if (align_ != "left") {
        message_rect_ = {pad_x + ui_px(4), pad_y, std::max(0, start_x - pad_x - ui_px(14)), inner_h};
    } else {
        int msg_x = (item_rects_.empty() ? start_rect_.right() : item_rects_.back().right()) + ui_px(12);
        message_rect_ = {msg_x, pad_y, std::max(0, clock_rect_.x - msg_x - ui_px(10)), inner_h};
    }
}

void PanelWindow::on_resize(ResizeEvent &event) {
    Window::on_resize(event);
    update_layout();
}

void PanelWindow::on_paint(Painter &painter) {
    auto &theme = current_theme();
    int radius = std::min(height() / 2, ui_px(14));
    Rect area{0, 0, width(), height()};
    painter.fill_rect(area, theme.control_border());
    painter.fill_rounded_rect(area, radius, theme.surface());
    painter.draw_rounded_rect(area, radius, theme.control_border(), 1);

    // Optional left/status toast message or subtle desktop pill
    if (!message_.empty() && message_rect_.width > ui_px(48)) {
        painter.fill_rounded_rect(message_rect_, ui_px(8), theme.warning().with_opacity(0.14f));
        painter.draw_rounded_rect(message_rect_, ui_px(8), theme.warning().with_opacity(0.6f), 1);
        painter.draw_text(message_rect_.shrunk_by({ui_px(8), 0}), message_, theme.caption_font(),
                          theme.warning(), TextAlignment::Left, VerticalAlignment::Center);
    }

    // Start / Applications button
    {
        bool active = launcher_active_;
        Color bg = active ? theme.accent().with_opacity(0.18f)
                          : (hovered_start_ ? theme.surface_active() : theme.control_bg());
        Color border = active ? theme.accent() : theme.control_border();
        painter.fill_rounded_rect(start_rect_, theme.corner_radius_button(), bg);
        painter.draw_rounded_rect(start_rect_, theme.corner_radius_button(), border, 1);

        int sym_sz = ui_px(18);
        if (start_rect_.width >= ui_px(76)) {
            Rect icon_r{start_rect_.x + ui_px(10), start_rect_.y + (start_rect_.height - sym_sz) / 2,
                        sym_sz, sym_sz};
            draw_symbol(painter, Symbol::Apps, icon_r, active ? theme.accent() : theme.accent());
            Rect txt_r{icon_r.right() + ui_px(6), start_rect_.y,
                       std::max(10, start_rect_.right() - icon_r.right() - ui_px(10)), start_rect_.height};
            painter.draw_text(txt_r, "Start", theme.default_font().with_weight(FontWeight::Bold),
                              theme.text_primary(), TextAlignment::Left, VerticalAlignment::Center);
        } else {
            Rect icon_r{start_rect_.x + (start_rect_.width - sym_sz) / 2,
                        start_rect_.y + (start_rect_.height - sym_sz) / 2, sym_sz, sym_sz};
            draw_symbol(painter, Symbol::Apps, icon_r, theme.accent());
        }
    }

    // Pinned & running taskbar app icons
    auto *family = wm_.family_root(wm_.focused_client());
    int side = std::clamp(height() - ui_px(16), ui_px(20), ui_px(34));
    for (size_t k = 0; k < item_rects_.size(); ++k) {
        size_t idx = static_cast<size_t>(first_) + k;
        if (idx >= items_.size()) break;
        const auto &item = items_[idx];
        const Rect &cell = item_rects_[k];

        bool active = family && std::find(item.windows.begin(), item.windows.end(),
                                          WindowId{family->client, family->frame}) != item.windows.end();
        bool running = !item.windows.empty();
        bool hovered = static_cast<int>(idx) == hovered_item_;

        if (active || hovered) {
            painter.fill_rounded_rect(cell, theme.corner_radius_button(),
                                      active ? theme.surface_active() : theme.surface_hover());
            if (active) {
                painter.draw_rounded_rect(cell, theme.corner_radius_button(),
                                          theme.accent().with_opacity(0.45f), 1);
            }
        } else if (running) {
            painter.fill_rounded_rect(cell, theme.corner_radius_button(), theme.control_bg().with_opacity(0.55f));
        }

        int iy = cell.y + (cell.height - side) / 2 - ui_px(1);
        painter.draw_bitmap({cell.x + (cell.width - side) / 2, iy}, app_icon(item.icon, item.id, side));

        if (active) {
            int pw = ui_px(18), ph = ui_px(3);
            painter.fill_rounded_rect({cell.x + (cell.width - pw) / 2, cell.bottom() - ph - 1, pw, ph},
                                      ph / 2, theme.accent());
        } else if (running) {
            int n = std::min(static_cast<int>(item.windows.size()), 3);
            int dot = ui_px(4), gap = ui_px(3);
            int dot_x = cell.x + (cell.width - (n * dot + (n - 1) * gap)) / 2;
            for (int d = 0; d < n; ++d) {
                painter.fill_rounded_rect({dot_x + d * (dot + gap), cell.bottom() - dot - 1, dot, dot},
                                          dot / 2, theme.text_muted());
            }
        }
    }

    // System Tray separator, clock + date, Session button
    painter.fill_rect({clock_rect_.x - ui_px(6), ui_px(10), 1, std::max(4, height() - ui_px(20))},
                      theme.surface_border());

    painter.push_clip(clock_rect_);
    if (height() >= ui_px(44)) {
        int half = clock_rect_.height / 2;
        painter.draw_text({clock_rect_.x, clock_rect_.y, clock_rect_.width, half + ui_px(1)},
                          clock_time_, theme.default_font().with_weight(FontWeight::Bold),
                          theme.text_primary(), TextAlignment::Center, VerticalAlignment::Center);
        painter.draw_text({clock_rect_.x, clock_rect_.y + half - ui_px(1), clock_rect_.width, half + ui_px(1)},
                          clock_date_, theme.caption_font(), theme.text_secondary(),
                          TextAlignment::Center, VerticalAlignment::Center);
    } else {
        auto label = clock_date_ + " " + clock_time_;
        if (painter.measure_text(label, theme.caption_font()).width > clock_rect_.width)
            label = clock_time_;
        painter.draw_text(clock_rect_, label, theme.caption_font(),
                          theme.text_primary(), TextAlignment::Center, VerticalAlignment::Center);
    }
    painter.pop_clip();

    {
        Color bg = session_active_ ? theme.accent().with_opacity(0.18f)
                                   : (hovered_session_ ? theme.surface_active() : theme.control_bg());
        painter.fill_rounded_rect(session_rect_, theme.corner_radius_button(), bg);
        painter.draw_rounded_rect(session_rect_, theme.corner_radius_button(),
                                  session_active_ ? theme.accent() : theme.control_border(), 1);
        painter.draw_text(session_rect_, "Session", theme.caption_font().with_weight(FontWeight::Bold),
                          theme.text_primary(), TextAlignment::Center, VerticalAlignment::Center);
    }
}

void PanelWindow::on_mouse_move(MouseEvent &event) {
    bool next_start = start_rect_.contains(event.pos());
    bool next_sess = session_rect_.contains(event.pos());
    int next_item = -1;
    for (size_t k = 0; k < item_rects_.size(); ++k) {
        if (item_rects_[k].contains(event.pos())) {
            next_item = first_ + static_cast<int>(k);
            break;
        }
    }
    if (next_start == hovered_start_ && next_sess == hovered_session_ && next_item == hovered_item_) return;
    hovered_start_ = next_start;
    hovered_session_ = next_sess;
    hovered_item_ = next_item;
    update();
}

void PanelWindow::on_mouse_leave(MouseEvent &) {
    if (!hovered_start_ && !hovered_session_ && hovered_item_ == -1) return;
    hovered_start_ = false;
    hovered_session_ = false;
    hovered_item_ = -1;
    update();
}

void PanelWindow::on_mouse_wheel(MouseEvent &event) {
    int visible = static_cast<int>(item_rects_.size());
    if (visible <= 0) return;
    first_ = std::clamp(first_ + event.wheel(), 0, std::max(0, static_cast<int>(items_.size()) - visible));
    update_layout();
    update();
}

void PanelWindow::on_mouse_down(MouseEvent &event) {
    if (event.button() == MouseButton::Left) {
        if (start_rect_.contains(event.pos())) {
            if (on_launcher) on_launcher();
            return;
        }
        if (session_rect_.contains(event.pos()) || clock_rect_.contains(event.pos())) {
            if (on_session) on_session();
            return;
        }
    }

    int index = -1;
    for (size_t k = 0; k < item_rects_.size(); ++k) {
        if (item_rects_[k].contains(event.pos())) {
            index = first_ + static_cast<int>(k);
            break;
        }
    }
    if (index < 0 || static_cast<size_t>(index) >= items_.size()) return;

    const auto &item = items_[index];
    const auto *app = catalog_entry(apps_, item.id);
    if (event.button() == MouseButton::Right && app && on_pin) {
        on_pin(app->id, !item.pinned);
        return;
    }
    if (event.button() != MouseButton::Left) return;

    if (item.windows.empty()) {
        if (app && on_launch) on_launch(*app);
    } else if (item.windows.size() > 1) {
        const auto &cell = item_rects_[index - first_];
        group_.open(item, pos().x + cell.x + cell.width / 2);
    } else if (auto *root = action_target(item.windows.front())) {
        if (root == wm_.family_root(wm_.focused_client())) wm_.minimize_window(root);
        else wm_.activate_family(root);
    }
}

ClientWindow *PanelWindow::resolve(WindowId id) const {
    // A client XID can be reused after withdrawal; its WM frame identifies this mapping.
    for (const auto &entry : wm_.clients()) {
        if (!entry->owner && entry->client == id.client && entry->frame == id.frame) return entry.get();
    }
    return nullptr;
}

ClientWindow *PanelWindow::action_target(WindowId id) const {
    auto *client = resolve(id);
    if (!client) return nullptr;
    // A withdrawal or XID reuse may already have happened on the server while
    // its notification is still queued behind the input event.
    ::Window root, parent, *children = nullptr;
    unsigned count;
    if (!XQueryTree(X11Backend::instance().display(), id.client, &root, &parent, &children, &count))
        return nullptr;
    if (children) XFree(children);
    return parent == id.frame ? client : nullptr;
}

PanelWindow::GroupMenu::GroupMenu(PanelWindow &panel)
    : Window({1, 1}, "Application windows"), panel_(panel), list_(std::make_shared<ListBox>()),
      activate_(std::make_shared<Button>("Show")), minimize_(std::make_shared<Button>("Minimize")),
      close_(std::make_shared<Button>("Close")), launch_(std::make_shared<Button>("New window")) {
    set_override_redirect(true);
    set_visible(false);
    set_close_guard([this] { dismiss(); return false; });
    add_child(list_);
    for (auto &button : {activate_, minimize_, close_, launch_}) add_child(button);
    list_->on_selected.connect([this](int) { update_actions(); });
    list_->on_activated.connect([this](int) { perform(Action::Show); });
    activate_->on_click.connect([this] { perform(Action::Show); });
    minimize_->on_click.connect([this] { perform(Action::Minimize); });
    close_->on_click.connect([this] { perform(Action::Close); });
    launch_->on_click.connect([this] { launch(); });
}

void PanelWindow::GroupMenu::open(const Item &item, int anchor) {
    id_ = item.id;
    anchor_ = anchor;
    populate(item, true);
    if (rows_.empty()) return;
    show();
    list_->set_focus();
    focus_popup(*this);
    // Receive outside clicks even over the already-focused client. Unmapping releases the grab.
    if (auto *handle = static_cast<X11WindowData *>(backend_handle()))
        XGrabPointer(X11Backend::instance().display(), handle->x_win, False,
                     ButtonPressMask | ButtonReleaseMask | PointerMotionMask,
                     GrabModeAsync, GrabModeAsync, None, None, CurrentTime);
}

void PanelWindow::GroupMenu::refresh() {
    if (!is_visible()) return;
    auto item = std::find_if(panel_.items_.begin(), panel_.items_.end(),
                             [this](const Item &entry) { return entry.id == id_; });
    if (item == panel_.items_.end() || item->windows.empty()) hide();
    else populate(*item, false);
}

PanelWindow::WindowId PanelWindow::GroupMenu::selection() const {
    int index = list_->selected();
    return index >= 0 && static_cast<size_t>(index) < rows_.size() ? rows_[index] : WindowId{};
}

void PanelWindow::GroupMenu::populate(const Item &item, bool opening) {
    auto previous = selection();
    auto &wm = panel_.wm_;
    auto *active = wm.family_root(wm.focused_client());
    int selected = opening ? 0 : -1;
    std::vector<ListEntry> entries;
    rows_.clear();
    heading_ = item.name.empty() ? item.id : item.name;
    for (auto id : item.windows) {
        auto *root = panel_.resolve(id);
        if (!root) continue;
        if (opening ? root == active : id == previous) selected = static_cast<int>(rows_.size());
        rows_.push_back(id);
        entries.push_back({root->title.empty() ? heading_ : root->title,
                           root->minimized ? "Minimized" : root == active ? "Active" : "", item.icon});
    }
    auto area = wm.workarea();
    int row = ThemeManager::instance().control_height();
    int count = std::min(8, static_cast<int>(rows_.size()));
    Size desired{std::min(area.width, ui_px(500)),
                 std::min(area.height, ui_px(62) + row + count * (row + ui_px(4)))};
    if (opening || size() != desired) {
        resize(desired);
        shape_popup_window(*this, current_theme().corner_radius_card());
    }
    Point origin{std::clamp(anchor_ - width() / 2, area.x, std::max(area.x, area.right() - width())),
                 std::max(area.y, area.bottom() - height() - ui_px(2))};
    if (pos() != origin) set_position(origin);
    list_->set_entries(std::move(entries), !opening);
    // Keep no selection if the reviewed document disappeared, even if its index still exists.
    if (opening || selected != list_->selected()) list_->set_selected(selected);
    update_actions();
    update();
}

void PanelWindow::GroupMenu::update_actions() {
    auto *root = panel_.resolve(selection());
    activate_->set_enabled(root != nullptr);
    minimize_->set_enabled(root && !root->minimized);
    close_->set_enabled(root != nullptr);
    launch_->set_enabled(panel_.on_launch && catalog_entry(panel_.apps_, id_));
}

void PanelWindow::GroupMenu::perform(Action action) {
    auto &wm = panel_.wm_;
    auto id = selection();
    if (!is_visible() || !id.client || wm.client_changes_pending()) return;
    auto *root = panel_.action_target(id);
    if (!root) return;
    hide();
    if (action == Action::Minimize) {
        bool background = wm.family_root(wm.focused_client()) != root;
        wm.minimize_window(root);
        if (background) wm.activate_window(wm.focused_client());
        return;
    }
    wm.activate_family(root);
    if (action != Action::Close) return;
    // Activation can refresh the panel synchronously. Do not dismiss an existing save prompt.
    root = panel_.action_target(id);
    auto *focused = wm.focused_client();
    if (root && wm.family_root(focused) == root && (focused == root || !focused->modal))
        wm.close_window(root);
}

void PanelWindow::GroupMenu::launch() {
    if (!is_visible()) return;
    dismiss();
    auto apps = panel_.apps_;
    if (auto *app = catalog_entry(apps, id_); app && panel_.on_launch) panel_.on_launch(*app);
}

void PanelWindow::GroupMenu::dismiss() {
    if (!is_visible()) return;
    hide();
    panel_.wm_.activate_window(panel_.wm_.focused_client());
}

void PanelWindow::GroupMenu::on_focus_out(Event &) {
    if (!is_visible()) return;
    // Ignore implicit pointer focus transitions and stale notifications after reopening.
    ::Window focus;
    int revert;
    XGetInputFocus(X11Backend::instance().display(), &focus, &revert);
    auto *handle = static_cast<X11WindowData *>(backend_handle());
    if (!handle || focus != handle->x_win) hide();
}

void PanelWindow::GroupMenu::on_mouse_down(MouseEvent &event) {
    if (!Rect{0, 0, width(), height()}.contains(event.pos())) dismiss();
}

void PanelWindow::GroupMenu::on_key_down(KeyEvent &event) {
    if (event.keysym() == XK_Escape) dismiss();
    else if (event.modifiers().ctrl && event.keysym() == XK_n) launch();
    else if (event.modifiers().ctrl && event.keysym() == XK_w) perform(Action::Close);
    else if (event.keysym() == XK_Up || event.keysym() == XK_Down) {
        list_->set_focus();
        list_->move_selection(event.keysym() == XK_Up ? -1 : 1);
    }
}

void PanelWindow::GroupMenu::on_resize(ResizeEvent &event) {
    Window::on_resize(event);
    int pad = ui_px(10), row = ThemeManager::instance().control_height();
    int y = height() - pad - row;
    list_->set_bounds({pad, ui_px(42), width() - 2 * pad, y - pad - ui_px(42)});
    int x = pad, w = (width() - 5 * pad) / 4;
    for (auto &button : {activate_, minimize_, close_, launch_}) {
        button->set_bounds({x, y, w, row});
        x += w + pad;
    }
}

void PanelWindow::GroupMenu::on_paint(Painter &painter) {
    auto &theme = current_theme();
    Rect area{0, 0, width(), height()};
    painter.fill_rect(area, theme.surface());
    painter.draw_rounded_rect(area, theme.corner_radius_card(), theme.control_border(), 1);
    Rect heading{ui_px(12), ui_px(8), width() - ui_px(24), ui_px(26)};
    painter.push_clip(heading);
    painter.draw_text(heading, heading_, theme.title_font(), theme.text_primary());
    painter.pop_clip();
}

LauncherWindow::LauncherWindow(AppCatalog apps)
    : Window({480, 520}, "Applications"), apps_(std::move(apps)),
      search_(std::make_shared<TextBox>()), list_(std::make_shared<ListBox>()) {
    set_override_redirect(true);
    set_visible(false);
    add_child(search_);
    add_child(list_);
    search_->set_placeholder("Search applications");
    search_->on_text_changed.connect([this](const std::string &) { filter(); });
    search_->on_return_pressed.connect([this](const std::string &) { launch(list_->selected()); });
    list_->on_selected.connect([this](int) { update(); });
    list_->on_activated.connect([this](int index) { launch(index); });
}

static std::string lower(std::string text) {
    for (char &c : text) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return text;
}

void LauncherWindow::set_apps(AppCatalog apps) {
    int selected = list_->selected();
    std::string id;
    if (selected >= 0 && static_cast<size_t>(selected) < visible_apps_.size())
        id = (*apps_)[visible_apps_[selected]].id;
    apps_ = std::move(apps);
    if (is_visible()) filter(&id);
    else visible_apps_.clear(); // open() rebuilds the list on demand.
}

void LauncherWindow::filter(const std::string *restore_id) {
    auto query = lower(search_->text());
    std::vector<ListEntry> entries;
    visible_apps_.clear();
    int restored = -1;
    for (size_t i = 0; i < apps_->size(); ++i) {
        const auto &app = (*apps_)[i];
        auto text = lower(app.name + " " + app.generic_name + " " + app.categories + " " + app.id);
        if (!query.empty() && text.find(query) == std::string::npos) continue;
        if (restore_id && app.id == *restore_id) restored = static_cast<int>(entries.size());
        entries.push_back({app.name, app.generic_name, app.icon.empty() ? app.id : app.icon});
        visible_apps_.push_back(i);
    }
    list_->set_entries(std::move(entries), restore_id != nullptr);
    // Never let Return activate the successor of a removed or filtered entry.
    if (restore_id) list_->set_selected(restored);
    update();
}

void LauncherWindow::launch(int index) {
    if (index < 0 || static_cast<size_t>(index) >= visible_apps_.size()) return;
    const auto &app = (*apps_)[visible_apps_[index]];
    dismiss();
    if (on_launch) on_launch(app);
}

void LauncherWindow::open(Rect area, int anchor_center_x) {
    int w = std::min(area.width - ui_px(16), ui_px(466));
    int h = std::min(area.height - ui_px(16), ui_px(475));
    if (w <= 0 || h <= 0) return;
    resize({w, h});
    int x = anchor_center_x >= 0
                ? std::clamp(anchor_center_x - w / 2, area.x + ui_px(12), area.right() - w - ui_px(12))
                : area.x + ui_px(12);
    int y = std::max(area.y + ui_px(8), area.bottom() - h - ui_px(2));
    set_position({x, y});
    shape_popup_window(*this, current_theme().corner_radius_card());
    search_->set_text({});
    filter();
    show();
    search_->set_focus();
    focus_popup(*this);
}

void LauncherWindow::dismiss() { if (is_visible()) hide(); }

void LauncherWindow::on_resize(ResizeEvent &event) {
    Window::on_resize(event);
    int pad = ui_px(14), row = ThemeManager::instance().control_height();
    search_->set_bounds({pad, pad + ui_px(29), width() - 2 * pad, row});
    list_->set_bounds({pad, pad * 2 + ui_px(29) + row,
                       width() - 2 * pad, height() - pad * 3 - ui_px(29) - row});
}

void LauncherWindow::on_paint(Painter &painter) {
    auto &theme = current_theme();
    int r = theme.corner_radius_card();
    Rect area{0, 0, width(), height()};
    painter.fill_rect(area, theme.control_border());
    painter.fill_rounded_rect(area, r, theme.surface());
    painter.draw_rounded_rect(area, r, theme.control_border(), 1);
    painter.draw_text({ui_px(14), ui_px(10), width() - ui_px(28), ui_px(25)}, "Applications",
                      theme.title_font(), theme.text_primary());
    list_->set_visible(!visible_apps_.empty());
    if (visible_apps_.empty()) {
        painter.draw_text(list_->bounds(), "No applications match your search", theme.default_font(),
                          theme.text_secondary(), TextAlignment::Center);
    }
}

void LauncherWindow::on_key_down(KeyEvent &event) {
    if (event.keysym() == XK_Escape) dismiss();
    else if (event.keysym() == XK_Down) list_->move_selection(1);
    else if (event.keysym() == XK_Up) list_->move_selection(-1);
}

LogoutWindow::LogoutWindow(WindowManager &wm) : Window({1, 1}, "Log out"), wm_(wm),
    list_(std::make_shared<ListBox>()), wait_(std::make_shared<Button>("Wait")),
    cancel_(std::make_shared<Button>("Cancel logout")), force_(std::make_shared<Button>("Force quit all")) {
    set_override_redirect(true);
    set_visible(false);
    add_child(list_);
    add_child(wait_);
    add_child(cancel_);
    add_child(force_);
    set_close_guard([this] { on_cancel(); return false; });
    wait_->on_click.connect([this] { on_wait(); });
    cancel_->on_click.connect([this] { on_cancel(); });
    force_->on_click.connect([this] { on_force(); });
    list_->on_activated.connect([this](int index) {
        if (list_revision_ != wm_.client_revision() || index < 0 || size_t(index) >= roots_.size()) return;
        for (auto &entry : wm_.clients()) {
            if (entry->client != roots_[index]) continue;
            on_wait();
            wm_.activate_family(entry.get());
            return;
        }
    });
}

void LogoutWindow::present(Rect area, bool focus) {
    std::vector<ListEntry> entries;
    list_revision_ = wm_.client_revision();
    roots_.clear();
    for (auto &entry : wm_.clients()) {
        if (entry->owner) continue;
        roots_.push_back(entry->client);
        std::string detail = entry->logout_request == CloseRequest::Unsupported ? "No close protocol" :
                             entry->logout_request == CloseRequest::Pending ? "Finish the dialog" : "Waiting for close";
        entries.push_back({entry->title.empty() ? entry->app_id : entry->title, detail, {}});
    }
    list_->set_entries(std::move(entries), is_visible());
    int pad = ui_px(12);
    resize({std::min(ui_px(450), area.width - 2 * pad), std::min(ui_px(255), area.height - 2 * pad)});
    set_position({area.right() - width() - pad, area.bottom() - height() - pad});
    if (!is_visible()) {
        show();
        wait_->set_focus();
        auto *handle = static_cast<X11WindowData *>(backend_handle());
        if (handle) XRaiseWindow(X11Backend::instance().display(), handle->x_win);
    }
    if (focus) focus_popup(*this);
}

void LogoutWindow::on_resize(ResizeEvent &event) {
    Window::on_resize(event);
    int pad = ui_px(12), row = ThemeManager::instance().control_height();
    int y = height() - pad - row, w = (width() - 4 * pad) / 3;
    list_->set_bounds({pad, ui_px(60), width() - 2 * pad, y - pad - ui_px(60)});
    int x = pad;
    for (auto &button : {wait_, cancel_, force_}) {
        button->set_bounds({x, y, w, row});
        x += w + pad;
    }
}

void LogoutWindow::on_paint(Painter &painter) {
    auto &theme = current_theme();
    painter.fill_rect({0, 0, width(), height()}, theme.surface());
    painter.draw_text({ui_px(12), ui_px(6), width() - ui_px(24), ui_px(26)}, "Apps still open",
                      theme.title_font(), theme.text_primary());
    painter.draw_text({ui_px(12), ui_px(32), width() - ui_px(24), ui_px(22)},
                      "Select an app to return. Forcing quit loses unsaved work.", theme.caption_font(), theme.danger());
}

void LogoutWindow::on_key_down(KeyEvent &event) {
    if (event.keysym() == XK_Escape) on_cancel();
}

SessionMenu::SessionMenu() : Window({200, 125}, "Session"),
    choices_(std::make_shared<ListBox>()) {
    set_override_redirect(true);
    set_visible(false);
    add_child(choices_);
    choices_->set_entries({{"Settings", {}, "szpontsettings"}, {"Log out", {}, {}}});
    choices_->on_activated.connect([this](int index) {
        dismiss();
        if (index == 0 && on_settings) on_settings();
        if (index == 1 && on_logout) on_logout();
    });
}

void SessionMenu::open(Rect area, int right_x) {
    int w = std::min(ui_px(213), area.width);
    int h = ui_px(110);
    resize({w, h});
    int rx = right_x >= 0 ? right_x : (area.right() - ui_px(12));
    int x = std::clamp(rx - w, area.x + ui_px(12), area.right() - w - ui_px(12));
    int y = std::max(area.y + ui_px(8), area.bottom() - h - ui_px(2));
    set_position({x, y});
    shape_popup_window(*this, current_theme().corner_radius_card());
    choices_->set_selected(0);
    show();
    choices_->set_focus();
    focus_popup(*this);
}

void SessionMenu::dismiss() { if (is_visible()) hide(); }

void SessionMenu::on_resize(ResizeEvent &event) {
    Window::on_resize(event);
    choices_->set_bounds({ui_px(8), ui_px(8), width() - ui_px(16), height() - ui_px(16)});
}

void SessionMenu::on_paint(Painter &painter) {
    auto &theme = current_theme();
    int r = theme.corner_radius_card();
    Rect area{0, 0, width(), height()};
    painter.fill_rect(area, theme.control_border());
    painter.fill_rounded_rect(area, r, theme.surface());
    painter.draw_rounded_rect(area, r, theme.control_border(), 1);
}

void SessionMenu::on_key_down(KeyEvent &event) {
    if (event.keysym() == XK_Escape) dismiss();
}

} // namespace SzpontDesktop
