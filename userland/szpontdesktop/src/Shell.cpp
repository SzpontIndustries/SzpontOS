#include "Shell.hpp"
#include "SearchCollectionExport.hpp"
#include "LauncherCollectionRecovery.hpp"
#include "LauncherCollectionImport.hpp"
#include "PinnedDocumentImport.hpp"
#include "PinnedDocumentExport.hpp"
#include <SzpontUI/Core/String.hpp>
#include <SzpontSession/session_clock.hpp>
#include <SzpontUI/Font/TextShaper.hpp>
#include "RoundedShape.hpp"
#include "WindowManager.hpp"
#include "ClipboardManager.hpp"
#include <X11/keysym.h>
#include <algorithm>
#include <charconv>
#include <hb.h>
#include <wctype.h>
#include <ctime>
#include <cstdio>

namespace SzpontDesktop {
using namespace SzpontUI;

static std::atomic<bool> polish_shell{};
static std::string shell_collation;

bool set_shell_language(const char *locale) {
    std::string_view name = locale ? locale : "";
    auto base = name.substr(0, name.find_first_of(".@"));
    bool polish = base == "pl_PL" || base == "pl";
    XdgNameOrder order;
    if (polish == polish_shell && shell_collation == order.locale()) return false;
    shell_collation = order.locale();
    polish_shell = polish;
    return true;
}

const char *shell_text(const char *english, const char *polish) {
    return polish_shell ? polish : english;
}

static int text_width(const char *text, const SzpontUI::Font &font) {
    return TextShaper::shape_text(text, font).total_width;
}

static int button_row_width(int pad, std::initializer_list<std::shared_ptr<Button>> buttons) {
    int widest = 0;
    for (auto &button : buttons) widest = std::max(widest, button->measure({}).width);
    return pad + static_cast<int>(buttons.size()) * (widest + pad);
}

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
    : Window({1, 1}, shell_text("Application recovery", "Odzyskiwanie aplikacji")), wm_(wm),
      wait_(std::make_shared<Button>()), cancel_(std::make_shared<Button>()),
      force_(std::make_shared<Button>()) {
    translate();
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
            force_->set_text(shell_text("Quit now", "Zakończ teraz"));
            cancel_->set_focus();
            update();
            return;
        }
        resolve(RecoveryAction::Force);
    });
}

