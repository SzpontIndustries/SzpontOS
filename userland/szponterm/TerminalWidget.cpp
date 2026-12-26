#include "TerminalWidget.hpp"
#include <SzpontUI/Font/FontDatabase.hpp>
#include <SzpontUI/Font/GlyphCache.hpp>
#include <X11/keysym.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cerrno>

namespace SzponTerm {

using namespace SzpontUI;

namespace {

Color resolve_rgb(uint32_t val, Color default_col) {
    if (val == DEFAULT_BG_COLOR || val == DEFAULT_FG_COLOR) return default_col;
    return Color::from_argb(val);
}

Color brighten_bold(Color c) {
    return Color(
        static_cast<uint8_t>(std::min(255, c.r + 36)),
        static_cast<uint8_t>(std::min(255, c.g + 36)),
        static_cast<uint8_t>(std::min(255, c.b + 36)),
        c.a);
}

int mouse_button(MouseButton button) {
    return button == MouseButton::Middle ? 1 : button == MouseButton::Right ? 2 : 0;
}

std::string special_key(uint32_t sym, int modifier, const TerminalSession &session) {
    auto final = [modifier](char letter, bool application) {
        if (modifier != 1) return "\033[1;" + std::to_string(modifier) + letter;
        return std::string(application ? "\033O" : "\033[") + letter;
    };
    auto tilde = [modifier](int number) {
        auto seq = "\033[" + std::to_string(number);
        if (modifier != 1) seq += ";" + std::to_string(modifier);
        return seq + '~';
    };
    if (sym >= XK_F1 && sym <= XK_F4) return final('P' + sym - XK_F1, true);
    if (sym >= XK_F5 && sym <= XK_F12) {
        static constexpr int codes[] = {15, 17, 18, 19, 20, 21, 23, 24};
        return tilde(codes[sym - XK_F5]);
    }
    if (session.app_keypad()) {
        if (sym >= XK_KP_0 && sym <= XK_KP_9) return final('p' + sym - XK_KP_0, true);
        if (sym >= XK_KP_Multiply && sym <= XK_KP_Divide) return final('j' + sym - XK_KP_Multiply, true);
        switch (sym) {
        case XK_KP_Enter: return final('M', true);
        case XK_KP_Equal: return final('X', true);
        case XK_KP_Insert: return final('p', true);
        case XK_KP_End: return final('q', true);
        case XK_KP_Down: return final('r', true);
        case XK_KP_Page_Down: return final('s', true);
        case XK_KP_Left: return final('t', true);
        case XK_KP_Begin: return final('u', true);
        case XK_KP_Right: return final('v', true);
        case XK_KP_Home: return final('w', true);
        case XK_KP_Up: return final('x', true);
        case XK_KP_Page_Up: return final('y', true);
        case XK_KP_Delete: return final('n', true);
        }
    }
    bool app = session.app_cursor();
    switch (sym) {
    case XK_Up: case XK_KP_Up: return final('A', app);
    case XK_Down: case XK_KP_Down: return final('B', app);
    case XK_Right: case XK_KP_Right: return final('C', app);
    case XK_Left: case XK_KP_Left: return final('D', app);
    case XK_Begin: case XK_KP_Begin: return final('E', app);
    case XK_End: case XK_KP_End: return final('F', app);
    case XK_Home: case XK_KP_Home: return final('H', app);
    case XK_Insert: case XK_KP_Insert: return tilde(2);
    case XK_Delete: case XK_KP_Delete: return tilde(3);
    case XK_Page_Up: case XK_KP_Page_Up: return tilde(5);
    case XK_Page_Down: case XK_KP_Page_Down: return tilde(6);
    case XK_ISO_Left_Tab: return "\033[Z";
    case XK_Tab: if (modifier == 2) return "\033[Z"; break;
    }
    return {};
}

} // namespace

TerminalWidget::TerminalWidget(Window &window, std::vector<std::string> initial_exec,
                               std::string initial_title)
    : Widget("TerminalWidget"),
      window_(window),
      initial_exec_(std::move(initial_exec)),
      initial_title_(std::move(initial_title)) {
    set_focusable(true);
    set_wants_tab(true);

    search_box_->set_placeholder("Find in terminal…");
    search_box_->set_visible(false);
    search_prev_->set_visible(false);
    search_next_->set_visible(false);
    search_close_->set_visible(false);

    search_box_->on_text_changed.connect([this](const std::string &) { run_search(false, 1); });
    search_box_->on_return_pressed.connect([this](const std::string &) { run_search(true, 1); });
    search_prev_->on_click.connect([this]() { run_search(true, -1); });
    search_next_->on_click.connect([this]() { run_search(true, 1); });
    search_close_->on_click.connect([this]() { toggle_search(); });

    add_child(search_box_);
    add_child(search_prev_);
    add_child(search_next_);
    add_child(search_close_);

    auto &tm = ThemeManager::instance();
    profile_ = tm.read_terminal_profile();
    update_font_metrics();

    theme_conn_ = tm.changed.connect([this]() { apply_profile(); });
    term_conn_ = tm.terminal_changed.connect([this]() { apply_profile(); });
}

void TerminalWidget::start() {
    if (tabs_.empty()) {
        update_layout_metrics();
        add_tab(initial_exec_, initial_title_);
    }
}

TerminalWidget::~TerminalWidget() {
    auto &tm = ThemeManager::instance();
    tm.changed.disconnect(theme_conn_);
    tm.terminal_changed.disconnect(term_conn_);
    if (auto *app = Application::instance()) {
        for (const auto &t : tabs_) {
            if (t.session && t.session->master_fd() >= 0) {
                app->unwatch_fd(t.session->master_fd());
                X11Backend::instance().cancel_pastes(t.session.get());
            }
        }
    }
}

TerminalWidget::Palette TerminalWidget::current_palette() const {
    auto &theme = current_theme();
    Palette pal{
        theme.background(),
        theme.text_primary(),
        theme.accent(),
        theme.accent_text(),
        theme.surface(),
        theme.surface_border(),
        theme.accent()
    };
    if (profile_.palette == "emerald") {
        pal.bg = Color::from_hex("#06120E");
        pal.fg = Color::from_hex("#DCFCE7");
        pal.cursor = Color::from_hex("#22E568");
        pal.cursor_text = Color::from_hex("#04210E");
        pal.accent = pal.cursor;
    } else if (profile_.palette == "cyber") {
        pal.bg = Color::from_hex("#091119");
        pal.fg = Color::from_hex("#E2F1F8");
        pal.cursor = Color::from_hex("#22D3EE");
        pal.cursor_text = Color::from_hex("#041E26");
        pal.accent = pal.cursor;
    } else if (profile_.palette == "contrast") {
        pal.bg = Color::from_hex("#000000");
        pal.fg = Color::from_hex("#FFFFFF");
        pal.cursor = Color::from_hex("#5EEAD4");
        pal.cursor_text = Color::from_hex("#000000");
        pal.accent = pal.cursor;
    }
    return pal;
}

bool TerminalWidget::tab_bar_visible() const {
    if (profile_.tab_mode == "never") return false;
    if (profile_.tab_mode == "multiple") return tabs_.size() > 1;
    return true;
}

Size TerminalWidget::chrome_size() const {
    int pad = profile_.padding == "compact" ? ui_px(8) : (profile_.padding == "relaxed" ? ui_px(18) : ui_px(12));
    int top_h = tab_bar_visible() ? ui_px(36) : 0;
    int bot_h = profile_.status_bar ? ui_px(24) : 0;
    int sb_w = ui_px(10);
    return {pad * 2 + sb_w, top_h + bot_h + pad * 2};
}

void TerminalWidget::update_font_metrics() {
    int pt = font_size_override_ > 0 ? font_size_override_ : profile_.font_size;
    pt = std::clamp(pt, 10, 28);
    mono_font_ = Font("DejaVu Sans Mono", ui_px(pt), FontWeight::Regular);

    auto fm = FontDatabase::instance().get_metrics(mono_font_);
    BitmapSurface dummy(1, 1);
    Painter p(dummy);
    int w = p.measure_text("M", mono_font_).width;
    cell_w_ = std::max(5, w);
    cell_h_ = std::max(10, fm.height + ui_px(3));
    baseline_ = fm.ascent + ui_px(1);

    ascii_cache_.fill(nullptr);
    ascii_resolved_.fill(false);
    unicode_cache_.clear();
}

std::shared_ptr<GlyphBitmap> TerminalWidget::resolve_glyph(uint32_t codepoint) {
    if (codepoint < 32) return nullptr;
    if (codepoint < 127) {
        if (!ascii_resolved_[codepoint]) {
            ascii_resolved_[codepoint] = true;
            uint32_t gi = FontDatabase::instance().glyph_index(mono_font_, codepoint);
            if (gi) ascii_cache_[codepoint] = GlyphCache::instance().get_glyph(mono_font_, gi);
        }
        return ascii_cache_[codepoint];
    }
    auto it = unicode_cache_.find(codepoint);
    if (it != unicode_cache_.end()) return it->second;
    uint32_t gi = FontDatabase::instance().glyph_index(mono_font_, codepoint);
    std::shared_ptr<GlyphBitmap> bmp;
    if (gi) bmp = GlyphCache::instance().get_glyph(mono_font_, gi);
    if (unicode_cache_.size() > 1024) unicode_cache_.clear();
    unicode_cache_[codepoint] = bmp;
    return bmp;
}

void TerminalWidget::apply_profile() {
    profile_ = ThemeManager::instance().read_terminal_profile();
    update_font_metrics();
    for (auto &t : tabs_) {
        if (t.session) t.session->set_scrollback_limit(profile_.scrollback);
    }
    update_layout_metrics();
    update();
}

void TerminalWidget::update_layout_metrics() {
    const int pad = profile_.padding == "compact" ? ui_px(8) : (profile_.padding == "relaxed" ? ui_px(18) : ui_px(12));
    const int top_h = tab_bar_visible() ? ui_px(36) : 0;
    const int bot_h = profile_.status_bar ? ui_px(24) : 0;
    const int sb_w = ui_px(10);

    tab_bar_rect_ = {0, 0, width(), top_h};
    status_rect_ = {0, std::max(top_h, height() - bot_h), width(), bot_h};
    canvas_rect_ = {0, top_h, width(), std::max(cell_h_ + 2 * pad, height() - top_h - bot_h)};
    scrollbar_rect_ = {std::max(0, width() - sb_w), canvas_rect_.y, sb_w, canvas_rect_.height};
    grid_rect_ = {pad, canvas_rect_.y + pad,
                  std::max(cell_w_, canvas_rect_.width - 2 * pad - sb_w),
                  std::max(cell_h_, canvas_rect_.height - 2 * pad)};

    int cols = std::clamp(grid_rect_.width / std::max(1, cell_w_), 16, 256);
    int rows = std::clamp(grid_rect_.height / std::max(1, cell_h_), 4, 128);
    for (auto &t : tabs_) {
        if (t.session) t.session->resize(cols, rows);
    }

    if (search_open_) {
        int sw = std::min(width() - ui_px(24), ui_px(330));
        int sh = ui_px(38);
        search_bar_rect_ = {width() - sw - ui_px(16), canvas_rect_.y + ui_px(8), sw, sh};
        int btn = ui_px(26);
        int inner_h = ui_px(28);
        int by = search_bar_rect_.y + (sh - inner_h) / 2;
        search_close_->arrange({search_bar_rect_.right() - btn - ui_px(6), by, btn, inner_h});
        search_next_->arrange({search_close_->pos().x - btn - ui_px(4), by, btn, inner_h});
        search_prev_->arrange({search_next_->pos().x - btn - ui_px(4), by, btn, inner_h});
        search_box_->arrange({search_bar_rect_.x + ui_px(8), by,
                              std::max(ui_px(80), search_prev_->pos().x - search_bar_rect_.x - ui_px(14)),
                              inner_h});
    }

    Size chrome = chrome_size();
    X11Backend::instance().set_window_size_hints(
        window_.backend_handle(), chrome, {cell_w_, cell_h_},
        {chrome.width + 24 * cell_w_, chrome.height + 6 * cell_h_});
}

void TerminalWidget::arrange(Rect bounds) {
    Widget::arrange(bounds);
    update_layout_metrics();
}

void TerminalWidget::sync_window_title() {
    if (active_tab_ >= 0 && static_cast<size_t>(active_tab_) < tabs_.size() && tabs_[active_tab_].session) {
        const auto &t = tabs_[active_tab_].session->title();
        window_.set_title(t.empty() ? "SzponTerm" : t + " — SzponTerm");
    }
}

void TerminalWidget::add_tab(const std::vector<std::string> &exec_args, const std::string &custom_title) {
    int cols = std::clamp(grid_rect_.width / std::max(1, cell_w_), 16, 256);
    int rows = std::clamp(grid_rect_.height / std::max(1, cell_h_), 4, 128);
    if (width() <= 0 || height() <= 0) {
        cols = 96;
        rows = 28;
    }

    auto session = std::make_shared<TerminalSession>();
    session->set_scrollback_limit(profile_.scrollback);
    if (!session->spawn(cols, rows, profile_.shell, exec_args, custom_title)) return;

    int fd = session->master_fd();
    std::weak_ptr<TerminalSession> weak_sess = session;
    session->on_dirty = [this, weak_sess]() {
        auto session = weak_sess.lock();
        for (auto &tab : tabs_) {
            if (!session || tab.session != session) continue;
            if (!session->mouse_tracking() || tab.alternate != session->alt_screen()) {
                tab.mouse_buttons = 0;
                tab.last_mouse = {-1, -1};
            }
            if (tab.alternate != session->alt_screen()) {
                tab.alternate = session->alt_screen();
                tab.has_selection = false;
                tab.matches.clear();
                tab.active_match = -1;
            }
            break;
        }
        update();
    };
    session->on_write_pending = [fd](bool pending) {
        if (auto *app = Application::instance()) app->watch_writable(fd, pending);
    };
    session->on_input_error = [this](int error) {
        if (error == EMSGSIZE) show_toast("Paste rejected: 1 MiB limit");
        else if (error == EILSEQ) show_toast("Paste rejected: embedded end marker or NUL");
        else show_toast(error == ENOBUFS ? "Terminal input queue full" : "PTY write failed");
    };
    session->on_title_changed = [this](const std::string &) {
        sync_window_title();
        update();
    };
    session->on_bell = [this]() {
        bell_flash_ = true;
        update();
        if (auto *app = Application::instance()) {
            app->set_timeout(120, [this]() { bell_flash_ = false; update(); });
        }
    };
    session->on_closed = [this, weak_sess]() {
        auto locked = weak_sess.lock();
        if (!locked) return;
        for (size_t i = 0; i < tabs_.size(); ++i) {
            if (tabs_[i].session == locked) {
                close_tab(static_cast<int>(i));
                break;
            }
        }
    };

    if (auto *app = Application::instance()) {
        app->watch_fd(fd, [weak_sess]() {
            if (auto s = weak_sess.lock()) s->read_pty();
        });
    }

    TabState ts;
    ts.session = std::move(session);
    tabs_.push_back(std::move(ts));
    switch_tab(static_cast<int>(tabs_.size()) - 1);
    update_layout_metrics();
}

void TerminalWidget::close_tab(int index) {
    if (index < 0 || static_cast<size_t>(index) >= tabs_.size()) return;
    auto sess = tabs_[index].session;
    if (sess) {
        sess->on_dirty = {};
        sess->on_title_changed = {};
        sess->on_bell = {};
        sess->on_closed = {};
        sess->on_input_error = {};
        sess->on_write_pending = {};
        if (auto *app = Application::instance(); app && sess->master_fd() >= 0) {
            app->unwatch_fd(sess->master_fd());
        }
        sess->close_session();
        X11Backend::instance().cancel_pastes(sess.get());
    }
    tabs_.erase(tabs_.begin() + index);
    if (tabs_.empty()) {
        if (auto *app = Application::instance()) app->quit(0);
        return;
    }
    active_tab_ = std::clamp(active_tab_, 0, static_cast<int>(tabs_.size()) - 1);
    sync_window_title();
    update_layout_metrics();
    update();
}

void TerminalWidget::switch_tab(int index) {
    if (tabs_.empty()) return;
    active_tab_ = std::clamp(index, 0, static_cast<int>(tabs_.size()) - 1);
    menu_open_ = false;
    sync_window_title();
    if (search_open_) run_search(false, 1);
    update();
}

void TerminalWidget::toggle_search() {
    search_open_ = !search_open_;
    search_box_->set_visible(search_open_);
    search_prev_->set_visible(search_open_);
    search_next_->set_visible(search_open_);
    search_close_->set_visible(search_open_);
    update_layout_metrics();
    if (search_open_) {
        search_box_->set_focus();
        run_search(false, 1);
    } else {
        for (auto &t : tabs_) {
            t.matches.clear();
            t.active_match = -1;
        }
        set_focus();
    }
    update();
}

void TerminalWidget::run_search(bool advance, int dir) {
    if (tabs_.empty()) return;
    auto &tab = tabs_[active_tab_];
    if (!tab.session) return;
    const auto &q = search_box_->text();
    if (q.empty()) {
        tab.matches.clear();
        tab.active_match = -1;
        update();
        return;
    }
    if (!advance || tab.matches.empty()) {
        tab.matches = tab.session->search(q);
        tab.active_match = tab.matches.empty() ? -1 : static_cast<int>(tab.matches.size()) - 1;
    } else if (!tab.matches.empty()) {
        int n = static_cast<int>(tab.matches.size());
        tab.active_match = ((tab.active_match + dir) % n + n) % n;
    }
    if (tab.active_match >= 0 && static_cast<size_t>(tab.active_match) < tab.matches.size()) {
        const auto &m = tab.matches[tab.active_match];
        int first = tab.session->visible_first_line();
        int last = first + tab.session->rows() - 1;
        if (m.line < first || m.line > last) {
            int target_first = std::max(0, m.line - tab.session->rows() / 2);
            int target_offset = std::max(0, tab.session->scrollback_count() - target_first);
            tab.session->scroll_to(target_offset);
        }
    }
    update();
}

void TerminalWidget::zoom(int delta) {
    int base = font_size_override_ > 0 ? font_size_override_ : profile_.font_size;
    font_size_override_ = std::clamp(base + delta, 10, 28);
    update_font_metrics();
    update_layout_metrics();
    show_toast("Font " + std::to_string(font_size_override_) + "pt");
    update();
}

void TerminalWidget::reset_zoom() {
    font_size_override_ = 0;
    update_font_metrics();
    update_layout_metrics();
    show_toast("Font " + std::to_string(profile_.font_size) + "pt");
    update();
}

void TerminalWidget::copy_selection() {
    if (tabs_.empty()) return;
    auto &tab = tabs_[active_tab_];
    if (!tab.session || !tab.has_selection) return;
    auto text = tab.session->extract_text(tab.sel_anchor, tab.sel_end);
    if (!text.empty()) {
        show_toast(X11Backend::instance().copy_text(window_.backend_handle(), text) ? "Copied" : "Copy failed");
    }
}

void TerminalWidget::paste_clipboard() {
    if (tabs_.empty()) return;
    auto session = tabs_[active_tab_].session;
    std::weak_ptr<TerminalSession> weak = session;
    X11Backend::instance().paste_text(window_.backend_handle(),
        [weak, widget = weak_from_this(), framed = session->bracketed_paste()](X11Backend::PasteResult text) {
            auto self = std::dynamic_pointer_cast<TerminalWidget>(widget.lock());
            auto s = weak.lock();
            if (!self || !s || !s->alive()) return;
            if (!text) self->show_toast("Paste failed (clipboard limit: 8 MiB)");
            else if (framed != s->bracketed_paste()) self->show_toast("Paste cancelled: terminal mode changed");
            else s->paste(*text);
        }, session.get());
}

void TerminalWidget::clear_active() {
    if (tabs_.empty()) return;
    auto &tab = tabs_[active_tab_];
    tab.has_selection = false;
    if (tab.session) tab.session->clear_scrollback_and_screen();
    show_toast("Cleared");
}

void TerminalWidget::tick_cursor_blink() {
    if (!profile_.cursor_blink || !is_focused()) {
        if (!cursor_blink_on_) {
            cursor_blink_on_ = true;
            update();
        }
        return;
    }
    cursor_blink_on_ = !cursor_blink_on_;
    update();
}

void TerminalWidget::check_children() {
    for (int i = static_cast<int>(tabs_.size()) - 1; i >= 0; --i) {
        if (auto session = tabs_[i].session) session->check_exited();
    }
}

void TerminalWidget::reset_blink() {
    cursor_blink_on_ = true;
}

void TerminalWidget::show_toast(std::string text) {
    toast_text_ = std::move(text);
    toast_until_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(1600);
    update();
}

bool TerminalWidget::draw_special_glyph(Painter &painter, uint32_t cp, Rect cell, Color color) {
    // Crisp vector rendering for Unicode Box Drawing (U+2500..U+257F) & Block Elements (U+2580..U+259F)
    if (cp >= 0x2580 && cp <= 0x259F) {
        if (cp == 0x2588) { painter.fill_rect(cell, color); return true; }
        if (cp == 0x2580) { painter.fill_rect({cell.x, cell.y, cell.width, cell.height / 2}, color); return true; }
        if (cp == 0x2584) { painter.fill_rect({cell.x, cell.y + cell.height / 2, cell.width, cell.height - cell.height / 2}, color); return true; }
        if (cp == 0x258C) { painter.fill_rect({cell.x, cell.y, cell.width / 2, cell.height}, color); return true; }
        if (cp == 0x2590) { painter.fill_rect({cell.x + cell.width / 2, cell.y, cell.width - cell.width / 2, cell.height}, color); return true; }
        if (cp == 0x2591) { painter.fill_rect(cell, color.with_opacity(0.25f)); return true; }
        if (cp == 0x2592) { painter.fill_rect(cell, color.with_opacity(0.50f)); return true; }
        if (cp == 0x2593) { painter.fill_rect(cell, color.with_opacity(0.75f)); return true; }
        return false;
    }
    if (cp < 0x2500 || cp > 0x257F) return false;

    const int cx = cell.x + cell.width / 2;
    const int cy = cell.y + cell.height / 2;
    const int t = std::max(1, ui_px(1));
    auto left = [&]() { painter.fill_rect({cell.x, cy, cx - cell.x + t, t}, color); };
    auto right = [&]() { painter.fill_rect({cx, cy, cell.right() - cx, t}, color); };
    auto up = [&]() { painter.fill_rect({cx, cell.y, t, cy - cell.y + t}, color); };
    auto down = [&]() { painter.fill_rect({cx, cy, t, cell.bottom() - cy}, color); };

    switch (cp) {
        case 0x2500: case 0x2501: case 0x2550: left(); right(); return true;
        case 0x2502: case 0x2503: case 0x2551: up(); down(); return true;
        case 0x250C: case 0x250F: case 0x2554: case 0x256D: right(); down(); return true;
        case 0x2510: case 0x2513: case 0x2557: case 0x256E: left(); down(); return true;
        case 0x2514: case 0x2517: case 0x255A: case 0x2570: right(); up(); return true;
        case 0x2518: case 0x251B: case 0x255D: case 0x256F: left(); up(); return true;
        case 0x251C: case 0x2523: case 0x2560: up(); down(); right(); return true;
        case 0x2524: case 0x252B: case 0x2563: up(); down(); left(); return true;
        case 0x252C: case 0x2533: case 0x2566: left(); right(); down(); return true;
        case 0x2534: case 0x253B: case 0x2569: left(); right(); up(); return true;
        case 0x253C: case 0x254B: case 0x256C: left(); right(); up(); down(); return true;
        default: return false;
    }
}

void TerminalWidget::on_paint(Painter &painter) {
    auto pal = current_palette();
    painter.fill_rect({0, 0, width(), height()}, pal.bg);

    if (tab_bar_visible()) paint_tab_bar(painter, pal);
    paint_terminal(painter, pal);
    paint_scrollbar(painter, pal);
    if (profile_.status_bar) paint_status_bar(painter, pal);
    if (menu_open_) paint_context_menu(painter, pal);
}

void TerminalWidget::paint_tab_bar(Painter &painter, const Palette &pal) {
    auto &theme = current_theme();
    painter.fill_rect(tab_bar_rect_, pal.chrome_bg);
    painter.fill_rect({0, tab_bar_rect_.bottom() - 1, width(), 1}, pal.chrome_border);

    const int pad = ui_px(6);
    const int btn_h = ui_px(24);
    const int btn_y = (tab_bar_rect_.height - btn_h) / 2;

    // Right utility buttons: Prefs | Clear | A+ | A- | Find | +
    int rx = width() - pad;
    auto place_right = [&](int w) -> Rect {
        rx -= w;
        Rect r{rx, btn_y, w, btn_h};
        rx -= ui_px(4);
        return r;
    };
    prefs_btn_ = place_right(ui_px(46));
    clear_btn_ = place_right(ui_px(44));
    zoom_in_btn_ = place_right(ui_px(28));
    zoom_out_btn_ = place_right(ui_px(28));
    find_btn_ = place_right(ui_px(42));
    new_tab_btn_ = place_right(ui_px(28));

    auto draw_util = [&](const Rect &r, const std::string &label, bool highlight = false) {
        painter.fill_rounded_rect(r, ui_px(6), highlight ? pal.accent.with_opacity(0.2f) : theme.control_bg());
        painter.draw_rounded_rect(r, ui_px(6), highlight ? pal.accent : theme.control_border(), 1);
        painter.draw_text(r, label, theme.caption_font(), highlight ? pal.accent : theme.text_primary(),
                          TextAlignment::Center, VerticalAlignment::Center);
    };
    draw_util(new_tab_btn_, "+");
    draw_util(find_btn_, "Find", search_open_);
    draw_util(zoom_out_btn_, "A-");
    draw_util(zoom_in_btn_, "A+");
    draw_util(clear_btn_, "Clear");
    draw_util(prefs_btn_, "Prefs", prefs_win_ && prefs_win_->is_visible());

    // Tabs on left
    tab_hits_.clear();
    int avail_w = std::max(ui_px(80), rx - pad);
    int n = std::max(1, static_cast<int>(tabs_.size()));
    int tab_w = std::clamp((avail_w - (n - 1) * ui_px(4)) / n, ui_px(88), ui_px(184));
    int x = pad;
    for (size_t i = 0; i < tabs_.size(); ++i) {
        if (x + ui_px(64) > rx) break;
        int w = std::min(tab_w, rx - x);
        Rect box{x, ui_px(4), w, tab_bar_rect_.height - ui_px(4)};
        bool active = static_cast<int>(i) == active_tab_;
        if (active) {
            painter.fill_rounded_rect({box.x, box.y, box.width, box.height + ui_px(4)}, ui_px(7), pal.bg);
            painter.fill_rect({box.x + ui_px(8), box.y + 1, std::max(4, box.width - ui_px(16)), ui_px(2)}, pal.accent);
        } else {
            painter.fill_rounded_rect({box.x, box.y + ui_px(2), box.width, box.height - ui_px(4)},
                                      ui_px(6), theme.control_bg().with_opacity(0.75f));
        }

        int close_sz = ui_px(16);
        Rect close_box{box.right() - close_sz - ui_px(6), box.y + (box.height - close_sz) / 2, close_sz, close_sz};
        std::string title = tabs_[i].session ? tabs_[i].session->title() : "sh";
        painter.push_clip({box.x + ui_px(8), box.y, std::max(10, close_box.x - box.x - ui_px(10)), box.height});
        painter.draw_text({box.x + ui_px(10), box.y, close_box.x - box.x - ui_px(12), box.height},
                          title, theme.caption_font(), active ? pal.fg : theme.text_secondary(),
                          TextAlignment::Left, VerticalAlignment::Center);
        painter.pop_clip();
        draw_symbol(painter, Symbol::Close, close_box.shrunk_by({ui_px(3)}), theme.text_muted());

        tab_hits_.push_back({box, close_box});
        x += w + ui_px(4);
    }
}

void TerminalWidget::paint_terminal(Painter &painter, const Palette &pal) {
    if (tabs_.empty() || !tabs_[active_tab_].session) return;
    const auto &tab = tabs_[active_tab_];
    const auto &sess = *tab.session;

    painter.push_clip(canvas_rect_);
    if (bell_flash_) {
        painter.fill_rect(canvas_rect_, pal.accent.with_opacity(0.14f));
    }

    TermCoord sel_a = tab.sel_anchor, sel_b = tab.sel_end;
    if (sel_b < sel_a) std::swap(sel_a, sel_b);
    const int first_abs = sess.visible_first_line();

    for (int r = 0; r < sess.rows(); ++r) {
        const auto &row = sess.visible_row(r);
        const int abs_line = first_abs + r;
        const int py = grid_rect_.y + r * cell_h_;

        for (int c = 0; c < sess.cols() && c < static_cast<int>(row.size()); ++c) {
            const Cell &cell = row[c];
            const int px = grid_rect_.x + c * cell_w_;
            Rect cr{px, py, cell_w_, cell_h_};

            Color fg = resolve_rgb(cell.fg, pal.fg);
            Color bg = resolve_rgb(cell.bg, pal.bg);
            if (cell.attrs & AttrReverse) std::swap(fg, bg);
            if (cell.bg != DEFAULT_BG_COLOR || (cell.attrs & AttrReverse)) painter.fill_rect(cr, bg);

            if (tab.has_selection) {
                TermCoord here{abs_line, c};
                if (!(here < sel_a) && !(sel_b < here)) {
                    painter.fill_rect(cr, pal.accent.with_opacity(0.32f));
                }
            }

            if (search_open_ && !tab.matches.empty()) {
                for (size_t mi = 0; mi < tab.matches.size(); ++mi) {
                    const auto &m = tab.matches[mi];
                    if (m.line == abs_line && c >= m.start_col && c < m.start_col + m.length) {
                        bool is_cur = static_cast<int>(mi) == tab.active_match;
                        painter.fill_rect(cr, is_cur ? pal.accent.with_opacity(0.55f)
                                                     : current_theme().warning().with_opacity(0.28f));
                        break;
                    }
                }
            }

            if (cell.attrs & AttrBold) fg = brighten_bold(fg);
            if (cell.attrs & AttrDim) fg = fg.with_opacity(0.55f);

            if (cell.codepoint > ' ') {
                if (!draw_special_glyph(painter, cell.codepoint, cr, fg)) {
                    if (auto bmp = resolve_glyph(cell.codepoint)) {
                        painter.draw_glyph({px, py + baseline_}, *bmp, fg);
                        if (cell.attrs & AttrBold) {
                            painter.draw_glyph({px + 1, py + baseline_}, *bmp, fg.with_opacity(0.75f));
                        }
                    }
                }
            }

            if (cell.attrs & AttrUnderline) {
                painter.fill_rect({px, py + baseline_ + ui_px(2), cell_w_, std::max(1, ui_px(1))}, fg);
            }
            if (cell.attrs & AttrStrike) {
                painter.fill_rect({px, py + cell_h_ / 2, cell_w_, std::max(1, ui_px(1))}, fg);
            }
        }
    }

    // Cursor
    if (sess.scroll_offset() == 0 && sess.cursor_visible() &&
        (!profile_.cursor_blink || cursor_blink_on_ || !is_focused())) {
        int cx = grid_rect_.x + sess.cursor_x() * cell_w_;
        int cy = grid_rect_.y + sess.cursor_y() * cell_h_;
        Rect cr{cx, cy, cell_w_, cell_h_};

        CursorShape shape = sess.cursor_shape();
        if (profile_.cursor_style == "underline") shape = CursorShape::Underline;
        else if (profile_.cursor_style == "beam") shape = CursorShape::Beam;

        if (!is_focused()) {
            painter.draw_rect(cr, pal.cursor, 1);
        } else if (shape == CursorShape::Underline) {
            int h = std::max(2, ui_px(2));
            painter.fill_rect({cx, cy + cell_h_ - h, cell_w_, h}, pal.cursor);
        } else if (shape == CursorShape::Beam) {
            int w = std::max(2, ui_px(2));
            painter.fill_rect({cx, cy + ui_px(1), w, std::max(2, cell_h_ - ui_px(2))}, pal.cursor);
        } else {
            painter.fill_rect(cr, pal.cursor);
            const auto &row = sess.visible_row(sess.cursor_y());
            if (sess.cursor_x() >= 0 && sess.cursor_x() < static_cast<int>(row.size())) {
                uint32_t cp = row[sess.cursor_x()].codepoint;
                if (cp > ' ') {
                    if (!draw_special_glyph(painter, cp, cr, pal.cursor_text)) {
                        if (auto bmp = resolve_glyph(cp)) {
                            painter.draw_glyph({cx, cy + baseline_}, *bmp, pal.cursor_text);
                        }
                    }
                }
            }
        }
    }

    if (search_open_) {
        auto &theme = current_theme();
        painter.fill_rounded_rect(search_bar_rect_, theme.corner_radius_button(), theme.surface());
        painter.draw_rounded_rect(search_bar_rect_, theme.corner_radius_button(), pal.accent, 1);
    }

    painter.pop_clip();
}

void TerminalWidget::paint_scrollbar(Painter &painter, const Palette &pal) {
    if (tabs_.empty() || !tabs_[active_tab_].session) return;
    const auto &sess = *tabs_[active_tab_].session;
    int sb_count = sess.scrollback_count();
    if (sb_count <= 0) return;

    int total = sb_count + sess.rows();
    int track_h = std::max(1, scrollbar_rect_.height - ui_px(8));
    int thumb_h = std::clamp(track_h * sess.rows() / total, ui_px(20), track_h);
    int thumb_y = scrollbar_rect_.y + ui_px(4) +
                  (track_h - thumb_h) * (sb_count - sess.scroll_offset()) / std::max(1, sb_count);
    int bar_w = ui_px(5);
    int bx = scrollbar_rect_.x + (scrollbar_rect_.width - bar_w) / 2;

    painter.fill_rounded_rect({bx, scrollbar_rect_.y + ui_px(4), bar_w, track_h},
                              bar_w / 2, pal.chrome_border.with_opacity(0.25f));
    painter.fill_rounded_rect({bx, thumb_y, bar_w, thumb_h}, bar_w / 2,
                              dragging_scrollbar_ ? pal.accent : current_theme().control_border());
}

void TerminalWidget::paint_status_bar(Painter &painter, const Palette &pal) {
    if (tabs_.empty() || !tabs_[active_tab_].session) return;
    auto &theme = current_theme();
    const auto &sess = *tabs_[active_tab_].session;

    painter.fill_rect(status_rect_, pal.chrome_bg);
    painter.fill_rect({0, status_rect_.y, width(), 1}, pal.chrome_border);

    int dot_r = ui_px(7);
    int dot_y = status_rect_.y + (status_rect_.height - dot_r) / 2;
    painter.fill_rounded_rect({ui_px(10), dot_y, dot_r, dot_r}, dot_r / 2,
                              sess.scroll_offset() > 0 ? theme.warning() : theme.success());

    std::string left_msg = sess.title();
    if (sess.scroll_offset() > 0) {
        left_msg += "  ·  SCROLL -" + std::to_string(sess.scroll_offset());
    }
    if (!toast_text_.empty() && std::chrono::steady_clock::now() < toast_until_) {
        left_msg += "  ·  " + toast_text_;
    } else if (search_open_ && !tabs_[active_tab_].matches.empty()) {
        left_msg += "  ·  Match " + std::to_string(tabs_[active_tab_].active_match + 1) +
                    "/" + std::to_string(tabs_[active_tab_].matches.size());
    }
    painter.draw_text({ui_px(24), status_rect_.y, std::max(40, width() / 2), status_rect_.height},
                      left_msg, theme.caption_font(), theme.text_secondary(),
                      TextAlignment::Left, VerticalAlignment::Center);

    int pt = font_size_override_ > 0 ? font_size_override_ : profile_.font_size;
    std::string right_msg = std::to_string(sess.cols()) + "x" + std::to_string(sess.rows()) +
                            "  ·  " + std::to_string(pt) + "pt  ·  UTF-8";
    painter.draw_text({width() / 2, status_rect_.y, width() / 2 - ui_px(10), status_rect_.height},
                      right_msg, theme.caption_font(), theme.text_muted(),
                      TextAlignment::Right, VerticalAlignment::Center);
}

void TerminalWidget::paint_context_menu(Painter &painter, const Palette &pal) {
    auto &theme = current_theme();
    painter.fill_rounded_rect(menu_rect_, theme.corner_radius_button(), theme.surface());
    painter.draw_rounded_rect(menu_rect_, theme.corner_radius_button(), pal.accent, 1);

    int row_h = ui_px(28);
    int y = menu_rect_.y + ui_px(4);
    for (size_t i = 0; i < menu_items_.size(); ++i) {
        Rect r{menu_rect_.x + ui_px(4), y, menu_rect_.width - ui_px(8), row_h};
        if (static_cast<int>(i) == menu_hovered_) {
            painter.fill_rounded_rect(r, ui_px(5), theme.surface_active());
        }
        painter.draw_text({r.x + ui_px(10), r.y, r.width - ui_px(16), r.height},
                          menu_items_[i], theme.caption_font(), theme.text_primary(),
                          TextAlignment::Left, VerticalAlignment::Center);
        y += row_h;
    }
}

TermCoord TerminalWidget::hit_cell(Point pos) const {
    if (tabs_.empty() || !tabs_[active_tab_].session) return {};
    const auto &sess = *tabs_[active_tab_].session;
    int c = std::clamp((pos.x - grid_rect_.x) / std::max(1, cell_w_), 0, sess.cols() - 1);
    int r = std::clamp((pos.y - grid_rect_.y) / std::max(1, cell_h_), 0, sess.rows() - 1);
    return {sess.visible_first_line() + r, c};
}

void TerminalWidget::report_mouse(MouseEvent &event, int code, bool release) {
    auto &tab = tabs_[active_tab_];
    auto &sess = *tab.session;
    int col = std::clamp((event.x() - grid_rect_.x) / cell_w_, 0, sess.cols() - 1);
    int row = std::clamp((event.y() - grid_rect_.y) / cell_h_, 0, sess.rows() - 1);
    if ((code & 32) && tab.last_mouse == TermCoord{row, col}) return;
    tab.last_mouse = {row, col};
    if (event.modifiers().alt) code |= 8;
    if (event.modifiers().ctrl) code |= 16;
    sess.send_mouse(code, col, row, !release);
    event.accept();
}

void TerminalWidget::on_mouse_down(MouseEvent &event) {
    set_focus();
    reset_blink();

    // Context menu click handling
    if (menu_open_) {
        if (menu_rect_.contains(event.pos()) && event.button() == MouseButton::Left) {
            int idx = (event.y() - menu_rect_.y - ui_px(4)) / ui_px(28);
            menu_open_ = false;
            if (idx == 0) copy_selection();
            else if (idx == 1) paste_clipboard();
            else if (idx == 2) toggle_search();
            else if (idx == 3) add_tab();
            else if (idx == 4) clear_active();
            else if (idx == 5) zoom(1);
            else if (idx == 6) zoom(-1);
            else if (idx == 7) open_preferences();
            update();
            return;
        }
        menu_open_ = false;
        update();
    }

    // Tab bar clicks
    if (tab_bar_visible() && tab_bar_rect_.contains(event.pos()) && event.button() == MouseButton::Left) {
        if (new_tab_btn_.contains(event.pos())) { add_tab(); return; }
        if (find_btn_.contains(event.pos())) { toggle_search(); return; }
        if (zoom_out_btn_.contains(event.pos())) { zoom(-1); return; }
        if (zoom_in_btn_.contains(event.pos())) { zoom(1); return; }
        if (clear_btn_.contains(event.pos())) { clear_active(); return; }
        if (prefs_btn_.contains(event.pos())) { open_preferences(); return; }
        for (size_t i = 0; i < tab_hits_.size(); ++i) {
            if (tab_hits_[i].close_box.contains(event.pos())) {
                close_tab(static_cast<int>(i));
                return;
            }
            if (tab_hits_[i].box.contains(event.pos())) {
                switch_tab(static_cast<int>(i));
                return;
            }
        }
        return;
    }

    if (tabs_.empty() || !tabs_[active_tab_].session) return;
    auto &tab = tabs_[active_tab_];
    auto &sess = *tab.session;

    if (sess.mouse_tracking() && !event.modifiers().shift && grid_rect_.contains(event.pos())) {
        int button = mouse_button(event.button());
        tab.mouse_buttons |= 1 << button;
        report_mouse(event, button);
        return;
    }

    if (event.button() == MouseButton::Right) {
        int mw = ui_px(124);
        int mh = static_cast<int>(menu_items_.size()) * ui_px(28) + ui_px(8);
        int mx = std::min(event.x(), std::max(0, width() - mw - ui_px(4)));
        int my = std::min(event.y(), std::max(0, height() - mh - ui_px(4)));
        menu_rect_ = {mx, my, mw, mh};
        menu_hovered_ = -1;
        menu_open_ = true;
        update();
        return;
    }

    if (event.button() == MouseButton::Middle) {
        paste_clipboard();
        return;
    }

    if (event.button() != MouseButton::Left) return;

    // Scrollbar drag
    if (scrollbar_rect_.contains(event.pos()) && sess.scrollback_count() > 0) {
        dragging_scrollbar_ = true;
        sb_drag_y_ = event.y();
        sb_drag_offset_ = sess.scroll_offset();
        int track_h = std::max(1, scrollbar_rect_.height - ui_px(8));
        float ratio = std::clamp(static_cast<float>(event.y() - scrollbar_rect_.y - ui_px(4)) / track_h, 0.0f, 1.0f);
        sess.scroll_to(static_cast<int>((1.0f - ratio) * sess.scrollback_count()));
        sb_drag_offset_ = sess.scroll_offset();
        update();
        return;
    }

    // Selection (single / double / triple click)
    auto now = std::chrono::steady_clock::now();
    auto dt = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_click_time_).count();
    if (dt < 380 && std::abs(event.x() - last_click_pos_.x) < 6 &&
        std::abs(event.y() - last_click_pos_.y) < 6) {
        click_streak_ = (click_streak_ % 3) + 1;
    } else {
        click_streak_ = 1;
    }
    last_click_time_ = now;
    last_click_pos_ = event.pos();

    TermCoord coord = hit_cell(event.pos());
    if (click_streak_ == 2) {
        auto bounds = sess.word_bounds_at(coord.line, coord.col);
        tab.sel_anchor = bounds.first;
        tab.sel_end = bounds.second;
        tab.has_selection = true;
        selecting_ = false;
    } else if (click_streak_ == 3) {
        tab.sel_anchor = {coord.line, 0};
        tab.sel_end = {coord.line, sess.cols() - 1};
        tab.has_selection = true;
        selecting_ = false;
    } else {
        tab.sel_anchor = coord;
        tab.sel_end = coord;
        tab.has_selection = false;
        selecting_ = true;
    }
    update();
}

void TerminalWidget::on_mouse_move(MouseEvent &event) {
    if (menu_open_) {
        int next = -1;
        if (menu_rect_.contains(event.pos())) {
            next = (event.y() - menu_rect_.y - ui_px(4)) / ui_px(28);
            if (next < 0 || next >= static_cast<int>(menu_items_.size())) next = -1;
        }
        if (next != menu_hovered_) { menu_hovered_ = next; update(); }
        return;
    }
    if (tabs_.empty() || !tabs_[active_tab_].session) return;
    auto &tab = tabs_[active_tab_];
    auto &sess = *tab.session;

    if (dragging_scrollbar_) {
        int track_h = std::max(1, scrollbar_rect_.height - ui_px(8));
        int dy = event.y() - sb_drag_y_;
        int delta_lines = -(dy * sess.scrollback_count()) / track_h;
        sess.scroll_to(sb_drag_offset_ + delta_lines);
        update();
        return;
    }

    if (selecting_) {
        if (event.y() < grid_rect_.y) sess.scroll_by(1);
        else if (event.y() > grid_rect_.bottom()) sess.scroll_by(-1);
        tab.sel_end = hit_cell(event.pos());
        tab.has_selection = (tab.sel_anchor != tab.sel_end);
        update();
        return;
    }
    if (event.modifiers().shift || (!tab.mouse_buttons && !grid_rect_.contains(event.pos()))) return;
    if (sess.mouse_tracking() == 1003 || (sess.mouse_tracking() == 1002 && tab.mouse_buttons)) {
        int button = 0;
        while (button < 3 && !(tab.mouse_buttons & (1 << button))) ++button;
        report_mouse(event, 32 | button);
    }
}