void RecoveryWindow::translate() {
    set_title(shell_text("Application recovery", "Odzyskiwanie aplikacji"));
    wait_->set_text(shell_text("Keep waiting", "Czekaj dalej"));
    cancel_->set_text(shell_text("Cancel", "Anuluj"));
    force_->set_text(confirming_ ? shell_text("Quit now", "Zakończ teraz") :
                                 shell_text("Force quit…", "Wymuś zamknięcie…"));
    update();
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
    if (!serial_) {
        confirming_ = false;
        force_->set_text(shell_text("Force quit…", "Wymuś zamknięcie…"));
    }
    const Rect area = wm_.workarea();
    const int pad = ui_px(12);
    const int w = std::max(ui_px(468), button_row_width(pad, {wait_, cancel_, force_}));
    const Size desired{std::min(w, area.width), std::min(ui_px(150), area.height)};
    if (size() != desired) resize(desired);
    const Point origin{std::max(area.x, area.right() - width() - pad),
                       std::max(area.y, area.bottom() - height() - pad)};
    if (pos() != origin) set_position(origin);
    if (!serial_) {
        const auto &watch = client->close_watch;
        serial_ = watch.serial;
        title_ = client->title;
        supports_close_ = watch.delete_sent;
        pinged_ = watch.ping_time != 0;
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
    const char *detail = !supports_close_ ? shell_text("This app does not support normal closing.", "Aplikacja nie obsługuje zwykłego zamykania.") :
                         pinged_ ? shell_text("The application is not responding.", "Aplikacja nie odpowiada.") :
                                   shell_text("Still open. Check for a save prompt.", "Sprawdź, czy aplikacja pyta o zapis zmian.");
    painter.draw_text({pad, ui_px(38), w, ui_px(24)},
                      confirming_ ? shell_text("Force quit all windows of this app?", "Wymusić zamknięcie wszystkich okien aplikacji?") : detail,
                      theme.default_font(), theme.text_primary());
    painter.draw_text({pad, ui_px(64), w, ui_px(22)}, shell_text("Forcing quit may lose unsaved changes.", "Niezapisane zmiany mogą zostać utracone."),
                      theme.caption_font(), theme.danger());
}

void RecoveryWindow::on_key_down(KeyEvent &event) {
    if (event.keysym() == XK_Escape) resolve(RecoveryAction::Cancel);
}

PanelWindow::PanelWindow(WindowManager &wm)
    : Window({960, 48}, shell_text("Szpont Taskbar", "Pasek zadań Szpont")), wm_(wm), recovery_(wm), group_(*this),
      workspace_menu_(*this) {
    set_override_redirect(true);
    set_visible(false);
    update_time();
}

void PanelWindow::translate() {
    set_title(shell_text("Szpont Taskbar", "Pasek zadań Szpont"));
    recovery_.translate();
    group_.translate();
}

void PanelWindow::report(std::string english, std::string polish) {
    message_ = std::move(english);
    polish_message_ = std::move(polish);
    message_until_ = time(nullptr) + 4;
    update_layout();
    update();
}

void PanelWindow::report_document_error(const std::string &path, bool stale) {
    std::string name = path.substr(path.rfind('/') + 1);
    for (char &c : name) if (static_cast<unsigned char>(c) < 32) c = ' ';
    if (!message_.empty()) {
        document_errors_.emplace_back(std::move(name), stale);
        return;
    }
    if (stale) report("File conflict: " + name, "Konflikt wersji: " + name);
    else report("Cannot open: " + name, "Nie można otworzyć: " + name);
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
        if (!document_errors_.empty()) {
            auto &[name, stale] = document_errors_.front();
            report_document_error(name, stale);
            document_errors_.pop_front();
        } else update_layout();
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

void PanelWindow::refresh(Size screen, const DesktopConfig &config, AppCatalog apps, bool catalog_ready) {
    catalog_ready_ = catalog_ready;
    if (workspace_ != wm_.workspace()) {
        workspace_ = wm_.workspace();
        first_ = 0;
        hovered_item_ = -1;
        group_.hide();
    }
    if (apps_ != apps) hovered_item_ = -1;
    apps_ = std::move(apps);
    align_ = config.taskbar_align == "left" ? "left" : "center";

    items_.clear();
    for (const auto &id : config.pinned_apps) {
        const auto *app = catalog_entry(apps_, id);
        if (app) items_.push_back({app->id, app->name, app->icon, true, {}});
        else items_.push_back({id, id, {}, true, {}, false, true});
    }
    for (const auto &entry : wm_.clients()) {
        if (!entry->on_taskbar() || !entry->on_workspace(workspace_)) continue;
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
        if (wm_.attention_target(root)) item->attention = true;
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
    int sess_w = std::max(ui_px(68), ui_px(30) + text_width(shell_text("Session", "Sesja"),
                          current_theme().caption_font().with_weight(FontWeight::Bold)));
    int clk_w = width() < ui_px(480) ? ui_px(60) : ui_px(height() >= ui_px(44) ? 100 : 144);
    session_rect_ = {width() - pad_x - sess_w, pad_y, sess_w, inner_h};
    clock_rect_ = {session_rect_.x - ui_px(8) - clk_w, pad_y, clk_w, inner_h};

    cell_w_ = std::clamp(height() - ui_px(4), ui_px(38), ui_px(50));
    int start_w = width() >= ui_px(560) ? ui_px(96) : cell_w_;
    int gap = ui_px(4);

    int left_bound = pad_x;
    workspace_rects_.clear();
    const int minimum = width() < ui_px(480) ? ui_px(18) : ui_px(28);
    const int maximum = std::clamp((clock_rect_.x - pad_x - start_w - cell_w_ * 2 - ui_px(32)) /
                                   int(WindowManager::workspace_count), minimum, ui_px(128));
    auto font = current_theme().caption_font().with_weight(FontWeight::Bold);
    for (unsigned i = 0; i < WindowManager::workspace_count; ++i) {
        int button_w = std::clamp(text_width(wm_.workspaces().names[i].c_str(), font) + ui_px(12), minimum, maximum);
        workspace_rects_.push_back({left_bound, pad_y, button_w, inner_h});
        left_bound += button_w;
    }
    left_bound += ui_px(8);
    int right_bound = std::max(left_bound + start_w, clock_rect_.x - ui_px(12));
    const int message_space = message_.empty() ? 0 :
        std::min(ui_px(280), std::max(0, right_bound - left_bound - start_w - cell_w_ - ui_px(8)));
    if (align_ == "left") right_bound -= message_space;
    else left_bound += message_space;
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
        int msg_x = left_bound - message_space;
        message_rect_ = {msg_x, pad_y, std::max(0, start_x - msg_x - ui_px(10)), inner_h};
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
        painter.push_clip(message_rect_);
        painter.draw_text(message_rect_.shrunk_by({ui_px(8), 0}), polish_shell ? polish_message_ : message_, theme.caption_font(),
                          theme.warning(), TextAlignment::Left, VerticalAlignment::Center);
        painter.pop_clip();
    }

    for (size_t i = 0; i < workspace_rects_.size(); ++i) {
        const auto cell = workspace_rects_[i];
        const bool active = i == workspace_;
        if (active) painter.fill_rounded_rect(cell, theme.corner_radius_button(), theme.accent().with_opacity(0.18f));
        auto font = theme.caption_font().with_weight(FontWeight::Bold);
        auto label = wm_.workspaces().names[i];
        if (text_width(label.c_str(), font) > cell.width - ui_px(4)) {
            do label.resize(Utf8::previous_grapheme(label, label.size()));
            while (!label.empty() && text_width((label + "…").c_str(), font) > cell.width - ui_px(4));
            label = label.empty() ? std::to_string(i + 1) : label + "…";
        }
        painter.push_clip(cell);
        painter.draw_text(cell, label, font,
                          active ? theme.accent() : theme.text_secondary(), TextAlignment::Center, VerticalAlignment::Center);
        painter.pop_clip();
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
        if (item.unavailable) {
            int badge = ui_px(16);
            Rect mark{cell.x, cell.y, badge, badge};
            painter.fill_rounded_rect(mark, badge / 2, theme.surface());
            painter.draw_rounded_rect(mark, badge / 2, theme.warning(), 1);
            painter.draw_text(mark, catalog_ready_ ? "!" : "?", theme.caption_font().with_weight(FontWeight::Bold),
                              theme.warning(), TextAlignment::Center, VerticalAlignment::Center);
        }
        if (item.attention) {
            int dot = ui_px(8);
            painter.fill_rounded_rect({cell.right() - dot - ui_px(2), cell.y + ui_px(2), dot, dot},
                                      dot / 2, theme.accent());
        }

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
        painter.draw_text(session_rect_, shell_text("Session", "Sesja"), theme.caption_font().with_weight(FontWeight::Bold),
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
    for (unsigned i = 0; i < workspace_rects_.size(); ++i) {
        if (!workspace_rects_[i].contains(event.pos())) continue;
        if (event.button() == MouseButton::Right) workspace_menu_.open(i);
        else if (event.button() == MouseButton::Left) wm_.switch_workspace(i);
        return;
    }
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
    if (event.button() == MouseButton::Right ||
        (event.button() == MouseButton::Left && item.unavailable && item.windows.empty())) {
        const auto &cell = item_rects_[index - first_];
        group_.open(item, pos().x + cell.x + cell.width / 2);
        return;
    }
    if (event.button() != MouseButton::Left) return;

    if (item.windows.empty()) {
        if (app && on_launch) on_launch(*app);
    } else if (item.windows.size() > 1) {
        const auto &cell = item_rects_[index - first_];
        group_.open(item, pos().x + cell.x + cell.width / 2);
    } else if (auto *root = action_target(item.windows.front())) {
        if (!item.attention && root->allows(CanMinimize) && root == wm_.family_root(wm_.focused_client())) wm_.minimize_window(root);
        else wm_.activate_family(root);
    }
}

ClientWindow *PanelWindow::resolve(WindowId id) const {
    // A client XID can be reused after withdrawal; its WM frame identifies this mapping.
    for (const auto &entry : wm_.clients()) {
        if (entry->on_taskbar() && entry->on_workspace(wm_.workspace()) &&
            entry->client == id.client && entry->frame == id.frame) return entry.get();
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

PanelWindow::WorkspaceMenu::WorkspaceMenu(PanelWindow &panel)
    : Window({1, 1}, shell_text("Workspace", "Pulpit")), panel_(panel), field_(std::make_shared<TextBox>()),
      start_(std::make_shared<Button>()), reset_(std::make_shared<Button>()),
      cancel_(std::make_shared<Button>()), save_(std::make_shared<Button>()) {
    set_override_redirect(true);
    set_visible(false);
    set_close_guard([this] { dismiss(); return false; });
    add_child(field_);
    for (auto &button : {start_, reset_, cancel_, save_}) add_child(button);
    field_->on_return_pressed.connect([this](const std::string &) { save(); });
    start_->on_click.connect([this] { choose(); });
    reset_->on_click.connect([this] { field_->set_text(std::to_string(index_ + 1)); });
    cancel_->on_click.connect([this] { dismiss(); });
    save_->on_click.connect([this] { save(); });
}

void PanelWindow::WorkspaceMenu::choose() {
    startup_ = index_;
    start_->set_text(shell_text("Selected for login", "Wybrany jako pulpit startowy"));
    start_->set_enabled(false);
}

void PanelWindow::WorkspaceMenu::open(unsigned index) {
    index_ = index;
    heading_ = shell_text("Workspace name: ", "Nazwa pulpitu: ") + std::to_string(index + 1);
    auto &prefs = panel_.wm_.workspaces();
    field_->set_text(prefs.names[index]);
    startup_ = prefs.startup;
    if (startup_ == index) choose();
    else {
        start_->set_enabled(true);
        start_->set_text(shell_text("Open this workspace at login", "Otwieraj ten pulpit po zalogowaniu"));
    }
    reset_->set_text(shell_text("Reset name", "Przywróć numer"));
    cancel_->set_text(shell_text("Cancel", "Anuluj"));
    save_->set_text(shell_text("Save", "Zapisz"));
    auto area = panel_.wm_.workarea();
    int pad = ui_px(10), row = ThemeManager::instance().control_height();
    int y = ui_px(40), w = std::min(area.width, ui_px(450));
    resize({w, y + 3 * (row + pad)});
    field_->set_bounds({pad, y, w - 2 * pad, row});
    y += row + pad;
    start_->set_bounds({pad, y, w - 2 * pad, row});
    y += row + pad;
    int x = pad, cell = (w - 4 * pad) / 3;
    for (auto &button : {reset_, cancel_, save_}) {
        button->set_bounds({x, y, cell, row});
        x += cell + pad;
    }
    set_position({std::clamp(panel_.pos().x + panel_.workspace_rects_[index].x, area.x, area.right() - w),
                  std::max(area.y, area.bottom() - height())});
    show();
    field_->set_focus();
    focus_popup(*this);
    update();
}

void PanelWindow::WorkspaceMenu::save() {
    auto labels = panel_.wm_.workspaces().names;
    labels[index_] = ProfileIO::trim(field_->text());
    if (!WindowManager::Preferences::valid(labels[index_])) {
        heading_ = shell_text("Enter a name (1–96 UTF-8 bytes)", "Podaj nazwę (1–96 bajtów UTF-8)");
        field_->set_focus();
        update();
        return;
    }
    auto result = panel_.wm_.save_workspaces(labels, startup_);
    if (result == ProfileSave::Failed || result == ProfileSave::Indeterminate) {
        heading_ = shell_text("Could not confirm save", "Nie udało się potwierdzić zapisu");
        update();
        return;
    }
    panel_.update_layout();
    panel_.update();
    panel_.group_.refresh();
    if (result == ProfileSave::Conflict) {
        open(index_);
        heading_ = shell_text("Profile changed. Review before saving.", "Profil zmieniony. Sprawdź przed zapisem.");
        update();
        return;
    }
    if (result == ProfileSave::PublishedUnsynced)
        panel_.report("Workspace sync pending", "Niepotwierdzona trwałość ustawień");
    dismiss();
}

void PanelWindow::WorkspaceMenu::dismiss() {
    hide();
    panel_.wm_.activate_window(panel_.wm_.focused_client());
}

void PanelWindow::WorkspaceMenu::on_key_down(KeyEvent &event) {
    if (event.keysym() == XK_Escape) dismiss();
}

void PanelWindow::WorkspaceMenu::on_focus_out(Event &) {
    if (!is_visible()) return;
    ::Window focus;
    int revert;
    XGetInputFocus(X11Backend::instance().display(), &focus, &revert);
    auto *handle = static_cast<X11WindowData *>(backend_handle());
    if (!handle || focus != handle->x_win) hide();
}

void PanelWindow::WorkspaceMenu::on_paint(Painter &painter) {
    auto &theme = current_theme();
    painter.fill_rect({0, 0, width(), height()}, theme.surface());
    painter.draw_text({ui_px(10), 0, width() - ui_px(20), ui_px(40)}, heading_,
                      theme.default_font(), theme.text_primary());
}

PanelWindow::GroupMenu::GroupMenu(PanelWindow &panel)
    : Window({1, 1}, shell_text("Application windows", "Okna aplikacji")), panel_(panel), list_(std::make_shared<ListBox>()),
      activate_(std::make_shared<Button>()), minimize_(std::make_shared<Button>()),
      close_(std::make_shared<Button>()), launch_(std::make_shared<Button>()),
      all_desktops_(std::make_shared<Button>()), remember_desktop_(std::make_shared<Button>()),
      forget_desktop_(std::make_shared<Button>()) {
    for (unsigned i = 0; i < WindowManager::workspace_count; ++i) {
        auto button = std::make_shared<Button>();
        button->on_click.connect([this, i] { move_to(i); });
        desktops_.push_back(button);
        add_child(button);
    }
    add_child(all_desktops_);
    all_desktops_->on_click.connect([this] { move_to(std::nullopt); });
    add_child(remember_desktop_);
    add_child(forget_desktop_);
    remember_desktop_->on_click.connect([this] { edit_rule(true); });
    forget_desktop_->on_click.connect([this] { edit_rule(false); });
    translate();
    set_override_redirect(true);
    set_visible(false);
    set_close_guard([this] { dismiss(); return false; });
    add_child(list_);
    for (auto &button : {activate_, minimize_, close_, launch_}) add_child(button);
    list_->on_selected.connect([this](int) { update_actions(); });
    list_->on_activated.connect([this](int) { activate(); });
    activate_->on_click.connect([this] { activate(); });
    minimize_->on_click.connect([this] { perform(Action::Minimize); });
    close_->on_click.connect([this] { perform(Action::Close); });
    launch_->on_click.connect([this] { launch(); });
}

void PanelWindow::GroupMenu::translate() {
    set_title(shell_text("Application windows", "Okna aplikacji"));
    activate_->set_text(shell_text("Show", "Pokaż"));
    minimize_->set_text(shell_text("Minimize", "Minimalizuj"));
    close_->set_text(shell_text("Close", "Zamknij"));
    launch_->set_text(shell_text("New window", "Nowe okno"));
    all_desktops_->set_text(shell_text("All desktops", "Wszystkie pulpity"));
    remember_desktop_->set_text(shell_text("Remember app desktop", "Zapamiętaj pulpit aplikacji"));
    forget_desktop_->set_text(shell_text("Forget desktop", "Usuń regułę pulpitu"));
}

void PanelWindow::GroupMenu::open(const Item &item, int anchor) {
    id_ = item.id;
    anchor_ = anchor;
    populate(item, true);
    if (rows_.empty() && action_ids_.empty() && pin_row_ < 0 && retry_row_ < 0) return;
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
    if (item == panel_.items_.end()) dismiss();
    else populate(*item, false);
}

PanelWindow::WindowId PanelWindow::GroupMenu::selection() const {
    int index = list_->selected();
    return index >= 0 && static_cast<size_t>(index) < rows_.size() ? rows_[index] : WindowId{};
}

std::string PanelWindow::GroupMenu::selected_action() const {
    int index = list_->selected() - static_cast<int>(rows_.size());
    return index >= 0 && size_t(index) < action_ids_.size() ? action_ids_[index] : std::string{};
}

std::string PanelWindow::GroupMenu::selected_replacement() const {
    int index = list_->selected() - pin_row_ - 1;
    return index >= 0 && size_t(index) < replacements_.size() ? replacements_[index] : std::string{};
}

static int append_actions(const XdgApp &app, std::vector<ListEntry> &entries,
                          std::vector<std::string> &ids, const std::string &restore) {
    int selected = -1;
    for (const auto &action : app.actions) {
        if (action.id == restore) selected = static_cast<int>(entries.size());
        entries.push_back({action.name, app.name, action.icon.empty() ? app.icon : action.icon});
        ids.push_back(action.id);
    }
    return selected;
}

void PanelWindow::GroupMenu::populate(const Item &item, bool opening) {
    auto previous = selection();
    auto previous_action = selected_action();
    auto previous_replacement = selected_replacement();
    bool keep_retry = retry_row_ >= 0 && list_->selected() == retry_row_;
    bool keep_pin = pin_row_ >= 0 && list_->selected() == pin_row_ && pinned_ == item.pinned &&
                    (retry_row_ >= 0) == item.unavailable;
    pinned_ = item.pinned;
    pin_row_ = retry_row_ = -1;
    replacements_.clear();
    action_ids_.clear();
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
        std::string status = wm.attention_target(root) ? shell_text("Needs attention", "Wymaga uwagi") :
                             root->minimized ? shell_text("Minimized", "Zminimalizowane") :
                             root == active ? shell_text("Active", "Aktywne") : "";
        if (!root->workspace) {
            if (!status.empty()) status += " · ";
            status += shell_text("All desktops", "Wszystkie pulpity");
        }
        entries.push_back({root->title.empty() ? heading_ : root->title, status, item.icon});
    }
    if (item.unavailable) {
        heading_ = std::string(panel_.catalog_ready_ ? shell_text("Missing app: ", "Brak aplikacji: ") :
                               shell_text("Catalog unavailable: ", "Katalog niedostępny: ")) + id_;
        retry_row_ = static_cast<int>(entries.size());
        if (!opening && keep_retry) selected = retry_row_;
        entries.push_back({shell_text("Scan for applications again", "Wykryj aplikacje ponownie"), id_, {}});
        if (panel_.catalog_ready_ && panel_.on_pin) {
            pin_row_ = static_cast<int>(entries.size());
            if (!opening && keep_pin) selected = pin_row_;
            entries.push_back({shell_text("Unpin from taskbar", "Odepnij od paska zadań"), id_, {}});
            for (const auto &candidate : *panel_.apps_) {
                if (!PinIntent::valid_id(candidate.id)) continue;
                if (!opening && previous_replacement == candidate.id) selected = static_cast<int>(entries.size());
                replacements_.push_back(candidate.id);
                entries.push_back({std::string(shell_text("Replace with: ", "Zastąp przez: ")) + candidate.name,
                                   candidate.id, candidate.icon});
            }
        }
    } else if (auto *app = catalog_entry(panel_.apps_, id_)) {
        int restored = append_actions(*app, entries, action_ids_, previous_action);
        if (!opening && !previous_action.empty()) selected = restored;
        if (panel_.on_pin) {
            pin_row_ = static_cast<int>(entries.size());
            if (!opening && keep_pin) selected = pin_row_;
            entries.push_back({pinned_ ? shell_text("Unpin from taskbar", "Odepnij od paska zadań") :
                                         shell_text("Pin to taskbar", "Przypnij do paska zadań"), {}, {}});
        }
    }
    auto area = wm.workarea();
    int row = ThemeManager::instance().control_height();
    int count = std::min(8, static_cast<int>(entries.size()));
    int actions = button_row_width(ui_px(10), {activate_, minimize_, close_, launch_});
    Size desired{std::min(area.width, std::max(ui_px(500), actions)),
                 std::min(area.height, ui_px(92) + 4 * row + count * (row + ui_px(4)))};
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
    bool pin = pin_row_ >= 0 && list_->selected() == pin_row_;
    bool run = !selected_action().empty();
    bool retry = retry_row_ >= 0 && list_->selected() == retry_row_;
    bool replace = !selected_replacement().empty();
    activate_->set_text(retry ? shell_text("Scan", "Wykryj") : replace ? shell_text("Replace", "Zastąp") :
                        pin ? (pinned_ ? shell_text("Unpin", "Odepnij") : shell_text("Pin", "Przypnij")) :
                        run ? shell_text("Run", "Uruchom") : shell_text("Show", "Pokaż"));
    activate_->set_enabled(root || pin || run || retry || replace);
    minimize_->set_enabled(root && root->allows(CanMinimize));
    bool movable = root && root->allows(CanChangeDesktop);
    all_desktops_->set_enabled(movable && root->workspace.has_value());
    bool eligible = root && panel_.wm_.can_set_workspace_rule(*root);
    auto rule = eligible ? panel_.wm_.workspace_rule(*root) : std::nullopt;
    remember_desktop_->set_enabled(eligible && root->workspace && rule != root->workspace);
    forget_desktop_->set_enabled(rule.has_value());
    std::string forget = shell_text("Forget desktop", "Usuń regułę pulpitu");
    if (rule) forget += " (" + std::to_string(*rule + 1) + ")";
    forget_desktop_->set_text(forget);
    for (unsigned i = 0; i < desktops_.size(); ++i) {
        desktops_[i]->set_text(panel_.wm_.workspaces().names[i]);
        desktops_[i]->set_enabled(movable && root->workspace != i);
    }
    close_->set_enabled(root && root->allows(CanClose));
    launch_->set_enabled(panel_.on_launch && catalog_entry(panel_.apps_, id_));
}

void PanelWindow::GroupMenu::activate() {
    if (!is_visible()) return;
    if (selection().client) return perform(Action::Show);
    if (retry_row_ >= 0 && list_->selected() == retry_row_) {
        if (panel_.on_rescan) panel_.on_rescan();
        return;
    }
    auto action = selected_action();
    auto replacement = selected_replacement();
    bool pin = pin_row_ >= 0 && list_->selected() == pin_row_;
    if (!pin && action.empty() && replacement.empty()) return;
    auto id = id_;
    bool desired = !pinned_;
    dismiss();
    if (pin || !replacement.empty()) {
        if (panel_.on_pin) panel_.on_pin(id, desired, replacement);
    } else if (panel_.on_action) panel_.on_action(id, action);
}

void PanelWindow::GroupMenu::edit_rule(bool remember) {
    auto &wm = panel_.wm_;
    if (!is_visible() || wm.client_changes_pending()) return;
    auto *root = panel_.action_target(selection());
    if (!root) return;
    wm.set_workspace_rule(*root, remember);
    dismiss();
}

void PanelWindow::GroupMenu::move_to(std::optional<unsigned> desktop) {
    auto &wm = panel_.wm_;
    if (!is_visible() || wm.client_changes_pending()) return;
    auto *root = panel_.action_target(selection());
    if (!root || !root->allows(CanChangeDesktop)) return;
    hide();
    auto *previous = wm.focused_client();
    wm.move_family(*root, desktop);
    if (previous && previous == wm.focused_client()) wm.activate_window(previous);
}

void PanelWindow::GroupMenu::perform(Action action) {
    auto &wm = panel_.wm_;
    auto id = selection();
    if (!is_visible() || !id.client || wm.client_changes_pending()) return;
    auto *root = panel_.action_target(id);
    if (!root || (action == Action::Minimize && !root->allows(CanMinimize)) ||
        (action == Action::Close && !root->allows(CanClose))) return;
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
    int desktop_y = y - 3 * (pad + row);
    list_->set_bounds({pad, ui_px(42), width() - 2 * pad, desktop_y - pad - ui_px(42)});
    constexpr int count = WindowManager::workspace_count;
    int cell = (width() - pad) / count;
    all_desktops_->set_bounds({pad, desktop_y + pad + row, width() - 2 * pad, row});
    int half = (width() - 3 * pad) / 2;
    remember_desktop_->set_bounds({pad, y - pad - row, half, row});
    forget_desktop_->set_bounds({2 * pad + half, y - pad - row, half, row});
    for (int i = 0; i < count; ++i)
        desktops_[i]->set_bounds({width() - cell * (count - i), desktop_y, cell - pad, row});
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

static std::string scope_profile() {
    return "launcher-scope-" + std::to_string(geteuid());
}

static bool load_scope(int fd, DocumentScope &scope) {
    struct stat st{};
    ProfileIO::Entries entries;
    if (fstat(fd, &st) || st.st_uid != geteuid() || !ProfileIO::read_ini(fd, entries)) return false;
    auto &value = entries["scope"];
    if (value == "standard") scope = DocumentScope::Standard;
    else if (value == "bookmarks") scope = DocumentScope::Bookmarks;
    else if (value == "both") scope = DocumentScope::Both;
    else return false;
    return true;
}

// Keep the navigation cursor independent of marks, including the implicit
// first row selected by ListBox when a page arrives.
class LauncherWindow::ResultsList final : public ListBox {
public:
    explicit ResultsList(LauncherWindow &owner) : owner_(owner) {}

private:
    LauncherWindow &owner_;

    void on_mouse_down(MouseEvent &event) override {
        if (!owner_.files_ || owner_.choosing_location_ || owner_.browsing_saved_ ||
            event.button() != MouseButton::Left) return ListBox::on_mouse_down(event);
        int index = first_visible() + event.y() / (ThemeManager::instance().control_height() + ui_px(4));
        if (owner_.documents_ && !owner_.pending_search_ && index >= 0 &&
            size_t(index) < owner_.documents_->results.size()) {
            int box = ThemeManager::instance().spacing() + 2 + ui_px(28);
            bool checkbox = owner_.documents_->results[index].kind != DocumentKind::Directory &&
                            event.x() >= box && event.x() < box + ui_px(22);
            if (!event.modifiers().ctrl && !checkbox)
                return ListBox::on_mouse_down(event);
            set_selected(index, true);
            owner_.toggle_document(index);
        }
        event.accept();
    }

    void on_key_down(KeyEvent &event) override {
        if (owner_.files_ && !owner_.choosing_location_ && !owner_.browsing_saved_ && event.keysym() == XK_space) {
            owner_.toggle_document(selected());
            event.accept();
        } else ListBox::on_key_down(event);
    }
};

LauncherWindow::LauncherWindow(AppCatalog apps)
    : Window({480, 520}, shell_text("Applications", "Aplikacje")), history_(std::make_shared<Button>()),
      remove_(std::make_shared<Button>()), remember_(std::make_shared<Button>()), pick_(std::make_shared<Button>()),
      mode_(std::make_shared<Button>()), scope_button_(std::make_shared<Button>()),
      kind_button_(std::make_shared<Button>()), location_button_(std::make_shared<Button>()),
      clear_filters_(std::make_shared<Button>()),
      previous_page_(std::make_shared<Button>()), next_page_(std::make_shared<Button>()),
      mark_(std::make_shared<Button>()),
      content_button_(std::make_shared<Button>()),
      date_from_(std::make_shared<TextBox>()), date_to_(std::make_shared<TextBox>()),
      min_size_(std::make_shared<TextBox>()), max_size_(std::make_shared<TextBox>()),
      scope_(ProfileIO::read_profile<DocumentScope>(scope_profile(), DocumentScope::Both, load_scope)),
      apps_(std::move(apps)),
      actions_(std::make_shared<Button>()),
      search_(std::make_shared<TextBox>()), list_(std::make_shared<ResultsList>(*this)) {
    rebuild_index();
    set_override_redirect(true);
    set_visible(false);
    add_child(search_);
    for (auto *button : {&pins_button_, &pin_open_, &pin_up_, &pin_down_, &unpin_, &pin_rename_, &pin_bind_, &repair_pins_, &paste_pins_, &export_pins_}) {
        *button = std::make_shared<Button>();
        add_child(*button);
    }
    pin_label_ = std::make_shared<TextBox>();
    pin_path_ = std::make_shared<TextBox>();
    add_child(pin_label_);
    add_child(pin_path_);
    pins_button_->on_click.connect([this] { toggle_pins(); });
    export_pins_->on_click.connect([this] { start_pin_export(); });
    repair_pins_->on_click.connect([this] {
        if (pin_export_) return pick_pin_project(true);
        pin_batch_ ? pick_pin_project(false) : toggle_relocation();
    });
    paste_pins_->on_click.connect([this] {
        if (pin_export_) return run_pins(list_->selected(), {}, {}, false, {}, ProjectAction::Refresh);
        read_pin_batch(false);
    });
    pin_open_->on_click.connect([this] {
        if (pin_export_) {
            if (pin_export_->target.path.empty()) return pick_pin_project(true);
            return run_pins(list_->selected(), {}, {}, false, {}, ProjectAction::Publish);
        }
        if (pin_batch_) return read_pin_batch(true);
        relocation_ ? preview_relocation(true) : check_pin(true);
    });
    pin_up_->on_click.connect([this] {
        if (pin_export_) return mark_export(false);
        relocation_ ? mark_relocation(false) : edit_pin(PinEdit::Up);
    });
    pin_down_->on_click.connect([this] {
        if (pin_export_) return mark_export(true);
        if (!relocation_) return edit_pin(PinEdit::Down);
        for (auto &row : relocation_->rows)
            if (row.state == PinnedDocumentRelocation::State::Match) row.selected = true;
        show_relocation(list_->selected());
    });
    unpin_->on_click.connect([this] {
        if (pin_export_) {
            if (!pin_export_->confirm_discard) {
                pin_export_->confirm_discard = true;
                return show_pin_export(list_->selected());
            }
            return run_pins(0, {}, {}, false, {}, ProjectAction::Discard);
        }
        relocation_ ? mark_relocation(true) : edit_pin(PinEdit::Remove);
    });
    pin_rename_->on_click.connect([this] {
        if (!pin_export_) return edit_pin(PinEdit::Rename);
        pin_export_->base.clear();
        pin_export_->base_version = {};
        run_pins(list_->selected());
    });
    pin_bind_->on_click.connect([this] {
        if (pin_export_) return pick_pin_project(false);
        if (pin_batch_) {
            bool select = !pin_batch_->count();
            for (auto &row : pin_batch_->rows) row.selected = select && row.target;
            return show_pin_batch(list_->selected());
        }
        relocation_ ? preview_relocation() : edit_pin(PinEdit::Bind);
    });
    pin_label_->on_return_pressed.connect([this](const std::string &) {
        relocation_ ? pin_path_->set_focus() : edit_pin(PinEdit::Rename);
    });
    pin_label_->on_text_changed.connect([this](const std::string &) { if (relocation_) invalidate_relocation(); });
    pin_path_->on_return_pressed.connect([this](const std::string &) { relocation_ ? preview_relocation() : check_pin(false); });
    pin_path_->on_text_changed.connect([this](const std::string &) {
        pin_preview_.reset();
        if (!browsing_pins_ || pin_batch_ || pin_export_) return;
        if (relocation_) return invalidate_relocation();
        pin_status_ = shell_text("Enter an absolute path and preview it", "Podaj ścieżkę bezwzględną i sprawdź ją");
        update_button();
        update();
    });
    saved_name_ = std::make_shared<TextBox>();
    add_child(saved_name_);
    transfer_path_ = std::make_shared<TextBox>();
    add_child(transfer_path_);
    for (auto *button : {&saved_button_, &save_button_, &rename_button_, &delete_button_, &update_button_,
                         &import_searches_, &export_searches_, &revisions_button_}) {
        *button = std::make_shared<Button>();
        add_child(*button);
    }
    using Edit = SavedDocumentSearches::Edit;
    import_searches_->on_click.connect([this] {
        if (transfer_) choose_transfer_folder();
        else start_transfer(true);
    });
    export_searches_->on_click.connect([this] { start_transfer(false); });
    revisions_button_->on_click.connect([this] { browse_revisions(); });
    saved_button_->on_click.connect([this] { toggle_saved(); });
    update_button_->on_click.connect([this] { update_saved(); });
    save_button_->on_click.connect([this] {
        if (transfer_) finish_transfer();
        else if (searches_pending()) recover_searches();
        else edit_saved(Edit::Create);
    });
    rename_button_->on_click.connect([this] {
        if (transfer_) rename_transfer();
        else edit_saved(Edit::Rename);
    });
    delete_button_->on_click.connect([this] {
        if (transfer_) replace_transfer();
        else if (searches_pending()) recover_searches(true);
        else edit_saved(Edit::Remove);
    });
    saved_name_->on_return_pressed.connect([this](const std::string &) {
        if (transfer_) rename_transfer();
        else edit_saved(Edit::Create);
    });
    for (auto &box : {date_from_, date_to_, min_size_, max_size_}) {
        add_child(box);
        box->on_text_changed.connect([this](const std::string &) { if (files_) filter(); });
        box->on_return_pressed.connect([this](const std::string &) { launch(list_->selected()); });
    }
    add_child(mode_);
    add_child(content_button_);
    content_button_->on_click.connect([this] { toggle_content(); });
    add_child(scope_button_);
    scope_button_->on_click.connect([this] { cycle_scope(); });
    add_child(kind_button_);
    add_child(location_button_);
    add_child(clear_filters_);
    add_child(previous_page_);
    add_child(next_page_);
    previous_page_->on_click.connect([this] { change_page(true); });
    next_page_->on_click.connect([this] { change_page(false); });
    kind_button_->on_click.connect([this] { cycle_kind(); });
    location_button_->on_click.connect([this] { toggle_locations(); });
    clear_filters_->on_click.connect([this] { cycle_scope(true); });
    add_child(history_);
    add_child(remove_);
    add_child(remember_);
    remember_->on_click.connect([this] {
        if (recent_ && on_history_enabled) on_history_enabled(!history_enabled_);
    });
    add_child(pick_);
    review_button_ = std::make_shared<Button>();
    add_child(review_button_);
    review_button_->on_click.connect([this] { toggle_review(); });
    reports_button_ = std::make_shared<Button>();
    add_child(reports_button_);
    reports_button_->on_click.connect([this] { if (on_collection_reports) on_collection_reports(); });
    project_button_ = std::make_shared<Button>();
    add_child(project_button_);
    project_button_->on_click.connect([this] { open_project(); });
    new_path_ = std::make_shared<TextBox>();
    add_child(new_path_);
    for (auto *button : {&forget_, &relocate_, &duplicate_}) {
        *button = std::make_shared<Button>();
        add_child(*button);
    }
    forget_->on_click.connect([this] { run_review(ReviewAction::Remove); });
    relocate_->on_click.connect([this] { run_review(ReviewAction::Move); });
    duplicate_->on_click.connect([this] {
        if (duplicate_row_ >= 0 && duplicate_row_ == list_->selected()) run_review(ReviewAction::Retry);
    });
    add_child(mark_);
    export_button_ = std::make_shared<Button>();
    add_child(export_button_);
    export_button_->on_click.connect([this] { export_collection(); });
    copy_files_ = std::make_shared<Button>(shell_text("Copy files (Ctrl+C)", "Kopiuj pliki (Ctrl+C)"));
    add_child(copy_files_);
    copy_files_->on_click.connect([this] { export_collection(true); });
    mark_->on_click.connect([this] { toggle_document(list_->selected()); });
    pick_->on_click.connect([this] {
        if (reviewing_) return run_review(ReviewAction::Clear);
        if (!marked_.empty()) launch(list_->selected());
        else if (on_pick_documents) on_pick_documents();
    });
    history_->on_click.connect([this] { toggle_recent(); });
    remove_->on_click.connect([this] { remove_recent(false); });
    set_close_guard([this] { dismiss(); return false; });
    mode_->on_click.connect([this] { toggle_files(); });
    add_child(actions_);
    add_child(list_);
    actions_->on_click.connect([this] { if (recent_) remove_recent(true); else toggle_actions(); });
    search_->on_text_changed.connect([this](const std::string &) { if (!reviewing_ && action_app_.empty()) filter(); });
    search_->on_return_pressed.connect([this](const std::string &) { launch(list_->selected()); });
    list_->on_selected.connect([this](int index) {
        if (reviewing_) {
            duplicate_row_ = -1;
            new_path_->set_text({});
        }
        if (browsing_pins_) return select_pin(index);
        if (transfer_) saved_name_->set_text({});
        if (choosing_location_ && candidate_ >= 0 && candidate_ != index) {
            candidate_ = -1;
            retry_revision_ = 0;
            edit_status_ = nullptr;
        }
        update_button();
        update();
    });
    list_->on_activated.connect([this](int index) { launch(index); });
    run_review(ReviewAction::Load);
}

struct LauncherWindow::PinJob {
    std::shared_ptr<PinnedDocumentExport> project;
    ProjectAction action{};
    FilePicker::SaveTarget target;
    PinnedDocuments profile;
    std::shared_ptr<PinnedDocumentImport> batch;
    std::atomic<bool> cancelled{};
    enum class Owner { Idle, Check, Current, Stale };
    std::atomic<Owner> owner{Owner::Idle};
    std::optional<PinnedDocumentRelocation> relocation;
    bool apply{};
    std::optional<PinnedDocuments::List> next;
    std::optional<PinnedDocuments::Entry> add;
    int index{};
    uint64_t generation{};
    pthread_t thread{};
    Save result{Save::Failed};
    std::atomic<bool> done{};

    static void *run(void *arg) {
        auto &job = *static_cast<PinJob *>(arg);
        if (job.project) {
            try {
                job.project->execute(job.action, job.target);
            } catch (const std::bad_alloc &) {
                job.project->journal_error = true;
                job.project->discarded = job.action == ProjectAction::Recover;
                job.project->result = job.project->sync_only() ? SearchCollectionExport::Result::Unsynced : SearchCollectionExport::Result::Failed;
            }
        } else if (job.batch && job.batch->source) {
            job.result = job.apply ? job.batch->apply_manifest(job.profile, job.cancelled)
                                   : job.batch->preview_manifest(job.profile, job.cancelled);
        } else if (job.batch) {
            if (!job.apply) job.result = job.batch->preview(job.profile);
            else job.result = job.batch->apply(job.profile, [&] {
                // Only the UI thread touches the X connection. Bound the wait
                // while the staged profile is locked, including during shutdown.
                auto idle = Owner::Idle;
                if (!job.owner.compare_exchange_strong(idle, Owner::Check)) return false;
                for (int i = 0; i < 200 && job.owner == Owner::Check; ++i) usleep(5000);
                return job.owner == Owner::Current;
            });
        } else if (job.relocation) {
            job.result = job.apply ? job.relocation->apply(job.profile) : Save::Saved;
            job.relocation->preview(job.profile.entries, true);
        } else {
            PinnedDocuments::List additions;
            if (job.add) additions.push_back(*job.add);
            job.result = job.profile.transact(std::move(job.next), additions);
        }
        job.done = true;
        return nullptr;
    }
};

void LauncherWindow::run_pins(int index, std::optional<PinnedDocuments::List> next,
                              std::optional<PinnedDocuments::Entry> add, bool apply, FilePicker::SaveTarget target, ProjectAction action) {
    if (pin_job_) return;
    auto job = std::make_shared<PinJob>();
    job->profile = pins_;
    if (action == ProjectAction::Recover || (browsing_pins_ && pin_export_)) {
        job->action = action;
        job->project = action == ProjectAction::Recover ? std::make_shared<PinnedDocumentExport>() :
                       std::make_shared<PinnedDocumentExport>(*pin_export_);
        job->target = std::move(target);
    }
    if (pin_batch_) job->batch = std::make_shared<PinnedDocumentImport>(*pin_batch_);
    job->relocation = relocation_;
    job->apply = apply;
    job->index = index;
    job->generation = search_generation_;
    job->next = std::move(next);
    job->add = std::move(add);
    pin_job_ = job;
    if (pthread_create(&job->thread, nullptr, PinJob::run, job.get())) {
        pin_job_.reset();
        if (job->project && pin_export_) pin_export_->journal_error = true;
        if (!apply) pin_batch_.reset();
        export_status_ = shell_text("Cannot start pin update", "Nie można zaktualizować przypięć");
        pin_status_ = export_status_;
    } else {
        pin_timer_ = Application::instance()->set_interval(25, [this] { poll_pins(); });
        pin_status_ = search_status();
        if (files_) export_status_ = search_status();
    }
    update_button();
    update();
}

void LauncherWindow::poll_pins() {
    if (pin_job_ && pin_job_->owner == PinJob::Owner::Check) {
        pin_job_->owner = pin_batch_ && X11Backend::instance().selection_current(pin_batch_->offer->owner)
            ? PinJob::Owner::Current : PinJob::Owner::Stale;
    }
    if (!pin_job_ || !pin_job_->done) return;
    Application::instance()->cancel_timer(pin_timer_);
    pin_timer_ = 0;
    auto job = std::move(pin_job_);
    pthread_join(job->thread, nullptr);
    if (job->project) {
        using Result = SearchCollectionExport::Result;
        auto result = job->project->result;
        if (!job->project->current_account()) {
            pin_export_.reset();
            return recover_pin_export();
        }
        if (job->project->discarded) {
            pin_export_.reset();
            if (job->project->journal_error) pin_status_ = shell_text("Cannot read export journal", "Nie można odczytać dziennika eksportu");
            if (browsing_pins_) return run_pins(0);
        } else if (result == Result::Saved) {
            pins_ = job->project->profile;
            pin_export_.reset();
            pin_status_ = shell_text("Project saved", "Zapisano projekt");
            if (browsing_pins_) {
                std::vector<ListEntry> rows;
                for (const auto &e : pins_.entries) rows.push_back({e.label, e.file.path, e.folder ? ":folder" : ":file"});
                auto status = pin_status_;
                list_->set_entries(std::move(rows));
                list_->set_selected(job->index);
                select_pin(job->index);
                pin_status_ = status;
            }
        } else {
            pin_export_ = std::move(job->project);
            if (browsing_pins_) show_pin_export(job->index);
        }
        update_button();
        update();
        if (on_search_status && (!browsing_pins_ || !pin_export_) &&
            (job->action != ProjectAction::Recover || pin_export_)) on_search_status();
        return;
    }
    bool same_profile = pins_.entries == job->profile.entries;
    pins_ = std::move(job->profile);
    const char *message = nullptr;
    if (job->result == Save::Conflict) message = shell_text("List or target changed; review again", "Lista lub obiekt zmieniony. Sprawdź ponownie");
    else if (job->result == Save::PublishedUnsynced) message = shell_text("Disk sync pending", "Nie potwierdzono zapisu na dysk");
    else if (job->result == Save::Failed && job->add && pins_.entries.size() >= PinnedDocuments::limit)
        message = shell_text("Pin limit reached", "Osiągnięto limit przypięć");
    else if (job->result != Save::Saved) message = shell_text("Cannot read or save pins", "Błąd odczytu lub zapisu przypięć");
    if (browsing_pins_ && pin_batch_ && job->batch) {
        using Issue = PinnedDocumentImport::Issue;
        if (job->batch->issue == Issue::Changed)
            message = shell_text("Project changed, unreadable or over 512 KiB", "Projekt zmieniony, nieczytelny lub ponad 512 KiB");
        else if (job->batch->issue == Issue::Invalid)
            message = shell_text("Invalid files0 records", "Nieprawidłowe rekordy files0");
        else if (job->batch->issue == Issue::TooMany)
            message = shell_text("Project limit: 256 entries", "Limit projektu: 256 wpisów");
        else if (job->batch->error) message = *job->batch->error == FileSelection::Error::TooMany
            ? shell_text("Select at most 256 items", "Wybierz najwyżej 256 pozycji")
            : shell_text("Invalid file list", "Nieprawidłowa lista plików");
        else if (job->batch->full) message = shell_text("Not enough free pins; review again", "Brak miejsca na przypięcia. Sprawdź ponownie");
        else if (!job->batch->source && (job->owner == PinJob::Owner::Stale ||
                 (!job->apply && !X11Backend::instance().selection_current(pin_batch_->offer->owner))))
            message = shell_text("Clipboard changed", "Schowek zmieniony");
        else if (!message && job->apply) message = shell_text("Pins saved", "Zapisano przypięcia");
        bool changed_rows = job->apply && same_profile && job->batch->source && job->batch->ready() &&
                            job->batch->unavailable > pin_batch_->unavailable;
        if (!message || changed_rows) {
            pin_batch_ = std::move(job->batch);
            show_pin_batch(0);
            if (changed_rows) pin_status_ = shell_text("Targets changed. Review remaining pins.", "Obiekty zmienione. Sprawdź pozostałe przypięcia.");
            list_->set_focus();
            if (on_search_status) on_search_status();
            return;
        }
        pin_batch_.reset();
    }
    if (browsing_pins_ && relocation_ && job->relocation) {
        relocation_ = std::move(job->relocation);
        pin_label_->set_text(relocation_->from);
        pin_path_->set_text(relocation_->to);
        show_relocation(job->index);
        if (message) pin_status_ = message;
        else if (job->apply) pin_status_ = shell_text("Selected pins saved", "Zapisano wybrane przypięcia");
        else if (relocation_->to.empty()) {
            if (std::any_of(relocation_->rows.begin(), relocation_->rows.end(), [](const auto &row) {
                return row.state == PinnedDocumentRelocation::State::NewVersion;
            })) list_->set_focus();
            else pin_path_->set_focus();
        }
    } else if (browsing_pins_) {
        std::vector<ListEntry> rows;
        for (auto &e : pins_.entries) rows.push_back({e.label, e.file.path, e.folder ? ":folder" : ":file"});
        list_->set_entries(std::move(rows));
        int index = std::min(job->index, int(pins_.entries.size()) - 1);
        list_->set_selected(index);
        select_pin(index);
        if (message) {
            pin_preview_.reset();
            pin_status_ = message;
        }
        if (index >= 0) list_->set_focus();
    } else if (job->add && files_ && job->generation == search_generation_) {
        export_status_ = message ? message : shell_text("Pinned", "Przypięto");
    }
    update_button();
    update();
    if (on_search_status) on_search_status();
}

void LauncherWindow::cancel_pin_batch() {
    if (std::exchange(reading_pins_, false)) X11Backend::instance().cancel_pastes(&reading_pins_);
    if (pin_job_ && pin_job_->batch) {
        pin_job_->owner = PinJob::Owner::Stale;
        pin_job_->cancelled = true;
    }
    pin_batch_.reset();
}

void LauncherWindow::read_pin_batch(bool apply) {
    if (!browsing_pins_ || pin_export_ || relocation_ || reading_pins_ || pin_job_ || apply != bool(pin_batch_)) return;
    if (apply) {
        auto n = pin_batch_->count();
        if (!pin_batch_->ready() || !n || n + pins_.entries.size() > PinnedDocuments::limit) return;
        int index = list_->selected();
        if (index >= 0 && size_t(index) < pin_batch_->rows.size() && pin_batch_->rows[index].selected) {
            if (!PinnedDocuments::valid_label(pin_label_->text())) return edit_pin(PinEdit::Rename);
            pin_batch_->rows[index].target->label = pin_label_->text();
        }
        if (pin_batch_->source) return run_pins(int(pins_.entries.size()), {}, {}, true);
    }
    reading_pins_ = true;
    pin_status_ = shell_text("Reading clipboard…", "Odczyt schowka…");
    update_button();
    update();
    X11Backend::instance().paste_data(backend_handle(),
        {FileSelection::search_cut, FileSelection::native, FileSelection::gnome, FileSelection::uris},
        [this, apply](std::optional<X11Backend::SelectionData> data) {
            if (!reading_pins_) return;
            reading_pins_ = false;
            if (!data || !X11Backend::instance().selection_current(data->owner) ||
                (apply && (data->owner != pin_batch_->offer->owner || data->format != pin_batch_->offer->format ||
                           data->bytes != pin_batch_->offer->bytes))) {
                pin_status_ = apply ? shell_text("Clipboard changed. Go back and retry.", "Schowek zmieniony. Wróć i ponów.")
                                    : shell_text("No files on clipboard", "Brak plików w schowku");
                if (apply) pin_batch_->offer.reset();
                update_button();
                return update();
            }
            if (!apply) {
                pin_batch_ = std::make_shared<PinnedDocumentImport>();
                pin_batch_->offer = std::make_shared<const X11Backend::SelectionData>(std::move(*data));
            }
            run_pins(0, {}, {}, apply);
        }, &reading_pins_);
}

void LauncherWindow::show_pin_batch(int index) {
    std::vector<ListEntry> entries;
    for (const auto &row : pin_batch_->rows) {
        auto problem = pin_batch_->problems.find(row.path);
        const char *state = row.duplicate ? shell_text("Pinned or repeated", "Przypięty lub powtórzony") :
            !row.target && problem != pin_batch_->problems.end() ? shell_text("Identity conflict", "Konflikt tożsamości") :
            !row.target ? shell_text("Unavailable or changed", "Niedostępny lub zmieniony") :
            row.target->folder ? shell_text("Folder", "Katalog") : shell_text("Document", "Dokument");
        std::string title = row.selected ? "[x] " : row.target ? "[ ] " : "";
        title += state;
        if (!row.target && problem != pin_batch_->problems.end() && problem->second != row.path) title += " · " + problem->second;
        if (row.target) title += " · " + row.target->label;
        entries.push_back({title, row.path, row.target && row.target->folder ? ":folder" : ":file"});
    }
    list_->set_entries(std::move(entries), true);
    list_->set_selected(index);
    select_pin(index);
}

bool LauncherWindow::pin_export_pending() const { return bool(pin_export_); }
bool LauncherWindow::pin_export_busy() const { return pin_job_ && pin_job_->project; }
bool LauncherWindow::pin_export_durable() const { return pin_export_ && pin_export_->durable && !pin_export_->journal_error; }

void LauncherWindow::recover_pin_export() {
    if (!pin_export_ && !pin_job_ && geteuid() == getuid()) run_pins(0, {}, {}, false, {}, ProjectAction::Recover);
}

void LauncherWindow::resume_pin_export() {
    if (!pin_export_pending()) return;
    browsing_pins_ = true;
    show_pin_export(0);
    list_->set_focus();
}

void LauncherWindow::start_pin_export() {
    if (!browsing_pins_ || pin_export_ || pin_job_ || reading_pins_ || pin_batch_ || relocation_ || pins_.entries.empty()) return;
    pin_export_ = std::make_shared<PinnedDocumentExport>();
    pin_export_->profile = pins_;
    run_pins(list_->selected());
}

void LauncherWindow::show_pin_export(int index) {
    using State = PinnedDocumentExport::State;
    using Result = SearchCollectionExport::Result;
    const auto &draft = *pin_export_;
    std::vector<ListEntry> items;
    for (size_t i = 0; i < draft.rows.size(); ++i) {
        const auto &pin = draft.profile.entries[i];
        const auto &row = draft.rows[i];
        std::string title = row.selected ? "[x] " : "[ ] ";
        title += row.state == State::Missing ? shell_text("Missing or unreadable", "Brak lub niedostępny") :
                 row.state == State::Replaced ? shell_text("Changed", "Zmieniony") :
                 row.state == State::Outside ? shell_text("Outside base", "Poza bazą") :
                 shell_text("Available", "Dostępny");
        items.push_back({title + " · " + pin.label, row.path, pin.folder ? ":folder" : ":file"});
    }
    list_->set_entries(std::move(items), true);
    list_->set_selected(index);
    pin_label_->set_text(draft.base.empty() ? shell_text("Absolute paths", "Ścieżki bezwzględne") : draft.base);
    select_pin(index);
    pin_status_ = pin_job_ ? search_status() :
        draft.confirm_discard ? shell_text("Discard recovery data? Published files will remain.", "Odrzucić dziennik? Opublikowane pliki pozostaną.") :
        draft.journal_error ? shell_text("Journal not confirmed. Recheck before leaving.", "Nie zapisano dziennika. Sprawdź przed wyjściem.") :
        draft.published ? shell_text("Published. Retry directory sync only.", "Opublikowano. Ponów synchronizację katalogu.") :
        draft.sync_only() ? shell_text("Publication uncertain. Verify and sync only.", "Niepewna publikacja. Tylko kontrola i synchronizacja.") :
        draft.profile_changed ? shell_text("Pins changed. Recheck the list.", "Przypięcia zmienione. Sprawdź listę.") :
        draft.result == Result::Conflict ? shell_text("Name conflict. Choose another destination.", "Konflikt nazwy. Wybierz inny cel.") :
        draft.result == Result::Failed ? shell_text("Check free space and permissions. Retry.", "Sprawdź miejsce i uprawnienia. Ponów zapis.") :
        draft.result == Result::BaseChanged ? shell_text("Base changed. Select again.", "Baza zmieniona. Wybierz ponownie.") :
        draft.result == Result::Stale ? shell_text("Missing or changed item. Check selection.", "Brak lub zmiana obiektu. Sprawdź wybór.") :
        draft.result == Result::Alias ? shell_text("Two pins refer to the same object", "Dwa przypięcia wskazują ten sam obiekt") :
        draft.count() && !draft.ready() ? shell_text("Review unavailable or outside items", "Sprawdź niedostępne wpisy lub wpisy poza bazą") :
        !draft.target.path.empty() ? shell_text("Review selection and destination before saving", "Przejrzyj wybór i cel przed zapisem") :
        shell_text("Select files and folders in list order", "Wybierz pliki i katalogi w kolejności listy");
    update_button();
    update();
}

void LauncherWindow::mark_export(bool all) {
    if (!pin_export_ || pin_job_ || pin_export_->sync_only()) return;
    auto &rows = pin_export_->rows;
    int i = list_->selected();
    if (all) {
        bool select = !pin_export_->count();
        for (auto &row : rows) row.selected = select;
    } else if (i >= 0 && size_t(i) < rows.size()) rows[i].selected = !rows[i].selected;
    run_pins(i);
}

void LauncherWindow::pick_pin_project(bool save) {
    if (project_timer_ || pin_job_ || !browsing_pins_ || !is_visible()) return;
    if (pin_export_ && pin_export_->sync_only()) return;
    if (save && (!pin_export_ || !pin_export_->ready())) return;
    if (!suspend_launcher()) return;
    if (save) {
        project_picker_ = std::make_shared<FilePicker>(shell_text("Save pin project", "Zapisz projekt przypięć"), true, "pins.files0");
        project_picker_->set_save_extension(".files0");
        project_picker_->on_save().connect([this](const FilePicker::SaveTarget &target) {
            run_pins(list_->selected(), {}, {}, false, target);
        });
    } else {
        std::string initial = pin_export_ ? pin_export_->base : pin_batch_->root;
        if (initial.empty() && pin_export_) initial = pin_export_->common_parent();
        project_picker_ = std::make_shared<FilePicker>(shell_text("Choose base folder", "Wybierz katalog bazowy"), false, initial);
        project_picker_->choose_directory().connect([this](const std::string &path, file_version_t version) {
            if (path.empty()) return;
            if (pin_export_) {
                pin_export_->base = path;
                pin_export_->base_version = version;
                run_pins(list_->selected());
            } else {
                auto batch = std::make_shared<PinnedDocumentImport>();
                batch->source = pin_batch_->source;
                batch->root = path;
                batch->root_version = version;
                pin_batch_ = std::move(batch);
                run_pins(0);
            }
        });
    }
    show_export_dialog(*project_picker_);
    project_timer_ = Application::instance()->set_interval(30, [this] { poll_project(); });
}

void LauncherWindow::toggle_pins() {
    if (browsing_pins_ && pin_export_) return dismiss();
    if (reading_pins_ || pin_batch_) {
        cancel_pin_batch();
        list_->set_entries({});
        if (!pin_job_) run_pins(0);
        return;
    }
    if (relocation_) return toggle_relocation();
    if (recent_ || reviewing_ || !action_app_.empty() || browsing_saved_ || choosing_location_) return;
    if (files_) {
        if (!calendar_current()) return;
        int i = list_->selected();
        if (pin_job_ || pending_search_ || !documents_ || i < 0 || size_t(i) >= documents_->results.size()) return;
        const auto &hit = documents_->results[i];
        if (!hit.current()) {
            export_status_ = shell_text("Result changed; search again", "Wynik zmieniony. Ponów wyszukiwanie");
            return update();
        }
        return run_pins(0, {}, PinnedDocuments::Entry{hit.name, {hit.path(), hit.version, hit.parent},
                                                      hit.kind == DocumentKind::Directory});
    }
    browsing_pins_ = !browsing_pins_;
    pin_preview_.reset();
    if (browsing_pins_) {
        if (pin_export_) {
            show_pin_export(0);
            list_->set_focus();
            return;
        }
        list_->set_entries({});
        pin_label_->set_text({});
        pin_path_->set_text({});
        pin_status_ = shell_text("Updating pins…", "Aktualizacja przypięć…");
        if (!pin_job_) run_pins(0);
        list_->set_focus();
    } else {
        filter();
        search_->set_focus();
    }
    update_button();
    layout_controls();
    update();
}

void LauncherWindow::toggle_relocation() {
    if (!browsing_pins_ || pin_job_ || reading_pins_ || pin_batch_) return;
    pin_preview_.reset();
    if (relocation_) relocation_.reset();
    else {
        relocation_.emplace();
        pin_label_->set_text({});
        pin_path_->set_text({});
    }
    layout_controls();
    run_pins(list_->selected());
}

void LauncherWindow::invalidate_relocation() {
    relocation_.emplace();
    show_relocation(list_->selected());
    pin_status_ = shell_text("Preview both absolute paths before selecting pins", "Sprawdź obie pełne ścieżki przed wyborem przypięć");
}

void LauncherWindow::preview_relocation(bool apply) {
    if (!relocation_ || pin_job_) return;
    auto from = pin_label_->text(), to = pin_path_->text();
    for (auto path : {&from, &to})
        if (path->size() > 1 && path->back() == '/') path->pop_back();
    if (!to.empty() && (!PinnedDocuments::valid_base(from) || !PinnedDocuments::valid_base(to) || from == to)) {
        pin_status_ = shell_text("Use distinct absolute folders or leave New blank for versions", "Podaj różne pełne ścieżki lub zostaw pole Nowa puste dla wersji");
        return update();
    }
    if (apply && (!relocation_->count() || from != relocation_->from || to != relocation_->to)) return;
    relocation_->from = from;
    relocation_->to = to;
    run_pins(list_->selected(), {}, {}, apply);
}

void LauncherWindow::show_relocation(int index) {
    using State = PinnedDocumentRelocation::State;
    std::vector<ListEntry> entries;
    size_t versions = 0;
    for (size_t i = 0; i < pins_.entries.size(); ++i) {
        const auto &pin = pins_.entries[i];
        ListEntry entry{pin.label, pin.file.path, pin.folder ? ":folder" : ":file"};
        if (i < relocation_->rows.size()) {
            const auto &row = relocation_->rows[i];
            const char *status = "";
            switch (row.state) {
            case State::Available: status = shell_text("Available", "Dostępny"); break;
            case State::Missing: status = shell_text("Unavailable", "Niedostępny"); break;
            case State::Replaced: status = shell_text("Replaced", "Podmieniony"); break;
            case State::ParentChanged: status = shell_text("Parent changed", "Zmieniony katalog nadrzędny"); break;
            case State::NewVersion: status = shell_text("New version", "Nowa wersja"); ++versions; break;
            case State::Outside: status = shell_text("Outside base", "Poza bazą"); break;
            case State::Unreadable: status = shell_text("Missing or unsafe", "Brak lub niedostępny"); break;
            case State::WrongType: status = shell_text("Wrong type", "Inny typ"); break;
            case State::Duplicate: status = shell_text("Already pinned", "Już przypięty"); break;
            case State::Match: status = shell_text("Match", "Zgodny"); break;
            case State::Different: status = shell_text("Different object", "Inny obiekt"); break;
            }
            std::string prefix = row.selected ? "[x] " : row.target ? "[ ] " : "";
            auto detail = row.path.empty() ? pin.file.path : row.path;
            if (row.state == State::NewVersion) {
                detail = row.mime.empty() ? shell_text("Unknown type", "Nieznany typ") : row.mime;
                detail += " · " + std::to_string(row.target->size) + " B · ";
                detail += row.handler.id.empty() ? shell_text("No application", "Brak aplikacji") :
                          row.handler.name.empty() ? row.handler.id : row.handler.name;
            }
            entry = {prefix + status + " · " + pin.label, detail,
                     pin.folder ? ":folder" : ":file"};
        }
        entries.push_back(std::move(entry));
    }
    list_->set_entries(std::move(entries), true);
    list_->set_selected(pins_.entries.empty() ? -1 : std::clamp(index, 0, int(pins_.entries.size()) - 1));
    select_pin(list_->selected());
    if (versions) pin_status_ = shell_text("New versions: ", "Nowe wersje: ") + std::to_string(versions) + " · " + pin_status_;
    else if (relocation_->to.empty()) pin_status_ = relocation_->from.empty()
        ? shell_text("No unavailable pins", "Brak niedostępnych przypięć")
        : shell_text("Check the old base and enter the new folder", "Sprawdź starą bazę i podaj nowy katalog");
}

void LauncherWindow::mark_relocation(bool confirm) {
    int index = list_->selected();
    if (!relocation_ || pin_job_ || index < 0 || size_t(index) >= relocation_->rows.size()) return;
    auto &row = relocation_->rows[index];
    if (!row.target) return;
    bool needs_confirmation = !row.selected && row.state == PinnedDocumentRelocation::State::Different;
    if (needs_confirmation != confirm) {
        pin_status_ = shell_text("Different object — confirm separately", "Inny obiekt — potwierdź oddzielnie");
        return update();
    }
    row.selected = !row.selected;
    show_relocation(index);
}

void LauncherWindow::select_pin(int index) {
    if (pin_export_) {
        pin_path_->set_text(!pin_export_->target.path.empty() ? pin_export_->target.path :
            index >= 0 && size_t(index) < pin_export_->rows.size() ? pin_export_->rows[index].path : "");
        update_button();
        return update();
    }
    if (pin_batch_) {
        auto &batch = *pin_batch_;
        if (index < 0 || size_t(index) >= batch.rows.size()) return;
        const auto &row = batch.rows[index];
        pin_label_->set_text(row.target ? row.target->label : "");
        pin_path_->set_text(row.path);
        auto total = pins_.entries.size() + batch.count();
        pin_status_ = total > PinnedDocuments::limit ? shell_text("Over limit: ", "Ponad limit: ") : shell_text("Pins: ", "Przypięcia: ");
        pin_status_ += std::to_string(total) + "/" + std::to_string(PinnedDocuments::limit) +
            shell_text(" · duplicates: ", " · duplikaty: ") + std::to_string(batch.duplicates) +
            shell_text(" · unavailable: ", " · niedostępne: ") + std::to_string(batch.unavailable);
        update_button();
        return update();
    }
    if (relocation_) {
        if (index >= 0 && size_t(index) < pins_.entries.size()) {
            const auto &old = pins_.entries[index];
            pin_status_ = old.file.path;
            if (size_t(index) < relocation_->rows.size()) {
                const auto &row = relocation_->rows[index];
                if (row.state == PinnedDocumentRelocation::State::Different)
                    pin_status_ = std::to_string(old.file.version.inode) + " → " +
                                  std::to_string(row.target->file.version.inode) + " · " + pin_status_;
            }
        }
        update_button();
        return update();
    }
    pin_preview_.reset();
    bool valid = index >= 0 && size_t(index) < pins_.entries.size();
    pin_label_->set_text(valid ? pins_.entries[index].label : "");
    pin_path_->set_text(valid ? pins_.entries[index].file.path : "");
    if (valid) check_pin(false);
    else {
        pin_status_ = shell_text("Pin files and folders from search results", "Przypinaj pliki i katalogi z wyników wyszukiwania");
        update_button();
        update();
    }
}

void LauncherWindow::check_pin(bool open) {
    if (reading_pins_) return;
    if (pin_export_) return mark_export(false);
    if (pin_batch_) return edit_pin(PinEdit::Remove);
    if (relocation_) return mark_relocation(false);
    int index = list_->selected();
    if (!browsing_pins_ || pin_job_ || index < 0 || size_t(index) >= pins_.entries.size()) return;
    const auto &old = pins_.entries[index];
    if (open && pin_path_->text() != old.file.path) return check_pin(false);
    auto now = PinnedDocuments::inspect(pin_path_->text());
    pin_preview_.reset();
    if (!now) pin_status_ = shell_text("Unavailable or unsafe path. Enter a new location.", "Ścieżka niedostępna lub niebezpieczna. Podaj nową.");
    else if (old.folder != now->folder) pin_status_ = shell_text("Different object type. Choose another path.", "Inny typ obiektu. Wybierz inną ścieżkę.");
    else if (std::any_of(pins_.entries.begin(), pins_.entries.end(), [&](const auto &e) {
        return &old != &e && e.file.path == now->file.path;
    })) pin_status_ = shell_text("This location is already pinned", "Ta lokalizacja jest już przypięta");
    else if (old.replaced_by(*now)) {
        if (open) return toggle_relocation();
        pin_status_ = shell_text("New version — open to review replacements", "Nowa wersja — otwórz, aby przejrzeć zmiany");
    } else if (old.file.path == now->file.path && !old.matches(*now)) {
        pin_status_ = old.same_location(*now) ? shell_text("Folder replaced", "Katalog podmieniony") :
                                               shell_text("Parent folder changed", "Zmieniony katalog nadrzędny");
    } else if (!old.matches(*now)) {
        bool moved = DocumentLaunch::same_object(old.file.version, now->file.version);
        pin_status_ = moved ? shell_text("Location changed", "Zmiana lokalizacji") : shell_text("Different object", "Inny obiekt");
        pin_status_ += " · " + std::to_string(old.file.version.inode) + " → " + std::to_string(now->file.version.inode);
        pin_preview_ = std::move(now);
    } else if (open) {
        if (!now->folder) return dispatch_hits({{now->file}, {}});
        dismiss();
        if (on_directory) on_directory(now->file, false);
        return;
    } else pin_status_ = old.folder ? shell_text("Folder · Szponter", "Katalog · Szponter") :
                                      shell_text("Document · default application", "Dokument · domyślna aplikacja");
    update_button();
    update();
}

void LauncherWindow::edit_pin(PinEdit edit) {
    int index = list_->selected();
    if (reading_pins_) return;
    if (pin_batch_) {
        auto &rows = pin_batch_->rows;
        if (pin_job_ || !pin_batch_->ready() || index < 0 || size_t(index) >= rows.size() || !rows[index].target) return;
        auto &row = rows[index];
        if (edit == PinEdit::Remove) row.selected = !row.selected;
        else if (edit == PinEdit::Rename) {
            if (!PinnedDocuments::valid_label(pin_label_->text())) {
                pin_status_ = shell_text("Invalid or empty label", "Nieprawidłowa lub pusta etykieta");
                return update();
            }
            row.target->label = pin_label_->text();
        } else if (edit == PinEdit::Up || edit == PinEdit::Down) {
            int next = index + (edit == PinEdit::Up ? -1 : 1);
            if (next < 0 || size_t(next) >= rows.size()) return;
            std::swap(row, rows[next]);
            index = next;
        }
        return show_pin_batch(index);
    }
    if (!browsing_pins_ || pin_job_ || index < 0 || size_t(index) >= pins_.entries.size()) return;
    if (relocation_) {
        const auto &path = pins_.entries[index].file.path;
        pin_label_->set_text(path.substr(0, std::max<size_t>(1, path.rfind('/'))));
        return invalidate_relocation();
    }
    auto next = pins_.entries;
    auto &entry = next[index];
    if (edit == PinEdit::Bind) {
        if (!pin_preview_) return check_pin(false);
        auto now = PinnedDocuments::inspect(pin_path_->text());
        if (!now || now->file.path == entry.file.path || !now->matches(*pin_preview_)) return check_pin(false);
        entry.file = now->file;
    } else if (edit == PinEdit::Rename) {
        if (!PinnedDocuments::valid_label(pin_label_->text())) {
            pin_status_ = shell_text("Invalid or empty label", "Nieprawidłowa lub pusta etykieta");
            return update();
        }
        entry.label = pin_label_->text();
    } else if (edit == PinEdit::Remove) next.erase(next.begin() + index);
    else {
        index += edit == PinEdit::Up ? -1 : 1;
        if (index < 0 || size_t(index) >= next.size()) return;
        std::swap(entry, next[index]);
    }
    run_pins(index, std::move(next));
}

struct LauncherWindow::FailureJob {
    Journal journal;
    Journal::List incoming;
    ReviewAction action{};
    size_t index{};
    std::string path;
    file_version_t scope{};
    bool pinned{};
    uint64_t generation{};
    pthread_t thread{};
    Save result{Save::Failed};
    std::atomic<bool> done{}, stop{};

    static void *run(void *arg) {
        auto &job = *static_cast<FailureJob *>(arg);
        // A pin may have waited behind an earlier launch. Refresh change
        // counters only for the same document in the same directory.
        if (job.pinned) {
            for (auto &entry : job.incoming) {
                auto now = PinnedDocuments::inspect(entry.file.path);
                if (now && PinnedDocuments::Entry{{}, entry.file}.matches(*now)) entry.file = now->file;
                else entry.state = Journal::State::Stale;
            }
        }
        job.result = job.journal.run(job.action, job.index, std::move(job.incoming), job.path, job.scope, job.stop);
        job.done = true;
        return nullptr;
    }
};

LauncherWindow::~LauncherWindow() {
    close_project();
    cancel_pin_batch();
    if (failure_timer_ && Application::instance()) Application::instance()->cancel_timer(failure_timer_);
    if (failure_job_) {
        failure_job_->stop = true;
        pthread_join(failure_job_->thread, nullptr);
    }
    if (pin_job_) pthread_join(pin_job_->thread, nullptr);
    if (pin_timer_ && Application::instance()) Application::instance()->cancel_timer(pin_timer_);
    if (saved_timer_ && Application::instance()) Application::instance()->cancel_timer(saved_timer_);
    if (export_timer_ && Application::instance()) Application::instance()->cancel_timer(export_timer_);
    export_picker_.reset();
    if (export_job_) pthread_join(export_job_->thread, nullptr);
    cancel_search();
}

void LauncherWindow::toggle_files() {
    if (reviewing_ || !action_app_.empty()) return;
    transfer_.reset();
    clear_location_choice();
    browsing_saved_ = false;
    choosing_location_ = false;
    recent_ = false;
    files_ = !files_;
    set_title(files_ ? shell_text("Files", "Pliki") : shell_text("Applications", "Aplikacje"));
    filter();
    layout_controls(); // Measure the new action label after switching modes.
    search_->set_focus();
}

void LauncherWindow::toggle_locations() {
    clear_location_choice();
    choosing_location_ = !choosing_location_;
    picker_scope_ = scope_;
    filter();
    if (!choosing_location_) search_->set_focus();
}

void LauncherWindow::clear_location_choice() {
    location_choices_.clear();
    candidate_ = -1;
    retry_revision_ = 0;
    edit_status_ = nullptr;
}

void LauncherWindow::toggle_content() {
    if (choosing_location_ && editing_) return;
    kind_ = kind_ == DocumentKind::Content ? DocumentKind::Any : DocumentKind::Content;
    if (choosing_location_) { update_button(); return; }
    filter();
    search_->set_focus();
}

void LauncherWindow::cycle_kind() {
    if (choosing_location_ && editing_) return;
    kind_ = kind_ == DocumentKind::Any ? DocumentKind::Text :
            kind_ == DocumentKind::Text ? DocumentKind::Image :
            kind_ == DocumentKind::Image ? DocumentKind::Directory : DocumentKind::Any;
    if (choosing_location_) { update_button(); return; }
    filter();
    search_->set_focus();
}

void LauncherWindow::reset_ranges() {
    for (auto &box : {date_from_, date_to_, min_size_, max_size_}) box->set_text({});
    range_error_ = nullptr;
}

void LauncherWindow::cycle_scope(bool reset) {
    if (!files_) return;
    if (!reset && editing_ && !location_.empty() && !choosing_location_) return toggle_locations();
    clear_location_choice();
    if (choosing_location_ && editing_ && !reset) {
        picker_scope_ = picker_scope_ == DocumentScope::Both ? DocumentScope::Standard :
                        picker_scope_ == DocumentScope::Standard ? DocumentScope::Bookmarks : DocumentScope::Both;
        return filter();
    }
    location_.clear();
    location_version_ = {};
    if (reset) {
        reset_ranges();
        choosing_location_ = false;
        kind_ = DocumentKind::Any;
        if (scope_ == DocumentScope::Both && !scope_unsaved_) {
            filter();
            search_->set_focus();
            return;
        }
    }
    scope_ = reset ? DocumentScope::Both : scope_ == DocumentScope::Both ? DocumentScope::Standard :
             scope_ == DocumentScope::Standard ? DocumentScope::Bookmarks : DocumentScope::Both;
    const char *value = scope_ == DocumentScope::Standard ? "standard" :
                        scope_ == DocumentScope::Bookmarks ? "bookmarks" : "both";
    std::string error;
    auto published = scope_;
    auto status = saved_->temporary() ? ProfileSave::Saved : ProfileIO::update_profile(scope_profile(), published, load_scope,
        [](DocumentScope) { return ProfileSave::Saved; },
        [value](FILE *out) { return fprintf(out, "scope=%s\n", value) >= 0; }, error);
    scope_unsaved_ = status != ProfileSave::Saved;
    filter();
    if (!choosing_location_) search_->set_focus();
}

void LauncherWindow::toggle_recent() {
    if (reviewing_ || !action_app_.empty()) return;
    transfer_.reset();
    clear_location_choice();
    browsing_saved_ = false;
    choosing_location_ = false;
    files_ = false;
    recent_ = !recent_;
    set_title(recent_ ? shell_text("Recent applications", "Ostatnie aplikacje") : shell_text("Applications", "Aplikacje"));
    filter();
    layout_controls();
    if (recent_) {
        list_->set_focus();
        if (on_recent) on_recent();
    } else search_->set_focus();
}

void LauncherWindow::set_recent(const std::vector<std::string> &ids, bool enabled, HistoryStatus status) {
    if (ids == recent_ids_ && enabled == history_enabled_ && status == history_status_) return;
    history_enabled_ = enabled;
    history_status_ = status;
    recent_ids_ = ids;
    if (!recent_) return;
    int index = list_->selected();
    std::string id;
    if (index >= 0 && size_t(index) < visible_apps_.size()) id = (*apps_)[visible_apps_[index]].id;
    filter(visible_apps_.empty() ? nullptr : &id);
}

void LauncherWindow::remove_recent(bool all) {
    if (!recent_ || recent_ids_.empty() || !on_remove_recent) return;
    int index = list_->selected();
    if (!all && (index < 0 || size_t(index) >= visible_apps_.size())) return;
    on_remove_recent(all ? std::string{} : (*apps_)[visible_apps_[index]].id);
    list_->set_focus();
}

void LauncherWindow::cancel_search() {
    if (choosing_location_) clear_location_choice();
    export_status_ = nullptr;
    marked_.clear();
    ++search_generation_;
    auto *app = Application::instance();
    if (calendar_timer_ && app) app->cancel_timer(calendar_timer_);
    calendar_timer_ = 0;
    active_search_.reset();
    restore_row_.reset();
    restore_marks_.clear();
    if (debounce_ && app) app->cancel_timer(debounce_);
    debounce_ = 0;
    if (pending_search_) {
        pending_search_->cancelled = true;
        if (app) app->unwatch_fd(pending_search_->fd);
        pending_search_.reset();
    }
    documents_.reset();
    search_failed_ = false;
}

SavedDocumentSearches::Entry LauncherWindow::criteria() const {
    SavedDocumentSearches::Entry value{saved_name_->text(), search_->text(), scope_, kind_, location_, location_version_,
                                      min_size_->text(), max_size_->text(), date_from_->text(), date_to_->text()};
    if (choosing_location_ && documents_ && candidate_ >= 0 && size_t(candidate_) < location_choices_.size()) {
        value.scope = picker_scope_;
        value.location = candidate_ ? documents_->locations[candidate_ - 1] : std::string{};
        value.directory = location_choices_[candidate_];
    }
    return value;
}

// The worker owns a private snapshot, never the popup or its callbacks. A
// dismissed popup can therefore finish saving while logout waits for it.
struct LauncherWindow::SavedJob {
    std::shared_ptr<SavedDocumentSearches> profile;
    std::function<Save(SavedDocumentSearches &)> work;
    Save result{Save::Failed};
    std::atomic<bool> done{};

    static void *run(void *arg) {
        std::unique_ptr<std::shared_ptr<SavedJob>> owner(static_cast<std::shared_ptr<SavedJob> *>(arg));
        auto &job = **owner;
        job.result = job.work(*job.profile);
        job.done = true;
        return nullptr;
    }
};

const char *LauncherWindow::search_status() const {
    if (pin_export_pending() && (browsing_pins_ || !searches_pending()))
        return pin_job_ ? shell_text("Saving pin project…", "Zapis projektu przypięć…") :
            pin_export_->sync_only() ? shell_text("Project sync pending", "Projekt oczekuje na synchronizację") :
            shell_text("Prepared pin project", "Przygotowany projekt przypięć");
    if (failure_job_) return shell_text("Checking documents…", "Sprawdzanie dokumentów…");
    if (pin_job_) return shell_text("Updating pins…", "Aktualizacja przypięć…");
    if (export_job_) return shell_text("Saving document list…", "Zapisywanie listy dokumentów…");
    if (saved_job_) return shell_text("Checking searches…", "Sprawdzanie wyszukiwań…");
    if (saved_result_ == Save::Conflict) return shell_text("Profile changed. Retry or discard edit", "Profil zmieniony. Ponów lub odrzuć zmianę");
    if (saved_result_ == Save::PublishedUnsynced) return shell_text("Disk sync pending", "Nie potwierdzono zapisu na dysk");
    if (saved_result_ == Save::Indeterminate) return shell_text("Search save unverified", "Nie zweryfikowano zapisu wyszukiwań");
    return shell_text("Cannot save or recover searches", "Błąd zapisu lub odzyskiwania wyszukiwań");
}

void LauncherWindow::run_saved(std::function<Save(SavedDocumentSearches &)> work, std::function<void(Save)> finish,
                               bool defer_on_failure) {
    if (saved_job_) return;
    auto job = std::make_shared<SavedJob>();
    job->profile = std::make_shared<SavedDocumentSearches>(*saved_);
    job->work = std::move(work);
    pthread_attr_t attr;
    pthread_t thread;
    int error = pthread_attr_init(&attr);
    if (!error) {
        auto owner = new std::shared_ptr<SavedJob>(job);
        error = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        if (!error) error = pthread_create(&thread, &attr, SavedJob::run, owner);
        pthread_attr_destroy(&attr);
        if (error) delete owner;
    }
    if (error) {
        if (defer_on_failure && !saved_->temporary()) deferred_save_ = std::move(job->work);
        saved_result_ = Save::Failed;
        if (finish) finish(Save::Failed);
        else if (browsing_saved_) show_saved(search_status());
        return;
    }
    saved_job_ = job;
    saved_finish_ = std::move(finish);
    job_view_ = saved_view_;
    saved_timer_ = Application::instance()->set_interval(25, [this] { poll_saved(); });
    if (browsing_saved_) saved_status_ = search_status();
    else if (editing_) edit_status_ = search_status();
    if (files_) { update_button(); update(); }
}

void LauncherWindow::poll_saved() {
    if (!saved_job_ || !saved_job_->done) return;
    Application::instance()->cancel_timer(saved_timer_);
    saved_timer_ = 0;
    saved_ = std::move(saved_job_->profile);
    saved_result_ = saved_job_->result;
    saved_job_.reset();
    auto finish = std::move(saved_finish_);
    if (finish && job_view_ == saved_view_ && files_) finish(saved_result_);
    else if (browsing_saved_) show_saved(searches_pending() ? search_status() : nullptr);
    else if (files_) { update_button(); update(); }
    if (on_search_status) on_search_status();
}

void LauncherWindow::recover_searches(bool discard) {
    if (saved_job_) {
        if (browsing_saved_) { update_button(); update(); }
        return;
    }
    if (saved_->temporary()) {
        if (browsing_saved_) show_saved();
        return;
    }
    if (deferred_save_ && !discard) {
        auto work = std::move(deferred_save_);
        deferred_save_ = {};
        return run_saved(std::move(work));
    }
    deferred_save_ = {};
    run_saved([discard](auto &profile) { return profile.refresh(discard); });
}

void LauncherWindow::toggle_saved() {
    if (!files_) return;
    if (transfer_) {
        if (transfer_->comparing >= 0) return show_transfer(transfer_->comparing);
        if (mapping_row_ >= 0) return show_transfer(mapping_row_);
        return show_saved();
    }
    ++saved_view_;
    copy_draft_.reset();
    if (choosing_location_ && candidate_ >= 0 && candidate_ == list_->selected()) copy_draft_ = criteria();
    clear_location_choice();
    browsing_saved_ = !browsing_saved_;
    choosing_location_ = false;
    if (browsing_saved_) {
        cancel_search();
        saved_name_->set_text({});
        list_->set_entries({});
        saved_status_ = shell_text("Loading…", "Wczytywanie…");
        recover_searches();
    } else {
        filter();
        search_->set_focus();
    }
    layout_controls();
}

void LauncherWindow::show_saved(const char *message) {
    if (transfer_) saved_name_->set_text({});
    transfer_.reset();
    mapping_row_ = -1;
    saved_status_ = message;
    std::vector<ListEntry> rows;
    for (const auto &e : saved_->entries()) {
        auto detail = e.query;
        if (e.kind == DocumentKind::Content) detail = shell_text("Content: ", "Treść: ") + detail;
        for (auto *part : {&e.location, &e.minimum, &e.maximum, &e.from, &e.to})
            if (!part->empty()) detail += (detail.empty() ? "" : " · ") + *part;
        rows.push_back({e.name, detail, ":folder"});
    }
    list_->set_entries(std::move(rows));
    list_->set_visible(!saved_->entries().empty());
    update_button();
    layout_controls();
    if (saved_->entries().empty()) saved_name_->set_focus();
    else list_->set_focus();
    update();
}

void LauncherWindow::start_transfer(bool importing) {
    if (!browsing_saved_ || searches_pending() || transfer_) return;
    auto path = transfer_path_->text();
    if (importing && (path.empty() || path.front() != '/')) {
        saved_status_ = shell_text("Enter an absolute file path", "Podaj pełną ścieżkę pliku");
        transfer_path_->set_focus();
        return update();
    }
    auto draft = std::make_shared<TransferDraft>();
    int index = importing ? 0 : std::max(0, list_->selected());
    run_saved([draft, importing, path, index](auto &profile) {
        bool ok = importing ? draft->read_file(path, profile.version()) : draft->prepare_export(profile.entries(), index);
        return ok ? Save::Saved : Save::Failed;
    }, [this, draft, index](Save result) {
        if (result != Save::Saved) return show_saved(shell_text("Invalid or unreadable file", "Błędny lub niedostępny plik"));
        transfer_ = draft;
        show_transfer(index);
    }, false);
}

void LauncherWindow::TransferDraft::prepare_history(const SavedDocumentSearches &profile) {
    importing = restoring = true;
    preview = profile.version();
    roots = DocumentSearch::account_roots();
    for (const auto *paths : {&roots.standard, &roots.bookmarks}) {
        for (const auto &path : *paths) {
            SearchCriteria candidate;
            candidate.location = path;
            if (!szpont_lversion(path.c_str(), &candidate.directory) && candidate.location_current())
                folders[path] = candidate.directory;
        }
    }
    for (const auto &revision : profile.history()) {
        auto e = revision.entry;
        auto source = e.location.empty() ? "ALL" : e.location;
        if (!e.location.empty() && (!roots.includes(e.scope, e.location) || !e.location_current())) {
            e.location.clear();
            e.directory = {};
        }
        rows.push_back({std::move(e), source, false});
    }
}

static std::string search_description(const SavedDocumentSearches::Entry &e) {
    const char *kinds[] = {shell_text("Any", "Wszystko"), shell_text("Folders", "Katalogi"),
        shell_text("Files", "Pliki"), shell_text("Text", "Tekst"), shell_text("Images", "Obrazy"), shell_text("Content", "Treść")};
    std::string detail = e.scope == DocumentScope::Standard ? "XDG" : e.scope == DocumentScope::Bookmarks ?
        shell_text("Bookmarks", "Zakładki") : shell_text("Both", "Oba zakresy");
    return detail + " · " + kinds[unsigned(e.kind)];
}

void LauncherWindow::browse_revisions() {
    if (!browsing_saved_ || searches_pending()) return;
    if (!transfer_) {
        auto draft = std::make_shared<TransferDraft>();
        return run_saved([draft](auto &profile) {
            auto result = profile.refresh();
            if (result == Save::Saved) draft->prepare_history(profile);
            return result;
        }, [this, draft](Save result) {
            if (result != Save::Saved) return show_saved(search_status());
            if (draft->rows.empty()) return show_saved(shell_text("No previous versions", "Brak poprzednich wersji"));
            transfer_ = draft;
            show_transfer(0);
        }, false);
    }
    int index = list_->selected();
    if (index < 0 || mapping_row_ >= 0 || size_t(index) >= transfer_->rows.size()) return;
    transfer_->comparing = index;
    std::vector<ListEntry> items;
    auto describe = [&](const char *title, const SearchCriteria &e) {
        items.push_back({title, e.revision ? "#" + std::to_string(e.revision) : "", {}});
        auto field = [&](const char *label, std::string_view text) {
            do {
                size_t n = std::min<size_t>(36, text.size());
                while (n < text.size() && (text[n] & 0xc0) == 0x80) --n;
                items.push_back({label, n ? std::string(text.substr(0, n)) : "—", {}});
                text.remove_prefix(n);
                label = "…";
            } while (!text.empty());
        };
        field(shell_text("Name", "Nazwa"), e.name);
        field(shell_text("Query", "Zapytanie"), e.query);
        field(shell_text("Scope / type", "Zakres / typ"), search_description(e));
        field(shell_text("Folder", "Katalog"), e.location);
        field(shell_text("Size", "Rozmiar"), e.minimum + " … " + e.maximum);
        field(shell_text("Modified", "Modyfikacja"), e.from + " … " + e.to);
    };
    const auto &candidate = transfer_->rows[index].entry;
    if (transfer_->restoring) describe(shell_text("Previous", "Poprzednia"), saved_->history()[index].entry);
    else describe(shell_text("Import", "Import"), candidate);
    auto key = search_key(candidate.name);
    auto &active = saved_->entries();
    auto it = std::find_if(active.begin(), active.end(), [&](const auto &e) { return search_key(e.name) == key; });
    if (it != active.end()) {
        const auto &old = transfer_->restoring ? saved_->history()[index].entry : candidate;
        std::string changes;
        auto difference = [&](bool differs, const char *label) {
            if (!differs) return;
            if (!changes.empty()) changes += ", ";
            changes += label;
        };
        difference(old.name != it->name, shell_text("name", "nazwa"));
        difference(old.query != it->query, shell_text("query", "zapytanie"));
        difference(old.scope != it->scope, shell_text("scope", "zakres"));
        difference(old.kind != it->kind, shell_text("type", "typ"));
        difference(old.location != it->location || (!old.location.empty() &&
                   !DocumentLaunch::same_object(old.directory, it->directory)), shell_text("folder", "katalog"));
        difference(old.minimum != it->minimum || old.maximum != it->maximum, shell_text("size", "rozmiar"));
        difference(old.from != it->from || old.to != it->to, shell_text("dates", "daty"));
        items.insert(items.begin(), ListEntry{shell_text("Differences", "Różnice"),
                     changes.empty() ? shell_text("None", "Brak") : changes, {}});
        describe(shell_text("Current", "Bieżąca"), *it);
    } else items.push_back({shell_text("Name available", "Nazwa dostępna"), candidate.name, {}});
    saved_status_ = shell_text("Compare versions", "Porównanie wersji");
    list_->set_entries(std::move(items));
    list_->set_selected(0);
    update_button();
    layout_controls();
    list_->set_focus();
    update();
}

void LauncherWindow::replace_transfer() {
    int i = list_->selected();
    if (searches_pending() || mapping_row_ >= 0 || transfer_->comparing >= 0 || i < 0 || size_t(i) >= transfer_->rows.size()) return;
    auto &row = transfer_->rows[i];
    for (const auto &e : saved_->entries()) {
        if (search_key(e.name) != search_key(row.entry.name)) continue;
        auto &expected = transfer_->replace[i];
        expected = expected ? 0 : e.revision;
        row.selected = expected != 0;
        return show_transfer(i);
    }
}

void LauncherWindow::show_transfer(int index) {
    transfer_->comparing = -1;
    transfer_->replace.resize(transfer_->rows.size());
    mapping_row_ = -1;
    saved_name_->set_text({});
    std::vector<ListEntry> items;
    for (const auto &row : transfer_->rows) {
        const auto &e = row.entry;
        std::string name = row.selected ? "[x] " : "[ ] ";
        if (transfer_->replace[items.size()]) name += shell_text("Replace: ", "Zastąp: ");
        else if (transfer_->importing && transfer_->conflict(items.size(), saved_->entries()))
            name += shell_text("Conflict: ", "Konflikt: ");
        if (row.missing()) name += shell_text("Folder? ", "Katalog? ");
        auto detail = search_description(e);
        if (transfer_->restoring) {
            const char *reasons[] = {"", shell_text("Updated", "Zmieniono"), shell_text("Renamed", "Zmieniono nazwę"),
                shell_text("Deleted", "Usunięto"), shell_text("Import", "Import"), shell_text("Restore", "Przywrócenie")};
            name += std::string(reasons[unsigned(saved_->history()[items.size()].action)]) + " · ";
            detail = "#" + std::to_string(e.revision).substr(0, 8) + " · " + detail;
        }
        if (!e.minimum.empty() || !e.maximum.empty()) detail += " · " + e.minimum + "…" + e.maximum;
        if (!e.from.empty() || !e.to.empty()) detail += " · " + e.from + "…" + e.to;
        if (!e.query.empty()) detail += " · " + e.query;
        items.push_back({name + e.name, detail, ":folder"});
    }
    list_->set_entries(std::move(items));
    list_->set_visible(true);
    list_->set_selected(index);
    saved_status_ = transfer_->restoring ? shell_text("History · newest first", "Historia · od najnowszych") :
                    transfer_->importing ? shell_text("Import preview", "Podgląd importu") :
                                         shell_text("Export to a new file", "Eksport do nowego pliku");
    update_button();
    layout_controls();
    list_->set_focus();
    update();
}

void LauncherWindow::select_transfer(int index) {
    if (searches_pending() || index < 0) return;
    if (transfer_->comparing >= 0) return show_transfer(transfer_->comparing);
    if (mapping_row_ >= 0) {
        if (size_t(index) >= transfer_folders_.size()) return;
        auto &row = transfer_->rows[mapping_row_];
        const auto &path = transfer_folders_[index];
        if (transfer_->restoring) {
            row.entry.location = path;
            row.entry.directory = transfer_->folders.at(path);
        } else transfer_->map(row, path);
        return show_transfer(mapping_row_);
    }
    if (size_t(index) >= transfer_->rows.size()) return;
    auto &row = transfer_->rows[index];
    row.selected = !row.selected;
    if (!row.selected) transfer_->replace[index] = 0;
    show_transfer(index);
}

void LauncherWindow::choose_transfer_folder() {
    int index = list_->selected();
    if (mapping_row_ >= 0 || index < 0 || !transfer_->importing || searches_pending()) return;
    const auto &row = transfer_->rows[index];
    if (row.source == "ALL") return;
    transfer_folders_ = transfer_->choices(row);
    if (transfer_->restoring)
        for (const auto &[path, version] : transfer_->folders)
            if (transfer_->roots.includes(row.entry.scope, path)) transfer_folders_.push_back(path);
    if (transfer_folders_.empty()) {
        saved_status_ = shell_text("No folders in scope; skip entry", "Brak katalogów w zakresie; pomiń wpis");
        return update();
    }
    mapping_row_ = index;
    std::vector<ListEntry> items;
    for (const auto &path : transfer_folders_) items.push_back({path, row.source, ":folder"});
    list_->set_entries(std::move(items));
    saved_status_ = shell_text("Choose a replacement folder", "Wybierz katalog zastępczy");
    update_button();
    layout_controls();
    list_->set_focus();
    update();
}

void LauncherWindow::rename_transfer() {
    int index = list_->selected();
    if (!transfer_->importing || searches_pending() || mapping_row_ >= 0 || index < 0) return;
    auto candidate = transfer_->rows[index].entry;
    candidate.name = saved_name_->text();
    if (!candidate.valid()) {
        saved_status_ = shell_text("Enter a valid name", "Podaj poprawną nazwę");
        saved_name_->set_focus();
        return update();
    }
    transfer_->rows[index].entry.name = candidate.name;
    transfer_->replace[index] = 0;
    transfer_->rows[index].selected = true;
    show_transfer(index);
}

void LauncherWindow::finish_transfer() {
    if (searches_pending() || mapping_row_ >= 0) return;
    SavedDocumentSearches::List batch;
    std::vector<unsigned long> replace;
    size_t total = saved_->entries().size();
    for (size_t i = 0; i < transfer_->rows.size(); ++i) {
        const auto &row = transfer_->rows[i];
        if (!row.selected) continue;
        auto expected = transfer_->replace[i];
        if (transfer_->importing && (row.missing() || transfer_->conflict(i, {}) ||
            (!expected && SavedDocumentSearches::duplicate(saved_->entries(), row.entry.name)))) {
            show_transfer(int(i));
            saved_status_ = row.missing() ? shell_text("Choose a folder or skip", "Wybierz katalog lub pomiń") :
                                            shell_text("Rename, replace or skip", "Zmień nazwę, zastąp lub pomiń");
            return update();
        }
        batch.push_back(row.entry);
        replace.push_back(expected);
        if (!expected) ++total;
    }
    if (batch.empty() || (transfer_->importing && total > SavedDocumentSearches::limit)) {
        saved_status_ = batch.empty() ? shell_text("Select searches", "Zaznacz wyszukiwania") :
                                        shell_text("Limit: 32 searches", "Limit: 32 wyszukiwania");
        return update();
    }
    auto draft = std::move(transfer_);
    auto path = transfer_path_->text();
    saved_name_->set_text({});
    show_saved();
    run_saved([draft, path, batch = std::move(batch), replace = std::move(replace)](auto &profile) mutable {
        return draft->importing ? profile.import_selected(std::move(batch), draft->preview, std::move(replace), draft->restoring) : draft->write_file(path);
    }, [this, draft](Save result) {
        if (draft->restoring && result == Save::Saved) {
            if (std::count_if(draft->rows.begin(), draft->rows.end(), [](const auto &r) { return r.selected; }) == 1)
                return apply_saved(saved_->entries().back());
            return show_saved(shell_text("Searches restored", "Przywrócono wyszukiwania"));
        }
        if (result == Save::Saved) return show_saved(draft->importing ? shell_text("Imported", "Zaimportowano") :
                                                                        shell_text("Exported", "Wyeksportowano"));
        if (!draft->importing && result == Save::Failed) {
            transfer_ = draft;
            show_transfer(0);
            saved_status_ = shell_text("Use a new, writable file path", "Podaj nową ścieżkę do zapisu");
            transfer_path_->set_focus();
            return update();
        }
        show_saved(result == Save::Conflict ? shell_text("Profile changed; review again", "Profil zmieniony; sprawdź ponownie") :
                   result == Save::Failed ? shell_text("Check folders and retry", "Sprawdź katalogi i ponów") : search_status());
    }, false);
}

void LauncherWindow::edit_saved(SavedDocumentSearches::Edit edit) {
    if (!browsing_saved_ || searches_pending()) return;
    using Edit = SavedDocumentSearches::Edit;
    auto value = criteria();
    if (edit == Edit::Create && copy_draft_) {
        value = *copy_draft_;
        value.name = saved_name_->text();
    }
    int index = list_->selected();
    if (edit != Edit::Create && (index < 0 || size_t(index) >= saved_->entries().size())) return;
    if (edit != Edit::Remove && search_key(value.name).empty()) {
        saved_status_ = shell_text("Enter a new name first", "Najpierw wpisz nową nazwę");
        saved_name_->set_focus();
        return update();
    }
    if (edit == Edit::Create && !value.valid()) {
        saved_status_ = shell_text("Check name, query and filters", "Sprawdź nazwę, zapytanie i filtry");
        return update();
    }
    bool editing_target = editing_ && edit != Edit::Create &&
                          saved_->entries()[index].revision == editing_->revision;
    run_saved([edit, index, value](auto &profile) { return profile.edit(edit, index, value); },
              [this, edit, editing_target](Save status) {
        if (searches_pending()) return show_saved(search_status());
        if (status == Save::Conflict) return show_saved(shell_text("Name taken or search changed", "Nazwa zajęta lub wyszukiwanie zmienione"));
        if (status != Save::Saved) return show_saved(shell_text("Save failed (limit: 32)", "Zapis nieudany (limit: 32)"));
        if (edit == Edit::Create && copy_draft_) {
            copy_draft_.reset();
            return apply_saved(saved_->entries().back());
        }
        if (editing_target) {
            if (edit == Edit::Rename) editing_ = saved_->entries().back();
            else editing_.reset();
        }
        saved_name_->set_text({});
        show_saved();
        if (edit != Edit::Remove) list_->set_selected(int(saved_->entries().size()) - 1);
    });
}

void LauncherWindow::restore_saved(int index) {
    if (searches_pending() || index < 0 || size_t(index) >= saved_->entries().size()) return;
    auto e = saved_->entries()[index];
    run_saved([](auto &profile) { return profile.refresh(); }, [this, e](Save status) {
        if (status != Save::Saved) return show_saved(search_status());
        for (const auto &now : saved_->entries())
            if (now.name == e.name && now.revision == e.revision) return apply_saved(now);
        show_saved(shell_text("Search changed or unavailable", "Wyszukiwanie zmienione lub niedostępne"));
    });
}

void LauncherWindow::apply_saved(const SavedDocumentSearches::Entry &e) {
    editing_ = e;
    load_criteria(e);
    toggle_saved();
}

void LauncherWindow::load_criteria(const SearchCriteria &e) {
    scope_ = e.scope;
    kind_ = e.kind;
    location_ = e.location;
    location_version_ = e.directory;
    search_->set_text(e.query);
    min_size_->set_text(e.minimum);
    max_size_->set_text(e.maximum);
    date_from_->set_text(e.from);
    date_to_->set_text(e.to);
}

void LauncherWindow::update_saved() {
    if (!files_ || browsing_saved_ || !editing_ || !marked_.empty()) return;
    auto value = criteria();
    value.name = editing_->name;
    value.revision = retry_revision_ ? retry_revision_ : editing_->revision;
    if (choosing_location_ && (!documents_ || candidate_ < 0 || candidate_ != list_->selected() ||
                               size_t(candidate_) >= location_choices_.size())) return;
    auto report = [this](const char *message) {
        edit_status_ = message;
        update_button();
        update();
    };
    if (!value.valid()) return report(shell_text("Check query and filters", "Sprawdź zapytanie i filtry"));
    if (searches_pending()) return report(shell_text("Resolve save in F11", "Rozstrzygnij zapis w F11"));
    run_saved([value](auto &profile) { return profile.edit(SavedDocumentSearches::Edit::Update, -1, value); },
              [this, value, report](Save status) {
        if (!editing_) return;
        if (searches_pending()) return report(shell_text("Resolve save in F11", "Rozstrzygnij zapis w F11"));
        if (status == Save::Conflict) {
            retry_revision_ = 0;
            for (const auto &now : saved_->entries()) {
                if (now.name != value.name) continue;
                if (now.revision == editing_->revision)
                    return report(shell_text("Conflict. Retry save", "Konflikt. Ponów zapis"));
                // Only an explicit second action may replace this exact revision.
                retry_revision_ = now.revision;
                return report(shell_text("Changed. Overwrite or F11: copy", "Zmieniono. Nadpisz lub F11: kopia"));
            }
            return report(shell_text("Entry gone. F11: save copy", "Brak wpisu. F11: zapisz kopię"));
        }
        if (status != Save::Saved)
            return report(shell_text("Save failed. Check folder (F5)", "Błąd zapisu. Sprawdź katalog (F5)"));
        editing_ = saved_->entries().back();
        scope_ = editing_->scope;
        location_ = editing_->location;
        location_version_ = editing_->directory;
        choosing_location_ = false;
        clear_location_choice();
        filter();
        report(saved_->temporary() ? shell_text("Updated for session", "Zmieniono w tej sesji") : shell_text("Updated", "Zaktualizowano"));
        search_->set_focus();
    });
}

bool LauncherWindow::check_location() {
    if (choosing_location_ || location_.empty()) return true;
    file_version_t now{};
    if (!szpont_lversion(location_.c_str(), &now) && DocumentLaunch::same_object(location_version_, now)) return true;
    cancel_search();
    list_->set_entries({});
    range_error_ = shell_text("Location changed. Choose again (F5)", "Lokalizacja zmieniona. Wybierz ponownie (F5)");
    update_button();
    update();
    return false;
}

bool LauncherWindow::calendar_current() {
    if (!active_search_ || active_search_->calendar.current()) return true;
    auto &active = *active_search_;
    if (active.expression.from.empty() && active.expression.to.empty()) {
        // Only the labels changed. Keep the cursor, page and running scan.
        active.expression.parse_ranges(active.filters, shell_text, &active.calendar);
        if (documents_) show_results(true);
        return true;
    }

    auto expression = std::move(active.expression);
    auto row = std::move(restore_row_);
    auto marks = std::move(restore_marks_);
    if (documents_) {
        int index = list_->selected();
        if (index >= 0 && size_t(index) < documents_->results.size()) row = documents_->results[index].file();
        marks = std::move(marked_);
    }
    cancel_search();
    restore_row_ = std::move(row);
    restore_marks_ = std::move(marks);
    find_documents(std::move(expression));
    return false;
}

void LauncherWindow::find_documents(SearchCriteria expression) {
    visible_apps_.clear();
    list_->set_entries({});
    auto query = search_key(expression.query);
    DocumentFilters filters{expression.scope, expression.kind, expression.location};
    SavedDocumentSearches::Calendar calendar;
    range_error_ = nullptr;
    if (choosing_location_) {
        if (editing_) filters.scope = picker_scope_;
        query.clear();
        filters.location.clear();
    } else {
        if (!check_location()) return;
        filters.location_version = expression.directory;
        range_error_ = expression.parse_ranges(filters, shell_text, &calendar);
        if (kind_ == DocumentKind::Content && query.size() > DocumentContentSearch::max_query)
            range_error_ = shell_text("Use up to 512 characters", "Wpisz do 512 znaków");
    }
    if (!range_error_ && (choosing_location_ || !query.empty() || (kind_ != DocumentKind::Content && filters.has_range()))) {
        if (!choosing_location_) {
            active_search_ = ActiveSearch{std::move(expression), std::move(calendar), filters};
            // A monotonic timer alone cannot predict session changes or clock corrections.
            if (!calendar_timer_) calendar_timer_ = Application::instance()->set_interval(1000, [this] { calendar_current(); });
        }
        debounce_ = Application::instance()->set_timeout(choosing_location_ ? 1 : 140,
            [this, generation = search_generation_, query = std::move(query), filters = std::move(filters)] {
                if (generation != search_generation_ || !calendar_current()) return;
                debounce_ = 0;
                watch_search(DocumentSearch::start(query, filters));
            });
    }
    update_button();
    update();
}

void LauncherWindow::change_page(bool backward) {
    if (!files_ || choosing_location_ || !calendar_current() || pending_search_ || !documents_ ||
        !(backward ? documents_->has_previous : documents_->has_next)) return;
    export_status_ = nullptr;
    ++search_generation_;
    search_->set_focus();
    watch_search(documents_->adjacent(backward));
}

void LauncherWindow::watch_search(std::shared_ptr<DocumentSearch> job) {
    pending_search_ = std::move(job);
    search_failed_ = !pending_search_;
    if (pending_search_) {
        Application::instance()->watch_fd(pending_search_->fd, [this, generation = search_generation_] {
            if (generation == search_generation_) finish_search();
        });
    }
    update_button();
    update();
}

static bool same_search_hit(const DocumentLaunch::File &file, const DocumentSearch::Match &hit) {
    return file.path == hit.path() && file.line == hit.hit.line && file.column == hit.hit.column &&
           DocumentLaunch::same_object(file.version, hit.version) && file.version.changes == hit.version.changes &&
           DocumentLaunch::same_object(file.parent, hit.parent);
}

void LauncherWindow::finish_search() {
    if (!pending_search_ || !pending_search_->done || !calendar_current()) return;
    auto job = std::move(pending_search_);
    Application::instance()->unwatch_fd(job->fd);
    if (job->failed && !choosing_location_ && !location_.empty()) {
        cancel_search();
        list_->set_entries({});
        range_error_ = shell_text("Location unavailable. Choose again (F5)", "Brak lokalizacji. Wybierz ponownie (F5)");
        update_button();
        return update();
    }
    if (!job->opening.files.empty() && !job->failed) {
        dispatch_hits(std::move(job->opening));
        return;
    }
    // Only replace a displayed page with a usable successor. On errors keep
    // its cursor for retry; a vanished boundary range needs a fresh first page.
    if (job->failed || (documents_ && job->results.empty())) {
        if (!job->failed && !job->partial) {
            // Restart the same query without discarding off-page approvals.
            documents_.reset();
            return find_documents(criteria());
        }
        search_failed_ = true;
        update_button();
        update();
        return;
    }
    documents_ = std::move(job);
    const auto &results = documents_->results;
    auto locate = [&](const DocumentLaunch::File &file) {
        return std::find_if(results.begin(), results.end(), [&](const auto &hit) { return same_search_hit(file, hit); });
    };
    for (const auto &file : restore_marks_) {
        if (auto hit = locate(file); hit != results.end()) {
            marked_.push_back(hit->file());
        } else if (documents_->has_next && active_search_) {
            // Off-page approvals keep their order, but only for the original
            // version in the original directory, within the new date range.
            struct stat st{};
            file_version_t version{}, parent{};
            auto slash = file.path.rfind('/');
            auto directory = file.path.substr(0, slash ? slash : 1);
            if (!lstat(file.path.c_str(), &st) && S_ISREG(st.st_mode) && active_search_->filters.accepts(st) &&
                !szpont_lversion(file.path.c_str(), &version) && DocumentLaunch::same_object(file.version, version) &&
                version.changes == file.version.changes && !szpont_lversion(directory.c_str(), &parent) &&
                DocumentLaunch::same_object(file.parent, parent)) marked_.push_back(file);
        }
    }
    restore_marks_.clear();
    show_results(false);
    if (restore_row_) {
        auto hit = locate(*restore_row_);
        list_->set_selected(hit == results.end() ? -1 : int(hit - results.begin()));
        restore_row_.reset();
        update_button();
    }
}

static auto marked_file(std::vector<DocumentLaunch::File> &files, const DocumentSearch::Match &match) {
    const auto path = match.path();
    return std::find_if(files.begin(), files.end(), [&](const auto &file) {
        return file.path == path && file.line == match.hit.line && file.column == match.hit.column &&
               DocumentLaunch::same_object(file.version, match.version);
    });
}

static const char *collection_reason(const Collection::OpenCollectionReport::Item &item);

class LauncherWindow::ProjectPreview final : public SzpontUI::Window {
    using Job = LauncherCollectionImport;
    using Report = Job::Report;
    LauncherWindow &owner_;
    std::shared_ptr<Job> job_;
    std::shared_ptr<ListBox> list_ = std::make_shared<ListBox>();
    std::shared_ptr<TextBox> coordinate_ = std::make_shared<TextBox>();
    std::shared_ptr<Button> check_ = std::make_shared<Button>();
    std::shared_ptr<Button> format_ = std::make_shared<Button>(), base_ = std::make_shared<Button>(),
        mark_ = std::make_shared<Button>(), all_ = std::make_shared<Button>(), app_ = std::make_shared<Button>(),
        cancel_ = std::make_shared<Button>(), open_ = std::make_shared<Button>();
    std::string heading_, status_;
    std::string reviewed_coordinate_;
    bool working_{}, ready_{}, dispatching_{}, failed_{}, can_mark_{}, can_open_{};
    size_t next_{};

    void start(bool apply) {
        ready_ = false;
        coordinate_->set_enabled(false);
        check_->set_enabled(false);
        for (auto &button : {format_, base_, mark_, all_, app_, open_}) button->set_enabled(false);
        list_->set_entries({});
        status_ = apply ? shell_text("Rechecking documents…", "Ponowne sprawdzanie dokumentów…") :
                          shell_text("Reading project…", "Wczytywanie projektu…");
        format_->set_text(job_->positions ? "✓ positions0 → files0" : "✓ files0 → positions0");
        job_->applying = apply;
        job_->done = false;
        working_ = true;
        pthread_t thread;
        pthread_attr_t attr;
        int error = pthread_attr_init(&attr);
        if (!error) {
            auto owner = new std::shared_ptr<Job>(job_);
            error = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
            if (!error) error = pthread_create(&thread, &attr, Job::run, owner);
            pthread_attr_destroy(&attr);
            if (error) delete owner;
        }
        if (error) {
            job_->result = Job::Result::ThreadError;
            job_->done = true;
        }
        update();
    }

    Job::Row *active(int i) {
        if (!ready_ || i < 0 || size_t(i) >= job_->rows.size()) return nullptr;
        auto &row = job_->rows[i];
        return row.item.reason == Report::Unsent ? &row : nullptr;
    }

    void controls(int i) {
        auto row = active(i);
        auto candidate = ready_ && i >= 0 && size_t(i) < job_->rows.size() ? &job_->rows[i] : nullptr;
        bool changed = candidate && candidate->position.confirmable;
        bool conflict = candidate && candidate->item.reason == Report::EncodingConflict;
        bool editable = candidate && job_->positions && (row || changed || conflict ||
            (candidate->position.result.out_of_range && !candidate->item.mime.empty() &&
             !job_->handlers.at(candidate->item.mime).apps.empty()));
        coordinate_->set_enabled(editable);
        check_->set_enabled(editable);
        reviewed_coordinate_ = editable ? std::to_string(candidate->position.requested_line()) + ":" +
                                          std::to_string(candidate->position.requested_column()) : "";
        coordinate_->set_text(reviewed_coordinate_);
        can_mark_ = row || changed || conflict;
        mark_->set_enabled(can_mark_);
        open_->set_enabled(ready_ && can_open_);
        mark_->set_text(changed ? shell_text("Approve position", "Zatwierdź pozycję") :
                        conflict ? shell_text("Use this encoding", "Użyj tego kodowania") :
                                   shell_text("Toggle (Enter)", "Zaznacz/odznacz (Enter)"));
        app_->set_enabled(row && job_->handlers.at(row->item.mime).apps.size() > 1);
    }

    void render(bool preserve = true) {
        std::vector<ListEntry> entries;
        size_t marked = 0, eligible = 0;
        for (const auto &row : job_->rows) {
            auto &item = row.item;
            if (job_->applying && !row.selected && item.reason == Report::Unsent) continue;
            std::string title, detail;
            if (item.reason == Report::Unsent) {
                ++eligible;
                marked += row.selected;
                title = row.selected ? "[✓] " : "[ ] ";
                const auto &choice = job_->handlers.at(item.mime).apps[row.choice];
                detail = Report::escaped(choice.second.empty() ? choice.first : choice.second);
                if (row.position.approved) detail = std::string(shell_text("Approved · ", "Zatwierdzono · ")) + detail;
            } else {
                title = "[–] ";
                detail = row.outside ? shell_text("Outside base or linked", "Poza bazą lub dowiązanie") :
                         !row.position.result.problem.empty() ? row.position.result.problem.c_str() :
                         row.position.confirmable && !row.position.original.matches(item.file) ? shell_text("Outdated version", "Nieaktualna wersja") :
                         row.position.confirmable ? shell_text("Check correction", "Sprawdź korektę") :
                         job_->positions && item.reason == Report::NoApp ? shell_text("No compatible editor", "Brak zgodnego edytora") :
                         item.reason == Report::Duplicate ? shell_text("Duplicate", "Duplikat") : collection_reason(item);
                if (!row.position.result.problem.empty() && !row.position.original.matches(item.file))
                    detail += shell_text(" · outdated version", " · nieaktualna wersja");
            }
            const auto &pos = row.position.original;
            if (pos.line) title += "+" + std::to_string(row.position.requested_line()) + ":" +
                                   std::to_string(row.position.requested_column()) + " · ";
            if (!row.position.result.context.empty()) detail += " · " + row.position.result.context;
            if (auto label = row.position.label(); !label.empty()) title += label + " · ";
            title += Report::escaped(row.record.substr(row.record.rfind('/') + 1));
            entries.push_back({title, detail + " · " + Report::escaped(item.path.empty() ? row.record : item.path), ":file"});
        }
        list_->set_entries(std::move(entries), preserve);
        if (!ready_) return;
        can_open_ = marked != 0;
        controls(list_->selected());
        all_->set_enabled(eligible != 0);
        all_->set_text(marked ? shell_text("Clear marks", "Odznacz wszystkie") : shell_text("Mark all", "Zaznacz wszystkie"));
        status_ = shell_text("Selected: ", "Zaznaczono: ") + std::to_string(marked) + " / " + std::to_string(eligible) +
                  shell_text(" · skipped: ", " · pominięto: ") + std::to_string(job_->rows.size() - eligible);
        update();
    }

    void toggle(int index) {
        if (auto row = active(index)) {
            row->selected = !row->selected;
            render();
        }
    }

public:
    ProjectPreview(LauncherWindow &owner, const std::vector<Job::Source> &files)
        : Window({1, 1}, shell_text("Open project", "Otwórz projekt")), owner_(owner) {
        set_visible(false);
        add_child(list_);
        add_child(coordinate_);
        add_child(check_);
        coordinate_->set_enabled(false);
        check_->set_enabled(false);
        coordinate_->set_placeholder(shell_text("Line:column", "Wiersz:kolumna"));
        check_->set_text(shell_text("Preview position", "Podgląd pozycji"));
        auto correct = [this] {
            int i = list_->selected();
            if (!ready_ || !check_->is_enabled() || i < 0 || size_t(i) >= job_->rows.size()) return;
            auto &row = job_->rows[i];
            if (!row.position.edit(coordinate_->text())) {
                status_ = shell_text("Enter line:column, e.g. 12:4", "Podaj wiersz:kolumnę, np. 12:4");
                update();
                return;
            }
            row.selected = false;
            job_->editing = i;
            start(false);
        };
        check_->on_click.connect(correct);
        coordinate_->on_return_pressed.connect([correct](const std::string &) { correct(); });
        coordinate_->on_text_changed.connect([this](const std::string &value) {
            if (!ready_ || !coordinate_->is_enabled()) return;
            bool reviewed = value == reviewed_coordinate_;
            mark_->set_enabled(reviewed && can_mark_);
            open_->set_enabled(reviewed && can_open_);
        });
        for (auto &button : {format_, base_, mark_, all_, app_, cancel_, open_}) {
            add_child(button);
            button->set_enabled(button == cancel_);
        }
        cancel_->set_text(shell_text("Cancel", "Anuluj"));
        cancel_->on_click.connect([this] { hide(); });
        base_->set_text(shell_text("Choose base folder…", "Wybierz katalog bazowy…"));
        mark_->set_text(shell_text("Toggle (Enter)", "Zaznacz/odznacz (Enter)"));
        all_->set_text(shell_text("Mark all", "Zaznacz wszystkie"));
        app_->set_text(shell_text("Next application", "Następna aplikacja"));
        open_->set_text(shell_text("Open selected", "Otwórz zaznaczone"));
        if (files.size() != 1) {
            status_ = shell_text("Choose a single manifest", "Wybierz jeden manifest");
            return;
        }
        job_ = std::make_shared<Job>(files.front());
        heading_ = Report::escaped(job_->source.path);
        base_->on_click.connect([this] {
            auto picker = std::make_shared<FilePicker>(base_->text(), false, job_->base.empty() ? job_->parent() : job_->base);
            picker->choose_directory().connect([this](const std::string &path, file_version_t version) {
                if (path.empty()) return;
                job_->base = path;
                job_->directory = version;
                job_->explicit_base = true;
                start(false);
            });
            owner_.project_picker_ = picker;
            hide();
            owner_.show_export_dialog(*picker);
        });
        format_->on_click.connect([this] { job_->positions = !job_->positions; start(false); });
        list_->on_selected.connect([this](int i) { controls(i); });
        list_->on_activated.connect([this](int i) { toggle(i); });
        mark_->on_click.connect([this] {
            int index = list_->selected();
            if (!ready_ || index < 0 || size_t(index) >= job_->rows.size()) return;
            if (active(index)) return toggle(index);
            job_->approve(job_->rows[index]);
            render();
        });
        all_->on_click.connect([this] {
            bool select = std::none_of(job_->rows.begin(), job_->rows.end(), [](const auto &row) { return row.selected; });
            for (auto &row : job_->rows) row.selected = select && row.item.reason == Report::Unsent;
            render();
        });
        app_->on_click.connect([this] {
            if (auto row = active(list_->selected())) {
                row->choice = (row->choice + 1) % job_->handlers.at(row->item.mime).apps.size();
                render();
            }
        });
        open_->on_click.connect([this] { if (ready_) start(true); });
        start(false);
    }

    ~ProjectPreview() override { if (job_) job_->stop = true; }

    void poll() {
        if (dispatching_) {
            if (next_ < job_->commands.size()) {
                if (!job_->current()) {
                    dispatching_ = false;
                    status_ = shell_text("Manifest changed. Dispatch stopped.", "Manifest zmieniony. Wstrzymano otwieranie.");
                    update();
                    return;
                }
                if (job_->account.uid != geteuid() || XdgApp::launch_command(std::move(job_->commands[next_])) <= 0)
                    failed_ = true;
                ++next_;
                return;
            }
            dispatching_ = false;
            status_ = failed_ ? shell_text("Could not start opener. Check Reports (F12).", "Błąd uruchamiania. Sprawdź Raporty (F12).") :
                shell_text("For individual results and retries, see Reports (F12).", "Wyniki i ponowienia: Raporty (F12).");
            cancel_->set_text(shell_text("Close", "Zamknij"));
            update();
            return;
        }
        if (!working_ || !job_->done) return;
        working_ = false;
        auto edited = job_->editing;
        job_->editing = std::string::npos;
        format_->set_enabled(!job_->applying && !job_->versioned);
        if (job_->versioned) format_->set_text("positions0 · SZPOS1");
        base_->set_enabled(!job_->applying);
        using Result = Job::Result;
        switch (job_->result) {
        case Result::Ready:
            if (job_->applying) {
                render(false);
                dispatching_ = !job_->commands.empty();
                status_ = dispatching_ ? shell_text("Sending to xdg-open…", "Przekazywanie do xdg-open…") :
                    shell_text("No selection passed recheck. Reopen the project.", "Żaden wybór nie przeszedł kontroli. Otwórz projekt ponownie.");
                if (!dispatching_) cancel_->set_text(shell_text("Close", "Zamknij"));
            } else {
                ready_ = true;
                heading_ = shell_text("Base: ", "Baza: ") + Report::escaped(job_->base) + " · " + Report::escaped(job_->source.path);
                render(false);
                if (edited < job_->rows.size()) {
                    list_->set_selected(int(edited));
                    controls(int(edited));
                    auto &position = job_->rows[edited].position;
                    if (position.confirmable) status_ = shell_text("Review the cursor and approve the position.",
                        "Sprawdź kursor i zatwierdź pozycję.");
                }
                list_->set_focus();
            }
            break;
        case Result::Invalid: status_ = shell_text("Invalid files0 / positions0 / SZPOS1 list", "Błędna lista files0 / positions0 / SZPOS1"); break;
        case Result::ManifestChanged: status_ = shell_text("Manifest changed, unreadable or over 512 KiB", "Manifest zmieniony, nieczytelny lub ponad 512 KiB"); break;
        case Result::BaseChanged: status_ = shell_text("Choose the base folder again", "Wybierz katalog bazowy ponownie"); break;
        case Result::ReportError: status_ = shell_text("Cannot save report. Nothing launched.", "Nie można zapisać raportu. Nic nie otwarto."); break;
        case Result::ThreadError: status_ = shell_text("Cannot start worker", "Nie można rozpocząć pracy"); break;
        }
        update();
    }

private:
    void on_resize(ResizeEvent &event) override {
        Window::on_resize(event);
        int pad = ui_px(12), row = ThemeManager::instance().control_height(), half = (width() - 3 * pad) / 2;
        int bottom = height() - pad - row, third = (width() - 4 * pad) / 3;
        format_->set_bounds({pad, pad, half, row});
        base_->set_bounds({2 * pad + half, pad, half, row});
        int top = pad + row + ui_px(52);
        int edit = bottom - 2 * (row + pad);
        list_->set_bounds({pad, top, width() - 2 * pad, std::max(0, edit - pad - top)});
        coordinate_->set_bounds({pad, edit, half, row});
        check_->set_bounds({2 * pad + half, edit, half, row});
        int x = pad;
        for (auto &button : {mark_, all_, app_}) {
            button->set_bounds({x, bottom - pad - row, third, row});
            x += third + pad;
        }
        cancel_->set_bounds({pad, bottom, half, row});
        open_->set_bounds({2 * pad + half, bottom, half, row});
    }
    void on_paint(Painter &p) override {
        auto &theme = current_theme();
        p.fill_rect({0, 0, width(), height()}, theme.surface());
        Rect line{ui_px(12), base_->bounds().bottom(), width() - ui_px(24), ui_px(25)};
        p.push_clip(line);
        p.draw_text(line, heading_, theme.default_font(), theme.text_primary());
        p.pop_clip();
        line.y += line.height;
        p.draw_text(line, status_, theme.caption_font(), theme.text_secondary());
    }
    void on_key_down(KeyEvent &event) override {
        if (event.keysym() == XK_Escape) hide();
        else Window::on_key_down(event);
    }
};

void LauncherWindow::open_project() {
    if (project_timer_ || !is_visible()) return;
    if (browsing_pins_ ? (pin_job_ || reading_pins_ || pin_batch_ || relocation_ || pin_export_) : !on_collection_reports) return;
    if (!suspend_launcher()) return;
    auto title = shell_text("Choose one project", "Wybierz jeden projekt");
    std::vector<std::string> formats{"files0"};
    if (!browsing_pins_) formats.push_back("positions0");
    project_picker_ = std::make_shared<FilePicker>(title, false, "", nullptr,
        std::vector<FilePicker::Filter>{{shell_text("Projects", "Projekty"), formats}});
    // on_paths includes both versions, unlike the path-only single-file signal.
    project_picker_->set_multiple(true);
    project_picker_->on_paths.connect([this](const auto &files) {
        if (!browsing_pins_) project_ = std::make_shared<ProjectPreview>(*this, files);
        else if (files.size() != 1) pin_status_ = shell_text("Choose one files0 project", "Wybierz jeden projekt files0");
        else {
            pin_batch_ = std::make_shared<PinnedDocumentImport>();
            pin_batch_->source = files.front();
            run_pins(0);
        }
    });
    show_export_dialog(*project_picker_);
    project_timer_ = Application::instance()->set_interval(30, [this] { poll_project(); });
}

void LauncherWindow::close_project() {
    if (project_timer_ && Application::instance()) Application::instance()->cancel_timer(project_timer_);
    project_timer_ = 0;
    project_picker_.reset();
    project_.reset();
}

void LauncherWindow::poll_project() {
    if (project_picker_) {
        if (project_picker_->is_visible()) return;
        project_picker_.reset();
        if (project_) show_export_dialog(*project_);
    }
    if (project_ && project_->is_visible()) return project_->poll();
    close_project();
    show();
    list_->set_focus();
    focus_popup(*this);
}

class LauncherWindow::ExportPreview final : public SzpontUI::Window {
    using Job = SearchCollectionExport;
    LauncherWindow &owner_;
    unsigned copy_retries_{};
    std::shared_ptr<Job> job_;
    std::shared_ptr<ListBox> rows_ = std::make_shared<ListBox>();
    std::shared_ptr<Button> absolute_ = std::make_shared<Button>(), base_ = std::make_shared<Button>(),
                            paths_ = std::make_shared<Button>(), positions_ = std::make_shared<Button>(),
                            cancel_ = std::make_shared<Button>(), save_ = std::make_shared<Button>();
    bool checking_{};
    std::string status_;

    static std::string display(const std::string &path) {
        std::string text;
        for (unsigned char c : path) {
            if (c < 32 || c == 127) {
                char escaped[5];
                snprintf(escaped, sizeof(escaped), "\\x%02X", unsigned(c));
                text += escaped;
            } else {
                if (c == '\\') text += '\\';
                text += char(c);
            }
        }
        return text;
    }

public:
    ExportPreview(LauncherWindow &owner, std::shared_ptr<Job> job)
        : Window({1, 1}, job->clipboard ? shell_text("Copy files", "Kopiuj pliki") :
                 shell_text("Export document list", "Eksport listy dokumentów")), owner_(owner), job_(job) {
        set_visible(false);
        add_child(rows_);
        for (auto &button : {absolute_, base_, paths_, positions_, cancel_, save_}) add_child(button);
        cancel_->set_text(shell_text("Cancel", "Anuluj"));
        cancel_->on_click.connect([this] { hide(); });
        if (job->clipboard) {
            for (auto &button : {absolute_, base_, paths_, positions_}) button->set_visible(false);
            save_->on_click.connect([this] { confirm_copy(); });
            inspect({}, {}, false);
            return;
        }
        paths_->set_text(shell_text("Paths only (.files0)", "Same ścieżki (.files0)"));
        positions_->set_text(shell_text("With positions (.positions0)", "Z pozycjami (.positions0)"));
        paths_->on_click.connect([this] { inspect(job_->base, job_->base_version, false); });
        positions_->on_click.connect([this] { inspect(job_->base, job_->base_version, true); });
        absolute_->set_text(shell_text("Absolute paths", "Ścieżki absolutne"));
        base_->set_text(shell_text("Relative to folder…", "Względem katalogu…"));
        absolute_->on_click.connect([this] { inspect({}, {}, job_->positions); });
        base_->on_click.connect([this, &owner] {
            auto picker = std::make_shared<FilePicker>(shell_text("Choose base folder", "Wybierz katalog bazowy"),
                                                       false, job_->base);
            picker->choose_directory().connect([this](const std::string &path, file_version_t version) {
                if (!path.empty()) inspect(path, version, job_->positions);
            });
            owner.export_picker_ = picker;
            hide();
            owner.show_export_dialog(*picker);
        });
        save_->on_click.connect([this, &owner, job] {
            if (checking_ || job->result != Job::Result::Ready) return;
            if (!owner.calendar_current() || job->generation != owner.search_generation_) return hide();
            job->omit_excluded = job->outside || job->name_only;
            std::string extension = job->positions ? ".positions0" : ".files0";
            auto picker = std::make_shared<FilePicker>(title(), true, "documents" + extension);
            picker->set_save_extension(extension);
            picker->on_save().connect([&owner, job](const FilePicker::SaveTarget &target) {
                if (!owner.calendar_current() || job->generation != owner.search_generation_ || owner.export_job_) return;
                job->target = target;
                job->done = false;
                if (pthread_create(&job->thread, nullptr, Job::run, job.get()))
                    owner.export_status_ = shell_text("Cannot start export", "Nie można rozpocząć eksportu");
                else owner.export_job_ = job;
            });
            owner.export_picker_ = picker;
            hide();
            owner.show_export_dialog(*picker);
        });
        inspect({}, {}, std::all_of(job->files.begin(), job->files.end(),
            [](const auto &file) { return file.line && file.column; }));
    }

    ~ExportPreview() override {
        if (checking_) pthread_join(job_->thread, nullptr);
    }

    void inspect(const std::string &path, file_version_t version, bool positions) {
        if (checking_) return;
        job_->positions = positions;
        job_->base = path;
        job_->base_version = version;
        job_->done = false;
        rows_->set_entries({});
        for (auto &button : {absolute_, base_, paths_, positions_, save_}) button->set_enabled(false);
        save_->set_text(job_->clipboard ? shell_text("Copy files", "Kopiuj pliki") : shell_text("Save…", "Zapisz…"));
        checking_ = !pthread_create(&job_->thread, nullptr, Job::run, job_.get());
        status_ = checking_ ? shell_text("Checking documents…", "Sprawdzanie dokumentów…") :
                              shell_text("Cannot check documents", "Nie można sprawdzić dokumentów");
        update();
    }

    void confirm_copy() {
        if (checking_ || !save_->is_enabled() || !is_visible()) return;
        if (!owner_.calendar_current() || job_->generation != owner_.search_generation_) return hide();
        copy_retries_ = 0;
        job_->clipboard->confirmed = true;
        inspect({}, {}, false);
    }

    void review_copy() {
        const auto &copy = *job_->clipboard;
        if (!owner_.calendar_current() || job_->generation != owner_.search_generation_) return hide();
        if (job_->result == Job::Result::Failed) {
            status_ = shell_text("Cannot prepare files. Try a smaller selection.", "Nie można przygotować plików. Zaznacz mniej wyników.");
            return update();
        }
        if (copy.confirmed && !copy.formats.empty()) {
            // Cover both the validation pass and the delay until the UI poll.
            if (!copy.epoch || copy.epoch != szpont_tree_epoch()) {
                if (++copy_retries_ < 4) return inspect({}, {}, false);
                status_ = shell_text("Files are changing. Retry or cancel.", "Pliki są zmieniane. Ponów lub anuluj.");
                save_->set_text(shell_text("Retry", "Ponów"));
                save_->set_enabled(true);
                return update();
            }
            // The backend owns immutable bytes until SelectionClear. Use the
            // persistent launcher as publisher, never this transient preview.
            if (X11Backend::instance().copy_data(owner_.backend_handle(), copy.formats)) {
                owner_.export_status_ = shell_text("Files copied", "Skopiowano pliki");
                return hide();
            }
            status_ = shell_text("Cannot claim clipboard", "Nie można przejąć schowka");
            save_->set_enabled(true);
            return update();
        }
        std::vector<ListEntry> rows;
        for (auto group : copy.groups) {
            const auto &path = job_->files[group.first].path;
            rows.push_back({display(path.substr(path.rfind('/') + 1)) + shell_text(" · hits: ", " · trafienia: ") +
                            std::to_string(group.hits), display(path), ":file"});
        }
        for (size_t i = 0; i < copy.rejected.size(); ++i)
            if (copy.rejected[i]) rows.push_back({shell_text("Changed or unavailable", "Zmieniony lub niedostępny"),
                                                  display(job_->files[i].path), ":file"});
        rows_->set_entries(std::move(rows));
        status_ = shell_text("Documents: ", "Dokumenty: ") + std::to_string(copy.groups.size()) +
                  shell_text(" · hits: ", " · trafienia: ") + std::to_string(job_->files.size() - copy.stale) +
                  shell_text(" · stale: ", " · nieaktualne: ") + std::to_string(copy.stale);
        if (copy.stale) save_->set_text(shell_text("Skip stale and copy", "Pomiń nieaktualne i kopiuj"));
        save_->set_enabled(!copy.groups.empty());
        update();
    }

    void poll() {
        if (job_->generation != owner_.search_generation_ && (!checking_ || job_->done)) return hide();
        if (!checking_ || !job_->done) return;
        pthread_join(job_->thread, nullptr);
        checking_ = false;
        if (job_->clipboard) return review_copy();
        paths_->set_enabled(job_->positions);
        positions_->set_enabled(!job_->positions);
        absolute_->set_enabled(!job_->base.empty());
        base_->set_enabled(true);
        std::vector<ListEntry> rows;
        for (size_t i = 0; i < job_->entries.size(); ++i) {
            const auto &entry = job_->entries[i];
            const auto &file = job_->files[i];
            std::string label;
            switch (entry.state) {
            case Job::State::Included: label = display(entry.record.substr(0, entry.record.find('\0'))); break;
            case Job::State::NameOnly: label = shell_text("Skipped: no text position", "Pominięto: brak pozycji w tekście"); break;
            case Job::State::Outside: label = shell_text("Outside base folder", "Poza katalogiem bazowym"); break;
            case Job::State::Changed: label = shell_text("Changed or unavailable", "Zmieniony lub niedostępny"); break;
            case Job::State::Alias: label = shell_text("Duplicate file identity", "Ten sam plik pod kilkoma nazwami"); break;
            }
            std::string location = file.line ? std::to_string(file.line) + ":" + std::to_string(file.column) :
                                               shell_text("Name only", "Tylko nazwa");
            rows.push_back({location + " · " + label, display(file.path), ":file"});
        }
        rows_->set_entries(std::move(rows));
        switch (job_->result) {
        case Job::Result::Ready: {
            auto inside = job_->files.size() - job_->outside - job_->name_only;
            status_ = shell_text("To save: ", "Do zapisu: ") + std::to_string(inside);
            if (job_->outside)
                status_ += shell_text(" · outside: ", " · poza bazą: ") + std::to_string(job_->outside);
            if (job_->name_only)
                status_ += shell_text(" · without position: ", " · bez pozycji: ") + std::to_string(job_->name_only);
            if (job_->outside || job_->name_only)
                save_->set_text(shell_text("Skip excluded and save…", "Pomiń wykluczone i zapisz…"));
            save_->set_enabled(inside != 0);
            break;
        }
        case Job::Result::BaseChanged: status_ = shell_text("Choose the base folder again", "Wybierz bazę ponownie"); break;
        case Job::Result::Stale: status_ = shell_text("Files changed; search again", "Pliki zmienione, wyszukaj ponownie"); break;
        case Job::Result::Alias: status_ = shell_text("Select one name per file", "Wybierz jedną nazwę dla każdego pliku"); break;
        case Job::Result::TooLarge: status_ = shell_text("List exceeds 512 KiB", "Lista przekracza 512 KiB"); break;
        default: status_ = shell_text("Cannot check documents", "Nie można sprawdzić dokumentów"); break;
        }
        update();
    }

protected:
    void on_resize(ResizeEvent &event) override {
        Window::on_resize(event);
        int pad = ui_px(12), row = ThemeManager::instance().control_height();
        int half = (width() - 3 * pad) / 2, bottom = height() - pad - row;
        paths_->set_bounds({pad, pad, half, row});
        positions_->set_bounds({half + 2 * pad, pad, half, row});
        absolute_->set_bounds({pad, row + 2 * pad, half, row});
        base_->set_bounds({half + 2 * pad, row + 2 * pad, half, row});
        int top = (job_->clipboard ? pad : 2 * row + 3 * pad) + ui_px(48);
        rows_->set_bounds({pad, top, width() - 2 * pad, std::max(0, bottom - pad - top)});
        cancel_->set_bounds({pad, bottom, half, row});
        save_->set_bounds({half + 2 * pad, bottom, half, row});
    }
    void on_paint(Painter &painter) override {
        auto &theme = current_theme();
        painter.fill_rect({0, 0, width(), height()}, theme.surface());
        Rect line{ui_px(12), job_->clipboard ? ui_px(12) : absolute_->bounds().bottom(), width() - ui_px(24), ui_px(24)};
        painter.push_clip(line);
        std::string format = job_->positions ? "xdg-open --positions0-from · " : "xdg-open --files0-from · ";
        painter.draw_text(line, job_->clipboard ? shell_text("Copy files (Enter) · Cancel (Esc)", "Kopiuj pliki (Enter) · Anuluj (Esc)") :
            format + (job_->base.empty() ? shell_text("Absolute paths", "Ścieżki absolutne") :
            shell_text("Base: ", "Baza: ") + display(job_->base)), theme.default_font(), theme.text_primary());
        painter.pop_clip();
        line.y += line.height;
        painter.draw_text(line, status_, theme.caption_font(), theme.text_secondary());
    }
    void on_key_down(KeyEvent &event) override {
        if (event.keysym() == XK_Escape) hide();
        else if (job_->clipboard && (event.keysym() == XK_Return || event.keysym() == XK_KP_Enter)) confirm_copy();
        else Window::on_key_down(event);
    }
};

bool LauncherWindow::can_export(bool clipboard) const {
    if (!files_ || choosing_location_ || browsing_saved_ || reviewing_ || browsing_pins_ || debounce_ || pending_search_ ||
        export_job_ || export_preview_ || !documents_ || !documents_->done || documents_->cancelled) return false;
    if (!marked_.empty()) return true;
    if (clipboard) {
        int row = list_->selected();
        return row >= 0 && size_t(row) < documents_->results.size() &&
               documents_->results[row].kind != DocumentKind::Directory;
    }
    return !search_failed_ && !documents_->failed && !documents_->partial && !documents_->has_previous &&
           !documents_->has_next && std::any_of(documents_->results.begin(), documents_->results.end(),
               [](const auto &match) { return match.kind != DocumentKind::Directory; });
}

std::vector<DocumentLaunch::File> LauncherWindow::export_snapshot() const {
    if (!marked_.empty()) return marked_; // Includes off-page approvals in marking order.
    std::vector<DocumentLaunch::File> files;
    // Match::file() captures hit.line and hit.column alongside the approved version.
    // Keep distinct names until we know which ones are inside the base.
    for (const auto &match : documents_->results)
        if (match.kind != DocumentKind::Directory) files.push_back(match.file());
    return files;
}

void LauncherWindow::export_collection(bool clipboard) {
    if (!is_visible() || !calendar_current() || !can_export(clipboard)) return;
    if (!clipboard && marked_.size() > SearchCollectionExport::max_files) {
        export_status_ = shell_text("Select at most 512 files", "Zaznacz najwyżej 512 plików");
        return update();
    }
    auto snapshot = clipboard && marked_.empty() ?
        std::vector<DocumentLaunch::File>{documents_->results[list_->selected()].file()} : export_snapshot();
    auto job = std::make_shared<SearchCollectionExport>(search_generation_, std::move(snapshot));
    if (clipboard) {
        static unsigned long transaction{};
        job->clipboard.emplace().transaction = ++transaction;
    }
    export_status_ = nullptr;
    // The shell normally dismisses this popup on FocusOut. Suspend just that
    // notification for our own unmap so the picker can take focus without
    // destroying the search, including on Cancel or a failed write.
    if (!suspend_launcher()) {
        export_status_ = shell_text("Cannot show preview", "Nie można otworzyć podglądu");
        return update();
    }
    export_preview_ = std::make_shared<ExportPreview>(*this, job);
    show_export_dialog(*export_preview_);
    export_timer_ = Application::instance()->set_interval(30, [this] { poll_export(); });
}

bool LauncherWindow::suspend_launcher() {
    auto &backend = X11Backend::instance();
    auto *handle = static_cast<X11WindowData *>(backend_handle());
    XWindowAttributes attrs{};
    if (!handle || !XGetWindowAttributes(backend.display(), handle->x_win, &attrs)) return false;
    XSelectInput(backend.display(), handle->x_win, attrs.your_event_mask & ~FocusChangeMask);
    hide();
    XSelectInput(backend.display(), handle->x_win, attrs.your_event_mask);
    return true;
}

void LauncherWindow::show_export_dialog(SzpontUI::Window &dialog) {
    auto screen = X11Backend::instance().screen_size();
    Size size{std::min(screen.width, ui_px(720)), std::min(screen.height, ui_px(552))};
    dialog.set_override_redirect(true);
    dialog.resize(size);
    dialog.set_position({(screen.width - size.width) / 2, (screen.height - size.height) / 2});
    dialog.show();
    focus_popup(dialog);
}

void LauncherWindow::poll_export() {
    // FilePicker delivers SaveTarget after close; release it off the signal stack.
    if (export_picker_) {
        if (export_picker_->is_visible()) return;
        export_picker_.reset();
        if (!export_job_ && !export_status_) show_export_dialog(*export_preview_);
    }
    if (export_preview_) {
        if (export_preview_->is_visible()) return export_preview_->poll();
        export_preview_.reset();
        update_button();
        show();
        list_->set_focus();
        focus_popup(*this);
        update();
    }
    if (export_job_ && !export_job_->done) return;
    Application::instance()->cancel_timer(export_timer_);
    export_timer_ = 0;
    if (!export_job_) return;
    auto job = std::move(export_job_);
    pthread_join(job->thread, nullptr);
    using Result = SearchCollectionExport::Result;
    if (job->generation == search_generation_) {
        switch (job->result) {
        case Result::Saved: export_status_ = shell_text("List saved", "Zapisano listę"); break;
        case Result::Unsynced: export_status_ = shell_text("Published; sync unconfirmed", "Zapisano bez potwierdzenia synchronizacji"); break;
        case Result::Conflict: export_status_ = shell_text("Check destination and retry", "Sprawdź cel i ponów"); break;
        case Result::BaseChanged: export_status_ = shell_text("Base folder changed", "Zmieniono katalog bazowy"); break;
        case Result::Stale: export_status_ = shell_text("File changed; search again", "Plik zmieniony, wyszukaj ponownie"); break;
        case Result::Ready:
        case Result::Alias:
        case Result::TooLarge:
        case Result::Failed: export_status_ = shell_text("Save failed; retry", "Błąd zapisu, ponów"); break;
        }
    }
    if (browsing_saved_) show_saved(searches_pending() ? search_status() : nullptr);
    else if (files_) { update_button(); update(); }
    if (on_search_status) on_search_status();
}

void LauncherWindow::toggle_document(int index) {
    if (!is_visible() || !files_ || choosing_location_ || !calendar_current() || !documents_ || pending_search_ ||
        index < 0 || size_t(index) >= documents_->results.size()) return;
    const auto &match = documents_->results[index];
    if (match.kind == DocumentKind::Directory) return;
    // A completion for the previous selection must not label this one as saved.
    ++search_generation_;
    export_status_ = nullptr;
    auto existing = marked_file(marked_, match);
    if (existing != marked_.end()) marked_.erase(existing);
    else marked_.push_back(match.file());
    show_results(true);
    list_->set_focus();
}

void LauncherWindow::show_results(bool preserve_view) {
    std::vector<ListEntry> entries;
    int selected = 0;
    if (choosing_location_) {
        entries.push_back({shell_text("All locations", "Wszystkie lokalizacje"), {}, ":folder"});
        location_choices_.assign(1, {});
        for (const auto &path : documents_->locations) {
            file_version_t version{};
            if (szpont_lversion(path.c_str(), &version)) version = {};
            location_choices_.push_back(version);
            std::string title = path.substr(path.rfind('/') + 1);
            if (!version.filesystem) title = shell_text("Unavailable", "Niedostępny");
            else if (editing_ && !editing_->location.empty()) {
                bool same = DocumentLaunch::same_object(editing_->directory, version);
                if (same) selected = int(entries.size());
                title = (same ? shell_text("Same folder: ", "Ten sam katalog: ") :
                         path == editing_->location ? shell_text("Replacement: ", "Podmieniony katalog: ") :
                         shell_text("Different folder: ", "Inny katalog: ")) + title;
            } else if (path == location_) selected = int(entries.size());
            entries.push_back({std::move(title), path, ":folder"});
        }
    } else {
        for (const auto &match : documents_->results) {
            bool folder = match.kind == DocumentSearch::Match::Kind::Directory;
            struct tm local{};
            char stamp[40]{};
            if (localtime_r(&match.modified, &local)) strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M", &local);
            std::string detail = stamp;
            if (!folder) detail += " · " + std::to_string(match.size) + " B";
            auto title = folder ? match.name + '/' :
                (marked_file(marked_, match) != marked_.end() ? "[x] " : "[ ] ") + match.name;
            if (match.hit.line) {
                title += " · " + match.directory;
                detail = std::to_string(match.hit.line) + ":" + std::to_string(match.hit.column) +
                         " · " + match.hit.preview;
            } else detail += " · " + match.directory;
            entries.push_back({std::move(title), std::move(detail),
                               folder ? ":folder" : ":file"});
        }
    }
    list_->set_entries(std::move(entries), preserve_view);
    if (choosing_location_) {
        list_->set_selected(selected);
        list_->set_visible(true);
        list_->set_focus();
    }
    update_button();
    update();
}

void LauncherWindow::open_document(int index, bool open_parent) {
    if (!is_visible() || !calendar_current() || pending_search_) return;
    if (!open_parent && kind_ == DocumentKind::Content && documents_) {
        if (marked_.empty() && (index < 0 || size_t(index) >= documents_->results.size())) return;
        auto files = marked_;
        if (files.empty()) files.push_back(documents_->results[index].file());
        ++search_generation_;
        return watch_search(documents_->verify(std::move(files)));
    }
    if (!open_parent && !marked_.empty()) {
        auto files = std::move(marked_);
        dispatch_hits({std::move(files), {}});
        return;
    }
    if (!documents_ || index < 0 || size_t(index) >= documents_->results.size()) return;
    auto job = documents_;
    const auto &match = job->results[index];
    if (!open_parent && match.kind != DocumentKind::Directory) {
        return dispatch_hits({{match.file()}, {}});
    }
    if (!check_location()) return;
    dismiss();
    if (!match.current(open_parent)) {
        if (on_stale_document) on_stale_document();
        return;
    }
    DocumentLaunch::File file{match.path(), match.version, match.parent};
    if (match.kind == DocumentKind::Directory) {
        if (on_directory) on_directory(file, open_parent);
    } else if (on_documents) on_documents({{file}, {}}, open_parent, std::nullopt);
}

void LauncherWindow::dispatch_hits(DocumentSearch::Selection selection) {
    Journal::List incoming;
    for (size_t i = 0; i < selection.files.size(); ++i) {
        if (i < selection.states.size() && selection.states[i] == DocumentSearch::HitState::Opened) continue;
        bool stale = i < selection.states.size() && selection.states[i] == DocumentSearch::HitState::Stale;
        incoming.push_back({std::move(selection.files[i]), stale ? Journal::State::Stale : Journal::State::Pending, {}, {}});
    }
    if (!incoming.empty()) run_review(ReviewAction::Open, std::move(incoming));
    dismiss();
    // Notify the panel of dismissal without queuing a second, aggregate launch.
    if (on_documents) on_documents({}, false, std::nullopt);
}

void LauncherWindow::report_hits(DocumentSearch::Selection selection, SearchCriteria) {
    Journal::List incoming;
    for (size_t i = 0; i < std::min(selection.files.size(), selection.states.size()); ++i) {
        auto state = selection.states[i];
        if (state == DocumentSearch::HitState::Stale || state == DocumentSearch::HitState::Unopened)
            incoming.push_back({std::move(selection.files[i]), state == DocumentSearch::HitState::Stale ?
                                Journal::State::Stale : Journal::State::Failed, {}, {}});
    }
    if (!incoming.empty()) run_review(ReviewAction::Record, std::move(incoming));
}

void LauncherWindow::run_review(ReviewAction action, Journal::List incoming) {
    if (failure_job_ && incoming.empty()) return;
    int index = list_->selected();
    if (incoming.empty() && action != ReviewAction::Load && (!reviewing_ ||
        (action != ReviewAction::Clear && (index < 0 || size_t(index) >= failures_.entries.size())))) return;
    auto job = std::make_shared<FailureJob>();
    job->action = action;
    job->index = index;
    job->incoming = std::move(incoming);
    job->pinned = action == ReviewAction::Open && browsing_pins_;
    if (action == ReviewAction::Open && files_ && !job->pinned) {
        job->path = location_;
        job->scope = location_version_;
    }
    if (action == ReviewAction::Move) job->path = new_path_->text();
    if (failure_job_) return queued_hits_.push_back(std::move(job));
    start_review(std::move(job));
}

void LauncherWindow::start_review(std::shared_ptr<FailureJob> job) {
    job->journal = failures_;
    job->generation = ++failure_generation_;
    duplicate_row_ = -1;
    if (pthread_create(&job->thread, nullptr, FailureJob::run, job.get())) {
        failure_status_ = shell_text("Cannot start document worker", "Błąd uruchomienia obsługi dokumentów");
    } else {
        failure_job_ = job;
        failure_timer_ = Application::instance()->set_interval(30, [this] { poll_review(); });
    }
    if (is_visible()) { update_button(); layout_controls(); update(); }
}

void LauncherWindow::poll_review() {
    if (!failure_job_ || !failure_job_->done) return;
    Application::instance()->cancel_timer(failure_timer_);
    failure_timer_ = 0;
    auto job = std::move(failure_job_);
    pthread_join(job->thread, nullptr);
    if (job->generation != failure_generation_ || !job->journal.current_account()) {
        failures_ = {};
        queued_hits_.clear();
        failure_status_ = nullptr;
        if (reviewing_) toggle_review();
        return run_review(ReviewAction::Load);
    }
    failures_ = std::move(job->journal);
    failure_status_ = failures_.damaged ? shell_text("Damaged history. Clear to reset", "Uszkodzona historia. Wyczyść listę") :
        failures_.invalid_move ? shell_text("Expected the same unchanged file", "Wskaż ten sam, niezmieniony plik") :
        failures_.full ? shell_text("History full. Remove entries", "Historia pełna. Usuń wpisy") :
        job->result == Save::Conflict ? shell_text("History changed. Check again", "Historia zmieniona. Sprawdź ponownie") :
        job->result != Save::Saved ? shell_text("Cannot verify history on disk", "Błąd odczytu lub zapisu historii") : nullptr;
    if (!queued_hits_.empty()) {
        auto next = std::move(queued_hits_.front());
        queued_hits_.pop_front();
        start_review(std::move(next));
    }
    if (reviewing_) {
        duplicate_row_ = -1;
        new_path_->set_text({});
        if (failures_.entries.empty() && !failure_status_ && !failure_job_) toggle_review();
        else filter();
    }
    update_button();
    layout_controls();
    update();
    if (!failure_job_ && on_search_status) on_search_status();
}

void LauncherWindow::toggle_review() {
    if (files_ || recent_ || !action_app_.empty() || (!reviewing_ && failures_.entries.empty() && !failure_status_)) return;
    duplicate_row_ = -1;
    new_path_->set_text({});
    reviewing_ = !reviewing_;
    if (reviewing_) list_->set_entries({});
    filter();
    layout_controls();
    if (reviewing_) list_->set_focus();
    else search_->set_focus();
}

void LauncherWindow::retry_search(int index) {
    if (failure_job_ || index < 0 || index != list_->selected() || size_t(index) >= failures_.entries.size()) return;
    if (failures_.entries[index].state == Journal::State::Unknown) {
        duplicate_row_ = index;
        update_button();
        return update();
    }
    run_review(ReviewAction::Retry);
}

void LauncherWindow::rebuild_index() {
    search_index_.clear();
    search_index_.reserve(apps_->size());
    name_order_.clear();
    name_order_.reserve(apps_->size());
    for (const auto &app : *apps_) {
        name_order_.push_back(search_index_.size());
        std::u32string keywords;
        for (const auto &word : app.keywords) {
            if (!keywords.empty()) keywords += U' ';
            keywords += search_key(word);
        }
        search_index_.push_back({search_key(app.name), search_key(app.generic_name), std::move(keywords),
                                 search_key(app.categories), search_key(app.id)});
    }
    // A collation-only refresh can reuse an immutable catalog in the old order.
    XdgNameOrder order;
    index_collation_ = order.locale();
    auto before = [&](size_t a, size_t b) { return order((*apps_)[a], (*apps_)[b]); };
    if (!std::is_sorted(name_order_.begin(), name_order_.end(), before))
        std::sort(name_order_.begin(), name_order_.end(), before);
}

void LauncherWindow::set_apps(AppCatalog apps) {
    int selected = list_->selected();
    std::string id;
    if (selected >= 0) {
        if (!action_app_.empty() && size_t(selected) < action_ids_.size()) id = action_ids_[selected];
        else if (size_t(selected) < visible_apps_.size()) id = (*apps_)[visible_apps_[selected]].id;
    }
    apps_ = std::move(apps);
    rebuild_index();
    if (files_) return;
    if (!action_app_.empty()) {
        if (auto *app = catalog_entry(apps_, action_app_); app && !app->actions.empty())
            return show_actions(*app, &id);
        // Do not turn a pending Return into an ordinary launch.
        dismiss();
        return;
    }
    if (is_visible()) filter(recent_ && visible_apps_.empty() ? nullptr : &id);
    else visible_apps_.clear(); // open() rebuilds the list on demand.
}

void LauncherWindow::filter(const std::string *restore_id) {
    if (browsing_saved_ || browsing_pins_) return;
    if (reviewing_) {
        visible_apps_.clear();
        std::vector<ListEntry> rows;
        for (const auto &failure : failures_.entries) {
            const auto &file = failure.file;
            std::string title;
            using State = Journal::State;
            switch (failure.state) {
            case State::Pending: title = shell_text("Waiting", "Oczekuje"); break;
            case State::Unknown: title = shell_text("Outcome unknown", "Wynik nieznany"); break;
            case State::Stale: title = shell_text("Changed or unreadable", "Zmieniony lub niedostępny"); break;
            case State::NoHandler: title = shell_text("No application", "Brak aplikacji"); break;
            case State::Incompatible: title = shell_text("Incompatible application", "Niezgodna aplikacja"); break;
            case State::Failed: title = shell_text("Launch failed", "Błąd uruchomienia"); break;
            }
            title += " · " + file.path.substr(file.path.rfind('/') + 1);
            if (file.line) title += " · " + std::to_string(file.line) + ":" + std::to_string(file.column);
            std::string detail = file.path;
            if (!failure.mime.empty()) detail += " · " + failure.mime;
            if (!failure.app.empty()) detail += " · " + failure.app;
            rows.push_back({std::move(title), std::move(detail), ":file"});
        }
        list_->set_entries(std::move(rows), list_->selected() >= 0);
        list_->set_visible(true);
        update_button();
        return update();
    }
    ++saved_view_;
    if (files_) {
        retry_revision_ = 0;
        edit_status_ = nullptr;
    }
    cancel_search();
    if (files_) return find_documents(criteria());
    const auto query = recent_ ? std::u32string{} : search_key(search_->text());
    std::vector<std::u32string_view> terms;
    for (size_t start = 0; start < query.size();) {
        auto end = query.find(U' ', start);
        terms.push_back(std::u32string_view(query).substr(start, end - start));
        if (end == std::u32string::npos) break;
        start = end + 1;
    }

    // Prefer whole-name matches, then count each term in its best field.
    // Stable ranking keeps the localized name and desktop ID order on ties.
    struct Match {
        size_t index;
        std::array<size_t, 1 + std::tuple_size_v<SearchFields>> rank{};
    };
    std::vector<Match> matches;
    matches.reserve(recent_ ? recent_ids_.size() : search_index_.size());
    if (recent_) {
        for (const auto &id : recent_ids_) {
            if (auto *app = catalog_entry(apps_, id))
                matches.push_back({size_t(app - apps_->data())});
        }
    } else for (size_t i : name_order_) {
        const auto &fields = search_index_[i];
        Match match{i};
        bool found = true;
        for (auto term : terms) {
            size_t field = 0;
            while (field < fields.size() && fields[field].find(term) == std::u32string::npos) ++field;
            if (field == fields.size()) { found = false; break; }
            ++match.rank[1 + field];
        }
        if (!found) continue;
        if (!query.empty() && fields[0].compare(0, query.size(), query) == 0)
            match.rank[0] = fields[0] == query ? 2 : 1;
        matches.push_back(match);
    }
    if (!terms.empty())
        std::stable_sort(matches.begin(), matches.end(), [](const Match &a, const Match &b) {
            return a.rank > b.rank;
        });
    std::vector<ListEntry> entries;
    entries.reserve(matches.size());
    visible_apps_.clear();
    int restored = -1;
    for (const auto &match : matches) {
        size_t i = match.index;
        const auto &app = (*apps_)[i];
        if (restore_id && app.id == *restore_id) restored = static_cast<int>(entries.size());
        entries.push_back({app.name, app.generic_name, app.icon.empty() ? app.id : app.icon});
        visible_apps_.push_back(i);
    }
    list_->set_entries(std::move(entries), restore_id != nullptr);
    // Never let Return activate the successor of a removed or filtered entry.
    if (restore_id) list_->set_selected(restored);
    update_button();
    update();
}

void LauncherWindow::update_button() {
    int index = list_->selected();
    forget_->set_visible(reviewing_);
    relocate_->set_visible(reviewing_);
    new_path_->set_visible(reviewing_);
    duplicate_->set_visible(reviewing_ && duplicate_row_ >= 0);
    bool showing = reviewing_ || !action_app_.empty();
    reports_button_->set_visible(!files_ && !recent_ && !showing && !browsing_pins_ && bool(on_collection_reports));
    reports_button_->set_text(shell_text("Reports (F12)", "Raporty (F12)"));
    bool plain_pins = browsing_pins_ && !relocation_ && !pin_batch_ && !pin_export_;
    project_button_->set_visible(reports_button_->is_visible() || plain_pins);
    project_button_->set_enabled(!browsing_pins_ || (!pin_job_ && !reading_pins_));
    project_button_->set_text(browsing_pins_ ? shell_text("Import files0… (F11)", "Importuj files0… (F11)") :
                              shell_text("Open project… (F11)", "Otwórz projekt… (F11)"));
    bool pinnable = files_ && !browsing_saved_ && !choosing_location_ && documents_ &&
                    index >= 0 && size_t(index) < documents_->results.size();
    pins_button_->set_visible(pinnable || (!files_ && !recent_ && !showing));
    pins_button_->set_enabled(!files_ || (!pending_search_ && !pin_job_));
    pins_button_->set_text(browsing_pins_ ? shell_text("Back (Esc)", "Wstecz (Esc)") : files_ ?
        shell_text("Pin (Ctrl+P)", "Przypnij (Ctrl+P)") : pin_export_ ? shell_text("Resume export (Ctrl+P)", "Wznów eksport (Ctrl+P)") :
        shell_text("Pinned (Ctrl+P)", "Przypięte (Ctrl+P)"));
    for (auto &b : {pin_open_, pin_up_, pin_down_, unpin_, pin_rename_, pin_bind_}) b->set_visible(browsing_pins_);
    pin_label_->set_visible(browsing_pins_);
    pin_path_->set_visible(browsing_pins_);
    mode_->set_visible(!browsing_pins_);
    actions_->set_visible(!browsing_pins_);
    bool pins_idle = !pin_job_ && !reading_pins_;
    list_->set_enabled(!browsing_pins_ || pins_idle);
    export_pins_->set_visible(plain_pins);
    export_pins_->set_enabled(pins_idle && !pins_.entries.empty());
    export_pins_->set_text(shell_text("Export files0…", "Eksportuj files0…"));
    paste_pins_->set_visible(plain_pins || (browsing_pins_ && pin_export_));
    paste_pins_->set_text(shell_text("From clipboard…", "Ze schowka…"));
    paste_pins_->set_enabled(pins_idle);
    bool rebase = browsing_pins_ && pin_batch_ && pin_batch_->relative_paths;
    repair_pins_->set_visible(plain_pins || rebase || (browsing_pins_ && pin_export_));
    repair_pins_->set_text(rebase ? shell_text("New base…", "Nowa baza…") : shell_text("Repair pins…", "Napraw wpisy…"));
    repair_pins_->set_enabled(pins_idle && (rebase || !pins_.entries.empty()));
    if (browsing_pins_) {
        history_->set_visible(false);
        pick_->set_visible(false);
        review_button_->set_visible(false);
        search_->set_visible(false);
        layout_controls();
        if (pin_export_) {
            const auto &draft = *pin_export_;
            bool edit = pins_idle && !draft.sync_only();
            paste_pins_->set_enabled(edit);
            paste_pins_->set_text(shell_text("Recheck", "Sprawdź"));
            repair_pins_->set_enabled(edit && draft.ready());
            repair_pins_->set_text(shell_text("Destination…", "Cel…"));
            bool row = index >= 0 && size_t(index) < draft.rows.size();
            pin_label_->set_enabled(false);
            pin_path_->set_enabled(false);
            pin_rename_->set_enabled(edit);
            pin_rename_->set_text(draft.base.empty() ? shell_text("Refresh", "Odśwież") : shell_text("Absolute", "Bezwzględne"));
            pin_bind_->set_enabled(edit);
            pin_bind_->set_text(shell_text("Relative to…", "Względem…"));
            pin_up_->set_enabled(edit && row);
            pin_up_->set_text(row && draft.rows[index].selected ? shell_text("Deselect", "Odznacz") : shell_text("Select", "Zaznacz"));
            pin_down_->set_enabled(edit);
            pin_down_->set_text(draft.count() ? shell_text("Clear", "Wyczyść") : shell_text("All", "Wszystkie"));
            unpin_->set_enabled(pins_idle);
            unpin_->set_text(draft.confirm_discard ? shell_text("Confirm", "Potwierdź") : shell_text("Discard", "Odrzuć"));
            pin_open_->set_enabled(pins_idle && (draft.sync_only() || (draft.ready() && !draft.journal_error &&
                                   draft.result != SearchCollectionExport::Result::Conflict && !draft.bytes.empty())));
            pin_open_->set_text(draft.sync_only() ? shell_text("Sync", "Synchronizuj") :
                draft.target.path.empty() ? shell_text("Save as…", "Zapisz jako…") :
                draft.target.version ? shell_text("Replace", "Zastąp") : shell_text("Save (", "Zapisz (") + std::to_string(draft.count()) + ")");
            return;
        }
        if (pin_batch_) {
            auto &rows = pin_batch_->rows;
            bool active = pins_idle && pin_batch_->ready();
            auto *row = active && index >= 0 && size_t(index) < rows.size() && rows[index].target ? &rows[index] : nullptr;
            pin_label_->set_enabled(row);
            pin_path_->set_enabled(false);
            pin_rename_->set_enabled(row);
            pin_rename_->set_text(shell_text("Rename", "Zmień nazwę"));
            pin_up_->set_enabled(row && index > 0);
            pin_down_->set_enabled(row && size_t(index + 1) < rows.size());
            pin_up_->set_text(shell_text("Up", "W górę"));
            pin_down_->set_text(shell_text("Down", "W dół"));
            unpin_->set_enabled(row);
            unpin_->set_text(row && row->selected ? shell_text("Deselect", "Odznacz") : shell_text("Select", "Zaznacz"));
            auto count = pin_batch_->count();
            pin_bind_->set_enabled(active && std::any_of(rows.begin(), rows.end(), [](const auto &r) { return bool(r.target); }));
            pin_bind_->set_text(count ? shell_text("Deselect all", "Odznacz wszystko") : shell_text("Select all", "Zaznacz wszystko"));
            pin_open_->set_enabled(active && count && pins_.entries.size() + count <= PinnedDocuments::limit);
            pin_open_->set_text(shell_text("Pin (", "Przypnij (") + std::to_string(count) + ")");
            return;
        }
        bool selected = pins_idle && index >= 0 && size_t(index) < pins_.entries.size();
        if (relocation_) {
            using State = PinnedDocumentRelocation::State;
            auto &rows = relocation_->rows;
            auto *row = selected && size_t(index) < rows.size() ? &rows[index] : nullptr;
            bool confirm = row && !row->selected && row->state == State::Different;
            pin_label_->set_enabled(!pin_job_);
            pin_path_->set_enabled(!pin_job_);
            pin_rename_->set_enabled(selected);
            pin_rename_->set_text(shell_text("Use parent", "Użyj nadrzędnego"));
            pin_bind_->set_enabled(!pin_job_);
            pin_bind_->set_text(rows.empty() ? shell_text("Preview", "Podgląd") : shell_text("Retry", "Ponów"));
            pin_up_->set_enabled(row && row->target && !confirm);
            pin_up_->set_text(row && row->selected ? shell_text("Deselect", "Odznacz") : shell_text("Select", "Zaznacz"));
            pin_down_->set_enabled(!pin_job_ && std::any_of(rows.begin(), rows.end(), [](auto &r) { return r.state == State::Match; }));
            pin_down_->set_text(shell_text("All matches", "Wszystkie zgodne"));
            unpin_->set_enabled(confirm);
            unpin_->set_text(shell_text("Confirm other", "Potwierdź inny"));
            auto count = relocation_->count();
            pin_open_->set_enabled(!pin_job_ && count);
            pin_open_->set_text(shell_text("Save (", "Zapisz (") + std::to_string(count) + ")");
            return;
        }
        pin_label_->set_enabled(selected);
        pin_path_->set_enabled(selected);
        pin_up_->set_enabled(selected && index > 0);
        pin_down_->set_enabled(selected && size_t(index + 1) < pins_.entries.size());
        pin_open_->set_enabled(selected && pin_path_->text() == pins_.entries[index].file.path);
        for (auto &b : {pin_rename_, pin_bind_, unpin_}) b->set_enabled(selected);
        pin_rename_->set_text(shell_text("Rename", "Zmień nazwę"));
        pin_bind_->set_text(pin_preview_ ? shell_text("Rebind", "Powiąż ponownie") : shell_text("Preview", "Podgląd"));
        pin_up_->set_text(shell_text("Up", "W górę"));
        pin_down_->set_text(shell_text("Down", "W dół"));
        unpin_->set_text(shell_text("Unpin", "Odepnij"));
        pin_open_->set_text(shell_text("Open", "Otwórz"));
        return;
    }
    review_button_->set_visible(!files_ && !recent_ && (reviewing_ || !failures_.entries.empty() || failure_status_));
    review_button_->set_enabled(action_app_.empty());
    review_button_->set_text(reviewing_ ? shell_text("Back (Esc)", "Wstecz (Esc)") :
                             shell_text("Unopened (", "Nieotwarte (") + std::to_string(failures_.entries.size()) + ")");
    history_->set_enabled(!showing);
    history_->set_text(recent_ ? shell_text("Apps (F7)", "Aplikacje (F7)") : shell_text("Recent (F7)", "Ostatnie (F7)"));
    search_->set_visible(!recent_ && !browsing_saved_ && !reviewing_);
    if (files_ && !browsing_saved_ && saved_button_->is_visible() != marked_.empty()) layout_controls();
    saved_button_->set_visible(files_ && marked_.empty());
    saved_button_->set_text(browsing_saved_ ? shell_text("Back (F11)", "Wstecz (F11)") : shell_text("Saved (F11)", "Zapisane (F11)"));
    saved_name_->set_visible(browsing_saved_);
    transfer_path_->set_visible(browsing_saved_ && (!transfer_ || !transfer_->importing));
    import_searches_->set_visible(browsing_saved_ && (!transfer_ || transfer_->importing));
    export_searches_->set_visible(browsing_saved_ && !transfer_);
    revisions_button_->set_visible(browsing_saved_ && (!transfer_ || (transfer_->importing && mapping_row_ < 0 && transfer_->comparing < 0)));
    for (auto &b : {save_button_, rename_button_, delete_button_}) b->set_visible(browsing_saved_);
    bool editing = files_ && !browsing_saved_ && editing_ && marked_.empty();
    update_button_->set_visible(editing);
    update_button_->set_enabled(editing && !saved_job_ && (!choosing_location_ || candidate_ >= 0));
    update_button_->set_text(retry_revision_ ? shell_text("Overwrite", "Nadpisz") :
                             choosing_location_ ? shell_text("Confirm", "Zatwierdź") : shell_text("Update", "Aktualizuj"));
    pick_->set_visible(!browsing_saved_ && !editing);
    remove_->set_visible(recent_);
    remember_->set_visible(recent_);
    bool filters = files_ && !browsing_saved_;
    history_->set_visible(!filters);
    content_button_->set_visible(filters);
    content_button_->set_enabled(!choosing_location_ || !editing_);
    kind_button_->set_enabled(!choosing_location_ || !editing_);
    content_button_->set_text(kind_ == DocumentKind::Content ? shell_text("Names (F12)", "Nazwy (F12)") :
                              shell_text("Content (F12)", "Treść (F12)"));
    scope_button_->set_visible(filters);
    kind_button_->set_visible(filters);
    location_button_->set_visible(filters);
    clear_filters_->set_visible(filters);
    for (auto &box : {date_from_, date_to_, min_size_, max_size_}) {
        box->set_visible(filters);
        box->set_enabled(!choosing_location_);
    }
    previous_page_->set_visible(filters && !choosing_location_);
    next_page_->set_visible(filters && !choosing_location_);
    mark_->set_visible(filters && !choosing_location_);
    export_button_->set_visible(filters && !choosing_location_);
    copy_files_->set_visible(filters && !choosing_location_);
    copy_files_->set_enabled(can_export(true));
    export_button_->set_enabled(can_export());
    export_button_->set_text(export_job_ ? shell_text("Saving…", "Zapisywanie…") :
        debounce_ || pending_search_ ? shell_text("Searching…", "Szukam…") :
        !marked_.empty() ? shell_text("Export…", "Eksportuj…") :
        documents_ && (documents_->partial || documents_->has_next || documents_->has_previous || search_failed_) ?
            shell_text("Mark files", "Zaznacz pliki") : shell_text("Export all…", "Eksportuj całość…"));
    pick_->set_enabled(marked_.empty() || !pending_search_);
    if (!marked_.empty())
        pick_->set_text(shell_text("Open selected: ", "Otwórz zaznaczone: ") + std::to_string(marked_.size()) + " (Enter)");
    else if (files_) pick_->set_text(shell_text("Open…", "Otwórz…"));
    else pick_->set_text(shell_text("Open document", "Otwórz dokument"));
    previous_page_->set_enabled(documents_ && !pending_search_ && documents_->has_previous);
    next_page_->set_enabled(documents_ && !pending_search_ && documents_->has_next);
    search_->set_enabled(!choosing_location_ && !showing);
    mode_->set_enabled(!showing);
    mode_->set_text(files_ ? shell_text("Applications (F6)", "Aplikacje (F6)") : shell_text("Files (F6)", "Pliki (F6)"));
    search_->set_placeholder(files_ && kind_ == DocumentKind::Content ? shell_text("Search document text", "Szukaj w treści") :
                             files_ ? shell_text("Search files and folders", "Szukaj plików i katalogów") : shell_text("Search applications", "Szukaj aplikacji"));
    if (browsing_saved_) {
        transfer_path_->set_placeholder(shell_text("File path, e.g. /tmp/work.searches", "Ścieżka pliku, np. /tmp/praca.searches"));
        transfer_path_->set_enabled(!searches_pending());
        import_searches_->set_text(shell_text("Preview import", "Podgląd importu"));
        export_searches_->set_text(shell_text("Select for export", "Wybierz do eksportu"));
        import_searches_->set_enabled(!searches_pending() && !saved_->temporary());
        export_searches_->set_enabled(!searches_pending() && !saved_->entries().empty());
        revisions_button_->set_text(transfer_ ? shell_text("Compare", "Porównaj") : shell_text("History", "Historia"));
        revisions_button_->set_enabled(!searches_pending() && !saved_->temporary() && (!transfer_ || index >= 0));
        saved_name_->set_placeholder(shell_text("New search name", "Nowa nazwa wyszukiwania"));
        save_button_->set_text(copy_draft_ ? shell_text("Save copy", "Zapisz kopię") : shell_text("Save current", "Zapisz bieżące"));
        rename_button_->set_text(shell_text("Rename", "Zmień nazwę"));
        delete_button_->set_text(shell_text("Delete", "Usuń"));
        actions_->set_text(shell_text("Run (F10)", "Uruchom (F10)"));
        for (auto &b : {rename_button_, delete_button_, actions_}) b->set_enabled(index >= 0);
        save_button_->set_enabled(!saved_job_);
        saved_name_->set_enabled(!searches_pending());
        if (transfer_) {
            if (transfer_->comparing >= 0) {
                for (auto &b : {save_button_, rename_button_, delete_button_, import_searches_}) b->set_visible(false);
                saved_name_->set_visible(false);
                actions_->set_text(shell_text("Back to selection", "Wróć do wyboru"));
                saved_button_->set_text(shell_text("Back", "Wstecz"));
                return;
            }
            bool mapping = mapping_row_ >= 0;
            bool importing = transfer_->importing;
            int current = mapping ? mapping_row_ : index;
            const auto *row = current >= 0 && size_t(current) < transfer_->rows.size() ? &transfer_->rows[current] : nullptr;
            auto count = std::count_if(transfer_->rows.begin(), transfer_->rows.end(), [](const auto &r) { return r.selected; });
            saved_button_->set_text(mapping ? shell_text("Back", "Wstecz") : shell_text("Cancel", "Anuluj"));
            actions_->set_text(mapping ? shell_text("Choose", "Wybierz") : row && row->selected ?
                shell_text("Skip", "Pomiń") : shell_text("Include", "Uwzględnij"));
            save_button_->set_text((transfer_->restoring ? shell_text("Restore: ", "Przywróć: ") :
                importing ? shell_text("Import: ", "Importuj: ") : shell_text("Export: ", "Eksportuj: ")) + std::to_string(count));
            save_button_->set_enabled(!mapping && count > 0);
            rename_button_->set_visible(importing && !mapping);
            saved_name_->set_visible(importing && !mapping);
            delete_button_->set_visible(importing && !mapping);
            delete_button_->set_enabled(row && SavedDocumentSearches::duplicate(saved_->entries(), row->entry.name));
            delete_button_->set_text(row && transfer_->replace[current] ? shell_text("Undo replace", "Cofnij zamianę") : shell_text("Replace", "Zastąp"));
            if (row && importing) {
                import_searches_->set_enabled(!mapping && row->source != "ALL");
                import_searches_->set_text(row->source == "ALL" ? shell_text("All locations", "Wszystkie lokalizacje") :
                    transfer_->restoring ? (row->missing() ? shell_text("Choose folder: ", "Wskaż katalog: ") + row->source :
                        shell_text("Folder: ", "Katalog: ") + row->entry.location) :
                    shell_text("Folder: ", "Katalog: ") + row->source + " → " +
                    (row->missing() ? shell_text("Choose…", "Wybierz…") : row->entry.location));
            }
            return;
        }
        if (searches_pending()) {
            save_button_->set_text(shell_text("Retry", "Ponów"));
            rename_button_->set_enabled(false);
            actions_->set_enabled(false);
            delete_button_->set_enabled(!saved_job_ && saved_->can_discard());
            delete_button_->set_text(shell_text("Discard edit", "Odrzuć zmianę"));
        }
        return;
    }
    if (recent_) {
        bool ready = history_status_ != HistoryStatus::Loading && history_status_ != HistoryStatus::Unavailable;
        remember_->set_enabled(ready);
        std::string label = history_enabled_ ? shell_text("Disable history and clear", "Wyłącz historię i wyczyść")
                                             : shell_text("Enable history", "Włącz historię");
        if (!ready) label = history_status_ == HistoryStatus::Loading ? shell_text("Loading…", "Wczytywanie…")
            : shell_text("History unavailable, retrying…", "Historia niedostępna, ponawiam…");
        else if (history_status_ == HistoryStatus::Saving) label += shell_text(" · Saving…", " · Zapis…");
        else if (history_status_ == HistoryStatus::Retrying) label += shell_text(" · Sync error, retrying…", " · Błąd zapisu, ponawiam…");
        remember_->set_text(label);
        remove_->set_text(shell_text("Remove (Del)", "Usuń (Del)"));
        remove_->set_enabled(index >= 0);
        actions_->set_text(shell_text("Clear all", "Wyczyść"));
        actions_->set_enabled(!recent_ids_.empty());
        return;
    }
    if (files_) {
        const auto *hit = documents_ && !choosing_location_ && index >= 0 && size_t(index) < documents_->results.size()
            ? &documents_->results[index] : nullptr;
        mark_->set_enabled(hit && hit->kind != DocumentKind::Directory && !pending_search_);
        mark_->set_text(hit && marked_file(marked_, *hit) != marked_.end()
            ? shell_text("Unmark (F1)", "Odznacz (F1)") : shell_text("Mark (F1)", "Zaznacz (F1)"));
        previous_page_->set_text("‹ F2");
        next_page_->set_text("F3 ›");
        auto scope = choosing_location_ && editing_ ? picker_scope_ : scope_;
        std::string label = scope == DocumentScope::Standard ? shell_text("Standard folders", "Katalogi standardowe") :
                            scope == DocumentScope::Bookmarks ? shell_text("Bookmarks", "Zakładki") :
                            shell_text("Folders + bookmarks", "Katalogi + zakładki");
        label += " (F8)";
        if (scope_unsaved_) label += shell_text(" — unsaved", " — niezapisane");
        scope_button_->set_text(label);
        kind_button_->set_text(kind_ == DocumentKind::Content ? shell_text("Content (F9)", "Treść (F9)") :
                               kind_ == DocumentKind::Text ? shell_text("Text (F9)", "Teksty (F9)") :
                               kind_ == DocumentKind::Image ? shell_text("Images (F9)", "Obrazy (F9)") :
                               kind_ == DocumentKind::Directory ? shell_text("Folders (F9)", "Katalogi (F9)") :
                               shell_text("All types (F9)", "Każdy typ (F9)"));
        location_button_->set_text(choosing_location_ ? shell_text("Back (F5)", "Wstecz (F5)") :
            location_.empty() ? shell_text("All locations (F5)", "Wszystkie lokalizacje (F5)") :
            "F5: " + location_.substr(location_.rfind('/') + 1));
        clear_filters_->set_text(shell_text("Reset (F4)", "Wyczyść (F4)"));
        date_from_->set_placeholder(shell_text("From: today / 7d", "Od: dziś / 7d"));
        date_to_->set_placeholder(shell_text("To: YYYY-MM-DD", "Do: RRRR-MM-DD"));
        min_size_->set_placeholder("Min: 1 KiB");
        max_size_->set_placeholder("Max: 10 MB");
        actions_->set_text(choosing_location_ ? shell_text("Select (F10)", "Wybierz (F10)") :
                           shell_text("Parent folder (F10)", "Katalog nadrzędny (F10)"));
        actions_->set_enabled(index >= 0 && !pending_search_);
        return;
    }
    if (reviewing_) {
        bool selected = !failure_job_ && index >= 0 && size_t(index) < failures_.entries.size();
        mode_->set_visible(false);
        history_->set_visible(false);
        actions_->set_text(shell_text("Retry (F10)", "Ponów (F10)"));
        actions_->set_enabled(selected && duplicate_row_ < 0);
        duplicate_->set_text(shell_text("Retry anyway", "Ponów mimo to"));
        duplicate_->set_enabled(selected && duplicate_row_ == index);
        new_path_->set_placeholder(shell_text("New absolute path", "Nowa pełna ścieżka"));
        new_path_->set_enabled(selected);
        relocate_->set_text(shell_text("Relocate", "Przenieś wpis"));
        relocate_->set_enabled(selected);
        forget_->set_text(shell_text("Remove", "Usuń wpis"));
        forget_->set_enabled(selected);
        pick_->set_enabled(!failure_job_ && duplicate_row_ < 0);
        pick_->set_text(shell_text("Clear list", "Wyczyść listę"));
        return;
    }
    actions_->set_text(showing ? shell_text("Back", "Wstecz") : shell_text("Actions (F10)", "Akcje (F10)"));
    actions_->set_enabled(showing || (index >= 0 && size_t(index) < visible_apps_.size() &&
                          !(*apps_)[visible_apps_[index]].actions.empty()));
}

void LauncherWindow::show_actions(const XdgApp &app, const std::string *restore_id) {
    action_app_ = app.id;
    visible_apps_.clear();
    action_ids_.clear();
    std::vector<ListEntry> entries;
    int selected = append_actions(app, entries, action_ids_, restore_id ? *restore_id : std::string{});
    list_->set_entries(std::move(entries), restore_id != nullptr);
    if (restore_id) list_->set_selected(selected);
    search_->set_enabled(false);
    update_button();
    if (!restore_id) list_->set_focus();
    update();
}

bool LauncherWindow::back() {
    if (browsing_pins_) { toggle_pins(); return true; }
    if (reviewing_) { toggle_review(); return true; }
    if (browsing_saved_) { toggle_saved(); return true; }
    if (choosing_location_) { toggle_locations(); return true; }
    if (recent_) { toggle_recent(); return true; }
    if (action_app_.empty()) return false;
    auto id = action_app_;
    action_app_.clear();
    action_ids_.clear();
    search_->set_enabled(true);
    filter(&id);
    search_->set_focus();
    return true;
}

void LauncherWindow::toggle_actions() {
    if (reviewing_) return retry_search(list_->selected());
    if (recent_) return;
    if (choosing_location_ || browsing_saved_) return launch(list_->selected());
    if (files_) return open_document(list_->selected(), true);
    if (back()) return;
    int index = list_->selected();
    if (index < 0 || size_t(index) >= visible_apps_.size()) return;
    const auto &app = (*apps_)[visible_apps_[index]];
    if (!app.actions.empty()) show_actions(app);
}

void LauncherWindow::launch(int index) {
    if (!is_visible()) return;
    if (browsing_pins_) return check_pin(true);
    if (reviewing_) return retry_search(index);
    if (browsing_saved_ && transfer_) return select_transfer(index);
    if (browsing_saved_) return restore_saved(index);
    if (choosing_location_) {
        if (!documents_ || !documents_->done || search_failed_ || index < 0 ||
            size_t(index) > documents_->locations.size()) return;
        if (size_t(index) >= location_choices_.size()) return;
        auto path = index ? documents_->locations[index - 1] : std::string{};
        auto version = location_choices_[index];
        file_version_t now{};
        if (index && (!version.filesystem || szpont_lversion(path.c_str(), &now) ||
                      !DocumentLaunch::same_object(version, now))) return filter();
        if (editing_) {
            candidate_ = index;
            retry_revision_ = 0;
            edit_status_ = !index ? shell_text("Confirm all locations", "Potwierdź wszystkie lokalizacje") :
                DocumentLaunch::same_object(editing_->directory, version) ?
                shell_text("Confirm same folder", "Potwierdź ten sam katalog") :
                shell_text("Confirm different folder", "Potwierdź inny katalog");
            update_button();
            update();
            return;
        }
        location_ = std::move(path);
        location_version_ = version;
        toggle_locations();
        return;
    }
    if (files_) return open_document(index, false);
    if (!action_app_.empty()) {
        if (index < 0 || size_t(index) >= action_ids_.size()) return;
        auto app = action_app_, action = action_ids_[index];
        dismiss();
        if (on_action) on_action(app, action);
        return;
    }
    if (index < 0 || static_cast<size_t>(index) >= visible_apps_.size()) return;
    const auto &app = (*apps_)[visible_apps_[index]];
    bool recent = recent_;
    dismiss();
    if (recent && on_launch_recent) on_launch_recent(app.id);
    else if (on_launch) on_launch(app);
}

void LauncherWindow::open(Rect area, int anchor_center_x) {
    if (pin_export_ && !pin_export_->current_account()) {
        pin_export_.reset();
        pins_ = {};
        recover_pin_export();
    }
    if (project_picker_) return focus_popup(*project_picker_);
    if (project_) return focus_popup(*project_);
    if (!failures_.current_account()) {
        ++failure_generation_;
        if (failure_job_) failure_job_->stop = true;
        queued_hits_.clear();
        failures_ = {};
        failure_status_ = nullptr;
        if (reviewing_) toggle_review();
        if (!failure_job_) run_review(ReviewAction::Load);
    }
    if (export_picker_) {
        if (export_picker_->is_visible()) focus_popup(*export_picker_);
        return;
    }
    if (export_preview_) {
        if (export_preview_->is_visible()) focus_popup(*export_preview_);
        return;
    }
    if (index_collation_ != shell_collation) set_apps(apps_);
    const char *placeholder = shell_text("Search applications", "Szukaj aplikacji");
    set_title(recent_ ? shell_text("Recent applications", "Ostatnie aplikacje") :
              files_ ? shell_text("Files", "Pliki") : shell_text("Applications", "Aplikacje"));
    update_button();
    int w = std::min(area.width - ui_px(24), std::max(ui_px(466),
                     text_width(placeholder, current_theme().default_font()) + ui_px(64)));
    int h = std::min(area.height - ui_px(16), ui_px(475));
    if (w <= 0 || h <= 0) return;
    resize({w, h});
    layout_controls();
    int x = anchor_center_x >= 0
                ? std::clamp(anchor_center_x - w / 2, area.x + ui_px(12), area.right() - w - ui_px(12))
                : area.x + ui_px(12);
    int y = std::max(area.y + ui_px(8), area.bottom() - h - ui_px(2));
    set_position({x, y});
    shape_popup_window(*this, current_theme().corner_radius_card());
    if (is_visible()) {
        update();
        return;
    }
    search_->set_text({});
    filter();
    show();
    search_->set_focus();
    focus_popup(*this);
}

void LauncherWindow::dismiss() {
    close_project();
    if (pin_export_) pin_export_->confirm_discard = false;
    cancel_pin_batch();
    browsing_pins_ = false;
    relocation_.reset();
    pin_preview_.reset();
    transfer_.reset();
    reviewing_ = false;
    if (export_preview_) {
        export_picker_.reset();
        export_preview_.reset();
        if (!export_job_) {
            Application::instance()->cancel_timer(export_timer_);
            export_timer_ = 0;
        }
    }
    ++saved_view_;
    cancel_search();
    clear_location_choice();
    editing_.reset();
    copy_draft_.reset();
    browsing_saved_ = false;
    files_ = false;
    reset_ranges();
    choosing_location_ = false;
    location_.clear();
    location_version_ = {};
    kind_ = DocumentKind::Any;
    list_->set_entries({});
    recent_ = false;
    if (is_visible()) hide();
    action_app_.clear();
    action_ids_.clear();
    search_->set_enabled(true);
}

void LauncherWindow::on_resize(ResizeEvent &event) {
    Window::on_resize(event);
    layout_controls();
}

void LauncherWindow::layout_controls() {
    int pad = ui_px(14), row = ThemeManager::instance().control_height();
    int button = std::min(width() / 2, std::max(ui_px(134), actions_->measure({}).width));
    int tab = std::min((width() - 3 * pad) / 2, ui_px(142));
    mode_->set_bounds({width() - pad - tab, pad, tab, row});
    history_->set_bounds({width() - 2 * pad - 2 * tab, pad, tab, row});
    content_button_->set_bounds(history_->bounds());
    pins_button_->set_bounds({pad, pad, history_->bounds().x - pad - ui_px(6), row});
    if (browsing_pins_) {
        int gap = ui_px(6), full = width() - 2 * pad, cell = (full - 3 * gap) / 4;
        repair_pins_->set_bounds(mode_->bounds());
        paste_pins_->set_bounds(history_->bounds());
        int indent = relocation_ ? ui_px(60) : 0;
        int y = height() - pad - row, x = pad;
        for (auto &b : {pin_up_, pin_down_, unpin_, pin_open_}) {
            b->set_bounds({x, y, cell, row});
            x += cell + gap;
        }
        y -= row + gap;
        pin_path_->set_bounds({pad + indent, y, full - tab - gap - indent, row});
        pin_bind_->set_bounds({width() - pad - tab, y, tab, row});
        y -= row + gap;
        pin_label_->set_bounds({pad + indent, y, full - tab - gap - indent, row});
        pin_rename_->set_bounds({width() - pad - tab, y, tab, row});
        int top = pad + row + gap;
        if (project_button_->is_visible()) {
            int half = (full - gap) / 2;
            project_button_->set_bounds({pad, top, half, row});
            export_pins_->set_bounds({pad + half + gap, top, half, row});
            top += row + gap;
        }
        list_->set_bounds({pad, top, full, std::max(0, y - top - row)});
        return;
    }
    int gap = files_ ? ui_px(6) : pad;
    int y = pad + gap + row;
    search_->set_bounds({pad, y, width() - 3 * pad - button, row});
    remove_->set_bounds(search_->bounds());
    actions_->set_bounds({width() - pad - button, y, button, row});
    if (reviewing_) {
        int left = width() - 3 * pad - tab;
        actions_->set_bounds({pad, y, left, row});
        duplicate_->set_bounds({width() - pad - tab, pad, tab, row});
        forget_->set_bounds({width() - pad - tab, y, tab, row});
        y += row + gap;
        new_path_->set_bounds({pad, y, left, row});
        relocate_->set_bounds({width() - pad - tab, y, tab, row});
    }
    y += row + gap;
    int footer = height() - pad - row;
    if (browsing_saved_) {
        saved_name_->set_bounds(search_->bounds());
        if (transfer_) {
            if (!transfer_->importing || mapping_row_ >= 0 || transfer_->comparing >= 0)
                actions_->set_bounds({pad, pad + gap + row, width() - 2 * pad, row});
            int third = (width() - 2 * pad - 2 * gap) / 3;
            save_button_->set_bounds({pad, y, transfer_->importing ? third : width() - 2 * pad, row});
            rename_button_->set_bounds({pad + third + gap, y, third, row});
            delete_button_->set_bounds({width() - pad - third, y, third, row});
            y += row + gap;
            transfer_path_->set_bounds({pad, y, width() - 2 * pad, row});
            import_searches_->set_bounds({pad, y, width() - 2 * pad - tab - gap, row});
            revisions_button_->set_bounds({width() - pad - tab, y, tab, row});
            if (transfer_->comparing >= 0) y -= 2 * (row + gap);
        } else {
            int third = (width() - 2 * pad - 2 * gap) / 3;
            save_button_->set_bounds({pad, y, third, row});
            rename_button_->set_bounds({pad + third + gap, y, third, row});
            delete_button_->set_bounds({width() - pad - third, y, third, row});
            y += row + gap;
            transfer_path_->set_bounds({pad, y, width() - 2 * pad - tab - gap, row});
            revisions_button_->set_bounds({width() - pad - tab, y, tab, row});
            y += row + gap;
            int half = (width() - 2 * pad - gap) / 2;
            import_searches_->set_bounds({pad, y, half, row});
            export_searches_->set_bounds({pad + half + gap, y, half, row});
        }
        y += row + gap;
        list_->set_bounds({pad, y, width() - 2 * pad, std::max(0, footer - gap - y)});
        saved_button_->set_bounds({width() - pad - tab, footer, tab, row});
        return;
    }
    if (recent_) {
        remember_->set_bounds({pad, y, width() - 2 * pad, row});
        y += row + pad;
    }
    if (files_) {
        int left = width() - 3 * pad - tab;
        scope_button_->set_bounds({pad, y, left, row});
        kind_button_->set_bounds({width() - pad - tab, y, tab, row});
        y += row + gap;
        location_button_->set_bounds({pad, y, left, row});
        clear_filters_->set_bounds({width() - pad - tab, y, tab, row});
        y += row + gap;
        int x = pad + std::min(width() / 4, ui_px(94));
        int field = (width() - pad - x - gap) / 2;
        date_from_->set_bounds({x, y, field, row});
        date_to_->set_bounds({x + field + gap, y, field, row});
        y += row + gap;
        min_size_->set_bounds({x, y, field, row});
        max_size_->set_bounds({x + field + gap, y, field, row});
        y += row + gap;
        if (editing_) y += ui_px(21);
    }
    int footer_tab = std::min(tab, (width() - 2 * pad - 2 * gap) / 3);
    mark_->set_bounds({pad, footer, footer_tab, row});
    saved_button_->set_bounds({width() - pad - footer_tab, footer, footer_tab, row});
    int pick_x = pad + (files_ ? footer_tab + gap : 0);
    int pick_end = files_ && marked_.empty() ? saved_button_->bounds().x - gap : width() - pad;
    if (reports_button_->is_visible()) {
        reports_button_->set_bounds({pick_x, footer, footer_tab, row});
        pick_x += footer_tab + gap;
    }
    if (review_button_->is_visible()) {
        review_button_->set_bounds({width() - pad - tab, footer, tab, row});
        pick_end = review_button_->bounds().x - gap;
    }
    pick_->set_bounds({pick_x, footer, pick_end - pick_x, row});
    update_button_->set_bounds(pick_->bounds());
    int bottom = pick_->bounds().y - gap;
    if (project_button_->is_visible()) {
        project_button_->set_bounds({pad, bottom - row, width() - 2 * pad, row});
        bottom -= row + gap;
    }
    if (files_) {
        int nav = std::min(tab, ui_px(62));
        previous_page_->set_bounds({pad, bottom - row, nav, row});
        next_page_->set_bounds({width() - pad - nav, bottom - row, nav, row});
        int middle = width() - 2 * (pad + nav + gap) - gap;
        int copy = middle / 2;
        export_button_->set_bounds({pad + nav + gap, bottom - row, middle - copy, row});
        copy_files_->set_bounds({next_page_->bounds().x - gap - copy, bottom - row, copy, row});
        bottom -= row + gap;
        bottom -= ui_px(20);
    }
    list_->set_bounds({pad, y, width() - 2 * pad, std::max(0, bottom - y)});
}

void LauncherWindow::on_paint(Painter &painter) {
    auto &theme = current_theme();
    int r = theme.corner_radius_card();
    Rect area{0, 0, width(), height()};
    painter.fill_rect(area, theme.control_border());
    painter.fill_rounded_rect(area, r, theme.surface());
    painter.draw_rounded_rect(area, r, theme.control_border(), 1);
    if (browsing_pins_) {
        if (relocation_ || (pin_batch_ && !pin_batch_->relative_paths))
            painter.draw_text({history_->bounds().x, ui_px(14), width() - history_->bounds().x - ui_px(14), mode_->height()},
                              relocation_ ? shell_text("Versions and moves", "Wersje i przenoszenie") :
                              pin_batch_->source ? shell_text("Project pins · files0", "Przypięcia projektu · files0") :
                              shell_text("Clipboard pins", "Przypięcia ze schowka"),
                              theme.title_font(), theme.text_primary());
        if (relocation_) {
            painter.draw_text({ui_px(14), pin_label_->bounds().y, ui_px(60), mode_->height()}, shell_text("Old", "Stara"), theme.default_font(), theme.text_primary());
            painter.draw_text({ui_px(14), pin_path_->bounds().y, ui_px(60), mode_->height()}, shell_text("New", "Nowa"), theme.default_font(), theme.text_primary());
        }
        painter.draw_text({ui_px(14), list_->bounds().bottom(), width() - ui_px(28), mode_->height()},
                          pin_status_, theme.caption_font(), theme.text_secondary());
        list_->set_visible(true);
        return;
    }
    const bool ready = documents_ != nullptr;
    if (reviewing_) {
        auto message = failure_job_ ? search_status() : failure_status_;
        if (duplicate_row_ >= 0) message = shell_text("May open a duplicate", "Możliwy duplikat");
        int end = duplicate_row_ >= 0 ? duplicate_->bounds().x : width();
        painter.draw_text({ui_px(14), ui_px(14), end - ui_px(28), mode_->height()},
                          message ? message : shell_text("Unopened", "Nieotwarte"), theme.title_font(), theme.text_primary());
        return;
    }
    const char *heading = files_ ? shell_text("Files", "Pliki") : shell_text("Applications", "Aplikacje");
    if (recent_) heading = shell_text("Recent", "Ostatnie");
    if (browsing_saved_) heading = shell_text("Saved", "Zapisane");
    if (search_failed_) heading = shell_text("Scan failed", "Błąd skanu");
    else if (ready && documents_->partial) heading = shell_text("Scan incomplete", "Niepełny skan");
    if (!pins_button_->is_visible()) painter.draw_text({ui_px(14), ui_px(14), std::max(0, history_->bounds().x - ui_px(20)), mode_->height()}, heading,
                      theme.title_font(), theme.text_primary());
    if (browsing_saved_) {
        const char *status = saved_status_ ? saved_status_ : saved_->temporary() ?
            shell_text("This session only", "Tylko w tej sesji") : shell_text("Saved searches", "Zapisane wyszukiwania");
        painter.draw_text({ui_px(14), saved_button_->bounds().y, saved_button_->bounds().x - ui_px(20), saved_button_->height()},
                          status, theme.caption_font(), theme.text_secondary());
    } else if (files_) {
        auto label = [&](Rect box, const char *text) {
            painter.draw_text({ui_px(14), box.y, box.x - ui_px(16), box.height}, text,
                              theme.caption_font(), theme.text_secondary());
        };
        label(date_from_->bounds(), shell_text("Modified", "Modyfikacja"));
        label(min_size_->bounds(), shell_text("Size", "Rozmiar"));
        if (editing_) {
            std::string status = edit_status_ ? edit_status_ : shell_text("Editing", "Edycja");
            status += " · " + editing_->name;
            if (choosing_location_ && !editing_->location.empty()) status += " · " + editing_->location;
            painter.draw_text({ui_px(14), list_->bounds().y - ui_px(21), width() - ui_px(28), ui_px(21)},
                              status, theme.caption_font(), theme.text_secondary());
        }
    }
    if (files_ && !choosing_location_ && ready && !documents_->results.empty()) {
        std::string status = shell_text("Page ", "Strona ") + std::to_string(documents_->page);
        if (pending_search_) status = shell_text("Searching…", "Szukam…");
        else if (documents_->has_next) status += shell_text(" · more", " · więcej");
        if (documents_->partial || search_failed_) status += std::string(" · ") + heading;
        if (export_status_) status += std::string(" · ") + export_status_;
        painter.draw_text({ui_px(14), list_->bounds().bottom(), width() - ui_px(28), ui_px(20)},
                          status, theme.caption_font(), theme.text_secondary(), TextAlignment::Center);
    }
    bool empty = files_ ? list_->selected() < 0 : !reviewing_ && visible_apps_.empty() && action_ids_.empty();
    list_->set_visible(!empty);
    if (empty) {
        const char *message = shell_text("No applications match your search", "Nie znaleziono pasujących aplikacji");
        if (recent_) message = shell_text("No recent applications", "Brak ostatnio używanych aplikacji");
        if (recent_ && !history_enabled_ && remember_->is_enabled())
            message = shell_text("History is off", "Historia jest wyłączona");
        if (files_) {
            if (browsing_saved_) message = shell_text("No saved searches", "Brak zapisanych wyszukiwań");
            else if (range_error_) message = range_error_;
            else if (search_failed_) message = shell_text("Search failed", "Wyszukiwanie nie powiodło się");
            else if (choosing_location_) message = shell_text("Loading locations…", "Wczytywanie lokalizacji…");
            else if (ready) message = shell_text("No matching files or folders", "Nie znaleziono plików ani katalogów");
            else if (debounce_ || pending_search_) message = shell_text("Searching…", "Wyszukiwanie…");
            else if (kind_ == DocumentKind::Content) message = shell_text("Type text to find in documents", "Wpisz szukany fragment dokumentu");
            else message = shell_text("Type part of a file or folder name", "Wpisz fragment nazwy pliku lub katalogu");
        }
        painter.draw_text(list_->bounds(), message, theme.default_font(),
                          theme.text_secondary(), TextAlignment::Center);
    }
}

void LauncherWindow::on_key_down(KeyEvent &event) {
    if (event.keysym() == XK_F11 && project_button_->is_visible()) return open_project();
    if (event.keysym() == XK_F12 && on_collection_reports) return on_collection_reports();
    if (event.modifiers().ctrl && event.keysym() == XK_p) return toggle_pins();
    if (browsing_pins_) {
        if (event.keysym() == XK_Escape) toggle_pins();
        else if (event.modifiers().ctrl && event.keysym() == XK_e) start_pin_export();
        else if (pin_export_ && event.keysym() == XK_space) mark_export(false);
        else if (relocation_ && list_->is_focused() && event.keysym() == XK_space) mark_relocation(false);
        else if (event.modifiers().ctrl && event.keysym() == XK_v && list_->is_focused()) read_pin_batch(false);
        else if (!pin_job_ && !reading_pins_ && event.keysym() == XK_Down) list_->move_selection(1);
        else if (!pin_job_ && !reading_pins_ && event.keysym() == XK_Up) list_->move_selection(-1);
        return;
    }
    if (event.modifiers().ctrl && event.keysym() == XK_r) toggle_review();
    else if (files_ && list_->is_focused() && event.modifiers().ctrl &&
             (event.keysym() == XK_c || event.keysym() == XK_C)) export_collection(true);
    else if (files_ && event.modifiers().ctrl && event.keysym() == XK_e) export_collection();
    else if (event.keysym() == XK_F6) toggle_files();
    else if (event.keysym() == XK_F7) toggle_recent();
    else if (files_ && event.keysym() == XK_F11) toggle_saved();
    else if (files_ && !browsing_saved_ && event.modifiers().ctrl && event.keysym() == XK_s && !retry_revision_)
        update_saved();
    else if (browsing_saved_) {
        if (event.keysym() == XK_Escape) toggle_saved();
        else if (event.keysym() == XK_F10) launch(list_->selected());
        else if (event.keysym() == XK_Down) list_->move_selection(1);
        else if (event.keysym() == XK_Up) list_->move_selection(-1);
    }
    else if (files_ && (event.keysym() == XK_F1 || (event.modifiers().ctrl && event.keysym() == XK_space)))
        toggle_document(list_->selected());
    else if (files_ && event.keysym() == XK_F2) change_page(true);
    else if (files_ && event.keysym() == XK_F3) change_page(false);
    else if (files_ && event.keysym() == XK_F4) cycle_scope(true);
    else if (files_ && event.keysym() == XK_F5) toggle_locations();
    else if (files_ && event.keysym() == XK_F8) cycle_scope();
    else if (files_ && event.keysym() == XK_F9) cycle_kind();
    else if (files_ && event.keysym() == XK_F12) toggle_content();
    else if (recent_ && event.keysym() == XK_Delete) remove_recent(event.modifiers().ctrl);
    else if (event.keysym() == XK_F10 || event.keysym() == XK_Menu) toggle_actions();
    else if (event.keysym() == XK_Escape) { if (!back()) dismiss(); }
    else if (event.keysym() == XK_Left) back();
    else if (event.keysym() == XK_Down) list_->move_selection(1);
    else if (event.keysym() == XK_Up) list_->move_selection(-1);
}

LogoutWindow::LogoutWindow(WindowManager &wm) : Window({1, 1}, shell_text("Log out", "Wyloguj się")), wm_(wm),
    list_(std::make_shared<ListBox>()), wait_(std::make_shared<Button>()),
    cancel_(std::make_shared<Button>()), force_(std::make_shared<Button>()) {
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

static const char *logout_warning() {
    return shell_text("Forcing quit loses unsaved work.",
                      "Wymuszenie zamknięcia spowoduje utratę niezapisanych zmian.");
}

void LogoutWindow::present(Rect area, bool focus) {
    set_title(shell_text("Log out", "Wyloguj się"));
    wait_->set_text(shell_text("Wait", "Czekaj"));
    cancel_->set_text(shell_text("Cancel logout", "Anuluj wylogowanie"));
    force_->set_text(shell_text("Force quit all", "Wymuś zamknięcie"));
    std::vector<ListEntry> entries;
    list_revision_ = wm_.client_revision();
    roots_.clear();
    for (auto &entry : wm_.clients()) {
        if (entry->owner) continue;
        roots_.push_back(entry->client);
        std::string detail = entry->logout_request == CloseRequest::Unsupported
            ? shell_text("No close protocol", "Brak obsługi zamykania")
            : entry->logout_request == CloseRequest::Pending
                ? shell_text("Finish the dialog", "Dokończ w oknie dialogowym")
                : shell_text("Waiting for close", "Oczekiwanie na zamknięcie");
        entries.push_back({entry->title.empty() ? entry->app_id : entry->title, detail, {}});
    }
    list_->set_entries(std::move(entries), is_visible());
    int pad = ui_px(12);
    int desired = std::max({ui_px(450), button_row_width(pad, {wait_, cancel_, force_}),
                            text_width(logout_warning(), current_theme().caption_font()) + 2 * pad});
    resize({std::min(desired, area.width - 2 * pad), std::min(ui_px(277), area.height - 2 * pad)});
    update();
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
    list_->set_bounds({pad, ui_px(82), width() - 2 * pad, y - pad - ui_px(82)});
    int x = pad;
    for (auto &button : {wait_, cancel_, force_}) {
        button->set_bounds({x, y, w, row});
        x += w + pad;
    }
}

void LogoutWindow::on_paint(Painter &painter) {
    auto &theme = current_theme();
    painter.fill_rect({0, 0, width(), height()}, theme.surface());
    painter.draw_text({ui_px(12), ui_px(6), width() - ui_px(24), ui_px(26)}, shell_text("Apps still open", "Nadal otwarte aplikacje"),
                      theme.title_font(), theme.text_primary());
    painter.draw_text({ui_px(12), ui_px(32), width() - ui_px(24), ui_px(22)},
                      shell_text("Select an app to return.", "Wybierz aplikację, aby do niej wrócić."),
                      theme.caption_font(), theme.text_secondary());
    painter.draw_text({ui_px(12), ui_px(54), width() - ui_px(24), ui_px(22)},
                      logout_warning(), theme.caption_font(), theme.danger());
}

void LogoutWindow::on_key_down(KeyEvent &event) {
    if (event.keysym() == XK_Escape) on_cancel();
}

class SessionMenu::HistoryList final : public ListBox {
    SessionMenu &menu_;
public:
    explicit HistoryList(SessionMenu &menu) : menu_(menu) {}
    void on_paint(Painter &painter) override {
        ListBox::on_paint(painter);
        if (!menu_.browsing_) return;
        int line = ThemeManager::instance().control_height() + ui_px(4);
        auto preview = [&](size_t id, int row) {
            int y = (row - first_visible()) * line;
            if (y < 0 || y + line > height()) return;
            auto *image = menu_.clipboard_.image(id);
            if (!image) return;
            const auto &thumb = image->thumbnail;
            int x = width() - ui_px(16) - 12;
            painter.draw_bitmap({x - thumb.width()/2, y + (line - thumb.height())/2}, thumb);
        };
        if (menu_.viewing_image_) return preview(menu_.viewing_image_, 0);
        int row = menu_.first_history_entry_;
        for (auto id : menu_.visible_ids_) preview(id, row++);
    }
};

SessionMenu::SessionMenu(ClipboardManager &clipboard) : Window({200, 125}, shell_text("Session", "Sesja")),
    clipboard_(clipboard),
    filter_(std::make_shared<TextBox>()),
    choices_(std::make_shared<HistoryList>(*this)) {
    set_override_redirect(true);
    set_visible(false);
    filter_->set_visible(false);
    add_child(filter_);
    add_child(choices_);
    set_close_guard([this] { dismiss(); return false; });
    filter_->on_text_changed.connect([this](const std::string &) {
        if (!browsing_ || editing_pin_) return;
        refresh_history();
        choices_->set_selected(visible_ids_.empty() ? 0 : first_history_entry_);
    });
    filter_->on_return_pressed.connect([this](const std::string &) {
        if (editing_pin_) activate_history(1);
        else choices_->set_focus();
    });
    choices_->on_activated.connect([this](int index) {
        if (reviewing_files_) return activate_files(index);
        if (browsing_) return activate_history(index);
        if (index == files_row_ && on_read_files) {
            reviewing_files_ = checking_files_ = true;
            open(area_, right_x_);
            choices_->set_selected(0);
            return on_read_files();
        }
        if (save_row_ >= 0 && index >= save_row_ && index < save_row_ + (pending_.running ? 1 : 3)) {
            int offset = index - save_row_;
            SaveAction action;
            if (pending_.running) action = SaveAction::Cancel;
            else if (offset == 0) action = pending_.conflict ? SaveAction::Choose : SaveAction::Retry;
            else if (offset == 1) action = SaveAction::Choose;
            else if (!confirm_discard_) {
                confirm_discard_ = true;
                open(area_, right_x_);
                choices_->set_selected(save_row_);
                return;
            } else action = SaveAction::Discard;
            auto id = pending_.id;
            dismiss();
            if (on_save_action) on_save_action(id, action);
            return;
        }
        if (index > files_row_) {
            bool png = image_row_ >= 0 && index >= image_row_;
            int first = png ? image_row_ : document_row_;
            if (first < 0 || index - first > 2) return;
            auto action = index == first ? PublicationAction::Open :
                          index == first + 1 ? PublicationAction::Reveal : PublicationAction::CopyPath;
            dismiss();
            if (on_publication) on_publication(png ? image_ : document_, action);
            return;
        }
        if (index == 4) {
            confirm_discard_ = false;
            browsing_ = true;
            choices_->set_selected(0);
            refresh_history();
            if (filter_->is_visible()) filter_->set_focus();
            return;
        }
        dismiss();
        if (index == 0 && on_settings) on_settings();
        if (index == 1 && on_logout) on_logout(Action::Logout);
        if (index == 2 && on_logout) on_logout(Action::Restart);
        if (index == 3 && on_logout) on_logout(Action::PowerOff);
    });
}

void SessionMenu::document_status(PendingSave pending, Publication published) {
    pending_ = std::move(pending);
    confirm_discard_ = false;
    if (!published.file.path.empty()) (published.png ? image_ : document_) = std::move(published);
    if (is_visible()) open(area_, right_x_);
}

void SessionMenu::clear_publications() {
    document_ = image_ = {};
    document_status({}, {});
}

bool SessionMenu::back() {
    if (reviewing_files_) {
        reset_files();
        open(area_, right_x_);
        choices_->set_selected(files_row_);
        return true;
    }
    if (!browsing_) return false;
    if (viewing_image_) viewing_image_ = 0;
    else if (discard_pins_) discard_pins_ = false;
    else if (reviewing_pins_) reviewing_pins_ = false;
    else if (editing_pin_) {
        editing_pin_ = 0;
        filter_->set_text(std::move(saved_query_));
    } else if (confirm_clear_) confirm_clear_ = false;
    else if (managing_pins_) managing_pins_ = false;
    else if (removing_) removing_ = false;
    else if (combining_) {
        combining_ = false;
        clipboard_.reset_selection();
    } else reset_history_panel();
    open(area_, right_x_);
    choices_->set_selected(browsing_ ? 0 : 4);
    choices_->set_focus();
    return true;
}

void SessionMenu::reset_history_panel() {
    clipboard_.reset_selection();
    browsing_ = removing_ = combining_ = false;
    managing_pins_ = confirm_clear_ = reviewing_pins_ = discard_pins_ = false;
    editing_pin_ = 0;
    viewing_image_ = 0;
    saved_query_.clear();
    filter_->clear();
    filter_->set_visible(false);
    visible_ids_.clear();
    choices_->set_entries({});
}

size_t SessionMenu::focused_entry() const {
    int offset = choices_->selected() - first_history_entry_;
    return offset >= 0 && static_cast<size_t>(offset) < visible_ids_.size() ? visible_ids_[offset] : 0;
}

void SessionMenu::refresh_history() {
    if (!is_visible()) return;
    if (!browsing_) return open(area_, right_x_);
    if (!clipboard_.available()) return dismiss();
    if (clipboard_.history().empty()) removing_ = false;
    if (!editing_pin_ && clipboard_.history().empty() && clipboard_.pins().empty()) {
        filter_->clear();
        if (clipboard_.selection().empty()) combining_ = false;
        choices_->set_focus();
    }
    open(area_, right_x_);
}

void SessionMenu::edit_pin(size_t id) {
    auto *entry = clipboard_.find(id);
    if (!entry || clipboard_.pending_pins() || clipboard_.pin_state() == ClipboardManager::PinState::Busy) return;
    editing_pin_ = id;
    saved_query_ = filter_->text();
    filter_->set_text(entry->name);
    refresh_history();
    choices_->set_selected(1);
    filter_->set_focus();
}

void SessionMenu::save_image(size_t id) {
    if (pending_.id || !on_save_image || !clipboard_.image(id)) return;
    dismiss();
    on_save_image(id);
}

void SessionMenu::activate_history(int index) {
    using Action = ClipboardManager::PinAction;
    if (index < 0) return;
    if (index == 0) { back(); return; }
    if (viewing_image_) {
        auto id = viewing_image_;
        if (index == 1 && on_copy) {
            dismiss();
            return on_copy(id);
        }
        if (index == 2) return save_image(id);
        if (index == 3) clipboard_.remove(id);
        back();
        return;
    }
    if (reviewing_pins_) {
        auto *review = clipboard_.pin_review();
        if (discard_pins_ || index == 1) {
            if (index == 1 && clipboard_.edit_pins(discard_pins_ ? Action::Discard : Action::Retry)) {
                discard_pins_ = false;
                back();
                choices_->set_selected(5);
                return;
            }
        } else if (index == 2) {
            discard_pins_ = true;
            choices_->set_selected(0);
        } else if (review) {
            int offset = index - 3 - int(review->order_conflict);
            if (offset < 0) review->reorder(!review->local_order);
            else if (size_t(offset) < review->rows.size()) {
                auto &row = review->rows[offset];
                row.keep = !row.keep;
            }
        }
        return refresh_history();
    }
    if (confirm_clear_) {
        if (index == 1 && clipboard_.edit_pins(Action::Clear)) {
            managing_pins_ = false;
            back();
            choices_->set_selected(5);
        }
        else refresh_history();
        return;
    }
    if (editing_pin_) {
        bool submitted = false;
        if (index == 1) submitted = clipboard_.edit_pins(Action::Name, editing_pin_, filter_->text());
        if (index == 2) submitted = clipboard_.edit_pins(Action::Earlier, editing_pin_);
        if (index == 3) submitted = clipboard_.edit_pins(Action::Later, editing_pin_);
        if (index == 4) submitted = clipboard_.edit_pins(Action::DeletePin, editing_pin_);
        if (submitted) {
            managing_pins_ = false;
            back();
            choices_->set_selected(5);
        } else refresh_history();
        return;
    }
    if (index == 1) clipboard_.set_collecting(!clipboard_.collecting());
    else if (index == 2) clipboard_.clear_history();
    else if (index == 3 && !clipboard_.history().empty()) {
        managing_pins_ = false;
        removing_ = !removing_;
    } else if (index == retry_row_) clipboard_.retry_preference();
    else if (index == 4 && index < first_history_entry_) {
        removing_ = managing_pins_ = false;
        combining_ = !combining_;
        clipboard_.reset_selection();
    } else if (combining_ && index == 5) clipboard_.next_separator();
    else if (combining_ && index == 6) {
        if (clipboard_.compose() == ClipboardManager::Result::Ready && on_copy) {
            // The panel publishes synchronously; retain the IDs until it revalidates them.
            hide();
            on_copy(ClipboardManager::joined);
            return dismiss();
        }
    } else if (combining_ && index == 7) {
        std::string snapshot;
        if (!pending_.id && on_save_document && clipboard_.compose(&snapshot) == ClipboardManager::Result::Ready) {
            dismiss();
            return on_save_document(std::move(snapshot));
        }
    } else if (combining_ && index == 8) clipboard_.reset_selection();
    else if (!combining_ && index == 5) {
        removing_ = false;
        if (clipboard_.pending_pins()) {
            if (clipboard_.pin_state() == ClipboardManager::PinState::Busy) return;
            managing_pins_ = false;
            reviewing_pins_ = true;
            choices_->set_selected(0);
            choices_->set_focus();
        } else managing_pins_ = !managing_pins_;
    } else if (managing_pins_ && index == 6) clipboard_.edit_pins(Action::Reload);
    else if (managing_pins_ && index == 7 && index < first_history_entry_ && !clipboard_.pins().empty() &&
             clipboard_.pin_state() != ClipboardManager::PinState::Busy) {
        confirm_clear_ = true;
        choices_->set_selected(0);
    } else if (index >= first_history_entry_) {
        const auto entry = focused_entry();
        if (!entry) return;
        if (managing_pins_) return edit_pin(entry);
        if (removing_) clipboard_.remove(entry);
        else if (combining_) clipboard_.toggle(entry);
        else if (clipboard_.image(entry)) {
            viewing_image_ = entry;
            refresh_history();
            choices_->set_selected(1);
            return;
        }
        else {
            dismiss();
            if (on_copy) on_copy(entry);
            return;
        }
    }
    refresh_history();
}

static std::string clipboard_preview(const std::string &text) {
    std::string preview;
    size_t pos = 0;
    while (pos < text.size() && preview.size() < 120) {
        size_t start = pos;
        auto cp = StringUtils::decode_utf8(text, pos);
        if (cp == '\n') preview += " ↵ ";
        else if (cp < 32 || (cp >= 127 && cp <= 159) || cp == 0x2028 || cp == 0x2029) preview += ' ';
        else preview.append(text, start, pos - start);
    }
    if (pos < text.size()) preview += "…";
    return preview;
}

CollectionWindow::CollectionWindow() : Window({1, 1}, shell_text("Collection reports", "Raporty kolekcji")) {
    set_visible(false);
    set_override_redirect(true);
    add_child(list_);
    add_child(path_);
    for (auto b : {&previous_, &next_, &refresh_, &filter_, &forget_, &close_, &mode_, &mark_, &app_, &preview_, &retry_}) {
        *b = std::make_shared<Button>();
        add_child(*b);
    }
    set_close_guard([this] { on_dismiss(); return false; });
    close_->on_click.connect([this] { on_dismiss(); });
    previous_->on_click.connect([this] { navigate(-1); });
    next_->on_click.connect([this] { navigate(1); });
    refresh_->on_click.connect([this] { navigate(0); });
    filter_->on_click.connect([this] {
        failures_only_ = !failures_only_;
        render(false);
        list_->set_focus();
    });
    forget_->on_click.connect([this] {
        if (forgetting_) return submit(Action::Forget);
        invalidate();
        forgetting_ = true;
        status_ = shell_text("Remove this report, including pending items?", "Usunąć raport razem z oczekującymi wpisami?");
        render();
    });
    mode_->on_click.connect([this] {
        model_.change = model_.change == Change::Original ? Change::File :
                        model_.change == Change::File ? Change::Project : Change::Original;
        path_->set_text({});
        invalidate();
        if (model_.change != Change::Original) path_->set_focus();
    });
    path_->on_text_changed.connect([this](const std::string &) { if (!busy_) invalidate(); });
    path_->on_return_pressed.connect([this](const std::string &) { submit(Action::Preview); });
    list_->on_activated.connect([this](int i) { toggle(i); });
    mark_->on_click.connect([this] { toggle(list_->selected()); });
    preview_->on_click.connect([this] { submit(Action::Preview); });
    app_->on_click.connect([this] {
        auto &choices = model_.choices;
        auto it = std::find_if(choices.begin(), choices.end(), [&](const auto &a) { return a.first == model_.app; });
        if (it == choices.end()) it = choices.begin(); else ++it;
        model_.app = it == choices.end() ? "" : it->first;
        render();
    });
    retry_->set_style(ButtonStyle::Primary);
    retry_->on_click.connect([this] { submit(Action::Apply); });
}

void CollectionWindow::present(Rect area) {
    resize({std::min(area.width, ui_px(790)), std::min(area.height, ui_px(530))});
    set_position({area.x + (area.width - width()) / 2, area.y + (area.height - height()) / 2});
    render();
    show();
    list_->set_focus();
    focus_popup(*this);
}

void CollectionWindow::navigate(int step) {
    if (busy_) return;
    Model next;
    auto &names = model_.names;
    auto i = std::find(names.begin(), names.end(), model_.name) - names.begin() + step;
    if (i >= 0 && size_t(i) < names.size()) next.name = names[i];
    on_submit(std::move(next));
}

void CollectionWindow::toggle(int i) {
    if (busy_ || i < 0 || size_t(i) >= visible_.size()) return;
    auto &row = model_.rows[visible_[i]];
    if (!row.selectable()) return;
    row.selected = !row.selected;
    invalidate();
    list_->set_focus();
}

void CollectionWindow::invalidate() {
    model_.preview = forgetting_ = false;
    for (auto &row : model_.rows) row.position.result = {};
    model_.app.clear();
    model_.choices.clear();
    model_.action = Action::Load;
    status_ = shell_text("Mark failures, choose a location and preview before retrying.",
                         "Zaznacz błędy, wybierz lokalizację i sprawdź podgląd przed ponowieniem.");
    render();
}

void CollectionWindow::submit(Action action) {
    if (busy_ || !model_.valid || (action == Action::Apply && !model_.preview) ||
        (action == Action::Preview && !preview_->is_enabled())) return;
    model_.target = path_->text();
    model_.action = action;
    on_submit(model_);
}

void CollectionWindow::busy() {
    busy_ = true;
    status_ = shell_text("Checking collection…", "Sprawdzanie kolekcji…");
    render();
}

void CollectionWindow::receive(Model model, bool failed) {
    model_ = std::move(model);
    forgetting_ = false;
    if (model_.action == Action::Load) {
        failures_only_ = false;
        path_->set_text({});
    }
    busy_ = false;
    if (!model_.valid) {
        model_.rows.clear();
        model_.preview = false;
        status_ = shell_text("Report busy, changed or unavailable. Refresh before retrying.",
                             "Raport zajęty, zmieniony lub niedostępny. Odśwież przed ponowieniem.");
    } else if (model_.rows.empty()) status_ = shell_text("No saved reports", "Brak zapisanych raportów");
    else if (failed) status_ = shell_text("Dispatch incomplete. Check each result below.", "Nie ukończono otwierania. Sprawdź wyniki poniżej.");
    else if (model_.action == Action::Preview) status_ = model_.preview ?
        shell_text("Check the targets. Retry approves only marked rows.", "Sprawdź cele. Ponowienie zatwierdzi tylko zaznaczone wpisy.") :
        shell_text("Fix or unmark blocked rows and preview again.", "Popraw lub odznacz zablokowane wpisy i ponów podgląd.");
    else status_ = shell_text("Select a failure and press Mark or Enter. Opened items are read-only.",
                              "Wybierz błąd i naciśnij Zaznacz lub Enter. Otwarte pliki są tylko do odczytu.");
    render(model_.action == Action::Preview);
}

static const char *collection_reason(const Collection::OpenCollectionReport::Item &item) {
    using R = Collection::OpenCollectionReport;
    if (item.uncertain || item.reason == R::Unknown) return shell_text("Delivery uncertain", "Niepewny wynik");
    switch (item.reason) {
    case R::Delivered: return shell_text("Opened", "Otwarto");
    case R::Missing: return shell_text("Missing", "Brak pliku");
    case R::Recognition: return shell_text("Unsupported or unreadable", "Nieobsługiwany lub nieczytelny");
    case R::Denied: return shell_text("Access denied", "Brak dostępu");
    case R::Changed: return shell_text("Changed", "Zmieniono plik");
    case R::BaseChanged: return shell_text("Project unavailable", "Projekt niedostępny");
    case R::NoApp: return shell_text("No usable app", "Brak zgodnej aplikacji");
    case R::DisplayError: return shell_text("Display unavailable", "Ekran niedostępny");
    case R::LaunchFailed: return shell_text("Launch failed", "Błąd uruchomienia");
    case R::Encoding: return shell_text("Incompatible encoding", "Niezgodne kodowanie");
    case R::EncodingConflict: return shell_text("Conflicting encodings", "Sprzeczne kodowania");
    case R::Skipped: case R::Duplicate: case R::Cancel: return shell_text("Skipped", "Pominięto");
    default: return shell_text("Pending", "Oczekuje");
    }
}

void CollectionWindow::render(bool preserve) {
    std::vector<ListEntry> entries;
    size_t selected = 0;
    auto app = std::find_if(model_.choices.begin(), model_.choices.end(), [&](const auto &a) { return a.first == model_.app; });
    visible_.clear();
    for (size_t i = 0; i < model_.rows.size(); ++i) {
        auto &row = model_.rows[i];
        if (failures_only_ && Model::Report::historical(row.item)) continue;
        visible_.push_back(i);
        selected += row.selected;
        const auto &path = row.item.path;
        std::string title = !row.selectable() ? "" : row.selected ? "[✓] " : "[ ] ";
        title += clipboard_preview(path.substr(path.rfind('/') + 1)) + " · " + collection_reason(row.item);
        if (row.item.position.line) title += "  +" + std::to_string(row.item.position.line) + ":" +
            std::to_string(row.item.position.column) + " " + row.position.label();
        std::string detail = row.suggestion.empty() ? shell_text("No suggestion", "Brak propozycji") : row.suggestion;
        if (row.selected && model_.action == Action::Preview) {
            if (app != model_.choices.end()) detail = app->second;
            if (!row.problem.empty()) detail = row.problem;
            else if (row.changed) detail = std::string(shell_text("Changed target · ", "Zmieniony cel · ")) + detail;
            if (!row.position.result.context.empty()) detail += " · " + row.position.result.context;
            detail += " → " + Collection::OpenCollectionReport::escaped(row.candidate.path);
        } else detail += " · " + Collection::OpenCollectionReport::escaped(path);
        entries.push_back({title, detail, ":file"});
    }
    list_->set_entries(std::move(entries), preserve);
    auto &names = model_.names;
    auto it = std::find(names.begin(), names.end(), model_.name);
    previous_->set_text(shell_text("‹ Newer", "‹ Nowszy"));
    next_->set_text(shell_text("Older ›", "Starszy ›"));
    previous_->set_enabled(!busy_ && it != names.begin());
    next_->set_enabled(!busy_ && it != names.end() && it + 1 != names.end());
    refresh_->set_text(shell_text("Refresh", "Odśwież"));
    refresh_->set_enabled(!busy_);
    filter_->set_text(failures_only_ ? shell_text("All results", "Wszystkie") : shell_text("Failures", "Błędy"));
    filter_->set_enabled(!busy_ && model_.valid && model_.pending);
    forget_->set_text(forgetting_ ? shell_text("Confirm delete", "Potwierdź usunięcie") : shell_text("Delete report", "Usuń raport"));
    close_->set_text(shell_text("Close", "Zamknij"));
    bool ready = !busy_ && model_.valid && !model_.rows.empty();
    for (auto b : {forget_, mark_, mode_}) b->set_enabled(ready);
    mode_->set_enabled(ready && !model_.encoded);
    mark_->set_text(shell_text("Mark / unmark", "Zaznacz / odznacz"));
    mode_->set_text(model_.change == Change::Original ? shell_text("Original ▸", "Oryginał ▸") :
                    model_.change == Change::File ? shell_text("File ▸", "Plik ▸") : shell_text("Project ▸", "Projekt ▸"));
    path_->set_enabled(ready && model_.change != Change::Original);
    path_->set_placeholder(model_.change == Change::Original ? shell_text("Click Original to change location", "Kliknij Oryginał, aby zmienić lokalizację") :
        model_.change == Change::File ? shell_text("Absolute file path (mark one)", "Pełna ścieżka pliku (zaznacz jeden)") :
                                         shell_text("New project folder", "Nowy katalog projektu"));
    preview_->set_text(shell_text("Preview", "Podgląd"));
    preview_->set_enabled(ready && selected && (model_.change != Change::File || selected == 1) &&
                          (model_.change == Change::Original || (!path_->text().empty() && path_->text().front() == '/')));
    app_->set_text(app == model_.choices.end() ? shell_text("Default apps ▸", "Domyślne aplikacje ▸") : app->second + " ▸");
    app_->set_enabled(ready && model_.preview && !model_.choices.empty());
    retry_->set_text(shell_text("Approve & retry: ", "Zatwierdź i ponów: ") + std::to_string(selected));
    retry_->set_enabled(ready && model_.preview && selected);
    update();
}

void CollectionWindow::on_resize(ResizeEvent &event) {
    Window::on_resize(event);
    int gap = ui_px(8), h = ThemeManager::instance().control_height(), full = width() - gap * 2;
    int x = gap, y = ui_px(40), w = (full - 5 * gap) / 6;
    for (auto b : {previous_, next_, refresh_, filter_, forget_, close_}) {
        b->set_bounds({x, y, w, h});
        x += w + gap;
    }
    y += h + gap;
    int bottom = height() - 2 * (gap + h);
    list_->set_bounds({gap, y, full, std::max(1, bottom - y - ui_px(36))});
    mode_->set_bounds({gap, bottom, w, h});
    path_->set_bounds({2 * gap + w, bottom, full - w - gap, h});
    x = gap;
    w = (full - 3 * gap) / 4;
    for (auto b : {mark_, preview_, app_, retry_}) {
        b->set_bounds({x, bottom + gap + h, w, h});
        x += w + gap;
    }
}

void CollectionWindow::on_paint(Painter &p) {
    auto &theme = current_theme();
    p.fill_rect({0, 0, width(), height()}, theme.surface());
    auto &names = model_.names;
    auto it = std::find(names.begin(), names.end(), model_.name);
    std::string title = shell_text("Collection reports", "Raporty kolekcji");
    if (it != names.end()) title += "  " + std::to_string(it - names.begin() + 1) + "/" + std::to_string(names.size()) + " · " + clipboard_preview(model_.base);
    p.draw_text({ui_px(10), 0, width() - ui_px(20), ui_px(40)}, title, theme.title_font(), theme.text_primary());
    p.draw_text({ui_px(10), mode_->bounds().y - ui_px(34), width() - ui_px(20), ui_px(32)}, status_, theme.default_font(), theme.text_secondary());
}

void CollectionWindow::on_key_down(KeyEvent &event) {
    if (event.keysym() == XK_Escape) on_dismiss();
    else if (event.keysym() == XK_space && list_->is_focused()) toggle(list_->selected());
    else return;
    event.accept();
}

void SessionMenu::reset_files() {
    reviewing_files_ = checking_files_ = false;
    files_ = {};
    files_error_.clear();
    if (on_cancel_files) on_cancel_files();
}

void SessionMenu::preview_files(ClipboardFiles files) {
    checking_files_ = false;
    files_ = std::move(files);
    open(area_, right_x_);
    choices_->set_selected(0);
}

void SessionMenu::files_error(const char *message) {
    files_error_ = message;
    preview_files({});
}

void SessionMenu::activate_files(int index) {
    if (!index) { back(); return; }
    if (checking_files_ || index < 1) return;
    if (index == 1) {
        if (!on_confirm_files || (files_.sources.empty() && files_.ready.empty()) ||
            (!files_.ready.empty() && std::none_of(files_.ready.begin(), files_.ready.end(),
                                              [](const auto &item) { return item.selected; }))) return;
        checking_files_ = true;
        auto selection = std::exchange(files_, {});
        open(area_, right_x_);
        choices_->set_selected(0);
        return on_confirm_files(std::move(selection));
    }
    if (size_t(index - 2) >= files_.ready.size()) return;
    auto &item = files_.ready[index - 2];
    item.selected = !item.selected;
    open(area_, right_x_);
}

void SessionMenu::append_files(std::vector<ListEntry> &rows) const {
    rows.push_back({shell_text("‹ Back", "‹ Wstecz"), shell_text("Clipboard files", "Pliki ze schowka"), {}});
    if (checking_files_ || !files_error_.empty()) {
        rows.push_back({checking_files_ ? shell_text("Checking files…", "Sprawdzanie plików…") : files_error_, {}, {}});
        return;
    }
    auto selected = std::count_if(files_.ready.begin(), files_.ready.end(), [](const auto &item) { return item.selected; });
    size_t skipped = files_.skipped.size() + files_.duplicates;
    std::string detail = files_.cut ? shell_text("Cut · open only", "Wycięte · bez przenoszenia")
                                    : shell_text("Default apps", "Domyślne aplikacje");
    if (skipped) detail += std::string(shell_text(" · Skipped: ", " · Pominięto: ")) + std::to_string(skipped);
    rows.push_back({files_.ready.empty() && !files_.sources.empty() ? shell_text("Review failures", "Pokaż niepowodzenia") :
                    std::string(shell_text("Open selected: ", "Otwórz zaznaczone: ")) + std::to_string(selected), detail, {}});
    auto label = [](const std::string &path) { return clipboard_preview(path.substr(path.rfind('/') + 1)); };
    for (const auto &item : files_.ready)
        rows.push_back({(item.selected ? "[✓] " : "[ ] ") + label(item.file.path),
                        item.mime + " · " + clipboard_preview(item.file.path), {}});
    if (!skipped) return;
    rows.push_back({shell_text("Skipped", "Pominięte"), std::to_string(skipped), {}});
    if (files_.duplicates) rows.push_back({shell_text("Duplicates", "Duplikaty"), std::to_string(files_.duplicates), {}});
    for (const auto &[path, issue] : files_.skipped) {
        auto reason = issue == ClipboardFiles::Issue::Changed ? shell_text("Changed", "Zmieniono") :
                      issue == ClipboardFiles::Issue::Missing ? shell_text("Missing", "Brak pliku") :
                      issue == ClipboardFiles::Issue::Denied ? shell_text("Access denied", "Brak dostępu") :
                      issue == ClipboardFiles::Issue::Unsupported ? shell_text("Unsupported", "Nieobsługiwany typ") :
                      issue == ClipboardFiles::Issue::InvalidUri ? shell_text("Invalid local URI", "Nieprawidłowy lokalny URI") :
                      shell_text("Unavailable", "Niedostępny");
        rows.push_back({issue == ClipboardFiles::Issue::InvalidUri ? clipboard_preview(path) : label(path),
                        std::string(reason) + " · " + clipboard_preview(path), {}});
    }
}

void SessionMenu::open(Rect area, int right_x) {
    area_ = area;
    right_x_ = right_x;
    set_title(shell_text("Session", "Sesja"));
    const char *settings = shell_text("Settings", "Ustawienia");
    const char *logout = shell_text("Log out", "Wyloguj się");
    const char *restart = shell_text("Restart…", "Uruchom ponownie…");
    const char *off = shell_text("Power off…", "Wyłącz…");
    const char *history = shell_text("Clipboard history", "Historia schowka");
    const char *files = shell_text("Open files from clipboard…", "Otwórz pliki ze schowka…");
    const char *status = clipboard_.collecting() ? shell_text("Collecting", "Zbieranie włączone")
                                                 : shell_text("Paused", "Zbieranie wstrzymane");
    const char *detail = "";
    const char *retry = nullptr;
    switch (clipboard_.preference()) {
    case ClipboardManager::Preference::Ready: break;
    case ClipboardManager::Preference::Saving:
        detail = shell_text("Saving preference…", "Zapisywanie ustawienia…");
        break;
    case ClipboardManager::Preference::ReadError:
        detail = shell_text("Could not load preference", "Nie udało się odczytać ustawienia");
        retry = shell_text("Save paused state", "Zapisz wyłączenie historii");
        break;
    case ClipboardManager::Preference::SaveError:
        detail = shell_text("Save failed", "Błąd zapisu");
        retry = shell_text("Retry saving", "Ponów zapis");
        break;
    case ClipboardManager::Preference::Indeterminate:
        detail = shell_text("Save unconfirmed", "Zapis niepotwierdzony");
        retry = shell_text("Verify and retry saving", "Sprawdź i ponów zapis");
        break;
    case ClipboardManager::Preference::PublishedUnsynced:
        detail = shell_text("Sync failed", "Błąd synchronizacji");
        retry = shell_text("Retry synchronization", "Ponów synchronizację");
        break;
    }
    std::vector<ListEntry> rows;
    const size_t focused = focused_entry();
    const int old_row = choices_->selected();
    const int old_retry = retry_row_;
    retry_row_ = -1;
    visible_ids_.clear();
    const auto &pins = clipboard_.pins();
    if (viewing_image_ && !clipboard_.image(viewing_image_)) viewing_image_ = 0;
    const bool has_entries = !clipboard_.history().empty() || !pins.empty();
    filter_->set_visible(browsing_ && !viewing_image_ && !confirm_clear_ && !reviewing_pins_ && (editing_pin_ || has_entries));
    using PinState = ClipboardManager::PinState;
    const char *pin_detail = "";
    switch (clipboard_.pin_state()) {
    case PinState::Ready: break;
    case PinState::Busy: pin_detail = shell_text("Updating pins…", "Aktualizowanie przypięć…"); break;
    case PinState::Invalid: pin_detail = shell_text("Check name or expired entry", "Sprawdź nazwę lub wygasły wpis"); break;
    case PinState::Full: pin_detail = shell_text("Limit: 32 pins, 1 MiB", "Limit: 32 wpisy, 1 MiB"); break;
    case PinState::Failed: pin_detail = shell_text("Pin storage error", "Błąd magazynu przypięć"); break;
    case PinState::Conflict: pin_detail = shell_text("Profile changed", "Profil zmieniony"); break;
    case PinState::Unsynced: pin_detail = shell_text("Sync failed", "Błąd synchronizacji"); break;
    }
    if (reviewing_files_) append_files(rows);
    else if (viewing_image_) {
        rows.push_back({shell_text("‹ Back", "‹ Wstecz"), {}, {}});
        rows.push_back({shell_text("Copy image", "Kopiuj obraz"), "image/png", {}});
        rows.push_back({pending_.id ? shell_text("Pending save in Session", "Oczekujący zapis w menu Sesja") :
            shell_text("Save PNG…", "Zapisz PNG…"), "Ctrl+S", {}});
        rows.push_back({shell_text("Remove from history", "Usuń z historii"), {}, {}});
        first_history_entry_ = rows.size();
    } else if (discard_pins_) {
        rows.push_back({shell_text("‹ Cancel", "‹ Anuluj"), {}, {}});
        rows.push_back({shell_text("Discard my changes and reload pins", "Porzuć moje zmiany i odczytaj przypięcia"), {}, {}});
        first_history_entry_ = rows.size();
    } else if (reviewing_pins_) {
        auto *review = clipboard_.pin_review();
        rows.push_back({shell_text("‹ Cancel — keep draft", "‹ Anuluj — zachowaj szkic"), pin_detail, {}});
        size_t count = 0, bytes = 0;
        if (review) for (const auto &row : review->rows) if (row.keep) {
            ++count;
            bytes += row.entry.text.size();
        }
        bool full = count > ClipboardPins::max_count || bytes > ClipboardPins::max_bytes;
        rows.push_back({review ? shell_text("Save checked pins", "Zapisz zaznaczone przypięcia") :
                                 shell_text("Retry saving draft", "Ponów zapis szkicu"),
                        !review ? "" : full ? shell_text("Limit: 32 pins, 1 MiB", "Limit: 32 wpisy, 1 MiB") :
                        std::to_string(count) + " · " + std::to_string(bytes) + " B", {}});
        rows.push_back({shell_text("Discard draft…", "Porzuć szkic…"), {}, {}});
        if (review && review->order_conflict)
            rows.push_back({shell_text("Switch order", "Zmień kolejność"), review->local_order ?
                shell_text("Local", "Lokalna") : shell_text("Disk", "Z dysku"), {}});
        if (review) for (const auto &row : review->rows) {
            using Origin = ClipboardPinMerge::Origin;
            std::string label = row.keep ? "[x] " : "[ ] ";
            switch (row.origin) {
            case Origin::Shared: break;
            case Origin::Local: label += shell_text("Mine: ", "Moje: "); break;
            case Origin::Disk: label += shell_text("Disk: ", "Dysk: "); break;
            case Origin::DeletedHere: label += shell_text("Deleted here: ", "Usunięto tu: "); break;
            case Origin::DeletedElsewhere: label += shell_text("Deleted on disk: ", "Usunięto na dysku: "); break;
            }
            rows.push_back({label + clipboard_preview(row.entry.name), clipboard_preview(row.entry.text), {}});
        }
        first_history_entry_ = rows.size();
    } else if (confirm_clear_) {
        rows.push_back({shell_text("‹ Cancel", "‹ Anuluj"), {}, {}});
        rows.push_back({shell_text("Permanently delete all pins", "Trwale usuń wszystkie przypięcia"), pin_detail, {}});
        first_history_entry_ = rows.size();
    } else if (editing_pin_) {
        filter_->set_placeholder(shell_text("Name (up to 96 UTF-8 bytes)", "Nazwa (do 96 bajtów UTF-8)"));
        auto *entry = clipboard_.find(editing_pin_);
        bool pinned = entry && !entry->name.empty();
        rows.push_back({shell_text("‹ Cancel", "‹ Anuluj"), entry ? clipboard_preview(entry->text) : "", {}});
        rows.push_back({pinned ? shell_text("Rename", "Zmień nazwę") : shell_text("Save pin", "Zapisz przypięcie"),
                        entry ? pin_detail : shell_text("Entry expired", "Wpis wygasł"), {}});
        if (pinned) {
            rows.push_back({shell_text("Move up", "Przesuń wyżej"), {}, {}});
            rows.push_back({shell_text("Move down", "Przesuń niżej"), {}, {}});
            rows.push_back({shell_text("Delete pin", "Usuń przypięcie"), {}, {}});
        }
        first_history_entry_ = rows.size();
    } else if (browsing_) {
        filter_->set_placeholder(shell_text("Search clipboard (Ctrl+F)", "Szukaj w schowku (Ctrl+F)"));
        rows.push_back({shell_text("‹ Back", "‹ Wstecz"), {}, {}});
        std::string toggle = std::string(status) + (clipboard_.collecting() ? shell_text(" — Pause", " — Wstrzymaj")
                                                                           : shell_text(" — Resume", " — Wznów"));
        rows.push_back({toggle, detail, {}});
        rows.push_back({shell_text("Clear history", "Wyczyść historię"), {}, {}});
        const auto &entries = clipboard_.history();
        if (entries.empty()) rows.push_back({shell_text("History is empty", "Historia jest pusta"), {}, {}});
        else rows.push_back({removing_ ? shell_text("Done removing", "Zakończ usuwanie")
                                      : shell_text("Remove an entry…", "Usuń wpis…"), {}, {}});
        const auto &selection = clipboard_.selection();
        rows.push_back({combining_ ? shell_text("Cancel combining", "Anuluj łączenie")
                                      : shell_text("Combine entries…", "Połącz wpisy…"),
                            combining_ ? shell_text("Select in order · ← / → to reorder", "Wybieraj kolejno · ← / → zmieniają kolejność") : "", {}});
        if (combining_) {
            using Separator = ClipboardManager::Separator;
            const char *label = "";
            switch (clipboard_.separator()) {
            case Separator::Line: label = shell_text("new line", "nowy wiersz"); break;
            case Separator::Space: label = shell_text("space", "spacja"); break;
            case Separator::Comma: label = shell_text("comma and space", "przecinek i spacja"); break;
            case Separator::Empty: label = shell_text("none", "brak"); break;
            }
            rows.push_back({std::string(shell_text("Change separator: ", "Zmień separator: ")) + label, {}, {}});
            std::string text, title, preview;
            switch (clipboard_.compose(&text)) {
            case ClipboardManager::Result::Empty:
                title = shell_text("Select entries below", "Zaznacz wpisy poniżej"); break;
            case ClipboardManager::Result::Missing:
                title = shell_text("Entry expired — reset selection", "Wpis zniknął — wyzeruj wybór"); break;
            case ClipboardManager::Result::TooLarge:
                title = shell_text("Over 256 KiB — select less", "Przekroczono 256 KiB — wybierz mniej"); break;
            case ClipboardManager::Result::Ready:
                title = shell_text("Copy combined text", "Kopiuj połączony tekst");
                preview = clipboard_preview(text);
                break;
            }
            rows.push_back({title, preview, {}});
            rows.push_back({pending_.id ? shell_text("Pending save in Session", "Oczekujący zapis w menu Sesja")
                                             : shell_text("Save as document…", "Zapisz jako dokument…"),
                            text.empty() ? title : std::to_string(text.size()) + " B · UTF-8", {}});
            rows.push_back({std::string(shell_text("Reset selection", "Wyzeruj wybór")) + " (" +
                            std::to_string(selection.size()) + ")", {}, {}});
        }
        if (!combining_) {
            rows.push_back({clipboard_.pending_pins() ? shell_text("Review pin changes…", "Przejrzyj zmiany przypięć…") :
                            managing_pins_ ? shell_text("Done managing pins", "Zakończ zarządzanie przypięciami")
                                            : shell_text("Pin or edit…", "Przypnij lub edytuj…"), pin_detail, {}});
            if (managing_pins_ && !clipboard_.pending_pins()) {
                rows.push_back({shell_text("Reload pins", "Odśwież przypięcia"), {}, {}});
                if (!pins.empty()) rows.push_back({shell_text("Clear pins…", "Wyczyść przypięcia…"), {}, {}});
            }
        }
        if (retry) {
            retry_row_ = static_cast<int>(rows.size());
            rows.push_back({retry, detail, {}});
        }
        first_history_entry_ = static_cast<int>(rows.size());
        const auto key = search_key(filter_->text());
        auto append = [&](const ClipboardManager::Entry &entry) {
            bool pinned = !entry.name.empty();
            if (pinned && removing_) return;
            if (!key.empty() && search_key(entry.name).find(key) == key.npos &&
                search_key(entry.text).find(key) == key.npos) return;
            visible_ids_.push_back(entry.id);
            std::string action;
            if (managing_pins_) action = pinned ? shell_text("Edit: ", "Edytuj: ") : shell_text("Pin: ", "Przypnij: ");
            else if (removing_) action = shell_text("Remove: ", "Usuń: ");
            else if (!combining_) action = shell_text("Copy: ", "Kopiuj: ");
            else {
                auto pos = std::find(selection.begin(), selection.end(), entry.id);
                action = pos == selection.end() ? "[ ] " : "[" + std::to_string(pos - selection.begin() + 1) + "] ";
            }
            if (pinned) rows.push_back({action + "★ " + clipboard_preview(entry.name), clipboard_preview(entry.text), {}});
            else rows.push_back({action + clipboard_preview(entry.text), {}, {}});
        };
        for (const auto &entry : pins) append(entry);
        for (const auto &entry : entries) {
            if (!entry.image) {
                append(entry);
                continue;
            }
            if (managing_pins_ || (combining_ && !removing_)) continue;
            auto &image = *entry.image;
            auto label = std::string(shell_text("PNG image", "Obraz PNG")) + " · " + std::to_string(image.width) +
                         " × " + std::to_string(image.height) + " · " + std::to_string(image.png.size()) + " B";
            if (!key.empty() && search_key(label).find(key) == key.npos) continue;
            visible_ids_.push_back(entry.id);
            if (removing_) rows.push_back({shell_text("Remove: ", "Usuń: ") + label, {}, {}});
            else rows.push_back({label, shell_text("Copy or save… · Ctrl+S", "Kopiuj lub zapisz… · Ctrl+S"), {}});
        }
        if (visible_ids_.empty() && has_entries)
            rows.push_back({shell_text("No matches", "Brak wyników"), {}, {}});
    } else {
        rows = {{settings, {}, "szpontsettings"}, {logout, {}, {}}, {restart, {}, {}}, {off, {}, {}}};
        if (clipboard_.available()) rows.push_back({history, *detail ? detail : status, {}});
        files_row_ = static_cast<int>(rows.size());
        rows.push_back({files, {}, {}});
        auto append = [&](const Publication &result) -> int {
            if (result.file.path.empty()) return -1;
            int first = static_cast<int>(rows.size());
            std::string detail = result.unsynced ? shell_text("Sync unconfirmed · ", "Niepotwierdzona synchronizacja · ") : "";
            detail += clipboard_preview(result.file.path);
            rows.push_back({result.png ? shell_text("Open PNG in SzpontView", "Otwórz PNG w SzpontView") :
                                         shell_text("Open in SzpontEdit", "Otwórz w SzpontEdit"), detail, {}});
            rows.push_back({result.png ? shell_text("Show PNG in Szponter", "Pokaż PNG w Szponterze") :
                                         shell_text("Show document in Szponter", "Pokaż dokument w Szponterze"), {}, {}});
            rows.push_back({result.png ? shell_text("Copy PNG path", "Kopiuj ścieżkę PNG") :
                                         shell_text("Copy document path", "Kopiuj ścieżkę dokumentu"), {}, {}});
            return first;
        };
        save_row_ = pending_.id ? static_cast<int>(rows.size()) : -1;
        if (pending_.running) {
            rows.push_back({shell_text("Stop save and keep copy", "Przerwij zapis i zachowaj kopię"), clipboard_preview(pending_.detail), {}});
        } else if (pending_.id) {
            rows.push_back({pending_.unsynced ? shell_text("Retry synchronization only", "Ponów tylko synchronizację") :
                            pending_.conflict ? shell_text("Confirm destination again…", "Potwierdź cel ponownie…") :
                            shell_text("Retry clipboard save", "Ponów zapis schowka"), clipboard_preview(pending_.detail), {}});
            rows.push_back({shell_text("Choose another destination…", "Wybierz inny cel…"), {}, {}});
            rows.push_back({confirm_discard_ ? shell_text("Confirm: discard pending copy", "Potwierdź: odrzuć oczekującą kopię") :
                            shell_text("Discard pending copy…", "Odrzuć oczekującą kopię…"), {}, {}});
        }
        document_row_ = append(document_);
        image_row_ = append(image_);
    }
    int count = std::min(12, static_cast<int>(rows.size()));
    choices_->set_entries(std::move(rows), is_visible());
    if (browsing_) {
        auto it = std::find(visible_ids_.begin(), visible_ids_.end(), focused);
        int row = 0;
        if (it != visible_ids_.end()) row = first_history_entry_ + (it - visible_ids_.begin());
        else if (!focused && old_row >= 0 && old_row < first_history_entry_ &&
                 old_row != old_retry && old_row != retry_row_) row = old_row;
        choices_->set_selected(row);
    }
    auto font = current_theme().default_font();
    int labels = std::max({text_width(files, font), text_width(settings, font), text_width(logout, font),
                           text_width(restart, font), text_width(off, font), text_width(history, font)});
    bool wide = browsing_ || pending_.id || document_row_ >= 0 || image_row_ >= 0;
    int w = std::min(std::max(ui_px(reviewing_files_ ? 700 : wide ? 510 : 213), labels + ui_px(88)), area.width - ui_px(24));
    if (filter_->is_visible()) ++count;
    int h = std::min(area.height - ui_px(10), count * (ThemeManager::instance().control_height() + ui_px(4)) + ui_px(16));
    if (w <= 0 || h <= 0) return;
    resize({w, h});
    layout_history();
    int rx = right_x >= 0 ? right_x : (area.right() - ui_px(12));
    int x = std::clamp(rx - w, area.x + ui_px(12), area.right() - w - ui_px(12));
    int y = std::max(area.y + ui_px(8), area.bottom() - h - ui_px(2));
    set_position({x, y});
    shape_popup_window(*this, current_theme().corner_radius_card());
    if (is_visible()) {
        update();
        return;
    }
    choices_->set_selected(0);
    show();
    choices_->set_focus();
    focus_popup(*this);
}

void SessionMenu::dismiss() {
    confirm_discard_ = false;
    if (is_visible()) hide();
    if (reviewing_files_) reset_files();
    if (browsing_) reset_history_panel();
}

void SessionMenu::on_resize(ResizeEvent &event) {
    Window::on_resize(event);
    layout_history();
}

void SessionMenu::layout_history() {
    int bar = ThemeManager::instance().control_height();
    int offset = filter_->is_visible() ? bar + ui_px(4) : 0;
    filter_->set_bounds({ui_px(8), ui_px(8), width() - ui_px(16), bar});
    choices_->set_bounds({ui_px(8), ui_px(8) + offset, width() - ui_px(16), height() - ui_px(16) - offset});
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
    auto key = event.keysym();
    if (browsing_ && choices_->is_focused() && !removing_ && event.modifiers().ctrl && (key == XK_s || key == XK_S)) {
        save_image(viewing_image_ ? viewing_image_ : focused_entry());
        event.accept();
    } else if (browsing_ && filter_->is_visible() && event.modifiers().ctrl && (key == XK_f || key == XK_F)) {
        filter_->set_focus();
        event.accept();
    } else if (browsing_ && filter_->is_focused() && key == XK_Down) {
        choices_->set_focus();
        choices_->set_selected(editing_pin_ ? 1 : visible_ids_.empty() ? 0 : first_history_entry_);
        event.accept();
    } else if (browsing_ && choices_->is_focused() && focused_entry() &&
               (key == XK_Delete || (combining_ && (key == XK_Left || key == XK_Right)))) {
        auto *entry = clipboard_.find(focused_entry());
        if (key == XK_Delete && entry && !entry->name.empty()) {
            if (!combining_) edit_pin(entry->id);
        } else if (key == XK_Delete) clipboard_.remove(focused_entry());
        else clipboard_.move(focused_entry(), key == XK_Left ? -1 : 1);
        refresh_history();
        event.accept();
    }
    if (event.keysym() == XK_Escape) dismiss();
}

} // namespace SzpontDesktop