void TerminalWidget::on_mouse_up(MouseEvent &event) {
    if (tabs_.empty()) return;
    auto &active = tabs_[active_tab_];
    int button = mouse_button(event.button());
    if (active.mouse_buttons & (1 << button)) {
        active.mouse_buttons &= ~(1 << button);
        report_mouse(event, button, true);
        return;
    }
    if (event.button() != MouseButton::Left) return;
    dragging_scrollbar_ = false;
    if (selecting_) {
        selecting_ = false;
        if (!tabs_.empty() && tabs_[active_tab_].has_selection) {
            auto &tab = tabs_[active_tab_];
            auto text = tab.session->extract_text(tab.sel_anchor, tab.sel_end);
            if (!text.empty()) {
                X11Backend::instance().copy_text(window_.backend_handle(), text);
            }
        }
        return;
    }
}

void TerminalWidget::on_mouse_wheel(MouseEvent &event) {
    if (tabs_.empty() || !tabs_[active_tab_].session) return;
    auto &sess = *tabs_[active_tab_].session;
    if (sess.mouse_tracking() && !event.modifiers().shift && grid_rect_.contains(event.pos())) {
        report_mouse(event, event.wheel() < 0 ? 64 : 65);
    } else {
        sess.scroll_by(event.wheel() < 0 ? 3 : -3);
    }
    event.accept();
}

void TerminalWidget::on_key_down(KeyEvent &event) {
    reset_blink();
    const uint32_t sym = event.keysym();
    const bool ctrl = event.modifiers().ctrl;
    const bool shift = event.modifiers().shift;
    const bool alt = event.modifiers().alt;

    if (search_open_ && sym == XK_Escape) {
        toggle_search();
        event.accept();
        return;
    }

    // Terminal UI shortcuts
    if (ctrl && shift) {
        if (sym == XK_T || sym == XK_t) { add_tab(); event.accept(); return; }
        if (sym == XK_W || sym == XK_w) { close_tab(active_tab_); event.accept(); return; }
        if (sym == XK_C || sym == XK_c) { copy_selection(); event.accept(); return; }
        if (sym == XK_V || sym == XK_v) { paste_clipboard(); event.accept(); return; }
        if (sym == XK_F || sym == XK_f) { toggle_search(); event.accept(); return; }
        if (sym == XK_K || sym == XK_k) { clear_active(); event.accept(); return; }
        if (sym == XK_P || sym == XK_p) { open_preferences(); event.accept(); return; }
        if (sym == XK_Tab || sym == XK_ISO_Left_Tab) {
            int n = static_cast<int>(tabs_.size());
            if (n > 1) switch_tab((active_tab_ - 1 + n) % n);
            event.accept();
            return;
        }
    }
    if (ctrl && (sym == XK_Tab)) {
        int n = static_cast<int>(tabs_.size());
        if (n > 1) switch_tab((active_tab_ + 1) % n);
        event.accept();
        return;
    }
    if (tabs_.empty() || !tabs_[active_tab_].session) return;
    auto &tab = tabs_[active_tab_];
    auto &sess = *tab.session;
    bool application = sess.alt_screen() || sess.app_cursor() || sess.app_keypad();
    if (ctrl && (sym == XK_plus || sym == XK_equal || (!application && sym == XK_KP_Add))) {
        zoom(1); event.accept(); return;
    }
    if (ctrl && (sym == XK_minus || (!application && sym == XK_KP_Subtract))) {
        zoom(-1); event.accept(); return;
    }
    if (ctrl && sym == XK_0) {
        reset_zoom(); event.accept(); return;
    }
    if (!application && alt && sym >= XK_1 && sym <= XK_9) {
        int idx = static_cast<int>(sym - XK_1);
        if (idx < static_cast<int>(tabs_.size())) switch_tab(idx);
        event.accept();
        return;
    }

    if (!application && !alt) {
        if (sym == XK_Insert && ctrl && !shift) { copy_selection(); event.accept(); return; }
        if (sym == XK_Insert && shift && !ctrl) { paste_clipboard(); event.accept(); return; }
        if (shift && !ctrl && sess.scrollback_count()) {
            if (sym == XK_Page_Up) { sess.scroll_by(sess.rows() / 2); event.accept(); return; }
            if (sym == XK_Page_Down) { sess.scroll_by(-sess.rows() / 2); event.accept(); return; }
            if (sym == XK_Home) { sess.scroll_to(sess.scrollback_count()); event.accept(); return; }
            if (sym == XK_End) { sess.scroll_to(0); event.accept(); return; }
        }
    }

    int modifier = 1 + shift + 2 * alt + 4 * ctrl;
    auto seq = special_key(sym, modifier, sess);
    if (!seq.empty()) {
        tab.has_selection = false;
        sess.write_input(seq);
        event.accept();
        return;
    }
    if (sym == XK_Return || sym == XK_KP_Enter) seq = "\r";
    else if (sym == XK_BackSpace) seq = ctrl ? "\b" : "\177";
    else if (sym == XK_Tab) seq = "\t";
    else if (sym == XK_Escape) seq = "\033";
    else if (ctrl) {
        if (sym >= 'a' && sym <= 'z') seq = std::string(1, static_cast<char>(sym - 'a' + 1));
        else if (sym >= 'A' && sym <= 'Z') seq = std::string(1, static_cast<char>(sym - 'A' + 1));
        else if (sym == ' ' || sym == '@') seq = std::string(1, '\0');
        else if (sym == '[') seq = std::string(1, 0x1B);
        else if (sym == '\\') seq = std::string(1, 0x1C);
        else if (sym == ']') seq = std::string(1, 0x1D);
        else if (sym == '^' || sym == '6') seq = "\036";
        else if (sym == '_' || sym == '/') seq = "\037";
    } else {
        seq = event.text();
    }

    if (!seq.empty()) {
        tab.has_selection = false;
        if (seq == "\003" || seq == "\r" || seq == "\004")
            X11Backend::instance().cancel_pastes(&sess);
        if (alt) seq.insert(seq.begin(), '\033');
        sess.write_input(seq);
        event.accept();
    }
}

void TerminalWidget::on_focus_in(Event &) {
    cursor_blink_on_ = true;
    update();
}

void TerminalWidget::on_focus_out(Event &) {
    update();
}

void TerminalWidget::open_preferences() {
    if (prefs_win_ && prefs_win_->is_visible()) {
        prefs_win_->show();
        return;
    }

    auto draft = std::make_shared<TerminalProfile>(ThemeManager::instance().read_terminal_profile());
    prefs_win_ = std::make_shared<Window>(Size{ui_px(500), ui_px(480)}, "SzponTerm Preferences");
    prefs_win_->set_app_id("szponterm");
    prefs_win_->set_close_guard([this]() {
        if (prefs_win_) prefs_win_->hide();
        update();
        return false;
    });

    class PrefsRoot final : public Widget {
    public:
        explicit PrefsRoot(std::shared_ptr<TerminalProfile> d, std::function<void()> on_close,
                           std::function<void()> on_save)
            : Widget("TermPrefs"), draft_(std::move(d)), on_close_(std::move(on_close)),
              on_save_(std::move(on_save)) {
            font_seg_->set_options({"11", "13", "14", "16", "18", "22"});
            static constexpr int sizes[] = {11, 13, 14, 16, 18, 22};
            int fi = 2;
            for (int i = 0; i < 6; ++i) if (draft_->font_size == sizes[i]) fi = i;
            font_seg_->set_selected(fi, false);
            font_seg_->on_selected.connect([this](int idx) { draft_->font_size = sizes[std::clamp(idx, 0, 5)]; });

            pal_seg_->set_options({"Theme", "Emerald", "Cyber", "Contrast"});
            int pi = 0;
            if (draft_->palette == "emerald") pi = 1;
            else if (draft_->palette == "cyber") pi = 2;
            else if (draft_->palette == "contrast") pi = 3;
            pal_seg_->set_selected(pi, false);
            pal_seg_->on_selected.connect([this](int idx) {
                static constexpr const char *p[] = {"theme", "emerald", "cyber", "contrast"};
                draft_->palette = p[std::clamp(idx, 0, 3)];
            });

            cur_seg_->set_options({"Block", "Underline", "Beam"});
            int ci = draft_->cursor_style == "underline" ? 1 : (draft_->cursor_style == "beam" ? 2 : 0);
            cur_seg_->set_selected(ci, false);
            cur_seg_->on_selected.connect([this](int idx) {
                static constexpr const char *c[] = {"block", "underline", "beam"};
                draft_->cursor_style = c[std::clamp(idx, 0, 2)];
            });

            blink_sw_->set_checked(draft_->cursor_blink, false);
            blink_sw_->on_toggled.connect([this](bool on) { draft_->cursor_blink = on; });

            tab_seg_->set_options({"Always", "Multiple", "Never"});
            int ti = draft_->tab_mode == "multiple" ? 1 : (draft_->tab_mode == "never" ? 2 : 0);
            tab_seg_->set_selected(ti, false);
            tab_seg_->on_selected.connect([this](int idx) {
                static constexpr const char *t[] = {"always", "multiple", "never"};
                draft_->tab_mode = t[std::clamp(idx, 0, 2)];
            });

            pad_seg_->set_options({"Compact", "Normal", "Relaxed"});
            int pdi = draft_->padding == "compact" ? 0 : (draft_->padding == "relaxed" ? 2 : 1);
            pad_seg_->set_selected(pdi, false);
            pad_seg_->on_selected.connect([this](int idx) {
                static constexpr const char *p[] = {"compact", "normal", "relaxed"};
                draft_->padding = p[std::clamp(idx, 0, 2)];
            });

            status_sw_->set_checked(draft_->status_bar, false);
            status_sw_->on_toggled.connect([this](bool on) { draft_->status_bar = on; });

            sb_seg_->set_options({"1000", "2000", "5000", "10000"});
            static constexpr int sbs[] = {1000, 2000, 5000, 10000};
            int sbi = 2;
            for (int i = 0; i < 4; ++i) if (draft_->scrollback == sbs[i]) sbi = i;
            sb_seg_->set_selected(sbi, false);
            sb_seg_->on_selected.connect([this](int idx) { draft_->scrollback = sbs[std::clamp(idx, 0, 3)]; });

            cancel_btn_->on_click.connect([this]() { on_close_(); });
            save_btn_->set_style(ButtonStyle::Primary);
            save_btn_->on_click.connect([this]() { on_save_(); });

            for (const auto &w : std::vector<std::shared_ptr<Widget>>{
                     font_seg_, pal_seg_, cur_seg_, blink_sw_, tab_seg_, pad_seg_, status_sw_,
                     sb_seg_, cancel_btn_, save_btn_}) {
                add_child(w);
            }
        }

        void arrange(Rect b) override {
            Widget::arrange(b);
            int pad = ui_px(18);
            int y = ui_px(56);
            int row_h = ui_px(42);
            int ctrl_w = std::clamp(width() * 52 / 100, ui_px(160), ui_px(280));
            int ch = ThemeManager::instance().control_height();
            struct Entry { std::shared_ptr<Widget> w; bool is_sw; };
            std::vector<Entry> rows = {
                {font_seg_, false}, {pal_seg_, false}, {cur_seg_, false}, {blink_sw_, true},
                {tab_seg_, false}, {pad_seg_, false}, {status_sw_, true}, {sb_seg_, false}
            };
            rows_y_.clear();
            for (auto &r : rows) {
                rows_y_.push_back({y, row_h});
                int cw = r.is_sw ? ui_px(56) : ctrl_w;
                r.w->arrange({width() - pad - cw, y + (row_h - ch) / 2, cw, ch});
                y += row_h;
            }
            int bw = ui_px(88);
            int by = height() - pad - ch;
            save_btn_->arrange({width() - pad - bw, by, bw, ch});
            cancel_btn_->arrange({save_btn_->pos().x - ui_px(8) - bw, by, bw, ch});
        }

    protected:
        void on_paint(Painter &painter) override {
            auto &theme = current_theme();
            painter.fill_rect({0, 0, width(), height()}, theme.background());
            int pad = ui_px(18);
            painter.draw_text({pad, ui_px(14), width() - 2 * pad, ui_px(26)},
                              "SzponTerm Preferences", theme.title_font(), theme.text_primary());
            painter.fill_rect({pad, ui_px(46), width() - 2 * pad, 1}, theme.surface_border());

            static constexpr const char *labels[] = {
                "Font Size (px)", "Color Palette", "Cursor Style", "Blinking Cursor",
                "Tab Bar", "Inner Padding", "Status Bar", "Scrollback Lines"
            };
            for (size_t i = 0; i < rows_y_.size(); ++i) {
                painter.draw_text({pad, rows_y_[i].first, width() / 2, rows_y_[i].second},
                                  labels[i], theme.default_font(), theme.text_primary(),
                                  TextAlignment::Left, VerticalAlignment::Center);
            }
        }

    private:
        std::shared_ptr<TerminalProfile> draft_;
        std::function<void()> on_close_, on_save_;
        std::vector<std::pair<int, int>> rows_y_;
        std::shared_ptr<SegmentedControl> font_seg_{std::make_shared<SegmentedControl>()};
        std::shared_ptr<SegmentedControl> pal_seg_{std::make_shared<SegmentedControl>()};
        std::shared_ptr<SegmentedControl> cur_seg_{std::make_shared<SegmentedControl>()};
        std::shared_ptr<Switch> blink_sw_{std::make_shared<Switch>("", true)};
        std::shared_ptr<SegmentedControl> tab_seg_{std::make_shared<SegmentedControl>()};
        std::shared_ptr<SegmentedControl> pad_seg_{std::make_shared<SegmentedControl>()};
        std::shared_ptr<Switch> status_sw_{std::make_shared<Switch>("", true)};
        std::shared_ptr<SegmentedControl> sb_seg_{std::make_shared<SegmentedControl>()};
        std::shared_ptr<Button> cancel_btn_{std::make_shared<Button>("Cancel")};
        std::shared_ptr<Button> save_btn_{std::make_shared<Button>("Save")};
    };

    auto root = std::make_shared<PrefsRoot>(
        draft,
        [this]() { prefs_win_->hide(); },
        [this, draft]() {
            std::string err;
            font_size_override_ = 0;
            if (ThemeManager::instance().save_terminal_profile(*draft, err)) {
                prefs_win_->hide();
                show_toast("Preferences saved");
            }
        });
    prefs_win_->set_root_widget(root);
    prefs_win_->show();
}

} // namespace SzponTerm
